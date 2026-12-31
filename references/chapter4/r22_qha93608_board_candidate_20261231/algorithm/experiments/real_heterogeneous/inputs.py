"""Versioned physical task/capability/timing adapter. No measured value is inferred."""
from copy import deepcopy
from dataclasses import replace
import hashlib
import json
from pathlib import Path

from src.model import Task,Node,NodeType,Criticality
from src.platform import Platform,Resource,ResourceType
from src.static_mapping_adapter import NodeExecutionCapabilities,ExecutionParameters
from experiments.hard_only_multi_job_trace.energy_model import PowerConfiguration,FPGAProfile,InitialRPState
from .activity_energy import Activity


class Chapter4Input:
    def __init__(self,path,*,allow_test=False):
        self.path=Path(path).resolve(); self.config=json.loads(self.path.read_text(encoding='utf-8'))
        c=self.config
        if c.get('schema')!='chapter4-platform-input-v1':
            raise ValueError('Unsupported platform input schema')
        if c['parameter_status']=='TEST_ONLY' and not allow_test:
            raise ValueError('Test parameters require explicit --allow-test-parameters')
        if c['parameter_status'] not in ('TEST_ONLY','ENGINEERING_ASSUMPTION'):
            raise ValueError('Formal timing/power parameters remain unresolved')
        if c.get('phase_power_model')!='OLD_IDLE_LINEAR_TRANSITION_NEW_IDLE':
            raise ValueError('DPR preparation/transition/restoration power assumptions must be explicit')
        if c['parameter_status']!='TEST_ONLY' and c.get('shared_interference_accounting') not in ('INCLUDED_IN_UPPER_BOUND','ISOLATED'):
            raise ValueError('Shared transfer/DDR assumptions must be resolved for formal input')
        if c['parameter_status']!='TEST_ONLY' and not c.get('sources'):
            raise ValueError('Formal parameters require source evidence')
        self.sources=[]
        for source in c.get('sources',[]):
            if c['parameter_status']!='TEST_ONLY' and not source.get('sha256'):
                raise ValueError('Formal sources require pinned SHA-256')
            raw=Path(source['path'])
            if not raw.is_absolute(): raw=self.path.parent/raw
            # Normalize before Windows filesystem calls: a relative reference
            # with many '..' segments can exceed MAX_PATH while its target does
            # not. Keep the original reference in provenance/cache identity.
            physical_path=raw.resolve()
            if not physical_path.exists():
                if source.get('required',True): raise FileNotFoundError(raw)
                self.sources.append({**source,'status':'MISSING'}); continue
            digest=hashlib.sha256(physical_path.read_bytes()).hexdigest()
            if source.get('sha256') is not None and source['sha256']!=digest:
                raise ValueError(f'Input source SHA mismatch: {raw}')
            self.sources.append({**source,'path':str(raw),'sha256':digest,'status':'VERIFIED'})
        r=c['resources']
        self.platform=Platform({i:Resource(i,ResourceType.CPU) for i in r['cpu']},
              {i:Resource(i,ResourceType.FPGA_RP) for i in r['rp']},Resource(r['rec'],ResourceType.REC),
              initial_rp_state={int(k):v['bitstream'] for k,v in c['initial_rp'].items()},
              npus={i:Resource(i,ResourceType.NPU) for i in r['npu']})
        self.platform.validate_resources()
        if len(self.platform.rps)!=2 or len(self.platform.npus)!=1:
            raise ValueError('The physical Chapter-4 platform requires two RPs and one static NPU')
        if len(self.platform.cpus)!=2 or set(r.get('control_cpu',[]))&set(self.platform.all_resource_ids()):
            raise ValueError('Two compute CPUs are required; control CPUs cannot be mapping resources')
        self.tasks=[]; self.capabilities={}; self.external_ids={}; self.definitions={}; self.task_names={}
        hard=sorted((t for t in c['tasks'] if t['criticality']=='hard'),key=lambda t:t['priority'])
        soft=[t for t in c['tasks'] if t['criticality']=='soft']
        for tid,raw in enumerate([*hard,*soft]):
            self.task_names[tid]=raw['name']
            identifiers={n['id']:index for index,n in enumerate(raw['nodes'])}
            if len(identifiers)!=len(raw['nodes']): raise ValueError('Duplicate external node IDs')
            contract=raw.get('graph_contract')
            if c['parameter_status']!='TEST_ONLY' and contract is None:
                raise ValueError('Formal tasks require a pinned graph contract')
            if contract is not None:
                graph_path=Path(contract['path'])
                if not graph_path.is_absolute():graph_path=self.path.parent/graph_path
                graph_bytes=graph_path.resolve().read_bytes();digest=hashlib.sha256(graph_bytes).hexdigest()
                if digest!=contract['sha256']:raise ValueError('Graph contract version mismatch')
                graph=json.loads(graph_bytes)
                graph_ids={item['id'] for item in graph['nodes']}
                graph_edges={tuple(edge) if isinstance(edge,list) else (edge['source'],edge['target']) for edge in graph['edges']}
                if graph_ids!=set(identifiers) or graph_edges!={tuple(edge) for edge in raw['edges']}:
                    raise ValueError('Unified task graph differs from the pinned node contract')
                self.sources.append({'path':str(graph_path.resolve()),'sha256':digest,'status':'GRAPH_VERIFIED'})
            nodes={}
            for item in raw['nodes']:
                nid=identifiers[item['id']]; key=(tid,nid); self.external_ids[key]=item['id']
                definition=deepcopy(item)
                if 'implementation_ref' in item:
                    definition['implementations']=deepcopy(c['parameter_sets'][item['implementation_ref']])
                self.definitions[key]=definition
                by_resource={int(rid):value for rid,value in definition['implementations'].items()}
                parameters={}; types={}
                for rid,implementation in by_resource.items():
                    if c['parameter_status']!='TEST_ONLY' and not all(implementation.get(field) for field in ('bound_basis','activity_basis','power_basis')):
                        raise ValueError('Formal implementation requires separate timing/activity/power evidence')
                    kind=NodeType(implementation['kind'])
                    resources=(self.platform.cpus if kind is NodeType.CPU else
                               self.platform.rps if kind is NodeType.FPGA else self.platform.npus)
                    if rid not in resources: raise ValueError('Implementation resource/type is not present on the platform')
                    params=self._parameters(implementation)
                    parameters[rid]=params; types.setdefault(kind,params)
                    if kind is NodeType.FPGA and implementation['rm'] not in c['rp_rm_power'][str(rid)]:
                        raise ValueError('RP--RM power/compatibility entry missing')
                cap=NodeExecutionCapabilities(frozenset(types),types,parameters,frozenset(parameters))
                self.capabilities[key]=cap
                initial=int(definition.get('initial_resource',min(parameters)))
                p=parameters[initial]; kind=NodeType(by_resource[initial]['kind'])
                nodes[nid]=Node(tid,nid,kind,p.execution_time,p.reconfiguration_time,p.bitstream,initial,
                               minimum_execution_time=p.minimum_execution_time,
                               minimum_reconfiguration_time=p.minimum_reconfiguration_time)
            for edge in raw['edges']:
                left,right=map(identifiers.__getitem__,edge)
                nodes[left].successors.add(right); nodes[right].predecessors.add(left)
            for field in ('period_ticks','offset_ticks'):
                if not isinstance(raw.get(field),int): raise ValueError(f'{raw["name"]}: unresolved {field}')
            if not 0<=raw['offset_ticks']<raw['period_ticks']: raise ValueError('Invalid periodic release parameters')
            task=Task(task_id=tid,criticality=Criticality(raw['criticality']),period=raw['period_ticks'],
                       deadline=raw.get('deadline_ticks'),phase=raw['offset_ticks'],
                       priority=tid if raw['criticality']=='hard' else None,
                       max_active_jobs=None if raw['criticality']=='hard' else raw['max_active_jobs'],nodes=nodes)
            if task.is_hard():
                if not isinstance(task.deadline,int) or not 0<task.deadline<=task.period:
                    raise ValueError('Hard deadline must be resolved and constrained')
                task.build_static_analysis()
            self.tasks.append(task)
        self.input_sha256=hashlib.sha256(json.dumps({'config':c,'sources':self.sources},sort_keys=True).encode()).hexdigest()

    @staticmethod
    def _parameters(value):
        return ExecutionParameters(value['execution_upper'],value.get('dpr_upper',0),value.get('rm'),
                                   value.get('execution_lower',value['execution_upper']),
                                   value.get('dpr_lower',value.get('dpr_upper',0)))

    @property
    def hard_tasks(self): return [t for t in self.tasks if t.is_hard()]
    @property
    def soft_tasks(self): return [t for t in self.tasks if t.is_soft()]

    def parameter_builder(self,tasks,mapping,capabilities):
        caps=deepcopy(capabilities)
        for key,definition in self.definitions.items():
            if key not in caps: continue
            for case in definition.get('mapping_dependent_cases',[]):
                tid=key[0]
                ids={value:k for k,value in self.external_ids.items() if k[0]==tid}
                if all(mapping[ids[name]]==rid for name,rid in case['when'].items()):
                    params=dict(caps[key].resource_parameters)
                    params[mapping[key]]=self._parameters(case['parameters'])
                    caps[key]=replace(caps[key],resource_parameters=params)
                    break
        return tasks,caps

    def power_and_activities(self,tasks,platform,unused=None):
        cpu={}; npu={}; profiles={}; activities={}
        for task in tasks:
            for nid,node in task.nodes.items():
                key=f'{task.task_id}:{nid}'; definition=self.definitions[(task.task_id,nid)]
                implementation=definition['implementations'][str(node.mapped_resource)]
                mapping={(t.task_id,i):n.mapped_resource for t in tasks for i,n in t.nodes.items()}
                for case in definition.get('mapping_dependent_cases',[]):
                    tid=task.task_id
                    ids={value:key for key,value in self.external_ids.items() if key[0]==tid}
                    if all(mapping[ids[name]]==rid for name,rid in case['when'].items()):
                        implementation=case['parameters']
                        if 'activity' not in implementation:
                            raise ValueError('Mapping-dependent occupancy requires corresponding activity contract')
                        break
                a=implementation['activity']
                activities[key]=Activity(a['api_ticks'],tuple(map(tuple,a['compute_intervals'])),
                                         a.get('prepare',0),a.get('transition',0),a.get('restore',0))
                if node.node_type is NodeType.FPGA:
                    p=self.config['rp_rm_power'][str(node.mapped_resource)][node.bitstream]
                    profiles[key]=FPGAProfile(p['idle_mw'],p['dynamic_increment_mw'])
                elif node.node_type is NodeType.CPU: cpu[key]=implementation['compute_power_mw']
                else: npu[key]=implementation['compute_power_mw']
        initial={}
        for rid,value in self.config['initial_rp'].items():
            rid=int(rid); profile=None if value['bitstream'] is None else f'initial:{rid}'
            if profile is not None: profiles[profile]=FPGAProfile(value['idle_mw'],0.)
            initial[rid]=InitialRPState(profile,value['idle_mw'])
        return PowerConfiguration(cpu,profiles,initial,0.,npu_dynamic_power_mw=npu,
                 npu_resident_power_mw={int(k):v for k,v in self.config.get('npu_pl_resident_mw',{}).items()}),activities

    def search_power(self):
        power,_=self.power_and_activities(self.hard_tasks,self.platform)
        proxies={}
        for key,definition in self.definitions.items():
            if not self.tasks[key[0]].is_hard(): continue
            table={}
            for rid,value in definition['implementations'].items():
                activity=value['activity']; active=sum(b-a for a,b in activity['compute_intervals'])
                if value['kind']=='fpga':
                    p=self.config['rp_rm_power'][rid][value['rm']]
                    # Same-profile transition proxy: no gap/history estimate.
                    dpr=activity.get('prepare',0)+activity.get('transition',0)+activity.get('restore',0)
                    table[int(rid)]=p['idle_mw']*(activity['api_ticks']+dpr)+p['dynamic_increment_mw']*active
                else: table[int(rid)]=value['compute_power_mw']*active
            proxies[f'{key[0]}:{key[1]}']=table
        return replace(power,local_energy_proxy_uj=proxies)
