"""Three-resource fixed-duration algorithm adapter; no hardware dependency."""
from __future__ import annotations

from copy import deepcopy
from dataclasses import asdict, dataclass
from decimal import Decimal, ROUND_CEILING, ROUND_FLOOR
import hashlib
import json
from time import perf_counter

from src.model import NodeType
from src.static_mapping_adapter import analyze_static_mapping
from experiments.joint_energy_mapping_optimization.optimizer import (
    CandidateRecord, calculate_bound_stack_with_responses,
)
from experiments.rta_residency_certificates.certificates import integer_response_bounds
from experiments.budgeted_long_term_energy.evaluator import BudgetedEvaluator

MODEL_VERSION = 'heterogeneous-fixed-duration-v1'


@dataclass(frozen=True)
class TimingContract:
    """Separate integer timing quantities; unset activity is not inferred."""
    rta_execution_ticks: int
    api_execution_ticks: int
    compute_activity_ticks: int | None
    dpr_api_ticks: int = 0
    configuration_activity_ticks: int | None = None

    def fixed_activity_bounds_applicable(self):
        values = (self.rta_execution_ticks, self.api_execution_ticks, self.dpr_api_ticks)
        if any(not isinstance(v, int) or isinstance(v, bool) or v < 0 for v in values):
            raise ValueError('Occupancy times must be nonnegative integers')
        return (self.rta_execution_ticks == self.api_execution_ticks == self.compute_activity_ticks
                and self.dpr_api_ticks == self.configuration_activity_ticks)


def conservative_ticks(time_ns, tick_ns=1000):
    """Exact decimal upward rounding; a 1-us tick preserves short CPU work."""
    value, unit = Decimal(str(time_ns)), Decimal(str(tick_ns))
    if not value.is_finite() or value < 0 or not unit.is_finite() or unit <= 0:
        raise ValueError('Times must be finite nonnegative values and tick positive')
    return int((value/unit).to_integral_value(rounding=ROUND_CEILING))


def necessary_ticks(time_ns,tick_ns=1000):
    """Round a valid necessary-work lower bound down, never upward."""
    value,unit=Decimal(str(time_ns)),Decimal(str(tick_ns))
    if not value.is_finite() or value<0 or not unit.is_finite() or unit<=0:
        raise ValueError('Invalid lower-bound time or tick')
    return int((value/unit).to_integral_value(rounding=ROUND_FLOOR))


def evaluate_mapping(name, mapping, tasks, platform, capabilities, power, *,
                     deployment_check=None, parameter_builder=None, timing_contracts=None,
                     power_builder=None):
    """Rebuild mapping-dependent timing before every formal RTA invocation.

    Callbacks are external input adapters, not alternate schedulers/RTA.  An
    application must version them in its enclosing cache context.  This adapter
    never reuses analysis from a previous mapping.
    """
    if deployment_check is not None and not deployment_check(mapping):
        return CandidateRecord(name, dict(mapping), 'DEPLOYMENT_INFEASIBLE', False, 0)
    prepared = deepcopy(tasks)
    caps = capabilities
    if parameter_builder is not None:
        prepared, caps = parameter_builder(prepared, dict(mapping), capabilities)
    started=perf_counter()
    analysis = analyze_static_mapping(prepared, platform, mapping, caps)
    record = CandidateRecord(name, dict(mapping), 'RTA_UNPROVEN', analysis.schedulable, perf_counter()-started,
                             analysis.mapped_tasks, analysis.rta_result)
    if not analysis.schedulable:
        return record
    if power_builder is not None:
        # Resolve RP--RM powers only after the physical placement is known.
        power = power_builder(analysis.mapped_tasks, platform, power)
    if timing_contracts is not None:
        keys = {(task.task_id, nid) for task in analysis.mapped_tasks for nid in task.nodes}
        if set(timing_contracts) != keys:
            raise ValueError('Timing contracts must cover every mapped node')
        for task in analysis.mapped_tasks:
            for nid, node in task.nodes.items():
                timing = timing_contracts[(task.task_id, nid)]
                if (timing.rta_execution_ticks != node.execution_time or
                        timing.dpr_api_ticks != node.reconfiguration_time):
                    raise ValueError('Timing contract and decoded occupancy disagree')
                if not timing.fixed_activity_bounds_applicable():
                    record.status = 'ENERGY_PENDING'
                    record.prune_reason = 'API_OCCUPANCY_ACTIVITY_MODEL_NOT_EQUIVALENT'
                    return record
    try:
        record.bounds = calculate_bound_stack_with_responses(
            analysis.mapped_tasks, power, integer_response_bounds(analysis.rta_result))
    except KeyError as exc:
        record.status = 'ENERGY_PENDING'
        record.prune_reason = str(exc)
        # Search cannot rank a mapping without a valid upper bound.
        return record
    record.status = 'BOUND_ONLY'
    return record


def exact_check(record, platform, power, budget, *, checkpoint_path=None):
    if record.bounds is None or record.rta_result is None or not record.rta_result.schedulable:
        raise ValueError('EXACT requires RTA and applicable energy bounds')
    if getattr(record,'activity_model',None) is not None:
        from .activity_energy import ActivityEvaluator
        evaluator=ActivityEvaluator.create_activity(record.energy_tasks,platform,record.energy_power,record.activity_model)
    else:
        evaluator = BudgetedEvaluator.create(record.mapped_tasks, platform, power)
    if checkpoint_path is not None and checkpoint_path.is_file():
        restored=BudgetedEvaluator.load(checkpoint_path)
        if restored.cache_key!=evaluator.cache_key:
            raise ValueError('EXACT checkpoint input mismatch')
        evaluator=restored
    result = evaluator.run(budget)
    if result.status.value == 'EXACT':
        interval = record.bounds.intersection
        if not interval.lower_mw-1e-7 <= result.long_run_average_mw <= interval.upper_mw+1e-7:
            raise RuntimeError('Energy bound excludes independently confirmed cycle; disable bound')
    return evaluator, result


def evaluate_activity_mapping(name,mapping,tasks,platform,capabilities,power,*,activity_builder,parameter_builder=None):
    """Analyze conservative demand, then evaluate a declared actual execution scenario."""
    prepared=deepcopy(tasks)
    if parameter_builder is not None:
        prepared,capabilities=parameter_builder(prepared,mapping,capabilities)
    started=perf_counter()
    analysis=analyze_static_mapping(prepared,platform,mapping,capabilities)
    record=CandidateRecord(name,dict(mapping),'RTA_UNPROVEN',analysis.schedulable,perf_counter()-started,
                           analysis.mapped_tasks,analysis.rta_result)
    if not analysis.schedulable:
        return record
    energy_tasks=deepcopy(analysis.mapped_tasks)
    resolved_power,activities=activity_builder(energy_tasks,platform,power)
    for task in energy_tasks:
        for nid,node in task.nodes.items():
            a=activities[f'{task.task_id}:{nid}']
            low_e=node.execution_time if node.minimum_execution_time is None else node.minimum_execution_time
            low_r=node.reconfiguration_time if node.minimum_reconfiguration_time is None else node.minimum_reconfiguration_time
            actual_r=a.dpr_prepare+a.dpr_transition+a.dpr_restore
            if not low_e<=a.api_ticks<=node.execution_time or not low_r<=actual_r<=node.reconfiguration_time:
                raise ValueError('Declared activity scenario lies outside RTA duration bounds')
            node.execution_time=a.api_ticks; node.reconfiguration_time=actual_r
            node.minimum_execution_time=a.api_ticks; node.minimum_reconfiguration_time=actual_r
        task.build_static_analysis()
    from .activity_energy import calculate_activity_bounds
    record.bounds=calculate_activity_bounds(energy_tasks,resolved_power,activities,integer_response_bounds(analysis.rta_result))
    record.energy_tasks=energy_tasks; record.energy_power=resolved_power; record.activity_model=activities
    record.status='BOUND_ONLY'
    return record


def physical_cycle_result(result, tick_ns):
    """Convert kernel ticks to physical ms/uJ; average mW is scale-invariant.

    The legacy kernel's *_ms/*_uj field labels are numeric tick labels when
    used by this adapter.  Export only converted values for a non-ms tick.
    """
    if tick_ns <= 0:
        raise ValueError('tick_ns must be positive')
    scale = tick_ns / 1_000_000
    return {
        'status': result.status.value,
        'cycle_start_ms': None if result.cycle_start_ms is None else result.cycle_start_ms * scale,
        'cycle_length_ms': None if result.cycle_length_ms is None else result.cycle_length_ms * scale,
        'average_power_mw': result.long_run_average_mw,
        'energy_uj': None if result.cycle_energy_uj is None else {
            key: value*scale for key,value in asdict(result.cycle_energy_uj).items()},
        'tick_ns': tick_ns,
    }


def runtime_handoff(record, platform, power, *, tick_ns, parameter_version,
                    assumptions, soft_tasks=(), capabilities=None):
    """Machine-readable Hard mapping; never authorize Soft NPU admission."""
    if record.rta_result is None or not record.rta_result.schedulable or record.bounds is None:
        raise ValueError('Handoff requires proven task model and valid energy bounds')
    from experiments.budgeted_long_term_energy.evaluator import _task_payload, _power_payload
    payload = {
        'schema': MODEL_VERSION, 'parameter_version': parameter_version,
        'tick_ns': tick_ns, 'assumptions': assumptions,
        'hard_tasks': _task_payload(record.mapped_tasks),
        'soft_task_ids': [task.task_id for task in soft_tasks],
        'soft_npu_admission': 'REQUIRES_ONLINE_SAFETY_ANALYSIS',
        'initial_rp_state': platform.get_initial_rp_state(),
        'capabilities': None if capabilities is None else [
            {'task_id': key[0], 'node_id': key[1],
             'allowed_resources': None if cap.allowed_resources is None else sorted(cap.allowed_resources),
             'parameters': {kind.value: asdict(value) for kind,value in cap.type_parameters.items()},
             'resource_overrides': {str(resource):asdict(value) for resource,value in cap.resource_parameters.items()}}
            for key,cap in sorted(capabilities.items())],
        'resources': {'cpu': platform.cpu_ids(), 'rp': platform.rp_ids(),
                      'npu': platform.npu_ids(), 'rec': platform.rec.resource_id},
        'power': _power_payload(power), 'bounds_mw': asdict(record.bounds),
        'hard_rta': {str(tid): {'response_ticks': value.worst_response_time,
                              'path_slacks_ticks': value.delta_base}
                     for tid, value in record.rta_result.task_results.items()},
    }
    payload['input_sha256'] = hashlib.sha256(json.dumps(payload, sort_keys=True, default=str).encode()).hexdigest()
    return payload
