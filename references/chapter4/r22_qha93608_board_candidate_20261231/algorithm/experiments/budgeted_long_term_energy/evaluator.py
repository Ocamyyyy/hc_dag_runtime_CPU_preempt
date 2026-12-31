"""Resumable evaluator built on the production hard scheduler.

The module owns no scheduling rule.  It prepares periodic arrivals, invokes
``generate_static_hard_schedule`` in bounded chunks, observes canonical
post-dispatch boundaries, and integrates the existing baseline+increment
power semantics online.
"""
from __future__ import annotations

import hashlib
import json
import pickle
from dataclasses import asdict, dataclass, field, replace
from enum import Enum
from math import floor, lcm
from pathlib import Path
from time import perf_counter
from typing import Any

from experiments.hard_only_multi_job_trace.energy_model import (
    FPGAProfile, InitialRPState, PowerConfiguration,
)
from scripts.inspection_utils import build_demo_platform
from src.hard_rta import analyze_hard_task_set
from src.hard_schedule import (
    HardJobSchedule, HardNodeRef, HardNodeScheduleEntry, HardSchedule,
    HardScheduleEvent, HardScheduleEventKind, HardScheduleObservation,
    StaticHardScheduleAuxiliaryState, StaticHardScheduleTemporaryState,
    TemporaryRunningHardCPUNode, generate_static_hard_schedule,
)
from src.model import Job, NodeType, Task
from src.workload import (
    HardTaskSetConfig, build_default_experiment_workload_config,
    generate_experiment_mixed_task_set, generate_random_hard_task_set,
)

SCHEMA_VERSION = "budgeted-energy-v2-lazy-periodic-source"
PDF_SOURCE = r"D:\论文\研究内容一\TAES\major revision\mao.pdf Table V"


class EvaluationStatus(str, Enum):
    INFEASIBLE="INFEASIBLE"; BOUND_ONLY="BOUND_ONLY"; PARTIAL="PARTIAL"; EXACT="EXACT"; ERROR="ERROR"


@dataclass(frozen=True)
class CanonicalState:
    release_phases: tuple
    jobs: tuple
    ready: tuple
    resources: tuple
    resident: tuple
    rec: Any
    events: tuple


@dataclass
class EnergyTotals:
    cpu_dynamic_uj: float=0.0
    fpga_reconfiguration_uj: float=0.0
    fpga_resident_baseline_uj: float=0.0
    fpga_dynamic_increment_uj: float=0.0
    npu_dynamic_uj: float=0.0
    def total(self)->float:
        return self.cpu_dynamic_uj+self.fpga_reconfiguration_uj+self.fpga_resident_baseline_uj+self.fpga_dynamic_increment_uj+self.npu_dynamic_uj
    def minus(self, other:"EnergyTotals")->"EnergyTotals":
        return EnergyTotals(*(getattr(self,n)-getattr(other,n) for n in self.__dataclass_fields__))


@dataclass
class EvaluationResult:
    status: EvaluationStatus
    cache_key: str
    processed_boundaries: int
    processed_events: int
    simulated_time_ms: int
    cumulative_energy_uj: EnergyTotals
    finite_window_average_mw: float|None
    cycle_start_ms: int|None=None
    cycle_length_ms: int|None=None
    cycle_k_h: float|None=None
    cycle_energy_uj: EnergyTotals|None=None
    long_run_average_mw: float|None=None
    observer_seconds: float=0.0
    scheduler_seconds: float=0.0
    energy_seconds: float=0.0
    message: str=""


def paper_power(tasks:list[Task], platform:Any, seed:int)->PowerConfiguration:
    """Deterministic powers inside the authoritative mao.pdf Table-V ranges."""
    cpu={}; fpga={}
    for task in tasks:
        for node in task.nodes.values():
            key=f"{task.task_id}:{node.node_id}"
            digest=int(hashlib.sha256(f"{seed}:{key}".encode()).hexdigest()[:12],16)/float(16**12-1)
            if node.node_type is NodeType.CPU: cpu[key]=500.0
            else: fpga[key]=FPGAProfile(1000.0+3500.0*digest, 500.0+3500.0*((digest*1.61803398875)%1.0))
    initial={rp:InitialRPState(None,500.0) for rp in platform.rp_ids()}
    return PowerConfiguration(cpu,fpga,initial,500.0)


def formal_random_sample(seed:int, *, hard_load:tuple[float,float]=(0.08,0.14)):
    """Use the paper experiment generator and retain only its Hard subset."""
    platform=build_demo_platform(cpu_count=4,rp_count=2)
    cfg=build_default_experiment_workload_config(
        hard_per_task_load_range=hard_load, soft_per_task_load_range=(0.01,0.02), seed=seed)
    workload=generate_experiment_mixed_task_set(cfg,platform,hard_priority_generate=None)
    tasks=workload.task_set.hard_tasks()
    rta=analyze_hard_task_set(tasks)
    return tasks,platform,rta,workload.metadata,paper_power(tasks,platform,seed)


def compact_formal_random_sample(seed:int):
    """Small sample from the repository's formal hard-task generator.

    This is used for exact-cycle regression where the paper experiment's
    intentionally non-harmonic periods often have enormous hyperperiods.
    """
    platform=build_demo_platform(cpu_count=2,rp_count=2)
    cfg=HardTaskSetConfig(task_count=2,node_count_range=(3,4),period_range=(20,24),
        deadline_ratio_range=(0.8,1.0),node_load_ratio_range=(0.12,0.22),
        fpga_node_ratio=0.5,reconfiguration_ratio_range=(0.2,0.5),edge_probability=0.3,seed=seed)
    task_set=generate_random_hard_task_set(cfg,platform)
    tasks=task_set.hard_tasks(); rta=analyze_hard_task_set(tasks)
    return tasks,platform,rta,paper_power(tasks,platform,seed)


def _ref(ref:Any, anchors:dict[int,int]):
    if ref is None:return None
    if isinstance(ref,HardNodeRef):return (ref.task_id,ref.job_id-anchors[ref.task_id],ref.node_id)
    return ("soft",ref.batch_id,ref.target_rp_id)


def canonical_state(obs:HardScheduleObservation,tasks:dict[int,Task],resident:dict[int,str|None],
                    timing:dict[str,float]|None=None,active_job_keys:set[tuple[int,int]]|None=None)->CanonicalState:
    now=obs.current_time; temp=obs.temporary_state; aux=obs.auxiliary_state
    mark=perf_counter()
    anchors={tid:max(0,floor((now-t.phase)/t.period)+1) for tid,t in tasks.items()}
    phases=tuple((tid,(now-t.phase)%t.period,t.phase+(floor((now-t.phase)/t.period)+1)*t.period-now) for tid,t in sorted(tasks.items()))
    if timing is not None: timing["release_source"]+=perf_counter()-mark
    mark=perf_counter()
    jobs=[]
    job_items=(aux.remaining_pred_count.items() if active_job_keys is None else
               ((key,aux.remaining_pred_count[key]) for key in sorted(active_job_keys)))
    for (tid,jid),pred in sorted(job_items):
        js=obs.schedule.jobs.get((tid,jid))
        if js is None or js.job.release_time>now: continue
        task=tasks[tid]; node_rows=[]; complete=True
        for nid,node in sorted(task.nodes.items()):
            entry=js.node_schedules[nid]; end=None
            if entry.fpga_interval is not None:end=entry.fpga_interval.execution_end
            elif entry.npu_interval is not None:end=entry.npu_interval.end
            elif entry.cpu_intervals:end=entry.cpu_intervals[-1].end
            done=end is not None and end<=now
            complete &= done
            node_rows.append((nid,pred[nid],done))
        if not complete:
            jobs.append((tid,jid-anchors[tid],js.job.release_time-now,js.job.absolute_deadline-now,tuple(node_rows)))
    if timing is not None: timing["active_jobs"]+=perf_counter()-mark
    mark=perf_counter()
    ready=tuple((rid,tuple(sorted((_ref(e.node,anchors),e.remaining_time) for e in q))) for rid,q in sorted(temp.ready_queues.items()))
    resources=[]
    for rid,run in sorted(temp.resource_execution.items()):
        if isinstance(run,TemporaryRunningHardCPUNode):
            resources.append((rid,"cpu",_ref(run.node,anchors),run.remaining_at_dispatch-(now-run.dispatch_start_time)))
        elif isinstance(run,HardNodeRef):
            node_entry=obs.schedule.get_node_entry(run.task_id,run.job_id,run.node_id)
            if node_entry.npu_interval is not None:
                resources.append((rid,"npu",_ref(run,anchors),node_entry.npu_interval.end-now))
                continue
            entry=node_entry.fpga_interval
            phase="config" if entry and now<entry.config_end else "execute"
            end=entry.config_end if phase=="config" else entry.execution_end
            resources.append((rid,phase,_ref(run,anchors),end-now))
        else: resources.append((rid,None,_ref(run,anchors),None))
    if timing is not None: timing["resources"]+=perf_counter()-mark
    mark=perf_counter()
    # Sequence numbers matter only as an ordering among events at the same time.
    raw=[]
    arrivals_seen=set()
    for e in sorted(temp.event_table):
        if e.kind is HardScheduleEventKind.JOB_ARRIVAL:
            if e.task_id in arrivals_seen: continue
            arrivals_seen.add(e.task_id)
        raw.append(e)
    ordinals={}
    events=[]
    for e in raw:
        key=e.time-now; ordinal=ordinals.get(key,0); ordinals[key]=ordinal+1
        events.append((key,ordinal,e.kind.value,_ref(e.node,anchors),e.task_id,
                       None if e.job_id is None else e.job_id-anchors[e.task_id],e.resource_id,
                       e.sequence in aux.cancelled_event_sequences))
    if timing is not None: timing["event_heap"]+=perf_counter()-mark
    return CanonicalState(phases,tuple(jobs),ready,tuple(resources),tuple(sorted(resident.items())),_ref(temp.rec_execution,anchors),tuple(events))


def state_digest(state:CanonicalState)->str:
    return hashlib.sha256(repr(state).encode()).hexdigest()


def linear_ramp_segment_energy(old_power:float,new_power:float,config_start:int,config_end:int,
                               segment_start:int,segment_end:int)->float:
    """Exact local integral of one linear reconfiguration ramp in mW*ms=uJ."""
    left=max(config_start,segment_start); right=min(config_end,segment_end)
    if right<=left:return 0.0
    duration=config_end-config_start
    if duration<=0:return 0.0
    p0=old_power+(new_power-old_power)*(left-config_start)/duration
    p1=old_power+(new_power-old_power)*(right-config_start)/duration
    return (right-left)*(p0+p1)/2.0


def _scheduler_fingerprint()->str:
    path=Path(__file__).resolve().parents[2]/"src"/"hard_schedule.py"
    return hashlib.sha256(path.read_bytes()).hexdigest()


@dataclass
class BudgetedEvaluator:
    tasks: dict[int,Task]
    platform: Any
    power: PowerConfiguration
    schedule: HardSchedule
    temporary: StaticHardScheduleTemporaryState
    auxiliary: StaticHardScheduleAuxiliaryState
    cache_key: str
    hyperperiod: int
    resident: dict[int,str|None]
    totals: EnergyTotals=field(default_factory=EnergyTotals)
    previous_time: int=0
    previous_resources: dict[int,Any]=field(default_factory=dict)
    processed_boundaries: int=0
    processed_events: int=0
    seen: dict[str,list[tuple[CanonicalState,int,EnergyTotals,int]]]=field(default_factory=dict)
    states: list[CanonicalState]=field(default_factory=list)
    energies: list[EnergyTotals]=field(default_factory=list)
    times: list[int]=field(default_factory=list)
    event_signatures: list[tuple]=field(default_factory=list)
    pending_cycle: tuple[int,int]|None=None
    validation_cycle_ends: list[tuple[int,EnergyTotals]]=field(default_factory=list)
    validation_error: str|None=None
    exact: tuple[int,int,EnergyTotals]|None=None
    arrival_mode: str="lazy"
    next_job_ids: dict[int,int]=field(default_factory=dict)
    active_job_keys: set[tuple[int,int]]=field(default_factory=set)
    incremental_state: bool=True
    canonical_timing: dict[str,float]=field(default_factory=lambda:{
        "release_source":0.0,"active_jobs":0.0,"resources":0.0,"event_heap":0.0,
        "hash":0.0,"full_compare":0.0})
    observer_seconds: float=0.0
    energy_seconds: float=0.0
    scheduler_seconds: float=0.0

    @classmethod
    def create(cls,tasks:list[Task],platform:Any,power:PowerConfiguration,*,jobs_per_task:int=256,
               arrival_mode:str="lazy",incremental_state:bool=True)->"BudgetedEvaluator":
        if arrival_mode not in {"lazy","preloaded"}: raise ValueError("arrival_mode must be lazy or preloaded")
        taskmap={t.task_id:t for t in tasks}; schedule=HardSchedule()
        temp=StaticHardScheduleTemporaryState([], {r:[] for r in platform.all_resource_ids()}, {r:None for r in platform.all_resource_ids()},None)
        aux=StaticHardScheduleAuxiliaryState(0,{})
        seq=0
        for task in tasks:
            count=1 if arrival_mode=="lazy" else jobs_per_task
            for h in range(count):
                release=task.phase+h*task.period; jid=h+1
                job=Job.from_task(task,job_id=jid,release_time=release,path_slack_template={})
                schedule.add_job(HardJobSchedule(job,{nid:HardNodeScheduleEntry(nid) for nid in task.nodes}))
                aux.remaining_pred_count[(task.task_id,jid)]=dict(job.remaining_pred_count)
                temp.event_table.append(HardScheduleEvent(release,seq,HardScheduleEventKind.JOB_ARRIVAL,task_id=task.task_id,job_id=jid)); seq+=1
        aux.next_event_sequence=seq
        payload={"schema":SCHEMA_VERSION,"scheduler_sha256":_scheduler_fingerprint(),
                 "tasks":_task_payload(tasks),"power":_power_payload(power),
                 "platform":{"resources":platform.all_resource_ids(),"cpu":platform.cpu_ids(),
                             "rp":platform.rp_ids(),"npu":platform.npu_ids(),"rec":platform.rec.resource_id}}
        key=hashlib.sha256(json.dumps(payload,sort_keys=True,separators=(",",":")).encode()).hexdigest()
        h=1
        for task in tasks:h=lcm(h,task.period)
        return cls(taskmap,platform,power,schedule,temp,aux,key,h,
                   {rp:power.initial_rp_states[rp].profile for rp in platform.rp_ids()},
                   previous_resources=dict(temp.resource_execution),arrival_mode=arrival_mode,
                   next_job_ids={t.task_id:(2 if arrival_mode=="lazy" else jobs_per_task+1) for t in tasks},
                   incremental_state=incremental_state)

    def _append_periodic_job(self,task_id:int,job_id:int)->None:
        task=self.tasks[task_id]; release=task.phase+(job_id-1)*task.period
        job=Job.from_task(task,job_id=job_id,release_time=release,path_slack_template={})
        self.schedule.add_job(HardJobSchedule(job,{nid:HardNodeScheduleEntry(nid) for nid in task.nodes}))
        self.auxiliary.remaining_pred_count[(task_id,job_id)]=dict(job.remaining_pred_count)
        sequence=self.auxiliary.next_event_sequence; self.auxiliary.next_event_sequence+=1
        self.temporary.event_table.append(HardScheduleEvent(release,sequence,HardScheduleEventKind.JOB_ARRIVAL,
                                                             task_id=task_id,job_id=job_id))

    def _advance_periodic_sources(self,events:tuple[HardScheduleEvent,...])->None:
        if self.arrival_mode!="lazy":return
        for event in events:
            if event.kind is not HardScheduleEventKind.JOB_ARRIVAL or event.task_id is None:continue
            self.active_job_keys.add((event.task_id,event.job_id))
            expected=self.next_job_ids[event.task_id]
            if event.job_id!=expected-1:
                raise RuntimeError(f"periodic source discontinuity task={event.task_id}: event={event.job_id}, next={expected}")
            self._append_periodic_job(event.task_id,expected); self.next_job_ids[event.task_id]=expected+1

    def _update_active_jobs(self,obs:HardScheduleObservation)->None:
        if self.arrival_mode!="lazy":
            for event in obs.processed_events:
                if event.kind is HardScheduleEventKind.JOB_ARRIVAL and event.task_id is not None:
                    self.active_job_keys.add((event.task_id,event.job_id))
        for event in obs.processed_events:
            if event.kind is not HardScheduleEventKind.NODE_FINISH or not isinstance(event.node,HardNodeRef):continue
            key=(event.node.task_id,event.node.job_id); task=self.tasks[event.node.task_id]
            js=self.schedule.jobs[key]
            complete=True
            for sink in task.sink_node_ids():
                entry=js.node_schedules[sink]; end=(entry.fpga_interval.execution_end if entry.fpga_interval is not None
                                                    else (entry.npu_interval.end if entry.npu_interval is not None else
                                                          (entry.cpu_intervals[-1].end if entry.cpu_intervals else None)))
                complete &= end is not None and end<=obs.current_time
            if complete:self.active_job_keys.discard(key)

    def _idle(self,profile:str|None,rp:int|None=None)->float:
        if profile is None:
            return (self.power.initial_rp_states[rp].idle_power_mw if rp is not None
                    else self.power.unconfigured_static_power_mw)
        return self.power.fpga_profiles[profile].idle_power_mw

    def _integrate(self,now:int)->None:
        t0=perf_counter(); start=self.previous_time; dt=now-start
        if dt<=0:return
        self.totals.npu_dynamic_uj += dt * sum(self.power.npu_resident_power_mw.values())
        for rid,run in self.previous_resources.items():
            if isinstance(run,TemporaryRunningHardCPUNode):
                key=f"{run.node.task_id}:{run.node.node_id}"; self.totals.cpu_dynamic_uj+=dt*self.power.cpu_dynamic_power_mw[key]
            elif rid in self.platform.npu_ids() and isinstance(run,HardNodeRef):
                key=f"{run.task_id}:{run.node_id}"
                self.totals.npu_dynamic_uj+=dt*self.power.npu_dynamic_power_mw[key]
            elif rid in self.platform.rp_ids():
                old=self.resident[rid]
                if isinstance(run,HardNodeRef):
                    key=f"{run.task_id}:{run.node_id}"; profile=self.power.fpga_profiles[key]
                    entry=self.schedule.get_node_entry(run.task_id,run.job_id,run.node_id).fpga_interval
                    if entry is not None and start<entry.config_end:
                        self.totals.fpga_reconfiguration_uj+=linear_ramp_segment_energy(
                            self._idle(old,rid),profile.idle_power_mw,entry.config_start,entry.config_end,start,now)
                    else:
                        self.totals.fpga_resident_baseline_uj+=dt*profile.idle_power_mw
                        self.totals.fpga_dynamic_increment_uj+=dt*profile.dynamic_power_mw
                else:self.totals.fpga_resident_baseline_uj+=dt*self._idle(old,rid)
        self.energy_seconds+=perf_counter()-t0

    def _event_signature(self,obs:HardScheduleObservation)->tuple:
        anchors={tid:max(0,floor((obs.current_time-t.phase)/t.period)+1) for tid,t in self.tasks.items()}
        return tuple((event.kind.value,_ref(event.node,anchors),event.task_id,
                      None if event.job_id is None else event.job_id-anchors[event.task_id],event.resource_id)
                     for event in obs.processed_events)

    def _validate_candidate(self,idx:int,state:CanonicalState)->None:
        if self.pending_cycle is None:return
        a,b=self.pending_cycle; length=self.times[b]-self.times[a]
        span=b-a
        if idx<=b or span<=0:return
        step=idx-b-1; cycle_number=step//span
        ref_idx=a+1+(step%span)
        expected_elapsed=cycle_number*length+(self.times[ref_idx]-self.times[a])
        actual_elapsed=self.times[idx]-self.times[b]
        if expected_elapsed!=actual_elapsed:
            self.validation_error=f"cycle event time diverged: expected +{expected_elapsed}, got +{actual_elapsed}"
            return
        t0=perf_counter(); equal=self.states[ref_idx]==state
        self.canonical_timing["full_compare"]+=perf_counter()-t0
        if not equal or self.event_signatures[ref_idx]!=self.event_signatures[idx]:
            self.validation_error=f"candidate cycle diverged at reference boundary {ref_idx-a}/{span} after t={self.times[b]}"
            return
        if ref_idx==b:
            cycle_energy=self.energies[idx].minus(self.energies[b] if not self.validation_cycle_ends else self.validation_cycle_ends[-1][1])
            reference_energy=self.energies[b].minus(self.energies[a])
            for name in EnergyTotals.__dataclass_fields__:
                reference_value=getattr(reference_energy,name)
                tolerance=max(1e-6,1e-12*abs(reference_value))
                if abs(getattr(cycle_energy,name)-reference_value)>tolerance:
                    self.validation_error=f"cycle energy component {name} diverged"
                    return
            self.validation_cycle_ends.append((self.times[idx],replace(self.energies[idx])))
            if len(self.validation_cycle_ends)>=2:
                self.exact=(self.times[a],length,reference_energy)

    def _observe(self,obs:HardScheduleObservation)->None:
        t0=perf_counter(); self._integrate(obs.current_time)
        # config_end is the only point at which resident state changes.
        for event in obs.processed_events:
            if event.kind is HardScheduleEventKind.REC_AVAILABLE and isinstance(event.node,HardNodeRef):
                node=self.tasks[event.node.task_id].nodes[event.node.node_id]
                self.resident[int(node.mapped_resource)]=f"{event.node.task_id}:{event.node.node_id}"
        self._update_active_jobs(obs)
        self.previous_time=obs.current_time; self.previous_resources=dict(obs.temporary_state.resource_execution)
        self.processed_boundaries+=1; self.processed_events+=len(obs.processed_events)
        state=canonical_state(obs,self.tasks,self.resident,self.canonical_timing,
                              self.active_job_keys if self.incremental_state else None); idx=len(self.states)
        self.states.append(state); self.times.append(obs.current_time); self.energies.append(replace(self.totals))
        self.event_signatures.append(self._event_signature(obs))
        if self.pending_cycle is not None:self._validate_candidate(idx,state)
        if self.exact is None and self.pending_cycle is None:
            t1=perf_counter(); digest=state_digest(state); self.canonical_timing["hash"]+=perf_counter()-t1
            for prior,prior_idx,_,_ in self.seen.get(digest,[]):
                t1=perf_counter(); same=prior==state; self.canonical_timing["full_compare"]+=perf_counter()-t1
                if same and obs.current_time>self.times[prior_idx]:
                    self.pending_cycle=(prior_idx,idx); break
            self.seen.setdefault(digest,[]).append((state,idx,replace(self.totals),obs.current_time))
        self.observer_seconds+=perf_counter()-t0

    def run(self,event_boundary_budget:int,wall_seconds:float|None=None,*,stop_on_exact:bool=True,
            snapshot_budget:int|None=None)->EvaluationResult:
        if self.exact is not None and stop_on_exact:return self.result()
        remaining=event_boundary_budget; started=perf_counter()
        # Wall-time is checked between one-boundary production calls, keeping
        # the scheduler paused only at canonical boundaries.
        while remaining>0 and self.temporary.event_table and self.validation_error is None and (self.exact is None or not stop_on_exact):
            if wall_seconds is not None and perf_counter()-started>=wall_seconds:break
            if snapshot_budget is not None and len(self.states)>=snapshot_budget:break
            t0=perf_counter()
            captured=[]
            generate_static_hard_schedule(self.tasks,self.temporary,self.auxiliary,self.schedule,
                start_time=self.auxiliary.current_time,observer=captured.append,max_event_boundaries=1)
            if len(captured)!=1: raise RuntimeError("one-boundary scheduler call did not produce one observation")
            self._advance_periodic_sources(captured[0].processed_events)
            self._observe(captured[0])
            self.scheduler_seconds+=perf_counter()-t0; remaining-=1
        return self.result()

    def result(self)->EvaluationResult:
        duration=self.previous_time
        status=EvaluationStatus.ERROR if self.validation_error else (EvaluationStatus.EXACT if self.exact else EvaluationStatus.PARTIAL)
        cycle_start=cycle_len=None; cycle_energy=None; long=None; kh=None
        if self.exact:
            cycle_start,cycle_len,cycle_energy=self.exact; long=cycle_energy.total()/cycle_len; kh=cycle_len/self.hyperperiod
        return EvaluationResult(status,self.cache_key,self.processed_boundaries,self.processed_events,duration,
            replace(self.totals),None if duration<=0 else self.totals.total()/duration,
            cycle_start,cycle_len,kh,cycle_energy,long,self.observer_seconds,self.scheduler_seconds,self.energy_seconds,
            self.validation_error or "")

    def save(self,path:Path)->None:
        path.parent.mkdir(parents=True,exist_ok=True); path.write_bytes(pickle.dumps(self,pickle.HIGHEST_PROTOCOL))
    @staticmethod
    def load(path:Path)->"BudgetedEvaluator": return pickle.loads(path.read_bytes())


def _task_payload(tasks:list[Task])->list:
    return [{"id":t.task_id,"T":t.period,"D":t.deadline,"O":t.phase,"priority":t.priority,
             "nodes":[{"id":n.node_id,"type":n.node_type.value,"e":n.execution_time,"r":n.reconfiguration_time,"minimum_e":n.minimum_execution_time,"minimum_r":n.minimum_reconfiguration_time,"map":n.mapped_resource,"bit":n.bitstream,"pred":sorted(n.predecessors)} for n in t.nodes.values()]} for t in tasks]
def _power_payload(power:PowerConfiguration)->dict:
    return {"cpu":power.cpu_dynamic_power_mw,"npu":power.npu_dynamic_power_mw,"npu_resident":power.npu_resident_power_mw,"fpga":{k:asdict(v) for k,v in power.fpga_profiles.items()},"initial":{k:asdict(v) for k,v in power.initial_rp_states.items()},"unconfigured":power.unconfigured_static_power_mw,"source":PDF_SOURCE}


def build_evaluator(seed:int,*,jobs_per_task:int=256):
    tasks,platform,rta,metadata,power=formal_random_sample(seed)
    if not rta.schedulable:return None,(tasks,platform,rta,metadata,power)
    return BudgetedEvaluator.create(tasks,platform,power,jobs_per_task=jobs_per_task),(tasks,platform,rta,metadata,power)
