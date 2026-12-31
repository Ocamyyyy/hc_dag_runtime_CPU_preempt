"""API-envelope energy: old baseline / ramp / new baseline, five components."""
from dataclasses import dataclass, replace
from math import isfinite
from time import perf_counter

from src.model import NodeType
from src.hard_schedule import HardNodeRef, TemporaryRunningHardCPUNode
from experiments.budgeted_long_term_energy.evaluator import BudgetedEvaluator, linear_ramp_segment_energy
from experiments.hard_only_multi_job_trace.reconfiguration_transition_bounds import (
    build_event_types_by_rp, solve_rp_transition_bound,
)
from experiments.joint_energy_mapping_optimization.optimizer import (
    SafeInterval, BoundStack, calculate_bound_stack_with_responses, safe_intersection,
)


@dataclass(frozen=True)
class Activity:
    api_ticks: int
    compute_intervals: tuple[tuple[int,int], ...]
    dpr_prepare: int = 0
    dpr_transition: int = 0
    dpr_restore: int = 0

    def validate(self, node):
        if self.api_ticks != node.execution_time:
            raise ValueError('Activity API duration differs from decoded simulation duration')
        end = 0
        for left,right in self.compute_intervals:
            if not isinstance(left,int) or not isinstance(right,int) or not end <= left <= right <= self.api_ticks:
                raise ValueError('Compute intervals must be disjoint, ordered, inside API envelope')
            end = right
        phases = (self.dpr_prepare,self.dpr_transition,self.dpr_restore)
        if any(not isinstance(v,int) or v < 0 for v in phases):
            raise ValueError('DPR phase durations must be nonnegative integers')
        if sum(phases) != node.reconfiguration_time:
            raise ValueError('Prepare + transition + restore must equal full DPR API occupancy')
        if node.node_type is not NodeType.FPGA and any(phases):
            raise ValueError('Only FPGA may have DPR phases')

    @property
    def active_ticks(self):
        return sum(right-left for left,right in self.compute_intervals)


def overlap(left,right,start,end):
    return max(0,min(right,end)-max(left,start))


def activity_power(tasks,power,activities):
    """Equivalent long-run fixed-work power only; never used for clipped integration."""
    cpu = dict(power.cpu_dynamic_power_mw); npu = dict(power.npu_dynamic_power_mw)
    fpga = dict(power.fpga_profiles)
    expected = {f'{t.task_id}:{nid}' for t in tasks for nid in t.nodes}
    if set(activities) != expected:
        raise ValueError('Activity model must exactly cover decoded nodes')
    identities={}
    for task in tasks:
        for nid,node in task.nodes.items():
            key=f'{task.task_id}:{nid}'; activity=activities[key]; activity.validate(node)
            ratio=activity.active_ticks/node.execution_time
            if node.node_type is NodeType.CPU:
                cpu[key]*=ratio
            elif node.node_type is NodeType.NPU:
                npu[key]*=ratio
            else:
                identity=(node.mapped_resource,node.bitstream)
                idle=fpga[key].idle_power_mw
                if identity in identities and abs(identities[identity]-idle)>1e-9:
                    raise ValueError('Same physical RP--RM has inconsistent resident power')
                identities[identity]=idle
                fpga[key]=replace(fpga[key],dynamic_power_mw=fpga[key].dynamic_power_mw*ratio)
    return replace(power,cpu_dynamic_power_mw=cpu,npu_dynamic_power_mw=npu,fpga_profiles=fpga)


def calculate_activity_bounds(tasks,power,activities,responses):
    effective=activity_power(tasks,power,activities)
    original=calculate_bound_stack_with_responses(tasks,effective,responses)
    refinement_started=perf_counter()
    old_lo=old_hi=new_lo=new_hi=lp_lo=lp_hi=0.
    for rp,events in build_event_types_by_rp(tasks,power).items():
        if not events:
            continue
        idle=[event.idle_power_mw for event in events]; minimum=min(idle); maximum=max(idle)
        costs=[]
        for old in events:
            row=[]
            for new in events:
                a=activities[new.identity]
                row.append((a.dpr_prepare+a.dpr_transition/2)*old.idle_power_mw
                           +(a.dpr_restore+a.dpr_transition/2)*new.idle_power_mw)
            costs.append(row)
        generalized=solve_rp_transition_bound(rp,events,transition_costs=costs)
        legacy=solve_rp_transition_bound(rp,events)
        old_lo+=legacy.lower_mw; old_hi+=legacy.upper_mw
        lp_lo+=generalized.lower_mw; lp_hi+=generalized.upper_mw
        for new in events:
            a=activities[new.identity]; f=new.frequency_per_ms
            new_lo+=f*((a.dpr_prepare+a.dpr_transition/2)*minimum+(a.dpr_restore+a.dpr_transition/2)*new.idle_power_mw)
            new_hi+=f*((a.dpr_prepare+a.dpr_transition/2)*maximum+(a.dpr_restore+a.dpr_transition/2)*new.idle_power_mw)
    # Original base Rec extrema, not the transition LP extrema.
    base_rec_lo=base_rec_hi=0.
    for events in build_event_types_by_rp(tasks,power).values():
        if events:
            minimum=min(e.idle_power_mw for e in events); maximum=max(e.idle_power_mw for e in events)
            base_rec_lo+=sum(e.frequency_per_ms*e.reconfiguration_time_ms*(minimum+e.idle_power_mw)/2 for e in events)
            base_rec_hi+=sum(e.frequency_per_ms*e.reconfiguration_time_ms*(maximum+e.idle_power_mw)/2 for e in events)
    base=SafeInterval(original.base.lower_mw-base_rec_lo+new_lo,original.base.upper_mw-base_rec_hi+new_hi)
    def adjust(interval):
        return SafeInterval(interval.lower_mw-old_lo+lp_lo,interval.upper_mw-old_hi+lp_hi)
    lp,m3,m4=map(adjust,(original.transition_lp,original.lp_m3,original.lp_m4))
    return replace(original,base=base,transition_lp=lp,lp_m3=m3,lp_m4=m4,
                   lp_seconds=original.lp_seconds+perf_counter()-refinement_started,
                   intersection=safe_intersection(base,lp,m3,m4))


class ActivityEvaluator(BudgetedEvaluator):
    """Reuse the formal scheduler/canonical cycle engine; integrate actual subintervals."""
    @classmethod
    def create_activity(cls,tasks,platform,power,activities):
        activity_power(tasks,power,activities)  # validation without substituting physical power
        value=super().create(tasks,platform,power)
        value.activities=activities
        import hashlib
        value.cache_key=hashlib.sha256((value.cache_key+repr(sorted(activities.items()))+'activity-v1').encode()).hexdigest()
        return value

    def _integrate(self,now):
        started=perf_counter(); left=self.previous_time
        if now<=left:
            return
        self.totals.npu_dynamic_uj+=(now-left)*sum(self.power.npu_resident_power_mw.values())
        for rid,run in self.previous_resources.items():
            if isinstance(run,TemporaryRunningHardCPUNode):
                key=f'{run.node.task_id}:{run.node.node_id}'; a=self.activities[key]
                node=self.tasks[run.node.task_id].nodes[run.node.node_id]
                progress=node.execution_time-run.remaining_at_dispatch
                lo=progress+left-run.dispatch_start_time; hi=progress+now-run.dispatch_start_time
                self.totals.cpu_dynamic_uj+=sum(overlap(x,y,lo,hi) for x,y in a.compute_intervals)*self.power.cpu_dynamic_power_mw[key]
            elif isinstance(run,HardNodeRef):
                key=f'{run.task_id}:{run.node_id}'; a=self.activities[key]
                entry=self.schedule.get_node_entry(run.task_id,run.job_id,run.node_id)
                if rid in self.platform.npus:
                    start=entry.npu_interval.start
                    self.totals.npu_dynamic_uj+=sum(overlap(start+x,start+y,left,now) for x,y in a.compute_intervals)*self.power.npu_dynamic_power_mw[key]
                elif rid in self.platform.rps:
                    interval=entry.fpga_interval; p=self.power.fpga_profiles[key]
                    ramp_start=interval.config_start+a.dpr_prepare; ramp_end=ramp_start+a.dpr_transition
                    old=self._idle(self.resident[rid],rid)
                    self.totals.fpga_reconfiguration_uj+=old*overlap(interval.config_start,ramp_start,left,now)
                    self.totals.fpga_reconfiguration_uj+=linear_ramp_segment_energy(old,p.idle_power_mw,ramp_start,ramp_end,left,now)
                    self.totals.fpga_reconfiguration_uj+=p.idle_power_mw*overlap(ramp_end,interval.config_end,left,now)
                    self.totals.fpga_resident_baseline_uj+=p.idle_power_mw*overlap(interval.config_end,interval.execution_end,left,now)
                    self.totals.fpga_dynamic_increment_uj+=p.dynamic_power_mw*sum(overlap(interval.config_end+x,interval.config_end+y,left,now) for x,y in a.compute_intervals)
            elif rid in self.platform.rps:
                self.totals.fpga_resident_baseline_uj+=(now-left)*self._idle(self.resident[rid],rid)
        self.energy_seconds+=perf_counter()-started
