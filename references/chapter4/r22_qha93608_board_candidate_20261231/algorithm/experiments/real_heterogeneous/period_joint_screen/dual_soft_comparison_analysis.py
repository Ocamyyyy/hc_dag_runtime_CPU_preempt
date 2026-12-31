"""Reproducible three-method tables and Chinese figures from fixed dual-Soft traces."""
import argparse
from collections import Counter
import csv
import hashlib
import json
from math import gcd
from pathlib import Path
from statistics import mean, stdev

from .core import read,save,Chapter4Input,Evaluation,key
from experiments.real_heterogeneous.eo_priority.runner import csv_rows,interface_for
from experiments.real_heterogeneous.eo_priority.metrics import components
from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping
from handoff.chapter4.formal_analysis.analysis import portable_interface,check_trace

METHODS=['QHA','RANDOM','LLH_ONLY']


def build_interface(record,model,choice,search):
    data=interface_for(record,model,choice,search.get('cycle',{'status':'N/A'}),selection=dict(
        method=search['method'],search_seed=search['seed'],objective='BOUND_UPPER',
        unique_budget=search['search_unique'],winner_selected_before_soft_validation=True,
        coverage_constraint=False,global_optimum_proven=False))
    normalize_workload_metadata(data,model)
    names=[t['name'] for t in data['task_contracts']]
    for t in data['task_contracts']:
        if t['criticality']=='soft':t['name']='soft_eo'
    data=portable_interface(data)
    for t,n in zip(data['task_contracts'],names):t['name']=n
    data.pop('input_sha256',None)
    data=json.loads(json.dumps(data,default=str))
    data['input_sha256']=hashlib.sha256(json.dumps(data,sort_keys=True).encode()).hexdigest()
    return data


def normalize_workload_metadata(data,model):
    # Original raw inputs keep their template provenance unchanged. Export
    # auxiliary metadata from actual tasks, which have always driven execution.
    data['soft_workload']={'count':len(model.soft_tasks),'independent_streams':True,
        'tasks':[dict(task_id=t.task_id,period_ms=t.period,offset_ms=t.phase) for t in model.soft_tasks]}
    periods={t.period for t in model.soft_tasks}
    if len(periods)==1:data['priority_study']['soft_period_ms']=next(iter(periods))
    if len(model.hard_tasks)==2 and gcd(*(t.period for t in model.hard_tasks))==1:
        data['priority_study']['period_profile']='CUSTOM_COPRIME'
    data['priority_study']['soft_task_count']=len(model.soft_tasks)


def saving_interval(lower,upper,baseline_lower,baseline_upper):
    if baseline_lower is None or baseline_lower<=0:return None,None
    return 100*(1-upper/baseline_lower),100*(1-lower/baseline_upper)


def analyze(root,*,plots=True):
    root=Path(root).resolve();runs=read(root/'summary.json');config=read(root/'manifest.json')['config']
    out=root/'analysis';out.mkdir(exist_ok=True)
    rows=[];jobs=[];util=[];rms=[];conv=[];energies=[];mappings=[];rta=[];audit=[];paths=[]
    for result in runs:
        tag=dict(run=result['run'],method=result['method'],seed=result['seed'])
        if result['run_status']!='COMPLETE':
            rows.append(dict(**tag,run_status=result['run_status'],error=result.get('error')));continue
        folder=Path(result['mixed_folder']);model=Chapter4Input(folder/'input.json')
        search=result['search'];w=search['winner'];mapping={tuple(map(int,k.split(':'))):v for k,v in w['mapping'].items()}
        evaluator=Evaluation(model,folder/'evaluation');record=evaluator.cache[key(mapping)]
        mixed=read(folder/'mixed_runtime.json');trace=read(folder/'runtime_trace.json');check_trace(mixed,trace)
        choice,_=choose_soft_mapping(record.mapped_tasks,model.soft_tasks,model.platform,
            {k:v for k,v in model.capabilities.items() if k[0]>=2})
        interface=build_interface(record,model,choice,search);save(folder/'runtime_interface.json',interface)
        details=components(record);save(folder/'hard_energy_components.json',details)
        candidates=[];curve=[]
        if result['method']!='TIME_FIRST':
            search_folder=Path(search['folder']);candidates=read(search_folder/'candidates.json')
            with (search_folder/'incumbent.csv').open(encoding='utf-8-sig') as f:curve=list(csv.DictReader(f))
            for c in curve:conv.append(dict(**tag,**c))
        feasible_unique=int(curve[-1]['cumulative_rta_feasible_candidates']) if curve else None
        row=dict(**tag,run_status=result['run_status'],unique_search=search['search_unique'],
            feasible_unique=feasible_unique,feasible_unique_percent=None if not curve else 100*feasible_unique/search['search_unique'],
            candidates_with_local=len(candidates) if candidates else 1,
            feasible_with_local=sum(c['rta_pass'] is True for c in candidates) if candidates else 1,
            lower_mw=w['lower_mw'],upper_mw=w['upper_mw'],energy_status=search['status'],
            exact_mw=search.get('cycle',{}).get('average_power_mw'),
            search_seconds_original=search['seconds'],search_reused=result['reused_search'],
            new_rta_calls=search.get('new_rta_calls'),cache_hits=search.get('cache_hits'),
            processed_boundaries=search.get('processed_boundaries'),
            ticks=mixed['ticks'],runtime_seconds_original=mixed['seconds'],trace_reused=result['reused_trace'],
            hard_completed=len(mixed['hard_completions']),hard_misses=len(mixed['hard_misses']),
            soft_requests=len(mixed['soft_release_attempts']),soft_completed=len(mixed['soft_completions']),
            soft_window_completion_percent=100*len(mixed['soft_completions'])/len(mixed['soft_release_attempts']),
            soft_mean_response_ms=mean(e['completion_time']-e['release_time'] for e in mixed['soft_completions'])
                if mixed['soft_completions'] else None,
            soft_max_response_ms=max((e['completion_time']-e['release_time'] for e in mixed['soft_completions']),default=None),
            soft_dropped=mixed['soft_dropped_jobs'],rec_count=mixed['rec_operations_started'],reuse=mixed['soft_reuse_batches'],
            soft_fpga_batches=len(mixed['soft_batches']),
            soft_fpga_reuse_fraction=mixed['soft_reuse_batches']/len(mixed['soft_batches']) if mixed['soft_batches'] else None,
            rm_count=sum(v>0 for v in mixed['rm_compute_instances_started'].values()),
            rp0_switches=mixed['rm_switches_between_compute_instances'].get('10',0),
            rp1_switches=mixed['rm_switches_between_compute_instances'].get('11',0))
        rows.append(row)
        for typ in ('hard','soft'):
            for task in (model.hard_tasks if typ=='hard' else model.soft_tasks):
                events=[e for e in mixed[f'{typ}_completions'] if e['task_id']==task.task_id]
                responses=[e['completion_time']-e['release_time'] for e in events]
                requests=sum(e['task_id']==task.task_id for e in mixed['soft_release_attempts']) if typ=='soft' else None
                jobs.append(dict(**tag,task_id=task.task_id,task=model.task_names[task.task_id],criticality=typ,
                    period_ms=task.period,offset_ms=task.phase,completed=len(events),requests=requests,
                    response_mean_ms=mean(responses) if responses else None,response_max_ms=max(responses) if responses else None,
                    min_observed_margin_ms=min((e['absolute_deadline']-e['completion_time'] for e in events),default=None) if typ=='hard' else None))
        for tid,tr in record.rta_result.task_results.items():
            rta.append(dict(**tag,task_id=tid,task=model.task_names[tid],response_bound_ms=tr.worst_response_time,
                deadline_ms=tr.deadline,margin_ms=tr.deadline-tr.worst_response_time))
            for pid,p in tr.path_results.items():
                paths.append(dict(**tag,task_id=tid,path_id=pid,path=list(p.path),response_bound_ms=p.response_time,initial_slack_ms=p.slack))
        for rid,v in mixed['resource_utilization'].items():util.append(dict(**tag,resource=int(rid),utilization=v))
        for bit in ('FFT','NMS','ImageMake','M2'):
            rms.append(dict(**tag,rm=bit,compute_starts=mixed['rm_compute_instances_started'].get(bit,0)))
        for t in [*record.mapped_tasks,*choice['tasks']]:
            for nid,n in t.nodes.items():mappings.append(dict(**tag,task=model.task_names[t.task_id],task_id=t.task_id,node_id=nid,
                node=model.external_ids[(t.task_id,nid)],type=n.node_type.value,resource=n.mapped_resource,
                bitstream=n.bitstream,execution_ms=n.execution_time,reconfiguration_ms=n.reconfiguration_time))
        for component in ('cpu_dynamic_mw','npu_pl_resident_and_activity_mw','fpga_dynamic_increment_mw'):
            energies.append(dict(**tag,component=component,lower_mw=details[component],upper_mw=details[component]))
        for component in ('resident_baseline','reconfiguration_lp'):
            energies.append(dict(**tag,component=component,lower_mw=sum(r[component+'_lower_mw'] for r in details['rp']),
                upper_mw=sum(r[component+'_upper_mw'] for r in details['rp'])))
        audit.append(dict(**tag,interface_sha256=interface['input_sha256'],trace_sha256=hashlib.sha256((folder/'runtime_trace.json').read_bytes()).hexdigest(),
            input_sha256=model.input_sha256,resource_accounting_verified=True,initial_rp_state=interface['initial_rp_state']))
    valid=[r for r in rows if r['run_status']=='COMPLETE'];baseline=next((r for r in valid if r['method']=='TIME_FIRST'),None)
    for r in valid:
        if baseline:
            r['training_upper_reduction_vs_baseline_percent']=100*(1-r['upper_mw']/baseline['upper_mw'])
            r['proven_hard_savings_lower_percent'],r['proven_hard_savings_upper_percent']=saving_interval(
                r['lower_mw'],r['upper_mw'],baseline['lower_mw'],baseline['upper_mw']) if r['method']!='TIME_FIRST' else (0,0)
    methods=[]
    for method in METHODS:
        group=[r for r in valid if r['method']==method]
        item=dict(method=method,completed=len(group),expected=2)
        for field in ('upper_mw','lower_mw','feasible_unique_percent','search_seconds_original','runtime_seconds_original',
            'soft_window_completion_percent','soft_mean_response_ms','rec_count','reuse','hard_misses'):
            values=[r[field] for r in group if r.get(field) is not None]
            item[field+'_mean']=mean(values) if values else None
            item[field+'_stdev']=stdev(values) if len(values)>1 else None
        methods.append(item)
    best_qha=min((r for r in valid if r['method']=='QHA'),key=lambda r:r['upper_mw'],default=None)
    best_observed=min((r for r in valid if r['method'] in METHODS),key=lambda r:r['upper_mw'],default=None)
    dominance=[dict(better=a['run'],worse=b['run'],better_upper_mw=a['upper_mw'],worse_lower_mw=b['lower_mw'])
        for a in valid for b in valid if a['run']!=b['run'] and a['upper_mw']<b['lower_mw']]
    paired=[]
    for seed in config['search_seeds']:
        for ia,a in enumerate(METHODS):
            for b in METHODS[ia+1:]:
                left=next((r for r in valid if r['method']==a and r['seed']==seed),None)
                right=next((r for r in valid if r['method']==b and r['seed']==seed),None)
                if left and right:
                    delta=left['upper_mw']-right['upper_mw']
                    paired.append(dict(seed=seed,left=a,right=b,upper_delta_mw=delta,
                        lower_training_upper='TIE' if abs(delta)<1e-9 else (a if delta<0 else b),
                        left_strictly_dominates=left['upper_mw']<right['lower_mw'],
                        right_strictly_dominates=right['upper_mw']<left['lower_mw']))
    expected=len(config['methods'])*len(config['search_seeds'])+int(config['include_time_first_baseline'])
    summary=dict(expected_runs=expected,recorded_runs=len(runs),completed_runs=len(valid),
        failed_or_incomplete=[r for r in rows if r['run_status']!='COMPLETE'],
        methods=methods,runs=rows,best_qha=best_qha,lowest_upper_observed=best_observed,
        posthoc_strict_interval_pairs=dominance,
        scope='Hard-only long-term proven bounds; paired dual-Soft finite model traces, not mixed EXACT',
        global_optimum_proven=False,soft_rm_coverage_used_for_selection=False)
    save(out/'summary.json',summary)
    for fn,values in [('runs',rows),('methods',methods),('jobs',jobs),('resource_utilization',util),
        ('rm_execution',rms),('convergence',conv),('hard_energy_components',energies),
        ('final_mapping',mappings),('hard_rta',rta),('path_slack',paths),('input_audit',audit),
        ('posthoc_interval_dominance',dominance),('paired_training_comparison',paired)]:csv_rows(out/f'{fn}.csv',values)
    if best_qha:
        save(out/'runtime_interface.json',read(root/'runs'/best_qha['run']/'runtime_interface.json'))
    if best_observed:
        save(out/'lowest_upper_observed_interface.json',read(root/'runs'/best_observed['run']/'runtime_interface.json'))
    lines=['# 双Soft EO三算法完整对照','',f'完成{len(valid)}/{expected}个900001ms窗口（6个搜索最终映射及1个TIME_FIRST基线）。',
        '任务：Hard EO T/D=15001/15000ms，高优先级；Hard SAR=90001/90000ms；Soft EO两流均T=15000ms，Offset=7300/14800ms。',
        '每方法配对Search Seed91831/91832，各384搜索唯一候选，加同一最多48局部准备。QHA两组原完整结果通过版本、输入、初始候选及Trace映射核查后复用，没有重复搜索。',
        '', '|方法|Seed|Hard功率安全界/mW|状态|搜索RTA可行率|Hard完成/miss|Soft完成/请求|Rec/复用|',
        '|---|---:|---|---|---:|---|---|---|']
    for r in rows:
        if r['run_status']!='COMPLETE':lines.append(f'|{r["method"]}|{r["seed"]}|N/A|{r["run_status"]}|N/A|N/A|N/A|N/A|');continue
        rate='N/A' if r['feasible_unique_percent'] is None else f'{r["feasible_unique_percent"]:.2f}%'
        lines.append(f'|{r["method"]}|{r["seed"]}|[{r["lower_mw"]:.6f},{r["upper_mw"]:.6f}]|{r["energy_status"]}|{rate}|'
            f'{r["hard_completed"]}/{r["hard_misses"]}|{r["soft_completed"]}/{r["soft_requests"]}|{r["rec_count"]}/{r["reuse"]}|')
    if best_qha:lines+=['',f'QHA部署候选：{best_qha["run"]}；接口runtime_interface.json。']
    if best_observed:lines +=[f'全方法已评价最终映射中最低训练上界：{best_observed["run"]}，{best_observed["upper_mw"]:.6f}mW；不是全局最优或精确长期功率，另存独立接口，不静默替换QHA交接映射。']
    lines+=['','|方法|完整配对数|最终训练上界均值±样本标准差/mW|搜索RTA可行率均值|Soft平均响应/ms|',
        '|---|---:|---|---:|---:|']
    for m in methods:
        if not m['completed']:continue
        sd='N/A' if m['upper_mw_stdev'] is None else f'{m["upper_mw_stdev"]:.6f}'
        lines.append(f'|{m["method"]}|{m["completed"]}/2|{m["upper_mw_mean"]:.6f} ± {sd}|'
            f'{m["feasible_unique_percent_mean"]:.2f}%|{m["soft_mean_response_ms_mean"]:.3f}|')
    if all(m['completed']==2 for m in methods):
        q,random,llh=methods
        lines+=['', '本轮观察：',
            f'- QHA平均训练上界{q["upper_mw_mean"]:.6f}mW，低于Random的{random["upper_mw_mean"]:.6f}mW；LLH-only为{llh["upper_mw_mean"]:.6f}mW，本场景训练目标略优于QHA，不宣称QHA全面胜出。',
            '- QHA与LLH-only优良映射的功率区间仍有重叠，上界排序不能直接变成真实长期能耗排序。严格可判定的Hard能耗关系单列posthoc_interval_dominance.csv。']
        if baseline and best_qha:
            cpu=lambda run:next(e['lower_mw'] for e in energies if e['run']==run and e['component']=='cpu_dynamic_mw')
            lines+=[f'- 相比TIME_FIRST，推荐QHA映射的Hard CPU固定动态项由{cpu(baseline["run"]):.3f}变为{cpu(best_qha["run"]):.3f}mW；其他分项的变化详见CSV，不能将节能全部归因于重配置减少。',
                f'- 实际混合窗口中TIME_FIRST重配置{baseline["rec_count"]}次，推荐QHA为{best_qha["rec_count"]}次；Soft实现不同，复用次数必须结合Soft FPGA批次数/复用比例比较，而非只比原始次数。']
    lines +=['', '口径与限制：',
        '- 能耗仅为Hard-only模型长期界；CPU/NPU/RM动态固定项与驻留/重配置安全分项分别输出。不用Soft有限Trace均值冒充长期EXACT。',
        '- 节能区间使用双方证明级上下界推导；上界下降比例另列，不能直接称实测节能率。',
        '- 严格区间支配为事后比较，未用于减少本轮任何方法的384搜索预算。',
        '- 主要RTA可行率分母384，仅含实际请求的唯一候选；加局部准备的总候选率独立保留。',
        '- 墙钟使用各次原始搜索及窗口耗时；QHA复用成本不记成0再与冷运行方法竞争。只有两个配对种子，均值/标准差是描述统计。',
        '- 同一窗口末尾在途Soft Job与丢弃分开，完成/请求比例不是严格长期服务率。',
        '- 三种方法均无RM覆盖约束，不删除未用ImageMake或M2的结果。两Soft流具有独立任务身份；板端Buffer、DDR和设备隔离需单独核查。',
        '- Soft实现变化来自两条流的聚合名义负载；Offset不进入离线负载评分，只影响在线竞争。不是动态逐Job选择CPU/FPGA实现。',
        '- 本场景经过自然ImageMake筛选，属于固定应用场景的配对对照，不是独立多任务集泛化试验；两个种子不构成算法普遍优越性的证据。',
        '- 原输入保留单Soft基底的辅助元数据；实际调度始终读取tasks中的双Soft15s。新交付接口的soft_workload及priority_study已按实际任务规范化，原始输入和Trace不改写。',
        '- 历史单Soft LLH_ONLY/91811的Windows缓存replace权限错误不作为本轮失败重用；本轮采用新种子和独立目录。IO瞬态失败仅重放同种子控制及有效缓存，并保留错误日志。']
    (out/'report.md').write_text('\n'.join(lines)+'\n',encoding='utf-8')
    if plots:figures(out,root,summary)
    print(f'ANALYSIS COMPLETE | {len(valid)}/{expected} | {out}',flush=True)
    return summary


def figures(out,root,summary):
    from handoff.chapter4.formal_analysis.figures import configure,store,PALETTE
    import matplotlib.pyplot as plt
    from matplotlib.patches import Patch
    import pandas as pd
    configure();folder=out/'figures';folder.mkdir(exist_ok=True)
    colors={'QHA':PALETTE['navy'],'RANDOM':PALETTE['terracotta'],'LLH_ONLY':PALETTE['sage'],'TIME_FIRST':PALETTE['gold']}
    labels={'QHA':'四算子固定均匀QHA','RANDOM':'Random','LLH_ONLY':'LLH-only','TIME_FIRST':'TIME_FIRST基线'}
    data=pd.read_csv(out/'runs.csv');valid=data[data.run_status=='COMPLETE'];con=pd.read_csv(out/'convergence.csv')
    fig,ax=plt.subplots(figsize=(7.2,3.6))
    for method in METHODS:
        for j,(seed,g) in enumerate(con[con.method==method].groupby('seed')):
            ax.step(g.unique_index,g.score_mw,where='post',color=colors[method],ls='-' if j==0 else '--',
                lw=1.5,label=labels[method] if j==0 else None)
    ax.set(xlabel='已评价唯一候选数',ylabel='Hard长期功率安全上界 / mW',xlim=(1,384));ax.grid(alpha=.2);ax.legend(frameon=False)
    store(fig,folder,'图01_三算法收敛','相同初始候选、训练目标和384预算；每方法两条配对种子曲线。',con)
    fig,ax=plt.subplots(figsize=(7.2,3.6))
    for i,(_,r) in enumerate(valid.iterrows()):
        ax.plot([r.lower_mw,r.upper_mw],[i,i],lw=3,color=colors[r.method]);ax.scatter([r.lower_mw,r.upper_mw],[i,i],s=20,color=colors[r.method])
    ax.set_yticks(range(len(valid)),valid['run']);ax.set(xlabel='Hard长期平均功率安全区间 / mW');ax.grid(axis='x',alpha=.2)
    store(fig,folder,'图02_长期功率区间','区间不是置信区间；PARTIAL不填充为EXACT；含TIME_FIRST基线。',valid)
    methods=pd.read_csv(out/'methods.csv');fig,axes=plt.subplots(1,2,figsize=(8,3.5))
    for index,(_,r) in enumerate(methods.iterrows()):
        axes[0].bar(index,r.feasible_unique_percent_mean,color=colors[r.method])
        axes[1].bar(index,r.search_seconds_original_mean,color=colors[r.method])
    for ax in axes:ax.set_xticks(range(3),['QHA','Random','LLH-only']);ax.grid(axis='y',alpha=.2)
    axes[0].set_ylabel('搜索唯一候选RTA可行率 / %');axes[1].set_ylabel('原始搜索墙钟 / s')
    store(fig,folder,'图03_RTA与搜索成本','每方法2种子均值；QHA使用原记录耗时，不以复用耗时作不公平比较。',methods)
    jobs=pd.read_csv(out/'jobs.csv');soft=jobs[jobs.criticality=='soft'];fig,axes=plt.subplots(1,2,figsize=(8,3.5))
    for i,method in enumerate([*METHODS,'TIME_FIRST']):
        r=valid[valid.method==method];g=soft[soft.method==method]
        if r.empty:continue
        axes[0].bar(i,r.soft_window_completion_percent.mean(),color=colors[method])
        axes[1].bar(i,r.soft_mean_response_ms.mean(),color=colors[method])
    for ax in axes:ax.set_xticks(range(4),['QHA','Random','LLH-only','基线']);ax.grid(axis='y',alpha=.2)
    axes[0].set_ylabel('窗口Soft完成/请求 / %');axes[1].set_ylabel('已完成Soft平均响应时间 / ms')
    store(fig,folder,'图04_Soft联合调度','同一900.001s窗口，两Soft流；末尾在途请求不计为丢弃；不是长期服务率。',soft)
    u=pd.read_csv(out/'resource_utilization.csv');p=u.groupby(['resource','method']).utilization.mean().unstack().reindex([0,1,10,11,20,99])
    columns=[c for c in [*METHODS,'TIME_FIRST'] if c in p]
    ax=(p[columns]*100).plot.bar(figsize=(8,3.6),color=[colors[c] for c in columns],rot=0)
    ax.set_xticklabels(['CPU0','CPU1','RP0','RP1','NPU','Rec']);ax.set(xlabel='资源',ylabel='窗口平均利用率 / %');ax.grid(axis='y',alpha=.2)
    store(ax.figure,folder,'图05_资源利用率','每方法两种子均值；基线单次；所有窗口长度一致。',u)
    rm=pd.read_csv(out/'rm_execution.csv');p=rm.groupby(['rm','method']).compute_starts.mean().unstack()
    ax=p[columns].plot.bar(figsize=(8,3.6),color=[colors[c] for c in columns],rot=0)
    ax.set(xlabel='RM功能',ylabel='实际计算启动次数');ax.grid(axis='y',alpha=.2)
    store(ax.figure,folder,'图06_RM实际执行','Hard与Soft合计；零使用RM保留，不以名义映射或初始化代替计算。',rm)
    best=summary['best_qha']
    if best:
        trace=read(root/'runs'/best['run']/'runtime_trace.json');selected=[r for r in trace if r['start']<180000 and r['label']]
        fig,ax=plt.subplots(figsize=(9,3.8));resources=[0,1,10,11,20,99]
        taskcolors={0:PALETTE['terracotta'],1:PALETTE['navy'],2:PALETTE['sage'],3:PALETTE['gold']}
        for r in selected:
            start=r['start']/1000;end=min(r['end'],180000)/1000
            ax.broken_barh([(start,end-start)],(resources.index(r['resource'])-.32,.64),
                facecolors=taskcolors[r['label'][1]],edgecolors='none',hatch='//' if r['label'][0] in ('rec','config') else None)
        ax.set_yticks(range(6),['CPU0','CPU1','RP0','RP1','NPU','Rec']);ax.set(xlabel='模型时间 / s',xlim=(0,180))
        ax.grid(axis='x',alpha=.15);ax.legend(handles=[Patch(color=taskcolors[i],label=l) for i,l in enumerate(['Hard EO','Hard SAR','Soft EO 1','Soft EO 2'])],
            loc='upper center',bbox_to_anchor=(.5,1.17),ncol=4,frameon=False)
        store(fig,folder,'图07_代表性联合Trace','最低训练上界QHA映射；完整900.001s窗口的前180s；斜线为配置阶段。',pd.DataFrame(selected))
    rt=pd.read_csv(out/'hard_rta.csv');rt['margin_percent']=100*rt.margin_ms/rt.deadline_ms
    p=rt.groupby(['task','method']).margin_percent.mean().unstack()
    ax=p[columns].plot.bar(figsize=(8,3.6),color=[colors[c] for c in columns],rot=0)
    ax.set(xlabel='Hard任务',ylabel='RTA保证的截止期裕量 / %');ax.grid(axis='y',alpha=.2)
    store(ax.figure,folder,'图08_Hard实时裕量','正式RTA响应界相对Deadline的裕量；不是有限Trace平均响应时间。',rt)
    en=pd.read_csv(out/'hard_energy_components.csv')
    names={'cpu_dynamic_mw':'CPU计算','npu_pl_resident_and_activity_mw':'NPU配套PL与活动',
        'fpga_dynamic_increment_mw':'RM执行动态增量','resident_baseline':'RM驻留基线','reconfiguration_lp':'FPGA重配置'}
    fig,axes=plt.subplots(2,3,figsize=(10,6))
    for ax,(component,title) in zip(axes.flat,names.items()):
        group=en[en.component==component].groupby('method')[['lower_mw','upper_mw']].mean()
        for i,method in enumerate([*METHODS,'TIME_FIRST']):
            if method not in group.index:continue
            r=group.loc[method];ax.vlines(i,r.lower_mw,r.upper_mw,color=colors[method],lw=3)
            ax.scatter([i,i],[r.lower_mw,r.upper_mw],color=colors[method],s=18)
        ax.set_xticks(range(4),['QHA','Random','LLH-only','基线']);ax.set(title=title,ylabel='功率 / mW');ax.grid(axis='y',alpha=.2)
    axes.flat[-1].axis('off')
    store(fig,folder,'图09_Hard能耗分项','固定项为重合端点；驻留与重配置为分项保守区间；不是完整混合系统实测能耗。',en)


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=Path,required=True)
    p.add_argument('--no-plots',action='store_true');a=p.parse_args();analyze(a.output,plots=not a.no_plots)


if __name__=='__main__':main()
