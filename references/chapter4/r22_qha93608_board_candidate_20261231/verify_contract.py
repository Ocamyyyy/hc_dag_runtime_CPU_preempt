"""Run from a detached package directory: python verify_contract.py --package ."""
import argparse
import ast
from collections import Counter,defaultdict
import hashlib
import json
import math
from pathlib import Path
import sys


def read(path):return json.loads(Path(path).read_text(encoding='utf-8'))
def sha(path):return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def verify(root,*,check_manifest=True):
    root=Path(root).resolve();sys.path.insert(0,str(root/'algorithm'))
    from experiments.real_heterogeneous.inputs import Chapter4Input
    from experiments.real_heterogeneous.pilot_scenarios import evaluate,describe
    from experiments.real_heterogeneous.r22_20261231.formal_analysis import validate_current_schema,compute_rm_counts
    if check_manifest:
        manifest=read(root/'manifest.json');expected=set()
        for item in manifest['files']:
            p=(root/item['path']).resolve()
            if not p.is_relative_to(root) or sha(p)!=item['sha256']:raise ValueError('Payload hash mismatch: '+item['path'])
            expected.add(item['path'])
        actual={p.relative_to(root).as_posix() for p in root.rglob('*') if p.is_file() and '__pycache__' not in p.parts and p.suffix!='.pyc'}
        if actual!=expected|{'manifest.json','SHA256SUMS'}:raise ValueError('Unlisted/missing payload')
        for line in (root/'SHA256SUMS').read_text(encoding='utf-8').splitlines():
            value,name=line.split('  ',1)
            if sha(root/name)!=value:raise ValueError('SHA256SUMS mismatch: '+name)
    interface=read(root/'runtime_interface.json');validate_current_schema(interface,read(root/'runtime_interface.schema.json'))
    body=dict(interface);checksum=body.pop('input_sha256')
    if hashlib.sha256(json.dumps(body,sort_keys=True).encode()).hexdigest()!=checksum:raise ValueError('Interface canonical hash')
    for entry in [*interface['sources'],*(t['graph_contract'] for t in interface['task_contracts'])]:
        p=Path(entry['path']);resolved=(root/p).resolve()
        if p.is_absolute() or ':' in str(p) or not resolved.is_relative_to(root):raise ValueError('Nonportable reference')
        if sha(resolved)!=entry['sha256']:raise ValueError('Source checksum')
    model=Chapter4Input(root/'platform_input.json')
    if sorted((len(t['nodes']),len(t['edges'])) for t in model.config['tasks'])!=[(6,5),(6,5),(8,8),(31,36)]:raise ValueError('DAG topology')
    mapping={tuple(map(int,k.split(':'))):v for k,v in read(root/'mapping.json').items()}
    record=evaluate(model,mapping,'DETACHED_QHA93608_AUDIT');actual=json.loads(json.dumps(describe(record,model)));expected=read(root/'rta_and_initial_paths.json')
    for key in ('status','rta_feasible','mapping','tasks'):
        if actual[key]!=expected[key]:raise ValueError('RTA/energy/path mismatch: '+key)
    if actual['energy']['status']!=expected['energy']['status'] or any(not math.isclose(actual['energy'][k],expected['energy'][k],rel_tol=1e-12,abs_tol=1e-9) for k in ('lower_mw','upper_mw')):
        raise ValueError('Energy recomputation differs beyond explicit floating-point tolerance')
    if not record.rta_schedulable:raise ValueError('RTA failed')
    for tid,result in record.rta_result.task_results.items():
        expected_paths=json.loads(json.dumps(result.delta_base))
        contract=interface['hard_rta'][str(tid)]
        if contract['response_ticks']!=result.worst_response_time or contract['path_slacks_ticks']!=expected_paths:raise ValueError('Runtime interface RTA/path budget differs')
        for pid,path in result.path_results.items():
            item=contract['paths'][str(pid)]
            if item['node_ids']!=list(path.path) or (item['response_ticks'],item['initial_slack_ticks'])!=(path.response_time,path.slack):raise ValueError('Runtime interface detailed path differs')
    from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping
    soft,_=choose_soft_mapping(record.mapped_tasks,model.soft_tasks,model.platform,{k:v for k,v in model.capabilities.items() if k[0]>=2})
    for task in interface['soft_tasks']:
        actual_task=next(t for t in soft['tasks'] if t.task_id==task['task_id'])
        for n in task['nodes']:
            node=actual_task.nodes[n['node_id']]
            if (n['resource'],n['execution_ticks'],n['reconfiguration_ticks'])!=(node.mapped_resource,node.execution_time,node.reconfiguration_time):raise ValueError('Soft load-balance mapping/parameters differ')
    for task in interface['hard_tasks']:
        tid=task['id']
        for n in task['nodes']:
            nid=n.get('id',n.get('node_id'));node=record.mapped_tasks[tid].nodes[nid]
            # Contract uses explicit selected parameters; alternate capabilities
            # are never substituted into the RTA execution contract.
            if n['map']!=node.mapped_resource or (n['e'],n['r'])!=(node.execution_time,node.reconfiguration_time):raise ValueError('Interface selected timing/mapping differs')
    modes={}
    for mode in ('BUDGET','MEASURED_REFERENCE'):
        folder=root/'simulation_reference'/mode;trace=read(folder/'runtime_trace.json');mixed=read(folder/'mixed_runtime.json')
        if mixed['ticks']!=300001 or mixed['hard_misses']:raise ValueError('Incomplete/unsafe witness')
        counts,batches=compute_rm_counts(trace)
        if not {'FFT','NMS','ImageMake'}<=counts.keys():raise ValueError('Three RM computation missing')
        for interval in trace:
            label=interval['label']
            if not label or label[1]>=2:continue
            node=record.mapped_tasks[label[1]].nodes[label[3]]
            if label[0] in ('cpu','fpga','config','npu') and node.mapped_resource!=interval['resource']:raise ValueError('Witness/Hard mapping mismatch')
        # Half-open resource intervals must never overlap on one logical resource.
        by_resource=defaultdict(list)
        for interval in trace:
            if interval['label'] is not None:by_resource[interval['resource']].append(interval)
        for intervals in by_resource.values():
            intervals.sort(key=lambda x:x['start'])
            if any(a['end']>b['start'] for a,b in zip(intervals,intervals[1:])):raise ValueError('Logical resource conflict')
        if not read(folder/'instrumentation_verified.json')['trace_equal_to_formal_witness']:raise ValueError('Replay identity missing')
        modes[mode]=dict(node_instances=counts,batches=batches,hard_completed=len(mixed['hard_completions']),soft_completed=len(mixed['soft_completions']),dpr=mixed['rec_operations_started'],reuse=mixed['soft_reuse_batches'])
    return dict(status='VERIFIED',RTA_RECOMPUTED=True,ENERGY_RECOMPUTED=True,PATH_SLACK_EQUAL=True,DAG_NODES=51,modes=modes,DEPLOYMENT_APPROVED=False)


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--package',type=Path,default=Path(__file__).resolve().parent);p.add_argument('--payload-only',action='store_true')
    a=p.parse_args();print(json.dumps(verify(a.package,check_manifest=not a.payload_only),ensure_ascii=False,indent=2))
