import json
import hashlib
from dataclasses import replace
import pytest
from experiments.real_heterogeneous.inputs import Chapter4Input
from experiments.real_heterogeneous.test_contracts import test_config
from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping
from experiments.real_heterogeneous.algorithm import evaluate_activity_mapping,exact_check


def load(tmp_path):
    config=test_config(); config['sources']=[]
    path=tmp_path/'input.json'; path.write_text(json.dumps(config),encoding='utf-8')
    return Chapter4Input(path,allow_test=True),path


def test_named_dag_capabilities_soft_combinations_and_explicit_test_gate(tmp_path):
    model,path=load(tmp_path)
    assert [len(t.nodes) for t in model.tasks]==[30,7,5]
    assert [len(t.edge_set()) for t in model.tasks]==[32,7,4]
    assert model.platform.cpu_ids()==[0,1]
    with pytest.raises(ValueError,match='Test parameters'):
        Chapter4Input(path)
    caps={key:value for key,value in model.capabilities.items() if key[0]==2}
    best,alternatives=choose_soft_mapping(model.hard_tasks,model.soft_tasks,model.platform,caps)
    assert len(alternatives)==4
    assert best['key']==min(row['key'] for row in alternatives)
    assert all(node.mapped_resource is None for t in best['tasks'] for node in t.cpu_nodes())


def test_named_hard_mapping_activity_cycle_is_covered(tmp_path):
    model,path=load(tmp_path)
    tasks=model.hard_tasks; caps={key:value for key,value in model.capabilities.items() if key[0]<2}
    mapping={key:next((rid for rid,p in cap.resource_parameters.items() if p.bitstream is not None),min(cap.allowed_resources))
             for key,cap in caps.items()}
    record=evaluate_activity_mapping('all_fpga',mapping,tasks,model.platform,caps,model.search_power(),
              activity_builder=model.power_and_activities,parameter_builder=model.parameter_builder)
    assert not record.rta_schedulable and record.status=='RTA_UNPROVEN'
    mapping={key:min(cap.allowed_resources) for key,cap in caps.items()}
    mapping[(0,0)]=10
    mapping[(1,1)]=11
    record=evaluate_activity_mapping('mixed',mapping,tasks,model.platform,caps,model.search_power(),
              activity_builder=model.power_and_activities,parameter_builder=model.parameter_builder)
    assert record.rta_schedulable
    ev,result=exact_check(record,model.platform,record.energy_power,900)
    assert result.status.value=='EXACT'
    assert result.cycle_energy_uj.fpga_reconfiguration_uj>0
    assert result.cycle_energy_uj.fpga_dynamic_increment_uj>0


def test_mapping_dependent_merge_rebuilds_rta_and_activity(tmp_path):
    config=test_config();config['sources']=[]
    config['tasks'][1]['nodes'][3]['mapping_dependent_cases']=[{
        'when':{'TOP':11,'BOTTOM':11},
        'parameters':{'kind':'cpu','execution_upper':7,'execution_lower':1,'compute_power_mw':10.,
                      'activity':{'api_ticks':7,'compute_intervals':[[2,5]]}}}]
    path=tmp_path/'input.json';path.write_text(json.dumps(config),encoding='utf-8')
    model=Chapter4Input(path,allow_test=True)
    caps={key:value for key,value in model.capabilities.items() if key[0]<2}
    mapping={key:min(cap.allowed_resources) for key,cap in caps.items()}
    mapping[(1,1)]=11;mapping[(1,2)]=11
    record=evaluate_activity_mapping('merge',mapping,model.hard_tasks,model.platform,caps,model.search_power(),
                  activity_builder=model.power_and_activities,parameter_builder=model.parameter_builder)
    assert record.mapped_tasks[1].nodes[3].execution_time==7
    assert record.activity_model['1:3'].api_ticks==7
    assert model.hard_tasks[1].nodes[3].execution_time==4


def test_pinned_graph_version_and_topology_are_checked(tmp_path):
    config=test_config();config['sources']=[]
    raw=config['tasks'][1]
    graph={'nodes':[{'id':n['id']} for n in raw['nodes']],'edges':raw['edges']}
    graph_path=tmp_path/'graph.json';graph_path.write_text(json.dumps(graph),encoding='utf-8')
    raw['graph_contract']={'path':str(graph_path),'sha256':hashlib.sha256(graph_path.read_bytes()).hexdigest()}
    path=tmp_path/'input.json';path.write_text(json.dumps(config),encoding='utf-8')
    assert Chapter4Input(path,allow_test=True).sources[-1]['status']=='GRAPH_VERIFIED'
    graph['edges']=graph['edges'][:-1]
    graph_path.write_text(json.dumps(graph),encoding='utf-8')
    with pytest.raises(ValueError,match='version mismatch'):Chapter4Input(path,allow_test=True)
    raw['graph_contract']['sha256']=hashlib.sha256(graph_path.read_bytes()).hexdigest()
    path.write_text(json.dumps(config),encoding='utf-8')
    with pytest.raises(ValueError,match='differs'):Chapter4Input(path,allow_test=True)
