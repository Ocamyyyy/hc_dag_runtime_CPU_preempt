"""Unified RTA, proof-bound, finite-Offset and optional EXACT evaluation."""
from __future__ import annotations

import hashlib
import json
import pickle
from dataclasses import asdict, dataclass, is_dataclass
from enum import Enum
from pathlib import Path
from statistics import mean, pstdev
from time import perf_counter

from experiments.hard_only_multi_job_trace.multi_mapping_offset_stability import (
    _energy_row, _runtime_trace, _with_offsets,
)
from experiments.hard_only_multi_job_trace.hard_only_trace import ExportedInterval
from ..optimizer import evaluate_candidate, run_budgeted_search


class EvaluationMode(str, Enum):
    BOUND_UPPER = "BOUND_UPPER"
    FINITE_OFFSET_MEAN = "FINITE_OFFSET_MEAN"


def complete_rp_trace_contract(trace, power, *, window_end: int):
    """Declare configured-but-idle RPs without creating in-window activity.

    ``calculate_energy`` intentionally requires equality between traced RP IDs
    and explicit initial-state IDs. Runtime traces contain only actual resource
    activity, so a permanently idle RP has no interval. A state anchor starts at
    the half-open window end and therefore contributes no event or energy; it
    only makes the already-explicit initial RP state visible to the strict
    input-contract check.
    """
    configured = {int(resource) for resource in power.initial_rp_states}
    traced = {int(item.resource_id) for item in trace if item.resource_kind == "rp"}
    unknown = traced - configured
    if unknown:
        raise ValueError(f"trace references RPs without initial states: {sorted(unknown)}")
    anchors = tuple(ExportedInterval(
        resource_id=rp_id, resource_kind="rp", task_id=-1, job_id=-1, node_id=-1,
        event_type="rp_initial_state_anchor", start=int(window_end), end=int(window_end)+1)
        for rp_id in sorted(configured - traced))
    return tuple(trace) + anchors, anchors


def integrate_trace_window(trace, power, start: int, end: int):
    """Integrate the established active-total/idle-gap model, including clipped ramps."""
    if end <= start: raise ValueError("window must have positive duration")
    cpu = 0.0; dynamic = 0.0; reconfiguration = 0.0; idle = 0.0
    for item in trace:
        if item.resource_kind != "cpu": continue
        left, right = max(start, item.start), min(end, item.end)
        if left < right:
            cpu += (right-left) * power.cpu_dynamic_power_mw[f"{item.task_id}:{item.node_id}"]
    for rp_id, initial in power.initial_rp_states.items():
        resident = initial.profile; resident_power = initial.idle_power_mw; cursor = 0
        intervals = sorted((row for row in trace if row.resource_kind == "rp"
                            and row.resource_id == rp_id and row.start < end),
                           key=lambda row: (row.start, 0 if row.event_type == "fpga_configuration" else 1))
        for item in intervals:
            if item.start < cursor: raise ValueError(f"overlapping RP intervals on {rp_id}")
            gap_left, gap_right = max(start, cursor), min(end, item.start)
            if gap_left < gap_right: idle += (gap_right-gap_left) * resident_power
            key = f"{item.task_id}:{item.node_id}"; profile = power.fpga_profiles[key]
            left, right = max(start, item.start), min(end, item.end)
            if left < right and item.event_type == "fpga_configuration":
                duration = item.end-item.start; x0 = left-item.start; x1 = right-item.start
                reconfiguration += resident_power*(x1-x0) + (profile.idle_power_mw-resident_power)*(
                    x1*x1-x0*x0)/(2.0*duration)
            elif left < right and item.event_type == "fpga_execution":
                if resident != key: raise ValueError(f"RP {rp_id} executes non-resident {key}")
                dynamic += (right-left) * (profile.idle_power_mw+profile.dynamic_power_mw)
            if item.event_type == "fpga_configuration":
                resident = key; resident_power = profile.idle_power_mw
            cursor = item.end
        gap_left = max(start, cursor)
        if gap_left < end: idle += (end-gap_left)*resident_power
    duration = end-start
    row = {"cpu_dynamic_mw": cpu/duration, "fpga_dynamic_mw": dynamic/duration,
           "fpga_reconfiguration_mw": reconfiguration/duration,
           "fpga_idle_mw": idle/duration}
    row["total_mw"] = sum(row.values())
    return row


def _jsonable(value):
    if is_dataclass(value): return _jsonable(asdict(value))
    if isinstance(value, dict): return {str(key): _jsonable(item) for key, item in value.items()}
    if isinstance(value, (tuple, list, set, frozenset)): return [_jsonable(item) for item in value]
    if isinstance(value, Enum): return value.value
    if hasattr(value, "__dict__"): return _jsonable(vars(value))
    return value


def context_fingerprint(tasks, platform, capabilities, power, mode, window, scenarios):
    task_rows = []
    for task in sorted(tasks, key=lambda row: row.task_id):
        task_rows.append({"id": task.task_id, "T": task.period, "D": task.deadline,
                          "O": task.phase, "priority": task.priority,
                          "nodes": [{"id": nid, "pred": sorted(node.predecessors),
                                     "type": node.node_type.value,
                                     "e": node.execution_time, "r": node.reconfiguration_time,
                                     "bitstream": node.bitstream}
                                    for nid, node in sorted(task.nodes.items())]})
    payload = {"schema": "batch-energy-v1", "tasks": task_rows,
               "platform": _jsonable(platform), "capabilities": _jsonable(capabilities),
               "power": _jsonable(power), "mode": str(EvaluationMode(mode).value),
               "window": window, "scenarios": [row.payload() for row in scenarios]}
    return hashlib.sha256(json.dumps(payload, sort_keys=True, default=str).encode()).hexdigest()


@dataclass
class EvaluatorStats:
    requests: int = 0
    cache_hits: int = 0
    rta_calls: int = 0
    trace_calls: int = 0
    rta_and_bounds_seconds: float = 0.0
    trace_seconds: float = 0.0
    energy_integration_seconds: float = 0.0


class BatchEnergyEvaluator:
    def __init__(self, tasks, platform, capabilities, power, *, mode, scenarios,
                 window_start: int, window_end: int, cache_dir: Path):
        if window_end <= window_start: raise ValueError("invalid common evaluation window")
        self.tasks = tasks; self.platform = platform; self.capabilities = capabilities
        self.power = power; self.mode = EvaluationMode(mode); self.scenarios = tuple(scenarios)
        configured_rps = {int(resource) for resource in power.initial_rp_states}
        platform_rps = {int(resource) for resource in platform.rp_ids()}
        if configured_rps != platform_rps:
            raise ValueError("power configuration must provide exactly one initial state "
                             f"for every platform RP: configured={sorted(configured_rps)}, "
                             f"platform={sorted(platform_rps)}")
        self.window = (int(window_start), int(window_end)); self.cache_dir = Path(cache_dir)
        self.cache_dir.mkdir(parents=True, exist_ok=True); self.stats = EvaluatorStats()
        self.context = context_fingerprint(tasks, platform, capabilities, power, mode,
                                           self.window, self.scenarios)

    def _path(self, mapping):
        signature = sorted((a, b, int(resource)) for (a, b), resource in mapping.items())
        digest = hashlib.sha256(json.dumps([self.context, signature]).encode()).hexdigest()
        return self.cache_dir / f"{digest}.pickle"

    def _scenario_rows(self, record, scenarios, split, progress_callback=None):
        rows = []
        for scenario_index, scenario in enumerate(scenarios, 1):
            if progress_callback is not None:
                progress_callback({"event": "validation_scenario", "split": split,
                                   "scenario_index": scenario_index,
                                   "scenario_total": len(scenarios),
                                   "scenario_name": scenario.name,
                                   "candidate": record.candidate})
            variant = _with_offsets(record.mapped_tasks, scenario.offsets)
            horizon = self.window[1]
            trace, completions, seconds = _runtime_trace(variant, self.platform,
                                                         record.rta_result, horizon)
            self.stats.trace_calls += 1
            self.stats.trace_seconds += seconds
            actual_interval_count = len(trace)
            trace, anchors = complete_rp_trace_contract(
                trace, self.power, window_end=self.window[1])
            integration_started = perf_counter()
            try:
                energy = _energy_row(trace, self.power, *self.window)
            except Exception as exc:
                if "reconfiguration crosses the evaluation boundary" not in str(exc): raise
                energy = integrate_trace_window(trace, self.power, *self.window)
            self.stats.energy_integration_seconds += perf_counter() - integration_started
            rows.append({"candidate": record.candidate, "split": split,
                         "scenario": scenario.name, "offsets": list(scenario.offsets),
                         **energy, "trace_intervals": actual_interval_count,
                         "actual_trace_intervals": actual_interval_count,
                         "adapted_trace_intervals": len(trace),
                         "rp_initial_state_anchors": len(anchors),
                         "completed_jobs": len(completions), "trace_seconds": seconds,
                         "energy_conserved": abs(energy["total_mw"] - sum(
                             energy[key] for key in ("cpu_dynamic_mw", "fpga_dynamic_mw",
                                                     "fpga_reconfiguration_mw", "fpga_idle_mw"))) < 1e-7})
        return rows

    def __call__(self, candidate, mapping, *_args):
        self.stats.requests += 1; path = self._path(mapping)
        if path.exists():
            self.stats.cache_hits += 1
            with path.open("rb") as handle: return pickle.load(handle)
        self.stats.rta_calls += 1
        started = perf_counter()
        record = evaluate_candidate(candidate, mapping, self.tasks, self.platform,
                                    self.capabilities, self.power)
        self.stats.rta_and_bounds_seconds += perf_counter() - started
        record.batch_cache_hit = False
        if not record.rta_schedulable:
            record.batch_score = None; record.batch_status = "INFEASIBLE"
            record.batch_scenarios = []
        elif self.mode is EvaluationMode.BOUND_UPPER:
            record.batch_score = record.bounds.intersection.upper_mw
            record.batch_status = "BOUND_ONLY"; record.batch_scenarios = []
        else:
            rows = self._scenario_rows(record, self.scenarios, "train")
            record.batch_score = mean(row["total_mw"] for row in rows)
            record.batch_status = "FINITE_ESTIMATE"; record.batch_scenarios = rows
        with path.open("wb") as handle: pickle.dump(record, handle)
        return record

    def evaluate_validation(self, record, scenarios, progress_callback=None):
        if record is None or not record.rta_schedulable: return None
        rows = self._scenario_rows(record, scenarios, "validation", progress_callback)
        values = [row["total_mw"] for row in rows]
        return {"rows": rows, "mean_mw": mean(values) if values else None,
                "stddev_mw": pstdev(values) if values else None}

    def try_exact(self, records, cache_dir, event_stages):
        return run_budgeted_search(list(records), self.platform, self.power,
                                   Path(cache_dir), tuple(event_stages))
