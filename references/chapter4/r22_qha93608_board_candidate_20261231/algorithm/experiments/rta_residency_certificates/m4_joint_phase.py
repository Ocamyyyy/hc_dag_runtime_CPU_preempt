"""M4-A joint release-phase lower bound without hyperperiod expansion."""
from __future__ import annotations
from dataclasses import dataclass
from fractions import Fraction
from math import gcd,lcm
from time import perf_counter
from typing import Mapping
from src.model import Task
from .certificates import (CertificateError,count_valid_phases,deterministic_protection_lengths,
                           rp_task_profiles)

@dataclass(frozen=True)
class InterfererPhase:
    task_id:int; phase_period:int; safe_count:int; safe_fraction:Fraction

@dataclass(frozen=True)
class JointPhaseBound:
    target_task_id:int; protection:int
    interferers:tuple[InterfererPhase,...]
    components:tuple[tuple[int,...],...]
    component_bounds:tuple[Fraction,...]
    pairwise_coprime:bool
    m3_fraction:Fraction
    component_product_fraction:Fraction
    m4_fraction:Fraction

@dataclass(frozen=True)
class M4ProtectionCandidate:
    ell:int; joint:JointPhaseBound; guaranteed_fraction:Fraction; width_improvement_mw:float

@dataclass(frozen=True)
class M4TaskCertificate:
    task_id:int; rp_id:int; selected:M4ProtectionCandidate
    candidates:tuple[M4ProtectionCandidate,...]
    task_min_idle_mw:float;task_max_idle_mw:float

@dataclass(frozen=True)
class M4RPGapBounds:
    rp_id:int;gap_fraction:Fraction
    old_lower_mw:float;old_upper_mw:float;new_lower_mw:float;new_upper_mw:float
    certificates:tuple[M4TaskCertificate,...];certified_fraction:Fraction;elapsed_seconds:float

def _components(periods:list[int])->tuple[tuple[int,...],...]:
    remaining=set(range(len(periods)));result=[]
    while remaining:
        root=min(remaining);remaining.remove(root);stack=[root];component=[]
        while stack:
            i=stack.pop();component.append(i)
            linked={j for j in remaining if gcd(periods[i],periods[j])>1}
            remaining-=linked;stack.extend(sorted(linked,reverse=True))
        result.append(tuple(sorted(component)))
    return tuple(result)

def joint_phase_bound(*,target:Task,interferers:list[Task],responses:Mapping[int,int],protection:int)->JointPhaseBound:
    """M4 lower bound: union-bound within gcd components, CRT across them."""
    phases=[]
    for u in interferers:
        row=count_valid_phases(period_u=u.period,period_v=target.period,offset_u=u.phase,offset_v=target.phase,
            response_u=responses[u.task_id],response_v=responses[target.task_id],protection=protection)
        phases.append(InterfererPhase(u.task_id,row.phase_count,row.valid_count,row.safe_fraction))
    if not phases:
        return JointPhaseBound(target.task_id,protection,(),(),(),True,Fraction(1),Fraction(1),Fraction(1))
    components=_components([x.phase_period for x in phases]);component_bounds=[]
    for component in components:
        bad=sum((1-phases[i].safe_fraction for i in component),Fraction(0))
        component_bounds.append(max(Fraction(0),1-bad))
    product=Fraction(1)
    for value in component_bounds:product*=value
    global_bad=sum((1-x.safe_fraction for x in phases),Fraction(0))
    m3=max(Fraction(0),1-global_bad)
    m4=max(m3,product)
    pairwise=all(gcd(phases[i].phase_period,phases[j].phase_period)==1
                 for i in range(len(phases)) for j in range(i+1,len(phases)))
    return JointPhaseBound(target.task_id,protection,tuple(phases),components,tuple(component_bounds),pairwise,m3,product,m4)

def calculate_m4_rp_gap_bounds(tasks:list[Task],responses:Mapping[int,int],power:object,rp_bound:object)->M4RPGapBounds:
    started=perf_counter();rp=int(rp_bound.resource_id);profiles=rp_task_profiles(tasks,power).get(rp,{})
    if not profiles:raise CertificateError(f'RP {rp} has no FPGA task')
    relevant=[t for t in tasks if t.task_id in profiles]
    min_q=min(x[0] for x in profiles.values());max_q=max(x[1] for x in profiles.values());certificates=[]
    for target in relevant:
        candidates=[]
        for ell in deterministic_protection_lengths(target.period,responses[target.task_id]):
            joint=joint_phase_bound(target=target,interferers=[u for u in relevant if u.task_id!=target.task_id],responses=responses,protection=ell)
            guaranteed=Fraction(ell,target.period)*joint.m4_fraction
            min_v,max_v=profiles[target.task_id][:2]
            improvement=float(guaranteed)*((min_v-min_q)+(max_q-max_v))
            candidates.append(M4ProtectionCandidate(ell,joint,guaranteed,improvement))
        if candidates:
            selected=max(candidates,key=lambda x:(x.width_improvement_mw,x.guaranteed_fraction,-x.ell))
            certificates.append(M4TaskCertificate(target.task_id,rp,selected,tuple(candidates),profiles[target.task_id][0],profiles[target.task_id][1]))
    gap=Fraction(1)
    for task in tasks:
        for node in task.fpga_nodes():
            if int(node.mapped_resource)==rp:gap-=Fraction(node.reconfiguration_time+node.execution_time,task.period)
    if abs(float(gap)-float(rp_bound.other_utilization))>1e-10:raise CertificateError('gap fraction disagrees with analytic model')
    certified=sum((x.selected.guaranteed_fraction for x in certificates),Fraction(0))
    if certified>gap:raise CertificateError(f'RP {rp} M4 certified fraction exceeds gap')
    old_lower=float(rp_bound.idle_gap_baseline_lower_mw);old_upper=float(rp_bound.idle_gap_baseline_upper_mw)
    new_lower=old_lower+sum(float(x.selected.guaranteed_fraction)*(x.task_min_idle_mw-min_q) for x in certificates)
    new_upper=old_upper-sum(float(x.selected.guaranteed_fraction)*(max_q-x.task_max_idle_mw) for x in certificates)
    if new_lower<old_lower-1e-9 or new_upper>old_upper+1e-9 or new_lower>new_upper+1e-9:
        raise CertificateError(f'RP {rp} invalid M4 gap bounds')
    return M4RPGapBounds(rp,gap,old_lower,old_upper,new_lower,new_upper,tuple(certificates),certified,perf_counter()-started)

def enumerate_joint_fraction(*,target:Task,interferers:list[Task],responses:Mapping[int,int],protection:int)->Fraction:
    """Small-test oracle over target Job residues; never used by formal experiments."""
    periods=[u.period//gcd(u.period,target.period) for u in interferers]
    horizon=1
    for n in periods:horizon=lcm(horizon,n)
    if not interferers:return Fraction(1)
    good=0
    for h in range(horizon):
        release=target.phase+h*target.period
        if all((r:=(release-u.phase)%u.period)>0 and r>=responses[u.task_id] and
               u.period-r>=responses[target.task_id]+protection for u in interferers):good+=1
    return Fraction(good,horizon)
