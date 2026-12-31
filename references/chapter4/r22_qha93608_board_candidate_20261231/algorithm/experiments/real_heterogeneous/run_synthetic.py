"""Explicit, bounded random smoke and user-run search entry."""
import argparse
import csv
from dataclasses import asdict
import json
from pathlib import Path

from scripts.inspection_utils import build_demo_platform
from src.model import NodeType
from src.platform import Resource, ResourceType
from src.workload import HardTaskSetConfig, generate_random_hard_task_set
from src.static_mapping_adapter import NodeExecutionCapabilities, ExecutionParameters
from experiments.hard_only_multi_job_trace.energy_model import PowerConfiguration, InitialRPState, FPGAProfile
from experiments.joint_energy_mapping_optimization.qha_fixed_mapping import search_fixed_mapping
from .algorithm import evaluate_mapping, exact_check, runtime_handoff


def synthetic_case(seed):
    platform = build_demo_platform(2, 2)
    platform.npus[200] = Resource(200, ResourceType.NPU)
    cfg = HardTaskSetConfig(task_count=2, node_count_range=(3, 5), period_range=(80, 80),
                           deadline_ratio_range=(1, 1), node_load_ratio_range=(.04, .07),
                           fpga_node_ratio=.5, reconfiguration_ratio_range=(.2,.4),
                           edge_probability=.3, seed=seed)
    tasks = generate_random_hard_task_set(cfg, platform).hard_tasks()
    caps = {}; cpu = {}; npu = {}; profiles = {}
    for task in tasks:
        # Preserve the formal random DAG; dedicate its sink to the static NPU.
        sink = min(task.sink_node_ids())
        for nid, node in task.nodes.items():
            key = f'{task.task_id}:{nid}'
            if nid == sink:
                node.node_type = NodeType.NPU; node.reconfiguration_time = 0
                node.bitstream = None; node.mapped_resource = 200
                params = {NodeType.NPU: ExecutionParameters(node.execution_time)}
                allowed = frozenset((200,))
            else:
                params = {NodeType.CPU: ExecutionParameters(node.execution_time+1),
                          NodeType.FPGA: ExecutionParameters(node.execution_time, 1, key)}
                allowed = frozenset((*platform.cpu_ids(), platform.rp_ids()[task.task_id % 2]))
                if node.node_type is NodeType.FPGA:
                    node.reconfiguration_time = 1; node.bitstream = key
                    node.mapped_resource = platform.rp_ids()[task.task_id % 2]
                else:
                    node.execution_time += 1
            caps[(task.task_id,nid)] = NodeExecutionCapabilities(frozenset(params), params,
                                                                  allowed_resources=allowed)
            # Test-only dimensional fixtures, never represented as measured powers.
            cpu[key] = 10.; npu[key] = 7.; profiles[key] = FPGAProfile(3.+task.task_id, 4.)
        task.build_static_analysis()
    power = PowerConfiguration(cpu, profiles,
             {rp:InitialRPState(None,2.) for rp in platform.rp_ids()},2.,npu_dynamic_power_mw=npu)
    return tasks, platform, caps, power


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--seed', type=int, default=70001)
    parser.add_argument('--dry-run', action='store_true')
    parser.add_argument('--candidates', type=int, default=6)
    parser.add_argument('--exact-boundaries', type=int, default=300)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    tasks, platform, caps, power = synthetic_case(args.seed)
    print(f'Seed {args.seed} | tasks {len(tasks)} | nodes {sum(len(t.nodes) for t in tasks)} | unique budget {args.candidates}', flush=True)
    if args.dry_run:
        return
    args.output.mkdir(parents=True, exist_ok=False)
    mapping = {(t.task_id,nid):n.mapped_resource for t in tasks for nid,n in t.nodes.items()}
    result = search_fixed_mapping(tasks, platform, caps, power,
        initial_mappings=[mapping], seed=args.seed, population_size=16, iterations=12,
        phase_iterations=1, elitism_ratio=.125, max_unique_evaluations=args.candidates,
        max_candidate_requests=args.candidates*100,
        operator_names=('LLH1','LLH2','LLH4','LLH5'), operator_selection_mode='fixed',
        candidate_evaluator=evaluate_mapping,
        candidate_score=lambda row: float('inf') if row.bounds is None else row.bounds.intersection.upper_mw,
        progress_callback=lambda s: print(
            f'Generation {s.generation+1} | Unique {s.cumulative_unique_candidates}/{args.candidates} '
            f'| RTA {s.cumulative_rta_feasible_candidates} | Best upper {s.historical_best_score}', flush=True))
    records = [r for r in result.records if r.bounds is not None and r.rta_result.schedulable]
    payload = {'synthetic_test_only': True, 'seed':args.seed,
               'candidates':[row.payload() for row in result.records],
               'generations':[asdict(row) for row in result.generation_statistics]}
    with (args.output/'candidates.csv').open('w',encoding='utf-8-sig',newline='') as stream:
        fields = ('candidate','status','rta_schedulable','lower_mw','upper_mw')
        writer = csv.DictWriter(stream,fieldnames=fields); writer.writeheader()
        for row in result.records:
            writer.writerow({'candidate':row.candidate,'status':row.status,
                'rta_schedulable':row.rta_schedulable,
                'lower_mw':None if row.bounds is None else row.bounds.intersection.lower_mw,
                'upper_mw':None if row.bounds is None else row.bounds.intersection.upper_mw})
    if records:
        best = min(records,key=lambda row:row.bounds.intersection.upper_mw)
        evaluator, exact = exact_check(best,platform,power,args.exact_boundaries)
        evaluator.save(args.output/'checkpoint.pkl')
        payload['cycle_evaluation'] = asdict(exact)
        (args.output/'runtime_handoff.json').write_text(json.dumps(runtime_handoff(
            best,platform,power,tick_ns=1_000_000,parameter_version='synthetic-v1',capabilities=caps,
            assumptions=['fixed deterministic duration','synthetic power fixtures','shared transfer waits excluded']),
            indent=2,default=str),encoding='utf-8')
    (args.output/'summary.json').write_text(json.dumps(payload,indent=2,default=str),encoding='utf-8')


if __name__ == '__main__':
    main()
