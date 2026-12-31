from src.model import Node,NodeType,Task,Criticality
from src.hard_rta import analyze_hard_task_set
from src.runtime import HardSafetyValidationMode
from src.policy import SoftSchedulingPolicy
from tests.test_npu_extension import task,platform
from .feedback import FeedbackRuntime,PhaseAccounting


def half_demand(n,k,b):return max(1,b//2)


def simulator(hard,soft=(),provider=half_demand):
    for t in hard:
        for n in t.nodes.values():n.minimum_execution_time=0;n.minimum_reconfiguration_time=0
        t.build_static_analysis()
    result=analyze_hard_task_set(hard);assert result.schedulable
    s=FeedbackRuntime(hard,list(soft),platform(),result,policy=SoftSchedulingPolicy(1,1,.5,.5,.25,.25),
        hard_safety_validation_mode=HardSafetyValidationMode.THEORY_FAIL_FAST,duration_provider=provider)
    s.initialize();return s


def test_no_future_actual_in_prediction_and_successor_uses_completion():
    calls=[]
    def actual(n,k,b):calls.append((s.state.time,k));return 3 if n.node_id==0 else 2
    h=task(0,[(NodeType.CPU,0,10),(NodeType.NPU,20,8)],[(0,1)])
    s=simulator([h],provider=actual)
    assert not calls
    assert s.state.hard_schedule.get_job(0,1).node_schedules[1].npu_interval.start==10
    for _ in range(3):s.step()
    assert s.state.hard_schedule.get_job(0,1).node_schedules[1].npu_interval.start==10
    s.step()
    assert s.state.hard_schedule.get_job(0,1).node_schedules[1].npu_interval.start==3
    done=[]
    for _ in range(5):done.extend(s.step().hard_job_completion_events)
    assert done[0].completion_time==5
    assert all(row['time']>=3 for row in s.feedback_log if row['event']=='CREDIT')


def test_phase_accounting_is_idempotent_incremental_and_not_double_credited():
    a=PhaseAccounting();k=('node','phase')
    assert a.progress(k,7,5,7)==2
    assert a.progress(k,7,5,7)==0
    assert a.progress(k,9,5,9)==2
    assert a.finish(k,9,5,9)==0
    assert a.finish(k,9,5,10) is None


def test_fpga_and_soft_npu_complete_and_keep_commitments():
    h=task(0,[(NodeType.CPU,0,4),(NodeType.FPGA,10,8),(NodeType.NPU,20,4)],[(0,1),(1,2)],period=70)
    h.nodes[1].reconfiguration_time=6;h.nodes[1].bitstream='H'
    soft=Task(1,Criticality.SOFT,13,{0:Node(1,0,NodeType.NPU,4,mapped_resource=20)},max_active_jobs=3)
    s=simulator([h],[soft]);hard_done=[];soft_done=[]
    for _ in range(160):
        e=s.step();hard_done.extend(e.hard_job_completion_events);soft_done.extend(e.soft_job_completion_events)
    assert hard_done and soft_done and s.replans>0
    assert all(x.completion_time<=x.absolute_deadline for x in hard_done)
    assert s.state.unified_admission_ledger
    debits=sum(x['charge'] for x in s.state.unified_admission_ledger)
    assert debits>=0


def test_overrun_suspends_and_records_only_new_excess():
    h=task(0,[(NodeType.NPU,20,3)],period=40)
    s=simulator([h],provider=lambda n,k,b:5)
    for _ in range(4):s.step()
    assert s.suspended
    for _ in range(3):s.step()
    assert sum(x['amount'] for x in s.accounting.events if x['event']=='OVERRUN_DEBIT')==2
    assert len([x for x in s.accounting.events if x['event']=='PHASE_COMPLETE'])==1


def test_soft_fpga_early_completion_reuse_and_checkpoint_keep_future_debits():
    import pickle
    hard=task(0,[(NodeType.CPU,0,2),(NodeType.NPU,20,2)],[(0,1)],period=50)
    soft=Task(1,Criticality.SOFT,9,{0:Node(1,0,NodeType.FPGA,6,4,'S',11)},max_active_jobs=3)
    s=simulator([hard],[soft]);done=[];reuse=False
    for _ in range(80):
        e=s.step();done.extend(e.soft_job_completion_events)
        reuse|=e.submitted_fpga_batch is not None and not e.submitted_fpga_batch.requires_reconfiguration
    assert done and reuse
    restored=pickle.loads(pickle.dumps(s))
    assert restored.state.future_path_reservations==s.state.future_path_reservations
    for _ in range(10):
        a=s.step();b=restored.step()
        assert a.soft_job_completion_events==b.soft_job_completion_events
        assert a.hard_job_completion_events==b.hard_job_completion_events


def test_completion_boundary_can_preempt_lower_cpu_without_stale_execution():
    high=task(0,[(NodeType.CPU,0,2),(NodeType.NPU,20,10),(NodeType.CPU,0,4)],[(0,1),(1,2)],period=60)
    low=task(1,[(NodeType.CPU,0,30)],period=100)
    s=simulator([high,low]);done=[]
    for _ in range(150):done.extend(s.step().hard_job_completion_events)
    assert done and all(x.completion_time<=x.absolute_deadline for x in done)


def test_planned_preemption_is_not_mistaken_for_execution_overrun():
    high=task(0,[(NodeType.CPU,0,3)],phase=3,period=17)
    low=task(1,[(NodeType.CPU,0,35)],period=100)
    s=simulator([high,low]);done=[]
    for _ in range(220):done.extend(s.step().hard_job_completion_events)
    assert done and not s.had_timing_violation
    assert all(x.completion_time<=x.absolute_deadline for x in done)
