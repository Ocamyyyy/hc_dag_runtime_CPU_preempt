"""Closed-form M2 phase arithmetic and conservative M3 gap certificates."""
from __future__ import annotations
from dataclasses import dataclass
from fractions import Fraction
from math import gcd,isfinite
from time import perf_counter
from typing import Mapping
from src.model import Task

class CertificateError(ValueError):pass

def _ceil_div(a:int,b:int)->int:
    if b<=0:raise CertificateError('divisor must be positive')
    return -((-a)//b)

@dataclass(frozen=True)
class PhaseCount:
    period_u:int; period_v:int; offset_u:int; offset_v:int
    response_u:int; response_v:int; protection:int
    gcd_period:int; phase_count:int; valid_count:int; safe_fraction:Fraction

@dataclass(frozen=True)
class VariableProtectionTotal:
    phase_count:int; valid_count:int; total_length:int; average_per_phase:Fraction

@dataclass(frozen=True)
class ProtectionCandidate:
    ell:int; beta:Fraction; guaranteed_fraction:Fraction
    interferer_safe_fractions:tuple[tuple[int,Fraction],...]
    width_improvement_mw:float

@dataclass(frozen=True)
class TaskCertificate:
    task_id:int; rp_id:int; selected:ProtectionCandidate
    candidates:tuple[ProtectionCandidate,...]
    task_min_idle_mw:float; task_max_idle_mw:float

@dataclass(frozen=True)
class RPGapCertificateBounds:
    rp_id:int; gap_fraction:Fraction
    old_lower_mw:float; old_upper_mw:float
    new_lower_mw:float; new_upper_mw:float
    certificates:tuple[TaskCertificate,...]
    certified_fraction:Fraction; elapsed_seconds:float

def count_valid_phases(*,period_u:int,period_v:int,offset_u:int,offset_v:int,
                       response_u:int,response_v:int,protection:int)->PhaseCount:
    """M2-1 closed-form count; no phase enumeration."""
    values=(period_u,period_v,response_u,response_v,protection)
    if period_u<=0 or period_v<=0 or response_u<0 or response_v<0:
        raise CertificateError(f'invalid timing values {values}')
    if not 0<protection<=period_v-response_v:
        raise CertificateError('protection must satisfy 0 < ell <= Tv-Rv')
    d=gcd(period_u,period_v); n=period_u//d; c=(offset_v-offset_u)%d
    lower=max(1,response_u); upper=period_u-response_v-protection
    j0=max(0,_ceil_div(lower-c,d)); j1=min(n-1,(upper-c)//d)
    count=max(0,j1-j0+1)
    return PhaseCount(period_u,period_v,offset_u,offset_v,response_u,response_v,protection,d,n,count,Fraction(count,n))

def variable_protection_total(*,period_u:int,period_v:int,offset_u:int,offset_v:int,
                              response_u:int,response_v:int)->VariableProtectionTotal:
    """M2-2 exact piecewise arithmetic-series sum of L(r)."""
    if period_u<=0 or period_v<=0 or response_u<0 or response_v<0 or response_v>period_v:
        raise CertificateError('invalid timing values')
    d=gcd(period_u,period_v); n=period_u//d; c=(offset_v-offset_u)%d
    lower=max(1,response_u); upper=period_u-response_v-1
    base=max(0,_ceil_div(lower-c,d)); end=min(n-1,(upper-c)//d)
    if base>end:return VariableProtectionTotal(n,0,0,Fraction(0,1))
    # r <= Tu-Tv: L=Tv-Rv.  Afterwards L=Tu-Rv-r.
    constant_end=min(end,(period_u-period_v-c)//d)
    constant_count=max(0,constant_end-base+1)
    total=constant_count*(period_v-response_v)
    linear_start=max(base,constant_end+1); linear_count=max(0,end-linear_start+1)
    if linear_count:
        first=c+linear_start*d; last=c+end*d
        total+=linear_count*(period_u-response_v)-linear_count*(first+last)//2
    return VariableProtectionTotal(n,end-base+1,total,Fraction(total,n))

def deterministic_protection_lengths(period:int,response:int)->tuple[int,...]:
    slack=period-response
    if slack<=0:return ()
    values={1,slack//4,slack//2,(3*slack)//4,slack}
    return tuple(sorted(x for x in values if 0<x<=slack))

def integer_response_bounds(rta_result:object)->dict[int,int]:
    result={}
    for task_id,row in rta_result.task_results.items():
        value=float(row.worst_response_time)
        if not isfinite(value) or value<0 or not value.is_integer():
            raise CertificateError(f'task {task_id} response bound is not a finite integer: {value}')
        result[int(task_id)]=int(value)
    return result

def rp_task_profiles(tasks:list[Task],power:object)->dict[int,dict[int,tuple[float,float,tuple[str,...]]]]:
    profiles=getattr(power,'fpga_profiles',None) or getattr(power,'profiles',None)
    by_rp={}; bitstream_power={}
    for task in tasks:
        grouped={}
        for node in task.fpga_nodes():
            key=f'{task.task_id}:{node.node_id}'
            if key not in profiles:raise CertificateError(f'missing power profile {key}')
            grouped.setdefault(int(node.mapped_resource),[]).append((key,profiles[key],node.bitstream))
            identity=node.bitstream
            if identity is not None:
                idle=float(profiles[key].idle_power_mw)
                if identity in bitstream_power and bitstream_power[identity]!=idle:
                    raise CertificateError(f'bitstream {identity!r} has inconsistent idle powers')
                bitstream_power[identity]=idle
        for rp,items in grouped.items():
            idle=[float(x[1].idle_power_mw) for x in items]
            by_rp.setdefault(rp,{})[task.task_id]=(min(idle),max(idle),tuple(x[0] for x in items))
    return by_rp

def _candidate(target:Task,ell:int,interferers:list[Task],responses:Mapping[int,int],
               task_idles:tuple[float,float],global_idles:tuple[float,float])->ProtectionCandidate:
    safe=[]; bad=Fraction(0,1)
    for u in interferers:
        count=count_valid_phases(period_u=u.period,period_v=target.period,offset_u=u.phase,offset_v=target.phase,
            response_u=responses[u.task_id],response_v=responses[target.task_id],protection=ell)
        safe.append((u.task_id,count.safe_fraction));bad+=1-count.safe_fraction
    beta=max(Fraction(0,1),1-bad); guaranteed=Fraction(ell,target.period)*beta
    min_v,max_v=task_idles;min_q,max_q=global_idles
    improvement=float(guaranteed)*((min_v-min_q)+(max_q-max_v))
    return ProtectionCandidate(ell,beta,guaranteed,tuple(safe),improvement)

def calculate_rp_gap_certificate_bounds(tasks:list[Task],responses:Mapping[int,int],power:object,
                                        rp_bound:object)->RPGapCertificateBounds:
    """M3 certificates and gap bounds for one RP; O(tasks^2), independent of H."""
    started=perf_counter();rp=int(rp_bound.resource_id); by_rp=rp_task_profiles(tasks,power)
    task_profiles=by_rp.get(rp,{})
    if not task_profiles:raise CertificateError(f'RP {rp} has no FPGA task')
    relevant=[t for t in tasks if t.task_id in task_profiles]
    min_q=min(x[0] for x in task_profiles.values());max_q=max(x[1] for x in task_profiles.values())
    certificates=[]
    for target in relevant:
        rv=responses[target.task_id]
        candidates=tuple(_candidate(target,ell,[u for u in relevant if u.task_id!=target.task_id],responses,
                                    task_profiles[target.task_id][:2],(min_q,max_q))
                         for ell in deterministic_protection_lengths(target.period,rv))
        if not candidates:continue
        selected=max(candidates,key=lambda x:(x.width_improvement_mw,x.guaranteed_fraction,-x.ell))
        certificates.append(TaskCertificate(target.task_id,rp,selected,candidates,
                                             task_profiles[target.task_id][0],task_profiles[target.task_id][1]))
    gap=Fraction(1,1)
    for task in tasks:
        for node in task.fpga_nodes():
            if int(node.mapped_resource)==rp:gap-=Fraction(node.reconfiguration_time+node.execution_time,task.period)
    if gap<0:raise CertificateError(f'RP {rp} negative gap fraction {gap}')
    if abs(float(gap)-float(rp_bound.other_utilization))>1e-10:
        raise CertificateError(f'RP {rp} gap fraction disagrees with analytic model')
    certified=sum((x.selected.guaranteed_fraction for x in certificates),Fraction(0,1))
    if certified>gap:raise CertificateError(f'RP {rp} certified fraction {certified} exceeds gap {gap}')
    old_lower=float(rp_bound.idle_gap_baseline_lower_mw);old_upper=float(rp_bound.idle_gap_baseline_upper_mw)
    new_lower=old_lower+sum(float(x.selected.guaranteed_fraction)*(x.task_min_idle_mw-min_q) for x in certificates)
    new_upper=old_upper-sum(float(x.selected.guaranteed_fraction)*(max_q-x.task_max_idle_mw) for x in certificates)
    tolerance=1e-9
    if new_lower<old_lower-tolerance or new_upper>old_upper+tolerance or new_lower>new_upper+tolerance:
        raise CertificateError(f'RP {rp} invalid refined gap interval old=({old_lower},{old_upper}) new=({new_lower},{new_upper})')
    return RPGapCertificateBounds(rp,gap,old_lower,old_upper,new_lower,new_upper,tuple(certificates),certified,perf_counter()-started)

def enumerate_valid_phases(**kwargs)->tuple[int,...]:
    """Test-only oracle."""
    d=gcd(kwargs['period_u'],kwargs['period_v']);n=kwargs['period_u']//d;c=(kwargs['offset_v']-kwargs['offset_u'])%d
    return tuple(r for j in range(n) if (r:=c+j*d)>0 and r>=kwargs['response_u'] and
                 kwargs['period_u']-r>=kwargs['response_v']+kwargs['protection'])

def enumerate_variable_total(**kwargs)->int:
    d=gcd(kwargs['period_u'],kwargs['period_v']);n=kwargs['period_u']//d;c=(kwargs['offset_v']-kwargs['offset_u'])%d
    total=0
    for j in range(n):
        r=c+j*d
        if r>0 and r>=kwargs['response_u']:
            total+=max(0,min(kwargs['period_v'],kwargs['period_u']-r)-kwargs['response_v'])
    return total
