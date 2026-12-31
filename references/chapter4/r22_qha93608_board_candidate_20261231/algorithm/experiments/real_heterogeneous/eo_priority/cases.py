"""Priority-only application variants; mappings use stable external identities."""
from copy import deepcopy
import hashlib
import json
from pathlib import Path

from ..inputs import Chapter4Input
from ..pilot_scenarios import ROOT as PILOT, read, save, write_config, evaluate, describe
from ..pilot_scenarios import reference_mapping

ROOT = Path(__file__).resolve().parent
BASE = PILOT/'scenes/npu_blocking_model.json'
OLD_WINNER = PILOT/'results/integrated/runtime_interface.json'


def parameter_signature(config):
    """Everything except the explicitly varied release/priority requirements."""
    value = {k: config[k] for k in ('resources', 'initial_rp', 'rp_rm_power',
             'npu_pl_resident_mw', 'tick_ns', 'phase_power_model', 'power_provenance', 'assumptions')}
    value['tasks'] = {t['name']: {'nodes': t['nodes'], 'edges': t['edges']}
                      for t in config['tasks']}
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode()).hexdigest()


def derive_config(source=BASE, *, eo_first=True, eo_deadline_ms=120000, soft_period_ms=60000,
                  period_profile=None, hard_periods_ms=None):
    source = Path(source).resolve(); c = read(source)
    period_profile = period_profile or c.get('priority_study', {}).get('period_profile', 'ALIGNED')
    if period_profile not in ('ALIGNED', 'COPRIME_MS', 'CUSTOM_COPRIME'):
        raise ValueError('Unknown period profile')
    hard_periods_ms = hard_periods_ms or c.get('priority_study',{}).get('hard_periods_ms')
    if hard_periods_ms is None:
        if period_profile == 'CUSTOM_COPRIME': raise ValueError('Explicit Hard periods required')
        hard_periods_ms = {'hard_eo':120007,'hard_sar':120011} if period_profile=='COPRIME_MS' else {'hard_eo':120000,'hard_sar':120000}
    if set(hard_periods_ms) != {'hard_eo','hard_sar'} or any(not isinstance(v,int) or v<=0 for v in hard_periods_ms.values()):
        raise ValueError('Hard periods must be explicit positive integer milliseconds')
    soft = next(t for t in c['tasks'] if t['name'] == 'soft_eo')
    if soft_period_ms*1_000_000 <= soft['offset_ticks']*c['tick_ns']:
        raise ValueError('Soft period must exceed the preserved 7.3 s Offset; never reduce Offset modulo T')
    if not 0 < eo_deadline_ms <= hard_periods_ms['hard_eo']:
        raise ValueError('EO deadline must be positive and no greater than its period')
    frozen = parameter_signature(c)
    for entry in c['sources']:
        entry['path'] = str((source.parent/entry['path']).resolve())
    for task in c['tasks']:
        task['graph_contract']['path'] = str((source.parent/task['graph_contract']['path']).resolve())
        if task['name'] == 'hard_eo':
            task['priority'] = 0 if eo_first else 1
            task['period_ticks'] = hard_periods_ms['hard_eo']*1_000_000//c['tick_ns']
            task['deadline_ticks'] = eo_deadline_ms*1_000_000//c['tick_ns']
        elif task['name'] == 'hard_sar':
            task['priority'] = 1 if eo_first else 0
            task['period_ticks'] = hard_periods_ms['hard_sar']*1_000_000//c['tick_ns']
        else: task['period_ticks'] = soft_period_ms*1_000_000//c['tick_ns']
    c['priority_study'] = {'eo_first': eo_first, 'eo_deadline_ms': eo_deadline_ms,
        'soft_period_ms': soft_period_ms, 'period_profile': period_profile,
        'hard_periods_ms': hard_periods_ms,
        'frozen_parameter_signature': frozen,
        'priority_semantics': 'smaller task_id == priority is higher; Chapter4Input reindexes by priority',
        'base_config': 'experiments/real_heterogeneous/pilot_20261227/scenes/npu_blocking_model.json'}
    for t in c['tasks']:
        c['scenario']['tasks'][t['name']].update({k: t[k] for k in ('period_ticks', 'deadline_ticks', 'offset_ticks')})
    assert parameter_signature(c) == frozen
    return c


def named_from_interface(interface):
    names = [t['name'] for t in sorted((t for t in interface['task_contracts'] if t['criticality'] == 'hard'),
                                     key=lambda t: t['priority'])]
    result = {}
    for task in interface['hard_tasks']:
        tid = task['id']
        for node in task['nodes']:
            external = interface['external_node_ids'][f'{tid}:{node["id"]}']
            result[(names[tid], external)] = node['map']
    return result


def named_mapping(model, named):
    expected = {(model.task_names[tid], name): key for key, name in model.external_ids.items()
                for tid in [key[0]] if model.tasks[tid].is_hard()}
    if set(expected) != set(named): raise ValueError('Mapping external identities do not match this task set')
    mapping = {expected[key]: rid for key, rid in named.items()}
    if any(rid not in model.capabilities[key].allowed_resources for key, rid in mapping.items()):
        raise ValueError('Mapping violates unchanged capabilities')
    return mapping


def baseline_mapping(model):
    return named_mapping(model, named_from_interface(read(OLD_WINNER)))


def fast_coverage_mapping(model):
    """Seed coverage with the shortest legal API occupancy for each RM.

    This is an explicit constrained reference, not an altered capability or
    duration. It uses no trace or independent validation power.
    """
    mapping = reference_mapping(model, 'time_first')
    for rid, rm in ((10, 'FFT'), (10, 'NMS'), (11, 'M2'), (11, 'ImageMake')):
        options = []
        for key, definition in model.definitions.items():
            if not model.tasks[key[0]].is_hard(): continue
            implementation = definition['implementations'].get(str(rid), {})
            if implementation.get('rm') == rm:
                options.append((implementation['execution_upper']+implementation['dpr_upper'], key))
        if not options: raise ValueError(f'No legal implementation for coverage {rid}/{rm}')
        mapping[min(options)[1]] = rid
    return mapping


def three_rm_reference(model):
    """Hard FFT/M2/NMS; ImageMake may be supplied by balanced Soft EO.

    Four-RM coverage is a workload property, not necessarily a Hard-only property.
    No Soft choice is forced here: its nominal load optimizer must select it.
    """
    mapping = fast_coverage_mapping(model)
    for key, name in model.external_ids.items():
        if model.task_names[key[0]]=='hard_eo' and name.startswith('ImageMake'):
            cap = model.capabilities[key]
            mapping[key] = min(model.platform.cpu_ids(), key=lambda rid: (
                cap.resource_parameters[rid].execution_time,rid))
    return mapping


def prepare(output, *, period_profile='ALIGNED'):
    output = Path(output)
    if output.exists(): raise FileExistsError(output)
    output.mkdir(parents=True)
    paths = []
    for first in (False, True):
        for deadline in (120000, 60000, 30000):
            path = output/f'{"eo" if first else "sar"}_first_d{deadline//1000}.json'
            write_config(path, derive_config(eo_first=first, eo_deadline_ms=deadline, period_profile=period_profile))
            paths.append(path)
    return paths


def screen(configs, output):
    rows = []
    for config in configs:
        model = Chapter4Input(config)
        candidates = [(label, named_mapping(model, named_from_interface(read(interface)))) for label, interface in (
            ('previous_coverage_winner', OLD_WINNER),
            ('previous_unconstrained_winner', PILOT/'results/restricted_unconstrained/runtime_interface.json'))]
        candidates.append(('fast_coverage_reference', fast_coverage_mapping(model)))
        for label, mapping in candidates:
            record = evaluate(model, mapping, label)
            row = describe(record, model)
            row.update(case=Path(config).stem, config=str(config),
                       task_names=model.task_names, requirements=model.config['priority_study'])
            rows.append(row)
            save(output, rows)
            print(f'RTA SCREEN {Path(config).stem} | {label} | {record.status} | '
                  f'RTA {record.rta_schedulable}', flush=True)
    return rows
