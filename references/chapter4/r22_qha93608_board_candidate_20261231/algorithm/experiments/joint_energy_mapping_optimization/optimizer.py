"""Unified proof-bound and budgeted-EXACT evaluation contract."""
from __future__ import annotations

from dataclasses import asdict, dataclass
from math import isfinite
from pathlib import Path
from time import perf_counter
from typing import Mapping

from experiments.budgeted_long_term_energy.evaluator import EvaluationStatus
from experiments.budgeted_long_term_energy.service import EvaluationService
from experiments.hard_only_multi_job_trace.analytic_energy_bounds import (
    calculate_analytic_power_bounds,
)
from experiments.hard_only_multi_job_trace.reconfiguration_transition_bounds import (
    calculate_transition_refined_bounds,
)
from experiments.rta_residency_certificates.certificates import (
    calculate_rp_gap_certificate_bounds,
    integer_response_bounds,
)
from experiments.rta_residency_certificates.m4_joint_phase import (
    calculate_m4_rp_gap_bounds,
)
from src.static_mapping_adapter import analyze_static_mapping


@dataclass(frozen=True)
class SafeInterval:
    lower_mw: float
    upper_mw: float

    @property
    def width_mw(self) -> float:
        return self.upper_mw - self.lower_mw


@dataclass(frozen=True)
class BoundStack:
    base: SafeInterval
    transition_lp: SafeInterval
    lp_m3: SafeInterval
    lp_m4: SafeInterval
    intersection: SafeInterval
    response_bounds: tuple[tuple[int, int], ...]
    base_seconds: float
    lp_seconds: float
    m3_seconds: float
    m4_seconds: float
    m3_certified_fraction: float
    m4_certified_fraction: float


@dataclass
class CandidateRecord:
    candidate: str
    mapping: dict[tuple[int, int], int]
    status: str
    rta_schedulable: bool
    rta_seconds: float
    mapped_tasks: list | None = None
    rta_result: object | None = None
    bounds: BoundStack | None = None
    budget_status: str = EvaluationStatus.BOUND_ONLY.value
    safe_pruned: bool = False
    prune_reason: str | None = None
    processed_boundaries: int = 0
    processed_events: int = 0
    simulated_time_ms: int = 0
    finite_window_average_mw: float | None = None
    exact_mw: float | None = None
    cycle_start_ms: int | None = None
    cycle_length_ms: int | None = None
    evaluation_seconds: float = 0.0
    cache_key: str | None = None
    checkpoint_resumed: bool = False
    energy_tasks: object | None = None
    energy_power: object | None = None
    activity_model: object | None = None

    def payload(self) -> dict:
        result = {
            key: value for key, value in vars(self).items()
            if key not in {"mapped_tasks", "rta_result", "bounds", "mapping", "energy_tasks", "energy_power", "activity_model"}
        }
        result["mapping"] = [{"task_id": key[0], "node_id": key[1],
                              "resource_id": resource}
                             for key, resource in sorted(self.mapping.items())]
        result["bounds"] = None if self.bounds is None else asdict(self.bounds)
        if self.rta_result is not None:
            result["rta_tasks"] = {
                str(task_id): {"response": row.worst_response_time,
                               "deadline": row.deadline,
                               "schedulable": row.schedulable}
                for task_id, row in self.rta_result.task_results.items()}
        return result


def safe_intersection(*intervals: SafeInterval, tolerance: float = 1e-7) -> SafeInterval:
    if not intervals:
        raise ValueError("at least one interval is required")
    for interval in intervals:
        if (not isfinite(interval.lower_mw) or not isfinite(interval.upper_mw) or
                interval.lower_mw > interval.upper_mw + tolerance):
            raise ValueError(f"invalid safe interval {interval}")
    lower = max(interval.lower_mw for interval in intervals)
    upper = min(interval.upper_mw for interval in intervals)
    if lower > upper + tolerance:
        raise ValueError(f"safe intervals have empty intersection: {intervals}")
    return SafeInterval(lower, max(lower, upper))


def calculate_bound_stack_with_responses(tasks, power, responses: Mapping[int, int],
                                         *, cpu_dynamic_power_mw=None) -> BoundStack:
    started = perf_counter()
    base_raw = calculate_analytic_power_bounds(
        tasks, power, cpu_dynamic_power_mw=cpu_dynamic_power_mw)
    base_seconds = perf_counter() - started
    refined = calculate_transition_refined_bounds(
        tasks, power, cpu_dynamic_power_mw=cpu_dynamic_power_mw)
    lp = SafeInterval(refined.total_refined_lower_mw,
                      refined.total_refined_upper_mw)
    fpga_rps = {int(node.mapped_resource) for task in tasks for node in task.fpga_nodes()}
    m3_delta_lower = m3_delta_upper = 0.0
    m4_delta_lower = m4_delta_upper = 0.0
    m3_fraction = m4_fraction = 0.0
    m3_started = perf_counter()
    m3_rows = []
    for rp_bound in base_raw.rp_bounds:
        if int(rp_bound.resource_id) not in fpga_rps:
            continue
        row = calculate_rp_gap_certificate_bounds(tasks, responses, power, rp_bound)
        m3_rows.append(row)
        m3_delta_lower += row.new_lower_mw - row.old_lower_mw
        m3_delta_upper += row.new_upper_mw - row.old_upper_mw
        m3_fraction += float(row.certified_fraction)
    m3_seconds = perf_counter() - m3_started
    m4_started = perf_counter()
    m4_rows = []
    for rp_bound in base_raw.rp_bounds:
        if int(rp_bound.resource_id) not in fpga_rps:
            continue
        row = calculate_m4_rp_gap_bounds(tasks, responses, power, rp_bound)
        m4_rows.append(row)
        m4_delta_lower += row.new_lower_mw - row.old_lower_mw
        m4_delta_upper += row.new_upper_mw - row.old_upper_mw
        m4_fraction += float(row.certified_fraction)
    m4_seconds = perf_counter() - m4_started
    base = SafeInterval(base_raw.total_lower_mw, base_raw.total_upper_mw)
    lp_m3 = SafeInterval(lp.lower_mw + m3_delta_lower,
                         lp.upper_mw + m3_delta_upper)
    lp_m4 = SafeInterval(lp.lower_mw + m4_delta_lower,
                         lp.upper_mw + m4_delta_upper)
    combined = safe_intersection(base, lp, lp_m3, lp_m4)
    return BoundStack(base, lp, lp_m3, lp_m4, combined,
        tuple(sorted((int(key), int(value)) for key, value in responses.items())),
        base_seconds, refined.total_evaluation_seconds, m3_seconds, m4_seconds,
        m3_fraction, m4_fraction)


def evaluate_candidate(candidate: str, mapping, base_tasks, platform, capabilities,
                       power, *, cpu_dynamic_power_mw=None) -> CandidateRecord:
    started = perf_counter()
    analysis = analyze_static_mapping(base_tasks, platform, mapping, capabilities)
    rta_seconds = perf_counter() - started
    record = CandidateRecord(candidate, dict(mapping),
        EvaluationStatus.BOUND_ONLY.value if analysis.schedulable else EvaluationStatus.INFEASIBLE.value,
        analysis.schedulable, rta_seconds, analysis.mapped_tasks, analysis.rta_result)
    if not analysis.schedulable:
        record.budget_status = EvaluationStatus.INFEASIBLE.value
        return record
    responses = integer_response_bounds(analysis.rta_result)
    record.bounds = calculate_bound_stack_with_responses(
        analysis.mapped_tasks, power, responses,
        cpu_dynamic_power_mw=cpu_dynamic_power_mw)
    return record


def safely_prunable(lower_bound_mw: float, exact_incumbent_mw: float,
                    *, tolerance: float = 1e-8) -> bool:
    """Tie policy keeps the existing exact incumbent when lower >= incumbent."""
    return lower_bound_mw >= exact_incumbent_mw - tolerance


def run_budgeted_search(records: list[CandidateRecord], platform, power,
                        cache_dir: Path, event_stages: tuple[int, ...]) -> dict:
    """Use only an EXACT result as incumbent; PARTIAL never prunes or ranks."""
    service = EvaluationService(cache_dir)
    exact_incumbent: CandidateRecord | None = None
    ordered = sorted((row for row in records if row.rta_schedulable),
                     key=lambda row: (row.bounds.intersection.upper_mw, row.candidate))
    for record in ordered:
        if (exact_incumbent is not None and safely_prunable(
                record.bounds.intersection.lower_mw, exact_incumbent.exact_mw)):
            record.safe_pruned = True
            record.prune_reason = "strict_lower_ge_exact_incumbent_tie_keeps_incumbent"
            record.budget_status = EvaluationStatus.BOUND_ONLY.value
            continue
        evaluator, checkpoint = service.open(record.mapped_tasks, platform, power)
        record.checkpoint_resumed = evaluator.processed_boundaries > 0
        result = None; started = perf_counter()
        for additional in event_stages:
            result = service.evaluate(evaluator, checkpoint,
                                      additional_event_boundaries=additional)
            if result.status in {EvaluationStatus.EXACT, EvaluationStatus.ERROR}:
                break
        record.evaluation_seconds = perf_counter() - started
        record.budget_status = result.status.value
        record.status = result.status.value
        record.processed_boundaries = result.processed_boundaries
        record.processed_events = result.processed_events
        record.simulated_time_ms = result.simulated_time_ms
        record.finite_window_average_mw = result.finite_window_average_mw
        record.cache_key = result.cache_key
        if result.status is EvaluationStatus.EXACT:
            record.exact_mw = result.long_run_average_mw
            record.cycle_start_ms = result.cycle_start_ms
            record.cycle_length_ms = result.cycle_length_ms
            if (exact_incumbent is None or record.exact_mw < exact_incumbent.exact_mw - 1e-8):
                exact_incumbent = record
    return {"exact_incumbent": None if exact_incumbent is None else exact_incumbent.candidate,
            "exact_incumbent_mw": None if exact_incumbent is None else exact_incumbent.exact_mw,
            "safe_pruned": sum(row.safe_pruned for row in records),
            "exact": sum(row.budget_status == EvaluationStatus.EXACT.value for row in records),
            "partial": sum(row.budget_status == EvaluationStatus.PARTIAL.value for row in records),
            "checkpoint_resumed": sum(row.checkpoint_resumed for row in records),
            "infeasible": sum(not row.rta_schedulable for row in records)}
