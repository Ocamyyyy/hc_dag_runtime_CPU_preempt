"""Report existing analytic components; never tighten bounds from observations."""
from dataclasses import asdict
from ..activity_energy import activity_power
from experiments.hard_only_multi_job_trace.analytic_energy_bounds import calculate_analytic_power_bounds
from experiments.hard_only_multi_job_trace.reconfiguration_transition_bounds import (
    build_event_types_by_rp, solve_rp_transition_bound)


def components(record):
    tasks, power, activities = record.energy_tasks, record.energy_power, record.activity_model
    effective = activity_power(tasks, power, activities)
    base = calculate_analytic_power_bounds(tasks, effective)
    rows = []
    by_rp = build_event_types_by_rp(tasks, power)
    for rp in base.rp_bounds:
        events = by_rp.get(rp.resource_id, [])
        costs = []
        for old in events:
            row = []
            for new in events:
                a = activities[new.identity]
                row.append((a.dpr_prepare+a.dpr_transition/2)*old.idle_power_mw
                          +(a.dpr_restore+a.dpr_transition/2)*new.idle_power_mw)
            costs.append(row)
        transition = solve_rp_transition_bound(rp.resource_id, events, transition_costs=costs) if events else None
        rows.append({'resource': rp.resource_id,
            'configuration_utilization': rp.configuration_utilization,
            'execution_utilization': rp.execution_utilization, 'gap_utilization': rp.other_utilization,
            'execution_baseline_mw': rp.execution_baseline_mw,
            'resident_baseline_lower_mw': rp.resident_baseline_lower_mw,
            'resident_baseline_upper_mw': rp.resident_baseline_upper_mw,
            'reconfiguration_lp_lower_mw': 0. if transition is None else transition.lower_mw,
            'reconfiguration_lp_upper_mw': 0. if transition is None else transition.upper_mw,
            'fpga_dynamic_increment_mw': rp.dynamic_increment_mw})
    return {'cpu_dynamic_mw': base.cpu_dynamic_mw,
        'npu_pl_resident_and_activity_mw': base.npu_dynamic_mw,
        'fpga_dynamic_increment_mw': base.fpga_dynamic_mw,
        'rp': rows, 'total_bounds': asdict(record.bounds),
        'scope': 'Exact fixed-activity terms plus conservative component ranges; no trace-based tightening'}


def assert_cycle_components(details, cycle):
    if cycle['status'] != 'EXACT': return
    energy, duration = cycle['energy_uj'], cycle['cycle_length_ms']
    for key, energy_key in (('cpu_dynamic_mw','cpu_dynamic_uj'),
                            ('npu_pl_resident_and_activity_mw','npu_dynamic_uj'),
                            ('fpga_dynamic_increment_mw','fpga_dynamic_increment_uj')):
        if abs(details[key]-energy[energy_key]/duration) > 1e-6:
            raise RuntimeError(f'EXACT component differs from analytic fixed activity: {key}')
    for lo, hi, energy_key in (('resident_baseline_lower_mw','resident_baseline_upper_mw','fpga_resident_baseline_uj'),
                               ('reconfiguration_lp_lower_mw','reconfiguration_lp_upper_mw','fpga_reconfiguration_uj')):
        exact = energy[energy_key]/duration
        if not sum(r[lo] for r in details['rp'])-1e-6 <= exact <= sum(r[hi] for r in details['rp'])+1e-6:
            raise RuntimeError(f'EXACT component not covered: {energy_key}')
