"""Experiment feasibility and separate model/deployment states (v2 protocol)."""
from copy import deepcopy
import math
import pickle
from pathlib import Path

from src.static_mapping_adapter import apply_static_mapping
from experiments.joint_energy_mapping_optimization.optimizer import CandidateRecord
from experiments.real_heterogeneous.period_joint_screen.core import Evaluation,key,read,save,code_hashes
from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping
from .parameters import sha

VERSION='r22-abstract-model-three-rm-v2-20261231'


def normalize_rm(rm):
    return 'FFT' if str(rm).upper() in ('FFT','IFFT','FFT/IFFT') else str(rm)


def gates(*,parameter_complete,semantics_valid,reproducible,scenario_qualified=False):
    ready=parameter_complete and semantics_valid and reproducible
    return dict(MODEL_EXPERIMENT_READY=ready,DEPLOYMENT_APPROVED=False,
        scenario_qualified=scenario_qualified,formal_model_batch_allowed=ready and scenario_qualified,
        deployment_missing=['Backend shared-domain compatibility','physical measurements/certification'],
        hardware_fallback_enabled=False)


def nominal_eligibility(model,mapping):
    caps={k:v for k,v in model.capabilities.items() if k[0]<len(model.hard_tasks)}
    tasks,adjusted=model.parameter_builder(deepcopy(model.hard_tasks),dict(mapping),caps)
    mapped=apply_static_mapping(tasks,model.platform,mapping,adjusted)
    hard_fpga=sum(n.is_fpga() for t in mapped for n in t.nodes.values())
    choice,_=choose_soft_mapping(mapped,model.soft_tasks,model.platform,
        {k:v for k,v in model.capabilities.items() if k[0]>=len(model.hard_tasks)})
    functions=sorted({normalize_rm(n.bitstream) for t in [*mapped,*choice['tasks']] for n in t.nodes.values()
        if n.is_fpga() and str(n.bitstream).upper() not in ('BYPASS','UNCONFIGURED')})
    return dict(qualified=hard_fpga>=1 and len(functions)>=3,hard_fpga_nodes=hard_fpga,
        nominal_functions=functions,soft_choice_id=choice['id'],actual_compute_coverage_verified=False)


def trace_qualification(mixed,trace,window):
    counts={};seen=set();compute_ticks={};per_rp={};hard_compute=0
    for row in trace:
        label=row['label']
        if not label or label[0]!='fpga' or row['end']<=row['start']:continue
        rm=normalize_rm(label[4])
        if rm.upper() in ('BYPASS','UNCONFIGURED','NONE'):continue
        identity=(row['resource'],*label[1:4]);compute_ticks[rm]=compute_ticks.get(rm,0)+row['end']-row['start']
        per_rp.setdefault(row['resource'],[]).append((row['start'],rm))
        if identity not in seen:
            seen.add(identity);counts[rm]=counts.get(rm,0)+1
            hard_compute+=label[1] in (0,1)
    switches={rp:sum(a[1]!=b[1] for a,b in zip(sorted(rows),sorted(rows)[1:])) for rp,rows in per_rp.items()}
    complete=mixed['ticks']==window
    return dict(qualified=complete and hard_compute>0 and len(counts)>=3 and sum(switches.values())>0 and not mixed['hard_misses'] and not mixed.get('timing_model_violated',False),
        window_complete=complete,actual_compute_functions=sorted(counts),actual_compute_counts=counts,
        actual_compute_ticks=compute_ticks,long_term_exact=False,
        hard_compute_instances=hard_compute,compute_function_switches=switches,
        actual_dpr_starts=mixed.get('rec_operations_started'),
        failure=None if complete else 'WINDOW_INCOMPLETE',DEPLOYMENT_APPROVED=False)


class ModelEvaluator:
    """Shared immutable objective, eligibility before RTA, context-isolated cache."""
    def __init__(self,model,folder,protocol):
        self.model=model;self.folder=Path(folder);self.folder.mkdir(parents=True,exist_ok=True)
        self.energy=Evaluation(model,self.folder/'formal_energy')
        self.context=dict(input_sha=model.input_sha256,code=code_hashes(),protocol=protocol,
            wrapper_sha=sha(__file__),version=VERSION)
        self.path=self.folder/'experiment_cache.pkl';self.cache={};self.hits=0;self.new=0
        if self.path.exists():
            data=pickle.loads(self.path.read_bytes())
            if data['context']!=self.context:raise ValueError('Model evaluation context changed')
            self.cache=data['records']

    def __call__(self,name,mapping,*args):
        k=key(mapping)
        if k in self.cache:self.hits+=1;return self.cache[k]
        qualification=nominal_eligibility(self.model,mapping)
        if not qualification['qualified']:
            r=CandidateRecord(name,dict(mapping),'EXPERIMENT_INELIGIBLE',False,0)
            r.prune_reason='HARD_FPGA_AND_THREE_RM_NOMINAL_REQUIREMENT';r.rta_called=False
        else:
            r=self.energy(name,mapping);r.rta_called=True
        r.experiment_qualification=qualification
        r.batch_score=r.bounds.intersection.upper_mw if r.rta_schedulable and r.bounds is not None else math.inf
        self.cache[k]=r;self.new+=1
        tmp=self.path.with_suffix('.tmp');tmp.write_bytes(pickle.dumps(dict(context=self.context,records=self.cache)));tmp.replace(self.path)
        return r


class ReferenceDemand:
    """A fixed measured-reference scenario, sampled by device only at start."""
    def __init__(self,model):
        self.values={}
        for k,n in model.definitions.items():
            for rid,i in n['implementations'].items():
                a=i['activity'];self.values[(k[0],k[1],int(rid))]=(a['api_ticks'],sum(a.get(x,0) for x in ('prepare','transition','restore')))
            cpu=[i['activity']['api_ticks'] for i in n['implementations'].values() if i['kind']=='cpu']
            if cpu:self.values[(k[0],k[1],None)]=(max(cpu),0)

    def __call__(self,node,key,budget):
        execution,rec=self.values[(node.task_id,node.node_id,node.mapped_resource)]
        if key[-1]=='configuration':return max(1,rec)
        count=budget//node.execution_time if key[0]=='batch' else 1
        return max(1,execution*count)


class NPUWaitObserver:
    def __init__(self):self.ready={};self.submitted={};self.finished={};self.reasons={}

    def step(self,event,sim):
        chosen=event.soft_npu_action
        for queue in sim.state.soft_npu_ready_queues.values():
            for ref in queue:
                k=(ref.task_id,ref.job_id,ref.node_id);self.ready.setdefault(k,event.time)
                node=sim.soft_task_by_id[ref.task_id].nodes[ref.node_id]
                if chosen is not None:reason='UTILITY_SELECTION_WAIT'
                elif not sim.state.is_resource_idle(node.mapped_resource):reason='NPU_NONPREEMPTIVE_RESOURCE_BUSY'
                elif getattr(sim,'suspended',False):reason='SOFT_ADMISSION_SUSPENDED_FOR_SAFETY'
                else:reason=(sim.state.admission_diagnostics or {}).get(('npu',node.mapped_resource),'UTILITY_OR_UNOBSERVED_WAIT')
                counts=self.reasons.setdefault(k,{});counts[reason]=counts.get(reason,0)+1
        if chosen is not None:
            k=(chosen['task_id'],chosen['job_id'],chosen['node_id'])
            self.ready.setdefault(k,event.time);self.submitted[k]=event.time
        active={(r.task_id,r.job_id,r.node_id) for r,end in sim.state.active_soft_npu.values()}
        for k in self.submitted:
            if k not in active and k not in self.finished:self.finished[k]=event.time

    def rows(self):
        return [dict(task_id=k[0],job_id=k[1],node_id=k[2],ready=self.ready[k],submit=self.submitted.get(k),
            finish=self.finished.get(k),ready_wait=None if k not in self.submitted else self.submitted[k]-self.ready[k],
            reason_ticks=self.reasons.get(k,{}),actual_start_equals_submit_in_abstract_model=True,
            safety_pass_timestamp='same atomic decision as submit; no Backend queue') for k in sorted(self.ready)]
