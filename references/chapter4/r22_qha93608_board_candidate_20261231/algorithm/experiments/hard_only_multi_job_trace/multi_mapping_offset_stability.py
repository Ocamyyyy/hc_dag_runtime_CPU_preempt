"""Finite-window energy ranking stability across mappings and Hard-task Offsets.

The experiment is intentionally limited to formal Seed 41001, three
RTA-feasible fixed mappings, eight deterministic Offset scenarios, and one
common finite window.  Production RTA, RuntimeSimulator, trace extraction,
and energy accounting are reused unchanged.
"""
from __future__ import annotations

import argparse
import csv
import json
import random
from copy import deepcopy
from dataclasses import asdict
from pathlib import Path
from statistics import mean, pstdev
from time import perf_counter

from experiments.budgeted_long_term_energy.evaluator import formal_random_sample
from experiments.hard_only_multi_job_trace.energy_model import FPGAProfile, PowerConfiguration, calculate_energy
from experiments.hard_only_multi_job_trace.hard_only_trace import (
    _fpga_intervals,
    _merge_exported,
    _record_hard_snapshot,
)
from experiments.hard_only_multi_job_trace.offset_window_energy import (
    _active_total_power,
    _legal_common_boundary,
    _window_power,
)
from src.model import NodeType
from src.runtime import RuntimeSimulator
from src.runtime_trace import RuntimeTrace
from src.static_mapping_adapter import (
    ExecutionParameters,
    NodeExecutionCapabilities,
    analyze_static_mapping,
)


HERE = Path(__file__).resolve().parent
DEFAULT_OUTPUT = HERE / "output" / "multi_mapping_offset_seed41001"
REQUESTED_WINDOW = (20_000, 120_000)


def _capabilities(tasks):
    result = {}
    for task in tasks:
        for node_id, node in task.nodes.items():
            parameters = ExecutionParameters(
                node.execution_time, node.reconfiguration_time,
                node.bitstream if node.is_fpga() else None,
            )
            result[(task.task_id, node_id)] = NodeExecutionCapabilities(
                frozenset({node.node_type}), {node.node_type: parameters})
    return result


def _candidate_mappings(tasks, platform):
    base = {(task.task_id, node_id): int(node.mapped_resource)
            for task in tasks for node_id, node in task.nodes.items()}
    rp_ids = tuple(platform.rp_ids())
    fpga_keys = sorted(key for key, resource in base.items() if resource in platform.rps)
    other = {rp_ids[0]: rp_ids[1], rp_ids[1]: rp_ids[0]}
    # The first two candidates deliberately move strict subsets, matching the
    # experiment contract; swap_all remains only a later fallback diagnostic.
    patterns = [("swap_even", set(fpga_keys[::2])),
                ("first_half", set(fpga_keys[:max(1, len(fpga_keys)//2)])),
                ("swap_odd", set(fpga_keys[1::2])),
                ("second_half", set(fpga_keys[len(fpga_keys)//2:])),
                ("swap_all", set(fpga_keys)),
                ("all_first", {key for key in fpga_keys if base[key] != rp_ids[0]}),
                ("all_second", {key for key in fpga_keys if base[key] != rp_ids[1]})]
    patterns.extend((f"single_{key[0]}_{key[1]}", {key}) for key in fpga_keys)
    result = [("M0", "load_balanced", base)]; seen = {tuple(base[key] for key in sorted(base))}
    for label, selected in patterns:
        mapping = dict(base)
        for key in selected:
            mapping[key] = other[mapping[key]]
        signature = tuple(mapping[key] for key in sorted(mapping))
        if signature not in seen:
            seen.add(signature); result.append((None, label, mapping))
    return result


def _select_mappings(tasks, platform):
    capabilities = _capabilities(tasks); selected = []; diagnostics = []
    for mapping_id, label, mapping in _candidate_mappings(tasks, platform):
        analysis = analyze_static_mapping(tasks, platform, mapping, capabilities)
        diagnostics.append({"candidate": label, "rta_schedulable": analysis.schedulable})
        if analysis.schedulable and len(selected) < 3:
            final_id = mapping_id or f"M{len(selected)}"
            selected.append((final_id, label, mapping, analysis))
        if len(selected) == 3:
            break
    if len(selected) < 3:
        raise RuntimeError(f"only {len(selected)} distinct RTA-feasible mappings found: {diagnostics}")
    return selected, capabilities, diagnostics


def _offset_scenarios(deadlines):
    rng0 = random.Random(941_001); rng1 = random.Random(941_002)
    rows = [
        ("origin", (0, 0, 0), "required"),
        ("crt_shifted", (6_000, 7_000, 8_000), "required"),
        ("clustered_early", (250, 500, 750), "clustered"),
        ("clustered_late", (10_000, 10_500, 11_000), "clustered"),
        ("spread_1", (0, 7_000, 15_000), "dispersed"),
        ("spread_2", (10_000, 0, 8_000), "dispersed"),
        ("random_941001", tuple(rng0.randrange(deadline) for deadline in deadlines), "fixed_random"),
        ("random_941002", tuple(rng1.randrange(deadline) for deadline in deadlines), "fixed_random"),
    ]
    for name, offsets, _ in rows:
        if any(not 0 <= offset < deadline for offset, deadline in zip(offsets, deadlines)):
            raise ValueError(f"Offset scenario {name} is outside [0,D): {offsets}, D={deadlines}")
    return rows


def _with_offsets(tasks, offsets):
    result = deepcopy(tasks)
    for task, offset in zip(sorted(result, key=lambda item: item.task_id), offsets):
        task.phase = int(offset); task.build_static_analysis()
    return result


def _runtime_trace(tasks, platform, rta_result, horizon: int):
    simulator = RuntimeSimulator(tasks, [], platform, rta_result)
    simulator.initialize(); runtime_trace = RuntimeTrace(); raw = []; completions = []
    bounds_before = _fpga_intervals(simulator.state.hard_schedule)
    started = perf_counter()
    while simulator.state is not None and simulator.state.time < horizon:
        result = simulator.step()
        for event in result.hard_job_completion_events:
            if event.completion_time > event.absolute_deadline:
                raise AssertionError(
                    f"Deadline miss task={event.task_id}, job={event.job_id}, "
                    f"finish={event.completion_time}, deadline={event.absolute_deadline}"
                )
        bounds_after = _fpga_intervals(simulator.state.hard_schedule)
        bounds = {**bounds_after, **bounds_before}
        _record_hard_snapshot(snapshot=result.execution_snapshot, platform=platform,
                              fpga_bounds=bounds, trace=runtime_trace, exported=raw)
        completions.extend(asdict(event) for event in result.hard_job_completion_events)
        bounds_before = bounds_after
    return _merge_exported(raw), completions, perf_counter()-started


def _uniform_idle_power(power):
    common = mean(profile.idle_power_mw for profile in power.fpga_profiles.values())
    profiles = {key: FPGAProfile(common, profile.dynamic_power_mw)
                for key, profile in power.fpga_profiles.items()}
    return PowerConfiguration(power.cpu_dynamic_power_mw, profiles, power.initial_rp_states,
                              power.unconfigured_static_power_mw, power.time_unit, power.power_unit), common


def _energy_row(trace, base_power, start, end):
    active = _active_total_power(base_power)
    window_power = _window_power(active, trace, start)
    breakdown, _ = calculate_energy(trace, window_power, window_start=start, window_end=end)
    duration = end-start
    return {
        "cpu_dynamic_mw": breakdown.cpu_dynamic_uj/duration,
        "fpga_dynamic_mw": breakdown.fpga_dynamic_uj/duration,
        "fpga_reconfiguration_mw": breakdown.fpga_reconfiguration_uj/duration,
        "fpga_idle_mw": breakdown.fpga_idle_uj/duration,
        "total_mw": breakdown.total_uj/duration,
    }


def _ranking_summary(rows, mappings, power_model):
    model_rows = [row for row in rows if row["power_model"] == power_model]
    wins = {mapping: 0 for mapping in mappings}; rankings = []
    for offset in sorted({row["offset_name"] for row in model_rows}):
        candidates = sorted((row for row in model_rows if row["offset_name"] == offset),
                            key=lambda row: (row["total_mw"], row["mapping_id"]))
        best = candidates[0]["total_mw"]
        for row in candidates:
            if abs(row["total_mw"]-best) <= 1e-8: wins[row["mapping_id"]] += 1
        rankings.append({"offset_name": offset,
                         "ranking": [row["mapping_id"] for row in candidates],
                         "powers_mw": {row["mapping_id"]: row["total_mw"] for row in candidates}})
    aggregates = []
    for mapping in mappings:
        values = [row["total_mw"] for row in model_rows if row["mapping_id"] == mapping]
        aggregates.append({"power_model": power_model, "mapping_id": mapping,
                           "mean_total_mw": mean(values), "population_stddev_mw": pstdev(values),
                           "best_count": wins[mapping], "scenario_count": len(values)})
    aggregates.sort(key=lambda row: (row["mean_total_mw"], row["mapping_id"]))
    return aggregates, rankings


def _pairwise(rows, mappings, power_model):
    model_rows = [row for row in rows if row["power_model"] == power_model]; output = []
    offsets = sorted({row["offset_name"] for row in model_rows})
    by_key = {(row["offset_name"], row["mapping_id"]): row["total_mw"] for row in model_rows}
    for index, left in enumerate(mappings):
        for right in mappings[index+1:]:
            left_wins = right_wins = ties = 0
            for offset in offsets:
                difference = by_key[(offset, left)]-by_key[(offset, right)]
                if difference < -1e-8: left_wins += 1
                elif difference > 1e-8: right_wins += 1
                else: ties += 1
            output.append({"power_model": power_model, "mapping_a": left, "mapping_b": right,
                           "a_better_count": left_wins, "b_better_count": right_wins,
                           "tie_count": ties, "ordering_reversal": left_wins > 0 and right_wins > 0,
                           "opposite_order_scenario_pairs": left_wins*right_wins})
    return output


def _write_csv(path, rows):
    fields = list(rows[0])
    with path.open("w", encoding="utf-8-sig", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields); writer.writeheader()
        for row in rows:
            writer.writerow({key: json.dumps(value) if isinstance(value, (dict, list, tuple)) else value
                             for key, value in row.items()})


def run(output: Path = DEFAULT_OUTPUT):
    tasks, platform, baseline_rta, _, power = formal_random_sample(41001)
    if not baseline_rta.schedulable: raise RuntimeError("Seed 41001 baseline is not schedulable")
    selected, capabilities, mapping_diagnostics = _select_mappings(tasks, platform)
    deadlines = tuple(int(task.deadline) for task in sorted(tasks, key=lambda item: item.task_id))
    offsets = _offset_scenarios(deadlines)
    uniform_power, common_idle = _uniform_idle_power(power)
    horizon = REQUESTED_WINDOW[1]+301
    traces = {}; trace_meta = {}
    for mapping_id, label, mapping, analysis in selected:
        for offset_name, vector, category in offsets:
            scenario_tasks = _with_offsets(analysis.mapped_tasks, vector)
            trace, completions, elapsed = _runtime_trace(
                scenario_tasks, platform, analysis.rta_result, horizon)
            key = f"{mapping_id}:{offset_name}"; traces[key] = trace
            trace_meta[key] = {"generation_seconds": elapsed, "completed_jobs": len(completions)}
            print(f"generated {key}: intervals={len(trace)}, seconds={elapsed:.3f}", flush=True)
    start = _legal_common_boundary(REQUESTED_WINDOW[0], traces)
    end = _legal_common_boundary(REQUESTED_WINDOW[1], traces, lower=start+1)
    rows = []
    for mapping_id, label, mapping, analysis in selected:
        for offset_name, vector, category in offsets:
            key = f"{mapping_id}:{offset_name}"
            for model, selected_power in (("heterogeneous_idle", power), ("uniform_idle", uniform_power)):
                row = {"mapping_id": mapping_id, "mapping_label": label,
                       "offset_name": offset_name, "offset_category": category,
                       "offset_vector": vector, "power_model": model,
                       "window_start_ms": start, "window_end_ms": end,
                       **_energy_row(traces[key], selected_power, start, end),
                       **trace_meta[key]}
                rows.append(row)
    mapping_ids = [row[0] for row in selected]
    aggregates = []; rankings = []; pairwise = []
    for model in ("heterogeneous_idle", "uniform_idle"):
        agg, ranks = _ranking_summary(rows, mapping_ids, model)
        aggregates.extend(agg); rankings.extend({"power_model": model, **row} for row in ranks)
        pairwise.extend(_pairwise(rows, mapping_ids, model))
    best = {}
    for model in ("heterogeneous_idle", "uniform_idle"):
        model_agg = sorted((row for row in aggregates if row["power_model"] == model),
                           key=lambda row: (row["mean_total_mw"], row["mapping_id"]))
        baseline = next(row for row in model_agg if row["mapping_id"] == "M0")
        best[model] = {"mapping_id": model_agg[0]["mapping_id"],
                       "mean_total_mw": model_agg[0]["mean_total_mw"],
                       "saving_vs_M0": (baseline["mean_total_mw"]-model_agg[0]["mean_total_mw"])
                                       / baseline["mean_total_mw"]}
    mapping_rows = []
    for mapping_id, label, mapping, analysis in selected:
        mapping_rows.append({"mapping_id": mapping_id, "mapping_label": label,
                             "mapping": [{"task_id": key[0], "node_id": key[1], "resource_id": value}
                                         for key, value in sorted(mapping.items())],
                             "rta_schedulable": analysis.schedulable,
                             "minimum_response_margin_ms": min(row.deadline-row.worst_response_time
                                                               for row in analysis.rta_result.task_results.values()),
                             "rta_tasks": {str(task_id): {"response_ms": row.worst_response_time,
                                                          "deadline_ms": row.deadline}
                                           for task_id, row in analysis.rta_result.task_results.items()}})
    result = {"schema": "multi-mapping-offset-stability-v1", "seed": 41001,
              "requested_window_ms": REQUESTED_WINDOW, "actual_window_ms": (start, end),
              "offset_scenarios": [{"name": name, "offsets": vector, "category": category}
                                   for name, vector, category in offsets],
              "common_uniform_idle_power_mw": common_idle,
              "mapping_candidate_diagnostics": mapping_diagnostics,
              "mappings": mapping_rows, "scenario_rows": rows,
              "mapping_aggregates": aggregates, "rankings": rankings,
              "pairwise_ordering": pairwise, "best_mean": best}
    output.mkdir(parents=True, exist_ok=True)
    (output/"results.json").write_text(json.dumps(result, indent=2, ensure_ascii=False), encoding="utf-8")
    _write_csv(output/"scenarios.csv", rows); _write_csv(output/"mapping_summary.csv", aggregates)
    _write_csv(output/"pairwise_ordering.csv", pairwise); _write_csv(output/"mappings.csv", mapping_rows)
    return result


def main():
    parser = argparse.ArgumentParser(); parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    args = parser.parse_args(); result = run(args.output)
    print("actual_window", result["actual_window_ms"])
    print("best_mean", json.dumps(result["best_mean"], ensure_ascii=False))
    for row in result["mapping_aggregates"]: print(row)
    for row in result["pairwise_ordering"]: print(row)


if __name__ == "__main__": main()
