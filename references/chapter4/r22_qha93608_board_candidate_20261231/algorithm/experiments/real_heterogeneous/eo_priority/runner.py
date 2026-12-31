"""Fourth-chapter priority comparison, using the frozen search/RTA/runtime.

Only explicit commands execute searches. Resume skips completed runs, replays
an interrupted seeded search through its candidate cache, and truly resumes the
existing EXACT state. An interrupted mixed trace is explicitly rerun, not
misrepresented as state continuation.
"""
import argparse
from copy import deepcopy
import csv
from dataclasses import asdict
from itertools import product
from functools import reduce
from operator import mul
import hashlib
import json
from math import gcd, lcm
import pickle
from pathlib import Path
from time import perf_counter
import traceback

from experiments.joint_energy_mapping_optimization.batch_suite.qha_search import run_mapping_search
from experiments.joint_energy_mapping_optimization.optimizer import CandidateRecord
from ..inputs import Chapter4Input
from ..pilot_scenarios import read, save, write_config, evaluate, describe, reference_mapping
from ..pilot_validation import covers, mixed_trace, finalize_interface
from ..algorithm import exact_check, physical_cycle_result, runtime_handoff
from ..soft_mapping import choose_soft_mapping
from .cases import ROOT, BASE, derive_config, parameter_signature, fast_coverage_mapping, baseline_mapping
from .metrics import components, assert_cycle_components


def csv_rows(path, rows):
    if not rows:
        Path(path).write_text('',encoding='utf-8')
        return
    fields = list(dict.fromkeys(key for row in rows for key in row))
    with Path(path).open('w', encoding='utf-8-sig', newline='') as stream:
        writer = csv.DictWriter(stream, fields); writer.writeheader()
        writer.writerows({k: json.dumps(v, ensure_ascii=False) if isinstance(v, (dict, list, tuple)) else v
                         for k, v in row.items()} for row in rows)


def code_digest():
    repo = Path(__file__).resolve().parents[3]
    paths = [*(repo/'src').glob('*.py'), *(repo/'experiments/real_heterogeneous').rglob('*.py'),
             repo/'experiments/joint_energy_mapping_optimization/qha_fixed_mapping.py',
             repo/'experiments/joint_energy_mapping_optimization/batch_suite/qha_search.py',
             repo/'experiments/budgeted_long_term_energy/evaluator.py',
             repo/'experiments/real_heterogeneous/activity_energy.py']
    return {p.relative_to(repo).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(set(paths))}


def progress(label, event):
    if event['event'] == 'qha_generation':
        s = event['statistic']
        generation = s['generation']+1
        phase = 'BUDGET_FILL' if generation > event['configured_iterations'] else 'GENERATION'
        print(f'{label} {phase} {generation}/{event["configured_iterations"]} | '
              f'Unique {s["cumulative_unique_candidates"]}/{event["unique_budget"]} | '
              f'RTA {s["cumulative_rta_feasible_candidates"]} | Upper {s["historical_best_score"]}', flush=True)
    else:
        print(f'{label} {event["event"].upper()} | Unique {event["unique_candidates"]}/{event["unique_budget"]} | '
              f'Best U {event["best_score"]} | Stop {event.get("reason", "")}', flush=True)


def interface_for(record, model, choice, cycle, selection=None):
    value = runtime_handoff(record, model.platform, record.energy_power,
        tick_ns=model.config['tick_ns'], parameter_version=model.input_sha256,
        assumptions=model.config['assumptions'], soft_tasks=choice['tasks'], capabilities=model.capabilities)
    value.update(deployment_status='MODEL_ONLY_NOT_DEPLOYMENT_APPROVED',
        task_contracts=deepcopy(model.config['tasks']), sources=deepcopy(model.sources),
        external_node_ids={f'{tid}:{nid}': name for (tid, nid), name in model.external_ids.items()},
        soft_npu_admission='UNIFIED_WAIT_WINDOW_RESERVATION_V1', long_term_energy=cycle,
        power_assumptions=model.config['power_provenance'], priority_study=model.config['priority_study'],
        soft_tasks=[{'task_id': t.task_id, 'period_ticks': t.period, 'offset_ticks': t.phase,
            'nodes': [{'node_id': n.node_id, 'type': n.node_type.value, 'resource': n.mapped_resource,
                       'execution_ticks': n.execution_time, 'reconfiguration_ticks': n.reconfiguration_time,
                       'bitstream': n.bitstream, 'predecessors': sorted(n.predecessors)} for n in t.nodes.values()]}
                    for t in choice['tasks']])
    value['optimization_scope'] = 'Hard-only long-term power upper bound; Soft mapping uses nominal load balance'
    if selection is not None: value['selection_provenance'] = selection
    return finalize_interface(value, record, model)


def trace_metrics(folder, model):
    mixed = read(folder/'mixed_runtime.json'); trace = read(folder/'runtime_trace.json')
    busy = {str(r): sum(t['end']-t['start'] for t in trace if t['resource'] == r and t['label'] is not None)
            for r in [*model.platform.all_resource_ids(), model.platform.rec.resource_id]}
    mixed['resource_busy_ticks'] = busy
    mixed['resource_utilization'] = {r: None if mixed['ticks'] == 0 else work/mixed['ticks'] for r, work in busy.items()}
    mixed['horizon_complete'] = mixed['ticks'] >= mixed['requested_ticks']
    mixed['npu_ledger_charge_ticks'] = sum(x['charge'] for x in mixed['ledger'] if x['kind'] == 'npu')
    mixed['charge_scope'] = 'SUM_OVER_PATHS_NOT_SINGLE_PATH_DELAY'
    import ast
    def jobs(value):
        parsed = ast.literal_eval(value)
        return parsed if isinstance(parsed, tuple) else (parsed,)
    waits = []
    for interval in trace:
        label = interval['label']
        if label is None or label[0] != 'npu': continue
        _, tid, job, nid, _ = label
        predecessors = model.tasks[tid].nodes[nid].predecessors
        ends = {pred: [t['end'] for t in trace if t['label'] and t['label'][1] == tid
                      and t['label'][3] == pred and set(jobs(job)) & set(jobs(t['label'][2]))]
                for pred in predecessors}
        if ends and all(ends.values()):
            ready = max(max(v) for v in ends.values())
            waits.append({'task': model.task_names[tid], 'job': job, 'node_id': nid,
                          'ready': ready, 'start': interval['start'], 'wait': interval['start']-ready})
    mixed['observed_npu_ready_to_start'] = waits
    save(folder/'mixed_runtime.json', mixed)
    return mixed


def one_run(config, output, *, method='QHA', coverage=True, seed=91401, budget=8,
            exact_budget=1000, runtime_ticks=0, runtime_wall_seconds=45,
            soft_periods=(60000,), resume=False, label='[RUN 001/001]', initial_policy=None):
    started = perf_counter()
    if budget < 1 or exact_budget < 1 or runtime_ticks < 0 or runtime_wall_seconds <= 0:
        raise ValueError('Invalid search/EXACT/runtime budget')
    model = Chapter4Input(config)
    if not soft_periods: raise ValueError('At least one explicit Soft arrival scenario is required')
    for period in soft_periods:
        derive_config(config, eo_first=model.config['priority_study']['eo_first'],
                      eo_deadline_ms=model.config['priority_study']['eo_deadline_ms'], soft_period_ms=period)
    initial_policy = initial_policy or ('FAST_COVERAGE_REFERENCE' if coverage else 'TIME_FIRST')
    if initial_policy not in ('TIME_FIRST','FAST_COVERAGE_REFERENCE'):
        raise ValueError('Unknown initial baseline policy')
    protocol = {'input_sha256': model.input_sha256, 'method': method, 'coverage_constraint': coverage,
        'search_seed': seed, 'unique_budget': budget, 'population': 16, 'iterations': 12,
        'phase_iterations': 1, 'elitism_ratio': .125, 'operators': ['LLH1','LLH2','LLH4','LLH5'],
        'operator_selection': 'fixed_uniform', 'exact_budget': exact_budget,
        'initial_policy': initial_policy,
        'runtime_ticks': runtime_ticks, 'runtime_wall_seconds': runtime_wall_seconds,
        'soft_periods_ms': list(soft_periods), 'code_sha256': code_digest()}
    if output.exists():
        if not resume: raise FileExistsError(output)
        if read(output/'manifest.json') != protocol: raise ValueError('Resume protocol/input/version mismatch')
        if (output/'summary.json').exists() and read(output/'summary.json')['status'] != 'ERROR':
            print(f'{label} [SKIP] | completed budgeted run | {output.name}', flush=True)
            return read(output/'summary.json')
    output.mkdir(parents=True, exist_ok=resume)
    save(output/'manifest.json', protocol)
    write_config(output/'input.json', derive_config(config,
        eo_first=model.config['priority_study']['eo_first'],
        eo_deadline_ms=model.config['priority_study']['eo_deadline_ms'],
        soft_period_ms=model.config['priority_study']['soft_period_ms']))
    cache_path = output/'candidate_cache.pkl'
    cache = pickle.loads(cache_path.read_bytes()) if resume and cache_path.exists() else {}
    counts = {'new_evaluations': 0, 'cache_reads': 0, 'rta_calls': 0, 'coverage_rejections': 0,
              'rta_seconds_new': 0., 'candidate_seconds_new': 0.}
    caps = {k: v for k, v in model.capabilities.items() if k[0] < 2}
    initial = (fast_coverage_mapping(model) if initial_policy=='FAST_COVERAGE_REFERENCE'
               else reference_mapping(model,'time_first'))
    def evaluator(name, mapping, *_args):
        candidate_start = perf_counter()
        key = tuple(sorted(mapping.items()))
        if key in cache:
            counts['cache_reads'] += 1
            return cache[key]
        if coverage and not covers(model, mapping):
            counts['coverage_rejections'] += 1
            record = CandidateRecord(name, dict(mapping), 'COVERAGE_CONSTRAINT_REJECTED', False, 0,
                                     prune_reason='EXPLICIT_FOUR_RM_COVERAGE')
        else:
            counts['rta_calls'] += 1
            record = evaluate(model, mapping, name)
            counts['rta_seconds_new'] += record.rta_seconds
        record.batch_score = float('inf') if record.bounds is None else record.bounds.intersection.upper_mw
        counts['new_evaluations'] += 1; cache[key] = record
        counts['candidate_seconds_new'] += perf_counter()-candidate_start
        temp = cache_path.with_suffix('.tmp'); temp.write_bytes(pickle.dumps(cache)); temp.replace(cache_path)
        save(output/'candidate_status.json', [r.payload() for r in cache.values()])
        return record
    print(f'{label} START | {model.task_names} | {method} | Coverage {coverage} | '
          f'Seed {seed} | Unique budget {budget} | 16x12 fixed-uniform', flush=True)
    search_start = perf_counter()
    result = run_mapping_search(method, model.hard_tasks, model.platform, caps, model.search_power(), initial,
        evaluator, seed=seed, unique_budget=budget, population_size=16, iterations=12,
        phase_iterations=1, elitism_ratio=.125, max_attempts=budget*100, progress_interval=16,
        operator_names=('LLH1','LLH2','LLH4','LLH5'), operator_selection_mode='fixed',
        progress_callback=lambda e: progress(label, e))
    search_seconds = perf_counter()-search_start
    save(output/'search.json', {'unique_candidates': result.unique_candidates,
        'duplicate_requests': result.duplicate_requests, 'request_count': result.request_count,
        'stop_reason': result.stop_reason, 'operator_calls': result.operator_selection_counts,
        'operator_effective_changes': result.operator_effective_mapping_change_counts,
        'incumbent_trajectory': result.incumbent_trajectory, 'generations': result.generation_statistics})
    csv_rows(output/'generation_statistics.csv', result.generation_statistics)
    csv_rows(output/'incumbent_trajectory.csv', result.incumbent_trajectory)
    csv_rows(output/'candidates.csv', [{'candidate': r.candidate, 'status': r.status,
        'rta_feasible': r.rta_schedulable, 'mapping': r.payload()['mapping'],
        'lower_mw': None if r.bounds is None else r.bounds.intersection.lower_mw,
        'upper_mw': None if r.bounds is None else r.bounds.intersection.upper_mw} for r in result.records])
    summary = {'status': 'BOUND_ONLY', 'method': method, 'coverage_constraint': coverage,
        'seed': seed, 'unique_candidates': result.unique_candidates,
        'rta_feasible_candidates': sum(r.rta_schedulable for r in result.records),
        'rta_unproven_candidates': sum(r.status == 'RTA_UNPROVEN' for r in result.records),
        'coverage_rejections': sum(r.status == 'COVERAGE_CONSTRAINT_REJECTED' for r in result.records),
        'counts_this_invocation': counts, 'search_seconds': search_seconds, 'mixed': []}
    summary['tick_ns'] = model.config['tick_ns']
    summary['legal_mapping_count'] = reduce(mul,(len(cap.allowed_resources) for cap in caps.values()),1)
    summary['optimality_claim'] = 'BEST_EVALUATED_BOUND_UPPER_NOT_GLOBAL_OPTIMUM'
    summary['initial_baseline'] = describe(result.records[0], model)
    rta_unique = sum(r.status != 'COVERAGE_CONSTRAINT_REJECTED' for r in result.records)
    summary['rta_called_unique_candidates'] = rta_unique
    summary['rta_feasible_fraction_of_rta_calls'] = (summary['rta_feasible_candidates']/rta_unique if rta_unique else None)
    periods = [t.period for t in model.hard_tasks]
    hyperperiod = lcm(*periods)
    summary.update(period_profile=model.config['priority_study'].get('period_profile', 'ALIGNED'),
                   hard_periods_ticks=periods, hyperperiod_ticks=hyperperiod,
                   pairwise_gcd_ticks=gcd(*periods),
                   jobs_per_hyperperiod=sum(hyperperiod//period for period in periods))
    if result.best_candidate is None:
        summary.update(status='NO_RTA_PROVEN_MAPPING', seconds=perf_counter()-started)
        save(output/'summary.json', summary)
        print(f'{label} COMPLETE | no RTA-proven mapping | Unique {result.unique_candidates}', flush=True)
        return read(output/'summary.json')
    winner = next(r for r in result.records if r.candidate == result.best_candidate)
    summary['winner'] = describe(winner, model)
    exact_path = output/'exact_checkpoint.pkl'
    print(f'{label} EXACT START | cumulative boundary budget {exact_budget}', flush=True)
    remaining = exact_budget
    if resume and exact_path.exists():
        from experiments.budgeted_long_term_energy.evaluator import BudgetedEvaluator
        remaining = max(0, exact_budget-BudgetedEvaluator.load(exact_path).processed_boundaries)
    evaluator_state, cycle = exact_check(winner, model.platform, winner.energy_power, remaining,
                                        checkpoint_path=exact_path if resume else None)
    evaluator_state.save(exact_path)
    summary.update(status=cycle.status.value, cycle=physical_cycle_result(cycle, model.config['tick_ns']),
                   kH=cycle.cycle_k_h, exact_boundaries=cycle.processed_boundaries)
    details = components(winner)
    assert_cycle_components(details, summary['cycle'])
    save(output/'energy_components.json', details)
    print(f'{label} EXACT COMPLETE | {cycle.status.value} | boundaries {cycle.processed_boundaries}', flush=True)
    for index, period in enumerate(soft_periods, 1):
        folder = output/f'soft_{period}'; folder.mkdir(exist_ok=resume)
        variant_path = folder/'input.json'
        write_config(variant_path, derive_config(config,
            eo_first=model.config['priority_study']['eo_first'],
            eo_deadline_ms=model.config['priority_study']['eo_deadline_ms'], soft_period_ms=period))
        variant = Chapter4Input(variant_path)
        if parameter_signature(variant.config) != parameter_signature(model.config):
            raise ValueError('Soft load comparison changed frozen parameters')
        if runtime_ticks:
            print(f'{label} VALIDATION START | Soft scenario {index}/{len(soft_periods)} | T {period} ms', flush=True)
            _, choice = mixed_trace(winner, variant, folder, runtime_ticks,
                wall_seconds=runtime_wall_seconds,
                progress_callback=lambda row: print(f'{label} VALIDATION | '
                    f'Scenario {index}/{len(soft_periods)} | Tick {row["ticks"]}/{row["target"]} | '
                    f'Hard {row["hard_completed"]} | Soft {row["soft_completed"]}', flush=True))
            mixed = trace_metrics(folder, variant)
            from .deployment_assessment import assess
            mixed['deployment_assessment'] = assess(
                mixed, read(folder/'runtime_trace.json'), rta_proven=winner.rta_schedulable)
            save(folder/'mixed_runtime.json', mixed)
            summary['mixed'].append({'soft_period_ms': period, **{k: mixed[k] for k in ('ticks','requested_ticks','seconds','horizon_complete',
                'hard_completions','hard_misses','soft_completions','coverage_validated',
                'rm_compute_instances_started','rm_switches_between_compute_instances','rec_operations_started',
                'soft_reuse_batches','resource_utilization','observed_npu_ready_to_start',
                'soft_release_attempts','soft_dropped_jobs','deployment_assessment')}})
            print(f'{label} VALIDATION COMPLETE | Scenario {index}/{len(soft_periods)} | '
                  f'Ticks {mixed["ticks"]} | Complete horizon {mixed["horizon_complete"]}', flush=True)
        else:
            choice, _ = choose_soft_mapping(winner.mapped_tasks, variant.soft_tasks, variant.platform,
                {k: v for k, v in variant.capabilities.items() if k[0] >= 2})
        save(folder/'runtime_interface.json', interface_for(winner, variant, choice, summary['cycle'],
            selection={'method':method,'search_seed':seed,'unique_budget':budget,
                'coverage_constraint':coverage,'initial_policy':initial_policy,
                'objective':'BOUND_UPPER','score_mw':winner.bounds.intersection.upper_mw,
                'best_in_evaluated_set':True,'global_optimum_proven':False}))
    summary['rm_coverage_assessment'] = {
        'not_evaluated': not bool(summary['mixed']),
        'any_observed_scenario_covers_four_rm': any(m['coverage_validated'] for m in summary['mixed']),
        'used_for_search_feedback':False}
    summary['seconds'] = perf_counter()-started
    save(output/'summary.json', summary)
    print(f'{label} COMPLETE | Unique {result.unique_candidates}/{budget} | '
          f'RTA {summary["rta_feasible_candidates"]} | Best U {result.best_score} | '
          f'{cycle.status.value} | {summary["seconds"]:.3f}s', flush=True)
    return read(output/'summary.json')


def matrix(config):
    return list(product(config['priorities'], config['eo_deadlines_ms'], config['coverage'],
                        config['methods'], config['search_seeds']))


def batch(config_path, output, *, dry_run=False, resume=False):
    config = read(config_path); rows = matrix(config)
    frozen = {'population': 16, 'iterations': 12, 'phase_iterations': 1, 'elitism_ratio': .125,
              'operators': ['LLH1','LLH2','LLH4','LLH5'], 'operator_selection': 'fixed_uniform',
              'search_objective': 'BOUND_UPPER', 'mapping_space': 'FULL_ELIGIBLE'}
    if any(config.get(k) != v for k,v in frozen.items()):
        raise ValueError('Suite does not match the frozen algorithm protocol')
    if not rows or config['unique_budget'] < 1 or config['exact_boundaries'] < 1:
        raise ValueError('Empty matrix or invalid budget')
    if any(m not in ('QHA','RANDOM','LLH_ONLY') for m in config['methods']):
        raise ValueError('Unsupported method')
    for priority in config['priorities']:
        if priority not in ('EO_FIRST','SAR_FIRST'): raise ValueError('Unknown priority relation')
        for deadline in config['eo_deadlines_ms']:
            for period in config['soft_periods_ms']:
                derive_config(eo_first=priority=='EO_FIRST', eo_deadline_ms=deadline, soft_period_ms=period,
                              period_profile=config.get('period_profile', 'ALIGNED'),
                              hard_periods_ms=config.get('hard_periods_ms'))
    print(f'Matrix {len(rows)} searches | unique budget {config["unique_budget"]} | '
          f'maximum {len(rows)*config["unique_budget"]} unique evaluations | '
          f'{len(rows)*len(config["soft_periods_ms"])} mixed traces', flush=True)
    if dry_run: return
    output.mkdir(parents=True, exist_ok=resume)
    if resume and (output/'config.json').exists() and read(output/'config.json') != config:
        raise ValueError('Batch resume config mismatch')
    save(output/'config.json', config); summaries = []
    for index, (priority, deadline, coverage, method, seed) in enumerate(rows, 1):
        label = f'[RUN {index:03d}/{len(rows):03d}]'
        period_profile = config.get('period_profile', 'ALIGNED')
        name = f'{priority}_d{deadline}_{"cover" if coverage else "free"}_{method}_s{seed}'
        folder = output/name
        try:
            case_path = output/f'{priority}_d{deadline}.json'
            if not case_path.exists():
                write_config(case_path, derive_config(eo_first=priority=='EO_FIRST', eo_deadline_ms=deadline,
                                                     period_profile=period_profile,
                                                     hard_periods_ms=config.get('hard_periods_ms')))
            summary = one_run(case_path, folder, method=method, coverage=coverage, seed=seed,
                budget=config['unique_budget'], exact_budget=config['exact_boundaries'],
                runtime_ticks=config['runtime_ticks'], runtime_wall_seconds=config['runtime_wall_seconds'],
                soft_periods=tuple(config['soft_periods_ms']), resume=resume, label=label,
                initial_policy=config.get('initial_policy','FAST_COVERAGE_REFERENCE'))
        except Exception as exc:
            folder.mkdir(parents=True, exist_ok=True)
            summary = {'status': 'ERROR', 'error': f'{type(exc).__name__}: {exc}'}
            save(folder/'summary.json', summary)
            (folder/'exception.log').write_text(traceback.format_exc(), encoding='utf-8')
            print(f'{label} ERROR | {summary["error"]}', flush=True)
        summaries.append({'run': name, 'priority': priority, 'eo_deadline_ms': deadline,
                          'coverage': coverage, 'method': method, 'search_seed': seed, **summary})
        save(output/'summary.json', summaries)
        csv_rows(output/'runs.csv', [{k: v for k, v in row.items() if k not in ('winner','mixed')} for row in summaries])
        print(f'{label} GLOBAL FINISHED {index}/{len(rows)} | '
              f'Errors {sum(s["status"]=="ERROR" for s in summaries)}', flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--suite', type=Path); parser.add_argument('--config', type=Path)
    parser.add_argument('--output', type=Path, required=True); parser.add_argument('--dry-run', action='store_true')
    parser.add_argument('--resume', action='store_true'); parser.add_argument('--coverage', action='store_true')
    parser.add_argument('--method', choices=('QHA','RANDOM','LLH_ONLY'), default='QHA')
    parser.add_argument('--seed', type=int, default=91401); parser.add_argument('--budget', type=int, default=8)
    parser.add_argument('--exact-boundaries', type=int, default=1000)
    parser.add_argument('--runtime-ticks', type=int, default=0)
    parser.add_argument('--runtime-wall-seconds', type=float, default=45)
    parser.add_argument('--soft-periods-ms', type=int, nargs='+', default=[60000])
    parser.add_argument('--initial-policy',choices=('TIME_FIRST','FAST_COVERAGE_REFERENCE'))
    args = parser.parse_args()
    if args.suite:
        batch(args.suite, args.output, dry_run=args.dry_run, resume=args.resume)
    elif args.config:
        if args.dry_run:
            model = Chapter4Input(args.config)
            print(f'DRY RUN | priorities {model.task_names} | budget {args.budget} | '
                  f'input {model.input_sha256}', flush=True)
        else:
            try:
                one_run(args.config, args.output, method=args.method, coverage=args.coverage, seed=args.seed,
                    budget=args.budget, exact_budget=args.exact_boundaries, runtime_ticks=args.runtime_ticks,
                    runtime_wall_seconds=args.runtime_wall_seconds, soft_periods=tuple(args.soft_periods_ms),
                    resume=args.resume,initial_policy=args.initial_policy)
            except Exception as exc:
                if args.output.exists():
                    save(args.output/'error.json', {'status': 'ERROR', 'error': f'{type(exc).__name__}: {exc}'})
                    (args.output/'exception.log').write_text(traceback.format_exc(), encoding='utf-8')
                raise
    else: parser.error('--suite or --config is required')


if __name__ == '__main__': main()
