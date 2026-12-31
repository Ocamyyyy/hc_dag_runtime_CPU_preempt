"""Model-only constrained experiment CLI. Formal batch execution is explicit."""
import argparse
from copy import deepcopy
from dataclasses import asdict
import math
from pathlib import Path
import traceback
import shutil
from time import perf_counter

from .parameters import ROOT,sha
from .screen import config as scene_config,references
from .model_protocol import ModelEvaluator,VERSION,gates,nominal_eligibility,trace_qualification,ReferenceDemand,NPUWaitObserver
from .feedback import FeedbackRuntime
from experiments.real_heterogeneous.period_joint_screen.core import read,save,write_config,Chapter4Input,key,facts
from experiments.real_heterogeneous.period_joint_screen.dual_soft_comparison import semantic_config
from experiments.real_heterogeneous.pilot_scenarios import reference_mapping
from experiments.real_heterogeneous.pilot_validation import mixed_trace
from experiments.real_heterogeneous.eo_priority.runner import csv_rows
from experiments.real_heterogeneous.eo_priority.metrics import components
from experiments.joint_energy_mapping_optimization.batch_suite.qha_search import run_mapping_search

DEFAULT=Path(__file__).parent/'model_config.json'


def clean(value):
    if isinstance(value,float) and not math.isfinite(value):return None
    if isinstance(value,dict):return {str(k):clean(v) for k,v in value.items()}
    if isinstance(value,(list,tuple)):return [clean(v) for v in value]
    return value


def protocol(c):
    return dict(version=VERSION,window_ticks=c['window_ticks'],hard_fpga_required=True,
        minimum_compute_rm_functions=3,fft_ifft_one_function=True,
        max_soft_npu_ready_wait_ticks=c['max_soft_npu_ready_wait_ticks'],
        activity_fraction='1/2',search_objective='BOUND_UPPER',runtime_modes=c['runtime_modes'],
        actual_duration_mode='SELECTED_MEASURED_REFERENCE; no BCET claim or unregistered stochastic distribution',
        stages='nominal eligibility then formal RTA/bounds, final actual computation trace qualification',
        no_unqualified_winner_replacement=True)


def load(config):
    c=read(config)
    if c['unique_budget']<2 or len(c['search_seeds'])!=10:raise ValueError('Require declared paired 10-seed formal matrix')
    if c['methods']!=['QHA','RANDOM','LLH_ONLY']:raise ValueError('Frozen three-method comparison')
    if c['runtime_modes']!=['BUDGET','MEASURED_REFERENCE']:raise ValueError('Both duration modes must be declared')
    if c['window_ticks']<=0 or len(c['soft_periods'])!=2 or c['soft_periods'][0]==c['soft_periods'][1]:raise ValueError('Fixed mixed window and distinct Soft streams required')
    source=ROOT/c['parameter_input']
    if sha(source)!=c['parameter_input_sha256']:raise ValueError('Parameter A frozen SHA mismatch')
    return c


def prepare(c,out):
    out=Path(out);out.mkdir(parents=True,exist_ok=True)
    context=dict(config=c,protocol=protocol(c),suite_sha=sha(__file__),feedback_sha=sha(Path(__file__).with_name('feedback.py')),
        parameter_input_sha256=c['parameter_input_sha256'],DEPLOYMENT_APPROVED=False)
    if (out/'manifest.json').exists() and read(out/'manifest.json')!=context:raise ValueError('Resume configuration/code differs')
    save(out/'manifest.json',context)
    if not (out/'input.json').exists():
        m=Chapter4Input(ROOT/c['parameter_input']);base=semantic_config(m)
        value=scene_config(base,c['eo_period'],c['sar_period'],c['sar_deadline'],tuple(c['soft_periods']),tuple(c['soft_offsets']))
        for task in value['tasks']:
            if task['name']=='hard_eo':task['deadline_ticks']=c['eo_deadline'];value['scenario']['tasks'][task['name']]['deadline_ticks']=c['eo_deadline']
        value['model_experiment']=protocol(c);value['deployment_status']='MODEL_EXPERIMENT_ONLY'
        write_config(out/'input.json',value)
    model=Chapter4Input(out/'input.json')
    for rp in model.platform.rps:
        initial=model.config['initial_rp'][str(rp)]
        if initial['bitstream']!='Bypass' or initial['idle_mw']<=0:raise ValueError('Positive explicit Bypass baseline required')
    # Preparing another search must not erase the completed scene qualification.
    screened=read(out/'screen.json') if (out/'screen.json').exists() else {}
    save(out/'gates.json',gates(parameter_complete=True,semantics_valid=True,reproducible=True,
        scenario_qualified=bool(screened.get('formal_ready',False))))
    return model


def trace(c,out,model,record,mode,label):
    folder=Path(out);folder.mkdir(parents=True,exist_ok=True)
    identity=dict(input=model.input_sha256,mapping=facts(record,model)['mapping_id'],mode=mode,window=c['window_ticks'],protocol=protocol(c))
    if (folder/'identity.json').exists() and read(folder/'identity.json')!=identity:raise ValueError('Trace resume identity differs')
    save(folder/'identity.json',identity)
    if (folder/'qualification.json').exists() and read(folder/'qualification.json')['status']!='PARTIAL_WINDOW':return read(folder/'qualification.json')
    for parent in folder.parents:
        source=parent/'screen_trace'/mode
        if source==folder or not (source/'identity.json').exists():continue
        if read(source/'identity.json')==identity and read(source/'qualification.json').get('qualified'):
            shutil.copytree(source,folder,dirs_exist_ok=True)
            q=read(folder/'qualification.json');q['reused_from']=str(source);save(folder/'qualification.json',q)
            print(label,'REUSE identical mapping/window model trace',mode,flush=True);return q
    options={} if mode=='BUDGET' else dict(simulator_class=FeedbackRuntime,simulator_options=dict(duration_provider=ReferenceDemand(model)))
    observer=NPUWaitObserver()
    import pickle
    if (folder/'wait_observer.pkl').exists():observer=pickle.loads((folder/'wait_observer.pkl').read_bytes())
    try:
        mixed,_=mixed_trace(record,model,folder,c['window_ticks'],wall_seconds=c['trace_wall_seconds'],
            progress_callback=lambda e:print(f'{label} TRACE {mode} | {e["ticks"]}/{e["target"]} | Hard {e["hard_completed"]} Soft {e["soft_completed"]}',flush=True),step_callback=observer.step,resume_runtime=True,**options)
        (folder/'wait_observer.pkl').write_bytes(pickle.dumps(observer))
        wait_rows=observer.rows();csv_rows(folder/'soft_npu_wait.csv',wait_rows);save(folder/'soft_npu_wait.json',wait_rows)
        q=trace_qualification(mixed,read(folder/'runtime_trace.json'),c['window_ticks'])
        # Independent per-stream completions and NPU queue-to-submit waiting.
        streams=[]
        for t in model.soft_tasks:
            complete=[x for x in mixed['soft_completions'] if x['task_id']==t.task_id]
            releases=[x for x in mixed['soft_release_attempts'] if x['task_id']==t.task_id]
            response=[x['completion_time']-x['release_time'] for x in complete]
            waits=[x['ready_wait'] for x in wait_rows if x['task_id']==t.task_id and x['ready_wait'] is not None]
            streams.append(dict(task=model.task_names[t.task_id],completed=len(complete),requested=len(releases),
                dropped=sum(x['dropped'] for x in releases),response_mean=sum(response)/len(response) if response else None,
                response_max=max(response,default=None),npu_wait_mean=sum(waits)/len(waits) if waits else None,
                npu_wait_max=max(waits,default=None)))
        q.update(soft_streams=streams,mode=mode,model_gate=True)
        pending=max((c['window_ticks']-x['ready'] for x in wait_rows if x['submit'] is None),default=0)
        q['npu_pending_wait_max']=pending
        q['qualified']=q['qualified'] and all(s['completed']>=c['minimum_soft_completions_per_stream']
            and s['npu_wait_max'] is not None and s['npu_wait_max']<=c['max_soft_npu_ready_wait_ticks'] for s in streams)
        q['qualified']=q['qualified'] and pending<=c['max_soft_npu_ready_wait_ticks']
        if not q['window_complete']:q['status']='PARTIAL_WINDOW'
        else:q['status']='QUALIFIED' if q['qualified'] else 'EXPERIMENT_UNQUALIFIED'
    except Exception as exc:
        (folder/'error.log').write_text(traceback.format_exc(),encoding='utf-8')
        q=dict(qualified=False,status='ERROR',error=f'{type(exc).__name__}: {exc}',DEPLOYMENT_APPROVED=False)
    save(folder/'qualification.json',q);return q


def screen(c,out):
    model=prepare(c,out);ev=ModelEvaluator(model,out/'screen_evaluations',protocol(c));records=[]
    pool=list(references(model))
    for i,(label,mapping) in enumerate(pool,1):
        record=ev(label,mapping);records.append(record)
        print(f'[MODEL SCREEN {i}/{len(pool)}] {label} | {record.status} | Upper {clean(record.batch_score)}',flush=True)
    valid=[r for r in records if r.rta_schedulable and r.bounds]
    csv_rows(out/'screen_candidates.csv',[dict(**facts(r,model),nominal=r.experiment_qualification,rta_called=r.rta_called) for r in records])
    if not valid:
        save(out/'screen.json',dict(status='NO_QUALIFIED_RTA_REFERENCE',formal_ready=False));return
    winner=min(valid,key=lambda r:r.bounds.intersection.upper_mw)
    baseline=min(valid,key=lambda r:(sum(n.occupancy_time() for t in r.mapped_tasks for n in t.nodes.values()),repr(key(r.mapping))))
    save(out/'screen_baseline_components.json',components(baseline))
    results={mode:trace(c,out/'screen_trace'/mode,model,winner,mode,'[MODEL SCREEN]') for mode in c['runtime_modes']}
    passed=all(q['qualified'] for q in results.values())
    save(out/'screen.json',dict(status='QUALIFIED_REFERENCE' if passed else 'REFERENCE_TRACE_UNQUALIFIED',
        reference_winner=facts(winner,model),not_a_completed_search_winner=True,
        time_first_feasible_baseline=facts(baseline,model),raw_time_first_mapping={f'{k[0]}:{k[1]}':v for k,v in reference_mapping(model,'time_first').items()},
        traces=results,formal_ready=passed,coverage_is_constraint_not_secondary_objective=True))
    save(out/'gates.json',gates(parameter_complete=True,semantics_valid=True,reproducible=True,scenario_qualified=passed))


def run_one(c,out,method,seed,budget,label,resume):
    model=prepare(c,out);folder=out/'search'/f'{method}_s{seed}_b{budget}';folder.mkdir(parents=True,exist_ok=True)
    if (folder/'result.json').exists():
        if not resume:raise FileExistsError('Use --resume to retain existing completed search')
        saved=read(folder/'result.json')
        if any(q.get('status')=='PARTIAL_WINDOW' for q in saved.get('trace_qualifications',{}).values()):
            ev=ModelEvaluator(model,folder/'evaluations',protocol(c))
            mapping={tuple(map(int,k.split(':'))):v for k,v in saved['training_winner']['mapping'].items()}
            record=ev.cache[key(mapping)]
            saved['trace_qualifications']={mode:trace(c,folder/'runtime'/mode,model,record,mode,label) for mode in c['runtime_modes']}
            saved['status']='QUALIFIED' if all(q['qualified'] for q in saved['trace_qualifications'].values()) else 'WINNER_UNQUALIFIED_NOT_REPLACED'
            save(folder/'result.json',saved);return saved
        print(label,'SKIP completed search',flush=True);return saved
    screen_data=read(out/'screen.json')
    if not screen_data['formal_ready']:raise ValueError('Model ready, but scene not trace-qualified; stop search expansion')
    base={tuple(map(int,k.split(':'))):v for k,v in screen_data['time_first_feasible_baseline']['mapping'].items()}
    initial=reference_mapping(model,'time_first');evaluator=ModelEvaluator(model,folder/'evaluations',protocol(c))
    started=perf_counter()
    def progress(e):
        d=e.get('statistic',e);generation=d.get('generation');phase='BUDGET_FILL' if d.get('budget_fill_generation') else ''
        print(label,method,'Seed',seed,'Gen',None if generation is None else generation+1,phase,
            '| Unique',d.get('unique_candidates',d.get('cumulative_unique_candidates')),'/',budget,
            '| RTA',d.get('cumulative_rta_feasible_candidates'),
            '| Best',d.get('best_score',d.get('historical_best_score')),flush=True)
    print(label,'START',method,'Seed',seed,'Unique budget',budget,flush=True)
    result=run_mapping_search(method,model.hard_tasks,model.platform,
        {k:v for k,v in model.capabilities.items() if k[0]<len(model.hard_tasks)},model.search_power(),initial,evaluator,
        seed=seed,unique_budget=budget,population_size=16,iterations=12,phase_iterations=1,elitism_ratio=.125,
        operator_names=('LLH1','LLH2','LLH4','LLH5'),operator_selection_mode='fixed',
        max_attempts=budget*30,additional_initial_mappings=(base,),progress_interval=16,progress_callback=progress)
    rows=[dict(**facts(r,model),nominal=r.experiment_qualification,rta_called=r.rta_called) for r in result.records]
    csv_rows(folder/'candidates.csv',rows);csv_rows(folder/'generation_statistics.csv',clean(result.generation_statistics))
    csv_rows(folder/'incumbent_trajectory.csv',clean(result.incumbent_trajectory))
    value=dict(method=method,seed=seed,unique=result.unique_candidates,duplicates=result.duplicate_requests,
        seconds=perf_counter()-started,stop_reason=result.stop_reason,qbit_updates=result.qbit_updates,
        rta_called=sum(r.rta_called for r in result.records),rta_pass=sum(r.rta_schedulable for r in result.records),
        actual_new_rta_evaluations=evaluator.energy.new,evaluation_cache_hits=evaluator.hits,
        best_score=result.best_score,training_winner=None,trace_qualifications={},EXACT=None,DEPLOYMENT_APPROVED=False)
    if result.best_mapping is not None:
        record=evaluator.cache[key(result.best_mapping)];value['training_winner']=facts(record,model)
        save(folder/'power_components.json',components(record))
        value['trace_qualifications']={mode:trace(c,folder/'runtime'/mode,model,record,mode,label) for mode in c['runtime_modes']}
        value['status']='QUALIFIED' if all(q['qualified'] for q in value['trace_qualifications'].values()) else 'WINNER_UNQUALIFIED_NOT_REPLACED'
    else:value['status']='NO_QUALIFIED_MAPPING'
    save(folder/'result.json',clean(value));print(label,'COMPLETE',value['status'],'Unique',result.unique_candidates,'Best',result.best_score,flush=True)
    return value


def main():
    p=argparse.ArgumentParser();p.add_argument('--config',type=Path,default=DEFAULT);p.add_argument('--output',type=Path,default=ROOT/'experiments/real_heterogeneous/output/r22_model_004')
    p.add_argument('--stage',choices=('screen','search','formal','stats'),default='screen');p.add_argument('--dry-run',action='store_true');p.add_argument('--resume',action='store_true')
    p.add_argument('--method',choices=('QHA','RANDOM','LLH_ONLY'),default='QHA');p.add_argument('--seed',type=int,default=92501);p.add_argument('--budget',type=int,default=16)
    a=p.parse_args();c=load(a.config);out=a.output.resolve()
    if a.dry_run:
        print('DRY RUN',a.stage,'MODEL only; DEPLOYMENT_APPROVED=false is not a model blocker')
        print('Formal: 3 methods x 10 paired seeds =30 searches; 384 unique each =11520; 60 final mixed windows plus paired baseline windows')
        print('A SHA',c['parameter_input_sha256'],'Window',c['window_ticks'],'No hardware fallback');return
    if a.stage=='screen':screen(c,out)
    elif a.stage=='search':run_one(c,out,a.method,a.seed,a.budget,'[RUN 001/001]',a.resume)
    elif a.stage=='formal':
        matrix=[(m,s) for s in c['search_seeds'] for m in c['methods']]
        for i,(m,s) in enumerate(matrix,1):run_one(c,out,m,s,c['unique_budget'],f'[RUN {i:03}/{len(matrix):03}]',a.resume)
    else:
        from .model_stats import generate
        generate(out,c)


if __name__=='__main__':main()
