"""Small staged joint-period screen. No coverage constraints in evaluation."""
import argparse
from itertools import product,islice
import json
from math import lcm
from pathlib import Path
import pickle
from time import perf_counter

from experiments.joint_energy_mapping_optimization.batch_suite.qha_search import run_mapping_search
from experiments.real_heterogeneous.inputs import Chapter4Input
from experiments.real_heterogeneous.pilot_scenarios import read,save,write_config
from experiments.real_heterogeneous.eo_priority.runner import csv_rows,progress,trace_metrics,interface_for
from experiments.real_heterogeneous.eo_priority.metrics import components,assert_cycle_components
from experiments.real_heterogeneous.algorithm import exact_check,physical_cycle_result
from experiments.real_heterogeneous.soft_mapping import choose_soft_mapping
from experiments.real_heterogeneous.pilot_validation import mixed_trace
from .core import scene,references,Evaluation,facts,local_maps,key,functions

HARD_THREE={(10,'FFT'),(10,'NMS'),(11,'M2')}
FOUR=HARD_THREE|{(11,'ImageMake')}
IMAGE_THREE={(10,'FFT'),(10,'NMS'),(11,'ImageMake')}


def name(eo,sar,de=None,ds=None):
    return f'e{eo}_s{sar}_de{eo if de is None else de}_ds{sar if ds is None else ds}'


def validate(config):
    if config.get('coverage_constraint') is not False:raise ValueError('This study must be unconstrained')
    if config['screen_deadline_rule']!='D_EQUALS_T':raise ValueError('Unknown initial deadline rule')
    for e,s in product(config['eo_periods_ms'],config['sar_periods_ms']):scene(e,s)
    if config['search_unique_budget']<8 or config['local_candidate_cap']<4:raise ValueError('Insufficient declared seed budget')


def screen(config,output):
    validate(config);output.mkdir(parents=True,exist_ok=True)
    rows=[];started=perf_counter();pairs=list(product(config['eo_periods_ms'],config['sar_periods_ms']))
    for i,(eo,sar) in enumerate(pairs,1):
        sid=name(eo,sar);folder=output/'cases'/sid;folder.mkdir(parents=True,exist_ok=True)
        path=folder/'input.json'
        if not path.exists():write_config(path,scene(eo,sar))
        model=Chapter4Input(path);evaluator=Evaluation(model,folder/'references');case=[]
        for label,mapping in references(model):
            record=evaluator(label,mapping)
            row=dict(scene=sid,eo_ms=eo,sar_ms=sar,hyperperiod_ms=lcm(eo,sar),**facts(record,model,label))
            rows.append(row);case.append(row)
        save(folder/'screen.json',case)
        print(f'[SCREEN {i:02d}/{len(pairs):02d}] EO {eo} SAR {sar} | '
              f'RTA {sum(r["rta_pass"] is True for r in case)}/4 | M2 feasible '
              f'{sum(r["rta_pass"] is True and r["has_m2"] for r in case)}',flush=True)
        save(output/'screen.json',rows)
    csv_rows(output/'screen.csv',rows)
    save(output/'screen_summary.json',dict(pairs=len(pairs),reference_evaluations=len(rows),
        rta_pass=sum(r['rta_pass'] is True for r in rows),errors=sum(r['rta_pass'] is None for r in rows),
        seconds=perf_counter()-started,hyperperiod_jobs_expanded=False))
    return rows


def ranked_scenes(rows,limit):
    grouped={}
    for row in rows:grouped.setdefault(row['scene'],[]).append(row)
    ranking=[]
    for sid,case in grouped.items():
        valid=[r for r in case if r['rta_pass'] and r['upper_mw'] is not None]
        m2=[r for r in valid if r['has_m2']]
        if not m2:continue
        other=[r for r in valid if not r['has_m2']]
        gap=min(r['upper_mw'] for r in m2)-(min(r['upper_mw'] for r in other) if other else min(r['upper_mw'] for r in m2))
        ranking.append(dict(scene=sid,m2_upper_gap_mw=gap,
            cpu_pressure=max(r['cpu_cluster_mean_load'] for r in valid),eo_ms=case[0]['eo_ms'],sar_ms=case[0]['sar_ms']))
    # Analytic candidate competitiveness first, then actual template CPU demand.
    # No measured trace or finite energy is consulted.
    return sorted(ranking,key=lambda r:(r['m2_upper_gap_mw'],-r['cpu_pressure'],r['eo_ms'],r['sar_ms']))[:limit]


def search_one(config,output,sid,*,budget=None,method=None,seed=None,run_label=None):
    budget=budget or config['search_unique_budget'];method=method or config['method'];seed=seed or config['search_seed']
    case=output/'cases'/sid;model=Chapter4Input(case/'input.json')
    local=Evaluation(model,case/'local')
    for label,mapping in islice(local_maps(model,references(model)),config['local_candidate_cap']):local(label,mapping)
    valid=[r for r in local.cache.values() if r.bounds is not None and r.rta_schedulable]
    initial=references(model)
    for tag,pool in (('LOCAL_BEST',valid),('LOCAL_BEST_M2',[r for r in valid if (11,'M2') in functions(r.mapped_tasks)])):
        if pool:initial.append((tag,min(pool,key=lambda r:r.bounds.intersection.upper_mw).mapping))
    seeds=[];seen=set()
    for label,mapping in initial:
        if key(mapping) not in seen:seeds.append((label,mapping));seen.add(key(mapping))
    folder=output/'search'/sid/f'{method}_s{seed}_b{budget}';folder.mkdir(parents=True,exist_ok=True)
    context=dict(input_sha256=model.input_sha256,method=method,seed=seed,budget=budget,coverage_constraint=False,
        local_candidate_cap=config['local_candidate_cap'],initials=[{'label':n,'mapping':[[*k,v] for k,v in sorted(m.items())]} for n,m in seeds],
        evaluation_context=local.context,population=16,iterations=12,phase_iterations=1,elitism_ratio=.125,
        operators=['LLH1','LLH2','LLH4','LLH5'],operator_selection='fixed_uniform')
    if (folder/'manifest.json').exists() and read(folder/'manifest.json')!=context:raise ValueError('Search resume context changed')
    save(folder/'manifest.json',context)
    if (folder/'summary.json').exists():
        print(f'[SEARCH] SKIP {sid} {method} {seed} budget{budget}',flush=True)
        return read(folder/'summary.json')
    evaluator=Evaluation(model,folder/'evaluations')
    if not evaluator.cache:evaluator.cache.update(local.cache)
    started=perf_counter();label=run_label or f'[SEARCH {sid} {method} b{budget}]'
    print(f'{label} START | common local {len(local.cache)} | initial {len(seeds)}',flush=True)
    result=run_mapping_search(method,model.hard_tasks,model.platform,
        {k:v for k,v in model.capabilities.items() if model.tasks[k[0]].is_hard()},model.search_power(),seeds[0][1],
        evaluator,seed=seed,unique_budget=budget,population_size=16,iterations=12,phase_iterations=1,elitism_ratio=.125,
        max_attempts=budget*100,operator_names=('LLH1','LLH2','LLH4','LLH5'),operator_selection_mode='fixed',
        additional_initial_mappings=tuple(m for _,m in seeds[1:]),progress_interval=16,
        progress_callback=lambda e:progress(label,e))
    rows=[facts(r,model) for r in evaluator.cache.values()];save(folder/'candidates.json',rows);csv_rows(folder/'candidates.csv',rows)
    csv_rows(folder/'generations.csv',result.generation_statistics);csv_rows(folder/'incumbent.csv',result.incumbent_trajectory)
    eligible=[r for r in evaluator.cache.values() if r.rta_schedulable and r.bounds is not None]
    summary=dict(scene=sid,folder=str(folder),method=method,seed=seed,search_budget=budget,
        search_unique=result.unique_candidates,common_local_unique=len(local.cache),
        total_distinct_evaluated=len(evaluator.cache),new_rta_calls=evaluator.new,cache_hits=evaluator.hits,
        seconds=perf_counter()-started,status='NO_RTA_PROVEN_MAPPING',winner=None)
    if not eligible and any(r.rta_schedulable for r in evaluator.cache.values()):
        summary['status']='ENERGY_PENDING_NO_RANKABLE_UPPER'
    if eligible:
        winner=min(eligible,key=lambda r:(r.bounds.intersection.upper_mw,tuple(sorted(r.mapping.items()))))
        summary.update(status='BOUND_ONLY',winner=facts(winner,model))
        m2=[r for r in eligible if (11,'M2') in functions(r.mapped_tasks)]
        other=[r for r in eligible if (11,'M2') not in functions(r.mapped_tasks)]
        summary['best_m2']=facts(min(m2,key=lambda r:r.bounds.intersection.upper_mw),model) if m2 else None
        summary['best_without_m2']=facts(min(other,key=lambda r:r.bounds.intersection.upper_mw),model) if other else None
        state_path=folder/'energy_state.pkl';remaining=config['exact_boundaries']
        if state_path.exists():
            from experiments.budgeted_long_term_energy.evaluator import BudgetedEvaluator
            remaining=max(0,remaining-BudgetedEvaluator.load(state_path).processed_boundaries)
        state,cycle=exact_check(winner,model.platform,winner.energy_power,remaining,
            checkpoint_path=state_path if state_path.exists() else None)
        state.save(folder/'energy_state.pkl');physical=physical_cycle_result(cycle,model.config['tick_ns'])
        details=components(winner);assert_cycle_components(details,physical)
        summary.update(status=cycle.status.value,cycle=physical,kH=cycle.cycle_k_h,
                       processed_boundaries=cycle.processed_boundaries)
        save(folder/'energy_components.json',details)
    save(folder/'summary.json',summary)
    print(f'{label} COMPLETE | all distinct {summary["total_distinct_evaluated"]} | '
          f'{summary["status"]} | M2 winner {bool(summary["winner"] and summary["winner"]["has_m2"])}',flush=True)
    return summary


def search(config,output,*,scenes=None,budget=None):
    ranked=ranked_scenes(read(output/'screen.json'),config['max_search_scenes'])
    save(output/'ranked_scenes.json',ranked)
    targets=scenes or [r['scene'] for r in ranked]
    rows=[search_one(config,output,sid,budget=budget) for sid in targets]
    path=output/('search_summary.json' if budget is None else f'search_summary_b{budget}.json')
    save(path,rows);return rows


def refine(config,output,sid,eo_deadline,sar_deadlines):
    base=read(output/'cases'/sid/'input.json')['joint_period_study'];rows=[]
    for deadline in sar_deadlines:
        target=name(base['eo_period_ms'],base['sar_period_ms'],eo_deadline,deadline)
        folder=output/'cases'/target;folder.mkdir(parents=True,exist_ok=True);path=folder/'input.json'
        if not path.exists():write_config(path,scene(base['eo_period_ms'],base['sar_period_ms'],
            eo_deadline=eo_deadline,sar_deadline=deadline))
        model=Chapter4Input(path);evaluator=Evaluation(model,folder/'references')
        case=[]
        for label,mapping in references(model):
            item=dict(scene=target,**facts(evaluator(label,mapping),model,label));rows.append(item);case.append(item)
        save(folder/'deadline_screen.json',case)
        print(f'[DEADLINE] {target} | RTA {sum(r["rta_pass"] is True for r in rows if r["scene"]==target)}/4',flush=True)
    combined=[r for path in sorted((output/'cases').glob('*/deadline_screen.json')) for r in read(path)]
    save(output/'deadline_screen.json',combined);csv_rows(output/'deadline_screen.csv',combined)
    return rows


def soft(config,output,*,search_summary='search_summary.json'):
    offers=[];rows=[]
    stem='soft_nominal' if search_summary=='search_summary.json' else 'soft_nominal_'+Path(search_summary).stem
    def persist():
        save(output/f'{stem}.json',rows);csv_rows(output/f'{stem}.csv',rows)
    for result in read(output/search_summary):
        if not result['winner'] or not {(10,'FFT'),(10,'NMS')}<=set(map(tuple,result['winner']['hard_functions'])):continue
        sid=result['scene'];source=output/'cases'/sid/'input.json';base=read(source)['joint_period_study']
        for period,offset in product(config['soft_periods_ms'],config['soft_offsets_ms']):
            folder=output/'soft'/sid/f'{period}_{offset}';folder.mkdir(parents=True,exist_ok=True)
            path=folder/'input.json'
            write_config(path,scene(base['eo_period_ms'],base['sar_period_ms'],eo_deadline=base['eo_deadline_ms'],
                sar_deadline=base['sar_deadline_ms'],soft=period,offset=offset))
            model=Chapter4Input(path)
            evaluation=Evaluation(Chapter4Input(source),Path(result['folder'])/'evaluations')
            winner=evaluation.cache[key({tuple(map(int,k.split(':'))):v for k,v in result['winner']['mapping'].items()})]
            choice,alternatives=choose_soft_mapping(winner.mapped_tasks,model.soft_tasks,model.platform,
                {k:v for k,v in model.capabilities.items() if model.tasks[k[0]].is_soft()})
            union=set(functions([*winner.mapped_tasks,*choice['tasks']]))
            covered=FOUR<=union;image=IMAGE_THREE<=union
            row=dict(scene=sid,search_folder=result['folder'],soft_period_ms=period,soft_offset_ms=offset,
                choice_id=choice['id'],nominal_four_rm=covered,nominal_image_fallback=image,
                status='NOMINAL_ONLY',used_for_energy_feedback=False)
            rows.append(row)
            if covered or image:offers.append((0 if covered else 1,offset!=7300,-period,sid,folder,model,winner,result,row))
    persist()
    for i,(_,_,_,sid,folder,model,winner,result,row) in enumerate(sorted(offers,key=lambda x:x[:4])[:config['max_trace_scenes']],1):
        plan=dict(runtime_ticks=config['runtime_ticks'],runtime_wall_seconds=config['runtime_wall_seconds'],
                  search_summary=search_summary,winner_mapping_id=result['winner']['mapping_id'],
                  soft_period_ms=row['soft_period_ms'],soft_offset_ms=row['soft_offset_ms'])
        if (folder/'trace_plan.json').exists() and read(folder/'trace_plan.json')!=plan:
            raise ValueError('Existing trace plan differs; never reinterpret an old window')
        save(folder/'trace_plan.json',plan)
        if (folder/'mixed_runtime.json').exists():m=read(folder/'mixed_runtime.json')
        else:
            print(f'[TRACE {i}/{min(len(offers),config["max_trace_scenes"])}] {sid} T{row["soft_period_ms"]} O{row["soft_offset_ms"]}',flush=True)
            m,choice=mixed_trace(winner,model,folder,config['runtime_ticks'],wall_seconds=config['runtime_wall_seconds'],
                progress_callback=lambda e:print(f'[TRACE {i}] Tick {e["ticks"]}/{e["target"]} | Hard {e["hard_completed"]} Soft {e["soft_completed"]}',flush=True))
            m=trace_metrics(folder,model)
            save(folder/'runtime_interface.json',interface_for(winner,model,choice,result['cycle'],selection={
                'objective':'BOUND_UPPER','coverage_constraint':False,'search_seed':result['seed'],
                'search_budget':result['search_budget'],'initial_candidates_include_legal_m2':True,
                'winner_replaced_by_coverage':False,'global_optimum_proven':False}))
        base_valid=(m['ticks']>=m['requested_ticks'] and not m['hard_misses'] and {0,1}<={j['task_id'] for j in m['hard_completions']}
                    and bool(m['soft_completions']))
        valid=base_valid and all(m['rm_compute_instances_started'].get(r,0)>0 for r in ('FFT','NMS','M2','ImageMake')) and all(m['rm_switches_between_compute_instances'].get(str(r),0)>0 for r in (10,11))
        fallback=base_valid and all(m['rm_compute_instances_started'].get(r,0)>0 for r in ('FFT','NMS','ImageMake')) and any(m['rm_switches_between_compute_instances'].get(str(r),0)>0 for r in (10,11))
        row.update(status='ACTUAL_FOUR_RM_PASS' if valid else 'ACTUAL_IMAGE_FALLBACK_PASS' if fallback else 'TRACE_REQUIREMENTS_NOT_CONFIRMED',
            ticks=m['ticks'],requested_ticks=m['requested_ticks'],actual_rm=m['rm_compute_instances_started'],
            switches=m['rm_switches_between_compute_instances'],hard_misses=len(m['hard_misses']),
            soft_completed=len(m['soft_completions']),soft_reuse=m['soft_reuse_batches'])
        persist()
    return rows


def report(output):
    screen_rows=read(output/'screen.json')
    search_rows=[r for path in sorted(output.glob('search_summary*.json')) for r in read(path)]
    soft_rows=[r for path in sorted(output.glob('soft_nominal*.json')) for r in read(path)]
    found=[r for r in soft_rows if r['status']=='ACTUAL_FOUR_RM_PASS']
    fallback=[r for r in soft_rows if r['status']=='ACTUAL_IMAGE_FALLBACK_PASS']
    accepted=found or fallback
    selected=min(accepted,key=lambda r:(r['soft_offset_ms']!=7300,-r['soft_period_ms'],r['scene'])) if accepted else None
    unique={};cache_records=0
    paths=[*output.glob('cases/*/references/candidate_cache.pkl'),*output.glob('cases/*/local/candidate_cache.pkl'),
           *output.glob('search/*/*/evaluations/candidate_cache.pkl')]
    for path in paths:
        data=pickle.loads(path.read_bytes());cache_records+=len(data['records'])
        for k,r in data['records'].items():unique[(data['context']['input_sha256'],k)]=r.rta_schedulable
    value=dict(status='FOUND_FOUR_RM_WITHIN_BOUNDED_SCREEN' if found else 'FOUND_IMAGE_FALLBACK' if fallback else 'NOT_CONFIRMED_WITHIN_BUDGET',
        screen_reference_evaluations=len(screen_rows),selected_searches=len(search_rows),actual_four_rm_scenes=found,
        actual_image_fallback_scenes=fallback,
        selected=selected,search_unique_evaluations=sum(r['search_unique'] for r in search_rows),
        distinct_input_mapping_pairs=len(unique),saved_cache_records_including_copies=cache_records,
        incomplete_windows=[r for r in soft_rows if r.get('ticks',0)<r.get('requested_ticks',0)],
        no_nonexistence_proof=True,no_coverage_constraints=True,all_failed_cases_retained=True)
    save(output/'recommendation.json',value)
    csv_rows(output/'targeted_searches.csv',[{k:v for k,v in r.items() if k not in ('winner','best_m2','best_without_m2','cycle')} for r in search_rows])
    csv_rows(output/'all_soft_checks.csv',soft_rows)
    text=['# 联合周期小规模场景筛选','',
        f'{len({r["scene"] for r in screen_rows})}组周期，{len(screen_rows)}次参考评价；截止期追加{len(read(output/"deadline_screen.json")) if (output/"deadline_screen.json").exists() else 0}次参考评价；{len(search_rows)}次定向搜索，搜索内唯一评价合计{value["search_unique_evaluations"]}。',
        f'局部预评价与搜索共计{len(unique)}个不同输入—映射对（缓存副本不重复计数）。未执行正式384候选方法对照。','',
        '## 场景搜索口径','',
        'Hard EO高优先级，Hard SAR低优先级；执行/活动/功率/初始配置/资源能力与冻结合同一致。初筛D=T，然后只改变有潜力场景的相对截止期。',
        '包含M2的合法映射是初始候选，不是固定基因；全部合法节点均可自由变异。最终winner由Hard-only长期功率安全上界选择，Trace和EXACT只事后验证。',
        '局部阶段每场景最多48个不同候选；四组64、两组128搜索候选。正式对照将为全部方法使用相同局部准备、初始候选和384搜索预算，分别记录额外准备成本。','',
        '## 结果','',f'结论：{value["status"]}。','',
        '|场景|搜索预算|winner含M2|功率下界/mW|功率上界/mW|循环状态|Hard-only EXACT/mW|',
        '|---|---:|---|---:|---:|---|---:|']
    for r in search_rows:
        w=r['winner']
        if w:text.append(f'|{r["scene"]}|{r["search_budget"]}|{w["has_m2"]}|{w["lower_mw"]:.6f}|{w["upper_mw"]:.6f}|{r["status"]}|{r["cycle"]["average_power_mw"]}|')
    text+=['',f'不同周期的功率不能当作同一负载下的算法节能收益。{len(search_rows)}个小规模winner中{sum(bool(r["winner"] and r["winner"]["has_m2"]) for r in search_rows)}个包含M2；不证明其他合法映射中不存在目标场景。',
        'm2_comparison.csv逐场景保留RTA可行M2候选及其独立循环能耗；部分M2替换因RTA未能证明而不参与评分，不能把它们都称为真实不可调度。',
        '代表Hard ImageMake CPU只有10–12ms，而FPGA API含DPR约321–322ms；Soft ImageMake CPU为57ms，不能把前置ImageRead的1198ms混用为ImageMake。',
        'M2的API占用和活动假设仍未改动，结论依赖这些工程参数，不是实测全板功耗。','',
        '## 实际Trace','',
        '早期两次180.001s目标因25s墙钟预算在176.843/169.225s结束，保留为未完成。没有重解释它们为成功。',
        '随后对不同截止期的新场景单独预声明130.001s验证，两个窗口均完整；只确认有限Trace行为，不声称混合系统长期稳态。']
    if selected:
        text+=['',f'推荐进入正式对照：{selected["scene"]}，Soft T={selected["soft_period_ms"]}ms、Offset={selected["soft_offset_ms"]}ms。',
            f'实际RM计算启动：{selected["actual_rm"]}，RP功能切换：{selected["switches"]}，Soft完成{selected["soft_completed"]}。',
            '这是用户允许的自然ImageMake后备方案，不是四RM覆盖。正式预算扩大后若winner改变，必须重新报告覆盖，不能事后换回有功能的旧winner。']
    (output/'report.md').write_text('\n'.join(text)+'\n',encoding='utf-8')
    return value


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--config',type=Path,default=Path(__file__).with_name('pilot.json'));p.add_argument('--output',type=Path,required=True)
    p.add_argument('--stage',choices=('screen','search','soft','refine','report'),required=True)
    p.add_argument('--dry-run',action='store_true');p.add_argument('--scene',action='append');p.add_argument('--budget',type=int)
    p.add_argument('--eo-deadline',type=int);p.add_argument('--sar-deadline',type=int,action='append')
    p.add_argument('--search-summary',default='search_summary.json')
    p.add_argument('--trace-config',type=Path)
    a=p.parse_args();c=read(a.config);validate(c)
    if a.dry_run:
        print(f'DRY RUN | 54 period pairs /216 reference evaluations | max {c["max_search_scenes"]} targeted searches / '
              f'{c["search_unique_budget"]} search candidates each plus separately reported common local phase | '
              f'max {c["max_trace_scenes"]} short traces; no coverage constraint',flush=True);return
    a.output.mkdir(parents=True,exist_ok=True)
    if (a.output/'config.json').exists() and read(a.output/'config.json')!=c:raise ValueError('Study config changed')
    save(a.output/'config.json',c)
    if a.stage=='screen':screen(c,a.output)
    elif a.stage=='search':search(c,a.output,scenes=a.scene,budget=a.budget)
    elif a.stage=='soft':
        if a.trace_config:
            overrides=read(a.trace_config)
            if set(overrides)-{'runtime_ticks','runtime_wall_seconds','max_trace_scenes'}:raise ValueError('Trace overrides may only change the explicit validation budget')
            c={**c,**overrides}
        soft(c,a.output,search_summary=a.search_summary)
    elif a.stage=='refine':
        if not a.scene or len(a.scene)!=1 or not a.eo_deadline or not a.sar_deadline:raise ValueError('Specify one base scene and explicit deadlines')
        refine(c,a.output,a.scene[0],a.eo_deadline,a.sar_deadline)
    else:report(a.output)


if __name__=='__main__':main()
