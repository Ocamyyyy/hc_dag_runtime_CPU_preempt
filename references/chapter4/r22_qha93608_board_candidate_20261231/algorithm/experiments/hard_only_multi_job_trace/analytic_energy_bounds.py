"""Long-run analytic power bounds for fixed-mapped periodic Hard tasks.

No jobs, hyperperiod, runtime state, or schedule trace are generated.  The
calculation uses only per-task frequencies and the existing research-1 power
semantics: resident RP baseline persists through execution, FPGA dynamic power
is an increment, reconfiguration is a linear old-to-new idle-power ramp, and
the mirrored shared Rec is not charged again.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Mapping

from src.model import NodeType, Task


class AnalyticEnergyBoundsError(ValueError):
    """Reject an incomplete model or an analytically infeasible utilization."""


@dataclass(frozen=True, slots=True)
class RPAnalyticPowerBound:
    resource_id: int
    possible_profiles: tuple[str, ...]
    configuration_utilization: float
    execution_utilization: float
    other_utilization: float
    execution_baseline_mw: float
    idle_gap_baseline_lower_mw: float
    idle_gap_baseline_upper_mw: float
    resident_baseline_lower_mw: float
    resident_baseline_upper_mw: float
    reconfiguration_lower_mw: float
    reconfiguration_upper_mw: float
    dynamic_increment_mw: float
    total_lower_mw: float
    total_upper_mw: float
    width_mw: float


@dataclass(frozen=True, slots=True)
class AnalyticPowerBounds:
    """Long-run average power bounds, never a finite-window energy bound."""

    cpu_dynamic_mw: float
    fpga_dynamic_mw: float
    shared_rec_utilization: float
    rp_bounds: tuple[RPAnalyticPowerBound, ...]
    total_lower_mw: float
    total_upper_mw: float
    width_mw: float
    relative_width: float
    task_template_count: int
    expanded_job_count: int = 0
    time_unit: str = "ms"
    power_unit: str = "mW"
    npu_dynamic_mw: float = 0.0


def _valid_nonnegative(value: object, label: str) -> float:
    try:
        number = float(value)
    except (TypeError, ValueError) as exc:
        raise AnalyticEnergyBoundsError(f"{label} must be a finite non-negative number") from exc
    if not math.isfinite(number) or number < 0:
        raise AnalyticEnergyBoundsError(f"{label} must be a finite non-negative number")
    return number


def _profile_powers(power: object, key: str) -> tuple[float, float]:
    profiles = getattr(power, "profiles", None)
    if profiles is None:
        profiles = getattr(power, "fpga_profiles", None)
    if profiles is None or key not in profiles:
        raise AnalyticEnergyBoundsError(f"Missing FPGA power profile {key}")
    profile = profiles[key]
    return (
        _valid_nonnegative(profile.idle_power_mw, f"{key}.idle_power_mw"),
        _valid_nonnegative(profile.dynamic_power_mw, f"{key}.dynamic_power_mw"),
    )


def _initial_state(power: object, rp_id: int) -> tuple[str | None, float]:
    states = getattr(power, "initial_rp_states", None)
    if states is None or rp_id not in states:
        raise AnalyticEnergyBoundsError(f"RP {rp_id} requires an explicit initial resident state")
    raw_state = states[rp_id]
    if raw_state is None or isinstance(raw_state, str):
        profile = raw_state
        if profile is None:
            idle = getattr(power, "unconfigured_idle_power_mw", None)
            if idle is None:
                idle = getattr(power, "unconfigured_static_power_mw", None)
            return None, _valid_nonnegative(idle, "unconfigured idle power")
        return profile, _profile_powers(power, profile)[0]
    profile = raw_state.profile
    return profile, _valid_nonnegative(raw_state.idle_power_mw, f"RP{rp_id} initial idle power")


def _check_units(power: object) -> None:
    time_unit = getattr(power, "time_unit", "ms")
    power_unit = getattr(power, "power_unit", "mW")
    if time_unit != "ms" or power_unit != "mW":
        raise AnalyticEnergyBoundsError("Analytic bounds require task times in ms and powers in mW")


def calculate_analytic_power_bounds(
    tasks: tuple[Task, ...] | list[Task],
    power: object,
    *,
    cpu_dynamic_power_mw: Mapping[str, float] | None = None,
) -> AnalyticPowerBounds:
    """Calculate conservative long-run average power bounds in O(nodes+RPs).

    A periodic FPGA node contributes exactly r/T configuration utilization,
    e/T execution utilization, and e*P_dyn/T dynamic increment.  During its
    own execution the resident profile is known, so that baseline is exact.
    Only idle gaps and the old endpoint of a reconfiguration ramp are bounded
    by the minimum/maximum idle power among profiles actually mapped to the RP.
    """

    _check_units(power)
    if not tasks:
        raise AnalyticEnergyBoundsError("At least one Hard task template is required")

    cpu_powers = cpu_dynamic_power_mw
    if cpu_powers is None:
        cpu_powers = getattr(power, "cpu_dynamic_power_mw", {})

    cpu_dynamic = 0.0
    npu_dynamic = sum(_valid_nonnegative(value, 'NPU resident power')
                      for value in getattr(power, 'npu_resident_power_mw', {}).values())
    npu_utilization = {}
    cpu_utilization: dict[int, float] = {}
    fpga_by_rp: dict[int, list[tuple[Task, object, str, float, float]]] = {}
    fpga_dynamic = 0.0
    shared_rec_utilization = 0.0

    for task in tasks:
        if not task.is_hard():
            raise AnalyticEnergyBoundsError(f"Task {task.task_id} is not Hard")
        if task.period <= 0:
            raise AnalyticEnergyBoundsError(f"Task {task.task_id} period must be positive")
        task.validate_dag()
        frequency = 1.0 / float(task.period)
        for node_id, node in task.nodes.items():
            if node.mapped_resource is None:
                raise AnalyticEnergyBoundsError(f"Node {task.task_id}:{node_id} is not mapped")
            key = f"{task.task_id}:{node_id}"
            if node.node_type is NodeType.NPU:
                if node.reconfiguration_time or node.bitstream is not None:
                    raise AnalyticEnergyBoundsError("NPU cannot request configuration")
                npu_dynamic += node.execution_time * frequency * _valid_nonnegative(
                    power.npu_dynamic_power_mw[key], f"NPU power {key}")
                npu_utilization[node.mapped_resource] = npu_utilization.get(node.mapped_resource, 0) + node.execution_time * frequency
                continue
            if node.node_type is NodeType.CPU:
                try:
                    dynamic_power = _valid_nonnegative(cpu_powers[key], f"CPU power {key}")
                except KeyError as exc:
                    raise AnalyticEnergyBoundsError(f"Missing CPU dynamic power {key}") from exc
                cpu_dynamic += node.execution_time * frequency * dynamic_power
                cpu_utilization[node.mapped_resource] = (
                    cpu_utilization.get(node.mapped_resource, 0.0)
                    + node.execution_time * frequency
                )
                continue

            idle_power, dynamic_power = _profile_powers(power, key)
            config_share = node.reconfiguration_time * frequency
            execution_share = node.execution_time * frequency
            shared_rec_utilization += config_share
            fpga_dynamic += execution_share * dynamic_power
            fpga_by_rp.setdefault(node.mapped_resource, []).append(
                (task, node, key, idle_power, dynamic_power)
            )

    tolerance = 1e-12
    if any(value > 1 + tolerance for value in npu_utilization.values()):
        raise AnalyticEnergyBoundsError("NPU utilization exceeds one")
    for cpu_id, utilization in cpu_utilization.items():
        if utilization > 1.0 + tolerance:
            raise AnalyticEnergyBoundsError(f"CPU {cpu_id} utilization exceeds one: {utilization}")
    if shared_rec_utilization > 1.0 + tolerance:
        raise AnalyticEnergyBoundsError(
            f"Shared Rec utilization exceeds one: {shared_rec_utilization}"
        )

    initial_states = getattr(power, "initial_rp_states", None)
    if initial_states is None:
        raise AnalyticEnergyBoundsError("Power configuration has no initial RP states")
    rp_bounds = []
    for rp_id in sorted(initial_states):
        nodes = fpga_by_rp.get(rp_id, [])
        if not nodes:
            initial_profile, initial_idle = _initial_state(power, rp_id)
            rp_bounds.append(
                RPAnalyticPowerBound(
                    resource_id=rp_id,
                    possible_profiles=() if initial_profile is None else (initial_profile,),
                    configuration_utilization=0.0,
                    execution_utilization=0.0,
                    other_utilization=1.0,
                    execution_baseline_mw=0.0,
                    idle_gap_baseline_lower_mw=initial_idle,
                    idle_gap_baseline_upper_mw=initial_idle,
                    resident_baseline_lower_mw=initial_idle,
                    resident_baseline_upper_mw=initial_idle,
                    reconfiguration_lower_mw=0.0,
                    reconfiguration_upper_mw=0.0,
                    dynamic_increment_mw=0.0,
                    total_lower_mw=initial_idle,
                    total_upper_mw=initial_idle,
                    width_mw=0.0,
                )
            )
            continue

        possible_profiles = tuple(sorted({key for _, _, key, _, _ in nodes}))
        possible_idle = [_profile_powers(power, key)[0] for key in possible_profiles]
        min_idle, max_idle = min(possible_idle), max(possible_idle)
        config_util = sum(node.reconfiguration_time / task.period for task, node, _, _, _ in nodes)
        execution_util = sum(node.execution_time / task.period for task, node, _, _, _ in nodes)
        if config_util + execution_util > 1.0 + tolerance:
            raise AnalyticEnergyBoundsError(
                f"RP {rp_id} occupancy exceeds one: configuration={config_util}, execution={execution_util}"
            )
        other_util = max(0.0, 1.0 - config_util - execution_util)
        execution_baseline = sum(
            node.execution_time / task.period * idle
            for task, node, _, idle, _ in nodes
        )
        idle_gap_lower = other_util * min_idle
        idle_gap_upper = other_util * max_idle
        reconfiguration_lower = sum(
            node.reconfiguration_time / task.period * (idle + min_idle) / 2.0
            for task, node, _, idle, _ in nodes
        )
        reconfiguration_upper = sum(
            node.reconfiguration_time / task.period * (idle + max_idle) / 2.0
            for task, node, _, idle, _ in nodes
        )
        dynamic = sum(
            node.execution_time / task.period * dynamic_power
            for task, node, _, _, dynamic_power in nodes
        )
        baseline_lower = execution_baseline + idle_gap_lower
        baseline_upper = execution_baseline + idle_gap_upper
        total_lower = baseline_lower + reconfiguration_lower + dynamic
        total_upper = baseline_upper + reconfiguration_upper + dynamic
        rp_bounds.append(
            RPAnalyticPowerBound(
                resource_id=rp_id,
                possible_profiles=possible_profiles,
                configuration_utilization=config_util,
                execution_utilization=execution_util,
                other_utilization=other_util,
                execution_baseline_mw=execution_baseline,
                idle_gap_baseline_lower_mw=idle_gap_lower,
                idle_gap_baseline_upper_mw=idle_gap_upper,
                resident_baseline_lower_mw=baseline_lower,
                resident_baseline_upper_mw=baseline_upper,
                reconfiguration_lower_mw=reconfiguration_lower,
                reconfiguration_upper_mw=reconfiguration_upper,
                dynamic_increment_mw=dynamic,
                total_lower_mw=total_lower,
                total_upper_mw=total_upper,
                width_mw=total_upper - total_lower,
            )
        )

    missing_rps = set(fpga_by_rp) - set(initial_states)
    if missing_rps:
        raise AnalyticEnergyBoundsError(
            f"Mapped RPs lack explicit initial states: {sorted(missing_rps)}"
        )

    total_lower = cpu_dynamic + npu_dynamic + sum(bound.total_lower_mw for bound in rp_bounds)
    total_upper = cpu_dynamic + npu_dynamic + sum(bound.total_upper_mw for bound in rp_bounds)
    width = total_upper - total_lower
    return AnalyticPowerBounds(
        cpu_dynamic_mw=cpu_dynamic,
        npu_dynamic_mw=npu_dynamic,
        fpga_dynamic_mw=fpga_dynamic,
        shared_rec_utilization=shared_rec_utilization,
        rp_bounds=tuple(rp_bounds),
        total_lower_mw=total_lower,
        total_upper_mw=total_upper,
        width_mw=width,
        relative_width=width / total_lower if total_lower > 0 else 0.0,
        task_template_count=len(tasks),
    )


def compare_bound_dominance(
    left: AnalyticPowerBounds, right: AnalyticPowerBounds
) -> str:
    """Return a proof-level ordering only for disjoint closed intervals."""

    if left.total_upper_mw < right.total_lower_mw:
        return "left_strictly_better"
    if right.total_upper_mw < left.total_lower_mw:
        return "right_strictly_better"
    return "indeterminate_overlap"
