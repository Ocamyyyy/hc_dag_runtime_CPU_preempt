"""Staged expanded scene study, unchanged energy objective and free mapping genes."""
import argparse
from copy import deepcopy
from pathlib import Path
from unittest.mock import patch

from .adapter import ROOT,V2,sha
from .find_periods import configuration,soft_diagnostics
from experiments.real_heterogeneous.period_joint_screen.core import read,save,write_config,Chapter4Input,Evaluation,facts,key,functions
from experiments.real_heterogeneous.pilot_scenarios import reference_mapping
from experiments.real_heterogeneous.eo_priority.runner import csv_rows
from experiments.real_heterogeneous.period_joint_screen.dual_soft_comparison import search_with_io_retry

OUTPUT=ROOT/'experiments/real_heterogeneous/output/calibrated_r4_expanded_scene_001'


def case_name(eo,sar,deadline):return f'e{eo}_s{sar}_de{eo-1}_ds{deadline}'


def input_config(eo,sar,deadline,periods=(15000,15000)):
    c=configuration(eo,sar)
    for t in c['tasks']:
        if t['name']=='hard_sar':t['deadline_ticks']=deadline
        if t['name']=='soft_eo_1':t.update(period_ticks=periods[0],offset_ticks=7300%periods[0])
        if t['name']=='soft_eo_2':t.update(period_ticks=periods[1],offset_ticks=14800%periods[1])
        c['scenario']['tasks'][t['name']].update({k:t[k] for k in ('period_ticks','deadline_ticks','offset_ticks')})
    offsets=[7300%periods[0],14800%periods[1]]
    c['priority_study'].update(soft_period_ms=periods[0] if periods[0]==periods[1] else None,soft_periods_ms=list(periods))
    c['joint_period_study'].update(sar_deadline_ms=deadline,soft_period_ms=None,soft_periods_ms=list(periods),soft_offsets_ms=offsets)
    c['multiple_soft_study'].update(period_ms=None,periods_ms=list(periods),offsets_ms=offsets)
    return c


def implementation_energy(model,impl,rid):
    a=impl['activity'];active=sum(b-a for a,b in a['compute_intervals'])
    if impl['kind']=='cpu':return impl['compute_power_mw']*active/1000
    p=model.config['rp_rm_power'][str(rid)][impl['rm']]
    return p['idle_mw']*a['api_ticks']/1000+p['dynamic_increment_mw']*active/1000


def fft_ladder(model):
    cpu=reference_mapping(model,'cpu_first');gain=[]
    for k,n in model.definitions.items():
        if model.task_names[k[0]]!='hard_sar' or '10' not in n['implementations']:continue
        fp=n['implementations']['10'];old=n['implementations'][str(cpu[k])]
        p=model.config['rp_rm_power']['10'][fp['rm']];a=fp['activity']
        dynamic=p['dynamic_increment_mw']*sum(y-x for x,y in a['compute_intervals'])/1000
        gain.append((-(old['compute_power_mw']*old['execution_upper']/1000-dynamic),k))
    order=[k for _,k in sorted(gain)]
    yield 'CPU_FIRST',cpu
    for count in range(1,len(order)+1):
        m=dict(cpu)
        for k in order[:count]:m[k]=10
        yield f'ENERGY_FFT_PREFIX_{count}',m


def images(model,mapping):
    result=dict(mapping)
    for k,n in model.definitions.items():
        if model.task_names[k[0]]=='hard_eo' and '11' in n['implementations']:result[k]=11
    return result


def m2_variants(model,mapping):
    for stage in ('S3_','S6_','S9_'):
        keys=[k for k,n in model.definitions.items() if model.task_names[k[0]]=='hard_sar' and n['id'].startswith(stage) and '11' in n['implementations']]
        for size in (1,len(keys)):
            value=dict(mapping)
            for k in keys[:size]:value[k]=11
            yield f'M2_{stage}{size}',value


def prepare_case(output,eo,sar,deadline):
    folder=Path(output)/'cases'/case_name(eo,sar,deadline);folder.mkdir(parents=True,exist_ok=True)
    if not (folder/'input.json').exists():write_config(folder/'input.json',input_config(eo,sar,deadline))
    return folder,Chapter4Input(folder/'input.json')


def diagnose(output=OUTPUT):
    output=Path(output);output.mkdir(parents=True,exist_ok=True)
    first,model=prepare_case(output,15001,90001,90000)
    local=[];seen=set()
    for k,n in model.definitions.items():
        if model.task_names[k[0]]!='hard_sar':continue
        fp=[(int(r),v) for r,v in n['implementations'].items() if v['kind']=='fpga']
        for rid,v in fp:
            token=v['parameter_key']
            if token in seen:continue
            seen.add(token);cpu=min((i for i in n['implementations'].values() if i['kind']=='cpu'),key=lambda i:i['execution_upper'])
            power=model.config['rp_rm_power'][str(rid)][v['rm']];a=v['activity']
            dynamic=power['dynamic_increment_mw']*sum(y-x for x,y in a['compute_intervals'])/1000
            local.append(dict(parameter_key=token,rm=v['rm'],cpu_reserved_ms=cpu['execution_upper'],fpga_api_ms=v['execution_upper'],dpr_ms=v['dpr_upper'],
                cpu_compute_mj=implementation_energy(model,cpu,0),fpga_dynamic_mj=dynamic,
                fpga_execution_baseline_mj=power['idle_mw']*v['execution_upper']/1000,
                fpga_execution_total_mj=implementation_energy(model,v,rid),
                same_profile_dpr_proxy_mj=power['idle_mw']*v['dpr_upper']/1000,
                dynamic_alone_minus_cpu_mj=dynamic-implementation_energy(model,cpu,0),
                scope='local diagnostic, not total mapping objective; gap and configuration order remain global'))
    csv_rows(output/'local_rm_energy.csv',local);save(output/'local_rm_energy.json',local)
    pairs=[(15001,90001),(15001,180001),(30001,120001),(30001,180001),(2901,180001)]
    rows=[]
    for index,(eo,sar) in enumerate(pairs,1):
        folder,m=prepare_case(output,eo,sar,sar-1);evaluation=Evaluation(m,folder/'m2_diagnostics')
        ladder=list(fft_ladder(m));bases=[ladder[0],ladder[4],ladder[-1]]
        bases.append(('FFT4_AND_EO_IMAGES',images(m,ladder[4][1])))
        for label,mapping in bases:
            base=evaluation(label,mapping);base_f=facts(base,m)
            rows.append(dict(eo=eo,sar=sar,base=label,variant='BASE',**base_f))
            for variant,changed in m2_variants(m,mapping):
                r=evaluation(label+'_'+variant,changed);x=facts(r,m)
                rows.append(dict(eo=eo,sar=sar,base=label,variant=variant,base_rta=base_f['rta_pass'],base_upper_mw=base_f['upper_mw'],
                    delta_upper_mw=None if x['upper_mw'] is None or base_f['upper_mw'] is None else x['upper_mw']-base_f['upper_mw'],
                    strictly_dominated_by_base=bool(base_f['upper_mw'] is not None and x['lower_mw'] is not None and base_f['upper_mw']<x['lower_mw']),**x))
        print(f'[M2 DIAG {index}/{len(pairs)}] EO {eo} SAR {sar} | completed {len(rows)} evaluations',flush=True)
        save(output/'m2_mapping_diagnostics.json',rows)
    csv_rows(output/'m2_mapping_diagnostics.csv',rows)
    variants=[r for r in rows if r['variant']!='BASE']
    save(output/'m2_summary.json',dict(local_rows=local,coupled_evaluations=len(rows),
        m2_variants=len(variants),m2_rta_pass=sum(r['rta_pass'] is True for r in variants),
        m2_strictly_better_upper=[r for r in variants if r['delta_upper_mw'] is not None and r['delta_upper_mw']<0],
        m2_strictly_dominated=sum(r['strictly_dominated_by_base'] for r in variants),
        global_impossibility_proven=False))
    return rows


def screen(output=OUTPUT):
    output=Path(output);output.mkdir(parents=True,exist_ok=True)
    hard=[]
    for sar in (60001,75001,90001,120001,150001,180001):
        for fraction in (70,100):hard.append((15001,sar,(sar-1)*fraction//100))
    hard += [(eo,sar,sar-1) for eo in (2901,30001) for sar in (90001,150001,180001)]
    # RTA-derived margin probe, not a dense Cartesian product.
    hard += [(15001,95001,95000),(15001,103001,103000)]
    period_pairs=[(a,b) for a in (300,500,720,1000,1500,3000) for b in (30000,60000,120000)]
    period_pairs += [(t,t) for t in (1000,1500,3000,6000,15000)]
    scores=[];scenes=[]
    protocol=dict(hard_cases=hard,soft_period_pairs=period_pairs,coverage_constraint=False,
        baseline='TIME_FIRST',ranking='original Hard-only energy upper; no coverage bonus',
        initializer='energy-best diagnostic mapping, freely mutable, identical for all methods',
        source_v2_sha256=sha(V2/'SHA256SUMS'))
    save(output/'screen_protocol.json',protocol)
    for index,(eo,sar,deadline) in enumerate(hard,1):
        folder,model=prepare_case(output,eo,sar,deadline);evaluation=Evaluation(model,folder/'screen_eval')
        ladder=list(fft_ladder(model));maps=list(ladder)
        maps += [(tag+'_EO_IMAGES',images(model,value)) for tag,value in (ladder[0],ladder[4],ladder[8],ladder[-1])]
        maps += [(f'{tag}_{v}',m) for tag,base in (ladder[4],ladder[8]) for v,m in m2_variants(model,base) if v.startswith('M2_S6_1')]
        valid=[];seen=set();baseline=None
        for label,mapping in maps:
            if key(mapping) in seen:continue
            seen.add(key(mapping));r=evaluation(label,mapping);f=facts(r,model,label);scores.append(dict(case=folder.name,**f))
            if label=='CPU_FIRST':baseline=f
            if r.rta_schedulable and r.bounds:valid.append(r)
        if not valid:
            save(folder/'screen_result.json',dict(status='NO_RTA_PROVEN_DIAGNOSTIC'));continue
        best=min(valid,key=lambda r:(r.bounds.intersection.upper_mw,key(r.mapping)));f=facts(best,model)
        diag=soft_diagnostics(best,model,period_pairs)
        for d in diag:
            bl=baseline['lower_mw'];bu=baseline['upper_mw']
            lo=best.bounds.intersection.lower_mw;hi=best.bounds.intersection.upper_mw
            scenes.append(dict(case=folder.name,eo=eo,sar=sar,deadline=deadline,fast=d['soft_periods_ms'][0],slow=d['soft_periods_ms'][1],
                offsets=d['soft_offsets'],upper_mw=hi,lower_mw=lo,baseline_lower=bl,baseline_upper=bu,
                savings_guaranteed_percent=None if bl is None else 100*(1-hi/bl),
                savings_possible_percent=None if bu is None else 100*(1-lo/bu),
                hard_response=f['response_ms'],nominal_rm_count=d['nominal_rm_count'],nominal_functions=d['nominal_rm_functions'],
                nominal_load=d['nominal_load'],npu_load=d['npu_offered_load'],mapping_id=f['mapping_id'],
                potential=d['nominal_rm_count']>=3,full_search_completed=False))
        save(folder/'screen_result.json',dict(status='DIAGNOSTIC_ONLY',best=f,baseline=baseline,soft_diagnostics=diag))
        print(f'[EXPANDED SCREEN {index}/{len(hard)}] EO {eo} SAR {sar} D {deadline} | best U {f["upper_mw"]} | '
            f'nominal max RM {max(d["nominal_rm_count"] for d in diag)}',flush=True)
        save(output/'screen_scenes.json',scenes);save(output/'screen_mapping_scores.json',scores)
    csv_rows(output/'screen_scenes.csv',scenes);csv_rows(output/'screen_mapping_scores.csv',scores)
    eligible=[r for r in scenes if r['potential']]
    eligible.sort(key=lambda r:(-r['nominal_rm_count'],-(r['savings_guaranteed_percent'] or -1e9),r['npu_load'],r['fast']))
    save(output/'ranked_potential.json',eligible)
    return scenes


def bounded_search(output,case_id,fast,slow,*,budget=64,seed=92001):
    output=Path(output);screened=read(output/'cases'/case_id/'screen_result.json')
    source=Chapter4Input(output/'cases'/case_id/'input.json')
    eo=source.hard_tasks[0].period;sar=source.hard_tasks[1].period;deadline=source.hard_tasks[1].deadline
    base=output/f'target_{case_id}_f{fast}_l{slow}';case=base/'cases'/case_id;case.mkdir(parents=True,exist_ok=True)
    if not (case/'input.json').exists():write_config(case/'input.json',input_config(eo,sar,deadline,(fast,slow)))
    reference=screened['best'];mapping={tuple(map(int,k.split(':'))):v for k,v in reference['mapping'].items()}
    save(base/'common_initialization.json',dict(mapping=reference['mapping'],selection='lowest original energy upper in preregistered diagnostics',
        identical_for_all_methods=True,locked_genes=False,initial_upper_mw=reference['upper_mw']))
    import experiments.real_heterogeneous.period_joint_screen.runner as engine
    original=engine.references
    with patch.object(engine,'references',lambda m:original(m)+[('COMMON_ENERGY_REFERENCE',dict(mapping))]):
        result=search_with_io_retry(dict(search_unique_budget=budget,local_candidate_cap=48,exact_boundaries=200),base,case_id,'QHA',seed,f'[TARGET {budget}]')
    if result['search_unique']!=budget:raise ValueError('Search did not complete declared budget')
    final=result['winner'];model=Chapter4Input(case/'input.json');evaluation=Evaluation(model,Path(result['folder'])/'evaluations')
    actual={tuple(map(int,k.split(':'))):v for k,v in final['mapping'].items()};record=evaluation.cache[key(actual)]
    from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping
    choice,_=choose_soft_mapping(record.mapped_tasks,model.soft_tasks,model.platform,{k:v for k,v in model.capabilities.items() if k[0]>=2})
    funcs=sorted(set(functions(record.mapped_tasks))|set(functions(choice['tasks'])))
    summary=dict(search=result,initial_upper_mw=reference['upper_mw'],final_upper_mw=final['upper_mw'],
        search_improvement_mw=reference['upper_mw']-final['upper_mw'],nominal_functions=funcs,
        winner_rule='all evaluated RTA-proven candidates, original energy upper, no coverage filtering',
        full_384_completed=budget==384)
    save(base/f'search_b{budget}.json',summary);print('TARGET COMPLETE',budget,final['upper_mw'],funcs,flush=True)
    return base,summary


def four_rm_coupling(output=OUTPUT):
    """Finite four-RM diagnostic pool, never a restriction on final search genes."""
    output=Path(output);rows=[];summary=[]
    contexts=[(25001,120001),(25001,180001),(30001,120001),(30001,180001)]
    for index,(eo,sar) in enumerate(contexts,1):
        folder,model=prepare_case(output,eo,sar,sar-1)
        evaluation=Evaluation(model,folder/'four_rm_coupling');ladder=list(fft_ladder(model))
        refs=[];four=[]
        for label,mapping in ladder:
            r=evaluation(label,mapping)
            if r.rta_schedulable and r.bounds:refs.append(r)
        reference=min(refs,key=lambda r:r.bounds.intersection.upper_mw)
        # EO ImageMake and NMS plus SAR FFT/M2, single and grouped M2 choices.
        for count in (4,8,12,16):
            for variant,mapping in m2_variants(model,ladder[count][1]):
                mapping=images(model,mapping);mapping[(0,7)]=10
                label=f'FFT{count}_{variant}_EO_IMAGE_NMS';r=evaluation(label,mapping);f=facts(r,model,label)
                f.update(eo=eo,sar=sar,reference_lower_mw=reference.bounds.intersection.lower_mw,
                         reference_upper_mw=reference.bounds.intersection.upper_mw,
                         strictly_dominated_by_reference=bool(r.bounds and reference.bounds.intersection.upper_mw<r.bounds.intersection.lower_mw))
                rows.append(f)
                if r.rta_schedulable and r.bounds:four.append(r)
        best=min(four,key=lambda r:r.bounds.intersection.upper_mw) if four else None
        summary.append(dict(eo=eo,sar=sar,evaluated=24,rta_pass=len(four),
            best_four_upper_mw=best.bounds.intersection.upper_mw if best else None,
            reference_upper_mw=reference.bounds.intersection.upper_mw,
            reference_scope='minimum energy upper over FFT prefix reference pool, not a global optimum'))
        save(output/'four_rm_coupling.json',rows);save(output/'four_rm_coupling_summary.json',summary)
        print(f'[FOUR RM COUPLING {index}/4] EO {eo} SAR {sar} | RTA {len(four)}/24 | '
              f'four U {None if best is None else best.bounds.intersection.upper_mw} | reference U {reference.bounds.intersection.upper_mw}',flush=True)
    csv_rows(output/'four_rm_coupling.csv',rows)
    return summary


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--mode',choices=['diagnose','screen','coupling','search'],default='diagnose')
    p.add_argument('--output',type=Path,default=OUTPUT);p.add_argument('--case');p.add_argument('--fast',type=int);p.add_argument('--slow',type=int)
    p.add_argument('--budget',type=int,default=64);p.add_argument('--seed',type=int,default=92001);a=p.parse_args()
    if a.mode=='diagnose':diagnose(a.output)
    elif a.mode=='screen':screen(a.output)
    elif a.mode=='coupling':four_rm_coupling(a.output)
    else:bounded_search(a.output,a.case,a.fast,a.slow,budget=a.budget,seed=a.seed)
