"""Standalone v2 SHA, candidate, mapping, RTA and saved-Trace validation."""
import argparse
from collections import Counter
import csv
import hashlib
import json
from pathlib import Path


def read(p):return json.loads(Path(p).read_text(encoding='utf-8'))
def sha(p):return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def verify(root):
    root=Path(root).resolve();manifest=read(root/'manifest.json')
    for f in manifest['files']:
        p=(root/f['path']).resolve()
        if not p.is_relative_to(root):raise ValueError('Manifest path escapes package')
        if sha(p)!=f['sha256']:raise ValueError('Payload SHA mismatch: '+f['path'])
    actual={p.relative_to(root).as_posix() for p in root.rglob('*') if p.is_file() and '__pycache__' not in p.parts and p.suffix!='.pyc'}
    if actual!={f['path'] for f in manifest['files']}|{'manifest.json','SHA256SUMS'}:raise ValueError('Missing/unlisted payload')
    for line in (root/'SHA256SUMS').read_text().splitlines():
        digest,name=line.split('  ',1)
        p=(root/name).resolve()
        if not p.is_relative_to(root) or sha(p)!=digest:raise ValueError('SHA256SUMS mismatch')
    d=read(root/'runtime_interface.json');canonical=dict(d);digest=canonical.pop('input_sha256')
    if hashlib.sha256(json.dumps(canonical,sort_keys=True).encode()).hexdigest()!=digest:raise ValueError('Runtime canonical SHA mismatch')
    schema=read(root/'runtime_interface.schema.json')
    if set(schema['required'])-d.keys() or d['schema']!=schema['properties']['schema']['const']:raise ValueError('Schema fields mismatch')
    for item in [*d['sources'],*(t['graph_contract'] for t in d['task_contracts'])]:
        value=item['path'];p=(root/value).resolve()
        if Path(value).is_absolute() or ':' in value or '\\' in value or not p.is_relative_to(root):raise ValueError('Non-portable source path')
        if sha(p)!=item['sha256']:raise ValueError('Source contract SHA mismatch')
    identity=read(root/'candidate_identity.json');selection=d['selection_provenance']
    if selection['method']!='QHA' or selection['search_seed']!=identity['search_seed'] or identity['search_seed']!=91834:
        raise ValueError('Candidate selection mismatch')
    mapping={f"{t['id']}:{n['id']}":n['map'] for t in d['hard_tasks'] for n in t['nodes']}
    if mapping!=identity['complete_mapping']:raise ValueError('Candidate fixed mapping mismatch')
    s=read(root/'evidence/selected_search_summary.json')
    if s['winner']['mapping']!=mapping or s['winner']['mapping_id']!=identity['mapping_id']:raise ValueError('Source winner mismatch')
    repeats=read(root/'evidence/qha_repeat_winners.json')
    if len(repeats)!=10 or s['winner']['upper_mw']!=min(r['upper_mw'] for r in repeats):raise ValueError('QHA minimum selection mismatch')
    rta=read(root/'parameters/hard_rta_full.json')
    for tid,tr in rta['task_results'].items():
        entry=d['hard_rta'][tid]
        if entry['response_ticks']!=tr['worst_response_time']:raise ValueError('Stale RTA response')
        for pid,p in tr['path_results'].items():
            e=entry['paths'][pid]
            if e['node_ids']!=p['path'] or e['response_ticks']!=p['response_time'] or e['initial_slack_ticks']!=p['slack']:
                raise ValueError('Stale RTA path budget')
            if tr['delta_base'][pid]!=p['slack']:raise ValueError('Delta mismatch')
    paths=list(csv.DictReader((root/'parameters/path_slack.csv').open(encoding='utf-8-sig')))
    expected_paths={(tid,pid) for tid,tr in rta['task_results'].items() for pid in tr['path_results']}
    if len(paths)!=len(expected_paths) or {(p['task_id'],p['path_id']) for p in paths}!=expected_paths:
        raise ValueError('Path CSV incomplete')
    for row in paths:
        expected=rta['task_results'][row['task_id']]['path_results'][row['path_id']]
        if float(row['initial_slack_ms'])!=expected['slack'] or float(row['response_bound_ms'])!=expected['response_time']:
            raise ValueError('Stale path CSV budget')
        if json.loads(row['path'])!=expected['path']:raise ValueError('Path CSV nodes differ')
    energy=read(root/'parameters/energy_summary.json')
    for b in ('lower','upper'):
        if energy[b+'_mw']!=s['winner'][b+'_mw']:raise ValueError('Candidate energy mismatch')
        if abs(sum(c[b] for c in energy['components_mw'].values())-energy[b+'_mw'])>1e-6:raise ValueError('Energy component mismatch')
    for mode,count in [('single_job',1),('periodic',None)]:
        plan=read(root/f'{mode}_release_plan.json')
        if plan['analysis_periods_and_path_budgets_unchanged'] is not True:raise ValueError('Release mode alters analysis')
        if len(plan['tasks'])!=4 or len({t['task_id'] for t in plan['tasks']})!=4:raise ValueError('Release task count mismatch')
        for t,raw in zip(plan['tasks'],read(root/'frozen_scenario.json')['task_instances']):
            if (t['task_id'],t['period_ms'],t['offset_ms'],t['max_releases'])!=(raw['task_id'],raw['period_ms'],raw['offset_ms'],count):
                raise ValueError('Release gate mismatch')
    mixed=read(root/'benchmark/mixed_runtime.json');trace=read(root/'benchmark/resource_trace.json')
    if sha(root/'benchmark/resource_trace.json')!=identity['source_trace_sha256'] or sha(root/'benchmark/mixed_runtime.json')!=identity['source_mixed_runtime_sha256']:
        raise ValueError('Trace identity mismatch')
    nodes={(t['id'],n['id']):n['map'] for t in d['hard_tasks'] for n in t['nodes']}
    nodes.update({(t['task_id'],n['node_id']):n['resource'] for t in d['soft_tasks'] for n in t['nodes']})
    counts=Counter();seen=set()
    for row in trace:
        label=row['label']
        if not label:continue
        target=nodes[(label[1],label[3])]
        if label[0] in ('config','fpga','npu') or label[0]=='cpu' and label[1]<2:
            if target!=row['resource']:raise ValueError('Trace/resource mapping mismatch')
        if label[0]=='fpga':
            ident=(row['resource'],*label[1:4])
            if ident not in seen:counts[label[4]]+=1;seen.add(ident)
    if dict(counts)!={'FFT':60,'NMS':60,'ImageMake':119}:raise ValueError('Actual RM computation mismatch')
    if mixed['ticks']!=900001 or mixed['hard_misses']:raise ValueError('Window or deadline mismatch')
    rows=list(csv.DictReader((root/'parameters/final_mapping.csv').open(encoding='utf-8-sig')))
    if len(rows)!=51:raise ValueError('Expected 51 template nodes')
    for row in rows:
        expected=nodes[(int(row['task_id']),int(row['node_id']))]
        actual=int(row['resource']) if row['resource'] else None
        if expected!=actual:raise ValueError('Mapping CSV mismatch')
    return dict(status='VERIFIED',release=manifest['release'],candidate=identity['mapping_id'],payload_files=len(manifest['files']),
        source_commit=manifest['source_commit'],schema_check='required schema fields plus semantic mapping/RTA/Trace/energy checks')


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--package',type=Path,default=Path(__file__).resolve().parents[1])
    print(json.dumps(verify(p.parse_args().package),ensure_ascii=False))
