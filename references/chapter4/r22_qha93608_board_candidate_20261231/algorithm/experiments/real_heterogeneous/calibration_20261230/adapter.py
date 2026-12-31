"""Strict 57-class reserved-budget adaptation; no inferred capability or extra margin."""
import csv
from copy import deepcopy
from decimal import Decimal
import hashlib
import json
from pathlib import Path
import shutil

from experiments.real_heterogeneous.period_joint_screen.core import read, save, write_config, Chapter4Input
from experiments.real_heterogeneous.period_joint_screen.dual_soft_comparison import semantic_config

ROOT=Path(__file__).resolve().parents[3]
CALIBRATION=Path(r'D:\Workspace\SARTest\DPR_references\experiment4.5.3\calibration')
V2=ROOT/'handoff/chapter4/formal_dual_soft_20261229_v2'
RID={'CPU0':0,'CPU1':1,'RP0':10,'RP1':11,'NPU':20}
VERSION='try9-runtime-serial-calibration-r4-candidate'


def sha(p):return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def ceil_ticks(ns,tick_ns=1000000):
    if type(ns) is not int or ns<0 or type(tick_ns) is not int or tick_ns<=0:raise ValueError('Integer nonnegative ns required')
    return (ns+tick_ns-1)//tick_ns


def verify_sources(folder=CALIBRATION):
    from handoff.chapter4.formal_tools.verify_bundle_v2 import verify
    verify(V2)
    folder=Path(folder).resolve();files={}
    for line in (folder/'SHA256SUMS').read_text(encoding='utf-8').splitlines():
        digest,name=line.split(maxsplit=1);name=name.strip().lstrip('*');p=(folder/name).resolve()
        if not p.is_relative_to(folder) or not p.is_file() or sha(p)!=digest:raise ValueError('Calibration SHA mismatch: '+name)
        files[name]=digest
    data=read(folder/'parameters_for_reanalysis.json')
    if data['version']!=VERSION or data['unit']!='ns' or len(data['parameter_classes'])!=57:raise ValueError('Wrong calibration version/count/unit')
    if len({r['parameter_key'] for r in data['parameter_classes']})!=57:raise ValueError('Duplicate parameter key')
    audit=read(folder/'evidence_audit.json')
    if (audit['complete_cases'],audit['measured_samples'],audit['failed_samples'])!=(79,237,0):raise ValueError('Incomplete calibration coverage')
    inventory=read(folder/'hardware_inventory.json')
    expected={(r['resource_id'],r['rm']):r['sha256'] for r in inventory['firmware']}
    old=read(V2/'contracts/optimizer_parameters.json')
    for r in old['DPR']:
        if expected[(RID[r['resource']],r['RM'])]!=r['sha256']:raise ValueError('Frozen RM identity changed')
    for r in data['DPR']:
        if expected[(RID[r['resource']],r['RM'])]!=r['sha256']:raise ValueError('DPR/firmware identity mismatch')
    return data,dict(version=VERSION,file_count=len(files),files=files,source_sums_sha256=sha(folder/'SHA256SUMS'),
        coverage_cases=79,node_classes=57,bitstream_identities=expected,
        empirical_only=True,concurrent_interference_certified=False)


def phase_ticks(old_activity,new_total):
    weights=[old_activity[k] for k in ('prepare','transition','restore')];total=sum(weights)
    if total<=0:raise ValueError('Missing frozen DPR phase proportions')
    scaled=[new_total*w//total for w in weights]
    order=sorted(range(3),key=lambda i:(-(new_total*weights[i]%total),i))
    for i in order[:new_total-sum(scaled)]:scaled[i]+=1
    return scaled


def adapt(folder=CALIBRATION):
    data,audit=verify_sources(folder)
    base=semantic_config(Chapter4Input(V2/'deployment_input.json'))
    by_key={r['parameter_key']:r for r in data['parameter_classes']}
    dpr={(RID[r['resource']],r['RM']):r for r in data['DPR']}
    stats=list(csv.DictReader((Path(folder)/'node_execution_statistics.csv').open(encoding='utf-8-sig')))
    stats_by={(r['node'],int(r['resource_id']),r['application']):r for r in stats}
    soft_model_ns=max(479642000,max(int(Decimal(str(r['empirical_estimate_us']))*1000)
        for r in data['model_transitions'] if r['node'].endswith('->soft352')))
    reuse=list(csv.DictReader((Path(folder)/'residency_reuse_statistics.csv').open(encoding='utf-8-sig')))
    reuse_ns={r['case_id']:int(Decimal(r['empirical_estimate_us'])*1000) for r in reuse}
    rows=[];used=set()
    for task in base['tasks']:
        app='soft_eo' if task['criticality']=='soft' else task['name']
        for node in task['nodes']:
            if node.get('mapping_dependent_cases'):raise ValueError('Mapping-dependent timing needs explicit new calibration; never inherit old cases')
            for rid_text,impl in node['implementations'].items():
                rid=int(rid_text);key=impl['parameter_key'];row=by_key[key];used.add(key)
                if row['application']!=app or node['id'] not in row['node_aliases'] or RID[row['resource']]!=rid:
                    raise ValueError('Capability/alias mismatch: '+key)
                if row['basis']!=('cpu_service_ns' if impl['kind']=='cpu' else 'api_ns'):raise ValueError('CPU service/device API boundary mismatch')
                budget=row['proposed_scheduling_demand_ns']
                if type(budget) is not int or budget<=0:raise ValueError('Missing positive reserved demand')
                effective=max(budget,soft_model_ns) if app=='soft_eo' and impl['kind']=='npu' else budget
                old_e=impl['execution_upper'];old_r=impl.get('dpr_upper',0)
                e=ceil_ticks(effective);r=0
                if impl['kind']=='fpga':
                    entry=dpr[(rid,impl['rm'])];r=ceil_ticks(entry['proposed_scheduling_demand_ns'])
                    phases=phase_ticks(impl['activity'],r)
                    impl.update(dpr_upper=r,dpr_lower=r,dpr_parameter_key=entry['parameter_key'])
                else:phases=[0,0,0];impl.pop('dpr_upper',None);impl.pop('dpr_lower',None)
                impl.update(execution_upper=e,execution_lower=e,proposed_scheduling_demand_ns=budget,
                    effective_reserved_ns=effective,calibration_version=VERSION,
                    bound_basis='proposed_scheduling_demand_ns, already margined; fixed deterministic engineering budget, NOT proven WCET/BCET',
                    activity_basis='CPU full service; FPGA/NPU ceil(half rounded new API ticks), unchanged design activity assumption',
                    activity=dict(api_ticks=e,compute_intervals=[[0,e if impl['kind']=='cpu' else (e+1)//2]]))
                if r:impl['activity'].update(zip(('prepare','transition','restore'),phases))
                family={'hard_sar':'SAR','hard_eo':'HardEO','soft_eo':'SoftEO'}[app]
                st=stats_by[(row['representative_node'],rid,family)]
                impl['mean_execution_ns']=float(Decimal(st['mean_us'])*1000)
                rows.append(dict(task=task['name'],node=node['id'],resource=rid,parameter_key=key,old_execution_ticks=old_e,
                    proposed_scheduling_demand_ns=budget,effective_reserved_ns=effective,new_execution_ticks=e,
                    old_dpr_ticks=old_r,new_dpr_ticks=r,basis=row['basis'],soft_online_cpu_pool=False))
            # CPU implementation is selected online for Soft nodes: one common
            # demand must cover either legal CPU, using the maximum supplied
            # reserved demand, with no second margin or invented execution time.
            cpu=[(rid,i) for rid,i in node['implementations'].items() if i['kind']=='cpu']
            if task['criticality']=='soft' and cpu:
                maximum=max(i['effective_reserved_ns'] for _,i in cpu);e=ceil_ticks(maximum)
                for rid,i in cpu:
                    i.update(effective_reserved_ns=maximum,execution_upper=e,execution_lower=e,
                        online_cpu_pool_basis='max of supplied CPU0/CPU1 reserved service budgets; online core allocation',
                        activity=dict(api_ticks=e,compute_intervals=[[0,e]]))
                    item=next(x for x in rows if (x['task'],x['node'],x['resource'])==(task['name'],node['id'],int(rid)))
                    item.update(effective_reserved_ns=maximum,new_execution_ticks=e,soft_online_cpu_pool=True)
    if used!=set(by_key):raise ValueError('Not all 57 new timing classes consumed')
    # The old registry remains graph/power provenance only, never timing input.
    for source in base['sources']:source['role']='FROZEN_DAG_AND_POWER_PROVENANCE_NOT_EXECUTION_BUDGET'
    base['sources'] += [dict(path=str((Path(folder)/name).resolve()),sha256=digest,role='NEW_SERIAL_CALIBRATION') for name,digest in audit['files'].items()]
    base.update(model_version='chapter4-calibrated-reserved-r4-20261230',
        deployment_status='REANALYSIS_MODEL_ONLY_PENDING_FORMAL_SEARCH_AND_W3_REVIEW',
        shared_interference_accounting='ISOLATED',
        calibration=dict(version=VERSION,source_sums_sha256=audit['source_sums_sha256'],budget_field='proposed_scheduling_demand_ns',
            extra_margin_fraction=0,activity_fraction=.5,minimums_are_fixed_model_only_not_bcet=True,
            soft_npu_reserved_ns=soft_model_ns,shared_interference_certified=False,
            reuse_check_ns=reuse_ns,reuse_checks_not_dpr=True,
            reuse_check_model_scope='separate conservative W3 deployment audit; not included as pure compute or actual DPR',
            dpr_phase_basis='frozen phase proportions rescaled by largest-remainder integers to new reserved API envelope; MODEL assumption',
            dpr_same_rm_full_reload='NOT_MEASURED: every-job full DPR remains an explicit theoretical model assumption',
            hardware_reported_initial=read(Path(folder)/'hardware_inventory.json')['initial_configuration'],
            experiment_initial='Bypass/Bypass must be explicitly preloaded and confirmed before t=0'))
    base['assumptions'] += ['New calibration is SERIAL_W3_GLOBAL_SESSION_PROTECTION; queue/lock waiting not in reserved node compute demand.',
        'Parallel theoretical model conditional on resource isolation; current W3 mutex checked separately, NOT certified zero concurrent interference.',
        'Old observed minima are not BCET; execution_lower=upper is fixed-budget simulation only.',
        'Hard full same-RM reload was not measured; target envelope used only under explicit model assumption.',
        'Soft reuse identity check has a measured ~5.6ms budget; separate W3 deployment audit accounts it, not a DPR event.']
    audit['bitstream_identities']={f'{rid}:{rm}':value for (rid,rm),value in audit['bitstream_identities'].items()}
    audit.update(implementation_rows=rows,all_57_classes_used=True,mapping_dependent_cases=0)
    return base,audit


def prepare(output,folder=CALIBRATION):
    output=Path(output).resolve();data,audit=adapt(folder)
    if output.exists():raise FileExistsError('Prepare needs a new independent directory')
    output.mkdir(parents=True)
    snapshot=output/'calibration';snapshot.mkdir()
    for name in [*audit['files'],'SHA256SUMS']:shutil.copyfile(Path(folder)/name,snapshot/name)
    for source in data['sources']:
        if source['role']=='NEW_SERIAL_CALIBRATION':source['path']=str(snapshot/Path(source['path']).name)
    write_config(output/'input.json',data)
    from experiments.real_heterogeneous.eo_priority.runner import csv_rows
    csv_rows(output/'parameter_changes.csv',audit.pop('implementation_rows'));save(output/'parameter_audit.json',audit)
    return Chapter4Input(output/'input.json'),audit
