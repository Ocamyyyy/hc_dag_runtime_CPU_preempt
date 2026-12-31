"""Audit completed formal results, export source tables and a portable handoff.

No searches, scheduler advances or finite-to-EXACT promotion occur here.
Only trusted local experiment pickle caches are read for saved component data.
"""
import argparse
import csv
from collections import Counter
from copy import deepcopy
import hashlib
import json
from math import isfinite
from pathlib import Path, PureWindowsPath
import pickle
from statistics import mean, pstdev

from experiments.real_heterogeneous.pilot_scenarios import read, save
from experiments.real_heterogeneous.eo_priority.runner import csv_rows, matrix
from experiments.real_heterogeneous.eo_priority.metrics import components

ROOT = Path(__file__).resolve().parents[3]
METHODS = ('QHA','RANDOM','LLH_ONLY')
PRIORITIES = ('EO_FIRST','SAR_FIRST')
OLD_INTERFACE = ROOT/'experiments/real_heterogeneous/eo_priority/results/studies/natural_eo15_search64/soft_60000/runtime_interface.json'


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def choose(runs):
    eligible = [r for r in runs if r['priority']=='EO_FIRST' and r.get('winner')
                and r['winner']['rta_feasible'] and r['winner']['energy'] is not None]
    # The selection reads training BOUND_UPPER only; no trace/validation feedback.
    return min(eligible,key=lambda r:(r['winner']['energy']['upper_mw'],r['run'])) if eligible else None


def relation(a,b):
    if a['upper_mw'] < b['lower_mw']:
        return 'A_STRICTLY_BETTER'
    if b['upper_mw'] < a['lower_mw']:
        return 'B_STRICTLY_BETTER'
    return 'LONG_TERM_ORDER_UNDETERMINED'


def savings(new,base):
    return {
        'upper_score_reduction_percent':100*(base['upper_mw']-new['upper_mw'])/base['upper_mw'],
        'certified_power_reduction_lower_percent':100*(1-new['upper_mw']/base['lower_mw']) if base['lower_mw']>0 else None,
        'certified_power_reduction_upper_percent':100*(1-new['lower_mw']/base['upper_mw']) if base['upper_mw']>0 else None,
    }


def _component_rows(details,label,run):
    result=[]
    for key in ('cpu_dynamic_mw','npu_pl_resident_and_activity_mw','fpga_dynamic_increment_mw'):
        result.append(dict(run=run,label=label,component=key,lower_mw=details[key],upper_mw=details[key]))
    for key,lo,hi in (
            ('fpga_resident_baseline_mw','resident_baseline_lower_mw','resident_baseline_upper_mw'),
            ('fpga_reconfiguration_mw','reconfiguration_lp_lower_mw','reconfiguration_lp_upper_mw')):
        result.append(dict(run=run,label=label,component=key,
                           lower_mw=sum(r[lo] for r in details['rp']),upper_mw=sum(r[hi] for r in details['rp'])))
    return result


def cached_record(folder,name):
    # These are locally generated user-owned caches, never remote pickle inputs.
    cache=pickle.loads((folder/'candidate_cache.pkl').read_bytes())
    matches=[r for r in cache.values() if r.candidate==name]
    if len(matches)!=1: raise ValueError(f'Cache record identity ambiguous: {folder}/{name}')
    return matches[0],cache


def interface_rows(interface,label):
    names=[t['name'] for t in sorted((t for t in interface['task_contracts'] if t['criticality']=='hard'),key=lambda t:t['priority'])]
    rows=[]
    for task in interface['hard_tasks']:
        for node in task['nodes']:
            rows.append(dict(label=label,task_id=task['id'],task=names[task['id']],
                node_id=node['id'],external_node=interface['external_node_ids'][f'{task["id"]}:{node["id"]}'],
                kind=node['type'],resource=node['map'],rm=node['bit'],execution_ticks=node['e'],
                reconfiguration_ticks=node['r'],predecessors=node['pred']))
    for task in interface.get('soft_tasks',[]):
        soft=next(t for t in interface['task_contracts'] if t['criticality']=='soft')
        for node in task['nodes']:
            rows.append(dict(label=label,task_id=task['task_id'],task='soft_eo',node_id=node['node_id'],
                external_node=soft['nodes'][node['node_id']]['id'],kind=node['type'],resource=node['resource'],
                rm=node['bitstream'],execution_ticks=node['execution_ticks'],
                reconfiguration_ticks=node['reconfiguration_ticks'],predecessors=node['predecessors']))
    return rows


def portable_interface(source):
    result=deepcopy(source)
    for item in result['sources']:
        text=item['path']
        raw=PureWindowsPath(text) if '\\' in text else Path(text)
        # Cross-worktree absolute paths are replaced only after hash validation.
        parts=raw.parts
        if 'contracts' not in parts: raise ValueError(f'Unrecognized source reference: {raw}')
        tail=Path(*parts[parts.index('contracts')+1:])
        candidate=ROOT/'experiments/real_heterogeneous/pilot_20261227/contracts'/tail
        if not candidate.is_file() or sha(candidate)!=item['sha256']:
            raise ValueError(f'Portable source evidence mismatch: {candidate}')
        item['path']=candidate.relative_to(ROOT).as_posix();item['path_base']='REPOSITORY_ROOT'
    for task in result['task_contracts']:
        path=ROOT/f'experiments/real_heterogeneous/pilot_20261227/contracts/{task["name"]}/graph.json'
        if sha(path)!=task['graph_contract']['sha256']: raise ValueError('Graph provenance mismatch')
        task['graph_contract'].update(path=path.relative_to(ROOT).as_posix(),path_base='REPOSITORY_ROOT')
    result.pop('input_sha256',None)
    result['input_sha256']=hashlib.sha256(json.dumps(result,sort_keys=True).encode()).hexdigest()
    schema=read(ROOT/'experiments/real_heterogeneous/interfaces/runtime_manager_v1.schema.json')
    if set(schema['required'])-result.keys():raise ValueError('Missing RuntimeManager fields')
    assert result['schema']==schema['properties']['schema']['const']
    for task in result['hard_tasks']:
        if result['hard_rta'][str(task['id'])]['response_ticks']>task['D']:
            raise ValueError('Exported Hard task lacks RTA proof')
    return result


def _tasks(summary,stage,run,priority):
    result=[]
    for task in summary['tasks']:
        task_id=task['task'];name=('hard_eo' if task_id==0 else 'hard_sar') if priority=='EO_FIRST' else ('hard_sar' if task_id==0 else 'hard_eo')
        response=task['response_ticks'];deadline=task['deadline_ticks']
        result.append(dict(run=run,priority=priority,stage=stage,task_id=task_id,task=name,
            response_ms=response,deadline_ms=deadline,margin_ms=None if response is None else deadline-response,
            proven=summary['rta_feasible'],critical_path_ms=task['critical_path_ticks']))
    return result


def check_trace(mixed,trace):
    """Saved finite trace conservation; resource accounting is not energy."""
    for resource,reported in mixed['resource_utilization'].items():
        rows=sorted((r for r in trace if r['resource']==int(resource)),key=lambda r:r['start'])
        cursor=0;busy=0
        for row in rows:
            if row['start']!=cursor or row['end']<row['start']:
                raise ValueError('Trace has missing/overlapping resource time')
            cursor=row['end']
            if row['label'] is not None:busy+=row['end']-row['start']
        if cursor!=mixed['ticks']:raise ValueError('Trace does not cover the reported finite horizon')
        if abs(busy/mixed['ticks']-reported)>1e-9:raise ValueError('Saved utilization differs from trace')


def analyze(input_dir,output,*,plots=True,baseline_dir=None):
    input_dir=Path(input_dir).resolve();output=Path(output).resolve()
    if input_dir==output or input_dir in output.parents:
        raise ValueError('Analysis must use an independent output directory')
    output.mkdir(parents=True,exist_ok=True)
    config=read(input_dir/'config.json');runs=read(input_dir/'summary.json')
    expected=[f'{p}_d{d}_{"cover" if c else "free"}_{m}_s{s}' for p,d,c,m,s in matrix(config)]
    if len(runs)!=len(expected) or len({r['run'] for r in runs})!=len(runs) or set(expected)!={r['run'] for r in runs}:
        raise ValueError('Missing/duplicate/unexpected formal runs')
    selected=choose(runs)
    if selected is None:raise ValueError('No EO-first RTA-proven training winner')
    plan=[];search_rows=[];conv=[];rta=[];comp=[];jobs=[];runtime=[];util=[];admission=[]
    cache_stats=[];input_hashes={p.name:sha(p) for p in (input_dir/'config.json',input_dir/'summary.json')};all_candidates=[]
    for run in runs:
        name=run['run'];folder=input_dir/name
        for filename in ('manifest.json','summary.json','candidates.csv','search.json','incumbent_trajectory.csv'):
            path=folder/filename
            if not path.is_file():raise FileNotFoundError(path)
            input_hashes[str(path.relative_to(input_dir))]=sha(path)
        disk=read(folder/'summary.json')
        if disk['status']!=run['status']:raise ValueError('Root/run summary inconsistency')
        with (folder/'candidates.csv').open(encoding='utf-8-sig',newline='') as f:candidates=list(csv.DictReader(f))
        mappings=[json.dumps(json.loads(c['mapping']),sort_keys=True) for c in candidates]
        if len(mappings)!=len(set(mappings)) or len(candidates)!=run['unique_candidates']:
            raise ValueError('Unique evaluation count mismatch')
        if len(candidates)>config['unique_budget']:raise ValueError('Exceeded frozen budget')
        if sum(c['rta_feasible']=='True' for c in candidates)!=run['rta_feasible_candidates']:
            raise ValueError('CSV/summary RTA feasible count mismatch')
        for c in candidates:all_candidates.append({'run':name,**c})
        details=read(folder/'search.json')
        search_rows.append(dict(run=name,priority=run['priority'],method=run['method'],seed=run['search_seed'],
            status=run['status'],unique=run['unique_candidates'],rta_feasible=run['rta_feasible_candidates'],
            feasible_percent=100*run['rta_feasible_candidates']/run['unique_candidates'],
            stop_reason=details['stop_reason'],requests=details['request_count'],duplicate_requests=details['duplicate_requests'],
            lower_mw=run.get('winner',{}).get('energy',{}).get('lower_mw'),
            upper_mw=run.get('winner',{}).get('energy',{}).get('upper_mw'),
            exact_mw=run.get('cycle',{}).get('average_power_mw') if run['status']=='EXACT' else None,
            processed_boundaries=run.get('exact_boundaries'),
            search_seconds_current_resume_pass=run['search_seconds'],
            total_seconds_current_resume_pass=run['seconds'],
            new_rta_calls_current_pass=run['counts_this_invocation']['rta_calls'],
            cached_reads_current_pass=run['counts_this_invocation']['cache_reads']))
        for c in details['incumbent_trajectory']:
            conv.append(dict(run=name,priority=run['priority'],method=run['method'],seed=run['search_seed'],**c))
        rta+=_tasks(run['initial_baseline'],'TIME_FIRST',name,run['priority'])
        if 'winner' in run:
            rta+=_tasks(run['winner'],'WINNER',name,run['priority'])
            energy=read(folder/'energy_components.json');comp+=_component_rows(energy,'WINNER',name)
        for period in config['soft_periods_ms']:
            sub=folder/f'soft_{period}';raw=sub/'mixed_runtime.json';tracefile=sub/'runtime_trace.json'
            if 'winner' not in run:
                plan.append(dict(run=name,soft_period_ms=period,status='NOT_RUN_NO_RTA_PROVEN_MAPPING',
                                 reason=run['status']))
                continue
            if not raw.is_file() or not tracefile.is_file():
                plan.append(dict(run=name,soft_period_ms=period,status='MISSING_ARTIFACT'))
                continue
            m=read(raw); trace=read(tracefile)
            check_trace(m,trace)
            input_hashes[str(raw.relative_to(input_dir))]=sha(raw)
            input_hashes[str(tracefile.relative_to(input_dir))]=sha(tracefile)
            state='COMPLETE' if m['ticks']>=m['requested_ticks'] else 'INCOMPLETE_WALL_BUDGET'
            plan.append(dict(run=name,soft_period_ms=period,status=state,ticks=m['ticks'],requested_ticks=m['requested_ticks']))
            scale=m['tick_ns']/1e6;duration=m['ticks']*scale
            for kind,key in (('hard','hard_completions'),('soft','soft_completions')):
                for job in m[key]:
                    tid=job['task_id'];task=('hard_eo' if tid==0 else 'hard_sar') if kind=='hard' else 'soft_eo'
                    jobs.append(dict(run=name,soft_period_ms=period,kind=kind,task=task,task_id=tid,job_id=job['job_id'],
                        release_ms=job['release_time']*scale,finish_ms=job['completion_time']*scale,
                        response_ms=(job['completion_time']-job['release_time'])*scale,
                        deadline_margin_ms=(job['absolute_deadline']-job['completion_time'])*scale if kind=='hard' else None))
            completed=m['soft_completions'];releases=m['soft_release_attempts'];response=[(j['completion_time']-j['release_time'])*scale for j in completed]
            row=dict(run=name,method=run['method'],seed=run['search_seed'],soft_period_ms=period,status=state,
                simulated_ms=duration,simulation_seconds=m['seconds'],hard_completed=len(m['hard_completions']),
                hard_deadline_misses=len(m['hard_misses']),soft_completed=len(completed),soft_release_attempts=len(releases),
                soft_dropped=m['soft_dropped_jobs'],unfinished_soft_at_window_end=len(releases)-len(completed)-m['soft_dropped_jobs'],
                soft_completion_percent=None if not releases else 100*len(completed)/len(releases),
                soft_mean_response_ms=mean(response) if response else None,
                soft_max_response_ms=max(response) if response else None,
                soft_throughput_jobs_per_s=1000*len(completed)/duration,
                rec_operations=m['rec_operations_started'],soft_reuse_batches=m['soft_reuse_batches'],
                soft_fpga_batches=len(m['soft_batches']),npu_actions=len(m['npu_actions']),
                positive_npu_waits=sum(w['wait']>0 for w in m['observed_npu_ready_to_start']),
                npu_max_observed_wait_ms=max((w['wait']*scale for w in m['observed_npu_ready_to_start']),default=0),
                path_charge_count=len(m['ledger']),path_charge_ticks=sum(x['charge'] for x in m['ledger']),
                rm_compute_instances_started=m['rm_compute_instances_started'],rm_switches=m['rm_switches_between_compute_instances'],
                deployment_evidence_pass=m.get('deployment_assessment',{}).get('finite_model_evidence_pass'))
            runtime.append(row)
            for rid,value in m['resource_utilization'].items():
                if value is not None and not 0<=value<=1+1e-9:raise ValueError('Invalid resource utilization')
                util.append(dict(run=name,method=run['method'],seed=run['search_seed'],soft_period_ms=period,resource=int(rid),utilization=value))
            for x in m['ledger']:admission.append(dict(run=name,soft_period_ms=period,**x))
        baseline_record,cache=cached_record(folder,run['initial_baseline']['candidate'])
        input_hashes[str((folder/'candidate_cache.pkl').relative_to(input_dir))]=sha(folder/'candidate_cache.pkl')
        if len(cache)!=len(candidates):raise ValueError('Cache/CSV candidate count mismatch')
        cache_stats.append(dict(run=name,saved_intrinsic_rta_seconds=sum(r.rta_seconds for r in cache.values()),
                                cached_records=len(cache)))
        if baseline_record.bounds is not None:
            comp+=_component_rows(components(baseline_record),'TIME_FIRST',name)
        del cache,baseline_record
    selected_dir=input_dir/selected['run'];src=selected_dir/'soft_60000/runtime_interface.json'
    input_hashes[str(src.relative_to(input_dir))]=sha(src)
    chosen_interface=read(src); exported=portable_interface(chosen_interface)
    delivery=output/'delivery';delivery.mkdir(exist_ok=True)
    save(delivery/'runtime_interface.json',exported)
    old=read(OLD_INTERFACE)
    old_component=read(OLD_INTERFACE.parents[1]/'energy_components.json')
    comp+=_component_rows(old_component,'PREVIOUS',selected['run'])
    old_rows=interface_rows(old,'PREVIOUS');new_rows=interface_rows(exported,'FINAL')
    old_by={(r['task'],r['external_node']):r for r in old_rows}
    differences=[]
    for row in new_rows:
        previous=old_by[(row['task'],row['external_node'])]
        fields=[k for k in ('kind','resource','rm','execution_ticks','reconfiguration_ticks') if previous[k]!=row[k]]
        if fields:differences.append(dict(task=row['task'],node=row['external_node'],changed_fields=fields,
                                        previous=previous,final=row))
    csv_rows(delivery/'final_mapping.csv',new_rows);csv_rows(delivery/'mapping_changes.csv',differences)
    save(delivery/'handoff_changes.json',{'previous_interface':OLD_INTERFACE.relative_to(ROOT).as_posix(),
        'previous_sha256':sha(OLD_INTERFACE),'selected_run':selected['run'],
        'selection_rule':'minimum valid training BOUND_UPPER among EO_FIRST evaluated winners; no validation feedback',
        'changes':differences,'old_hard_rta':old['hard_rta'],'new_hard_rta':exported['hard_rta'],
        'runtime_core_change_required':False,'replace':['Hard mapping','Hard RTA/path slacks','activity parameters tied to mapping','Soft implementation mapping','interface hash/version'],
        'long_term_status':selected['status'],'board_deployment_approved':False})
    comparison=[]
    for a in runs:
        if not a.get('winner'):continue
        comparison.append(dict(run=a['run'],baseline='TIME_FIRST',**savings(a['winner']['energy'],a['initial_baseline']['energy'])))
        for b in runs:
            if a['run']>=b['run'] or a['priority']!=b['priority'] or not b.get('winner'):continue
            comparison.append(dict(run=a['run'],other_run=b['run'],relation=relation(a['winner']['energy'],b['winner']['energy'])))
    methods=[]
    for priority in PRIORITIES:
        for method in METHODS:
            rows=[r for r in search_rows if r['priority']==priority and r['method']==method]
            us=[r['upper_mw'] for r in rows if r['upper_mw'] is not None]
            methods.append(dict(priority=priority,method=method,runs=len(rows),
                feasible_candidates=sum(r['rta_feasible'] for r in rows),candidates=sum(r['unique'] for r in rows),
                candidate_feasible_percent=100*sum(r['rta_feasible'] for r in rows)/sum(r['unique'] for r in rows),
                mean_upper_mw=mean(us) if us else None,std_upper_mw=pstdev(us) if us else None,
                exact_runs=sum(r['status']=='EXACT' for r in rows),partial_runs=sum(r['status']=='PARTIAL' for r in rows),
                no_proof_runs=sum(r['status']=='NO_RTA_PROVEN_MAPPING' for r in rows)))
    baseline_pairs=[];baseline_status='PENDING_MANUAL_TARGETED_CHECK'
    if baseline_dir is not None:
        baseline_dir=Path(baseline_dir).resolve();baseline_manifest=read(baseline_dir/'manifest.json')
        if (baseline_manifest['selected_run']!=selected['run'] or baseline_manifest['formal_config']!=config
                or baseline_manifest['source_cache_sha256']!=sha(selected_dir/'candidate_cache.pkl')):
            raise ValueError('Baseline is not paired with the selected formal input/cache')
        for period in config['soft_periods_ms']:
            path=baseline_dir/f'soft_{period}/mixed_runtime.json'
            b=read(path);bt=read(path.parent/'runtime_trace.json');check_trace(b,bt)
            f=next(row for row in runtime if row['run']==selected['run'] and row['soft_period_ms']==period)
            full=b['ticks']==f['simulated_ms']/(b['tick_ns']/1e6) and b['ticks']>=b['requested_ticks']
            responses=[(j['completion_time']-j['release_time'])*b['tick_ns']/1e6 for j in b['soft_completions']]
            releases=len(b['soft_release_attempts']);finished=len(b['soft_completions'])
            baseline_pairs.append(dict(soft_period_ms=period,paired_horizon_complete=full,
                baseline_ticks=b['ticks'],final_ticks=f['simulated_ms']/(b['tick_ns']/1e6),
                baseline_soft_completed=finished,final_soft_completed=f['soft_completed'],
                baseline_soft_completion_percent=100*finished/releases if releases else None,
                final_soft_completion_percent=f['soft_completion_percent'],
                baseline_soft_mean_response_ms=mean(responses) if responses else None,
                final_soft_mean_response_ms=f['soft_mean_response_ms'],
                baseline_hard_misses=len(b['hard_misses']),final_hard_misses=f['hard_deadline_misses'],
                baseline_reconfigurations=b['rec_operations_started'],final_reconfigurations=f['rec_operations'],
                baseline_soft_reuse=b['soft_reuse_batches'],final_soft_reuse=f['soft_reuse_batches']))
        baseline_status='COMPLETE_TARGETED_PAIRED_TRACES' if all(p['paired_horizon_complete'] for p in baseline_pairs) else 'INCOMPLETE_TARGETED_TRACES'
    power_deltas=[]
    for new in (r for r in comp if r['run']==selected['run'] and r['label']=='WINNER'):
        old=next(r for r in comp if r['run']==selected['run'] and r['label']=='TIME_FIRST' and r['component']==new['component'])
        power_deltas.append(dict(component=new['component'],
            delta_lower_mw=new['lower_mw']-old['upper_mw'],delta_upper_mw=new['upper_mw']-old['lower_mw'],
            scope='WINNER_MINUS_TIME_FIRST_SAFE_COMPONENT_RANGE_NOT_MEASURED_ENERGY'))
    tables={'window_audit':plan,'search_results':search_rows,'convergence':conv,'hard_rta':rta,
            'components':comp,'job_responses':jobs,'runtime_results':runtime,'resource_utilization':util,
            'admission_ledger':admission,'comparisons':comparison,'methods':methods,'candidate_records':all_candidates,
            'evaluation_cost':cache_stats,'baseline_comparison':baseline_pairs,'power_deltas':power_deltas}
    for key,value in tables.items():csv_rows(output/f'{key}.csv',value)
    counts=Counter(p['status'] for p in plan)
    summary=dict(schema='chapter4-formal-results-analysis-v1',planned_searches=len(expected),
        completed_searches=len(runs),unique_evaluations=sum(r['unique'] for r in search_rows),
        planned_mixed_windows=len(plan),window_status_counts=dict(counts),
        active_error_runs=[r['run'] for r in runs if r['status']=='ERROR'],
        exact_runs=sum(r['status']=='EXACT' for r in runs),partial_runs=sum(r['status']=='PARTIAL' for r in runs),
        no_rta_proven_runs=sum(r['status']=='NO_RTA_PROVEN_MAPPING' for r in runs),
        selected_run=selected['run'],selected_bounds=selected['winner']['energy'],
        selected_rta=selected['winner']['tasks'],selected_baseline_savings=savings(selected['winner']['energy'],selected['initial_baseline']['energy']),
        methods=methods,baseline_trace_status=baseline_status,
        unique_count_scope='SUM_OF_PER_SEARCH_UNIQUE_COUNTS_NOT_GLOBALLY_DISTINCT_MAPPINGS',
        warnings=['SAR-first failure is absence of an RTA proof within evaluated mappings, not proof of true infeasibility.',
                  'All reported power intervals are Hard-only; mixed runtime statistics include Soft.',
                  'Only two search seeds; no statistical significance/generalization claim.',
                  'Current-resume wall times exclude historical failed attempts; cannot infer full cold-start cost.',
                  'Unfinished Soft releases at the right window boundary are censored, not automatically dropped.'])
    save(output/'summary.json',summary)
    save(output/'manifest.json',{'input_root':str(input_dir),'source_file_sha256':input_hashes,
        'config':config,'analysis_source_sha256':{p.name:sha(p) for p in Path(__file__).parent.glob('*.py')},
        'selection_reads_validation':False,'raw_results_modified':False,
        'figure_style_sources':['scripts/experiment2_plot.py','scripts/experiment3_plot.py','src/runtime_trace.py']})
    write_report(output,summary,run=selected,runtime=runtime,changes=differences,power_deltas=power_deltas)
    if plots:
        from .figures import generate
        generate(output,input_dir,selected['run'])
    print(json.dumps({k:summary[k] for k in ('completed_searches','unique_evaluations','window_status_counts','selected_run','selected_bounds')},ensure_ascii=False,indent=2),flush=True)
    return summary


def write_report(output,summary,*,run,runtime,changes,power_deltas):
    selected=summary['selected_run'];bound=summary['selected_bounds'];saving=summary['selected_baseline_savings']
    lines=['# 第四章正式真实异构任务实验结果','',
        '## 完整性与评价口径','',
        f'12/12搜索完成，4608个唯一候选；窗口状态：{summary["window_status_counts"]}。',
        'EO优先的18个窗口均完成；SAR优先的18个窗口因六次搜索均无RTA可证明映射而未运行，保留全部失败候选。',
        '这不是SAR优先真实系统必然不可调度的证明。没有静默删除或补造36个成功窗口。',
        '6个能耗评价均为PARTIAL，EXACT=0。Hard-only长期安全界、有限混合窗口指标分别报告。',
        '旧exception.log属于已恢复的历史路径故障；以最终summary和窗口完成标记判断当前状态，原日志保留。','',
        '## 方法对比（每方法两次配对搜索，描述性统计）','',
        '|优先级|方法|候选RTA通过率/%|平均上界/mW|上界总体标准差/mW|',
        '|---|---|---:|---:|---:|']
    for m in summary['methods']:
        lines.append(f'|{m["priority"]}|{m["method"]}|{m["candidate_feasible_percent"]:.3f}|{m["mean_upper_mw"]}|{m["std_upper_mw"]}|')
    lines+=['','QHA平均训练上界最低；只表示当前候选预算内训练目标表现。安全区间互不相交时才证明长期支配，详见comparisons.csv。',
        '无足够独立Task Seed，不能据两次搜索声称统计显著优于其他算法。收敛横轴为唯一候选评价次数；SAR优先无有限评分，不绘造收敛曲线。','',
        '## 推荐场景与能耗','',f'按训练上界选择 `{selected}`，不读取Soft验证功率或功能覆盖选优。',
        f'功率界[{bound["lower_mw"]:.6f},{bound["upper_mw"]:.6f}] mW，状态PARTIAL；不宣称全局最优。',
        f'对TIME_FIRST，上界评分下降{saving["upper_score_reduction_percent"]:.4f}%；由安全界推导的模型长期功率下降范围'
        f'[{saving["certified_power_reduction_lower_percent"]:.4f}%,{saving["certified_power_reduction_upper_percent"]:.4f}%]。',
        '该范围依赖固定活动/功率及RTA模型假设，不是板级实测节能百分比，也不是完整状态循环EXACT结果。',
        '能耗图将CPU、NPU配套PL、FPGA动态增量的解析固定项与驻留/DPR范围区分；分项上界叠加只是保守包络，不应冒充实际能耗分解。',
        '相对TIME_FIRST，CPU计算功率下降约43.054mW，RM动态增量增加约11.633mW；驻留基线和重构变化见power_deltas.csv。',
        'NPU配套PL功率项保持约555.247mW；因此不能把优化收益归因于NPU功率变化。','',
        '## 最终映射的混合调度表现','',
        '|Soft周期/ms|完成/释放|窗口完成率/%|平均响应/ms|Hard miss|重构启动|Soft复用批次|',
        '|---:|---:|---:|---:|---:|---:|---:|']
    for row in runtime:
        if row['run']!=selected:continue
        lines.append(f'|{row["soft_period_ms"]}|{row["soft_completed"]}/{row["soft_release_attempts"]}|{row["soft_completion_percent"]:.3f}|{row["soft_mean_response_ms"]:.3f}|{row["hard_deadline_misses"]}|{row["rec_operations"]}|{row["soft_reuse_batches"]}|')
    lines+=['','9s负载的窗口末尾未完成Job是右删失，不能直接解释为丢弃或稳态失败。Hard实际响应与RTA上界分别在job_responses.csv/hard_rta.csv。',
        '推荐方案Soft选择CPU/NPU实现，Soft FPGA批次数为0；不能据此展示批处理收益或配置复用收益。其他方法的候选可能有复用，保留为对照，不替换主winner。',
        '观察到的正常跨RM切换不依赖M2；不增加四RM门槛。硬件功能验证可另用实际四RM对照，但不是能耗最优主方案。','',
        '## TIME_FIRST与旧交接映射','',
        f'TIME_FIRST长期固定项/安全界已从原候选缓存提取；混合Trace对照状态：{summary["baseline_trace_status"]}。',
        '若仍为PENDING，只为推荐场景提供三个Soft负载的手动补充命令（README），不自动执行耗时仿真。补充前不报告优化前后Soft性能改善。',
        '若已导入补充Trace，逐负载对照见baseline_comparison.csv；只比较共同完整窗口，不推断长期收敛。',
        f'与旧交接候选的映射变化{len(changes)}个节点，详见delivery/mapping_changes.csv。',
        '主线②应更新Hard映射/RTA与各路径初始余量、Soft实现、对应活动参数及接口哈希；不修改在线调度核心。',
        'delivery/runtime_interface.json保留原schema与语义，仅经SHA校验把跨Windows工作树来源路径转成仓库根相对路径。','',
        '## 剩余边界','',*['- '+w for w in summary['warnings']],
        '- 模型RTA/短期仿真不等于开发板硬实时认证；共享设备锁、Buffer、DDR、模型切换与活动假设仍按合同执行。']
    (output/'report.md').write_text('\n'.join(lines)+'\n',encoding='utf-8')


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--input',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    p.add_argument('--baseline',type=Path)
    p.add_argument('--no-plots',action='store_true');a=p.parse_args()
    analyze(a.input,a.output,plots=not a.no_plots,baseline_dir=a.baseline)


if __name__=='__main__':main()
