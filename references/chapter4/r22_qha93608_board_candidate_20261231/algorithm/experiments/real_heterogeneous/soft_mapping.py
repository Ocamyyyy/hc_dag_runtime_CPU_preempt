"""Chapter 4.3.3 deterministic nominal-load implementation selection."""
from copy import deepcopy
from fractions import Fraction
from itertools import product
from src.model import NodeType


def choose_soft_mapping(hard_tasks,soft_tasks,platform,capabilities):
    keys=sorted((task.task_id,nid) for task in soft_tasks for nid in task.nodes)
    domains=[]
    for key in keys:
        cap=capabilities[key]; values=[]
        for kind in sorted(cap.supported_types,key=lambda kind:kind.value):
            if kind is NodeType.CPU and cap.allowed_resources is not None and not set(platform.cpu_ids())<=cap.allowed_resources:
                raise ValueError('Online Soft CPU allocation requires eligibility on every compute CPU')
            resources=platform.rp_ids() if kind is NodeType.FPGA else (
                platform.npu_ids() if kind is NodeType.NPU else [None])
            for rid in resources:
                if rid is not None and cap.allowed_resources is not None and rid not in cap.allowed_resources:
                    continue
                parameters=cap.type_parameters[kind] if rid is None else cap.parameters_for(kind,rid)
                values.append((kind,rid,parameters))
        if not values:
            raise ValueError(f'No implementation for Soft node {key}')
        domains.append(values)
    alternatives=[]
    for index,choices in enumerate(product(*domains)):
        mapped=deepcopy(soft_tasks); by_id={task.task_id:task for task in mapped}
        for key,(kind,rid,p) in zip(keys,choices):
            node=by_id[key[0]].nodes[key[1]]
            node.node_type=kind; node.mapped_resource=rid
            node.execution_time=p.execution_time; node.reconfiguration_time=p.reconfiguration_time
            node.bitstream=p.bitstream
        loads={'cpu_cluster':Fraction(0),'rec':Fraction(0),
               **{f'rp:{rid}':Fraction(0) for rid in platform.rp_ids()}}
        for task in [*hard_tasks,*mapped]:
            for node in task.nodes.values():
                if node.node_type is NodeType.CPU:
                    loads['cpu_cluster']+=Fraction(node.execution_time,task.period*len(platform.cpus))
                elif node.node_type is NodeType.FPGA:
                    loads[f'rp:{node.mapped_resource}']+=Fraction(node.occupancy_time(),task.period)
                    loads['rec']+=Fraction(node.reconfiguration_time,task.period)
        alternatives.append({'id':index,'tasks':mapped,'loads':loads,
                             'key':(max(loads.values()),sum(loads.values()),index)})
    if not alternatives:
        raise ValueError('Empty implementation set')
    return min(alternatives,key=lambda row:row['key']),alternatives
