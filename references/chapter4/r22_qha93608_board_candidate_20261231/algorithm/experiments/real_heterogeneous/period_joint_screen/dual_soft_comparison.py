"""Three-method fixed-workload comparison, reusing audited complete QHA runs."""
import argparse
from copy import deepcopy
import hashlib
from itertools import islice
from pathlib import Path
import time
import traceback

from .core import (scene, read, save, write_config, Chapter4Input, references,
                   Evaluation, local_maps, code_hashes, facts)
from .runner import search_one, name
from .multiple_soft_eo import workload
from experiments.real_heterogeneous.eo_priority.cases import parameter_signature
from experiments.real_heterogeneous.eo_priority.runner import trace_metrics
from experiments.real_heterogeneous.pilot_validation import mixed_trace
from handoff.chapter4.formal_analysis.analysis import check_trace


def semantic_config(model):
    c=deepcopy(model.config)
    for item in [*c.get('sources',[]),*(t['graph_contract'] for t in c['tasks'])]:
        path=Path(item['path'])
        item['path']=str((model.path.parent/path).resolve() if not path.is_absolute() else path.resolve())
    return c


def audit_reuse(search, manifest, config):
    if search['method'] != 'QHA' or search['seed'] not in config['search_seeds']:
        raise ValueError('Unexpected reused method/seed')
    if search['search_unique'] != config['search_unique_budget'] or not search.get('winner'):
        raise ValueError('Cannot reuse an incomplete QHA search')
    if manifest['budget'] != config['search_unique_budget'] or manifest['local_candidate_cap'] != config['local_candidate_cap']:
        raise ValueError('Reused QHA budget differs')
    if manifest['evaluation_context']['code_sha256'] != code_hashes():
        raise ValueError('QHA evaluation code changed; do not silently reuse')
    if (manifest['population'], manifest['iterations'], manifest['phase_iterations'], manifest['elitism_ratio']) != (16,12,1,.125):
        raise ValueError('QHA frozen parameters differ')
    if manifest['operators'] != ['LLH1','LLH2','LLH4','LLH5'] or manifest['operator_selection'] != 'fixed_uniform':
        raise ValueError('QHA operators or selection differ')
    return True


def search_with_io_retry(config, output, sid, method, seed, label):
    # Windows scanners can briefly deny atomic cache replacement. Restart only
    # the deterministic search control, keeping the same seed and valid cache.
    # Do not catch mathematical errors or substitute an incomplete winner.
    for attempt in range(3):
        try:
            return search_one(config, output, sid, method=method, seed=seed, run_label=label)
        except PermissionError as exc:
            errors=output/'errors';errors.mkdir(exist_ok=True)
            (errors/f'{method}_{seed}_io_attempt{attempt+1}.log').write_text(traceback.format_exc(),encoding='utf-8')
            if attempt == 2:raise
            print(f'{label} IO RETRY {attempt+1}/2 | {exc} | same seed/cache',flush=True)
            time.sleep(.5)


def run(config_path, output, *, dry_run=False, resume=False):
    c=read(config_path);output=Path(output).resolve();source=Path(c['qha_study']).resolve()
    if c['methods'] != ['QHA','RANDOM','LLH_ONLY'] or c['coverage_constraint'] is not False:
        raise ValueError('Unconstrained paired three-method protocol required')
    p=c['scene'];sid=name(p['eo_period_ms'],p['sar_period_ms'],p['eo_deadline_ms'],p['sar_deadline_ms'])
    base=scene(p['eo_period_ms'],p['sar_period_ms'],eo_deadline=p['eo_deadline_ms'],sar_deadline=p['sar_deadline_ms'])
    qha=read(source/'qha_runs.json')
    if {r['seed'] for r in qha} != set(c['search_seeds']):raise ValueError('Paired QHA seed mismatch')
    hashes={}
    for r in qha:
        folder=Path(r['folder']).resolve();audit_reuse(r,read(folder/'manifest.json'),c)
        original=read(source/'cases'/sid/'input.json')
        if parameter_signature(original) != parameter_signature(base):raise ValueError('Pinned parameter mismatch')
        original_model=Chapter4Input(source/'cases'/sid/'input.json')
        if [(t.period,t.deadline,t.phase) for t in original_model.hard_tasks] != [
            (p['eo_period_ms'],p['eo_deadline_ms'],0),(p['sar_period_ms'],p['sar_deadline_ms'],0)]:
            raise ValueError('Reused QHA Hard release parameters differ')
        hashes[str(folder/'summary.json')]=hashlib.sha256((folder/'summary.json').read_bytes()).hexdigest()
    context=dict(config=c,source_sha256=hashes,code_sha256=code_hashes(),
        runner_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest())
    print('PLAN | 6 paired searches: reuse 2 complete QHA, run 4 Random/LLH-only | '
          '384 each + common local48 | 6 dual-Soft windows + TIME_FIRST baseline | 900001 ticks | no RM filter',flush=True)
    if dry_run:return
    if output.exists():
        if not resume:raise FileExistsError('Use --resume for existing output')
        if read(output/'manifest.json') != context:raise ValueError('Comparison resume context changed')
    output.mkdir(parents=True,exist_ok=True);save(output/'manifest.json',context)
    case=output/'cases'/sid;case.mkdir(parents=True,exist_ok=True)
    if not (case/'input.json').exists():write_config(case/'input.json',base)
    # Independently reproduce identical common preparation/initial conditions.
    model=Chapter4Input(case/'input.json');local=Evaluation(model,case/'local')
    for label,mapping in islice(local_maps(model,references(model)),c['local_candidate_cap']):local(label,mapping)
    rows=[]
    matrix=[(method,seed) for method in c['methods'] for seed in c['search_seeds']]
    if c['include_time_first_baseline']:matrix.append(('TIME_FIRST',0))
    for index,(method,seed) in enumerate(matrix,1):
        label=f'[RUN {index:03d}/{len(matrix):03d}]'
        run_name=f'{method}_s{seed}';folder=output/'runs'/run_name;folder.mkdir(parents=True,exist_ok=True)
        if (folder/'result.json').exists() and read(folder/'result.json')['run_status']=='COMPLETE':
            rows.append(read(folder/'result.json'));print(f'{label} SKIP | {run_name}',flush=True)
            save(output/'summary.json',rows);continue
        print(f'{label} START | {run_name}',flush=True)
        try:
            if method=='QHA':
                search=deepcopy(next(r for r in qha if r['seed']==seed))
                print(f'{label} REUSE | completed 384 QHA search; no repeated RTA/search',flush=True)
                old=read(Path(search['folder'])/'manifest.json')
                old_records=read(Path(search['folder'])/'candidates.json')
                if len(old_records)!=search['total_distinct_evaluated']:raise ValueError('Reused candidate count mismatch')
            elif method=='TIME_FIRST':
                record=local('TIME_FIRST',references(model)[0][1])
                search=dict(method=method,seed=seed,search_unique=0,status='BOUND_ONLY',
                    winner=facts(record,model),seconds=0,cycle=dict(status='N/A_NOT_EVALUATED'))
            else:
                search=search_with_io_retry(c,output,sid,method,seed,label)
                old=read(Path(search['folder'])/'manifest.json')
            if method!='TIME_FIRST':
                expected=read(Path(qha[0]['folder'])/'manifest.json')['initials']
                if old['initials']!=expected:raise ValueError('Initial candidate sets differ across methods')
                if search['search_unique']!=c['search_unique_budget']:raise ValueError('Search budget not completed')
            if not search.get('winner') or not search['winner']['rta_pass']:
                result=dict(run=run_name,method=method,seed=seed,run_status='NO_RTA_PROVEN_WINNER',search=search)
            else:
                if not (folder/'input.json').exists():write_config(folder/'input.json',workload(base,
                    c['soft_count'],c['soft_period_ms'],c['base_offset_ms']))
                mixed_model=Chapter4Input(folder/'input.json')
                mapping={tuple(map(int,k.split(':'))):v for k,v in search['winner']['mapping'].items()}
                evaluation=Evaluation(mixed_model,folder/'evaluation')
                record=evaluation('FINAL_MAPPING',mapping)
                if not record.rta_schedulable:raise ValueError('Rebuilt winner lost RTA')
                # Copy prior finished QHA window byte-for-byte when the model
                # mapping and common window have already been validated.
                if method=='QHA' and not (folder/'mixed_runtime.json').exists():
                    import shutil
                    previous=(source/read(source/'summary.json')['selected_case'] if
                        seed==read(source/'qha_source.json')['seed'] else source/'comparison'/run_name)
                    prior_model=Chapter4Input(previous/'input.json')
                    if semantic_config(prior_model) != semantic_config(mixed_model):raise ValueError('Reused mixed input differs')
                    previous_interface=read(previous/'runtime_interface.json')
                    actual={(t['id'],n['id']):n['map'] for t in previous_interface['hard_tasks'] for n in t['nodes']}
                    if actual!=mapping:raise ValueError('Reused trace mapping differs')
                    for f in ('mixed_runtime.json','runtime_trace.json'):shutil.copy2(previous/f,folder/f)
                if not (folder/'mixed_runtime.json').exists() or read(folder/'mixed_runtime.json')['ticks']<c['runtime_ticks']:
                    mixed_trace(record,mixed_model,folder,c['runtime_ticks'],wall_seconds=c['runtime_wall_seconds'],
                        progress_callback=lambda e:print(f'{label} MIXED | Tick {e["ticks"]}/{e["target"]} | '
                            f'Hard {e["hard_completed"]} Soft {e["soft_completed"]}',flush=True))
                mixed=trace_metrics(folder,mixed_model);check_trace(mixed,read(folder/'runtime_trace.json'))
                result=dict(run=run_name,method=method,seed=seed,
                    run_status='COMPLETE' if mixed['horizon_complete'] else 'INCOMPLETE_WALL_BUDGET',
                    search=search,mixed_folder=str(folder),reused_search=method=='QHA',
                    reused_trace=method=='QHA',coverage_filter_applied=False)
            save(folder/'result.json',result)
        except Exception as exc:
            errors=output/'errors';errors.mkdir(exist_ok=True)
            (errors/f'{run_name}.log').write_text(traceback.format_exc(),encoding='utf-8')
            result=dict(run=run_name,method=method,seed=seed,run_status='ERROR',error=f'{type(exc).__name__}: {exc}')
            save(folder/'result.json',result);print(f'{label} ERROR | {result["error"]}',flush=True)
        rows.append(result);save(output/'summary.json',rows)
        print(f'{label} COMPLETE | {result["run_status"]} | Finished {index}/{len(matrix)}',flush=True)
    from .dual_soft_comparison_analysis import analyze
    analyze(output)
    return rows


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--config',type=Path,default=Path(__file__).with_name('dual_soft_comparison.json'))
    p.add_argument('--output',type=Path,required=True);p.add_argument('--dry-run',action='store_true')
    p.add_argument('--resume',action='store_true');a=p.parse_args()
    run(a.config,a.output,dry_run=a.dry_run,resume=a.resume)


if __name__=='__main__':main()
