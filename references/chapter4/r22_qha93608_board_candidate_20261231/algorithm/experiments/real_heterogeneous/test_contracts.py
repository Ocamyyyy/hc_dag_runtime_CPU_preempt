"""Named Chapter-4 DAG interface fixtures. Every timing/power is TEST_ONLY."""
from copy import deepcopy


def test_config():
    def cpu(e=4):
        return {str(r):{'kind':'cpu','execution_upper':e,'execution_lower':1,
                       'compute_power_mw':10.,'activity':{'api_ticks':e,'compute_intervals':[[1,e]]}}
                for r in (0,1)}
    def fpga(rid,rm):
        return {str(rid):{'kind':'fpga','rm':rm,'execution_upper':4,'execution_lower':2,
                          'dpr_upper':6,'dpr_lower':3,'activity':{'api_ticks':4,
                          'compute_intervals':[[1,3]],'prepare':2,'transition':3,'restore':1}}}
    npu={'20':{'kind':'npu','execution_upper':5,'execution_lower':2,'compute_power_mw':7.,
               'activity':{'api_ticks':5,'compute_intervals':[[1,4]]}}}
    stages=('S2','S3','S4','S5','S6','S7','S8','S9','S10')
    nodes=[]; edges=[]; previous=[]
    for stage in stages:
        ids=[stage] if stage in ('S4','S8') else [f'{stage}_{b}' for b in range(4)]
        for index,name in enumerate(ids):
            implementations=cpu()
            if stage not in ('S4','S8'):
                implementations.update(fpga(10 if stage in ('S2','S5','S7','S10') else 11,
                                            'FFT' if stage in ('S2','S5','S7','S10') else 'M2'))
            nodes.append({'id':name,'implementations':implementations})
            if len(ids)==1 or len(previous)==1:
                edges.extend([left,name] for left in previous)
            elif previous: edges.append([previous[index],name])
        previous=ids
    sar={'name':'Hard SAR','criticality':'hard','priority':0,'period_ticks':500,'deadline_ticks':500,
         'offset_ticks':0,'nodes':nodes,'edges':edges,'graph_status':'CHAPTER4_TOPOLOGY_TEST_PARAMETERS'}
    eo_nodes=[{'id':name,'implementations':cpu()} for name in
              ('PREPARE','TOP','BOTTOM','MERGE_UPLOAD','NPU','DECODE','NMS')]
    eo_nodes[1]['implementations'].update(fpga(11,'ImageMake'))
    # Explicit sharing rule, not a guess from similarly numbered nodes.
    eo_nodes[2]['implementations']=deepcopy(eo_nodes[1]['implementations'])
    eo_nodes[2]['parameter_sharing']='TOP identical test implementation contract'
    eo_nodes[4]['implementations']=deepcopy(npu)
    eo_nodes[6]['implementations'].update(fpga(10,'NMS'))
    eo={'name':'Hard EO','criticality':'hard','priority':1,'period_ticks':500,'deadline_ticks':500,
        'offset_ticks':10,'nodes':eo_nodes,'edges':[['PREPARE','TOP'],['PREPARE','BOTTOM'],
        ['TOP','MERGE_UPLOAD'],['BOTTOM','MERGE_UPLOAD'],['MERGE_UPLOAD','NPU'],['NPU','DECODE'],['DECODE','NMS']],
        'graph_status':'CHAPTER4_TOPOLOGY_TEST_PARAMETERS'}
    soft_nodes=[{'id':name,'implementations':cpu()} for name in
                ('E0_PREPARE','E1_IMAGEMake','E2_NPU','E3_DECODE','E4_NMS')]
    soft_nodes[1]['implementations'].update(fpga(11,'ImageMake'))
    soft_nodes[2]['implementations']=deepcopy(npu)
    soft_nodes[4]['implementations'].update(fpga(10,'NMS'))
    soft={'name':'Soft EO','criticality':'soft','period_ticks':70,'offset_ticks':20,'deadline_ticks':None,
          'max_active_jobs':3,'nodes':soft_nodes,'edges':[[soft_nodes[i]['id'],soft_nodes[i+1]['id']] for i in range(4)],
          'graph_status':'DAG3_NAMES_AND_CHAPTER4_CHAIN_TEST_PARAMETERS'}
    return {'schema':'chapter4-platform-input-v1','parameter_status':'TEST_ONLY',
        'phase_power_model':'OLD_IDLE_LINEAR_TRANSITION_NEW_IDLE',
        'model_version':'chapter4-api-activity-v1','tick_ns':1000000,
        'sources':[
            {'path':'D:/论文/毕业论文/SJTUThesis/contents/chapter4.tex','required':True},
            {'path':'D:/Workspace/SARTest/DPR_references/DAG2/sar-measurement-20261227/planner_parameters.json','required':True},
            {'path':'D:/Workspace/SARTest/DPR_references/DAG3/soft-eo-khp39sow/graph.json','required':True}],
        'resources':{'cpu':[0,1],'rp':[10,11],'npu':[20],'rec':99,'control_cpu':[2]},
        'initial_rp':{'10':{'bitstream':None,'idle_mw':2.},'11':{'bitstream':None,'idle_mw':2.}},
        'rp_rm_power':{'10':{'FFT':{'idle_mw':3.,'dynamic_increment_mw':4.},'NMS':{'idle_mw':5.,'dynamic_increment_mw':3.}},
                       '11':{'M2':{'idle_mw':6.,'dynamic_increment_mw':4.},'ImageMake':{'idle_mw':4.,'dynamic_increment_mw':3.}}},
        'npu_pl_resident_mw':{'20':1.},'tasks':[sar,eo,soft]}

test_config.__test__=False
