"""Bounded real-contract closure and user-run full experiment entry.

RM coverage is an explicit optional constraint, never hidden in capabilities.
All outputs remain conditional MODEL results, even when a cycle is EXACT.
"""
import argparse
from collections import Counter
from copy import deepcopy
from dataclasses import asdict
from functools import partial
import hashlib
import json
from pathlib import Path
from time import perf_counter

from src.model import NodeType
from src.policy import SoftSchedulingPolicy
from src.runtime import HardSafetyValidationMode
from src.unified_runtime import UnifiedRuntimeSimulator
from experiments.joint_energy_mapping_optimization.qha_fixed_mapping import search_fixed_mapping
from .inputs import Chapter4Input
from .pilot_scenarios import save, read, reference_mapping, evaluate, describe
from .algorithm import exact_check, physical_cycle_result, runtime_handoff, evaluate_activity_mapping
from .soft_mapping import choose_soft_mapping


def canonical_interface(interface):
    repo = Path(__file__).resolve().parents[2]
    for source in interface['sources']:
        path = Path(source['path'])
        if path.is_absolute() and path.is_relative_to(repo):
            source['path'] = path.relative_to(repo).as_posix()
            source['path_base'] = 'REPOSITORY_ROOT'
    for task in interface.get('task_contracts', []):
        # This adapter always uses the version-pinned snapshot. Original graph
        # bytes and source hash remain available for independent verification.
        contract = task['graph_contract']
        contract['path'] = f'experiments/real_heterogeneous/pilot_20261227/contracts/{task["name"]}/graph.json'
        contract['path_base'] = 'REPOSITORY_ROOT'
    interface.pop('input_sha256', None)
    normalized = json.loads(json.dumps(interface, default=str))
    interface['input_sha256'] = hashlib.sha256(json.dumps(normalized, sort_keys=True).encode()).hexdigest()
    return interface


def finalize_interface(interface, record, model):
    """The standard RuntimeManager schema, with canonical hash over final fields."""
    interface.update(schema='chapter4-runtime-manager-v1', parameter_status='ENGINEERING_ASSUMPTION',
        model_version=model.config['model_version'], control_cpu=[2],
        activity_model={k: asdict(v) for k, v in record.activity_model.items()},
        protocol={'order': ['completion', 'release', 'hard_dispatch', 'soft_fpga', 'soft_npu'],
                  'budget': 'shared current path debit and future (task,release,path) reservation',
                  'replan': 'preserve running CPU work and in-flight nonpreemptive FPGA/NPU occupancy'})
    interface['power']['source'] = 'CHAPTER4_TABLES_DESIGN_ESTIMATE_AND_EXPLICIT_ACTIVITY_ASSUMPTION'
    for tid, value in record.rta_result.task_results.items():
        interface['hard_rta'][str(tid)]['paths'] = {str(pid): {'node_ids': list(p.path),
            'response_ticks': p.response_time, 'initial_slack_ticks': p.slack,
            'npu_blocking_ticks': p.lp_npu_blocking} for pid, p in value.path_results.items()}
    return canonical_interface(interface)


def coverage_mapping(model):
    mapping = reference_mapping(model, 'time_first')
    # Minimal hardware-function test, distinct from unconstrained optimization.
    wanted = {(0, 'S2_0'): 10, (0, 'S3_0'): 11,
              (1, 'ImageMake_0'): 11, (1, 'NMS'): 10}
    ids = {(tid, name): key for key, name in model.external_ids.items() for tid in [key[0]]}
    for key, rid in wanted.items():
        internal = ids[key]
        if rid not in model.capabilities[internal].allowed_resources:
            raise ValueError(f'Coverage is unavailable in this input domain: {key}')
        mapping[internal] = rid
    return mapping


def covers(model, mapping):
    found = set()
    for key, rid in mapping.items():
        definition = model.definitions[key]['implementations'][str(rid)]
        if definition['kind'] == 'fpga': found.add((rid, definition['rm']))
    return {(10, 'FFT'), (10, 'NMS'), (11, 'M2'), (11, 'ImageMake')} <= found


def mixed_trace(record, model, output, ticks, *, soft_mapping='balanced', wall_seconds=30,
                progress_callback=None, soft_choice_id=None, simulator_class=UnifiedRuntimeSimulator,
                simulator_options=None, step_callback=None, resume_runtime=False):
    caps = {k: v for k, v in model.capabilities.items() if k[0] >= len(model.hard_tasks)}
    choice, alternatives = choose_soft_mapping(record.mapped_tasks, model.soft_tasks, model.platform, caps)
    if soft_choice_id is not None:
        if soft_mapping!='balanced': raise ValueError('Two conflicting Soft mapping policies')
        choice=next((a for a in alternatives if a['id']==soft_choice_id),None)
        if choice is None: raise ValueError('Unknown legal Soft implementation choice')
    if soft_mapping == 'fpga_coverage':
        choice = next((a for a in alternatives if sum(n.node_type is NodeType.FPGA for t in a['tasks'] for n in t.nodes.values()) == 2), None)
        if choice is None: raise ValueError('No legal two-FPGA Soft implementation')
    sim = simulator_class(record.mapped_tasks, choice['tasks'], model.platform, record.rta_result,
            policy=SoftSchedulingPolicy(1, 1, .5, .5, .25, .25),
            hard_safety_validation_mode=HardSafetyValidationMode.THEORY_FAIL_FAST,**(simulator_options or {}))
    previous=None
    if resume_runtime and (output/'runtime_checkpoint.pkl').is_file():
        import pickle
        sim=pickle.loads((output/'runtime_checkpoint.pkl').read_bytes())
        previous=read(output/'mixed_runtime.json')
        def task_identity(tasks):
            return [(t.task_id,t.period,t.deadline,t.phase,[(n.node_id,n.node_type,n.mapped_resource,n.execution_time,n.reconfiguration_time,n.bitstream) for n in t.nodes.values()]) for t in tasks]
        if type(sim) is not simulator_class or task_identity(sim.hard_tasks)!=task_identity(record.mapped_tasks) or task_identity(sim.soft_tasks)!=task_identity(choice['tasks']):
            raise ValueError('Runtime resume task context differs')
    else:sim.initialize()
    traces = []; open_rows = {}; completions = []; soft_completions = []; soft_releases = []
    if step_callback is not None:sim.state.admission_diagnostics={}
    node_tables = {t.task_id: t.nodes for t in [*record.mapped_tasks, *choice['tasks']]}
    identities = set(); rm_counts = Counter(); switches = Counter(); batches = {}; last_rm = {}; rec_ids = set()
    if previous is not None:
        traces=read(output/'runtime_trace.json');completions=previous['hard_completions'];soft_completions=previous['soft_completions'];soft_releases=previous['soft_release_attempts']
        batches={b['batch_id']:b for b in previous['soft_batches']};rm_counts.update(previous['rm_compute_instances_started']);switches.update({int(k):v for k,v in previous['rm_switches_between_compute_instances'].items()})
        last_compute={}
        for row in traces:
            if row['label'] is not None:row['label']=tuple(row['label'])
            label=row['label']
            if label and label[0] in ('fpga','rec'):
                identity=(row['resource'],label[1],label[2],label[3])
                if label[0]=='fpga':
                    identities.add(identity)
                    if row['end']>=last_compute.get(row['resource'],-1):last_compute[row['resource']]=row['end'];last_rm[row['resource']]=label[4]
                else:rec_ids.add(identity)
        keep=[]
        for row in traces:
            if row['end']==sim.state.time:open_rows[row['resource']]=row
            else:keep.append(row)
        traces=keep
        print('RUNTIME RESUME from saved tick',sim.state.time,'target',ticks,flush=True)
    started = perf_counter()
    for index in range(sim.state.time,ticks):
        if perf_counter()-started >= wall_seconds:
            break
        try:
            event = sim.step()
        except Exception as exc:
            import pickle
            save(output/'runtime_failure.json', {'time': sim.state.time, 'error': f'{type(exc).__name__}: {exc}',
                 'hard_completions': completions, 'soft_completions': soft_completions,
                 'ledger': sim.state.unified_admission_ledger})
            save(output/'runtime_trace_before_failure.json', traces+list(open_rows.values()))
            (output/'runtime_error_checkpoint.pkl').write_bytes(pickle.dumps(sim))
            raise
        snap = event.execution_snapshot
        if step_callback is not None:step_callback(event,sim)
        completions.extend(asdict(e) for e in event.hard_job_completion_events)
        soft_completions.extend(asdict(e) for e in event.soft_job_completion_events)
        soft_releases.extend(asdict(e) for e in event.soft_job_release_events)
        if event.submitted_fpga_batch:
            batch = event.submitted_fpga_batch; batches[batch.batch_id] = asdict(batch)
        for rid in [*model.platform.all_resource_ids(), model.platform.rec.resource_id]:
            execution = snap.rec_execution if rid == model.platform.rec.resource_id else snap.resource_executions.get(rid)
            if execution is None:
                label = None
            else:
                ref = getattr(execution, 'node', execution)
                batch_id = getattr(ref, 'batch_id', None)
                if batch_id is not None:
                    batch = snap.active_batches[batch_id]
                    tid, jid, nid = batch.task_id, tuple(i.job_id for i in batch.instances), batch.node_id
                else:
                    tid, jid, nid = ref.task_id, ref.job_id, ref.node_id
                node = node_tables[tid][nid]
                kind = 'rec' if rid == model.platform.rec.resource_id else node.node_type.value
                if rid in model.platform.rps and execution == snap.rec_execution: kind = 'config'
                label = (kind, tid, str(jid), nid, node.bitstream)
                identity = (rid, tid, str(jid), nid)
                if kind == 'rec':
                    rec_ids.add(identity)
                if kind == 'fpga' and identity not in identities:
                    identities.add(identity); rm_counts[node.bitstream] += 1
                    if rid in last_rm and last_rm[rid] != node.bitstream: switches[rid] += 1
                    last_rm[rid] = node.bitstream
            old = open_rows.get(rid)
            if old is not None and old['label'] == label:
                old['end'] = snap.end
            else:
                if old is not None: traces.append(old)
                open_rows[rid] = {'resource': rid, 'start': snap.start, 'end': snap.end, 'label': label}
        if (index+1) % 10000 == 0:
            if progress_callback is not None:
                progress_callback({'ticks': index+1, 'target': ticks,
                                   'hard_completed': len(completions), 'soft_completed': len(soft_completions)})
            else:
                print(f'MIXED {index+1}/{ticks} ticks | Hard {len(completions)} | Soft {len(soft_completions)}', flush=True)
    traces.extend(open_rows.values())
    miss = [e for e in completions if e['completion_time'] > e['absolute_deadline']]
    import pickle
    (output/'runtime_checkpoint.pkl').write_bytes(pickle.dumps(sim))
    result = {'status': 'FINITE_MODEL_TRACE', 'ticks': sim.state.time, 'requested_ticks': ticks,
              'wall_budget_seconds': wall_seconds, 'tick_ns': model.config['tick_ns'],
              'seconds': (0 if previous is None else previous['seconds'])+perf_counter()-started, 'hard_completions': completions, 'hard_misses': miss,
              'soft_completions': soft_completions, 'soft_choice': choice['id'],
              'soft_release_attempts': soft_releases,
              'soft_dropped_jobs': sum(e['dropped'] for e in soft_releases),
              'soft_mapping_policy': soft_mapping if soft_choice_id is None else 'EXPLICIT_LEGAL_CHOICE',
              'soft_choice_id_requested':soft_choice_id,'rm_compute_instances_started': dict(rm_counts),
              'rm_switches_between_compute_instances': dict(switches), 'rec_operations_started': len(rec_ids),
              'soft_batches': list(batches.values()),
              'soft_reuse_batches': sum(not b['requires_reconfiguration'] for b in batches.values()),
              'ledger': sim.state.unified_admission_ledger, 'npu_actions': sim.state.npu_action_history,
              'future_path_reservations': {str(k): v for k, v in sim.state.future_path_reservations.items()},
              'coverage_validated': all(rm_counts.get(rm, 0) > 0 for rm in ('FFT', 'NMS', 'M2', 'ImageMake')),
              'deployment_approved': False}
    if hasattr(sim,'feedback_log'):
        save(output/'feedback_ledger.json',sim.feedback_log)
        save(output/'phase_accounting.json',sim.accounting.events)
        result.update(feedback_replans=sim.replans,timing_model_violated=sim.had_timing_violation,
                      feedback_mode='CAUSAL_PHASE_COMPLETION_NOT_ORACLE_PLANNING')
    save(output/'runtime_trace.json', traces); save(output/'mixed_runtime.json', result)
    return result, choice


def run(config, output, *, candidates=4, boundaries=1000, runtime_ticks=0, coverage=False,
        soft_mapping='balanced', seed=91228, runtime_wall_seconds=30):
    if candidates < 1 or boundaries < 1 or runtime_ticks < 0 or runtime_wall_seconds <= 0:
        raise ValueError('Invalid candidate/event/runtime budget')
    if output.exists(): raise FileExistsError(output)
    output.mkdir(parents=True)
    model = Chapter4Input(config)
    save(output/'input.json', model.config)
    save(output/'manifest.json', {'input_sha256': model.input_sha256, 'source_config': str(config),
        'candidates': candidates, 'boundaries': boundaries, 'runtime_ticks': runtime_ticks,
        'coverage_constraint': coverage, 'seed': seed, 'runtime_wall_seconds': runtime_wall_seconds,
        'deployment_approved': False})
    caps = {k: v for k, v in model.capabilities.items() if k[0] < len(model.hard_tasks)}
    initial = coverage_mapping(model) if coverage else reference_mapping(model, 'time_first')
    callback = partial(evaluate_activity_mapping, activity_builder=model.power_and_activities,
                       parameter_builder=model.parameter_builder)
    if coverage:
        from experiments.joint_energy_mapping_optimization.optimizer import CandidateRecord
        original = callback
        def callback(name, mapping, *args, **kwargs):
            if not covers(model, mapping):
                return CandidateRecord(name, dict(mapping), 'DEPLOYMENT_INFEASIBLE', False, 0,
                                       prune_reason='EXPLICIT_FOUR_RM_FUNCTION_COVERAGE_CONSTRAINT')
            return original(name, mapping, *args, **kwargs)
    result = search_fixed_mapping(model.hard_tasks, model.platform, caps, model.search_power(),
        initial_mappings=[initial], seed=seed, population_size=16, iterations=12, phase_iterations=1,
        elitism_ratio=.125, operator_names=('LLH1', 'LLH2', 'LLH4', 'LLH5'), operator_selection_mode='fixed',
        max_unique_evaluations=candidates, max_candidate_requests=candidates*30,
        candidate_evaluator=callback,
        candidate_score=lambda r: float('inf') if r.bounds is None else r.bounds.intersection.upper_mw,
        progress_callback=lambda s: print(f'Generation {s.generation+1} | Unique {s.cumulative_unique_candidates}/{candidates} | RTA {s.cumulative_rta_feasible_candidates} | Upper {s.historical_best_score}', flush=True))
    save(output/'candidates.json', [r.payload() for r in result.records])
    feasible = [r for r in result.records if r.bounds is not None and r.rta_schedulable]
    if not feasible:
        save(output/'summary.json', {'status': 'NO_RTA_PROVEN_MAPPING', 'coverage_constraint': coverage})
        return
    winner = min(feasible, key=lambda r: r.bounds.intersection.upper_mw)
    evaluator, cycle = exact_check(winner, model.platform, winner.energy_power, boundaries)
    evaluator.save(output/'exact_checkpoint.pkl')
    summary = {'winner': describe(winner, model), 'cycle': physical_cycle_result(cycle, model.config['tick_ns']),
               'cycle_k_h': cycle.cycle_k_h, 'boundaries': cycle.processed_boundaries,
               'coverage_constraint': coverage, 'model_only': True}
    choice = None
    if runtime_ticks:
        mixed, choice = mixed_trace(winner, model, output, runtime_ticks, soft_mapping=soft_mapping,
                                    wall_seconds=runtime_wall_seconds)
        summary['mixed'] = {k: v for k, v in mixed.items() if k not in ('ledger', 'npu_actions', 'future_path_reservations')}
    if choice is None:
        choice, _ = choose_soft_mapping(winner.mapped_tasks, model.soft_tasks, model.platform,
                       {k: v for k, v in model.capabilities.items() if k[0] >= len(model.hard_tasks)})
    interface = runtime_handoff(winner, model.platform, winner.energy_power, tick_ns=model.config['tick_ns'],
        parameter_version=model.input_sha256, assumptions=model.config['assumptions'], soft_tasks=choice['tasks'],
        capabilities=model.capabilities)
    interface.update(deployment_status='MODEL_ONLY_NOT_DEPLOYMENT_APPROVED', task_contracts=deepcopy(model.config['tasks']),
        external_node_ids={f'{k[0]}:{k[1]}': v for k, v in model.external_ids.items()},
        sources=model.sources, soft_npu_admission='UNIFIED_WAIT_WINDOW_RESERVATION_V1',
        long_term_energy=summary['cycle'], power_assumptions=model.config['power_provenance'],
        soft_tasks=[{'task_id': t.task_id, 'period_ticks': t.period, 'offset_ticks': t.phase,
                     'nodes': [{'node_id': n.node_id, 'type': n.node_type.value, 'resource': n.mapped_resource,
                                'execution_ticks': n.execution_time, 'reconfiguration_ticks': n.reconfiguration_time,
                                'bitstream': n.bitstream, 'predecessors': sorted(n.predecessors)}
                               for n in t.nodes.values()]} for t in choice['tasks']])
    finalize_interface(interface, winner, model)
    save(output/'runtime_interface.json', interface); save(output/'summary.json', summary)
    print(f'Completed {len(result.records)} unique candidates | {len(feasible)} RTA feasible | {cycle.status.value}', flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--config', type=Path, required=True); parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--candidates', type=int, default=4); parser.add_argument('--exact-boundaries', type=int, default=1000)
    parser.add_argument('--runtime-ticks', type=int, default=0); parser.add_argument('--coverage', action='store_true')
    parser.add_argument('--runtime-wall-seconds', type=float, default=30)
    parser.add_argument('--soft-mapping', choices=('balanced', 'fpga_coverage'), default='balanced')
    parser.add_argument('--seed', type=int, default=91228)
    args = parser.parse_args()
    run(args.config, args.output, candidates=args.candidates, boundaries=args.exact_boundaries,
        runtime_ticks=args.runtime_ticks, coverage=args.coverage, soft_mapping=args.soft_mapping, seed=args.seed,
        runtime_wall_seconds=args.runtime_wall_seconds)


if __name__ == '__main__': main()
