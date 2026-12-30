import argparse,hashlib,json
from pathlib import Path
def verify(root):
 root=Path(root).resolve()
 read=lambda p:json.loads(Path(p).read_text(encoding='utf-8'))
 digest=lambda p:hashlib.sha256(Path(p).read_bytes()).hexdigest()
 manifest=read(root/'manifest.json')
 for entry in manifest['files']:
  p=(root/entry['path']).resolve()
  if not p.is_relative_to(root) or digest(p)!=entry['sha256']:raise ValueError('Payload SHA: '+entry['path'])
 d=read(root/'runtime_interface.json');canonical=dict(d);expected=canonical.pop('input_sha256')
 if hashlib.sha256(json.dumps(canonical,sort_keys=True).encode()).hexdigest()!=expected:raise ValueError('Canonical SHA mismatch')
 for source in [*d['sources'],*(t['graph_contract'] for t in d['task_contracts'])]:
  p=(root/source['path']).resolve()
  if Path(source['path']).is_absolute() or not p.is_relative_to(root) or digest(p)!=source['sha256']:raise ValueError('Source integrity')
 if sum(len(t['nodes']) for t in d['task_contracts'])!=51:raise ValueError('Expected 51 compute nodes')
 mapping={f"{t['id']}:{n['id']}":n['map'] for t in d['hard_tasks'] for n in t['nodes']}
 if mapping!=read(root/'candidate_identity.json')['complete_mapping']:raise ValueError('Mapping mismatch')
 rta=read(root/'parameters/hard_rta_full.json')
 for tid,result in rta['task_results'].items():
  if d['hard_rta'][tid]['response_ticks']!=result['worst_response_time']:raise ValueError('Stale RTA')
  for pid,p in result['path_results'].items():
   if d['hard_rta'][tid]['paths'][pid]['initial_slack_ticks']!=p['slack']:raise ValueError('Stale path budget')
 plan=read(root/'single_job_release_plan.json')
 if len(plan['tasks'])!=4 or any(t['max_releases']!=1 for t in plan['tasks']):raise ValueError('Release gate')
 if plan['analysis_periods_and_path_budgets_unchanged'] is not True:raise ValueError('Analysis contract changed')
 print('VERIFIED: independent functional-only four-task contract, 51 compute nodes')
 return manifest
if __name__=='__main__':
 p=argparse.ArgumentParser();p.add_argument('--package',type=Path,default=Path(__file__).resolve().parents[1]);a=p.parse_args();verify(a.package)
