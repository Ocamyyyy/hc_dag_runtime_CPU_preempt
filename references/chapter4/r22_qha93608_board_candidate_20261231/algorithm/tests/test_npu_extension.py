"""Fixed-duration synthetic validation; powers below are test fixtures, not measurements."""
from dataclasses import asdict
import random

import pytest

from src.model import Node, NodeType, Task, Criticality
from src.platform import Platform, Resource, ResourceType
from src.hard_rta import analyze_hard_task_set
from src.static_mapping_adapter import NodeExecutionCapabilities, ExecutionParameters, analyze_static_mapping
from experiments.budgeted_long_term_energy.evaluator import BudgetedEvaluator
from experiments.hard_only_multi_job_trace.energy_model import PowerConfiguration, InitialRPState, FPGAProfile
from experiments.joint_energy_mapping_optimization.optimizer import evaluate_candidate
from experiments.joint_energy_mapping_optimization.qha_fixed_mapping import FixedMappingEncoding, search_fixed_mapping


def platform():
    return Platform({i: Resource(i, ResourceType.CPU) for i in (0, 1)},
                    {i: Resource(i, ResourceType.FPGA_RP) for i in (10, 11)},
                    Resource(99, ResourceType.REC), npus={20: Resource(20, ResourceType.NPU)})


def task(tid, specs, edges=(), phase=0, period=100):
    nodes = {i: Node(tid, i, kind, duration, mapped_resource=resource)
             for i, (kind, resource, duration) in enumerate(specs)}
    for left, right in edges:
        nodes[left].successors.add(right); nodes[right].predecessors.add(left)
    out = Task(task_id=tid, criticality=Criticality.HARD, period=period, deadline=period,
               phase=phase, priority=tid, nodes=nodes)
    out.build_static_analysis()
    return out


def power(tasks):
    return PowerConfiguration(
        {f'{t.task_id}:{n}': 10.0 for t in tasks for n in t.nodes},
        {f'{t.task_id}:{n}': FPGAProfile(3.0, 4.0) for t in tasks for n in t.nodes},
        {10: InitialRPState(None, 2.0), 11: InitialRPState(None, 2.0)}, 2.0,
        npu_dynamic_power_mw={f'{t.task_id}:{n}': 7.0 for t in tasks for n in t.nodes})


def test_npu_blocking_instance_dedup_and_conditional_chain():
    chain = task(0, [(NodeType.NPU, 20, 2)] * 2, [(0, 1)])
    low = task(1, [(NodeType.NPU, 20, 5)])
    result = analyze_hard_task_set([chain, low])
    assert result.task_results[0].path_results[0].lp_npu_blocking == 5
    fork = task(0, [(NodeType.NPU, 20, 2), (NodeType.CPU, 0, 15),
                    (NodeType.NPU, 20, 2)], [(0, 2), (1, 2)])
    result = analyze_hard_task_set([fork, low])
    assert all(p.lp_npu_blocking >= 5 for p in result.task_results[0].path_results.values())


def test_high_priority_npu_work_is_ordinary_interference():
    high = task(0, [(NodeType.NPU, 20, 3)])
    low = task(1, [(NodeType.NPU, 20, 2)])
    result = analyze_hard_task_set([high, low])
    path = result.task_results[1].path_results[0]
    assert path.hp_interference >= 3
    assert path.lp_npu_blocking == path.hp_rec_blocking == path.lp_blocking == 0


def test_explicit_timing_and_status_contracts():
    from experiments.real_heterogeneous.algorithm import TimingContract, conservative_ticks, evaluate_mapping
    from experiments.real_heterogeneous.run_synthetic import synthetic_case
    assert conservative_ticks('1000.0001', 1000) == 2
    assert conservative_ticks('1', 1000) == 1
    assert not TimingContract(10, 10, 3, 4, 2).fixed_activity_bounds_applicable()
    tasks, plat, caps, powers = synthetic_case(70001)
    mapping = {(t.task_id, nid): n.mapped_resource for t in tasks for nid,n in t.nodes.items()}
    rejected = evaluate_mapping('x',mapping,tasks,plat,caps,powers,deployment_check=lambda _:False)
    assert rejected.status == 'DEPLOYMENT_INFEASIBLE'
    timing = {(t.task_id,nid):TimingContract(n.execution_time,n.execution_time,None,
                                           n.reconfiguration_time,None)
              for t in tasks for nid,n in t.nodes.items()}
    pending = evaluate_mapping('x',mapping,tasks,plat,caps,powers,timing_contracts=timing)
    assert pending.rta_schedulable and pending.status == 'ENERGY_PENDING' and pending.bounds is None
    before = [t.nodes[0].execution_time for t in tasks]
    calls = []
    def build(prepared, decoded, capabilities):
        calls.append(decoded)
        return prepared, capabilities
    evaluate_mapping('a',mapping,tasks,plat,caps,powers,parameter_builder=build)
    evaluate_mapping('b',mapping,tasks,plat,caps,powers,parameter_builder=build)
    assert len(calls) == 2
    assert before == [t.nodes[0].execution_time for t in tasks]


def test_resource_collision_and_rp_whitelist_are_rejected():
    from src.static_mapping_adapter import StaticMappingValidationError
    t = task(0, [(NodeType.NPU,20,2)])
    cap = {(0,0):NodeExecutionCapabilities(frozenset((NodeType.NPU,)),
             {NodeType.NPU:ExecutionParameters(2)}, allowed_resources=frozenset((20,)))}
    p = platform(); p.npus[0] = Resource(0,ResourceType.NPU)
    with pytest.raises(ValueError,match='disjoint'):
        analyze_static_mapping([t],p,{(0,0):20},cap)
    p = platform(); cap[(0,0)] = NodeExecutionCapabilities(frozenset((NodeType.NPU,)),
             {NodeType.NPU:ExecutionParameters(2)}, allowed_resources=frozenset())
    with pytest.raises(StaticMappingValidationError,match='incompatible'):
        analyze_static_mapping([t],p,{(0,0):20},cap)


def test_npu_is_nonpreemptive_no_rec_and_exact_resume(tmp_path):
    high = task(0, [(NodeType.NPU, 20, 2)], phase=1)
    low = task(1, [(NodeType.NPU, 20, 5)])
    tasks = [high, low]; p = power(tasks)
    ev = BudgetedEvaluator.create(tasks, platform(), p)
    ev.run(2)
    path = tmp_path / 'state.pkl'; ev.save(path)
    resumed = BudgetedEvaluator.load(path)
    result = resumed.run(200)
    assert result.status.value == 'EXACT'
    assert result.long_run_average_mw == pytest.approx(4 + 7 * 7 / 100)
    assert result.cycle_energy_uj.fpga_reconfiguration_uj == 0
    assert resumed.schedule.get_node_entry(1, 1, 0).npu_interval.end == 5
    assert resumed.schedule.get_node_entry(0, 1, 0).npu_interval.start == 5
    continuous = BudgetedEvaluator.create(tasks, platform(), p)
    continuous.run(resumed.processed_boundaries)
    assert continuous.states == resumed.states
    assert asdict(continuous.totals) == asdict(resumed.totals)


@pytest.mark.parametrize('seed', [23, 24, 25])
def test_seeded_mixed_dag_rta_bounds_exact_search(seed):
    rng = random.Random(seed)
    tasks = [task(i, [(NodeType.CPU, i, rng.randint(1, 3)),
                      (NodeType.NPU, 20, rng.randint(1, 3)),
                      (NodeType.FPGA, 10+i, rng.randint(1, 3))], [(0, 1), (1, 2)])
             for i in range(2)]
    caps = {}
    for t in tasks:
        for nid, node in t.nodes.items():
            if node.node_type is NodeType.FPGA:
                node.reconfiguration_time = 1; node.bitstream = f'{t.task_id}:{nid}'
                params = {NodeType.CPU: ExecutionParameters(node.execution_time+2),
                          NodeType.FPGA: ExecutionParameters(node.execution_time, 1, node.bitstream)}
                allowed = frozenset((0, 1, 10+t.task_id))
            else:
                params = {node.node_type: ExecutionParameters(node.execution_time)}
                allowed = frozenset((20,)) if node.node_type is NodeType.NPU else frozenset((0, 1))
            caps[(t.task_id, nid)] = NodeExecutionCapabilities(frozenset(params), params, allowed_resources=allowed)
        t.build_static_analysis()
    mapping = {(t.task_id, nid): n.mapped_resource for t in tasks for nid, n in t.nodes.items()}
    p = power(tasks); plat = platform()
    record = evaluate_candidate('test', mapping, tasks, plat, caps, p)
    assert record.rta_schedulable
    exact = BudgetedEvaluator.create(record.mapped_tasks, plat, p).run(400)
    assert exact.status.value == 'EXACT'
    assert record.bounds.intersection.lower_mw-1e-7 <= exact.long_run_average_mw <= record.bounds.intersection.upper_mw+1e-7
    encoding = FixedMappingEncoding(tasks, plat, caps, p)
    assert encoding.domains[(0, 1)] == (20,)
    assert 11 not in encoding.domains[(0, 2)]
    result = search_fixed_mapping(tasks, plat, caps, p, initial_mappings=[mapping],
                population_size=4, iterations=2, max_unique_evaluations=6,
                max_candidate_requests=40, seed=seed, operator_names=('LLH1','LLH2','LLH4','LLH5'),
                operator_selection_mode='fixed', candidate_score=lambda r: r.bounds.intersection.upper_mw)
    assert result is not None
