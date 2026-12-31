"""Small bounded scene preparation using the unchanged Chapter-4 algorithms."""
import argparse
from copy import deepcopy
from dataclasses import asdict
from fractions import Fraction
from functools import partial
import json
from math import ceil, lcm, isfinite
from pathlib import Path
from time import perf_counter

from src.model import NodeType
from .inputs import Chapter4Input
from .pilot_delivery import build_config, read
from .algorithm import evaluate_activity_mapping, exact_check, physical_cycle_result

ROOT = Path(__file__).with_name('pilot_20261227')


def save(path, value):
    def finite(v):
        if isinstance(v, float) and not isfinite(v): return None
        if isinstance(v, dict): return {k: finite(w) for k, w in v.items()}
        if isinstance(v, (list, tuple)): return [finite(w) for w in v]
        return v
    path = Path(path); path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(finite(value), indent=2, ensure_ascii=False, default=str, allow_nan=False), encoding='utf-8')


def scenario(period, *, restricted=False, soft_ratio=2, asynchronous=False):
    return {'status': 'PROPOSED_MODEL_SCENARIO_NOT_FROZEN_APPLICATION_REQUIREMENT',
            'hard_eo_workload': {'max_candidates': 8192 if restricted else 25200,
                                 'integer_boxes_qualified': restricted},
            'tasks': {name: {'period_ticks': period if name != 'soft_eo' else max(1, period//soft_ratio),
                            'deadline_ticks': period if name != 'soft_eo' else None,
                            'offset_ticks': (period//8*index if asynchronous else 0)}
                      for index, name in enumerate(('hard_sar', 'hard_eo', 'soft_eo'))}}


def write_config(path, value):
    """Use relative source references so the committed handoff is portable."""
    import os
    value = deepcopy(value)
    for source in value['sources']:
        source['path'] = Path(os.path.relpath(source['path'], Path(path).parent)).as_posix()
    for task in value['tasks']:
        task['graph_contract']['path'] = Path(os.path.relpath(task['graph_contract']['path'], Path(path).parent)).as_posix()
    save(path, value)


def reference_mapping(model, mode):
    mapping = {}; loads = {rid: 0 for rid in model.platform.all_resource_ids()}
    for key, cap in sorted(model.capabilities.items()):
        if key[0] >= len(model.hard_tasks):
            continue
        options = sorted(cap.allowed_resources)
        def parameters(rid):
            kind = NodeType.CPU if rid in model.platform.cpus else NodeType.FPGA if rid in model.platform.rps else NodeType.NPU
            p = cap.parameters_for(kind, rid)
            return p.execution_time + p.reconfiguration_time
        if mode == 'cpu_first':
            options = [r for r in options if r in model.platform.cpus] or options
        elif mode == 'fpga_first':
            options = [r for r in options if r in model.platform.rps] or options
        if mode == 'energy_proxy':
            table = model.search_power().local_energy_proxy_uj[f'{key[0]}:{key[1]}']
            selected = min(options, key=lambda rid: (table[rid], loads[rid], rid))
        else:
            selected = min(options, key=lambda rid: (parameters(rid), loads[rid], rid))
        mapping[key] = selected; loads[selected] += parameters(selected)
    return mapping


def evaluate(model, mapping, name):
    caps = {k: v for k, v in model.capabilities.items() if k[0] < len(model.hard_tasks)}
    return evaluate_activity_mapping(name, mapping, model.hard_tasks, model.platform, caps,
                                    model.search_power(), activity_builder=model.power_and_activities,
                                    parameter_builder=model.parameter_builder)


def describe(record, model):
    result = {'candidate': record.candidate, 'status': record.status, 'rta_feasible': record.rta_schedulable,
              'mapping': {f'{k[0]}:{k[1]}': rid for k, rid in record.mapping.items()},
              'energy': None, 'tasks': []}
    if record.bounds:
        result['energy'] = {'lower_mw': record.bounds.intersection.lower_mw,
                            'upper_mw': record.bounds.intersection.upper_mw, 'status': 'BOUND_ONLY'}
    if record.mapped_tasks:
        for task in record.mapped_tasks:
            task_result = record.rta_result.task_results[task.task_id]
            response = task_result.worst_response_time
            result['tasks'].append({'task': task.task_id, 'critical_path_ticks': max(task.path_length(p) for p in task.enumerate_source_to_sink_paths()),
                'response_ticks': response if response != float('inf') else None,
                'deadline_ticks': task.deadline, 'period_ticks': task.period,
                'demand_ticks': {str(r): sum(n.occupancy_time() for n in task.nodes.values() if n.mapped_resource == r)
                                  for r in model.platform.all_resource_ids()},
                'rec_ticks': sum(n.reconfiguration_time for n in task.nodes.values()),
                'paths': {str(pid): asdict(path) for pid, path in task_result.path_results.items()}})
    return result


def prepare_and_scan(output, *, scan=True):
    if output.exists():
        raise FileExistsError(output)
    output.mkdir(parents=True)
    power = read(ROOT/'power_assumptions.json')
    rows = []
    for restricted in (False, True):
        initial = build_config(ROOT/'contracts', scenario(10_000_000, restricted=restricted), power)
        path = output/f'probe_{restricted}.json'; write_config(path, initial)
        model = Chapter4Input(path)
        # Work-based common period grid; no arbitrary mutually-prime periods.
        fastest = reference_mapping(model, 'time_first')
        total = sum(model.capabilities[k].parameters_for(
            NodeType.CPU if rid < 2 else NodeType.FPGA if rid in (10, 11) else NodeType.NPU, rid).execution_time
                    for k, rid in fastest.items())
        # One-second aligned grid. These are proposed scenarios, not requirements.
        quantum = 1_000_000_000//model.config['tick_ns']
        base = max(quantum, ceil(total/quantum)*quantum)
        for label, multiplier in (('relaxed', 4), ('moderate', 2), ('tight', 1)):
            period = base*multiplier
            config = build_config(ROOT/'contracts', scenario(period, restricted=restricted), power)
            target = output/f'{label}_{"restricted8192" if restricted else "full25200"}.json'
            write_config(target, config)
            m = Chapter4Input(target)
            for mode in ('cpu_first', 'time_first', 'energy_proxy', 'fpga_first'):
                if not scan:
                    continue
                started = perf_counter()
                print(f'SCENE {target.stem} | {mode}', flush=True)
                record = evaluate(m, reference_mapping(m, mode), mode)
                row = describe(record, m)
                row.update(scene=target.stem, seconds=perf_counter()-started,
                           hyperperiod_ticks=lcm(*(t.period for t in m.hard_tasks)),
                           input_path=str(target), model_only=True)
                rows.append(row)
                save(output/'scene_results.json', rows)
    return rows


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--prepare-only', action='store_true')
    args = parser.parse_args()
    rows = prepare_and_scan(args.output, scan=not args.prepare_only)
    print(f'Prepared scene grid; analyzed {len(rows)} reference candidates', flush=True)


if __name__ == '__main__':
    main()
