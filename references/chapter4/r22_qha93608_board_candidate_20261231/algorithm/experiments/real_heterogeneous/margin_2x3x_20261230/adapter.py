"""Observed-max budgets and independent measured-duration activity contract."""
import csv
from copy import deepcopy
from decimal import Decimal
from pathlib import Path
import shutil

from experiments.real_heterogeneous.calibration_20261230 import adapter as r4
from experiments.real_heterogeneous.period_joint_screen.core import read,save,write_config,Chapter4Input
from experiments.real_heterogeneous.eo_priority.runner import csv_rows

ROOT=r4.ROOT
OUTPUT=ROOT/'experiments/real_heterogeneous/output/observed_max_2x3x_006'
VERSION='observed-max-cpu-fpga-transfer-dpr2-npu3-20261230'


def accepted_extra(path,data):
    """Only explicitly boundary-qualified, hash-pinned observations may merge."""
    if path is None:return {},dict(status='LATEST_SINGLE_JOB_OBSERVATIONS_NOT_PROVIDED',accepted=0)
    path=Path(path).resolve();items=read(path)['observations'];known={r['parameter_key']:r for r in data['parameter_classes']}
    known.update({r['parameter_key']:dict(r,basis='dpr_api_ns') for r in data['DPR']})
    reuse=list(csv.DictReader((r4.CALIBRATION/'residency_reuse_statistics.csv').open(encoding='utf-8-sig')))
    known.update({'REUSE:'+r['case_id']:dict(basis='reuse_check_ns') for r in reuse})
    maxima={};audit=[];phase_evidence={};verified_sources={}
    for item in items:
        key=item['parameter_key']
        if key not in known or item['basis']!=known[key]['basis']:raise ValueError('Observation identity/boundary mismatch: '+key)
        if not item.get('boundary_confirmed') or not item.get('workload_and_bitstream_confirmed'):
            raise ValueError('Additional measurement must explicitly qualify boundary and workload/RM identity')
        original=Path(item['source_path'])
        if not original.is_absolute():original=path.parent/original
        original=original.resolve()
        if original not in verified_sources:verified_sources[original]=r4.sha(original)
        if verified_sources[original]!=item['source_sha256']:raise ValueError('Additional evidence SHA mismatch')
        value=item['observed_max_ns']
        if type(value) is not int or value<=0:raise ValueError('Invalid observation time')
        if value>=maxima.get(key,0) and 'dpr_phases' in item:
            p=item['dpr_phases']
            if any(type(p[k]) is not int or p[k]<0 for k in ('load_call_ns','restore_ns')) or p['load_call_ns']+p['restore_ns']>value:
                raise ValueError('Invalid observed DPR phase boundaries')
            phase_evidence[key]=dict(p,observed_api_ns=value)
        maxima[key]=max(maxima.get(key,0),value)
        audit.append(dict(parameter_key=key,observed_max_ns=value,source_sha256=item['source_sha256'],basis=item['basis']))
    return maxima,dict(status='QUALIFIED_ADDITIONAL_OBSERVATIONS_INCLUDED',accepted=len(items),
        manifest_path=str(path),manifest_sha256=r4.sha(path),rows=audit,dpr_phases=phase_evidence)


def role(impl,node):
    # InputUpload occupies NPU but is a separate transfer operation, not inference.
    if node['id']=='InputUpload':return 'DATA_TRANSFER',2
    return ('NPU_COMPUTE',3) if impl['kind']=='npu' else (impl['kind'].upper(),2)


def physical_dpr_phases(folder,entry,physical_ticks,extra_phase=None):
    if extra_phase is not None and extra_phase['observed_api_ns']>=entry['formal_max_ns']:
        load=r4.ceil_ticks(extra_phase['load_call_ns']);restore=r4.ceil_ticks(extra_phase['restore_ns'])
        prepare=physical_ticks-load-restore
        if prepare<0:raise ValueError('Extra DPR phases exceed observed API')
        return [prepare,load,restore],dict(extra_phase,remaining_api_overhead_assigned_to_old_resident=True,
            scope='new observed load/restore; remaining API overhead assigned to old-resident preparation; design ramp assumption')
    rows=list(csv.DictReader((Path(folder)/'raw_samples.csv').open(encoding='utf-8-sig')))
    rows=[r for r in rows if r['phase']=='measurement' and r['actual_dpr']=='True'
          and int(r['resource_id'])==r4.RID[entry['resource']] and r['target_rm']==entry['RM']]
    if not rows:raise ValueError('Missing measured nonresident DPR phase record')
    chosen=max(rows,key=lambda r:Decimal(r['device_api_us']))
    load_ns=int(Decimal(chosen['configuration_load_call_us'])*1000)
    restore_ns=int(Decimal(chosen['configuration_restore_us'])*1000)
    load=r4.ceil_ticks(load_ns);restore=r4.ceil_ticks(restore_ns)
    prepare=physical_ticks-load-restore
    if prepare<0:raise ValueError('Measured DPR phases exceed API envelope')
    return [prepare,load,restore],dict(case_id=chosen['case_id'],sample_id=chosen['sample_id'],
        load_call_ns=load_ns,restore_ns=restore_ns,
        remaining_api_overhead_assigned_to_old_resident=True,
        scope='measured load/restore; unattributed API overhead charged as old-resident preparation, linear-ramp power remains a design assumption')


def adapt(calibration=r4.CALIBRATION,extra=None):
    original,audit=r4.adapt(calibration);data=read(Path(calibration)/'parameters_for_reanalysis.json')
    maxima,additional=accepted_extra(extra,data)
    classes={r['parameter_key']:r for r in data['parameter_classes']}
    dpr={r['parameter_key']:r for r in data['DPR']};rows=[]
    soft_switch=max(int(Decimal(str(r['observed_max_us']))*1000) for r in data['model_transitions'] if r['node'].endswith('->soft352'))
    for task in original['tasks']:
        for node in task['nodes']:
            for rid,impl in node['implementations'].items():
                key=impl['parameter_key'];source=classes[key];category,multiplier=role(impl,node)
                observed=max(source['formal_max_ns'],maxima.get(key,0))
                if task['criticality']=='soft' and impl['kind']=='npu':observed=max(observed,soft_switch)
                e=r4.ceil_ticks(multiplier*observed);physical=r4.ceil_ticks(observed)
                old_e=impl['execution_upper'];old_active=sum(y-x for x,y in impl['activity']['compute_intervals'])
                active=physical if impl['kind']=='cpu' else (physical+1)//2
                activity=dict(api_ticks=physical,compute_intervals=[[0,active]])
                r=0;physical_r=0
                if impl['kind']=='fpga':
                    entry=dpr[impl['dpr_parameter_key']];raw_r=max(entry['formal_max_ns'],maxima.get(entry['parameter_key'],0))
                    r=r4.ceil_ticks(2*raw_r);physical_r=r4.ceil_ticks(raw_r)
                    phases,phase_evidence=physical_dpr_phases(calibration,entry,physical_r,additional.get('dpr_phases',{}).get(entry['parameter_key']))
                    activity.update(zip(('prepare','transition','restore'),phases))
                    impl.update(dpr_upper=r,dpr_lower=0,dpr_observed_max_ns=raw_r,dpr_phase_evidence=phase_evidence)
                impl.update(execution_upper=e,execution_lower=0,activity=activity,
                    observed_max_ns=observed,scheduling_multiplier=multiplier,
                    effective_reserved_ns=multiplier*observed,
                    proposed_scheduling_demand_ns=multiplier*observed,
                    bound_basis='integer ceil(multiplier * qualified observed max), empirical upper assumption, minimum 0 not measured BCET',
                    activity_basis='measured-max API/service profile; CPU full measured service, FPGA/NPU 50% measured API assumption; independent of scheduling multiplier',
                    timing_energy_version=VERSION)
                rows.append(dict(task=task['name'],node=node['id'],resource=int(rid),parameter_key=key,role=category,
                    observed_max_ns=observed,multiplier=multiplier,scheduling_ns=multiplier*observed,
                    scheduling_ticks=e,physical_api_ticks=physical,active_ticks=active,
                    dpr_budget_ticks=r,dpr_physical_ticks=physical_r,old_r4_budget_ticks=old_e,old_r4_active_ticks=old_active,
                    activity_fraction_assumed=None if impl['kind']=='cpu' else .5,quantization_error_ns=physical*1000000-observed))
            cpu=[(rid,i) for rid,i in node['implementations'].items() if i['kind']=='cpu']
            if task['criticality']=='soft' and cpu:
                observed=max(i['observed_max_ns'] for _,i in cpu);e=r4.ceil_ticks(2*observed);actual=r4.ceil_ticks(observed)
                for rid,i in cpu:
                    i.update(observed_max_ns=observed,effective_reserved_ns=2*observed,proposed_scheduling_demand_ns=2*observed,
                        execution_upper=e,execution_lower=0,activity=dict(api_ticks=actual,compute_intervals=[[0,actual]]),
                        online_cpu_pool_basis='common observed max over both eligible CPUs, budget2x; physical service reference unscaled')
                    rr=next(x for x in rows if x['task']==task['name'] and x['node']==node['id'] and x['resource']==int(rid))
                    rr.update(observed_max_ns=observed,scheduling_ns=2*observed,scheduling_ticks=e,physical_api_ticks=actual,active_ticks=actual,
                        quantization_error_ns=actual*1000000-observed)
    original.update(model_version=VERSION,deployment_status='INDEPENDENT_MARGIN_STUDY_NOT_FROZEN')
    reuse=list(csv.DictReader((Path(calibration)/'residency_reuse_statistics.csv').open(encoding='utf-8-sig')))
    reuse_max={r['case_id']:max(int(Decimal(r['observed_max_us'])*1000),maxima.get('REUSE:'+r['case_id'],0)) for r in reuse}
    original['calibration'].update(experiment_version=VERSION,budget_field='qualified observed max, not already margined proposed demand',
        multipliers=dict(cpu=2,fpga=2,dpr=2,data_transfer=2,npu_inference=3),activity_reference='MEASURED_MAX_NOT_ENLARGED_RESERVATION',
        activity_fraction=.5,latest_single_job_review=additional,minimums_are_fixed_model_only_not_bcet=False,
        lower_bound_model='zero necessary work; observed minima are not BCET',actual_feedback_supported=False,
        energy_scope='safe interval for declared deterministic measured-max activity/API scenario, NOT for arbitrary durations in [0,budget]',
        activity_quantum_ns=1000000,reuse_check_ns={k:2*v for k,v in reuse_max.items()},
        reuse_check_physical_ns=reuse_max,
        reuse_check_basis='control identity-check budget2x observed max, separate from actual DPR',
        dpr_phase_basis='measured configuration load and restore; remaining API overhead charged as old-resident preparation for the design energy model')
    original['calibration']['soft_npu_reserved_ns']=max(i['effective_reserved_ns'] for t in original['tasks']
        if t['criticality']=='soft' for n in t['nodes'] for i in n['implementations'].values() if i['kind']=='npu')
    original['calibration']['mean_execution_ns_scope']='inherited r4-only mean, not merged with single-r12 observations and not used for scheduling/energy ranking'
    original['assumptions']=[s for s in original['assumptions'] if 'execution_lower=upper' not in s]
    original['assumptions'] += ['RTA uses zero necessary-work lower bounds and max-observation budget upper bounds; no proven WCET is asserted.',
        'Energy model reference uses measured-max API/service durations, not enlarged reservations; 50% FPGA/NPU activity is a design assumption.',
        'Latest single-Job overrun logs are pending unless explicitly qualified in additional observations.',
        'Existing model runtime has no actual completion feedback callback; fixed measured-time planning is not online slack recovery.']
    if extra:
        original['sources'].append(dict(path=str(Path(extra).resolve()),sha256=r4.sha(extra),role='QUALIFIED_EXTRA_OBSERVATION_MANIFEST'))
    return original,dict(source_audit=audit,additional_observations=additional,rows=rows,version=VERSION)


def prepare(output=OUTPUT,extra=None):
    output=Path(output)
    if output.exists():raise FileExistsError('New margin experiment requires a fresh output; preserve prior results')
    c,audit=adapt(extra=extra);output.mkdir(parents=True)
    snapshot=output/'source_calibration';snapshot.mkdir()
    for name in [*audit['source_audit']['files'],'SHA256SUMS']:shutil.copyfile(r4.CALIBRATION/name,snapshot/name)
    for source in c['sources']:
        if source['role']=='NEW_SERIAL_CALIBRATION':source['path']=str((snapshot/Path(source['path']).name).resolve())
    write_config(output/'input.json',c);csv_rows(output/'parameters.csv',audit.pop('rows'))
    audit['source_audit'].pop('implementation_rows',None);save(output/'audit.json',audit)
    return Chapter4Input(output/'input.json')


if __name__=='__main__':
    import argparse
    p=argparse.ArgumentParser();p.add_argument('--output',type=Path,default=OUTPUT);p.add_argument('--extra',type=Path)
    a=p.parse_args();prepare(a.output,a.extra)
