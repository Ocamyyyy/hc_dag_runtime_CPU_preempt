"""Portable frozen-model loader; no Backend callbacks or search algorithms."""
import argparse
import json
from pathlib import Path
import sys


def load_bundle(root):
    root=Path(root).resolve()
    import runpy
    runpy.run_path(str(root/'scripts/verify_bundle.py'))['verify'](root)
    sys.path.insert(0,str(root/'runtime_code'))
    from src.model import Task,Node,NodeType,Criticality
    from src.platform import Platform,Resource,ResourceType
    from src.hard_rta import HardRTAResult,TaskRTAResult,PathAnalysisResult
    data=json.loads((root/'runtime_interface.json').read_text(encoding='utf-8'))
    scenario=json.loads((root/'frozen_scenario.json').read_text(encoding='utf-8'))
    if scenario['analysis_mode']!='FIXED_DETERMINISTIC_ENGINEERING_BUDGET':
        raise ValueError('This release does not certify variable real execution timing')
    nodes_by_task={};tasks=[]
    for raw in data['hard_tasks']:
        tid=raw['id'];nodes={}
        for n in raw['nodes']:
            nodes[n['id']]=Node(tid,n['id'],NodeType(n['type']),n['e'],n['r'],n['bit'],n['map'],
                minimum_execution_time=n['minimum_e'],minimum_reconfiguration_time=n['minimum_r'])
        nodes_by_task[tid]=nodes
        for n in raw['nodes']:
            nodes[n['id']].predecessors=set(n['pred'])
            for pred in n['pred']:nodes[pred].successors.add(n['id'])
        t=Task(task_id=tid,criticality=Criticality.HARD,period=raw['T'],deadline=raw['D'],phase=raw['O'],
            priority=raw['priority'],nodes=nodes)
        t.build_static_analysis();tasks.append(t)
    instances={t['task_id']:t for t in scenario['task_instances']}
    for raw in data['soft_tasks']:
        tid=raw['task_id'];nodes={}
        for n in raw['nodes']:
            nid=n['node_id'];nodes[nid]=Node(tid,nid,NodeType(n['type']),n['execution_ticks'],
                n['reconfiguration_ticks'],n['bitstream'],n['resource'])
        for n in raw['nodes']:
            nodes[n['node_id']].predecessors=set(n['predecessors'])
            for pred in n['predecessors']:nodes[pred].successors.add(n['node_id'])
        tasks.append(Task(task_id=tid,criticality=Criticality.SOFT,period=raw['period_ticks'],
            deadline=None,phase=raw['offset_ticks'],priority=None,
            max_active_jobs=instances[tid]['max_active_jobs'],nodes=nodes))
    r=data['resources']
    platform=Platform({i:Resource(i,ResourceType.CPU) for i in r['cpu']},
        {i:Resource(i,ResourceType.FPGA_RP) for i in r['rp']},Resource(r['rec'],ResourceType.REC),
        {int(k):v for k,v in data['initial_rp_state'].items()},
        {i:Resource(i,ResourceType.NPU) for i in r['npu']})
    platform.validate_resources()
    raw=json.loads((root/'parameters/hard_rta_full.json').read_text(encoding='utf-8'))
    analyzed={}
    for tid,t in raw['task_results'].items():
        paths={}
        for pid,p in t['path_results'].items():
            p=dict(p);p['path']=tuple(p['path']);paths[int(pid)]=PathAnalysisResult(**p)
        analyzed[int(tid)]=TaskRTAResult(int(tid),t['deadline'],paths,t['worst_response_time'],t['schedulable'],
            {int(k):v for k,v in t['delta_base'].items()})
    result=HardRTAResult(analyzed,raw['schedulable'])
    return tasks,platform,result,scenario


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--package',type=Path,default=Path(__file__).resolve().parents[1])
    p.add_argument('--steps',type=int,default=0)
    p.add_argument('--check-rta',action='store_true')
    a=p.parse_args()
    if not 0<=a.steps<=1000:raise ValueError('This entry is only a small integration check (0..1000 ticks)')
    tasks,platform,rta,scenario=load_bundle(a.package)
    from src.policy import SoftSchedulingPolicy
    from src.unified_runtime import UnifiedRuntimeSimulator
    from src.runtime import HardSafetyValidationMode
    hard=[t for t in tasks if t.is_hard()];soft=[t for t in tasks if t.is_soft()]
    if a.check_rta:
        from src.hard_rta import analyze_hard_task_set
        actual=analyze_hard_task_set(hard)
        if not actual.schedulable:raise ValueError('Frozen mapping did not pass current RTA')
        for tid,value in actual.task_results.items():
            if abs(value.worst_response_time-rta.task_results[tid].worst_response_time)>1e-8:
                raise ValueError('RTA differs from frozen reference')
            frozen=rta.task_results[tid]
            if set(value.path_results)!=set(frozen.path_results):raise ValueError('Path IDs differ')
            for pid,path in value.path_results.items():
                old=frozen.path_results[pid]
                if path.path!=old.path or abs(path.response_time-old.response_time)>1e-8 or abs(path.slack-old.slack)>1e-8:
                    raise ValueError('Path response/slack differs from frozen reference')
    simulator=UnifiedRuntimeSimulator(hard,soft,platform,rta,
        policy=SoftSchedulingPolicy(**scenario['soft_policy']),
        hard_safety_validation_mode=HardSafetyValidationMode.THEORY_FAIL_FAST)
    simulator.initialize()
    for _ in range(a.steps):simulator.step()
    print(json.dumps(dict(status='MODEL_INTEGRATION_CHECK_OK',steps=a.steps,
        hard=[dict(id=t.task_id,nodes=len(t.nodes),T=t.period,D=t.deadline,O=t.phase,priority=t.priority) for t in hard],
        soft=[dict(id=t.task_id,nodes=len(t.nodes),T=t.period,O=t.phase) for t in soft],
        response_bounds={tid:t.worst_response_time for tid,t in rta.task_results.items()},
        early_completion_backend_callback=False,hard_resident_dpr_skip=False),ensure_ascii=False))


if __name__=='__main__':main()
