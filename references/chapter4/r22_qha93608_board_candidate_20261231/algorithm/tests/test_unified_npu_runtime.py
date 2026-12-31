from collections import deque
from src.model import Node,NodeType,Task,Criticality
from src.hard_rta import analyze_hard_task_set
from src.runtime import HardSafetyValidationMode
from src.unified_runtime import UnifiedRuntimeSimulator
from src.policy import SoftSchedulingPolicy
from src.unified_admission import union_length,charges
from tests.test_npu_extension import task,platform


def test_soft_npu_completes_and_hard_deadlines_remain_safe():
    hard=[task(0,[(NodeType.CPU,0,2),(NodeType.NPU,20,2)],[(0,1)],period=20)]
    soft=Task(task_id=1,criticality=Criticality.SOFT,period=7,deadline=None,phase=0,
              max_active_jobs=3,nodes={0:Node(1,0,NodeType.NPU,3,mapped_resource=20)})
    sim=UnifiedRuntimeSimulator(hard,[soft],platform(),analyze_hard_task_set(hard),
             policy=SoftSchedulingPolicy(1,1,.5,.5,.25,.25),
             hard_safety_validation_mode=HardSafetyValidationMode.THEORY_FAIL_FAST)
    sim.initialize(); completions=[]; hard_done=[]
    for _ in range(80):
        event=sim.step(); completions.extend(event.soft_job_completion_events)
        hard_done.extend(event.hard_job_completion_events)
    assert completions and hard_done
    assert all(event.completion_time<=event.absolute_deadline for event in hard_done)
    assert sim.state.rec_execution is None
    assert any(row['kind']=='npu' for row in sim.state.unified_admission_ledger)


def test_union_count_and_future_reservation_not_reused():
    assert union_length([(0,4),(2,6),(6,8)])==8
    hard=[task(0,[(NodeType.NPU,20,2)],phase=5,period=20)]
    sim=UnifiedRuntimeSimulator(hard,[],platform(),analyze_hard_task_set(hard))
    sim.initialize()
    sim.state.time=5
    sim.state.base_path_slacks[0][0]=6
    first=charges(sim.state,{0:hard[0]},'npu',20,24)
    assert first is not None
    from src.unified_admission import deduct
    deduct(sim.state,first,'npu')
    assert sim.state.future_path_reservations
    second=charges(sim.state,{0:hard[0]},'npu',20,24)
    assert second is None
    reserved=sim.state.future_path_reservations[(0,25,0)]
    for _ in range(3): sim.step()
    renewed=sim.state.hard_schedule.get_job(0,2).job
    assert renewed.release_time==25
    assert renewed.path_slack[0]==sim.hard_rta_result.task_results[0].delta_base[0]-reserved
    assert (0,25,0) not in sim.state.future_path_reservations


def test_fpga_then_npu_cannot_spend_same_budget():
    hard=task(0,[(NodeType.CPU,0,2),(NodeType.FPGA,10,3),(NodeType.NPU,20,2)],[(0,1),(1,2)],period=30)
    hard.deadline=15; hard.nodes[1].reconfiguration_time=2; hard.nodes[1].bitstream='hard'
    hard.build_static_analysis()
    nodes={0:Node(1,0,NodeType.FPGA,4,1,'soft',10),
           1:Node(1,1,NodeType.NPU,8,mapped_resource=20)}
    soft=Task(task_id=1,criticality=Criticality.SOFT,period=40,deadline=None,phase=0,
              max_active_jobs=2,nodes=nodes)
    sim=UnifiedRuntimeSimulator([hard],[soft],platform(),analyze_hard_task_set([hard]),
            policy=SoftSchedulingPolicy(1,1,.5,.5,.25,.25),
            hard_safety_validation_mode=HardSafetyValidationMode.THEORY_FAIL_FAST)
    sim.initialize()
    sim.state.hard_schedule.get_job(0,1).job.path_slack[0]=3
    sim.step()
    assert sim.state.soft_fpga_schedule
    assert not sim.state.active_soft_npu
    assert sim.state.hard_schedule.get_job(0,1).job.path_slack[0]==0
    for _ in range(50): sim.step()
