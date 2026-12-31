"""Authorized formal campaign: time-only baseline, 30 paired searches, traces.

The frozen scheduler/RTA/evaluator/search are called, not reimplemented here.
Independent searches use isolated caches. Identical deterministic runtime inputs
share proven whole-window witnesses, independently of algorithm or search seed.
"""
import os
for _variable in ('OMP_NUM_THREADS','OPENBLAS_NUM_THREADS','MKL_NUM_THREADS'):
    os.environ.setdefault(_variable,'1')
import argparse
from concurrent.futures import ProcessPoolExecutor,as_completed
from copy import deepcopy
from dataclasses import asdict
import hashlib
from itertools import combinations
import json
import pickle
from pathlib import Path
import shutil
from time import perf_counter,process_time,sleep
import traceback

from .model_suite import load,prepare,protocol,trace,clean
from .model_protocol import ModelEvaluator,nominal_eligibility,gates
from .parameters import ROOT,sha
from .screen import references
from experiments.real_heterogeneous.inputs import Chapter4Input
from experiments.real_heterogeneous.pilot_scenarios import reference_mapping,evaluate,describe
from experiments.real_heterogeneous.period_joint_screen.core import read,save,key,facts,code_hashes
from experiments.real_heterogeneous.period_joint_screen.dual_soft_comparison import semantic_config
from experiments.real_heterogeneous.eo_priority.runner import csv_rows
from experiments.real_heterogeneous.eo_priority.metrics import components
from experiments.joint_energy_mapping_optimization.batch_suite.qha_search import run_mapping_search
from src.static_mapping_adapter import apply_static_mapping

DEFAULT=Path(__file__).with_name('formal_config.json')
OUTPUT=ROOT/'experiments/real_heterogeneous/output/r22_formal_three_rm_001'
PRIOR=ROOT/'experiments/real_heterogeneous/output/r22_joint_period_screen_001/s75001_d75000'


def digest(value):return hashlib.sha256(json.dumps(clean(value),sort_keys=True,ensure_ascii=False).encode()).hexdigest()
def mapping_from(value):return {tuple(map(int,k.split(':'))):v for k,v in value.items()}
def map_json(mapping):return {f'{k[0]}:{k[1]}':v for k,v in sorted(mapping.items())}
def semantic_sha(model):return digest(semantic_config(model))


def call_evaluator(ev,name,mapping,*args):
    for attempt in range(8):
        try:return ev(name,mapping,*args)
        except PermissionError:
            print('CACHE_IO_RETRY',name,attempt+1,flush=True)
            if attempt==7:raise
            sleep(.1*(attempt+1))


def persist_evaluator(ev):
    for attempt in range(8):
        try:
            tmp=ev.path.with_suffix('.tmp');tmp.write_bytes(pickle.dumps(dict(context=ev.context,records=ev.cache)));tmp.replace(ev.path)
            return
        except PermissionError:
            if attempt==7:raise
            sleep(.1*(attempt+1))


def baseline_pool(model):
    raw=reference_mapping(model,'time_first');pool={key(raw):raw}
    fp=[(k,r) for k,c in sorted(model.capabilities.items()) if k[0]<len(model.hard_tasks)
        for r in sorted(set(c.allowed_resources)&set(model.platform.rps))]
    cpu=[(k,r) for k,c in sorted(model.capabilities.items()) if k[0]<len(model.hard_tasks)
        for r in sorted(set(c.allowed_resources)&set(model.platform.cpus)) if r!=raw[k]]
    for k,r in fp:
        m=dict(raw);m[k]=r;pool[key(m)]=m
        for ck,cr in cpu:
            if ck==k:continue
            v=dict(m);v[ck]=cr;pool[key(v)]=v
    for (a,ar),(b,br) in combinations(fp,2):
        if a==b:continue
        m=dict(raw);m[a]=ar;m[b]=br;pool[key(m)]=m
    m=reference_mapping(model,'cpu_first');pool[key(m)]=m
    return list(pool.values())


def time_work(model,mapping):
    caps={k:v for k,v in model.capabilities.items() if k[0]<len(model.hard_tasks)}
    tasks,caps=model.parameter_builder(deepcopy(model.hard_tasks),mapping,caps)
    mapped=apply_static_mapping(tasks,model.platform,mapping,caps)
    return sum(n.occupancy_time() for t in mapped for n in t.nodes.values())


def initialize(config,output):
    c=load(config);model=prepare(c,output);save(output/'campaign_config.json',c)
    manifest=dict(config=c,driver_sha256=sha(__file__),official_code_sha256=code_hashes(),
        feedback_sha256=sha(Path(__file__).with_name('feedback.py')),
        model_protocol_sha256=sha(Path(__file__).with_name('model_protocol.py')),
        canonical_input_sha256=semantic_sha(model),seeds_fixed_before_search=True,
        algorithm_name='QHA frozen fixed-uniform population search, no adaptive Q-bit rotation',
        no_energy_baseline_selection=True,exact_not_attempted=True,DEPLOYMENT_APPROVED=False)
    if (output/'campaign_manifest.json').exists() and read(output/'campaign_manifest.json')!=manifest:
        raise ValueError('Campaign sources/configuration differ; preserve original run')
    save(output/'campaign_manifest.json',manifest)
    # Existing witnesses are imported only after complete semantic/code identity
    # is checked. The source files are never changed.
    sources=[]
    if PRIOR.exists():
        prior=Chapter4Input(PRIOR/'input.json')
        old_cache=pickle.loads((PRIOR/'search/QHA_s92511_b384/evaluations/experiment_cache.pkl').read_bytes())
        if semantic_sha(prior)==semantic_sha(model) and old_cache['context']['code']==code_hashes():
            for path in (PRIOR/'screen_trace',PRIOR/'search/QHA_s92511_b384/runtime'):
                for mode in c['runtime_modes']:
                    f=path/mode
                    if (f/'qualification.json').exists() and read(f/'qualification.json').get('window_complete'):
                        sources.append(dict(path=str(f),identity=read(f/'identity.json'),
                            canonical_input_sha256=semantic_sha(model),source_sha256=sha(f/'runtime_trace.json')))
    save(output/'prior_witnesses.json',sources)
    return c,model


def validated_trace(c,root,folder,model,record,mode,label):
    identity=dict(input=model.input_sha256,mapping=facts(record,model)['mapping_id'],mode=mode,
        window=c['window_ticks'],protocol=protocol(c))
    if not (folder/'qualification.json').exists():
        candidates=read(root/'prior_witnesses.json')
        for path in (root/'baseline/runtime'/mode,):
            if (path/'qualification.json').exists() and read(path/'qualification.json').get('window_complete'):
                candidates.append(dict(path=str(path),identity=read(path/'identity.json'),canonical_input_sha256=semantic_sha(model),source_sha256=sha(path/'runtime_trace.json')))
        for old in candidates:
            q=read(Path(old['path'])/'qualification.json')
            matches=all(old['identity'][k]==identity[k] for k in ('mapping','mode','window','protocol'))
            if matches and old['canonical_input_sha256']==semantic_sha(model) and q.get('window_complete'):
                if sha(Path(old['path'])/'runtime_trace.json')!=old['source_sha256']:raise ValueError('Witness SHA changed')
                folder.mkdir(parents=True,exist_ok=True);shutil.copytree(old['path'],folder,dirs_exist_ok=True)
                save(folder/'reuse_provenance.json',old);save(folder/'identity.json',identity)
                print(label,'REUSE_PROVEN_IDENTICAL',mode,old['path'],flush=True);break
    result=None
    for attempt in range(c['maximum_runtime_chunks']):
        result=trace(c,folder,model,record,mode,label)
        if result['status']!='PARTIAL_WINDOW':break
        print(label,'CONTINUE_RUNTIME_CHECKPOINT',mode,attempt+1,flush=True)
    return result


def baseline(config,root):
    c,model=initialize(config,root);folder=root/'baseline';folder.mkdir(exist_ok=True)
    if (folder/'result.json').exists():
        if not (root/'shared_initials.json').exists():raise ValueError('Baseline commit incomplete: shared initials missing')
        print('BASELINE SKIP validated baseline',flush=True);return read(folder/'result.json')
    ranking=[]
    for i,m in enumerate(baseline_pool(model),1):
        q=nominal_eligibility(model,m)
        ranking.append(dict(mapping=map_json(m),canonical_key=repr(key(m)),time_work_ticks=time_work(model,m),nominal=q))
        if i%250==0:print('TIME_FIRST POOL',i,'time-only, no energy ranking',flush=True)
    ranking.sort(key=lambda r:(r['time_work_ticks'],r['canonical_key']))
    csv_rows(folder/'time_ranked_pool.csv',ranking)
    ev=ModelEvaluator(model,folder/'evaluations',protocol(c));attempts=[];selected=None
    for index,row in enumerate(ranking,1):
        if not row['nominal']['qualified']:continue
        mapping=mapping_from(row['mapping']);r=call_evaluator(ev,f'TIME_FIRST_RANK_{index}',mapping)
        item=dict(rank=index,time_work_ticks=row['time_work_ticks'],rta_proven=r.rta_schedulable,mapping=row['mapping'])
        if r.rta_schedulable and r.bounds:
            q={mode:validated_trace(c,root,folder/'runtime'/mode,model,r,mode,'[TIME_FIRST]') for mode in c['runtime_modes']}
            item['traces']=q
            if any(x['status'] in ('ERROR','PARTIAL_WINDOW') for x in q.values()):
                save(folder/'attempts.json',[*attempts,item]);raise RuntimeError('Baseline runtime failed/incomplete; retain checkpoint, stop')
            if all(x['qualified'] for x in q.values()):selected=r;attempts.append(item);break
            # A time-ranked candidate failing the SAME experiment constraints
            # may be rejected; selection never consults its energy value.
            archive=folder/f'rejected_rank_{index}';shutil.move(str(folder/'runtime'),str(archive))
        attempts.append(item)
    save(folder/'attempts.json',attempts)
    if selected is None:raise RuntimeError('No time-ranked baseline satisfies the fixed experiment; no formal batch')
    raw=evaluate(model,reference_mapping(model,'time_first'),'RAW_TIME_FIRST_SUPPLEMENT')
    old_map=mapping_from(read(PRIOR/'screen.json')['time_first_feasible_baseline']['mapping'])
    old=evaluate(model,old_map,'LEGACY_COMMON_INITIAL')
    result=dict(qualified_time_first=facts(selected,model),time_work_ticks=time_work(model,selected.mapping),
        scope='finite pool; not global time-optimal',pool_size=len(ranking),
        selection='time work, canonical mapping; nominal, RTA and actual mixed constraints; no energy ranking',
        raw_time_first=facts(raw,model),legacy_common_initial=facts(old,model))
    save(folder/'selected_record.pkl.json',dict(candidate=selected.candidate,mapping=map_json(selected.mapping)))
    (folder/'selected_record.pkl').write_bytes(pickle.dumps(selected))
    save(folder/'rta_and_paths.json',clean(describe(selected,model)))
    for name,r in [('qualified',selected),('raw',raw),('legacy',old)]:save(folder/(name+'_power_components.json'),components(r))
    initials=[reference_mapping(model,'time_first'),selected.mapping,old.mapping]
    save(root/'shared_initials.json',[map_json(m) for i,m in enumerate(initials) if key(m) not in [key(x) for x in initials[:i]]])
    persist_evaluator(ev);save(folder/'result.json',result)
    save(root/'gates.json',gates(parameter_complete=True,semantics_valid=True,reproducible=True,scenario_qualified=True))
    print('BASELINE VALIDATED',len(ranking),'pool; selected time',result['time_work_ticks'],'power',selected.bounds.intersection,flush=True)
    return result


def search_worker(root,method,seed,index,total):
    root=Path(root);c=read(root/'campaign_config.json');model=Chapter4Input(root/'input.json')
    folder=root/'search'/f'{method}_s{seed}_b384';folder.mkdir(parents=True,exist_ok=True)
    label=f'[RUN {index:03}/{total:03}]';start=perf_counter();cpu_start=process_time()
    identity=dict(method=method,seed=seed,config_sha256=sha(root/'campaign_config.json'),initials_sha256=sha(root/'shared_initials.json'),driver_sha256=sha(__file__))
    if (folder/'run_manifest.json').exists() and read(folder/'run_manifest.json')!=identity:raise ValueError('Search resume identity changed')
    save(folder/'run_manifest.json',identity)
    if (folder/'result.json').exists():print(label,'SKIP completed search',method,seed,flush=True);return read(folder/'result.json')
    print(label,'START',method,'Seed',seed,'Unique budget384 fixed uniform',flush=True)
    try:
        ev=ModelEvaluator(model,folder/'evaluations',protocol(c));initials=[mapping_from(m) for m in read(root/'shared_initials.json')]
        def progress(e):
            d=e.get('statistic',e);g=d.get('generation');phase='BUDGET_FILL' if d.get('budget_fill_generation') else ''
            print(label,method,'Seed',seed,'Gen',None if g is None else g+1,phase,'Unique',d.get('unique_candidates',d.get('cumulative_unique_candidates')),'/384','RTA',d.get('cumulative_rta_feasible_candidates'),'Best',d.get('best_score',d.get('historical_best_score')),flush=True)
        result=run_mapping_search(method,model.hard_tasks,model.platform,
            {k:v for k,v in model.capabilities.items() if k[0]<len(model.hard_tasks)},model.search_power(),initials[0],
            lambda *args:call_evaluator(ev,*args),seed=seed,unique_budget=384,population_size=16,iterations=12,
            phase_iterations=1,elitism_ratio=.125,max_attempts=384*30,progress_interval=16,progress_callback=progress,
            operator_names=('LLH1','LLH2','LLH4','LLH5'),operator_selection_mode='fixed',additional_initial_mappings=tuple(initials[1:]))
        persist_evaluator(ev)
        csv_rows(folder/'candidates.csv',[dict(**facts(r,model),nominal=r.experiment_qualification,rta_called=r.rta_called) for r in result.records])
        csv_rows(folder/'incumbent_trajectory.csv',result.incumbent_trajectory)
        csv_rows(folder/'generation_statistics.csv',clean(result.generation_statistics))
        csv_rows(folder/'operator_evaluation_results.csv',clean(result.operator_evaluation_results))
        value=dict(method=method,seed=seed,unique=result.unique_candidates,duplicates=result.duplicate_requests,
            seconds=perf_counter()-start,cpu_seconds=process_time()-cpu_start,actual_new_rta_evaluations=ev.energy.new,cache_hits=ev.hits,
            rta_called=sum(r.rta_called for r in result.records),rta_pass=sum(r.rta_schedulable for r in result.records),
            best_score=result.best_score,stop_reason=result.stop_reason,qbit_updates=result.qbit_updates,
            final_operator_selection_probabilities=result.final_operator_selection_probabilities,
            training_winner=None,status='NO_FEASIBLE_MAPPING',trace_qualifications={},EXACT=None,DEPLOYMENT_APPROVED=False)
        if result.best_mapping is not None:
            r=ev.cache[key(result.best_mapping)];value.update(training_winner=facts(r,model),status='SEARCH_COMPLETE_VALIDATION_PENDING')
            save(folder/'power_components.json',components(r));save(folder/'rta_and_paths.json',clean(describe(r,model)))
        save(folder/'result.json',clean(value));print(label,'SEARCH COMPLETE',method,seed,'Unique',result.unique_candidates,'Best',result.best_score,flush=True)
        return value
    except Exception as exc:
        (folder/'error.log').write_text(traceback.format_exc(),encoding='utf-8')
        value=dict(method=method,seed=seed,status='SEARCH_ERROR',error=f'{type(exc).__name__}: {exc}',seconds=perf_counter()-start,EXACT=None)
        save(folder/'result.json',value);print(label,'ERROR',value['error'],flush=True);return value


def searches(config,root):
    c,_=initialize(config,root)
    if not (root/'baseline/result.json').exists():raise ValueError('Validated baseline required')
    matrix=[(m,s) for s in c['search_seeds'] for m in c['methods']];completed=0
    with ProcessPoolExecutor(max_workers=c['workers']) as executor:
        futures={executor.submit(search_worker,str(root),m,s,i,len(matrix)):(i,m,s) for i,(m,s) in enumerate(matrix,1)}
        for future in as_completed(futures):
            result=future.result();completed+=1
            print('GLOBAL SEARCH COMPLETED',completed,'/',len(matrix),result['method'],result['seed'],result['status'],flush=True)
            save(root/'search_progress.json',dict(completed=completed,total=len(matrix)))


def record_for(root,result):
    folder=root/'search'/f"{result['method']}_s{result['seed']}_b384"
    data=pickle.loads((folder/'evaluations/experiment_cache.pkl').read_bytes())['records']
    return data[key(mapping_from(result['training_winner']['mapping']))]


def recommendation_key(root,result):
    record=record_for(root,result)
    margin=min((t.deadline-record.rta_result.task_results[t.task_id].worst_response_time)/t.deadline for t in record.mapped_tasks)
    return result['best_score'],-margin,repr(key(record.mapping)),result['method'],result['seed']


def validate_worker(root,representative,group_index,total):
    root=Path(root);c=read(root/'campaign_config.json');model=Chapter4Input(root/'input.json')
    record=record_for(root,representative);gid=digest(map_json(record.mapping))[:16]
    folder=root/'validation'/gid;label=f'[TRACE {group_index:03}/{total:03}]'
    q={mode:validated_trace(c,root,folder/mode,model,record,mode,label) for mode in c['runtime_modes']}
    save(folder/'result.json',q);print(label,'COMPLETE',gid,{m:x['status'] for m,x in q.items()},flush=True)
    return gid,q


def validate_all(config,root):
    c,_=initialize(config,root)
    results=[read(p) for p in sorted((root/'search').glob('*/result.json'))]
    complete=[r for r in results if r.get('unique')==384 and r.get('training_winner')]
    if complete:
        selected=min(complete,key=lambda r:recommendation_key(root,r))
        frozen=dict(method=selected['method'],seed=selected['seed'],mapping=selected['training_winner']['mapping'],upper_mw=selected['best_score'],rule=c['recommendation_rule'])
        if (root/'recommendation_prevalidation.json').exists() and read(root/'recommendation_prevalidation.json')!=frozen:raise ValueError('Training-based recommendation changed')
        save(root/'recommendation_prevalidation.json',frozen)
    groups={}
    for r in complete:groups.setdefault(digest(r['training_winner']['mapping'])[:16],[]).append(r)
    with ProcessPoolExecutor(max_workers=c['workers']) as executor:
        futures={executor.submit(validate_worker,str(root),rs[0],i,len(groups)):gid for i,(gid,rs) in enumerate(sorted(groups.items()),1)}
        finished=0
        for future in as_completed(futures):
            gid,q=future.result();finished+=1
            for r in groups[gid]:
                folder=root/'search'/f"{r['method']}_s{r['seed']}_b384"
                r.update(trace_qualifications=q,runtime_witness_group=gid,
                    status='QUALIFIED' if all(x['qualified'] for x in q.values()) else 'WINNER_UNQUALIFIED_NOT_REPLACED')
                save(folder/'result.json',r)
            print('GLOBAL VALIDATION COMPLETED',finished,'/',len(groups),'unique mappings; retained',len(groups[gid]),'run identities',flush=True)
            save(root/'validation_progress.json',dict(completed=finished,total=len(groups),run_count=len(complete)))


def main():
    p=argparse.ArgumentParser();p.add_argument('--config',type=Path,default=DEFAULT);p.add_argument('--output',type=Path,default=OUTPUT)
    p.add_argument('--stage',choices=('baseline','searches','validate','analyze','all'),default='all');p.add_argument('--resume',action='store_true');p.add_argument('--dry-run',action='store_true')
    a=p.parse_args();root=a.output.resolve()
    if a.dry_run:
        c=load(a.config);print('DRY RUN: time-only qualified baseline, 30 paired searches, 11520 unique candidate cap, four fixed operators, workers',c['workers']);return
    if root.exists() and (root/'campaign_manifest.json').exists() and not a.resume:raise FileExistsError('Existing campaign requires --resume')
    if a.stage in ('baseline','all'):baseline(a.config,root)
    if a.stage in ('searches','all'):searches(a.config,root)
    if a.stage in ('validate','all'):validate_all(a.config,root)
    if a.stage in ('analyze','all'):
        from .formal_analysis import analyze
        analyze(root)


if __name__=='__main__':main()
