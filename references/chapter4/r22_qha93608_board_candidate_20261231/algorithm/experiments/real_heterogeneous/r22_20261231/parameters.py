"""Freeze mode-qualified empirical budgets before considering any mapping score."""
from collections import defaultdict
from copy import deepcopy
import csv
from fractions import Fraction as F
import hashlib
import json
from pathlib import Path

from experiments.real_heterogeneous.margin_2x3x_20261230.adapter import OUTPUT as OLD, ROOT, r4
from experiments.real_heterogeneous.period_joint_screen.core import read, save, write_config, Chapter4Input
from experiments.real_heterogeneous.period_joint_screen.dual_soft_comparison import semantic_config
from experiments.real_heterogeneous.eo_priority.runner import csv_rows

OUT=ROOT/'experiments/real_heterogeneous/output/r22_preparation_001'
REVIEW=OUT/'evidence/review'
VERSION='r22-mode-qualified-empirical-125pct-v1-20261231'


def sha(path):
    with Path(path).open('rb') as s:return hashlib.file_digest(s,'sha256').hexdigest()


def rows(name):
    with (REVIEW/name).open(encoding='utf-8-sig') as s:return list(csv.DictReader(s))


def valid(row):
    return (row.get('eligible','').lower()=='true' and row.get('timing_simulated','').lower()!='true'
            and int(row.get('demand_ns') or 0)>0 and not row['parameter_key'].startswith(('TIMER:','MODEL:')))


def ceil_fraction(value,scale):
    v=F(value)*scale;return (v.numerator+v.denominator-1)//v.denominator


def qualified_budget(key, samples, old_floor, multiplier):
    good=[x for x in samples if valid(x)];recent=[x for x in good if x['version']=='r22']
    historical=max((int(x['demand_ns']) for x in good),default=0)
    recent_max=max((int(x['demand_ns']) for x in recent),default=0)
    if not historical:raise ValueError('No eligible source: '+key)
    # Predeclared, independent of any energy result. For untested combinations,
    # preserve the previous reserve floor, and cover all valid historical tails.
    reserved=ceil_fraction(recent_max,F(5,4)) if recent else max(old_floor,ceil_fraction(historical,F(5,4)))
    chosen=recent if recent else good
    witness=max(chosen,key=lambda x:int(x['demand_ns']))
    return dict(parameter_key=key,old_reserved_ns=old_floor,historical_max_ns=historical,
        r22_max_ns=recent_max or None,r22_samples=len(recent),historical_samples=len(good),
        selection='R22_MODE_125_PERCENT' if recent else 'HISTORICAL_UNCOVERED_WITH_OLD_RESERVE_FLOOR',
        multiplier='5/4' if recent else 'max(old floor, historical max *5/4)',
        reservation_ns=reserved,reservation_ticks=r4.ceil_ticks(reserved),tick_ns=1000000,
        energy_reference_ns=recent_max if recent else historical,
        historical_conservative_ns=max(old_floor,multiplier*historical),
        basis=witness['basis'],source_versions=sorted({x['version'] for x in chosen}),
        witness_source=witness['source'],witness_archive_sha256=witness.get('archive_sha256'),
        witness_request_id=witness.get('request_id'),empirical_not_proven_wcet=True,
        qualification='r22 ownership-checkpoint/hybrid-bounded matched workloads; no unmeasured CPU stall/DDR bound implied')


def audit_sources():
    checks=[]
    for line in (REVIEW/'SHA256SUMS').read_text(encoding='utf-8').splitlines():
        expected,name=line.split(maxsplit=1);path=REVIEW/name.lstrip('*')
        if not path.is_file() or sha(path)!=expected:raise ValueError('Review internal SHA mismatch: '+name)
        checks.append(dict(path=str(path.relative_to(OUT)),sha256=expected))
    manifest=read(REVIEW/'source_manifest.json')
    for label in ('A','B'):
        inv=read(OUT/'evidence'/label/'inventory.json');entry=next(x for x in manifest['sources'] if Path(x['path']).name==Path(inv['source']['path']).name)
        if inv['source']['sha256']!=entry['sha256']:raise ValueError('Raw archive differs from review source')
    original=read(r4.CALIBRATION/'parameters_for_reanalysis.json')
    reviewed=read(REVIEW/'parameters_for_reanalysis.json')
    if {x['parameter_key'] for x in original['parameter_classes']}!={x['parameter_key'] for x in reviewed['parameter_classes']}:
        raise ValueError('Node-resource qualification set changed')
    rm_old={x['parameter_key']:x['sha256'] for x in original['DPR']}
    if any(rm_old[x['parameter_key']]!=x['sha256'] for x in reviewed['DPR']):raise ValueError('Bitstream identity mismatch')
    return checks


def freeze(out=OUT):
    out=Path(out);folder=out/'r22_parameter_review'
    if folder.exists():raise FileExistsError('Budgets already frozen; preserve them and use a new version')
    checks=audit_sources();folder.mkdir(parents=True)
    source=Chapter4Input(OLD/'input.json');base=semantic_config(source)
    old={};multipliers={}
    for n in source.definitions.values():
        for i in n['implementations'].values():
            old[i['parameter_key']]=max(old.get(i['parameter_key'],0),i['effective_reserved_ns'])
            multipliers[i['parameter_key']]=i['scheduling_multiplier']
            if i['kind']=='fpga':
                old[i['dpr_parameter_key']]=i['dpr_upper']*1000000;multipliers[i['dpr_parameter_key']]=2
    data=read(REVIEW/'parameters_for_reanalysis.json')
    for i in data['DPR']:
        old.setdefault(i['parameter_key'],max(i['original_r4_reserved_ns'],2*i['original_r4_formal_max_ns']))
        multipliers.setdefault(i['parameter_key'],2)
    grouped=defaultdict(list)
    for sample in rows('raw_node_samples.csv')+rows('raw_dpr_samples.csv'):
        if sample['parameter_key'] in old:grouped[sample['parameter_key']].append(sample)
    budgets={k:qualified_budget(k,grouped[k],v,multipliers[k]) for k,v in sorted(old.items())}
    # Record both per-core empirical selections and the common online CPU pool
    # envelope, so the exported table agrees with decoded Soft execution demand.
    for t in base['tasks']:
        if t['criticality']!='soft':continue
        for n in t['nodes']:
            keys=[i['parameter_key'] for i in n['implementations'].values() if i['kind']=='cpu']
            if not keys:continue
            ns=max(budgets[k]['reservation_ns'] for k in keys)
            energy=max(budgets[k]['energy_reference_ns'] for k in keys)
            for k in keys:
                b=budgets[k]
                if 'class_reservation_ns' in b:continue
                b.update(class_reservation_ns=b['reservation_ns'],class_energy_reference_ns=b['energy_reference_ns'],
                    reservation_ns=ns,reservation_ticks=r4.ceil_ticks(ns),energy_reference_ns=energy,
                    online_cpu_pool='max over legal per-core envelopes, not a new observation')
    valid_hashes={read(OUT/'evidence'/label/'inventory.json')['source']['sha256'] for label in ('A','B')}
    if any(x['witness_archive_sha256'] not in valid_hashes for x in budgets.values() if x['r22_samples']):
        raise ValueError('r22 witness not backed by verified raw archive')
    # Full observation population is retained verbatim in evidence; output lists
    # selection reasons, not a deletion of historical outliers.
    for t in base['tasks']:
        for n in t['nodes']:
            for i in n['implementations'].values():
                b=budgets[i['parameter_key']];physical=r4.ceil_ticks(b['energy_reference_ns'])
                active=physical if i['kind']=='cpu' else (physical+1)//2
                i.update(execution_upper=b['reservation_ticks'],execution_lower=0,
                    effective_reserved_ns=b['reservation_ns'],proposed_scheduling_demand_ns=b['reservation_ns'],
                    observed_max_ns=b['energy_reference_ns'],timing_energy_version=VERSION,
                    bound_basis='r22 qualified empirical envelope; '+b['selection'],
                    activity_basis='CPU full measured service; FPGA/NPU 50% selected measured API, independent of reserve',
                    activity=dict(api_ticks=physical,compute_intervals=[[0,active]]),budget_source=b['selection'])
                if i['kind']=='fpga':
                    d=budgets[i['dpr_parameter_key']];duration=r4.ceil_ticks(d['energy_reference_ns'])
                    samples=[x for x in grouped[i['dpr_parameter_key']] if valid(x) and
                        (x['version']=='r22' if d['r22_samples'] else True)]
                    witness=max(samples,key=lambda x:int(x['demand_ns']))
                    # Measured phases are subsets of API, not additive waits.
                    load=max(0,int(witness.get('load_envelope_us') or -1)*1000)
                    restore=max(0,int(witness.get('restore_us') or -1)*1000)
                    if load+restore>d['energy_reference_ns']:raise ValueError('DPR phase envelope mismatch')
                    lt=min(duration,r4.ceil_ticks(load));rt=min(duration-lt,r4.ceil_ticks(restore))
                    i['activity'].update(prepare=duration-lt-rt,transition=lt,restore=rt)
                    i.update(dpr_upper=d['reservation_ticks'],dpr_lower=0,dpr_observed_max_ns=d['energy_reference_ns'],
                        dpr_phase_evidence=dict(source=witness['source'],load_call_ns=load,restore_ns=restore,
                            unknown_api_overhead_charged_old_resident=True,linear_ramp_is_design_assumption=True))
            # Soft CPU instances remain online-assigned: common safe pool demand
            # must cover both legal cores, not depend on a future core choice.
            cpu=[i for i in n['implementations'].values() if i['kind']=='cpu']
            if t['criticality']=='soft' and cpu:
                reserve=max(i['execution_upper'] for i in cpu);physical=max(i['activity']['api_ticks'] for i in cpu)
                for i in cpu:
                    i['execution_upper']=reserve;i['activity']=dict(api_ticks=physical,compute_intervals=[[0,physical]])
                    i['online_cpu_pool_basis']='max per-core selected reservations and service reference; no resource qualification invented'
    reuse=defaultdict(list)
    for x in rows('raw_reuse_samples.csv'):
        if valid(x):reuse[x['parameter_key']].append(x)
    reuse_rows=[]
    for k,v in reuse.items():
        recent=[x for x in v if x['version']=='r22'];chosen=recent or v;maximum=max(int(x['demand_ns']) for x in chosen)
        reuse_rows.append(dict(parameter_key=k,measured_max_ns=maximum,reserved_ns=ceil_fraction(maximum,F(5,4)),
            r22_samples=len(recent),not_actual_dpr=True))
    base['calibration'].update(experiment_version=VERSION,activity_fraction=.5,
        activity_reference='MODE_QUALIFIED_MEASURED_API_NOT_RESERVATION',
        actual_feedback_supported=False,energy_scope='declared measured-reference design model, not arbitrary-duration board power',
        soft_npu_reserved_ns=max(i['execution_upper']*1000000 for t in base['tasks'] if t['criticality']=='soft'
            for n in t['nodes'] for i in n['implementations'].values() if i['kind']=='npu'),
        reuse_check_ns={x['parameter_key']:x['reserved_ns'] for x in reuse_rows},
        reuse_check_physical_ns={x['parameter_key']:x['measured_max_ns'] for x in reuse_rows})
    base.update(model_version=VERSION,deployment_status='PARAMETERS_FROZEN_FOR_MODEL_REVIEW_NOT_DEPLOYMENT_CERTIFIED')
    base['sources'].append(dict(path=str((REVIEW/'parameters_for_reanalysis.json').resolve()),
        sha256=sha(REVIEW/'parameters_for_reanalysis.json'),role='R22_MODE_QUALIFIED_OBSERVATIONS'))
    write_config(folder/'input_A.json',base)
    header=dict(version=VERSION,policy_frozen_before_mapping_search=True,margin_policy='r22 5/4; uncovered preserve old reserve and cover historical *5/4',
        tick_ns=1000000,proven_wcet=False,unmeasured_stalls_are_not_zero=True)
    save(folder/'execution_budget_final.json',dict(**header,parameters=list(budgets.values()),soft_cpu_pooling='max across legal CPU core envelopes'))
    csv_rows(folder/'execution_budget_final.csv',list(budgets.values()));csv_rows(folder/'parameter_comparison.csv',list(budgets.values()))
    save(folder/'historical_conservative_budget.json',dict(version=VERSION+'-historical',parameters=[
        dict(parameter_key=k,reservation_ns=v['historical_conservative_ns'],historical_max_ns=v['historical_max_ns'],
             multiplier=multipliers[k],source_versions=sorted({x['version'] for x in grouped[k] if valid(x)})) for k,v in budgets.items()]))
    save(folder/'power_and_activity_parameters.json',dict(rp_rm_power=base['rp_rm_power'],npu_pl_resident_mw=base['npu_pl_resident_mw'],
        power_source=read(ROOT/'experiments/real_heterogeneous/pilot_20261227/power_assumptions.json'),
        activity_fraction='1/2',activity_pure_ip_measured=False,energy_reference_independent_of_margin=True,
        cpu_service_power_mw=500,npu_pl_increment_mw=195,no_new_peripheral_energy=True))
    save(folder/'resource_constraints.json',read(REVIEW/'resource_constraints.json'));csv_rows(folder/'reuse_budget.csv',reuse_rows)
    save(folder/'manifest.json',dict(**header,review_source_sha256=sha(REVIEW/'parameters_for_reanalysis.json'),
        internal_sha_checks=checks,previous_2x3x_input_sha256=sha(OLD/'input.json'),
        parameter_input_sha256=sha(folder/'input_A.json'),script_sha256=sha(__file__)))
    print('PARAMETER FREEZE',len(budgets),'keys; r22 covered',sum(bool(x['r22_samples']) for x in budgets.values()),flush=True)
    return base,budgets


if __name__=='__main__':freeze()
