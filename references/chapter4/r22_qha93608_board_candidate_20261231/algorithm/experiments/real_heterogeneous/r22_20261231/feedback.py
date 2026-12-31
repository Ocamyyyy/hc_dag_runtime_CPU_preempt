"""Causal model feedback on the formal runtime; no device/global-W3 state.

The device owns sampled demand. The predictor sees only reservation/progress
and completed phases. A sufficient priority-work envelope guards new Soft
device actions when variable occupancies/credits are enabled. Original waiting
window charges and future commitments remain mandatory and unchanged.
"""
from dataclasses import replace
from math import floor
from copy import deepcopy

from src import runtime as rt
from src import unified_admission as ua
from src.model import NodeType
from src.runtime_state import ExecutionKind
from src.soft_schedule import SoftCPUReadyEntry
from src.unified_runtime import UnifiedRuntimeSimulator


class PhaseAccounting:
    def __init__(self):
        self.overruns={};self.settled=set();self.events=[]

    def progress(self,key,served,budget,time):
        excess=max(0,served-budget);delta=max(0,excess-self.overruns.get(key,0))
        if delta:
            self.overruns[key]=excess
            self.events.append(dict(time=time,event='OVERRUN_DEBIT',key=key,amount=delta))
        return delta

    def finish(self,key,served,budget,time):
        if key in self.settled:return None
        self.settled.add(key)
        self.events.append(dict(time=time,event='PHASE_COMPLETE',key=key,served=served,budget=budget))
        return max(0,budget-served)


class FeedbackRuntime(UnifiedRuntimeSimulator):
    def __init__(self,*args,duration_provider,**kwargs):
        super().__init__(*args,**kwargs)
        self.duration_provider=duration_provider;self.accounting=PhaseAccounting()
        self.device={};self.previous_running={};self.feedback_log=[];self.suspended=False
        self.replans=0;self.last_guard_reason=None
        self.had_timing_violation=False

    @property
    def hard_task_by_id(self):
        tasks={t.task_id:t for t in self.hard_tasks};changed={}
        for key,d in self.device.items():
            if key[0]!='hard':continue
            js=None if self.state is None else self.state.hard_schedule.jobs.get((key[1],key[2]))
            if js is None or key[3] not in js.node_schedules:continue
            settled_config=key in self.accounting.settled and key[-1]=='configuration'
            overrun=key not in self.accounting.settled and d['served']>=d['budget']
            if not settled_config and not overrun:continue
            if key[1] not in changed:changed[key[1]]=deepcopy(tasks[key[1]])
            node=changed[key[1]].nodes[key[3]]
            if key[-1]=='configuration':node.reconfiguration_time=d['served'] if settled_config else d['served']+1
            else:node.execution_time=d['served']+1
        for t in changed.values():t.build_static_analysis()
        return {**tasks,**changed}

    def initialize(self):
        state=super().initialize();state.admission_guard=self.guard
        state.planning_task_provider=self.planning_tasks
        return state

    def planning_tasks(self):return self.hard_task_by_id

    def _descriptor(self,rid,execution):
        if isinstance(execution,SoftCPUReadyEntry):
            ref=execution.node;node=self.soft_task_by_id[ref.task_id].nodes[ref.node_id]
            return ('soft',ref.task_id,ref.job_id,ref.node_id,'execution'),node,node.execution_time
        if execution is None:return None
        if execution.kind is ExecutionKind.HARD_NODE:
            node=next(t for t in self.hard_tasks if t.task_id==execution.task_id).nodes[execution.node_id]
            phase='configuration' if self.state.rec_execution==execution else 'execution'
            return ('hard',execution.task_id,execution.job_id,execution.node_id,phase),node,(node.reconfiguration_time if phase=='configuration' else node.execution_time)
        if execution.kind is ExecutionKind.SOFT_NODE:
            node=self.soft_task_by_id[execution.task_id].nodes[execution.node_id]
            return ('soft',execution.task_id,execution.job_id,execution.node_id,'execution'),node,node.execution_time
        batch=self.state.soft_fpga_schedule.batches[execution.batch_id]
        node=self.soft_task_by_id[batch.task_id].nodes[batch.node_id]
        phase='configuration' if self.state.rec_execution==execution else 'execution'
        return ('batch',batch.task_id,batch.batch_id,batch.node_id,phase),node,(node.reconfiguration_time if phase=='configuration' else node.execution_time*batch.batch_size)

    def _observed_residual(self,task,js):
        total=0
        for nid,node in task.nodes.items():
            if js is not None and js.job.node_instances[nid].completed:continue
            for phase,budget in [('execution',node.execution_time),('configuration',node.reconfiguration_time if node.is_fpga() else 0)]:
                key=None if js is None else ('hard',task.task_id,js.job.job_id,nid,phase)
                if key in self.accounting.settled:continue
                served=self.device.get(key,{}).get('served',0)
                total+=max(0,budget-served)
        return total

    def headroom(self,added=0):
        """Sufficient work bound, not a shared-device serialization constraint.

        Count full unfinished target/HP work, HP future releases through each
        target deadline, and one full LP nonpreemptive/Rec blocker per target
        node. Count active Soft upper residuals plus the proposed action. This
        deliberately overcounts parallel work/blocking. CPU LP work preempts.
        """
        now=self.state.time;hard={t.task_id:t for t in self.hard_tasks}
        jobs={(j.job.task_id,j.job.release_time):j for j in self.state.hard_schedule.jobs.values()}
        # Read current commitments, including an FPGA batch committed earlier
        # in this same decision before the NPU candidate is assessed.
        soft_hold=sum(max(0,b.execution_end_time-now) for b in self.state.soft_fpga_schedule.batches.values())
        soft_hold+=sum(max(0,end-now) for ref,end in self.state.active_soft_npu.values())
        margin=None
        for (tid,release),target in jobs.items():
            task=hard[tid]
            if target.job.completed_node_count==len(task.nodes):continue
            deadline=release+task.deadline;work=added+soft_hold
            for other in hard.values():
                if other.task_id>tid:continue
                for (ot,orelease),js in jobs.items():
                    if ot==other.task_id and orelease<deadline:
                        work+=self._observed_residual(other,js)
                first=max(0,(now-other.phase+other.period-1)//other.period)
                for index in range(first,max(first,(deadline-1-other.phase)//other.period+1)):
                    r=other.phase+index*other.period
                    if r<deadline and (other.task_id,r) not in jobs:work+=self._observed_residual(other,None)
            lower=[n for t in [*self.hard_tasks,*self.soft_tasks] if t.is_soft() or t.task_id>tid for n in t.nodes.values()]
            for nid,node in task.nodes.items():
                if target.job.node_instances[nid].completed or node.is_cpu():continue
                work+=max((n.occupancy_time() for n in lower if not n.is_cpu() and n.mapped_resource==node.mapped_resource),default=0)
                if node.is_fpga():work+=max((n.reconfiguration_time for n in lower if n.is_fpga() and n.mapped_resource!=node.mapped_resource),default=0)
            value=deadline-max(now,release)-work
            margin=value if margin is None else min(margin,value)
        return max(0,10**15 if margin is None else margin) if margin is None or margin>=0 else None

    def guard(self,kind,resource,duration,rec):
        if self.suspended:self.last_guard_reason='SOFT_ADMISSION_SUSPENDED_FOR_SAFETY';return False
        if self.headroom(duration) is None:
            self.last_guard_reason='RESIDUAL_PRIORITY_WORK_ENVELOPE';return False
        return True

    def _settle_paths(self,key,amount,event):
        if key[0]!='hard' or not amount:return
        js=self.state.hard_schedule.jobs.get((key[1],key[2]))
        if js is None:return
        task=self.hard_task_by_id[key[1]]
        for pid,path in task.require_static_analysis().paths.items():
            if key[3] not in path.nodes:continue
            delta=-amount if event=='DEBIT' else min(amount,max(0,(self.headroom() or 0)-js.job.path_slack[pid]))
            if not delta:continue
            old=js.job.path_slack[pid];js.job.path_slack[pid]+=delta
            self.feedback_log.append(dict(time=self.state.time,event=event,key=key,path_id=pid,amount=abs(delta),before=old,after=js.job.path_slack[pid]))

    def _adjust_entry(self,key,node,done):
        now=self.state.time;kind,tid,jid,nid,phase=key
        if kind=='hard':
            entry=self.state.hard_schedule.jobs[(tid,jid)].node_schedules[nid]
            if node.is_cpu():
                if done:entry.cpu_intervals=[rt.CPUExecutionInterval(i.start,min(i.end,now)) for i in entry.cpu_intervals if i.start<now]
                elif entry.cpu_intervals[0].end<=now and self.device[key]['served']>=self.device[key]['budget']:
                    entry.cpu_intervals[0].end=now+1
            elif node.node_type is NodeType.NPU:
                if done or entry.npu_interval.end<=now:entry.npu_interval.end=now if done else now+1
            else:
                f=entry.fpga_interval
                if phase=='configuration' and (done or f.config_end<=now):
                    f.config_end=now if done else now+1;f.execution_end=f.config_end+node.execution_time
                elif phase=='execution' and (done or f.execution_end<=now):f.execution_end=now if done else now+1
        elif kind=='batch':
            batch=self.state.soft_fpga_schedule.batches[jid]
            if phase=='configuration' and (done or batch.config_end_time<=now):
                end=now if done else now+1
                batch=replace(batch,config_end_time=end,execution_end_time=end+node.execution_time*batch.batch_size)
            elif phase=='execution' and (done or batch.execution_end_time<=now):batch=replace(batch,execution_end_time=now if done else now+1)
            self.state.soft_fpga_schedule.batches[jid]=batch
        elif node.is_cpu():
            for execution in self.state.resource_executions.values():
                if isinstance(execution,SoftCPUReadyEntry) and (execution.node.task_id,execution.node.job_id,execution.node.node_id)==(tid,jid,nid):
                    if done:execution.remaining_time=0
                    elif execution.remaining_time<=0:execution.remaining_time=1
        else:
            ref,end=self.state.active_soft_npu[node.mapped_resource]
            if done or end<=now:self.state.active_soft_npu[node.mapped_resource]=(ref,now if done else now+1)

    def advance_schedule_stage(self):
        completed=[];changed=False
        for key,node,budget in self.previous_running.values():
            device=self.device[key];done=device['served']>=device['demand']
            debit=self.accounting.progress(key,device['served'],budget,self.state.time)
            if debit:self.suspended=True;self.had_timing_violation=True;self._settle_paths(key,debit,'DEBIT')
            if key not in self.accounting.settled:
                self._adjust_entry(key,node,done)
                if done:
                    saving=self.accounting.finish(key,device['served'],budget,self.state.time)
                    completed.append((key,saving or 0));changed|=device['served']!=budget
                elif device['served']>=budget:changed=True;self.suspended=True
        rt._process_schedule_end_boundaries(self.state,hard_task_by_id=self.hard_task_by_id,soft_task_by_id=self.soft_task_by_id,platform=self.platform)
        rt._process_soft_cpu_completion_boundaries(self.state,soft_task_by_id=self.soft_task_by_id,platform=self.platform)
        self._last_soft_job_completion_events=rt._process_completed_soft_jobs(self.state,soft_task_by_id=self.soft_task_by_id)
        for key,saving in completed:self._settle_paths(key,saving,'CREDIT')
        unsettled=[k for k,d in self.device.items() if d['served']>=d['budget'] and k not in self.accounting.settled]
        if self.suspended and not unsettled and self.headroom() is not None and all(v>=0 for js in self.state.hard_schedule.jobs.values() for v in js.job.path_slack.values()):
            self.suspended=False;self.feedback_log.append(dict(time=self.state.time,event='SOFT_ADMISSION_RESTORED'))
        if changed:
            ua.replan(self.state,self.hard_task_by_id,self.platform,boundary_started=False);self.replans+=1
        else:rt._process_schedule_start_boundaries(self.state,hard_task_by_id=self.hard_task_by_id,soft_task_by_id=self.soft_task_by_id,platform=self.platform)
        return self.state

    def step(self):
        event=super().step();running={}
        for rid,execution in event.execution_snapshot.resource_executions.items():
            if execution is None:continue
            descriptor=self._descriptor(rid,execution)
            if descriptor is None:continue
            key,node,budget=descriptor
            if key not in self.device:
                demand=self.duration_provider(node,key,budget)
                if type(demand) is not int or demand<1:raise ValueError('Positive integer actual demand required')
                self.device[key]=dict(demand=demand,served=0,budget=budget)
                self.feedback_log.append(dict(time=event.time,event='PHASE_START',key=key,budget=budget))
            self.device[key]['served']+=1;running[key]=descriptor
        self.previous_running=running
        return event
