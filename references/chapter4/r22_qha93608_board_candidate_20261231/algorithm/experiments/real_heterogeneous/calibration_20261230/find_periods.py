"""Bounded period search: select by energy first, validate RM coverage afterwards."""
import argparse
from copy import deepcopy
from pathlib import Path

from .adapter import ROOT,V2,sha
from experiments.real_heterogeneous.period_joint_screen.core import read,save,write_config,Chapter4Input,Evaluation,facts,key,functions
from experiments.real_heterogeneous.period_joint_screen.dual_soft_comparison import semantic_config,search_with_io_retry
from experiments.real_heterogeneous.pilot_scenarios import reference_mapping
from experiments.real_heterogeneous.eo_priority.runner import csv_rows
from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping

BASE=ROOT/'experiments/real_heterogeneous/output/calibrated_r4_preflight_001/input.json'
OUTPUT=ROOT/'experiments/real_heterogeneous/output/calibrated_r4_period_search_001'
PAIRS=[(15001,45001),(15001,60001),(10001,45001),(10001,60001),(20001,45001),(15001,90001)]
SOFT_PERIODS=[2000,3000,5000,9000,15000]


def configuration(eo,sar,soft=15000):
    base=semantic_config(Chapter4Input(BASE))
    index=0
    for t in base['tasks']:
        if t['criticality']=='hard':
            period=eo if t['name']=='hard_eo' else sar;t.update(period_ticks=period,deadline_ticks=period-1,offset_ticks=0)
        else:
            t.update(period_ticks=soft,offset_ticks=(7300%soft+index*(soft//2))%soft);index+=1
        base['scenario']['tasks'][t['name']].update({k:t[k] for k in ('period_ticks','deadline_ticks','offset_ticks')})
    base['priority_study'].update(eo_deadline_ms=eo-1,soft_period_ms=soft,eo_first=True)
    base['joint_period_study'].update(eo_period_ms=eo,sar_period_ms=sar,eo_deadline_ms=eo-1,sar_deadline_ms=sar-1,
        soft_period_ms=soft,soft_offsets_ms=[7300%soft,(7300%soft+soft//2)%soft])
    base['multiple_soft_study'].update(period_ms=soft,offsets_ms=base['joint_period_study']['soft_offsets_ms'])
    return base


def sid(eo,sar):return f'e{eo}_s{sar}_de{eo-1}_ds{sar-1}'


def maps(model):
    old=read(V2/'candidate_identity.json')['complete_mapping']
    origin={tuple(map(int,k.split(':'))):v for k,v in old.items()}
    base=reference_mapping(model,'cpu_first')
    yield 'TIME_FIRST',reference_mapping(model,'time_first')
    yield 'V2_REEVALUATED',origin
    fft=[k for k,r in sorted(origin.items()) if k[0]==1 and r==10]
    for count in (0,2,3,4,5,6):
        for nms in (False,True):
            m=dict(base)
            for k in fft[:count]:m[k]=10
            if nms:m[(0,7)]=10
            yield f'DIAGNOSTIC_FFT{count}_NMS{int(nms)}',m


def soft_diagnostics(record,model,period_pairs=None):
    rows=[]
    pairs=period_pairs or [(t,t) for t in SOFT_PERIODS]
    for periods in pairs:
        tasks=deepcopy(model.soft_tasks)
        for i,t in enumerate(tasks):
            t.period=periods[i]
            t.phase=(7300%t.period+i*(t.period//2))%t.period if periods[0]==periods[1] else (7300 if i==0 else 14800)%t.period
        choice,_=choose_soft_mapping(record.mapped_tasks,tasks,model.platform,{k:v for k,v in model.capabilities.items() if k[0]>=2})
        funcs=sorted(set(functions(record.mapped_tasks))|set(functions(choice['tasks'])))
        rows.append(dict(soft_periods_ms=list(periods),soft_offsets=[t.phase for t in tasks],nominal_rm_functions=funcs,
            nominal_rm_count=len(funcs),choice=choice['id'],nominal_load={k:float(v) for k,v in choice['loads'].items()},
            npu_offered_load=sum(n.execution_time/t.period for t in [*record.mapped_tasks,*tasks] for n in t.nodes.values() if n.node_type.value=='npu'),
            scope='nominal mapping only, not actual execution evidence'))
    return rows


def asymmetric_screen(output):
    output=Path(output);output.mkdir(parents=True,exist_ok=True)
    rows=[]
    for eo,sar in [(15001,100001),(15001,105001),(15001,110001)]:
        case=output/'cases'/sid(eo,sar);case.mkdir(parents=True,exist_ok=True)
        if not (case/'input.json').exists():write_config(case/'input.json',configuration(eo,sar))
        model=Chapter4Input(case/'input.json');evaluation=Evaluation(model,case/'diagnostics');valid=[];seen=set()
        for label,mapping in maps(model):
            if key(mapping) in seen:continue
            seen.add(key(mapping));r=evaluation(label,mapping)
            if r.rta_schedulable and r.bounds:valid.append(r)
        best=min(valid,key=lambda r:(r.bounds.intersection.upper_mw,key(r.mapping)))
        d=soft_diagnostics(best,model,[(a,b) for a in (480,500,520,550,600) for b in (15000,30000,60000)])
        save(case/'screen.json',dict(best_diagnostic=facts(best,model),soft_diagnostics=d,not_a_completed_qha_search=True))
        rows.append(dict(eo=eo,sar=sar,upper=best.bounds.intersection.upper_mw,nominal_three=[x for x in d if x['nominal_rm_count']>=3]))
        print('ASYMMETRIC SCREEN',eo,sar,'upper',best.bounds.intersection.upper_mw,
            'nominal three',[(x['soft_periods_ms'],x['npu_offered_load']) for x in d if x['nominal_rm_count']>=3],flush=True)
    save(output/'asymmetric_screen.json',rows)


def screen(output=OUTPUT):
    output=Path(output);output.mkdir(parents=True,exist_ok=True)
    manifest=dict(source_input_sha256=sha(BASE),v2_sha256=sha(V2/'SHA256SUMS'),pairs=PAIRS,soft_periods=SOFT_PERIODS,
        criterion='original minimum energy upper first; RM coverage diagnostic only',coverage_constraint=False)
    if (output/'manifest.json').exists() and read(output/'manifest.json')!=__import__('json').loads(__import__('json').dumps(manifest)):
        raise ValueError('Period screen context changed')
    save(output/'manifest.json',manifest);rows=[]
    for i,(eo,sar) in enumerate(PAIRS,1):
        case=output/'cases'/sid(eo,sar);case.mkdir(parents=True,exist_ok=True)
        if not (case/'input.json').exists():write_config(case/'input.json',configuration(eo,sar))
        model=Chapter4Input(case/'input.json');evaluation=Evaluation(model,case/'diagnostics');seen=set();valid=[]
        for label,mapping in maps(model):
            if key(mapping) in seen:continue
            seen.add(key(mapping));r=evaluation(label,mapping);row=dict(case=sid(eo,sar),**facts(r,model,label));rows.append(row)
            if r.rta_schedulable and r.bounds:valid.append(r)
        best=min(valid,key=lambda r:(r.bounds.intersection.upper_mw,key(r.mapping))) if valid else None
        result=dict(case=sid(eo,sar),diagnostic_candidates=len(seen),feasible=len(valid),
            best_diagnostic=facts(best,model) if best else None,
            soft_diagnostics=soft_diagnostics(best,model) if best else [],not_a_completed_qha_search=True)
        save(case/'screen.json',result)
        print(f'[SCREEN {i}/{len(PAIRS)}] EO {eo} SAR {sar} | feasible {len(valid)}/{len(seen)} | '
            f'best {None if best is None else best.bounds.intersection.upper_mw} | '
            f'nominal counts {[r["nominal_rm_count"] for r in result["soft_diagnostics"]]}',flush=True)
        save(output/'diagnostic_candidates.json',rows)
    csv_rows(output/'diagnostic_candidates.csv',rows)


def search(output,eo,sar,seed=91901):
    output=Path(output);case=output/'cases'/sid(eo,sar)
    if not (case/'input.json').exists():raise ValueError('Screen registered case first')
    result=search_with_io_retry(dict(search_unique_budget=384,local_candidate_cap=48,exact_boundaries=200),output,
        sid(eo,sar),'QHA',seed,f'[TARGET QHA {eo}/{sar}]')
    if result['search_unique']!=384:raise ValueError('Must finish the complete candidate budget before checking coverage')
    model=Chapter4Input(case/'input.json');cache=Evaluation(model,Path(result['folder'])/'evaluations')
    m={tuple(map(int,k.split(':'))):v for k,v in result['winner']['mapping'].items()}
    best=cache.cache[key(m)]
    diagnostics=soft_diagnostics(best,model)
    save(case/f'QHA_{seed}_completed_winner.json',dict(search=result,soft_diagnostics=diagnostics,
        selection='minimum original energy upper over all evaluated feasible candidates; no RM-based winner replacement'))
    print('COMPLETED QHA WINNER |',result['winner']['upper_mw'],functions(best.mapped_tasks),
          'Soft nominal counts',[x['nominal_rm_count'] for x in diagnostics],flush=True)
    return result


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--mode',choices=['screen','asymmetric','search'],default='screen')
    p.add_argument('--output',type=Path,default=OUTPUT);p.add_argument('--eo',type=int);p.add_argument('--sar',type=int)
    p.add_argument('--seed',type=int,default=91901);a=p.parse_args()
    if a.mode=='screen':screen(a.output)
    elif a.mode=='asymmetric':asymmetric_screen(a.output)
    else:search(a.output,a.eo,a.sar,a.seed)
