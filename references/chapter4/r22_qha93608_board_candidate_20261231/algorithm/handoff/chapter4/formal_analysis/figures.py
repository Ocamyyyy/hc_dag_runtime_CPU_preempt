"""Chinese figures from source CSVs; chapter 2/3 palette and typography sizes."""
import csv
import json
from pathlib import Path
import argparse
import hashlib
import shutil

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib import font_manager
from matplotlib.patches import Patch
import numpy as np
import pandas as pd

COLORS={'QHA':'#3C405B','RANDOM':'#DF7A5E','LLH_ONLY':'#82B29A'}
PALETTE={'ivory':'#F4F1DE','terracotta':'#DF7A5E','navy':'#3C405B',
         'sage':'#82B29A','gold':'#F2CC8E'}
LABELS={'QHA':'四算子固定均匀搜索','RANDOM':'Random','LLH_ONLY':'LLH-only'}
RESOURCES=[0,1,10,11,20,99]
RESLABEL=['CPU0','CPU1','RP0','RP1','NPU','Rec']


def configure():
    for name in ('SimSun','Microsoft YaHei','Noto Sans CJK SC','WenQuanYi Zen Hei'):
        try: font_manager.findfont(name,fallback_to_default=False);break
        except ValueError:continue
    else:raise RuntimeError('A Chinese font is required; install SimSun/Noto Sans CJK SC')
    plt.rcParams.update({'font.family':[name,'Times New Roman','DejaVu Sans'],'font.size':10,
        'axes.labelsize':11,'axes.titlesize':11,'legend.fontsize':9.5,'xtick.labelsize':9.5,
        'ytick.labelsize':9,'pdf.fonttype':42,'ps.fonttype':42,'axes.unicode_minus':False,
        'axes.spines.top':False,'axes.spines.right':False,'savefig.dpi':600})
    return name


def store(fig,folder,stem,note,source):
    fig.text(.5,.012,note,ha='center',va='bottom',fontsize=8)
    fig.tight_layout(rect=(0,.07,1,1))
    fig.savefig(folder/f'{stem}.jpg',dpi=600,bbox_inches='tight',pil_kwargs={'quality':95})
    fig.savefig(folder/f'{stem}.pdf',bbox_inches='tight')
    plt.close(fig)
    source.to_csv(folder/f'{stem}.csv',index=False,encoding='utf-8-sig')


def generate(output,input_dir,selected):
    output=Path(output);input_dir=Path(input_dir);folder=output/'figures';folder.mkdir(exist_ok=True)
    font=configure();s=pd.read_csv(output/'search_results.csv');m=pd.read_csv(output/'methods.csv')
    c=pd.read_csv(output/'convergence.csv');runtime=pd.read_csv(output/'runtime_results.csv')
    methods=list(COLORS)
    fig,ax=plt.subplots(figsize=(7.2,3.5))
    for method in methods:
        for j,(_,g) in enumerate(c[(c.priority=='EO_FIRST')&(c.method==method)].groupby('run',sort=True)):
            ax.step(g.unique_index,g.score_mw,where='post',color=COLORS[method],ls='-' if j==0 else '--',
                    lw=1.5,label=LABELS[method] if j==0 else None)
    ax.set(xlabel='已评价唯一候选数',ylabel='当前最优Hard功率安全上界 / mW',xlim=(1,384))
    ax.grid(alpha=.2);ax.legend(frameon=False)
    store(fig,folder,'图01_搜索收敛','EO优先；每方法2条Search Seed曲线；SAR优先未找到RTA可证明映射，不补造评分。',c)

    fig,axes=plt.subplots(1,2,figsize=(8,3.4));x=np.arange(3)
    for j,p in enumerate(('EO_FIRST','SAR_FIRST')):
        g=m[m.priority==p].set_index('method').loc[methods]
        axes[0].bar(x+(j-.5)*.32,g.candidate_feasible_percent,width=.32,
                    color=[COLORS[k] for k in methods],alpha=1 if j==0 else .35,
                    hatch=None if j==0 else '//',label='EO优先' if j==0 else 'SAR优先')
    axes[0].set_xticks(x,[LABELS[k] for k in methods],rotation=12);axes[0].set_ylabel('候选RTA通过率 / %')
    axes[0].legend(frameon=False);axes[0].grid(axis='y',alpha=.2)
    for j,method in enumerate(methods):
        vals=s[(s.priority=='EO_FIRST')&(s.method==method)].upper_mw
        axes[1].bar(j,vals.mean(),color=COLORS[method],width=.6)
        axes[1].scatter([j]*len(vals),vals,color='black',s=18,zorder=3)
    axes[1].set_xticks(x,[LABELS[k] for k in methods],rotation=12)
    axes[1].set_ylabel('最终Hard训练安全上界 / mW');axes[1].set_ylim(800,865);axes[1].grid(axis='y',alpha=.2)
    store(fig,folder,'图02_实时可行率与训练结果','每方法/优先级768个唯一候选；功率面板仅EO优先，黑点为2次搜索。',s)

    e=pd.read_csv(output/'components.csv');e=e[e.run==selected]
    names=['TIME_FIRST','PREVIOUS','WINNER'];parts=['cpu_dynamic_mw','npu_pl_resident_and_activity_mw',
        'fpga_dynamic_increment_mw','fpga_resident_baseline_mw','fpga_reconfiguration_mw']
    plabel=['CPU计算','NPU配套PL','RM动态增量','RM驻留','FPGA重构']
    colors=[PALETTE[k] for k in ('terracotta','navy','sage','gold','ivory')]
    fig,axes=plt.subplots(1,2,figsize=(8,3.6));bottom=np.zeros(3)
    for part,label,color in zip(parts,plabel,colors):
        subset=e[e.component==part].set_index('label').loc[names]
        low=subset.lower_mw.to_numpy();high=subset.upper_mw.to_numpy()
        axes[0].bar(np.arange(3),low,bottom=bottom,color=color,width=.62,label=label,
                    edgecolor='#3C405B' if part=='fpga_reconfiguration_mw' else 'none',linewidth=.4)
        axes[0].bar(np.arange(3),high-low,bottom=bottom+low,color=color,hatch='///',width=.62,
                    edgecolor='#3C405B',linewidth=.35)
        bottom+=high
    axes[0].set_xticks(range(3),['TIME_FIRST','原交接候选','最终候选']);axes[0].set_ylabel('Hard长期分项功率安全包络 / mW')
    axes[0].legend(frameon=False,fontsize=8,ncol=2);axes[0].grid(axis='y',alpha=.2)
    bounds=[]
    for label in names:
        g=e[e.label==label];bounds.append((g.lower_mw.sum(),g.upper_mw.sum()))
    for j,(lo,hi) in enumerate(bounds):
        axes[1].plot([lo,hi],[j,j],lw=5,color=colors[j]);axes[1].scatter([lo,hi],[j,j],color=colors[j],s=25)
    axes[1].set_yticks(range(3),['TIME_FIRST','原交接候选','最终候选']);axes[1].set_xlabel('Hard-only长期平均功率界 / mW')
    axes[1].grid(axis='x',alpha=.2)
    store(fig,folder,'图03_能耗优化与五项构成','斜线为分项不确定范围；解析固定项与保守包络，不是完整循环EXACT或板级实测能耗。',e)

    r=pd.read_csv(output/'hard_rta.csv');rows=r[((r.run==selected)&(r.stage=='WINNER'))|
        ((r.run=='EO_FIRST_d15000_free_QHA_s91502')&(r.stage=='TIME_FIRST'))|
        ((r.run=='SAR_FIRST_d15000_free_QHA_s91502')&(r.stage=='TIME_FIRST'))].copy()
    fig,axes=plt.subplots(1,2,figsize=(8,3.5))
    groups=[('EO_FIRST','TIME_FIRST','EO优先\nTIME_FIRST'),('EO_FIRST','WINNER','EO优先\n最终映射'),
            ('SAR_FIRST','TIME_FIRST','SAR优先\nTIME_FIRST')]
    for k,task in enumerate(('hard_eo','hard_sar')):
        vals=[];margins=[]
        for priority,stage,_ in groups:
            row=rows[(rows.priority==priority)&(rows.stage==stage)&(rows.task==task)].iloc[0]
            vals.append(row.response_ms/row.deadline_ms);margins.append(row.margin_ms/1000)
        for ax,vs in ((axes[0],vals),(axes[1],margins)):
            ax.bar(np.arange(3)+(k-.5)*.32,vs,width=.32,color=['#3C405B','#DF7A5E'][k],label=['Hard EO','Hard SAR'][k])
    axes[0].axhline(1,color='black',ls='--',lw=.8);axes[0].set_ylabel('RTA响应界 / 相对截止期')
    axes[1].axhline(0,color='black',lw=.8);axes[1].set_ylabel('RTA截止期余量 / s')
    for ax in axes:ax.set_xticks(range(3),[g[2] for g in groups]);ax.grid(axis='y',alpha=.2)
    axes[0].legend(frameon=False)
    store(fig,folder,'图04_硬实时优先级与响应界','SAR优先TIME_FIRST是失败参考，不是SAR优先优化winner；负余量表示RTA检验未通过。',rows)

    fig,axes=plt.subplots(1,2,figsize=(8,3.3));periods=[60000,30000,9000]
    final=runtime[runtime.run==selected].set_index('soft_period_ms').loc[periods]
    axes[0].bar(range(3),final.soft_completion_percent,color=['#3C405B','#82B29A','#DF7A5E'])
    for j,row in enumerate(final.itertuples()):axes[0].text(j,row.soft_completion_percent+.8,f'{row.soft_completed}/{row.soft_release_attempts}',ha='center',fontsize=9)
    axes[0].set_ylim(0,108);axes[0].set_ylabel('窗口内Soft完成 / 释放请求比例 / %')
    for method in methods:
        g=runtime[runtime.method==method].groupby('soft_period_ms').soft_mean_response_ms.mean().reindex(periods)
        axes[1].plot(range(3),g/1000,marker='o',color=COLORS[method],label=LABELS[method])
    axes[1].set_ylabel('已完成Soft Job平均响应 / s');axes[1].legend(frameon=False)
    for ax in axes:ax.set_xticks(range(3),['低：60 s','中：30 s','高：9 s']);ax.grid(axis='y',alpha=.2)
    store(fig,folder,'图05_Soft负载与响应','左：最终候选；右：每方法2次搜索的描述性均值。末尾在途Job为右删失，不等于丢弃。',runtime)

    u=pd.read_csv(output/'resource_utilization.csv');u=u[u.run==selected]
    fig,ax=plt.subplots(figsize=(7.2,3.2))
    for j,period in enumerate(periods):
        g=u[u.soft_period_ms==period].set_index('resource').reindex(RESOURCES)
        ax.bar(np.arange(6)+(j-1)*.24,g.utilization*100,width=.24,color=['#3C405B','#82B29A','#DF7A5E'][j],label=f'Soft T={period//1000} s')
    ax.set_xticks(range(6),RESLABEL);ax.set_ylabel('有限窗口资源占用率 / %');ax.legend(frameon=False,ncol=3)
    ax.grid(axis='y',alpha=.2)
    store(fig,folder,'图06_资源占用率','最终候选；RP占用包含配置和执行，Rec仅表示互斥资源占用，不重复计费能耗。',u)

    trace=json.loads((input_dir/selected/'soft_60000/runtime_trace.json').read_text(encoding='utf-8'))
    fig,axes=plt.subplots(2,1,figsize=(9,6.0))
    task_colors=['#3C405B','#DF7A5E','#82B29A']
    source=[]
    for panel,(ax,end) in enumerate(zip(axes,(120.011,20.))):
        for index,rid in enumerate(RESOURCES):
            resident='初始'
            for row in sorted((t for t in trace if t['resource']==rid),key=lambda x:x['start']):
                left=row['start']/1000;right=min(row['end']/1000,end)
                if left>=end or right<=left:continue
                label=row['label']
                if label:
                    kind,tid,job,nid,rm=label;color=task_colors[tid]
                    ax.broken_barh([(left,right-left)],(index-.31,.62),facecolors=color,
                        hatch='xx' if kind in ('rec','config') else None,edgecolors='white',linewidth=.3)
                    if kind=='fpga':resident=rm
                    if panel==1 and right-left>1:
                        ax.text((left+right)/2,index,rm or f'T{tid}:N{nid}',ha='center',va='center',fontsize=7,color='white')
                elif rid in (10,11):
                    ax.broken_barh([(left,right-left)],(index-.27,.54),facecolors=PALETTE['ivory'],edgecolors='none')
                    if panel==1 and right-left>1:ax.text((left+right)/2,index,f'驻留:{resident}',ha='center',va='center',fontsize=6)
                if panel==0:source.append({**row,'start_s':left,'end_s':right})
        ax.set_yticks(range(6),RESLABEL);ax.set_xlim(0,end);ax.set_xlabel('时间 / s');ax.grid(axis='x',alpha=.18)
    axes[0].set_title('最终候选联合调度：Soft周期60 s，代表性前120.011 s')
    axes[1].set_title('局部放大：前20 s；配置/执行与驻留分开显示')
    axes[0].legend(handles=[Patch(color=task_colors[j],label=['Hard EO','Hard SAR','Soft EO'][j]) for j in range(3)]+[
        Patch(facecolor='white',edgecolor='black',hatch='xx',label='配置占用')],frameon=False,ncol=4,
        loc='upper center',bbox_to_anchor=(.5,1.28))
    store(fig,folder,'图07_代表性联合Trace','仅展示已有实际Trace，未改变事件顺序；Hard每Job必重构，Soft才允许配置复用。',pd.DataFrame(source))

    mapping=pd.read_csv(output/'delivery/final_mapping.csv')
    fig,axes=plt.subplots(1,2,figsize=(9,8.5),gridspec_kw={'width_ratios':[1.2,1]})
    for ax,tasks in zip(axes,[['hard_sar'],['hard_eo','soft_eo']]):
        data=mapping[mapping.task.isin(tasks)]
        labels=[]
        for j,row in enumerate(data.itertuples()):
            rid=row.resource
            col=5 if row.kind=='cpu' and pd.isna(rid) else [0,1,10,11,20].index(int(rid))
            ax.scatter(col,j,s=110,marker='s',color={'cpu':'#DF7A5E','fpga':'#82B29A','npu':'#3C405B'}[row.kind])
            labels.append(f'{row.task}: {row.external_node}')
        ax.set_yticks(range(len(data)),labels,fontsize=8);ax.set_xticks(range(6),['CPU0','CPU1','RP0','RP1','NPU','CPU在线'],rotation=35)
        ax.invert_yaxis();ax.set_xlim(-.5,5.5);ax.grid(alpha=.15)
    store(fig,folder,'图08_最终映射方案','Hard映射固定；Soft CPU实例仍在线分配。颜色表示实现类别，不表示执行先后。',mapping)
    pair_file=output/'baseline_comparison.csv'
    if pair_file.stat().st_size>2:
        paired=pd.read_csv(pair_file)
        complete=paired[paired.paired_horizon_complete]
        if len(complete):
            fig,axes=plt.subplots(1,2,figsize=(8,3.3));x=np.arange(len(complete))
            for j,(prefix,label,color) in enumerate((('baseline','TIME_FIRST',PALETTE['terracotta']),('final','最终候选',PALETTE['navy']))):
                axes[0].bar(x+(j-.5)*.32,complete[f'{prefix}_soft_completion_percent'],width=.32,color=color,label=label)
                axes[1].bar(x+(j-.5)*.32,complete[f'{prefix}_soft_mean_response_ms']/1000,width=.32,color=color,label=label)
            for ax in axes:
                ax.set_xticks(x,[f'{p//1000} s' for p in complete.soft_period_ms]);ax.set_xlabel('Soft周期');ax.grid(axis='y',alpha=.2)
            axes[0].set_ylabel('窗口内Soft完成率 / %');axes[1].set_ylabel('已完成Soft Job平均响应 / s');axes[0].legend(frameon=False)
            store(fig,folder,'图09_TIME_FIRST同窗口调度对照','仅导入实际完成的配对窗口；固定任务与到达，映射及其负载均衡Soft实现可不同。',complete)
    (folder/'figure_manifest.json').write_text(json.dumps({'font':font,'dpi':600,
        'palette_source':'User supplied SCI palette No.002; consistent with chapter 2/3 method colors',
        'palette':PALETTE,'method_colors':COLORS,'formats':['JPG','PDF','CSV'],
        'long_term_exact_claim':False},ensure_ascii=False,indent=2)+'\n',encoding='utf-8')


def main():
    p=argparse.ArgumentParser(description='Redraw the archived formal figures without caches or simulation')
    p.add_argument('--archive',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    a=p.parse_args();source=a.archive.resolve();target=a.output.resolve()
    if target==source or source in target.parents:raise ValueError('Use a separate derived plot directory')
    manifest=json.loads((source/'archive_manifest.json').read_text(encoding='utf-8'))
    for name,expected in manifest['files_sha256'].items():
        if hashlib.sha256((source/name).read_bytes()).hexdigest()!=expected:
            raise ValueError(f'Archived evidence SHA mismatch: {name}')
    target.mkdir(parents=True,exist_ok=True)
    for csvfile in (source/'tables').glob('*.csv'):shutil.copy2(csvfile,target/csvfile.name)
    (target/'delivery').mkdir(exist_ok=True)
    shutil.copy2(source/'final_mapping.csv',target/'delivery/final_mapping.csv')
    generate(target,source/'traces',manifest['selected_run'])


if __name__=='__main__':main()
