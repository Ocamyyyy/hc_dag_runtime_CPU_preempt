from dataclasses import replace
import pytest
from tests.test_npu_extension import task,platform,power
from src.model import NodeType
from experiments.real_heterogeneous.activity_energy import Activity,ActivityEvaluator,calculate_activity_bounds
from src.hard_rta import analyze_hard_task_set
from experiments.rta_residency_certificates.certificates import integer_response_bounds


def test_prepare_ramp_restore_and_activity_exact_bounds():
    tasks=[task(0,[(NodeType.FPGA,10,10)]),task(1,[(NodeType.FPGA,10,8)],phase=30)]
    for t in tasks:
        t.nodes[0].reconfiguration_time=6
        t.nodes[0].bitstream=f'{t.task_id}:0'; t.build_static_analysis()
    p=power(tasks)
    p=replace(p,fpga_profiles={'0:0':replace(p.fpga_profiles['0:0'],idle_power_mw=3),
                              '1:0':replace(p.fpga_profiles['1:0'],idle_power_mw=9)})
    a={'0:0':Activity(10,((2,5),),2,3,1),'1:0':Activity(8,((1,3),),1,2,3)}
    rta=analyze_hard_task_set(tasks); assert rta.schedulable
    bound=calculate_activity_bounds(tasks,p,a,integer_response_bounds(rta))
    evaluator=ActivityEvaluator.create_activity(tasks,platform(),p,a)
    result=evaluator.run(200)
    assert result.status.value=='EXACT'
    assert result.cycle_energy_uj.fpga_dynamic_increment_uj==pytest.approx(20)
    assert bound.intersection.lower_mw-1e-7<=result.long_run_average_mw<=bound.intersection.upper_mw+1e-7
    # Refine every boundary into 1-tick integration segments without changing schedule.
    fragmented=ActivityEvaluator.create_activity(tasks,platform(),p,a)
    original=fragmented._integrate
    def integrate(now):
        start=fragmented.previous_time
        for end in range(start+1,now+1):
            original(end); fragmented.previous_time=end
    fragmented._integrate=integrate
    other=fragmented.run(result.processed_boundaries)
    assert other.cycle_energy_uj==result.cycle_energy_uj


def test_variable_windows_use_minima_not_upper_work():
    t=task(0,[(NodeType.CPU,0,10),(NodeType.NPU,20,8)],[(0,1)])
    t.nodes[0].minimum_execution_time=1
    t.nodes[1].minimum_execution_time=2
    a=t.build_static_analysis()
    assert a.est[1]==1
    assert a.lst[0]==97
    assert t.path_length((0,1))==18


def test_cpu_activity_coordinates_survive_preemption():
    tasks=[task(0,[(NodeType.CPU,0,2)],phase=2,period=10),
           task(1,[(NodeType.CPU,0,8)],period=20)]
    activities={'0:0':Activity(2,((1,2),)),'1:0':Activity(8,((3,6),))}
    result=ActivityEvaluator.create_activity(tasks,platform(),power(tasks),activities).run(100)
    assert result.status.value=='EXACT'
    assert result.long_run_average_mw==pytest.approx(6.5)


def test_bounded_npu_response_contains_small_exhaustive_duration_scenarios():
    from copy import deepcopy
    upper=[task(0,[(NodeType.CPU,0,3),(NodeType.NPU,20,3)],[(0,1)],phase=1),
           task(1,[(NodeType.NPU,20,3)])]
    for t in upper:
        for node in t.nodes.values():node.minimum_execution_time=1
        t.build_static_analysis()
    bound=analyze_hard_task_set(upper)
    assert bound.schedulable
    from itertools import product
    from experiments.budgeted_long_term_energy.evaluator import BudgetedEvaluator
    for cpu,high,low in product((1,3),repeat=3):
        actual=deepcopy(upper)
        actual[0].nodes[0].execution_time=cpu;actual[0].nodes[1].execution_time=high
        actual[1].nodes[0].execution_time=low
        ev=BudgetedEvaluator.create(actual,platform(),power(actual));ev.run(40)
        for js in ev.schedule.jobs.values():
            ends=[entry.npu_interval.end if entry.npu_interval else entry.cpu_intervals[-1].end
                  for entry in js.node_schedules.values() if entry.npu_interval or entry.cpu_intervals]
            if len(ends)==len(js.node_schedules):
                assert max(ends)-js.job.release_time<=bound.task_results[js.job.task_id].worst_response_time
