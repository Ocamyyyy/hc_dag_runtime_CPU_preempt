"""Read-only formal statistics and reproducible Chinese figures; no fake runs."""
import csv
from pathlib import Path
from statistics import mean,stdev,median
from experiments.real_heterogeneous.period_joint_screen.core import read,save
from experiments.real_heterogeneous.eo_priority.runner import csv_rows


def generate(out,config):
    out=Path(out);folder=out/'statistics';folder.mkdir(exist_ok=True)
    runs=[]
    for path in sorted((out/'search').glob('*/result.json')):
        r=read(path);r['source']=str(path);r['formal_budget']=path.parent.name.endswith('_b'+str(config['unique_budget']))
        runs.append(r)
    csv_rows(folder/'runs.csv',[{k:v for k,v in r.items() if k not in ('training_winner','trace_qualifications')} for r in runs])
    groups=[]
    for method in config['methods']:
        actual=[r for r in runs if r['formal_budget'] and r['method']==method]
        fair=[r for r in actual if r['status']=='QUALIFIED' and r['unique']==config['unique_budget']]
        values=[r['best_score'] for r in fair]
        groups.append(dict(method=method,completed_searches=len(actual),qualified_full_budget=len(fair),
            failed_or_short_budget=len(actual)-len(fair),mean_upper_mw=mean(values) if values else None,
            sample_std_mw=stdev(values) if len(values)>1 else None,median_mw=median(values) if values else None,
            minimum_mw=min(values,default=None),maximum_mw=max(values,default=None)))
    csv_rows(folder/'method_comparison.csv',groups)
    summary=dict(planned_searches=30,formal_completed=sum(r['formal_budget'] for r in runs),
        diagnostic_searches=sum(not r['formal_budget'] for r in runs),methods=groups,
        EXACT=None,energy_scope='Hard-only safe upper objective; finite mixed trace is separate',
        deployment_approved=False)
    save(folder/'summary.json',summary)
    (folder/'report.md').write_text('# 模型级正式实验统计\n\n计划30次，已完成'+str(summary['formal_completed'])+
        '次。诊断搜索'+str(summary['diagnostic_searches'])+'次，不并入正式方法统计。\n\n'
        '仅合格且达到384个唯一候选的结果进入同预算统计；失败及不足预算结果完整保留。'
        '统计的目标为长期安全上界，不是EXACT或板测功耗。部署审批仍为false。\n',encoding='utf-8')
    eligible=[r for r in runs if r['formal_budget'] and r['status']=='QUALIFIED' and r['unique']==config['unique_budget']]
    if not eligible:
        print('STATS: no completed qualified formal runs; figures deferred, no fabricated 30-run results',flush=True);return summary
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    plt.rcParams.update({'font.family':['Microsoft YaHei','DejaVu Sans'],'axes.unicode_minus':False,'font.size':11})
    colors={'QHA':'#DF7A5E','RANDOM':'#3C405B','LLH_ONLY':'#82B29A'}
    names={'QHA':'四算子搜索','RANDOM':'随机搜索','LLH_ONLY':'局部启发式'}
    figures=folder/'figures';figures.mkdir(exist_ok=True)
    def store(fig,name):
        fig.tight_layout();fig.savefig(figures/(name+'.jpg'),dpi=600);fig.savefig(figures/(name+'.pdf'));plt.close(fig)
    curves=[];fig,ax=plt.subplots(figsize=(6.5,4))
    for method in config['methods']:
        selected=[r for r in eligible if r['method']==method]
        if not selected:continue
        series=[]
        for run in selected:
            source=Path(run['source']).parent/'incumbent_trajectory.csv'
            with source.open(encoding='utf-8-sig') as stream:
                series.append({int(row['unique_index']):float(row['score_mw']) for row in csv.DictReader(stream) if row.get('score_mw')})
        xs=[];ys=[];std=[]
        for index in range(1,config['unique_budget']+1):
            values=[r[index] for r in series if index in r]
            if not values:continue
            m=mean(values);s=stdev(values) if len(values)>1 else 0
            xs.append(index);ys.append(m);std.append(s);curves.append(dict(method=method,unique=index,mean=m,std=s,observed_samples=len(values)))
        ax.plot(xs,ys,color=colors[method],label=names[method]);ax.fill_between(xs,[v-s for v,s in zip(ys,std)],[v+s for v,s in zip(ys,std)],color=colors[method],alpha=.15)
    ax.set(xlabel='唯一候选评价次数',ylabel='长期功率安全上界 / mW');ax.legend();store(fig,'收敛曲线')
    csv_rows(figures/'convergence.csv',curves)
    fig,ax=plt.subplots(figsize=(6.5,4));methods=[m for m in config['methods'] if any(r['method']==m for r in eligible)]
    values=[[r['best_score'] for r in eligible if r['method']==m] for m in methods]
    ax.boxplot(values,tick_labels=[names[m] for m in methods])
    for i,(m,v) in enumerate(zip(methods,values),1):ax.scatter([i+(j-(len(v)-1)/2)*.025 for j in range(len(v))],v,color=colors[m],s=18)
    ax.set_ylabel('长期功率安全上界 / mW');store(fig,'最终目标分布')
    csv_rows(figures/'objective_samples.csv',[dict(method=r['method'],upper=r['best_score']) for r in eligible])
    fig,ax=plt.subplots(figsize=(6.5,4));bounds=[]
    for i,m in enumerate(methods):
        rs=[r for r in eligible if r['method']==m]
        lo=mean(r['training_winner']['lower_mw'] for r in rs);hi=mean(r['training_winner']['upper_mw'] for r in rs)
        ax.vlines(i,lo,hi,color=colors[m],lw=5);ax.scatter([i,i],[lo,hi],color=colors[m]);bounds.append(dict(method=m,mean_lower=lo,mean_upper=hi))
    ax.set_xticks(range(len(methods)),[names[m] for m in methods]);ax.set_ylabel('长期平均功率界 / mW');store(fig,'长期功率区间');csv_rows(figures/'bounds.csv',bounds)
    fig,ax=plt.subplots(figsize=(7,4));rows=[];bottom=[0.]*len(methods)
    labels=['CPU','NPU配套PL','RM驻留','RM执行增量','重配置'];palette=['#DF7A5E','#3C405B','#82B29A','#F2CC8E','#B8B4A2']
    for j,(label,color) in enumerate(zip(labels,palette)):
        vals=[]
        for m in methods:
            samples=[]
            for r in eligible:
                if r['method']!=m:continue
                d=read(Path(r['source']).parent/'power_components.json')
                v=[d['cpu_dynamic_mw'],d['npu_pl_resident_and_activity_mw'],sum(x['resident_baseline_upper_mw'] for x in d['rp']),
                    d['fpga_dynamic_increment_mw'],sum(x['reconfiguration_lp_upper_mw'] for x in d['rp'])]
                samples.append(v[j]);rows.append(dict(method=m,component=label,mw=v[j]))
            vals.append(mean(samples))
        ax.bar(range(len(methods)),vals,bottom=bottom,label=label,color=color);bottom=[a+b for a,b in zip(bottom,vals)]
    ax.set_xticks(range(len(methods)),[names[m] for m in methods]);ax.set_ylabel('分项可加保守贡献 / mW');ax.legend(ncol=3);store(fig,'功率分项');csv_rows(figures/'components.csv',rows)
    print('STATS/FIGURES complete',folder,flush=True);return summary
