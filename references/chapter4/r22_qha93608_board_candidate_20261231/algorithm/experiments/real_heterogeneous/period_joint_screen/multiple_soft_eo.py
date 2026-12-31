"""Bounded QHA-only multi-Soft EO workload study; no forced RM mapping."""
import argparse
from collections import Counter
from copy import deepcopy
from fractions import Fraction
import hashlib
from pathlib import Path
import traceback

from .core import scene, read, save, write_config, Chapter4Input, evaluate, facts
from .runner import search_one, name
from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping
from experiments.real_heterogeneous.pilot_validation import mixed_trace
from experiments.real_heterogeneous.eo_priority.runner import csv_rows


def workload(base, count, period, phase=7300):
    if count not in (2, 3, 4) or period <= 0:
        raise ValueError('Use two to four independent Soft EO streams')
    c = deepcopy(base)
    templates = [t for t in c['tasks'] if t['criticality'] == 'soft']
    if len(templates) != 1:
        raise ValueError('Exactly one source Soft EO contract required')
    c['tasks'] = [t for t in c['tasks'] if t['criticality'] == 'hard']
    for i in range(count):
        t = deepcopy(templates[0])
        t.update(name=f'soft_eo_{i+1}', period_ticks=period,
                 offset_ticks=(phase + i * period // count) % period)
        c['tasks'].append(t)
    c['multiple_soft_study'] = dict(count=count, period_ms=period,
        offsets_ms=[t['offset_ticks'] for t in c['tasks'] if t['criticality'] == 'soft'],
        independent_streams=True, forced_mapping=False)
    c['scenario']['tasks'] = {t['name']: {k: t[k] for k in
        ('period_ticks', 'deadline_ticks', 'offset_ticks')} for t in c['tasks']}
    return c


def offered_scenarios(config):
    # Predetermined order: least aggregate arrival load first; no energy truth.
    return sorted(((n, t) for n in config['soft_counts'] for t in config['soft_periods_ms']),
                  key=lambda x: (Fraction(x[0], x[1]), x[0], -x[1]))


def accepted(result, choice, target):
    completed = Counter(e['task_id'] for e in result['soft_completions'])
    hard_completed = {e['task_id'] for e in result['hard_completions']}
    return (result['ticks'] >= target and not result['hard_misses'] and
        {0, 1} <= hard_completed and
        all(completed[t.task_id] > 0 for t in choice['tasks']) and
        result['rm_compute_instances_started'].get('ImageMake', 0) > 0 and
        sum(result['rm_switches_between_compute_instances'].values()) > 0)


def final_search_winner(results, budget):
    if any(r.get('search_unique', 0) != budget for r in results):
        raise ValueError('A planned QHA search has not completed its unique-candidate budget')
    eligible = [r for r in results if r.get('winner') and r['winner']['rta_pass']]
    return min(eligible, key=lambda r: (r['winner']['upper_mw'], r['seed'])) if eligible else None


def run(config_path, source_search, output, *, dry_run=False, resume=False,
        ticks=None, wall_seconds=None, fresh_qha=False):
    config = read(config_path)
    source_search = Path(source_search).resolve()
    source = read(source_search / 'summary.json')
    if source['method'] != 'QHA' or not source.get('winner'):
        raise ValueError('An existing completed QHA search winner is required')
    p = config['scene']
    base = scene(p['eo_period_ms'], p['sar_period_ms'],
        eo_deadline=p['eo_deadline_ms'], sar_deadline=p['sar_deadline_ms'])
    source_model = Chapter4Input(source_search.parents[2] / 'cases' / source['scene'] / 'input.json')
    if [(t.period, t.deadline, t.phase) for t in source_model.hard_tasks] != [
            (p['eo_period_ms'], p['eo_deadline_ms'], 0),
            (p['sar_period_ms'], p['sar_deadline_ms'], 0)]:
        raise ValueError('Source QHA Hard task periods/deadlines differ')
    target = config['runtime_ticks'] if ticks is None else ticks
    wall = config['runtime_wall_seconds'] if wall_seconds is None else wall_seconds
    if target <= 0 or wall <= 0:
        raise ValueError('Positive finite simulation budgets required')
    context = dict(config=config, source_summary_sha256=hashlib.sha256(
        (source_search/'summary.json').read_bytes()).hexdigest(),
        program_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        ticks=target, wall_seconds=wall, fresh_qha=fresh_qha)
    print(f'PLAN | QHA only | {str(len(config["search_seeds"])) + " complete fresh searches" if fresh_qha else "reuse existing QHA final winner"} | '
          f'{len(offered_scenarios(config))} nominal cases | at most {config["max_trace_attempts"]} traces | '
          f'{target} ticks each | stop at first actual ImageMake acceptance', flush=True)
    if dry_run:
        return
    output = Path(output).resolve()
    if output.exists():
        if not resume:
            raise FileExistsError('Use a new output directory or --resume')
        if read(output/'manifest.json') != context:
            raise ValueError('Resume context changed')
    output.mkdir(parents=True, exist_ok=True)
    save(output/'manifest.json', context)
    if fresh_qha:
        case = output/'cases'/source['scene']; case.mkdir(parents=True, exist_ok=True)
        write_config(case/'input.json', base)
        results = []
        for index, seed in enumerate(config['search_seeds'], 1):
            result = search_one(config, output, source['scene'], method='QHA', seed=seed,
                run_label=f'[QHA {index:03d}/{len(config["search_seeds"]):03d}]')
            results.append(result)
            save(output/'qha_runs.json', results)
        source = final_search_winner(results, config['search_unique_budget'])
        if source is None:
            save(output/'summary.json', dict(status='NO_RTA_PROVEN_QHA_WINNER', searches=results))
            return
        print(f'ALL QHA SEARCHES COMPLETE | Final seed {source["seed"]} | '
              f'Upper {source["winner"]["upper_mw"]} | now evaluate Soft workloads', flush=True)
    mapping = {tuple(map(int, k.split(':'))): v for k, v in source['winner']['mapping'].items()}
    save(output/'qha_source.json', source)
    rows = []; attempts = 0; found = None
    for i, (count, period) in enumerate(offered_scenarios(config), 1):
        label = f'n{count}_t{period}'
        folder = output/label; folder.mkdir(exist_ok=True)
        write_config(folder/'input.json', workload(base, count, period, config['base_offset_ms']))
        model = Chapter4Input(folder/'input.json')
        record = evaluate(model, mapping, 'QHA_HARD_WINNER')
        if not record.rta_schedulable or record.bounds is None:
            raise ValueError('Rebuilt QHA Hard mapping lost RTA or valid bounds')
        best, alternatives = choose_soft_mapping(record.mapped_tasks, model.soft_tasks,
            model.platform, {k: v for k, v in model.capabilities.items() if k[0] >= 2})
        implementations = [{'task_id': t.task_id, 'node_id': n.node_id,
            'type': n.node_type.value, 'resource': n.mapped_resource, 'rm': n.bitstream}
            for t in best['tasks'] for n in t.nodes.values()]
        image = any(n['rm'] == 'ImageMake' for n in implementations)
        row = dict(case=label, soft_count=count, period_ms=period,
            offsets_ms=[t.phase for t in model.soft_tasks],
            choice=best['id'], max_nominal_load=float(best['key'][0]),
            nominal_imagemake=image, status='NO_NOMINAL_IMAGEMAKE',
            implementations=implementations, hard=facts(record, model))
        save(folder/'soft_selection.json', dict(selected=row, alternatives=[
            dict(id=a['id'], loads={k: str(v) for k, v in a['loads'].items()},
                 key=[str(v) for v in a['key']]) for a in alternatives]))
        print(f'[CASE {i:02d}/{len(offered_scenarios(config)):02d}] {label} | '
              f'Offsets {row["offsets_ms"]} | Natural ImageMake {image}', flush=True)
        if image and attempts < config['max_trace_attempts']:
            attempts += 1
            try:
                if (folder/'mixed_runtime.json').exists() and read(folder/'mixed_runtime.json')['ticks'] >= target:
                    result = read(folder/'mixed_runtime.json')
                    print(f'[SKIP] {label} completed trace', flush=True)
                else:
                    result, _ = mixed_trace(record, model, folder, target, wall_seconds=wall,
                        progress_callback=lambda e: print(
                            f'[TRACE {attempts}/{config["max_trace_attempts"]}] {label} | '
                            f'Tick {e["ticks"]}/{e["target"]} | '
                            f'Hard {e["hard_completed"]} Soft {e["soft_completed"]}', flush=True))
                row.update(status='ACCEPTED_FINITE_TRACE' if accepted(result, best, target)
                    else ('INCOMPLETE_WALL_BUDGET' if result['ticks'] < target else 'NOT_ACCEPTED'),
                    ticks=result['ticks'], rm_starts=result['rm_compute_instances_started'],
                    switches=result['rm_switches_between_compute_instances'],
                    soft_completed=len(result['soft_completions']),
                    soft_completed_by_task=dict(Counter(e['task_id'] for e in result['soft_completions'])),
                    soft_requests=len(result['soft_release_attempts']),
                    soft_dropped=result['soft_dropped_jobs'],
                    hard_completed=len(result['hard_completions']), hard_misses=len(result['hard_misses']),
                    rec_count=result['rec_operations_started'], reuse=result['soft_reuse_batches'],
                    wall_seconds=result['seconds'])
            except Exception as exc:
                (folder/'error.log').write_text(traceback.format_exc(), encoding='utf-8')
                row.update(status='ERROR', error=f'{type(exc).__name__}: {exc}')
        rows.append(row)
        if row['status'] == 'ACCEPTED_FINITE_TRACE':
            found = label
        save(output/'summary.json', dict(status='FOUND' if found else 'NOT_YET_FOUND',
            selected_case=found, rows=rows, traces_attempted=attempts,
            scope='Hard-only QHA upper-bound winner; Soft nominal min-max load selection; '
                  'mixed finite trace, not long-term EXACT; not an energy-optimal Soft workload'))
        csv_rows(output/'cases.csv', rows)
        if found:
            print(f'FOUND | {label} | Actual RM {row["rm_starts"]} | stop without expanding workload', flush=True)
            return rows
    summary = read(output/'summary.json')
    summary['status'] = 'BUDGET_EXHAUSTED_NO_ACCEPTED_CASE'
    save(output/'summary.json', summary)
    return rows


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--config', type=Path, default=Path(__file__).with_name('multiple_soft_config.json'))
    p.add_argument('--source-search', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--dry-run', action='store_true'); p.add_argument('--resume', action='store_true')
    p.add_argument('--fresh-qha', action='store_true')
    p.add_argument('--ticks', type=int); p.add_argument('--wall-seconds', type=float)
    a = p.parse_args()
    run(a.config, a.source_search, a.output, dry_run=a.dry_run, resume=a.resume,
        ticks=a.ticks, wall_seconds=a.wall_seconds, fresh_qha=a.fresh_qha)


if __name__ == '__main__':
    main()
