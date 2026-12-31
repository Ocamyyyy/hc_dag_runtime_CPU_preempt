"""Bound/RTA reference screening, with explicit unresolved Backend safety gates."""
from copy import deepcopy
from pathlib import Path

from .parameters import OUT as SOURCES,sha
from experiments.real_heterogeneous.period_joint_screen.core import read,save,write_config,Chapter4Input,Evaluation,facts,key
from experiments.real_heterogeneous.period_joint_screen.dual_soft_comparison import semantic_config
from experiments.real_heterogeneous.calibration_20261230.expanded_scene_search import fft_ladder,images,m2_variants
from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping
from experiments.real_heterogeneous.eo_priority.runner import csv_rows

OUT=SOURCES.parent/'r22_preparation_003'


def config(base,eo,sar,sd,soft=(15000,60000),offset=(7300,14800)):
    c=deepcopy(base)
    for t in c['tasks']:
        if t['name']=='hard_eo':t.update(period_ticks=eo,deadline_ticks=eo-1,offset_ticks=0)
        if t['name']=='hard_sar':t.update(period_ticks=sar,deadline_ticks=sd,offset_ticks=0)
        if t['name'].startswith('soft_eo_'):
            j=int(t['name'][-1])-1;t.update(period_ticks=soft[j],offset_ticks=offset[j]%soft[j])
        c['scenario']['tasks'][t['name']].update({k:t[k] for k in ('period_ticks','deadline_ticks','offset_ticks')})
    c['r22_scene']=dict(eo_period=eo,sar_period=sar,sar_deadline=sd,soft_periods=list(soft),soft_offsets=list(offset),
        hard_priority='EO_FIRST',coverage_constraint=False,stage='REFERENCE_SCREEN_NOT_SEARCH_WINNER')
    return c


def references(model):
    ladder=list(fft_ladder(model));pool=list(ladder)
    for label,m in (ladder[0],ladder[4],ladder[8],ladder[-1]):
        pool.append((label+'_HARD_IMAGES',images(model,m)))
    for label,m in (ladder[0],ladder[4]):
        pool.extend((label+'_'+tag,v) for tag,v in m2_variants(model,m) if tag.endswith('_1'))
    seen=set()
    for name,m in pool:
        if key(m) not in seen:seen.add(key(m));yield name,m


def resource_gate():
    return dict(status='NOT_DEPLOYMENT_CERTIFIED',
        independent_resource_rta_covers_global_domain=False,
        python_actual_feedback_matches_cpp=False,
        missing=['global shared-device blocking bound integrated with path RTA and admission',
                 'event-time completion feedback, phase-settled debit/reclaim and suspension recovery parity',
                 'certified CPU checkpoint/system/DDR waiting envelopes'],
        stage_handoff_not_generic_parallelism=True,
        block_formal_30_searches=True,block_deployment_freeze=True)


def screen(out=OUT):
    out=Path(out);base=semantic_config(Chapter4Input(out/'r22_parameter_review/input_A.json'))
    cases=[];scores=[];softrows=[]
    # Predeclared small neighborhoods around measured EO60/SAR180 and the
    # previous joint scene, rather than a huge Cartesian product.
    contexts=[(60001,180001,180000),(60001,150001,150000),(45001,150001,135000),
        (30001,120001,120000),(30001,90001,90000),(15001,90001,90000),
        (15001,75001,75000),(45001,180001,162000)]
    softpairs=[(9000,30000),(15000,60000),(30000,60000),(9000,60000)]
    for index,(eo,sar,deadline) in enumerate(contexts,1):
        folder=out/'scene_screen'/f'e{eo}_s{sar}_d{deadline}';folder.mkdir(parents=True,exist_ok=True)
        if not (folder/'input.json').exists():write_config(folder/'input.json',config(base,eo,sar,deadline))
        model=Chapter4Input(folder/'input.json');ev=Evaluation(model,folder/'eval');valid=[]
        for name,m in references(model):
            r=ev(name,m);f=facts(r,model,name);scores.append(dict(case=folder.name,**f))
            if r.rta_schedulable and r.bounds:valid.append((r,f))
        if not valid:
            cases.append(dict(case=folder.name,status='NO_RTA_PROVEN_REFERENCE'));continue
        winner,wf=min(valid,key=lambda z:z[0].bounds.intersection.upper_mw)
        baseline=next(z for z in valid if z[1]['label']=='CPU_FIRST')
        candidate_soft=[]
        for fast,slow in softpairs:
            tasks=deepcopy(model.soft_tasks)
            for i,t in enumerate(tasks):t.period=(fast,slow)[i];t.phase=(7300,14800)[i]%t.period
            choice,_=choose_soft_mapping(winner.mapped_tasks,tasks,model.platform,
                {k:v for k,v in model.capabilities.items() if k[0]>=len(model.hard_tasks)})
            functions=sorted({n.bitstream for t in [*winner.mapped_tasks,*choice['tasks']] for n in t.nodes.values() if n.is_fpga()})
            shared=sum(n.occupancy_time()/t.period for t in [*winner.mapped_tasks,*choice['tasks']]
                       for n in t.nodes.values() if not n.is_cpu())
            npu=sum(n.execution_time/t.period for t in [*winner.mapped_tasks,*choice['tasks']]
                    for n in t.nodes.values() if n.node_type.value=='npu')
            row=dict(case=folder.name,soft_periods=[fast,slow],soft_offsets=[t.phase for t in tasks],
                soft_choice=choice['id'],nominal_functions=functions,nominal_rm_count=len(functions),
                shared_reserved_load=shared,npu_reserved_load=npu,soft_loads={k:float(v) for k,v in choice['loads'].items()},
                deployment_gate=resource_gate()['status'],soft_wait_verified=False,
                candidate_for_conditional_search=len(functions)>=3 and shared<.9)
            softrows.append(row);candidate_soft.append(row)
        result=dict(case=folder.name,best_reference=wf,baseline=baseline[1],
            savings_lower_percent=100*(1-wf['upper_mw']/baseline[1]['lower_mw']),
            savings_upper_percent=100*(1-wf['lower_mw']/baseline[1]['upper_mw']),
            backend_rta_status='PENDING_SHARED_DOMAIN_ANALYSIS',
            recommendation=None,eligible_for_formal_30=False,
            conditional_three_rm_references=sum(x['candidate_for_conditional_search'] for x in candidate_soft),
            min_path_margin_ratio=min((t.deadline-wf['response_ms'][model.task_names[t.task_id]])/t.deadline for t in model.hard_tasks))
        save(folder/'result.json',result);cases.append(result)
        print(f'[R22 REFERENCE {index}/{len(contexts)}] {folder.name} | Best {wf["upper_mw"]:.6f} | '
            f'RTA references {len(valid)}/{len(list(references(model)))} | possible3RM {result["conditional_three_rm_references"]} | Backend PENDING',flush=True)
        save(out/'scene_screen.json',dict(cases=cases,candidates=scores,soft_scenarios=softrows))
    csv_rows(out/'candidate_scenes.csv',cases);csv_rows(out/'reference_mappings.csv',scores);csv_rows(out/'soft_scene_choices.csv',softrows)
    save(out/'resource_and_runtime_gates.json',resource_gate())
    return cases


if __name__=='__main__':
    import argparse
    p=argparse.ArgumentParser();p.add_argument('--dry-run',action='store_true');p.add_argument('--output',type=Path,default=OUT)
    a=p.parse_args()
    if a.dry_run:
        model=Chapter4Input(a.output/'r22_parameter_review/input_A.json')
        print('DRY RUN: 8 Hard scenes; 27 reference mappings/scene; 4 Soft pairs/scene; no search384 or formal30')
        print('Parameter SHA:',sha(a.output/'r22_parameter_review/input_A.json'))
        print(resource_gate())
    else:screen(a.output)
