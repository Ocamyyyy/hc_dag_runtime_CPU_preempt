"""Adapters used only to cross-check online accounting against energy_model."""
from __future__ import annotations
from experiments.hard_only_multi_job_trace.hard_only_trace import ExportedInterval
from src.model import NodeType

def exported_intervals(evaluator)->tuple[ExportedInterval,...]:
    rows=[]; rec_id=evaluator.platform.rec.resource_id
    for (tid,jid),js in sorted(evaluator.schedule.jobs.items()):
        task=evaluator.tasks[tid]
        for nid,entry in js.node_schedules.items():
            node=task.nodes[nid]; rid=int(node.mapped_resource)
            if node.node_type is NodeType.CPU:
                rows.extend(ExportedInterval(rid,"cpu",tid,jid,nid,"cpu_execution",x.start,x.end) for x in entry.cpu_intervals)
            elif entry.fpga_interval is not None:
                x=entry.fpga_interval
                rows.append(ExportedInterval(rid,"rp",tid,jid,nid,"fpga_configuration",x.config_start,x.config_end))
                rows.append(ExportedInterval(rec_id,"rec",tid,jid,nid,"fpga_configuration",x.config_start,x.config_end))
                rows.append(ExportedInterval(rid,"rp",tid,jid,nid,"fpga_execution",x.config_end,x.execution_end))
    return tuple(sorted(rows,key=lambda x:(x.start,x.resource_id,x.event_type)))
