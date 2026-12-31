"""Versioned Chapter 3/4 waiting-window admission and future-job reservations.

Legacy experiments retain the previous protocol. This module is enabled by NPU
workloads or UnifiedRuntimeSimulator; it uses the production hard planner.
"""
from math import floor
from dataclasses import dataclass
from src.model import NodeType
from src.runtime_state import ExecutionRef
from src.soft_schedule import SoftFPGABatchCandidate


def union_length(intervals):
    end=None; total=0
    for left,right in sorted((a,b) for a,b in intervals if a<b):
        start=left if end is None else max(left,end)
        total+=max(0,right-start); end=right if end is None else max(end,right)
    return total


def waiting_windows(task,js,release,now):
    analysis=task.require_static_analysis(); finish={}; windows={}
    for nid in task.topological_order():
        node=task.nodes[nid]; entry=None if js is None else js.node_schedules.get(nid)
        if js is not None and js.job.node_instances[nid].completed:
            finish[nid]=now; continue
        interval=None
        if entry is not None:
            interval=entry.npu_interval if node.node_type is NodeType.NPU else entry.fpga_interval
        start=None if interval is None else (interval.start if node.node_type is NodeType.NPU else interval.config_start)
        end=None if interval is None else (interval.end if node.node_type is NodeType.NPU else interval.execution_end)
        if start is not None and start<=now<end:
            finish[nid]=end; continue
        if entry is not None and node.is_cpu() and entry.cpu_intervals and entry.cpu_intervals[0].start<now:
            remaining=sum(max(0,i.end-max(now,i.start)) for i in entry.cpu_intervals)
            # For variable CPU work, zero is a conservative residual lower bound.
            finish[nid]=now+(remaining if node.minimum_execution_time is None else 0)
            continue
        earliest=max(now,release,*(finish[p] for p in node.predecessors))
        if release>now:
            earliest=release+analysis.est[nid]
        latest=release+analysis.lst[nid]
        if earliest<=latest:
            windows[nid]=(earliest,latest+1)
        finish[nid]=earliest+node.minimum_occupancy_time()
    return windows


def job_paths(state,tasks,end):
    materialized={(js.job.task_id,js.job.release_time):js for js in state.hard_schedule.jobs.values()}
    for task in sorted(tasks.values(),key=lambda task:task.task_id):
        releases={release for tid,release in materialized if tid==task.task_id}
        first=max(0,floor((state.time-task.phase)/task.period))
        for h in range(first, max(first, floor((end-task.phase)/task.period))+1):
            release=task.phase+h*task.period
            if state.time<=release<=end:
                releases.add(release)
        for release in sorted(releases):
            js=materialized.get((task.task_id,release))
            if js is None and release<state.time:
                continue
            yield task,release,js,waiting_windows(task,js,release,state.time)


def charges(state,tasks,kind,resource,duration,rec=0):
    if getattr(state,'admission_guard',None) is not None and not state.admission_guard(kind,resource,duration,rec):
        if getattr(state,'admission_diagnostics',None) is not None:
            state.admission_diagnostics[(kind,resource)]='FEEDBACK_CERTIFICATE_OR_SAFETY_SUSPENSION'
        return None
    now=state.time; end=now+duration; result=[]
    for task,release,js,windows in job_paths(state,tasks,end):
        for pid,path in task.require_static_analysis().paths.items():
            intervals=[]; target_at_end=False
            for nid in path.nodes:
                node=task.nodes[nid]
                if nid not in windows:
                    continue
                left,right=windows[nid]
                if kind=='npu':
                    if node.node_type is not NodeType.NPU or node.mapped_resource!=resource:
                        continue
                    stop=end
                else:
                    if not node.is_fpga():
                        continue
                    stop=end if node.mapped_resource==resource else now+rec
                    target_at_end|=node.mapped_resource==resource and left<=end<right
                intervals.append((max(now,left),min(stop,right)))
            cost=union_length(intervals)
            if kind=='fpga' and target_at_end:
                # RP release can expose one extra lower-priority Rec carry-in.
                extra=0
                for other,orel,ojs,owindows in job_paths(state,tasks,end):
                    if other.task_id<=task.task_id:
                        continue
                    for onid,onode in other.nodes.items():
                        if not onode.is_fpga() or onode.mapped_resource==resource:
                            continue
                        window=other.require_static_analysis().node_windows[onid]
                        if orel+window.est<=end<=orel+window.lst+onode.reconfiguration_time:
                            extra=max(extra,onode.reconfiguration_time)
                cost+=extra
            if cost:
                key=(task.task_id,release,pid)
                slack=(js.job.path_slack[pid] if js is not None else
                       state.base_path_slacks[task.task_id][pid]-state.future_path_reservations.get(key,0.))
                if cost>slack+1e-9:
                    if getattr(state,'admission_diagnostics',None) is not None:
                        state.admission_diagnostics[(kind,resource)]='PATH_SLACK_EXHAUSTED'
                    return None
                result.append((key,cost,js))
    return result


def deduct(state,items,kind):
    for key,cost,js in items:
        if js is None:
            state.future_path_reservations[key]=state.future_path_reservations.get(key,0.)+cost
        else:
            js.job.path_slack[key[2]]-=cost
        state.unified_admission_ledger.append({'time':state.time,'kind':kind,
            'task_id':key[0],'release':key[1],'path_id':key[2],'charge':cost,'future':js is None})


def replan(state,tasks,platform,*,boundary_started=True):
    if getattr(state,'planning_task_provider',None) is not None:
        tasks=state.planning_task_provider()
    from src import runtime as rt
    from src.hard_schedule import (StaticHardScheduleTemporaryState,StaticHardScheduleAuxiliaryState,
                                  HardScheduleEventKind,generate_static_hard_schedule)
    temp=StaticHardScheduleTemporaryState([],{r:[] for r in platform.all_resource_ids()},
                                         {r:None for r in platform.all_resource_ids()},None)
    aux=StaticHardScheduleAuxiliaryState(state.time,{})
    fixed=set(); existing=list(state.hard_schedule.jobs.values()); unreleased=set()
    for js in existing:
        job=js.job; key=(job.task_id,job.job_id)
        aux.remaining_pred_count[key]=dict(job.remaining_pred_count)
        if job.release_time>state.time:
            unreleased.add(key)
            rt._push_event(temporary_state=temp,auxiliary_state=aux,time=job.release_time,
                           kind=HardScheduleEventKind.JOB_ARRIVAL,task_id=job.task_id,job_id=job.job_id)
    rt._restore_active_soft_batches_to_temporary_state(runtime_state=state,temporary_state=temp,
             auxiliary_state=aux,fixed_resource_ids=fixed,replan_time=state.time)
    args=dict(existing_job_schedules=existing,hard_task_by_id=tasks,temporary_state=temp,
              auxiliary_state=aux,fixed_resource_ids=fixed,unreleased_job_keys=unreleased,replan_time=state.time)
    if boundary_started:
        rt._extract_existing_cpu_future_workload_for_soft_batch_replan(**args)
        rt._extract_existing_fpga_future_workload_for_soft_batch_replan(**args)
    else:
        rt._extract_existing_cpu_future_workload(**args,new_job_schedules=[])
        rt._extract_existing_fpga_future_workload(**args)
        # A causal completion can leave ready nodes with no pending event.
        # A node-less availability boundary only triggers dispatch; it does
        # not release an occupied Rec (the formal handler leaves it intact).
        rt._push_event(temporary_state=temp,auxiliary_state=aux,time=state.time,
                       kind=HardScheduleEventKind.REC_AVAILABLE)
    generate_static_hard_schedule(tasks,temp,aux,state.hard_schedule,start_time=state.time,validation_mode='remaining')
    if not boundary_started:
        for js in state.hard_schedule.jobs.values():
            for nid,entry in js.node_schedules.items():
                if tasks[js.job.task_id].nodes[nid].is_cpu():
                    # A CPU preemption generated at this already-consumed
                    # end boundary leaves a closed prefix in the planner.
                    # Runtime schedules keep remaining intervals only.
                    entry.cpu_intervals=[i for i in entry.cpu_intervals if i.end>state.time]
        # Dispatch may have preempted a previously fixed CPU at this very
        # boundary. Synchronize from the newly generated formal plan; keep
        # nonpreemptive RP/NPU restoration on the original path below.
        for cpu in platform.cpus:
            owner=None
            for js in state.hard_schedule.jobs.values():
                for nid,entry in js.node_schedules.items():
                    node=tasks[js.job.task_id].nodes[nid]
                    if node.is_cpu() and node.mapped_resource==cpu and any(i.start<=state.time<i.end for i in entry.cpu_intervals):
                        owner=ExecutionRef.hard_node(js.job.task_id,js.job.job_id,nid)
            old=state.resource_executions.get(cpu)
            if owner is not None:
                from src.soft_schedule import SoftCPUReadyEntry
                if isinstance(old,SoftCPUReadyEntry):state.enqueue_soft_cpu_node(old)
                state.resource_executions[cpu]=owner
            elif isinstance(old,ExecutionRef):state.resource_executions[cpu]=None
            fixed.add(cpu)
    rt._restore_runtime_execution_after_immediate_renew(runtime_state=state,hard_task_by_id=tasks,fixed_resource_ids=fixed)
    for js in existing:
        for nid,entry in js.node_schedules.items():
            node=tasks[js.job.task_id].nodes[nid]
            end=(entry.npu_interval.end if node.node_type is NodeType.NPU else
                 entry.fpga_interval.execution_end if node.is_fpga() else entry.cpu_intervals[-1].end)
            if end>js.job.absolute_deadline:
                raise RuntimeError('Unified admission prediction exceeded Hard deadline')


def select_and_commit(state,hard_tasks,soft_tasks,platform,policy):
    from src import runtime as rt
    from src.admission import generate_soft_cpu_action_candidates
    from src.policy import select_soft_schedule_actions
    hard=hard_tasks if isinstance(hard_tasks,dict) else {t.task_id:t for t in hard_tasks}
    soft=soft_tasks if isinstance(soft_tasks,dict) else {t.task_id:t for t in soft_tasks}
    candidates=[]
    for (tid,nid),queue in sorted(state.soft_fpga_ready_queues.items()):
        if not queue:
            continue
        node=soft[tid].nodes[nid]; rid=node.mapped_resource
        requires=state.rp_state[rid]!=node.bitstream
        if not state.is_resource_idle(rid) or (requires and not state.is_rec_idle()):
            continue
        rec=node.reconfiguration_time if requires else 0
        for size in range(1,len(queue)+1):
            candidate=SoftFPGABatchCandidate(tid,nid,rid,requires,tuple(list(queue)[:size]))
            if charges(state,hard,'fpga',rid,rec+size*node.execution_time,rec) is not None:
                candidates.append(candidate)
    cpu=generate_soft_cpu_action_candidates(runtime_state=state,soft_tasks=soft,platform=platform)
    decision=select_soft_schedule_actions(runtime_state=state,soft_tasks=soft,cpu_candidates=cpu,
                                          fpga_candidates=candidates,policy=policy)
    rt._apply_selected_soft_cpu_actions(runtime_state=state,selected_actions=decision.cpu_actions)
    batch=None
    if decision.fpga_batch is not None:
        candidate=decision.fpga_batch; node=soft[candidate.task_id].nodes[candidate.node_id]
        rec=node.reconfiguration_time if candidate.requires_reconfiguration else 0
        items=charges(state,hard,'fpga',candidate.target_rp_id,rec+candidate.batch_size*node.execution_time,rec)
        if items is None:
            raise RuntimeError('FPGA candidate became invalid before commit')
        deduct(state,items,'fpga')
        batch=rt._commit_soft_fpga_batch_and_replan_hard_schedule(runtime_state=state,candidate=candidate,
              hard_task_by_id=hard,soft_task_by_id=soft,platform=platform,replan_hard_schedule=False)
        replan(state,hard,platform)
    # Recompute candidates against all FPGA charges and updated predictions.
    safe=[]
    for (tid,nid),queue in sorted(state.soft_npu_ready_queues.items()):
        if not queue:
            continue
        node=soft[tid].nodes[nid]; rid=node.mapped_resource
        if not state.is_resource_idle(rid):
            continue
        items=charges(state,hard,'npu',rid,node.execution_time)
        if items is not None:
            safe.append((tid,nid,queue[0],node,items,len(queue)))
    if safe:
        max_queue=max(row[5] for row in safe); max_cost=max(row[3].execution_time for row in safe)
        from src.policy import _job_aoi_gain
        gains=[_job_aoi_gain(active_job=state.get_active_soft_job(row[0],row[2].job_id),
                 completes_job=state.get_active_soft_job(row[0],row[2].job_id).completed_node_count+1==len(soft[row[0]].nodes),
                 latest_valid_release_time=state.latest_valid_release_times[row[0]]) for row in safe]
        max_gain=max(gains)
        def score(index):
            tid,nid,ref,node,items,queue=safe[index]
            value=(policy.weight_aoi*(gains[index]/max_gain if max_gain else 0)
                   +policy.weight_progress*node.occupancy_time()/soft[tid].total_work()
                   +policy.weight_queue*queue/max_queue-policy.weight_occupancy*node.execution_time/max_cost)
            return (-value,tid,ref.job_id,nid)
        tid,nid,ref,node,items,queue=safe[min(range(len(safe)),key=score)]
        deduct(state,items,'npu')
        state.soft_npu_ready_queues[(tid,nid)].popleft()
        state.active_soft_npu[node.mapped_resource]=(ref,state.time+node.execution_time)
        state.resource_executions[node.mapped_resource]=ExecutionRef.soft_node(tid,ref.job_id,nid)
        state.npu_action_history.append({'time':state.time,'end':state.time+node.execution_time,
            'task_id':tid,'job_id':ref.job_id,'node_id':nid,'resource_id':node.mapped_resource})
        replan(state,hard,platform)
    return rt.SoftScheduleCommitResult(decision=decision,submitted_batch=batch)
