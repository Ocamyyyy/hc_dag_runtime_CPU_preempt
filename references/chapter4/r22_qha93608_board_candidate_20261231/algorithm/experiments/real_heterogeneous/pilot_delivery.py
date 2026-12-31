"""Pinned observed-pilot import; never interprets observations as proven WCET.

No external code is executed. Power and activity assumptions are separate from
the hashed timing delivery. Historic TEST_ONLY fixtures are deliberately untouched.
"""
from copy import deepcopy
from fractions import Fraction
import hashlib
import json
from pathlib import Path

VERSION = 'dagtest-rt-v1-pilot-20261227-r1'
APPS = ('hard_sar', 'hard_eo', 'soft_eo')
RESOURCES = {'CPU0': 0, 'CPU1': 1, 'RP0': 10, 'RP1': 11, 'NPU': 20}
COUNTS = {'hard_sar': (31, 36), 'hard_eo': (8, 8), 'soft_eo': (6, 5)}


def read(path):
    return json.loads(Path(path).read_text(encoding='utf-8'))


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def snapshot(root, destination):
    """Copy only task/parameter contracts; no models, bitstreams or raw traces."""
    root, destination = Path(root), Path(destination)
    manifest = read(root/'MANIFEST.json')
    if manifest['version'] != VERSION:
        raise ValueError('Unexpected delivery version')
    names = ['optimizer_parameters.json', 'workload_and_environment_contract.json',
             'dpr_parameters.json', 'dpr_statistics.json', 'dpr_transition_observations.json',
             'dpr_capabilities.json', 'timing_components.json', 'acceptance_audit.json']
    for app in APPS:
        names += [f'{app}/{name}.json' for name in
                  ('graph', 'node_capabilities', 'backend_contract', 'buffer_contracts')]
    if destination.exists():
        raise FileExistsError(destination)
    # Verify every selected source before writing anything.
    for name in names:
        if digest(root/name) != manifest['files'][name]['sha256']:
            raise ValueError(f'Delivery hash mismatch: {name}')
    destination.mkdir(parents=True)
    for name in names:
        target = destination/name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((root/name).read_bytes())
    provenance = {'version': VERSION, 'source_root': str(root),
                  'files': {name: digest(root/name) for name in names}}
    (destination/'provenance.json').write_text(json.dumps(provenance, indent=2), encoding='utf-8')
    return provenance


def verify(root):
    root = Path(root)
    provenance = read(root/'provenance.json')
    if provenance['version'] != VERSION:
        raise ValueError('Unexpected snapshot version')
    for name, expected in provenance['files'].items():
        if digest(root/name) != expected:
            raise ValueError(f'Snapshot hash mismatch: {name}')
    return provenance


def ticks(ns, tick_ns):
    if not isinstance(ns, int) or ns < 0 or not isinstance(tick_ns, int) or tick_ns <= 0:
        raise ValueError('Expected nonnegative integer ns and positive integer tick')
    return (ns + tick_ns - 1)//tick_ns


def eligible(entry, graph_node, workload):
    if entry['status'] != 'OBSERVED_VALID':
        return False
    admission = entry.get('input_admission')
    if admission:
        # An explicit workload restriction is required, never inferred from a
        # fast measured FPGA sample. Coordinate/area qualification is separate.
        if workload.get('max_candidates', 25200) > admission['max_candidates']:
            return False
        if not workload.get('integer_boxes_qualified', False):
            return False
    return True


def build_config(root, scenario, power, *, tick_ns=100_000, active_fraction=Fraction(1, 2)):
    """Generate a conditional fixed-duration model, not a board-ready contract.

    active_fraction is a sensitivity scenario, NOT a measured or proven interval.
    DPR phase proportions use observed mean prepare/load/restore normalized to
    the empirical API budget; the normalization is an explicit model assumption.
    """
    root = Path(root).resolve()
    provenance = verify(root)
    parameters = read(root/'optimizer_parameters.json')
    by_key = {p['parameter_key']: p for p in parameters['parameter_classes']}
    dpr = {(p['resource'], p['RM']): p for p in parameters['DPR']}
    phases = read(root/'dpr_statistics.json')
    fraction = Fraction(active_fraction)
    if not 0 < fraction <= 1:
        raise ValueError('Activity fraction must be explicit and in (0,1]')
    result = {'schema': 'chapter4-platform-input-v1', 'parameter_status': 'ENGINEERING_ASSUMPTION',
              'model_version': 'observed-pilot-fixed-duration-v1', 'tick_ns': tick_ns,
              'phase_power_model': 'OLD_IDLE_LINEAR_TRANSITION_NEW_IDLE',
              'shared_interference_accounting': 'ISOLATED',
              'deployment_status': 'MODEL_ONLY_NOT_DEPLOYMENT_APPROVED',
              'resources': {'cpu': [0, 1], 'rp': [10, 11], 'npu': [20], 'rec': 99, 'control_cpu': [2]},
              'logical_to_measurement_cpu': {'0': 0, '1': 1, 'control': 2},
              'mainline2_physical_cpu_binding': 'REQUIRES_BACKEND_CONFIRMATION',
              'initial_rp': deepcopy(power['initial_rp']), 'rp_rm_power': deepcopy(power['rp_rm_power']),
              'npu_pl_resident_mw': {'20': power['npu_resident_mw']},
              'sources': [{'path': str(root/name), 'sha256': sha} for name, sha in provenance['files'].items()],
              'assumptions': ['Empirical all-observed maximum plus 25 percent; NOT proven WCET.',
                  'Fixed durations at rounded conservative budgets; not a variable-duration proof.',
                  'Resource-parallel MODEL; current backend DEVICE_IO_LOCK serializes device calls.',
                  'DDR, control-core, notification, model switching and buffer lease costs not certified.',
                  'SAR mixed-chain numeric equivalence and FFT after heterogeneous DPR not established.',
                  'Target-only DPR budget across unmeasured transitions is a MODEL assumption.',
                  'NPU power covers PL support only, not full NPU silicon.',
                  f'FPGA/NPU activity fraction {fraction} is a sensitivity assumption, not measurement.',
                  'DPR observed phase proportions rescaled to empirical API budget; not measured activity.'],
              'scenario': deepcopy(scenario), 'power_provenance': deepcopy(power['provenance']), 'tasks': []}
    for tid, app in enumerate(APPS):
        graph = read(root/app/'graph.json')
        if (len(graph['nodes']), len(graph['edges'])) != COUNTS[app] or graph['version'] != VERSION:
            raise ValueError('Graph version/count mismatch')
        entries = read(root/app/'node_capabilities.json')['entries']
        task = {'name': app, 'criticality': 'hard' if tid < 2 else 'soft', 'priority': tid,
                **deepcopy(scenario['tasks'][app]), 'max_active_jobs': 3,
                'graph_contract': {'path': str(root/app/'graph.json'), 'sha256': digest(root/app/'graph.json')},
                'nodes': [], 'edges': [[e['source'], e['target']] for e in graph['edges']]}
        for node in graph['nodes']:
            implementations = {}
            for entry in entries:
                if entry['node_id'] != node['id'] or not eligible(entry, node, scenario.get('hard_eo_workload', {})):
                    continue
                p = by_key[entry['parameter_key']]
                rid = RESOURCES[entry['resource']]
                kind = 'cpu' if rid < 2 else 'fpga' if rid in (10, 11) else 'npu'
                e = ticks(p['proposed_scheduling_demand_ns'], tick_ns)
                implementation = {'kind': kind, 'execution_upper': e, 'execution_lower': e,
                    'mean_execution_ns': p['statistics']['mean_ns'], 'parameter_key': entry['parameter_key'],
                    'bound_basis': 'conditional observed 1.25 budget; fixed-duration model',
                    'activity_basis': 'CPU service' if kind == 'cpu' else f'explicit activity fraction {fraction}',
                    'power_basis': power['provenance'],
                    'activity': {'api_ticks': e, 'compute_intervals': [[0, e if kind == 'cpu' else max(1, e*fraction.numerator//fraction.denominator)]]}}
                if kind == 'fpga':
                    rm = ('FFT' if rid == 10 else 'M2') if app == 'hard_sar' else ('NMS' if rid == 10 else 'ImageMake')
                    r = ticks(dpr[(entry['resource'], rm)]['proposed_scheduling_demand_ns'], tick_ns)
                    weights = {v['component']: Fraction(str(v['mean_ns'])) for v in phases
                               if v['resource'] == entry['resource'] and v['target_RM'] == rm}
                    total = sum(weights[k] for k in ('prepare_ns', 'load_ns', 'restore_ns'))
                    prepare = int(r*weights['prepare_ns']/total)
                    transition = int(r*weights['load_ns']/total)
                    implementation.update(rm=rm, dpr_upper=r, dpr_lower=r)
                    implementation['activity'].update(prepare=prepare, transition=transition, restore=r-prepare-transition)
                else:
                    implementation['compute_power_mw'] = power['cpu_mw' if kind == 'cpu' else 'npu_increment_mw']
                implementations[str(rid)] = implementation
            if not implementations:
                raise ValueError(f'No eligible implementation for {app}:{node["id"]}')
            task['nodes'].append({'id': node['id'], 'implementations': implementations,
                                  'original_node_contract': node})
        if tid == 2:
            # Soft CPU instances are assigned online. Use the maximum measured
            # CPU implementation budget on BOTH workers, never the first entry.
            for node in task['nodes']:
                cpus = [i for i in node['implementations'].values() if i['kind'] == 'cpu']
                if cpus:
                    upper = max(i['execution_upper'] for i in cpus)
                    for i in cpus:
                        i['execution_upper'] = i['execution_lower'] = upper
                        i['activity'] = {'api_ticks': upper, 'compute_intervals': [[0, upper]]}
                        i['bound_basis'] += '; Soft online CPU uses maximum over both workers'
        result['tasks'].append(task)
    return result
