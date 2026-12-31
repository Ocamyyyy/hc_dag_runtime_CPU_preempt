"""Read-only recommendation replay instrumentation; no scheduling decisions."""
import argparse
import ast
from collections import defaultdict
from dataclasses import asdict
import pickle
from pathlib import Path

from .model_protocol import NPUWaitObserver,ReferenceDemand
from .feedback import FeedbackRuntime
from .formal_campaign import record_for
from experiments.real_heterogeneous.inputs import Chapter4Input
from experiments.real_heterogeneous.pilot_scenarios import read,save
from experiments.real_heterogeneous.pilot_validation import mixed_trace
from experiments.real_heterogeneous.eo_priority.runner import csv_rows


class CampaignObserver(NPUWaitObserver):
    def __init__(self):
        super().__init__();self.token=None;self.predictions=[];self.slack=[];self.active_peak={};self.npu_queue_peak={}
        self.fp_ready={};self.fp_submit={};self.fp_reasons={};self.fp_resource={}

    def step(self,event,sim):
        super().step(event,sim)
        for tid,jobs in sim.state.active_soft_jobs.items():self.active_peak[tid]=max(self.active_peak.get(tid,0),len(jobs))
        queued=defaultdict(int)
        for queue in sim.state.soft_npu_ready_queues.values():
            for ref in queue:queued[ref.task_id]+=1
        for tid,count in queued.items():self.npu_queue_peak[tid]=max(self.npu_queue_peak.get(tid,0),count)
        for queue in sim.state.soft_fpga_ready_queues.values():
            for ref in queue:
                k=(ref.task_id,ref.job_id,ref.node_id);rid=sim.soft_task_by_id[ref.task_id].nodes[ref.node_id].mapped_resource
                self.fp_ready.setdefault(k,sim.state.soft_fpga_enqueue_times.get(k,event.time));self.fp_resource[k]=rid
                if not sim.state.is_resource_idle(rid):reason='RP_NONPREEMPTIVE_RESOURCE_BUSY'
                elif getattr(sim,'suspended',False):reason='SOFT_ADMISSION_SUSPENDED_FOR_SAFETY'
                else:reason=(sim.state.admission_diagnostics or {}).get(('fpga',rid),'UTILITY_OR_UNOBSERVED_WAIT')
                counts=self.fp_reasons.setdefault(k,{});counts[reason]=counts.get(reason,0)+1
        batch=event.submitted_fpga_batch
        if batch is not None:
            for ref in batch.instances:
                k=(ref.task_id,ref.job_id,ref.node_id)
                self.fp_ready.setdefault(k,event.time);self.fp_submit[k]=batch.submit_time;self.fp_resource[k]=batch.target_rp_id
        schedule=sim.state.hard_schedule
        executing=[]
        for rid,execution in sorted(sim.state.resource_executions.items()):
            ref=getattr(execution,'node',execution)
            executing.append((rid,getattr(ref,'task_id',None),getattr(ref,'job_id',None),
                getattr(ref,'node_id',None),getattr(ref,'batch_id',None)))
        token=(len(sim.state.unified_admission_ledger),getattr(sim,'replans',0),tuple(executing),
            tuple(sim.state.active_soft_npu),
            tuple((k,j.job.completed_node_count) for k,j in sorted(schedule.jobs.items())))
        if token==self.token:return
        self.token=token
        for (tid,jid),job in sorted(schedule.jobs.items()):
            for nid,entry in sorted(job.node_schedules.items()):
                self.predictions.append({**asdict(entry),'epoch':event.time,'task_id':tid,'job_id':jid,'node_id':nid,
                    'release':job.job.release_time,'deadline':job.job.absolute_deadline})
            for pid,value in job.job.path_slack.items():
                self.slack.append(dict(epoch=event.time,task_id=tid,job_id=jid,path_id=pid,slack_ticks=value))


def node_rows(trace,mixed,model,record,sim):
    groups=defaultdict(list);completed_jobs={(x['task_id'],x['job_id']) for x in [*mixed['hard_completions'],*mixed['soft_completions']]}
    completed_nodes=set()
    for job in sim.state.hard_schedule.jobs.values():
        completed_nodes.update((job.job.task_id,job.job.job_id,nid) for nid,n in job.job.node_instances.items() if n.completed)
    for job in sim.state.iter_active_soft_jobs():
        completed_nodes.update((job.task_id,job.job_id,nid) for nid in job.completed_node_ids)
    releases={(x['task_id'],x['job_id']):x['release_time'] for x in [*mixed['hard_completions'],*mixed['soft_completions']]}
    for x in mixed['soft_release_attempts']:
        if x.get('job_id') is not None:releases[(x['task_id'],x['job_id'])]=x['release_time']
    for row in trace:
        label=row['label']
        if not label or label[0] not in ('cpu','fpga','npu'):continue
        jid=ast.literal_eval(label[2]);ids=list(jid) if isinstance(jid,(tuple,list)) else [jid]
        for j in ids:groups[(label[1],j,label[3])].append(dict(**row,batch_size=len(ids)))
    tasks={t.task_id:t for t in [*record.mapped_tasks,*model.soft_tasks]}
    ends={k:max(x['end'] for x in intervals) for k,intervals in groups.items() if k in completed_nodes or k[:2] in completed_jobs}
    def finish(tid,jid,nid,visiting=None):
        k=(tid,jid,nid)
        if k in ends:return ends[k]
        node=tasks[tid].nodes[nid]
        if node.execution_time or node.reconfiguration_time:return None
        values=[finish(tid,jid,p) for p in node.predecessors]
        if any(v is None for v in values):return None
        return max([releases.get((tid,jid),tasks[tid].phase+(jid-1)*tasks[tid].period),*values])
    rows=[]
    # Emit real nodes that have not started too, instead of silently omitting
    # accepted, queued jobs from the node-level reference dataset.
    for release in mixed['soft_release_attempts']:
        if not release.get('dropped') and release.get('job_id') is not None:
            tid,jid=release['task_id'],release['job_id']
            for nid in tasks[tid].nodes:groups.setdefault((tid,jid,nid),[])
    for (tid,jid,nid),intervals in sorted(groups.items()):
        node=tasks[tid].nodes[nid];release=releases.get((tid,jid),tasks[tid].phase+(jid-1)*tasks[tid].period)
        predecessors=[finish(tid,jid,p) for p in node.predecessors]
        ready=None if any(v is None for v in predecessors) else max([release,*predecessors])
        batches=max((x['batch_size'] for x in intervals),default=1)
        rows.append(dict(task=model.task_names[tid],task_id=tid,job_id=jid,node_id=nid,node=model.external_ids.get((tid,nid),'VIRTUAL'),
            release=release,ready=ready,start=min((x['start'] for x in intervals),default=None),last_observed_end=max((x['end'] for x in intervals),default=None),
            completion=ends.get((tid,jid,nid)),completed_within_window=(tid,jid,nid) in ends,
            resources=sorted({x['resource'] for x in intervals}),service_ticks=sum((x['end']-x['start'])/x['batch_size'] for x in intervals),
            segments=len(intervals),batch_size=batches,
            timing_semantics='NOT_EXECUTED_BY_WINDOW_END' if not intervals else 'ATOMIC_SHARED_BATCH_WINDOW' if batches>1 else 'OBSERVED_MODEL_EXECUTION_SEGMENTS'))
    return rows


def observed_aoi(completions,window):
    if not completions:return dict(start=None,mean_ms=None,max_ms=None)
    rows=sorted(completions,key=lambda r:r['completion_time']);start=last=rows[0]['completion_time'];fresh=rows[0]['release_time']
    area=0.;maximum=last-fresh
    for row in rows[1:]:
        t=row['completion_time'];d=t-last
        area+=(last-fresh)*d+d*d/2;maximum=max(maximum,t-fresh)
        fresh=max(fresh,row['release_time']);last=t
    d=window-last;area+=(last-fresh)*d+d*d/2;maximum=max(maximum,window-fresh)
    return dict(start=start,mean_ms=area/(window-start) if window>start else None,max_ms=maximum,
        scope='after first completed update only; no assumed initial information timestamp')


def replay(root):
    root=Path(root);c=read(root/'campaign_config.json');selection=read(root/'recommendation_prevalidation.json')
    chosen=read(root/'search'/f"{selection['method']}_s{selection['seed']}_b384"/'result.json')
    record=record_for(root,chosen);model=Chapter4Input(root/'input.json');gid=chosen['runtime_witness_group']
    for mode in c['runtime_modes']:
        folder=root/'recommendation/simulation_reference'/mode;folder.mkdir(parents=True,exist_ok=True)
        if (folder/'instrumentation_verified.json').exists():print('OBSERVED REPLAY SKIP',mode,flush=True);continue
        observer=pickle.loads((folder/'observer.pkl').read_bytes()) if (folder/'observer.pkl').exists() else CampaignObserver()
        options={} if mode=='BUDGET' else dict(simulator_class=FeedbackRuntime,simulator_options=dict(duration_provider=ReferenceDemand(model)))
        for attempt in range(c['maximum_runtime_chunks']):
            mixed,_=mixed_trace(record,model,folder,c['window_ticks'],wall_seconds=c['trace_wall_seconds'],resume_runtime=True,
                step_callback=observer.step,progress_callback=lambda e:print('OBSERVED REPLAY',mode,e['ticks'],'/',e['target'],flush=True),**options)
            (folder/'observer.pkl').write_bytes(pickle.dumps(observer))
            if mixed['ticks']==c['window_ticks']:break
        if mixed['ticks']!=c['window_ticks']:raise RuntimeError('Instrumented replay remains partial')
        original=root/'validation'/gid/mode
        actual=read(folder/'runtime_trace.json')
        if actual!=read(original/'runtime_trace.json'):raise ValueError('Read-only observer changed actual trace')
        expected=read(original/'mixed_runtime.json')
        for field in ('hard_completions','soft_completions','hard_misses','rec_operations_started','soft_reuse_batches'):
            if mixed[field]!=expected[field]:raise ValueError('Observer changed '+field)
        sim=pickle.loads((folder/'runtime_checkpoint.pkl').read_bytes())
        csv_rows(folder/'prediction_schedule.csv',observer.predictions);csv_rows(folder/'path_slack_snapshots.csv',observer.slack)
        csv_rows(folder/'soft_npu_wait.csv',observer.rows());csv_rows(folder/'nodes.csv',node_rows(actual,mixed,model,record,sim))
        csv_rows(folder/'soft_fpga_wait.csv',[dict(task_id=k[0],job_id=k[1],node_id=k[2],resource=observer.fp_resource[k],
            ready=ready,submit=observer.fp_submit.get(k),ready_wait=None if k not in observer.fp_submit else observer.fp_submit[k]-ready,
            pending_wait_at_window_end=None if k in observer.fp_submit else mixed['ticks']-ready,
            observed_reason_ticks=observer.fp_reasons.get(k,{}),reason_scope='post-decision observed categories, not physical-device causality')
            for k,ready in sorted(observer.fp_ready.items())])
        job_rows=[dict(criticality=kind,**x,response=x['completion_time']-x['release_time'],completed=True,dropped=False)
            for kind,entries in [('HARD',mixed['hard_completions']),('SOFT',mixed['soft_completions'])] for x in entries]
        completed_ids={(x['task_id'],x['job_id']) for x in job_rows}
        for release in mixed['soft_release_attempts']:
            if (release['task_id'],release.get('job_id')) not in completed_ids:
                job_rows.append(dict(criticality='SOFT',**release,completion_time=None,response=None,completed=False,
                    age_at_window_end=mixed['ticks']-release['release_time']))
        csv_rows(folder/'jobs.csv',job_rows)
        csv_rows(folder/'soft_release_attempts.csv',mixed['soft_release_attempts'])
        csv_rows(folder/'soft_batch_reservations.csv',mixed['soft_batches'])
        csv_rows(folder/'soft_npu_reservations.csv',[dict(planned_start=a['time'],planned_end=a['end'],
            **{k:v for k,v in a.items() if k not in ('time','end')}) for a in mixed['npu_actions']])
        save(folder/'future_path_reservations_at_window_end.json',mixed['future_path_reservations'])
        soft_performance=[]
        for task in model.soft_tasks:
            complete=[r for r in mixed['soft_completions'] if r['task_id']==task.task_id]
            soft_performance.append(dict(task=model.task_names[task.task_id],completed=len(complete),
                throughput_per_second=len(complete)/(mixed['ticks']*model.config['tick_ns']/1e9),
                active_job_peak=observer.active_peak.get(task.task_id,0),npu_queue_peak=observer.npu_queue_peak.get(task.task_id,0),
                aoi=observed_aoi(complete,mixed['ticks'])))
        csv_rows(folder/'soft_performance.csv',soft_performance)
        csv_rows(folder/'resources.csv',actual);csv_rows(folder/'ledger.csv',mixed['ledger'])
        with (folder/'simulation_trace.jsonl').open('w',encoding='utf-8') as stream:
            import json
            for row in actual:stream.write(json.dumps(row,ensure_ascii=False)+'\n')
        save(folder/'instrumentation_verified.json',dict(trace_equal_to_formal_witness=True,job_statistics_equal=True,
            future_actual_demand_not_read=True,prediction_snapshots=len(observer.predictions),path_slack_snapshots=len(observer.slack),
            batch_semantics='Node completion occurs at shared atomic batch end, no invented per-node hardware timestamps',EXACT=None))
        print('OBSERVED REPLAY VERIFIED',mode,flush=True)
    plot_trace(root)


def plot_trace(root):
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    from matplotlib.patches import Patch
    plt.rcParams.update({'font.family':['Microsoft YaHei','DejaVu Sans'],'axes.unicode_minus':False,'pdf.fonttype':42})
    model=Chapter4Input(root/'input.json');resources=[0,1,10,11,20,model.platform.rec.resource_id]
    names=['CPU0','CPU1','RP0','RP1','NPU','Rec'];palette={0:'#DF7A5E',1:'#3C405B',2:'#82B29A',3:'#F2CC8E'}
    fig,axes=plt.subplots(2,1,figsize=(12,6.5),sharex=True);source_rows=[]
    for ax,mode,title in zip(axes,['BUDGET','MEASURED_REFERENCE'],['保守预算执行','经验参考反馈执行']):
        trace=read(root/'recommendation/simulation_reference'/mode/'runtime_trace.json')
        for row in trace:
            if row['label'] is None or row['start']>=75001:continue
            rid=row['resource'];start=row['start']/1000;end=min(row['end'],75001)/1000
            if rid not in resources or end<=start:continue
            source_rows.append(dict(mode=mode,resource=rid,start_seconds=start,end_seconds=end,label=row['label']))
            kind,tid,*_=row['label'];config=kind in ('config','rec')
            ax.broken_barh([(start,end-start)],(resources.index(rid)-.32,.64),facecolors=palette[tid],edgecolors='none',hatch='//' if config else None,alpha=.65 if config else 1)
        ax.set_yticks(range(len(resources)),names);ax.set_title(title);ax.grid(axis='x',alpha=.2)
    axes[-1].set_xlabel('相对时间 / s');axes[-1].set_xlim(0,75.001)
    fig.legend(handles=[Patch(color=palette[i],label=n) for i,n in enumerate(['Hard EO','Hard SAR','Soft EO1','Soft EO2'])],loc='upper center',ncol=4,bbox_to_anchor=(.5,1.0))
    fig.tight_layout(rect=(0,0,1,.93));folder=root/'figures';folder.mkdir(exist_ok=True)
    csv_rows(folder/'representative_trace_source.csv',source_rows)
    fig.savefig(folder/'代表性联合调度.jpg',dpi=600,bbox_inches='tight');fig.savefig(folder/'代表性联合调度.pdf',bbox_inches='tight');plt.close(fig)


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--output',type=Path,required=True);a=p.parse_args();replay(a.output.resolve())
