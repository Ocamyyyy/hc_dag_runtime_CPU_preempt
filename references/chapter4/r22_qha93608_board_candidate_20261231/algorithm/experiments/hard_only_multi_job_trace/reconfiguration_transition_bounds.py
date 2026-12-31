"""LP refinement of long-run Hard FPGA reconfiguration power bounds.

For each RP independently, x[u,v] is the long-run frequency at which an event
of node type u is immediately followed by an event of node type v.  Row and
column marginals equal each node type's periodic event frequency 1/T.  This is
a conservative transportation relaxation: extrema need not be schedulable
orders, but every real long-run order satisfies the marginals.
"""

from __future__ import annotations

from dataclasses import dataclass
from time import perf_counter

from experiments.hard_only_multi_job_trace.analytic_energy_bounds import (
    AnalyticPowerBounds,
    calculate_analytic_power_bounds,
)
from src.model import NodeType, Task


class TransitionBoundsError(ValueError):
    """Report an invalid input, missing solver, or inconsistent LP result."""


def _is_nested_interval(old_lower: float, old_upper: float,
                        new_lower: float, new_upper: float,
                        tolerance: float) -> bool:
    """Return whether ``new`` is nested in ``old`` up to numeric tolerance."""
    return (old_lower - tolerance <= new_lower
            and new_lower <= new_upper + tolerance
            and new_upper <= old_upper + tolerance)


@dataclass(frozen=True, slots=True)
class ReconfigurationEventType:
    task_id: int
    node_id: int
    target_profile: str
    mapped_rp: int
    frequency_per_ms: float
    reconfiguration_time_ms: float
    idle_power_mw: float

    @property
    def identity(self) -> str:
        return f"{self.task_id}:{self.node_id}"


@dataclass(frozen=True, slots=True)
class RPTransitionPowerBound:
    resource_id: int
    events: tuple[ReconfigurationEventType, ...]
    lower_mw: float
    upper_mw: float
    width_mw: float
    variable_count: int
    equality_constraint_count: int
    independent_constraint_rank: int
    min_status: str
    max_status: str
    min_solve_seconds: float
    max_solve_seconds: float
    min_transition_frequencies: tuple[tuple[float, ...], ...]
    max_transition_frequencies: tuple[tuple[float, ...], ...]


@dataclass(frozen=True, slots=True)
class RefinedAnalyticPowerBounds:
    old_bounds: AnalyticPowerBounds
    rp_transition_bounds: tuple[RPTransitionPowerBound, ...]
    rec_old_lower_mw: float
    rec_old_upper_mw: float
    rec_lp_lower_mw: float
    rec_lp_upper_mw: float
    rec_old_width_mw: float
    rec_lp_width_mw: float
    rec_width_reduction_ratio: float
    total_refined_lower_mw: float
    total_refined_upper_mw: float
    total_refined_width_mw: float
    total_width_reduction_ratio: float
    total_solver_seconds: float
    total_evaluation_seconds: float


def _profile_values(power: object, key: str) -> tuple[float, float]:
    profiles = getattr(power, "profiles", None)
    if profiles is None:
        profiles = getattr(power, "fpga_profiles", None)
    if profiles is None or key not in profiles:
        raise TransitionBoundsError(f"Missing FPGA power profile {key}")
    profile = profiles[key]
    return float(profile.idle_power_mw), float(profile.dynamic_power_mw)


def build_event_types_by_rp(
    tasks: tuple[Task, ...] | list[Task], power: object
) -> dict[int, tuple[ReconfigurationEventType, ...]]:
    """Keep node identity even when multiple nodes share one bitstream/profile."""

    initial_states = getattr(power, "initial_rp_states", None)
    if initial_states is None:
        raise TransitionBoundsError("Power configuration has no explicit RP set")
    result: dict[int, list[ReconfigurationEventType]] = {
        int(rp_id): [] for rp_id in initial_states
    }
    for task in tasks:
        if not task.is_hard() or task.period <= 0:
            raise TransitionBoundsError(f"Task {task.task_id} must be periodic Hard")
        for node_id, node in task.nodes.items():
            if node.node_type is not NodeType.FPGA:
                continue
            if node.mapped_resource not in result:
                raise TransitionBoundsError(
                    f"Mapped RP {node.mapped_resource} lacks an explicit power state"
                )
            key = f"{task.task_id}:{node_id}"
            idle, _ = _profile_values(power, key)
            target_profile = str(node.bitstream) if node.bitstream is not None else key
            result[node.mapped_resource].append(
                ReconfigurationEventType(
                    task_id=task.task_id,
                    node_id=node_id,
                    target_profile=target_profile,
                    mapped_rp=node.mapped_resource,
                    frequency_per_ms=1.0 / task.period,
                    reconfiguration_time_ms=float(node.reconfiguration_time),
                    idle_power_mw=idle,
                )
            )
    return {
        rp_id: tuple(sorted(events, key=lambda event: (event.task_id, event.node_id)))
        for rp_id, events in result.items()
    }


def _matrix(values: object, size: int) -> tuple[tuple[float, ...], ...]:
    return tuple(
        tuple(float(values[row * size + column]) for column in range(size))
        for row in range(size)
    )


def solve_rp_transition_bound(
    resource_id: int,
    events: tuple[ReconfigurationEventType, ...],
    *, transition_costs=None,
) -> RPTransitionPowerBound:
    if not events:
        return RPTransitionPowerBound(
            resource_id=resource_id,
            events=(),
            lower_mw=0.0,
            upper_mw=0.0,
            width_mw=0.0,
            variable_count=0,
            equality_constraint_count=0,
            independent_constraint_rank=0,
            min_status="empty_rp_exact_zero",
            max_status="empty_rp_exact_zero",
            min_solve_seconds=0.0,
            max_solve_seconds=0.0,
            min_transition_frequencies=(),
            max_transition_frequencies=(),
        )
    try:
        import numpy as np
        from scipy.optimize import linprog
    except ImportError as exc:
        raise TransitionBoundsError(
            "scipy.optimize.linprog is required for transition-frequency bounds"
        ) from exc

    size = len(events)
    variable_count = size * size
    objective = np.zeros(variable_count, dtype=float)
    for predecessor, old in enumerate(events):
        for successor, new in enumerate(events):
            objective[predecessor * size + successor] = (
                0.5
                * new.reconfiguration_time_ms
                * (old.idle_power_mw + new.idle_power_mw)
            )
            if transition_costs is not None:
                value = float(transition_costs[predecessor][successor])
                if not np.isfinite(value) or value < 0:
                    raise TransitionBoundsError('Invalid generalized transition energy')
                objective[predecessor * size + successor] = value

    # First n rows are incoming marginals for v; next n rows are outgoing for u.
    a_eq = np.zeros((2 * size, variable_count), dtype=float)
    b_eq = np.zeros(2 * size, dtype=float)
    for successor, event in enumerate(events):
        for predecessor in range(size):
            a_eq[successor, predecessor * size + successor] = 1.0
        b_eq[successor] = event.frequency_per_ms
    for predecessor, event in enumerate(events):
        for successor in range(size):
            a_eq[size + predecessor, predecessor * size + successor] = 1.0
        b_eq[size + predecessor] = event.frequency_per_ms

    started = perf_counter()
    minimum = linprog(objective, A_eq=a_eq, b_eq=b_eq, bounds=(0.0, None), method="highs")
    min_seconds = perf_counter() - started
    started = perf_counter()
    maximum = linprog(-objective, A_eq=a_eq, b_eq=b_eq, bounds=(0.0, None), method="highs")
    max_seconds = perf_counter() - started
    if not minimum.success or minimum.x is None:
        raise TransitionBoundsError(f"RP {resource_id} minimization failed: {minimum.message}")
    if not maximum.success or maximum.x is None:
        raise TransitionBoundsError(f"RP {resource_id} maximization failed: {maximum.message}")

    lower = float(minimum.fun)
    upper = float(-maximum.fun)
    return RPTransitionPowerBound(
        resource_id=resource_id,
        events=events,
        lower_mw=lower,
        upper_mw=upper,
        width_mw=upper - lower,
        variable_count=variable_count,
        equality_constraint_count=2 * size,
        independent_constraint_rank=2 * size - 1,
        min_status=str(minimum.message),
        max_status=str(maximum.message),
        min_solve_seconds=min_seconds,
        max_solve_seconds=max_seconds,
        min_transition_frequencies=_matrix(minimum.x, size),
        max_transition_frequencies=_matrix(maximum.x, size),
    )


def calculate_transition_refined_bounds(
    tasks: tuple[Task, ...] | list[Task],
    power: object,
    *,
    cpu_dynamic_power_mw: dict[str, float] | None = None,
    tolerance: float = 1e-8,
) -> RefinedAnalyticPowerBounds:
    """Replace only the old reconfiguration interval by LP-refined bounds."""

    evaluation_started = perf_counter()
    old = calculate_analytic_power_bounds(
        tasks, power, cpu_dynamic_power_mw=cpu_dynamic_power_mw
    )
    event_types = build_event_types_by_rp(tasks, power)
    transition_bounds = tuple(
        solve_rp_transition_bound(rp_id, events)
        for rp_id, events in sorted(event_types.items())
    )
    old_rec_lower = sum(item.reconfiguration_lower_mw for item in old.rp_bounds)
    old_rec_upper = sum(item.reconfiguration_upper_mw for item in old.rp_bounds)
    lp_lower = sum(item.lower_mw for item in transition_bounds)
    lp_upper = sum(item.upper_mw for item in transition_bounds)

    if not _is_nested_interval(
        old_rec_lower, old_rec_upper, lp_lower, lp_upper, tolerance
    ):
        raise TransitionBoundsError(
            "LP refinement escaped the old conservative interval: "
            f"old=[{old_rec_lower}, {old_rec_upper}], lp=[{lp_lower}, {lp_upper}]"
        )

    refined_lower = old.total_lower_mw - old_rec_lower + lp_lower
    refined_upper = old.total_upper_mw - old_rec_upper + lp_upper
    old_rec_width = old_rec_upper - old_rec_lower
    lp_width = lp_upper - lp_lower
    old_total_width = old.width_mw
    refined_total_width = refined_upper - refined_lower
    solver_seconds = sum(
        item.min_solve_seconds + item.max_solve_seconds for item in transition_bounds
    )
    return RefinedAnalyticPowerBounds(
        old_bounds=old,
        rp_transition_bounds=transition_bounds,
        rec_old_lower_mw=old_rec_lower,
        rec_old_upper_mw=old_rec_upper,
        rec_lp_lower_mw=lp_lower,
        rec_lp_upper_mw=lp_upper,
        rec_old_width_mw=old_rec_width,
        rec_lp_width_mw=lp_width,
        rec_width_reduction_ratio=(
            (old_rec_width - lp_width) / old_rec_width if old_rec_width > tolerance else 0.0
        ),
        total_refined_lower_mw=refined_lower,
        total_refined_upper_mw=refined_upper,
        total_refined_width_mw=refined_total_width,
        total_width_reduction_ratio=(
            (old_total_width - refined_total_width) / old_total_width
            if old_total_width > tolerance
            else 0.0
        ),
        total_solver_seconds=solver_seconds,
        total_evaluation_seconds=perf_counter() - evaluation_started,
    )
