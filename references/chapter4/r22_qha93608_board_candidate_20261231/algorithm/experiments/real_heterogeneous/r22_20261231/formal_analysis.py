"""Formal statistics include every search; validation status is a separate axis."""
import ast
from collections import Counter,defaultdict
from copy import deepcopy
from dataclasses import asdict
from itertools import combinations
from math import comb
from pathlib import Path
import csv
import hashlib
import json
import pickle
import re
from statistics import mean,median,stdev

from .formal_campaign import record_for,mapping_from,digest
from .parameters import ROOT,sha
from .model_protocol import normalize_rm
from experiments.real_heterogeneous.inputs import Chapter4Input
from experiments.real_heterogeneous.pilot_scenarios import read,save,describe
from experiments.real_heterogeneous.eo_priority.runner import csv_rows
from experiments.real_heterogeneous.eo_priority.metrics import components


def interval_savings(reference_lower,reference_upper,lower,upper):
    return 100*(1-upper/reference_lower),100*(1-lower/reference_upper)


def distribution(values):
    return dict(n=len(values),mean=mean(values) if values else None,median=median(values) if values else None,
        std=stdev(values) if len(values)>1 else None,minimum=min(values,default=None),maximum=max(values,default=None))


def sign_comparison(differences,tolerance=1e-8):
    wins=sum(d<-tolerance for d in differences);losses=sum(d>tolerance for d in differences);ties=len(differences)-wins-losses
    n=wins+losses
    p=min(1.,2*sum(comb(n,k) for k in range(min(wins,losses)+1))/2**n) if n else 1.
    return dict(pairs=len(differences),wins=wins,ties=ties,losses=losses,
        mean_difference=mean(differences) if differences else None,median_difference=median(differences) if differences else None,p_two_sided_sign=p)


def component_values(d):
    return [d['cpu_dynamic_mw'],d['npu_pl_resident_and_activity_mw'],
        sum(x['resident_baseline_upper_mw'] for x in d['rp']),d['fpga_dynamic_increment_mw'],
        sum(x['reconfiguration_lp_upper_mw'] for x in d['rp'])]


def compute_rm_counts(trace):
    nodes=defaultdict(set);batches=defaultdict(set)
    for row in trace:
        label=row['label']
        if not label or label[0]!='fpga' or row['end']<=row['start']:continue
        rm=normalize_rm(label[4])
        if rm.upper() in ('BYPASS','UNCONFIGURED','NONE'):continue
        jid=ast.literal_eval(label[2]);ids=list(jid) if isinstance(jid,(tuple,list)) else [jid]
        batches[rm].add((row['resource'],label[1],tuple(ids),label[3]))
        for j in ids:nodes[rm].add((row['resource'],label[1],j,label[3]))
    return {k:len(v) for k,v in nodes.items()},{k:len(v) for k,v in batches.items()}


def validate_current_schema(value,schema,path='$'):
    """Validate every assertion in the repository's small v1 schema.

    Fail closed for unsupported validation keywords; not a general JSON Schema
    implementation. Avoid adding a dependency during an already frozen run.
    """
    supported={'$schema','title','description','type','required','properties','const','enum','pattern','minimum'}
    if set(schema)-supported:raise ValueError('Unsupported schema assertions: '+str(set(schema)-supported))
    kinds={'object':lambda v:isinstance(v,dict),'array':lambda v:isinstance(v,list),
        'string':lambda v:isinstance(v,str),'integer':lambda v:isinstance(v,int) and not isinstance(v,bool)}
    if 'type' in schema and not kinds[schema['type']](value):raise ValueError(path+': type mismatch')
    if 'const' in schema and value!=schema['const']:raise ValueError(path+': const mismatch')
    if 'enum' in schema and value not in schema['enum']:raise ValueError(path+': enum mismatch')
    if 'minimum' in schema and value<schema['minimum']:raise ValueError(path+': below minimum')
    if 'pattern' in schema and re.search(schema['pattern'],value) is None:raise ValueError(path+': pattern mismatch')
    if isinstance(value,dict):
        if set(schema.get('required',()))-set(value):raise ValueError(path+': missing required fields')
        for k,s in schema.get('properties',{}).items():
            if k in value:validate_current_schema(value[k],s,path+'.'+k)


def dataset(root):
    baseline=read(root/'baseline/result.json');rows=[]
    for path in sorted((root/'search').glob('*/result.json')):
        r=read(path);row={k:v for k,v in r.items() if k not in ('training_winner','trace_qualifications')}
        row['source']=str(path)
        w=r.get('training_winner')
        if w:
            row.update(lower_mw=w['lower_mw'],upper_mw=w['upper_mw'],mapping_id=w['mapping_id'],winner_has_m2=w['has_m2'])
            for name,base in [('qualified',baseline['qualified_time_first']),('raw',baseline['raw_time_first']),('legacy',baseline['legacy_common_initial'])]:
                lo,hi=interval_savings(base['lower_mw'],base['upper_mw'],w['lower_mw'],w['upper_mw'])
                row[name+'_savings_lower_percent']=lo;row[name+'_savings_upper_percent']=hi
            qs=r.get('trace_qualifications',{})
            row['mixed_validation_passed']=len(qs)==2 and all(q['qualified'] for q in qs.values())
            row['desired_rm_actual']=len(qs)==2 and all({'FFT','NMS','ImageMake'}<=set(q.get('actual_compute_functions',[])) for q in qs.values())
        rows.append(row)
    return rows,baseline


def export_recommendation(root,model,selected,accepted):
    folder=root/'recommendation';folder.mkdir(exist_ok=True)
    record=record_for(root,selected)
    save(folder/'selection.json',dict(method=selected['method'],seed=selected['seed'],upper_mw=selected['best_score'],
        accepted_model_candidate=accepted,DEPLOYMENT_APPROVED=False,no_alternative_substitution=True))
    save(folder/'rta_and_initial_paths.json',describe(record,model));save(folder/'energy_bounds.json',asdict(record.bounds))
    save(folder/'power_components.json',read(root/'search'/f"{selected['method']}_s{selected['seed']}_b384/power_components.json"))
    hard=[]
    for (tid,nid),rid in sorted(record.mapping.items()):
        n=next(t for t in record.mapped_tasks if t.task_id==tid).nodes[nid]
        hard.append(dict(task=model.task_names[tid],node=model.external_ids[(tid,nid)],resource=rid,kind=n.node_type.value,
            rm=n.bitstream,execution_ticks=n.execution_time,reconfiguration_ticks=n.reconfiguration_time))
    csv_rows(folder/'hard_mapping.csv',hard);save(folder/'mapping.json',selected['training_winner']['mapping'])
    from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping
    choice,_=choose_soft_mapping(record.mapped_tasks,model.soft_tasks,model.platform,{k:v for k,v in model.capabilities.items() if k[0]>=len(model.hard_tasks)})
    csv_rows(folder/'soft_mapping.csv',[dict(task=model.task_names[t.task_id],node=model.external_ids[(t.task_id,n.node_id)],resource=n.mapped_resource,
        kind=n.node_type.value,rm=n.bitstream,execution_ticks=n.execution_time,reconfiguration_ticks=n.reconfiguration_time)
        for t in choice['tasks'] for n in t.nodes.values()])
    paths=[]
    for tid,tr in record.rta_result.task_results.items():
        for pid,p in tr.path_results.items():paths.append({**asdict(p),'task':model.task_names[tid],'path_id':pid})
    csv_rows(folder/'initial_path_slack.csv',paths)
    # No board approval is inferred from the model-only candidate.
    from experiments.real_heterogeneous.algorithm import runtime_handoff
    from experiments.real_heterogeneous.pilot_validation import finalize_interface
    from experiments.real_heterogeneous.period_joint_screen.dual_soft_comparison import semantic_config
    _,hard_caps=model.parameter_builder(deepcopy(model.hard_tasks),record.mapping,
        {k:v for k,v in model.capabilities.items() if k[0]<len(model.hard_tasks)})
    adjusted_caps={**model.capabilities,**hard_caps}
    for task in record.mapped_tasks:
        for nid,node in task.nodes.items():
            params=adjusted_caps[(task.task_id,nid)].parameters_for(node.node_type,node.mapped_resource)
            if (params.execution_time,params.reconfiguration_time)!=(node.execution_time,node.reconfiguration_time):
                raise ValueError('Candidate execution contract does not match evaluated mapping')
    interface=runtime_handoff(record,model.platform,record.energy_power,tick_ns=model.config['tick_ns'],
        parameter_version=model.input_sha256,assumptions=model.config['assumptions'],soft_tasks=choice['tasks'],capabilities=adjusted_caps)
    interface.update(deployment_status='MODEL_CANDIDATE_NOT_DEPLOYMENT_APPROVED',DEPLOYMENT_APPROVED=False,
        task_contracts=deepcopy(model.config['tasks']),sources=model.sources,
        external_node_ids={f'{k[0]}:{k[1]}':v for k,v in model.external_ids.items()},
        power_assumptions=model.config['power_provenance'],soft_npu_admission='UNIFIED_WAIT_WINDOW_RESERVATION_V1',
        mixed_window_quality={mode:q.get('soft_streams') for mode,q in selected.get('trace_qualifications',{}).items()},
        end_to_end_soft_performance_review_required=any(s['completed']<s['requested'] for q in selected.get('trace_qualifications',{}).values() for s in q.get('soft_streams',[])),
        long_term_soft_stability_proven=False,
        rp_rm_power=deepcopy(model.config['rp_rm_power']),npu_pl_resident_mw=model.config['npu_pl_resident_mw'],
        logical_to_measurement_cpu=model.config['logical_to_measurement_cpu'],mainline2_physical_cpu_binding=model.config['mainline2_physical_cpu_binding'],
        selected_execution_contract_precedence={'hard':'hard_tasks','soft':'soft_tasks','alternatives':'capabilities/task_contracts'},
        long_term_energy=dict(status='BOUND_ONLY',EXACT=None,scope='HARD_ONLY_FIXED_MAPPING_DESIGN_POWER'),
        soft_tasks=[dict(task_id=t.task_id,period_ticks=t.period,offset_ticks=t.phase,
            nodes=[dict(node_id=n.node_id,type=n.node_type.value,resource=n.mapped_resource,execution_ticks=n.execution_time,
                reconfiguration_ticks=n.reconfiguration_time,bitstream=n.bitstream,predecessors=sorted(n.predecessors)) for n in t.nodes.values()]) for t in choice['tasks']])
    finalize_interface(interface,record,model)
    # Preserve actual shared Soft graph paths, rather than synthesizing a
    # non-existent soft_eo_1/soft_eo_2 graph directory from the stream names.
    canonical=semantic_config(model)
    for task,original in zip(interface['task_contracts'],canonical['tasks']):
        task['graph_contract']['path']=Path(original['graph_contract']['path']).relative_to(ROOT).as_posix()
        task['graph_contract']['path_base']='REPOSITORY_ROOT'
    for source in interface['sources']:
        if source.get('path_base')=='REPOSITORY_ROOT':
            actual=(ROOT/source['path']).resolve()
            source['path']=actual.relative_to(ROOT).as_posix()
            if not actual.is_file() or source.get('sha256')!=sha(actual):
                raise ValueError('Candidate provenance file/hash mismatch: '+source['path'])
    interface.pop('input_sha256',None)
    normalized=json.loads(json.dumps(interface,default=str))
    interface['input_sha256']=hashlib.sha256(json.dumps(normalized,sort_keys=True).encode()).hexdigest()
    save(folder/'runtime_interface_candidate.json',interface)
    schema=ROOT/'experiments/real_heterogeneous/interfaces/runtime_manager_v1.schema.json'
    validate_current_schema(interface,read(schema));save(folder/'runtime_manager_v1.schema.json',read(schema))
    for task in interface['task_contracts']:
        if not (ROOT/task['graph_contract']['path']).is_file():raise ValueError('Candidate graph source is missing')
    save(folder/'scenario.json',model.config['scenario'])
    (folder/'README.md').write_text(
        '# 模型级候选，未获板端部署认证\n\n'
        '按正式训练上界规则确定，详见selection.json；不是全局最优声明。实际共享设备域、锁、缓存和测量适用条件仍待板端复核；不自动替换旧合同。\n\n'
        '入口为runtime_interface_candidate.json，Schema为runtime_manager_v1.schema.json。hard_tasks和soft_tasks保存本候选实际采用的执行/重配置预算；capabilities/task_contracts保留替代实现，不能用替代实现覆盖所选参数。\n\n'
        '逻辑CPU0/CPU1、RP0=10、RP1=11、NPU=20、Rec=99，见resources字段。时间tick_ns=1000000，即1 ms；Trace为实验epoch相对时间。CPU在线分配的Soft节点资源为null。预算是经验保守估计，不宣称理论WCET或BCET。\n\n'
        'Hard FPGA逐节点完整重构是离线RTA保守语义；在线Soft复用及完成反馈由既有正式调度器处理。节省只能在完成事件后回收，不能在Backend中预知参考实际时长。无需执行离线搜索器来读取本候选。\n\n'
        '接口中的graph_contract及sources为规范化仓库相对路径，来源SHA已校验；两个Soft流引用同一正式Soft DAG。依赖原仓库的合同和标定来源，当前目录不是独立认证部署压缩包。\n\n'
        '请同时读取soft_performance_summary.csv和simulation_reference/的两个模式。实际反馈Soft EO1有3个窗口末在途Job，不能仅因NPU等待小就认定Soft服务稳定。long_term_soft_stability_proven=false，DEPLOYMENT_APPROVED=false。\n',encoding='utf-8')
    return folder


def figures(root,rows,baseline,stats,coverage,resource_rows):
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    import numpy as np
    plt.rcParams.update({'font.family':['Microsoft YaHei','DejaVu Sans'],'axes.unicode_minus':False,'font.size':11,'pdf.fonttype':42})
    folder=root/'figures';folder.mkdir(exist_ok=True)
    methods=['QHA','RANDOM','LLH_ONLY'];names={'QHA':'固定概率种群搜索','RANDOM':'随机搜索','LLH_ONLY':'邻域搜索'}
    colors={'QHA':'#DF7A5E','RANDOM':'#3C405B','LLH_ONLY':'#82B29A'}
    valid=[r for r in rows if r.get('unique')==384 and r.get('upper_mw') is not None]
    def finish(fig,name):
        fig.tight_layout();fig.savefig(folder/(name+'.jpg'),dpi=600);fig.savefig(folder/(name+'.pdf'));plt.close(fig)
    curves=[];fig,ax=plt.subplots(figsize=(6.8,4.2))
    for method in methods:
        series=[]
        for r in valid:
            if r['method']!=method:continue
            with (Path(r['source']).parent/'incumbent_trajectory.csv').open(encoding='utf-8-sig') as stream:
                series.append({int(x['unique_index']):float(x['score_mw']) for x in csv.DictReader(stream) if x['score_mw']})
        if not series:continue
        xs=[];ys=[];ss=[]
        for x in range(1,385):
            vals=[s[x] for s in series if x in s]
            if not vals:continue
            y=mean(vals);sd=stdev(vals) if len(vals)>1 else 0;xs.append(x);ys.append(y);ss.append(sd)
            curves.append(dict(method=method,unique=x,mean_upper_mw=y,std=sd,n=len(vals)))
        ax.plot(xs,ys,color=colors[method],label=names[method]);ax.fill_between(xs,np.array(ys)-ss,np.array(ys)+ss,color=colors[method],alpha=.15)
    ax.set(xlabel='唯一候选评价次数',ylabel='长期功率上界 / mW');ax.legend();finish(fig,'搜索收敛')
    csv_rows(folder/'convergence.csv',curves)
    fig,axes=plt.subplots(1,2,figsize=(10,4.2))
    for ax,prefix,title in zip(axes,['qualified','raw'],['同资格时间优先参考','原始时间优先参考']):
        values=[[r[prefix+'_savings_lower_percent'] for r in valid if r['method']==m] for m in methods]
        ax.boxplot(values,tick_labels=[names[m] for m in methods],showfliers=False)
        for i,(m,vals) in enumerate(zip(methods,values),1):ax.scatter([i+(j-(len(vals)-1)/2)*.035 for j in range(len(vals))],vals,color=colors[m],s=22,zorder=3)
        ax.axhline(0,color='#888888',lw=.7);ax.set(title=title,ylabel='保证节能率 / %');ax.tick_params(axis='x',labelsize=10)
    finish(fig,'节能分布');csv_rows(folder/'savings_samples.csv',valid)
    labels=['CPU计算','NPU配套PL','RM驻留','RM执行增量','重配置']
    base=component_values(read(root/'baseline/qualified_power_components.json'))
    component_rows=[];fig,(a,b)=plt.subplots(1,2,figsize=(10,4.6))
    means=[]
    for i,m in enumerate(methods):
        rs=[r for r in valid if r['method']==m]
        lo=mean(r['qualified_savings_lower_percent'] for r in rs);hi=mean(r['qualified_savings_upper_percent'] for r in rs)
        a.vlines(i,lo,hi,color=colors[m],lw=6);a.scatter([i,i],[lo,hi],color=colors[m],s=40)
        vectors=[component_values(read(Path(r['source']).parent/'power_components.json')) for r in rs]
        means.append([mean(v[j] for v in vectors) for j in range(5)])
    bottom_pos=np.zeros(3);bottom_neg=np.zeros(3)
    palette=['#DF7A5E','#3C405B','#82B29A','#F2CC8E','#B8B4A2']
    for j,(label,color) in enumerate(zip(labels,palette)):
        delta=np.array([base[j]-v[j] for v in means]);bottom=np.where(delta>=0,bottom_pos,bottom_neg)
        b.bar(range(3),delta,bottom=bottom,label=label,color=color)
        bottom_pos+=np.maximum(delta,0);bottom_neg+=np.minimum(delta,0)
        for m,v in zip(methods,means):component_rows.append(dict(method=m,component=label,reference_mw=base[j],mean_mw=v[j],saving_mw=base[j]-v[j]))
    for ax in (a,b):ax.set_xticks(range(3),[names[m] for m in methods]);ax.tick_params(axis='x',labelsize=10)
    a.set_ylabel('长期节能率区间 / %');b.set_ylabel('分项保守贡献变化 / mW');b.axhline(0,color='#888888',lw=.7);b.legend(fontsize=9)
    finish(fig,'长期节能与分项贡献');csv_rows(folder/'component_contributions.csv',component_rows)
    fig,ax=plt.subplots(figsize=(7,4.2));resource_ids=[0,1,10,11,20];names_res=['CPU0','CPU1','RP0','RP1','NPU']
    bottom=np.zeros(4)
    for j,(rid,label) in enumerate(zip(resource_ids,names_res)):
        vals=[sum(x==rid for x in baseline['qualified_time_first']['mapping'].values())]
        vals.extend(mean(r['mapping_counts'].get(str(rid),0) for r in valid if r['method']==m) for m in methods)
        ax.bar(range(4),vals,bottom=bottom,label=label,color=['#DF7A5E','#F2CC8E','#3C405B','#82B29A','#B8B4A2'][j]);bottom+=vals
    ax.set_xticks(range(4),['时间优先',*[names[m] for m in methods]]);ax.set_ylabel('Hard映射节点数');ax.legend(ncol=5,fontsize=9)
    finish(fig,'映射资源分配')
    if not coverage:return
    fig,(a,b)=plt.subplots(1,2,figsize=(10,4.2))
    # Fixed reference feedback mode; budget mode remains in the full CSV.
    cov=[r for r in coverage if r['mode']=='MEASURED_REFERENCE' and r.get('dpr') is not None]
    if any(not any(r['method']==m for r in cov) for m in methods):plt.close(fig);return
    for j,(rm,color) in enumerate(zip(['FFT','NMS','ImageMake'],['#DF7A5E','#3C405B','#82B29A'])):
        vals=[mean(r[rm] for r in cov if r['method']==m) for m in methods]
        a.bar(np.arange(3)+(j-1)*.23,vals,width=.23,label=rm,color=color)
    for j,(field,label,color) in enumerate([('dpr','重配置','#DF7A5E'),('reuse','配置复用','#82B29A')]):
        vals=[mean(r[field] for r in cov if r['method']==m) for m in methods]
        b.bar(np.arange(3)+(j-.5)*.3,vals,width=.3,label=label,color=color)
    for ax in (a,b):ax.set_xticks(range(3),[names[m] for m in methods]);ax.legend();ax.tick_params(axis='x',labelsize=10)
    a.set_ylabel('有效计算实例数');b.set_ylabel('操作次数');finish(fig,'功能覆盖与配置复用')
    csv_rows(folder/'coverage_source.csv',coverage);csv_rows(folder/'resource_utilization_source.csv',resource_rows)


def analyze(root):
    root=Path(root);folder=root/'statistics';folder.mkdir(exist_ok=True)
    plan=Path(__file__).with_name('formal_analysis_plan.json')
    if not (root/'analysis_plan.json').exists():raise ValueError('Analysis plan must be saved before searches')
    if read(root/'analysis_plan.json')!=read(plan):raise ValueError('Analysis plan changed')
    model=Chapter4Input(root/'input.json');rows,baseline=dataset(root);raw_results={}
    coverage=[];resources=[];mapping_rows=[]
    for row in rows:
        r=read(Path(row['source']));raw_results[(r['method'],r['seed'])]=r
        if r.get('training_winner'):
            counts=Counter(r['training_winner']['mapping'].values());row['mapping_counts']={str(k):v for k,v in counts.items()}
            for rid,count in sorted(counts.items()):mapping_rows.append(dict(method=r['method'],seed=r['seed'],resource=rid,node_count=count))
        for mode,q in r.get('trace_qualifications',{}).items():
            witness=root/'validation'/r['runtime_witness_group']/mode
            mixed=read(witness/'mixed_runtime.json') if (witness/'mixed_runtime.json').exists() else {}
            c=q.get('actual_compute_counts',{});batch_counts={}
            if (witness/'runtime_trace.json').exists():c,batch_counts=compute_rm_counts(read(witness/'runtime_trace.json'))
            coverage.append(dict(method=r['method'],seed=r['seed'],mode=mode,qualified=q['qualified'],
                FFT=c.get('FFT',0),NMS=c.get('NMS',0),ImageMake=c.get('ImageMake',0),M2=c.get('M2',0),
                compute_batches=batch_counts,raw_trace_group_counts=q.get('actual_compute_counts'),
                dpr=q.get('actual_dpr_starts'),reuse=mixed.get('soft_reuse_batches'),hard_misses=len(mixed.get('hard_misses',[])),
                soft_streams=q.get('soft_streams'),source=str(witness)))
            if (witness/'runtime_trace.json').exists():
                busy=defaultdict(int)
                for interval in read(witness/'runtime_trace.json'):
                    if interval['label'] is not None:busy[interval['resource']]+=interval['end']-interval['start']
                for rid in model.platform.all_resource_ids()+[model.platform.rec.resource_id]:
                    resources.append(dict(method=r['method'],seed=r['seed'],mode=mode,resource=rid,busy_ticks=busy[rid],utilization=busy[rid]/mixed['ticks']))
    csv_rows(folder/'runs.csv',rows);csv_rows(folder/'mapping_resource_counts.csv',mapping_rows)
    csv_rows(folder/'coverage_and_reuse.csv',coverage);csv_rows(folder/'resource_utilization.csv',resources)
    resource_summary=[]
    for m in ('QHA','RANDOM','LLH_ONLY'):
        for mode in ('BUDGET','MEASURED_REFERENCE'):
            for rid in model.platform.all_resource_ids()+[model.platform.rec.resource_id]:
                values=[r['utilization'] for r in resources if r['method']==m and r['mode']==mode and r['resource']==rid]
                resource_summary.append(dict(method=m,mode=mode,resource=rid,**distribution(values)))
    csv_rows(folder/'resource_utilization_summary.csv',resource_summary)
    stats=[]
    for method in ['QHA','RANDOM','LLH_ONLY']:
        values=[r for r in rows if r['method']==method and r.get('unique')==384 and r.get('upper_mw') is not None]
        stat=dict(method=method,planned=10,search_completed=len(values),runtime_qualified=sum(r.get('mixed_validation_passed',False) for r in values))
        stat['total_unique_candidates']=sum(r.get('unique',0) for r in values)
        stat['total_rta_calls']=sum(r.get('rta_called',0) for r in values)
        stat['total_rta_proven']=sum(r.get('rta_pass',0) for r in values)
        stat['proven_over_unique_percent']=100*stat['total_rta_proven']/stat['total_unique_candidates'] if stat['total_unique_candidates'] else None
        stat['proven_over_rta_calls_percent']=100*stat['total_rta_proven']/stat['total_rta_calls'] if stat['total_rta_calls'] else None
        for metric in ['upper_mw','lower_mw','qualified_savings_lower_percent','qualified_savings_upper_percent','raw_savings_lower_percent','seconds','cpu_seconds','duplicates','rta_called','rta_pass']:
            for k,v in distribution([r[metric] for r in values if r.get(metric) is not None]).items():stat[metric+'_'+k]=v
        stats.append(stat)
    csv_rows(folder/'method_statistics.csv',stats)
    paired=[]
    for a,b in combinations(['QHA','RANDOM','LLH_ONLY'],2):
        diffs=[]
        for seed in read(root/'campaign_config.json')['search_seeds']:
            x,y=raw_results.get((a,seed)),raw_results.get((b,seed))
            if x and y and x.get('unique')==384 and y.get('unique')==384 and x.get('best_score') is not None and y.get('best_score') is not None:
                diffs.append(x['best_score']-y['best_score'])
        paired.append(dict(first=a,second=b,**sign_comparison(diffs)))
    order=sorted(range(len(paired)),key=lambda i:paired[i]['p_two_sided_sign']);previous=0
    for rank,i in enumerate(order):
        previous=max(previous,min(1.,(len(order)-rank)*paired[i]['p_two_sided_sign']));paired[i]['holm_adjusted_p']=previous
    csv_rows(folder/'paired_comparisons.csv',paired)
    selected=None;accepted=False
    if (root/'recommendation_prevalidation.json').exists():
        target=read(root/'recommendation_prevalidation.json');selected=raw_results[(target['method'],target['seed'])]
        selected_row=next(r for r in rows if r['method']==target['method'] and r['seed']==target['seed'])
        accepted=selected_row['mixed_validation_passed'] and selected_row['desired_rm_actual'] and not selected_row['winner_has_m2']
        if selected.get('trace_qualifications'):export_recommendation(root,model,selected,accepted)
    summary=dict(planned_searches=30,saved_searches=len(rows),full_budget_searches=sum(r.get('unique')==384 for r in rows),
        total_unique_evaluations=sum(r.get('unique',0) for r in rows),methods=stats,paired=paired,
        recommendation=None if selected is None else dict(method=selected['method'],seed=selected['seed'],upper_mw=selected['best_score'],accepted_model_candidate=accepted),
        runtime_unique_mappings=len({r.get('runtime_witness_group') for r in rows if r.get('runtime_witness_group')}),
        EXACT=None,DEPLOYMENT_APPROVED=False,energy_scope='HARD_ONLY_FIXED_MAPPING_DESIGN_POWER_BOUNDS; mixed runtime metrics separate',
        validation_pending=sum(not raw_results[(r['method'],r['seed'])].get('trace_qualifications') for r in rows if r.get('training_winner') or r.get('upper_mw') is not None),
        failures=[r for r in rows if r.get('unique')!=384 or r['status']=='WINNER_UNQUALIFIED_NOT_REPLACED'])
    save(folder/'summary.json',summary)
    if all(s['search_completed']==10 for s in stats):figures(root,rows,baseline,stats,coverage if not summary['validation_pending'] else [],resources)
    text=['# r22正式30次映射对照实验','',
        f"保存搜索{len(rows)}/30，完整384预算{summary['full_budget_searches']}，唯一候选合计{summary['total_unique_evaluations']}。失败或不合格结果全部保留。",
        f"待完成混合资格验证的搜索身份：{summary['validation_pending']}；等待中的身份不记作验证失败。训练指标已全部可统计，运行时图表待完整窗口齐备后生成。",
        f"独立同资格TIME_FIRST：有限池{baseline['pool_size']}个，按总Hard执行/重构占用时间排序，不按能耗；上界{baseline['qualified_time_first']['upper_mw']:.6f}mW。不是全局时间最优。",
        f"原始TIME_FIRST上界{baseline['raw_time_first']['upper_mw']:.6f}mW，因无Hard FPGA而不满足实验资格，作为补充对照。",
        '搜索为四算子fixed-uniform种群框架，实际Q-bit旋转为0；不称自适应学习算法。三方法共同初始化且全部计入384预算。运行开销包含4进程并行竞争，CPU时间和墙钟分别记录。',
        '能耗优化目标及安全界针对Hard固定映射和既定设计级功耗口径；Soft混合窗口是外部调度验证，不将此节能率解释成四任务整机板级实测节能率。',
        '训练统计不按混合验证成功与否过滤；每次搜索的实际最低上界winner保持不变。独立Offset混合窗口和BOUND_ONLY区间均不冒充EXACT。','',
        '| 方法 | 完成 | 验证通过 | 平均上界/mW | 标准差/mW | 中位数/mW | 平均保证节能率 |',
        '|---|---:|---:|---:|---:|---:|---:|']
    for s in stats:text.append(f"| {s['method']} | {s['search_completed']} | {s['runtime_qualified']} | {s['upper_mw_mean']} | {s['upper_mw_std']} | {s['upper_mw_median']} | {s['qualified_savings_lower_percent_mean']}% |")
    text+=['',f"推荐（按训练上界及预先固定的tie规则，验证前锁定）：{summary['recommendation']}。若未通过不以其他mapping替换。",
        f"三组配对胜负及精确符号检验（Holm校正）：{paired}。样本量10，属于探索性统计，不作超出样本的优越性断言。",
        f"确定性混合窗口按{summary['runtime_unique_mappings']}个不同mapping分组，等价输入可复用完整证据；不将复用计为新执行的独立仿真。",
        '部署候选Schema已校验，实际共享设备域、锁、板测证据与工程资源适用性仍需复核；不覆盖现有冻结合同，也不推送未批准的板端版本。']
    text += ['', '分项图比较可加保守分量，分量上界之和可能宽于最终安全界交集，不是已知真实能耗的精确分解。模型仅覆盖当前固定真实任务场景及给定参数，不把10个搜索种子当作10个独立任务集。']
    text += ['', '收敛阴影为10次搜索的样本标准差，不是证明级能耗界；配对胜负及符号检验比较的是训练上界目标，不把区间重叠的真实长期能耗断言为严格优劣。RTA证明率分别按全部唯一候选与实际进入RTA的候选两个分母统计。']
    text += ['', '计算覆盖统计按正时长计算区间拆分批次中的Job成员并按节点实例去重；原始qualification中的actual_compute_counts是执行组/批次计数，原始文件保持不变。覆盖种类不受拆分影响，节点实例数与批次数在CSV分列，不把一个多Job批次误算成一个节点。']
    (root/'report.md').write_text('\n'.join(text),encoding='utf-8')
    print('FORMAL ANALYSIS',root/'report.md',flush=True)
    return summary
