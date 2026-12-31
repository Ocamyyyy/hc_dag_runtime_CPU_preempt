"""Freeze the user-selected QHA/93608 board candidate, never alter formal ranks."""
import argparse
import ast
from copy import deepcopy
from dataclasses import asdict
import hashlib
import json
from pathlib import Path
import shutil
import subprocess

from experiments.real_heterogeneous.r22_20261231.parameters import ROOT,sha
from experiments.real_heterogeneous.r22_20261231.formal_campaign import record_for
from experiments.real_heterogeneous.r22_20261231.formal_analysis import export_recommendation
from experiments.real_heterogeneous.inputs import Chapter4Input
from experiments.real_heterogeneous.pilot_scenarios import read,save
from experiments.real_heterogeneous.period_joint_screen.dual_soft_comparison import semantic_config

SOURCE=ROOT/'experiments/real_heterogeneous/output/r22_formal_three_rm_001'
STAGE=ROOT/'.tmp/r22_qha93608_handoff'
PACKAGE=ROOT/'handoff/chapter4/r22_qha93608_board_candidate_20261231'
TAG='chapter4-r22-qha93608-board-candidate-20261231'
BRANCH='chapter4-r22-qha93608-handoff-20261231'


def copy(src,dst):
    dst.parent.mkdir(parents=True,exist_ok=True);shutil.copy2(src,dst)


def prepare():
    selected=read(SOURCE/'search/QHA_s93608_b384/result.json')
    if (selected['method'],selected['seed'],selected['unique'],selected['training_winner']['mapping_id'])!=('QHA',93608,384,'4c31c2b7d7e6b532'):
        raise ValueError('User selected identity mismatch')
    if not all(q['qualified'] for q in selected['trace_qualifications'].values()):raise ValueError('Candidate is unqualified')
    STAGE.mkdir(parents=True,exist_ok=True)
    model=Chapter4Input(SOURCE/'input.json');save(STAGE/'input.json',semantic_config(model))
    copy(SOURCE/'campaign_config.json',STAGE/'campaign_config.json')
    save(STAGE/'recommendation_prevalidation.json',dict(method='QHA',seed=93608))
    folder=Path('search/QHA_s93608_b384')
    for name in ('result.json','power_components.json','evaluations/experiment_cache.pkl'):
        copy(SOURCE/folder/name,STAGE/folder/name)
    gid=selected['runtime_witness_group']
    for mode in ('BUDGET','MEASURED_REFERENCE'):
        for name in ('runtime_trace.json','mixed_runtime.json','qualification.json'):
            copy(SOURCE/'validation'/gid/mode/name,STAGE/'validation'/gid/mode/name)
    print('PREPARED',STAGE,flush=True)


def source_closure(seeds):
    """Static local import closure; excludes experiments' output and test caches."""
    todo=list(seeds);seen=set()
    while todo:
        path=todo.pop().resolve()
        if path in seen or not path.is_file():continue
        path.relative_to(ROOT);seen.add(path)
        relative=path.relative_to(ROOT);parts=list(relative.with_suffix('').parts)
        package=parts[:-1]
        for i in range(1,len(relative.parts)):
            init=ROOT.joinpath(*relative.parts[:i])/'__init__.py'
            if init.is_file() and init not in seen:todo.append(init)
        for node in ast.walk(ast.parse(path.read_text(encoding='utf-8-sig'))):
            names=[]
            if isinstance(node,ast.Import):names=[n.name.split('.') for n in node.names]
            elif isinstance(node,ast.ImportFrom):
                prefix=(package[:len(package)-node.level+1] if node.level else [])+(node.module.split('.') if node.module else [])
                names=[prefix]+[prefix+n.name.split('.') for n in node.names if n.name!='*']
            for name in names:
                target=ROOT.joinpath(*name)
                for candidate in (target.with_suffix('.py'),target/'__init__.py'):
                    if candidate.is_file() and candidate not in seen:todo.append(candidate)
    return seen


def seal():
    files=[dict(path=p.relative_to(PACKAGE).as_posix(),sha256=sha(p),bytes=p.stat().st_size)
           for p in sorted(PACKAGE.rglob('*')) if p.is_file() and p.name not in ('manifest.json','SHA256SUMS')
           and '__pycache__' not in p.parts and p.suffix!='.pyc']
    save(PACKAGE/'manifest.json',dict(schema='chapter4-r22-board-candidate-v1',candidate=dict(method='QHA',seed=93608,mapping_id='4c31c2b7d7e6b532'),
        role='USER_SELECTED_ENERGY_SOFT_PERFORMANCE_BOARD_CANDIDATE_NOT_LOWEST_ENERGY',
        lowest_energy_candidate=dict(method='LLH_ONLY',seed=93601,upper_mw=786.7755556857089),
        source_commit=subprocess.check_output(['git','rev-parse','HEAD'],cwd=ROOT,text=True).strip(),
        release_ref=TAG,branch=BRANCH,MODEL_EXPERIMENT_READY=True,DEPLOYMENT_APPROVED=False,
        files=files,git_commit_resolution=f'git rev-parse {TAG}^{{commit}}',
        hash_scope='All payload except manifest/SHA256SUMS; SHA256SUMS also includes manifest'))
    (PACKAGE/'SHA256SUMS').write_text('\n'.join(f"{f['sha256']}  {f['path']}" for f in files)+f'\n{sha(PACKAGE/"manifest.json")}  manifest.json\n',encoding='utf-8')


def build():
    if PACKAGE.exists():raise FileExistsError('Never overwrite an existing candidate package')
    chosen=read(STAGE/'search/QHA_s93608_b384/result.json');model=Chapter4Input(STAGE/'input.json')
    for mode in ('BUDGET','MEASURED_REFERENCE'):
        if not read(STAGE/'recommendation/simulation_reference'/mode/'instrumentation_verified.json')['trace_equal_to_formal_witness']:
            raise ValueError('Missing identity-preserving observed replay')
    export_recommendation(STAGE,model,chosen,True)
    PACKAGE.mkdir(parents=True)
    (PACKAGE/'.gitattributes').write_bytes(b'* -text\n')
    for name in ('runtime_interface_candidate.json','runtime_manager_v1.schema.json','hard_mapping.csv','soft_mapping.csv','mapping.json','scenario.json','energy_bounds.json','power_components.json','rta_and_initial_paths.json','initial_path_slack.csv'):
        target={'runtime_interface_candidate.json':'runtime_interface.json','runtime_manager_v1.schema.json':'runtime_interface.schema.json'}.get(name,name)
        copy(STAGE/'recommendation'/name,PACKAGE/target)
    # Every referenced source is copied, pinned and rewritten package-relative.
    config=semantic_config(model);interface=read(PACKAGE/'runtime_interface.json');locations={}
    refs=[*config['sources'],*(t['graph_contract'] for t in config['tasks'])]
    refs.extend(interface['sources']);refs.extend(t['graph_contract'] for t in interface['task_contracts'])
    for item in refs:
        p=Path(item['path']);p=(ROOT/p).resolve() if not p.is_absolute() else p.resolve()
        if sha(p)!=item['sha256']:raise ValueError('Source hash changed')
        relative=Path('contracts')/sha(p)[:16]/p.name
        copy(p,PACKAGE/relative);locations[str(p)]=relative.as_posix()
        item.update(path=relative.as_posix(),path_base='PACKAGE_ROOT')
    save(PACKAGE/'platform_input.json',config)
    # Alternative model contracts keep original capabilities; selected timing is
    # explicitly rebuilt, never copied from the previous deployment.
    interface.update(deployment_status='FROZEN_BOARD_EXPERIMENT_CANDIDATE_REQUIRES_PLATFORM_REVIEW',
        selection_reason='User selects QHA/93608 for combined energy/Soft response; LLH_ONLY/93601 remains energy winner',
        release_ref=TAG,
        runtime_feedback=dict(implementation='algorithm/experiments/real_heterogeneous/r22_20261231/feedback.py::FeedbackRuntime',
            causal_completion_only=True,overrun_debit=True,retain_inflight_commitments=True,
            board_must_supply_actual_events=True,reference_duration_provider_not_a_board_predictor=True))
    legacy=[s for s in interface['assumptions'] if 'no actual completion feedback callback' in s or 'pending unless explicitly qualified' in s]
    interface['assumptions']=[s for s in interface['assumptions'] if s not in legacy]+[
        'This release includes causal FeedbackRuntime; historical no-feedback assumptions are retained in platform_input provenance, not asserted as current behavior.',
        'Board shared-domain approval is independent of the resource-parallel paper model and remains pending.']
    save(PACKAGE/'assumption_annotations.json',dict(superseded_historical_strings=legacy,original_input_preserved=True,
        explanation='Metadata clarification only; timing, power, graph, RTA and formal witnesses unchanged'))
    interface.pop('input_sha256',None);interface['input_sha256']=hashlib.sha256(json.dumps(interface,sort_keys=True).encode()).hexdigest()
    save(PACKAGE/'runtime_interface.json',interface)
    save(PACKAGE/'task_contracts.json',interface['task_contracts'])
    save(PACKAGE/'execution_budget.json',dict(tick_ns=config['tick_ns'],hard_tasks=interface['hard_tasks'],soft_tasks=interface['soft_tasks'],capabilities=interface['capabilities'],status='EMPIRICAL_RESERVATION_NOT_THEORETICAL_WCET'))
    save(PACKAGE/'power_parameters.json',dict(power=interface['power'],rp_rm_power=interface['rp_rm_power'],npu_pl_resident_mw=interface['npu_pl_resident_mw'],activity_model=interface['activity_model']))
    if config['tick_ns']!=1000000:raise ValueError('Release export assumes the frozen 1 ms tick')
    releases=[dict(name=t['name'],criticality=t['criticality'],period_ms=t['period_ticks'],offset_ms=t['offset_ticks'],deadline_ms=t.get('deadline_ticks'),priority=t.get('priority'),
        releases_ms=list(range(t['offset_ticks'],300001,t['period_ticks']))) for t in config['tasks']]
    save(PACKAGE/'release_plan.json',dict(epoch_unit='ms',window=[0,300001],tasks=releases))
    save(PACKAGE/'candidate_identity.json',dict(method='QHA',seed=93608,mapping_id=chosen['training_winner']['mapping_id'],energy_status='BOUND_ONLY',EXACT=None,user_selected=True,lowest_energy=False))
    for mode in ('BUDGET','MEASURED_REFERENCE'):
        src=STAGE/'recommendation/simulation_reference'/mode
        for p in src.iterdir():
            if p.is_file() and p.suffix in ('.csv','.json','.jsonl'):copy(p,PACKAGE/'simulation_reference'/mode/p.name)
        copy(STAGE/'validation'/chosen['runtime_witness_group']/mode/'qualification.json',PACKAGE/'simulation_reference'/mode/'qualification.json')
    for name in ('result.json','power_components.json'):
        copy(STAGE/'search/QHA_s93608_b384'/name,PACKAGE/'evidence'/('QHA93608_'+name))
    for name in ('campaign_config.json','campaign_manifest.json','analysis_plan.json','recommendation_prevalidation.json','statistics/method_statistics.csv','statistics/paired_comparisons.csv','regression_results.xml','source_manifest.json','parameter_snapshot/input_A.original.json'):
        copy(SOURCE/name,PACKAGE/'evidence'/name)
    save(PACKAGE/'evidence/historical_recommendation_role.json',dict(note='recommendation_prevalidation.json is the unchanged energy-only LLH/93601 lock; this package selection is separately authorized by user',board_candidate='QHA/93608'))
    tests=[*list((ROOT/'tests').glob('test_*npu*.py')),*[ROOT/'tests'/n for n in ('test_runtime_state.py','test_runtime_smoke.py','test_hard_schedule.py','test_static_mapping_adapter.py','test_activity_energy.py')],
        ROOT/'experiments/real_heterogeneous/r22_20261231/test_feedback.py']
    source=source_closure([ROOT/'src/unified_runtime.py',ROOT/'experiments/real_heterogeneous/r22_20261231/formal_observer.py',ROOT/'experiments/real_heterogeneous/r22_20261231/formal_analysis.py',Path(__file__),*tests])
    for p in source:copy(p,PACKAGE/'algorithm'/p.relative_to(ROOT))
    for p in (ROOT/'tests').glob('test_*npu*.py'):copy(p,PACKAGE/'algorithm'/p.relative_to(ROOT))
    for name in ('test_runtime_state.py','test_runtime_smoke.py','test_hard_schedule.py','test_static_mapping_adapter.py','test_activity_energy.py'):
        copy(ROOT/'tests'/name,PACKAGE/'algorithm/tests'/name)
    save(PACKAGE/'algorithm/source_manifest.json',{p.relative_to(ROOT).as_posix():sha(p) for p in sorted(source)})
    copy(Path(__file__).with_name('verify_r22_candidate.py'),PACKAGE/'verify_contract.py')
    copy(ROOT/'requirements.txt',PACKAGE/'requirements.txt')
    copy(ROOT/'experiments/real_heterogeneous/output/r22_preparation_001/r22_parameter_review/resource_constraints.json',PACKAGE/'deployment_evidence/r22_resource_constraints.json')
    from .r22_candidate_docs import document
    document(PACKAGE)
    print('BUILT PAYLOAD; documentation/verification must precede sealing',PACKAGE,flush=True)


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--stage',choices=('prepare','build','seal'),required=True)
    stage=parser.parse_args().stage;{'prepare':prepare,'build':build,'seal':seal}[stage]()
