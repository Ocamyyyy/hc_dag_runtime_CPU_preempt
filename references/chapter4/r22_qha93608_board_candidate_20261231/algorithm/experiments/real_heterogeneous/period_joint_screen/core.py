"""Period/deadline-only adaptation and cached official candidate evaluation."""
from copy import deepcopy
import hashlib
import json
from math import isfinite,lcm
from pathlib import Path
import pickle
from time import perf_counter
import traceback

from experiments.real_heterogeneous.inputs import Chapter4Input
from experiments.real_heterogeneous.pilot_scenarios import read,save,write_config,evaluate,reference_mapping
from experiments.real_heterogeneous.eo_priority.cases import (
    derive_config,parameter_signature,named_mapping,named_from_interface,fast_coverage_mapping)
from experiments.joint_energy_mapping_optimization.optimizer import CandidateRecord

REPO=Path(__file__).resolve().parents[3]
SOURCE=REPO/'experiments/real_heterogeneous/eo_priority/configs/short_eo15_unconstrained.json'
ENERGY=REPO/'handoff/chapter4/final_eo15/runtime_interface.json'
FUNCTION=REPO/'handoff/chapter4/final_eo15/function_validation/runtime_interface.json'


def key(mapping):return tuple(sorted(mapping.items()))
def identity(mapping):return hashlib.sha256(repr(key(mapping)).encode()).hexdigest()[:16]


def scene(eo,sar,*,eo_deadline=None,sar_deadline=None,soft=60000,offset=7300):
    eo_deadline=eo if eo_deadline is None else eo_deadline
    sar_deadline=sar if sar_deadline is None else sar_deadline
    if not all(isinstance(x,int) and x>0 for x in (eo,sar,eo_deadline,sar_deadline,soft)):
        raise ValueError('Periods/deadlines must be positive integer milliseconds')
    if not 0<eo_deadline<=eo or not 0<sar_deadline<=sar or not 0<=offset<soft:
        raise ValueError('Constrained deadline or Soft offset invalid')
    # derive_config preserves 7.3s; Soft periods here are always at least9s.
    c=derive_config(SOURCE,eo_first=True,eo_deadline_ms=eo_deadline,soft_period_ms=soft,
                    period_profile='ALIGNED',hard_periods_ms={'hard_eo':eo,'hard_sar':sar})
    for task in c['tasks']:
        if task['name']=='hard_sar':task['deadline_ticks']=sar_deadline
        if task['name']=='soft_eo':task['offset_ticks']=offset
        c['scenario']['tasks'][task['name']].update({k:task[k] for k in ('period_ticks','deadline_ticks','offset_ticks')})
    c['joint_period_study']={'eo_period_ms':eo,'sar_period_ms':sar,'eo_deadline_ms':eo_deadline,
        'sar_deadline_ms':sar_deadline,'soft_period_ms':soft,'soft_offset_ms':offset,
        'hard_priority':'EO_FIRST','coverage_constraint':False}
    assert parameter_signature(c)==parameter_signature(read(SOURCE))
    return c


def references(model):
    return [('TIME_FIRST',reference_mapping(model,'time_first')),
            ('PREVIOUS_ENERGY_WINNER',named_mapping(model,named_from_interface(read(ENERGY)))),
            ('OBSERVED_M2_REFERENCE',named_mapping(model,named_from_interface(read(FUNCTION)))),
            ('LEGAL_FOUR_HARD_RM_SEED',fast_coverage_mapping(model))]


def functions(tasks):
    return sorted({(n.mapped_resource,n.bitstream) for t in tasks for n in t.nodes.values() if n.is_fpga()})


def code_hashes():
    paths=[Path(__file__),*(REPO/'src').glob('*.py'),
        *(REPO/'experiments/real_heterogeneous').glob('*.py'),
        REPO/'experiments/real_heterogeneous/eo_priority/cases.py',
        REPO/'experiments/hard_only_multi_job_trace/analytic_energy_bounds.py',
        REPO/'experiments/hard_only_multi_job_trace/reconfiguration_transition_bounds.py',
        REPO/'experiments/joint_energy_mapping_optimization/optimizer.py',
        REPO/'experiments/joint_energy_mapping_optimization/qha_fixed_mapping.py',
        REPO/'experiments/joint_energy_mapping_optimization/batch_suite/qha_search.py']
    return {p.relative_to(REPO).as_posix():hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(set(paths))}


class Evaluation:
    def __init__(self,model,folder):
        self.model=model;self.folder=Path(folder);self.folder.mkdir(parents=True,exist_ok=True)
        self.path=self.folder/'candidate_cache.pkl';self.cache={};self.hits=0;self.new=0
        self.context=dict(input_sha256=model.input_sha256,code_sha256=code_hashes(),coverage_constraint=False)
        if self.path.exists():
            data=pickle.loads(self.path.read_bytes())
            if data['context']!=self.context:raise ValueError('Candidate cache input/code changed')
            self.cache=data['records']

    def __call__(self,name,mapping,*_):
        k=key(mapping)
        if k in self.cache:self.hits+=1;return self.cache[k]
        started=perf_counter()
        try:record=evaluate(self.model,mapping,name)
        except Exception as exc:
            record=CandidateRecord(name,dict(mapping),'EVALUATION_ERROR',False,0.)
            record.prune_reason=f'{type(exc).__name__}: {exc}'
            errors=self.folder/'errors';errors.mkdir(exist_ok=True)
            (errors/f'{identity(mapping)}.log').write_text(traceback.format_exc(),encoding='utf-8')
        record.batch_score=float('inf') if record.bounds is None else record.bounds.intersection.upper_mw
        record.wall_seconds=perf_counter()-started;self.cache[k]=record;self.new+=1
        temp=self.path.with_suffix('.tmp');temp.write_bytes(pickle.dumps(dict(context=self.context,records=self.cache)));temp.replace(self.path)
        return record


def facts(record,model,label=None):
    tasks=record.mapped_tasks
    loads={str(r):0. for r in model.platform.all_resource_ids()};rec=0.;paths={}
    for t in tasks or []:
        for n in t.nodes.values():
            loads[str(n.mapped_resource)]+=n.occupancy_time()/t.period
            if n.is_fpga():rec+=n.reconfiguration_time/t.period
        paths[model.task_names[t.task_id]]=max(t.path_length(p) for p in t.enumerate_source_to_sink_paths())
    response={};reasons={}
    for tid,tr in (record.rta_result.task_results.items() if record.rta_result is not None else []):
        response[model.task_names[tid]]=tr.worst_response_time if isfinite(tr.worst_response_time) else None
        worst=max(tr.path_results.values(),key=lambda p:p.response_time,default=None)
        if worst is not None:
            reasons[model.task_names[tid]]=dict(response_ticks=worst.response_time,deadline_ticks=tr.deadline,
                hp_interference=worst.hp_interference,self_interference=worst.self_interference,
                fpga_lp_blocking=worst.lp_blocking,npu_lp_blocking=worst.lp_npu_blocking)
    f=functions(tasks or [])
    return dict(label=label or record.candidate,mapping_id=identity(record.mapping),mapping={f'{t}:{n}':r for (t,n),r in record.mapping.items()},
        status=record.status,rta_pass=None if record.status=='EVALUATION_ERROR' else record.rta_schedulable,
        lower_mw=None if record.bounds is None else record.bounds.intersection.lower_mw,
        upper_mw=None if record.bounds is None else record.bounds.intersection.upper_mw,
        has_m2=(11,'M2') in f,has_fft=(10,'FFT') in f,has_nms=(10,'NMS') in f,
        hard_functions=f,cpu_cluster_mean_load=sum(loads[str(r)] for r in model.platform.cpus)/len(model.platform.cpus),
        resource_load=loads,rec_load=rec,critical_paths=paths,response_ms=response,blocking=reasons,
        rta_seconds=record.rta_seconds,evaluation_seconds=getattr(record,'wall_seconds',None),
        error=getattr(record,'prune_reason',None))


def local_maps(model,bases):
    """Diagnostic neighborhood, not an extra LLH or a coverage constraint."""
    seen=set()
    def cpu(k):
        return min((r for r in model.platform.cpus if r in model.capabilities[k].allowed_resources),
            key=lambda r:(model.capabilities[k].resource_parameters[r].execution_time,r))
    targets=[k for k,n in model.external_ids.items() if model.task_names[k[0]]=='hard_sar'
             and n.split('_')[0] in ('S3','S6','S9') and 11 in model.capabilities[k].allowed_resources]
    for label,m in bases:
        variants=[(label,dict(m))]
        clean=dict(m)
        for k,r in clean.items():
            if model.definitions[k]['implementations'][str(r)].get('rm')=='M2':clean[k]=cpu(k)
        variants.append((label+'_M2_TO_CPU',clean))
        for k in sorted(targets):
            v=dict(clean);v[k]=11
            variants.append((label+'_'+model.external_ids[k]+'_M2',v))
        for name,v in variants:
            if key(v) not in seen:seen.add(key(v));yield name,v
