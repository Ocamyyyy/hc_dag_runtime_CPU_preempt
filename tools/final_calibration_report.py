import argparse
import csv
import hashlib
import json
import statistics
import tarfile
from collections import Counter, defaultdict
from pathlib import Path


def digest(path):
    result = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1048576), b''):
            result.update(block)
    return result.hexdigest()


def number(value, default=-1):
    try:
        return int(value)
    except (ValueError, TypeError):
        return default


def summarize(rows):
    values = [row['demand_ns'] for row in rows if row.get('eligible') and row['demand_ns'] >= 0]
    return dict(samples=len(values), minimum_ns=min(values) if values else None,
                mean_ns=statistics.mean(values) if values else None,
                median_ns=statistics.median(values) if values else None,
                maximum_ns=max(values) if values else None)


def write_csv(path, rows):
    fields = sorted({key for row in rows for key in row}) or ['no_samples']
    with path.open('w', newline='', encoding='utf-8-sig') as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        for row in rows:
            writer.writerow({key: json.dumps(value, sort_keys=True) if isinstance(value, (dict, list)) else value
                             for key, value in row.items()})


def generate(shared, output, repository):
    output.mkdir(parents=True, exist_ok=False)
    calibration = shared / 'calibration'
    parameters = json.loads((calibration / 'parameters_for_reanalysis.json').read_text())
    inventory = json.loads((repository / 'config/hardware/formal_joint_try9.json').read_text())['firmware']
    sources, missing = [], []
    nodes, dpr, reuse, overhead, native_timings = [], [], [], [], []
    original_hashes = {}
    if (calibration / 'SHA256SUMS').exists():
        for line in (calibration / 'SHA256SUMS').read_text(encoding='utf-8-sig').splitlines():
            checksum, name = line.split(None, 1)
            original_hashes[name.lstrip('*')] = checksum

    def source(path, version):
        checksum = digest(path)
        receipt = Path(str(path) + '.sha256')
        if receipt.exists() and receipt.read_text().split()[0] != checksum:
            raise ValueError('SHA mismatch: ' + str(path))
        canonical = path.parent == calibration and path.name in original_hashes
        if canonical and original_hashes[path.name] != checksum:
            raise ValueError('canonical calibration SHA mismatch: ' + str(path))
        sources.append(dict(version=version, path=str(path), sha256=checksum, bytes=path.stat().st_size,
                            receipt_verified=receipt.exists() or canonical))
        return checksum

    def parameter(application, node, resource):
        matches = [item for item in parameters['parameter_classes'] if item['application'] == application and
                   item['resource'] == resource and node in item['node_aliases']]
        if len(matches) > 1:
            raise ValueError('ambiguous parameter identity')
        return matches[0] if matches else {}

    for name in ['parameters_for_reanalysis.json', 'raw_samples.csv', 'provenance.json']:
        source(calibration / name, 'r4-canonical')
    with (calibration / 'raw_samples.csv').open(encoding='utf-8-sig') as stream:
        for row in csv.DictReader(stream):
            case = row['case_id']
            resource = number(row['resource_id'])
            resource_name = {0:'CPU0', 1:'CPU1', 10:'RP0', 11:'RP1', 20:'NPU'}.get(resource, 'UNKNOWN')
            eligible = row['phase'] == 'measurement' and row['status'] == 'SUCCEEDED'
            cpu = resource in (0, 1)
            demand = number(row.get('processor_service_us' if cpu else 'device_api_us'))
            app = {'SAR':'hard_sar', 'HardEO':'hard_eo', 'SoftEO':'soft_eo'}.get(case.split(':')[0], case.split(':')[0])
            candidate = parameter(app, row['node_id'], resource_name)
            item = dict(version='r4', source='calibration/raw_samples.csv', case_id=case,
                        job_id='', node_id=row['node_id'], request_id=row['request_id'], sample_id=row['sample_id'],
                        phase=row['phase'], status=row['status'], eligible=eligible,
                        resource_id=resource, resource=resource_name, application=app,
                        parameter_key=candidate.get('parameter_key', case),
                        function_id=number(row['function_id']), demand_ns=demand * 1000 if demand >= 0 else -1,
                        reserved_ns=candidate.get('proposed_scheduling_demand_ns', -1),
                        basis='CPU_THREAD_SERVICE' if cpu else 'FULL_DEVICE_API',
                        timing_simulated=False, processor_service_us=number(row.get('processor_service_us')),
                        wall_us=number(row.get('start_to_end_wall_us')), worker_queue_wait_us=number(row.get('worker_queue_wait_us')),
                        shared_wait_us=number(row.get('shared_resource_wait_us')), components=row,
                        input_contract=row.get('input_contract'), batch_begin=row.get('batch_begin'), batch_end=row.get('batch_end'))
            if case.startswith('CONFIG:'):
                same = row['source_rm'] == row['target_rm']
                item.update(source_rm=row['source_rm'], target_rm=row['target_rm'],
                            parameter_key='DPR:' + resource_name + ':' + row['target_rm'],
                            category='CONFIG_REUSE' if same else 'ACTUAL_DPR',
                            prepare_us=number(row.get('configuration_prepare_us')),
                            load_envelope_us=number(row.get('configuration_load_call_us')),
                            restore_us=number(row.get('configuration_restore_us')))
                if same:
                    item['parameter_key'] = 'REUSE:' + resource_name + ':' + row['target_rm']
                    item['demand_ns'] = number(row.get('reuse_check_us')) * 1000
                    reuse.append(item)
                else:
                    old = next((p for p in parameters['DPR'] if p['resource'] == resource_name and p['RM'] == row['target_rm']), {})
                    item['reserved_ns'] = old.get('proposed_scheduling_demand_ns', -1)
                    dpr.append(item)
            else:
                nodes.append(item)

    archives = {version: sorted(shared.glob(version + '-*.tar.gz'))
                for version in ['r12', 'r13', 'r14', 'r15', 'r16', 'r17']}
    for version, paths in archives.items():
        if not paths:
            missing.append(dict(version=version, reason='PENDING_BOARD_RUN' if version == 'r17' else 'RAW_ARCHIVE_NOT_FOUND'))
        for path in paths:
            if version == 'r12' and 'four-rm' not in path.name:
                continue
            checksum = source(path, version)
            events, receipt, platform, native = [], {}, {}, []
            with tarfile.open(path, mode='r|gz') as archive:
                for member in archive:
                    if not member.isfile():
                        continue
                    if member.name.endswith('/events.jsonl'):
                        for line in archive.extractfile(member):
                            row = json.loads(line)
                            if row.get('event') in ['NODE_COMPLETE', 'CONFIG_COMPLETE', 'CONFIG_REUSE', 'RESIDENCY_VERIFY_COMPLETE', 'RUNTIME_STATE', 'SCHEDULER_METRICS']:
                                events.append(row)
                    elif member.name.endswith('/events.jsonl.status.json'):
                        receipt = json.load(archive.extractfile(member))
                    elif member.name.endswith('/platform_initialization.json'):
                        platform = json.load(archive.extractfile(member))
                    elif '/device/' in member.name and member.name.endswith('.jsonl'):
                        for line in archive.extractfile(member):
                            try:
                                record = json.loads(line)
                            except ValueError:
                                missing.append(dict(version=version, reason='PARTIAL_NATIVE_LOG_RECORD', member=member.name))
                                continue
                            if record.get('event') == 'DEVICE_OPERATION_TIMING':
                                native.append(dict(version=version, source=path.name, member=member.name, **record))
            complete = bool(receipt.get('complete')) and not receipt.get('lost')
            seen, current, verified = set(), {}, {}
            for item in platform.get('initial_dpr', []):
                if item.get('state') != 'READY_BYPASS':
                    continue
                resource = 10 + item['rp_id']
                current[resource] = 'Bypass'
                dpr.append(dict(version=version, source=path.name, archive_sha256=checksum,
                                parameter_key='DPR:RP' + str(item['rp_id']) + ':Bypass', resource_id=resource,
                                target_rm='Bypass', source_rm='UNKNOWN', category='INITIAL_BYPASS', phase='INITIALIZATION',
                                demand_ns=number(item.get('actual_config_us')) * 1000, eligible=True, reserved_ns=-1,
                                absolute_start_us=item.get('start_monotonic_us'), absolute_end_us=item.get('end_monotonic_us'),
                                basis='FULL_CONFIGURATION_API', status='SUCCEEDED'))
            for row in events:
                event, tags = row['event'], row.get('tags', {})
                if event in ['RUNTIME_STATE', 'SCHEDULER_METRICS']:
                    overhead.append(dict(version=version, source=path.name, event=event, trace_complete=complete, **tags))
                    continue
                identity = (event, row.get('job_id'), row.get('node_id'), row.get('request_id'))
                duplicate = identity in seen
                if duplicate and event != 'CONFIG_REUSE':
                    missing.append(dict(version=version, reason='DUPLICATE_OPERATION_IDENTITY_EXCLUDED', archive=path.name, identity=identity))
                    continue
                seen.add(identity)
                resource = row['resource_id']
                resource_name = {0:'CPU0',1:'CPU1',10:'RP0',11:'RP1',20:'NPU'}.get(resource, 'UNKNOWN')
                app = 'soft_eo' if row.get('task_id', '').startswith('soft_eo') else row.get('task_id')
                simulated = tags.get('timing_simulated') == 'true' or tags.get('backend_name') == 'NpuTimingBackend'
                cpu = tags.get('device_type') == 'CPU'
                candidate = parameter(app, row.get('node_id'), resource_name)
                demand = row.get('processor_service_us', -1) if cpu else number(tags.get('device_api_us'), row.get('actual_occupancy_us', -1))
                item = dict(version=version, source=path.name, archive_sha256=checksum,
                            source_event='events.jsonl/' + event, job_id=row.get('job_id'), node_id=row.get('node_id'),
                            request_id=row.get('request_id'), resource_id=resource, resource=resource_name,
                            application=app, parameter_key=candidate.get('parameter_key', str(app) + ':' + str(row.get('node_id')) + ':' + resource_name),
                            phase='JOINT_EXECUTION', eligible=not duplicate and row.get('error_code', 0) == 0 and demand >= 0,
                            duplicate_retry_record=duplicate,
                            status='SUCCEEDED' if not row.get('error_code') else 'FAILED', trace_complete=complete,
                            qualification='COMPLETED_OPERATION' if complete else 'COMPLETED_OPERATION_FROM_INCOMPLETE_RUN_NOT_DEADLINE_EVIDENCE',
                            basis='CPU_THREAD_SERVICE' if cpu else 'TIMER_PLUS_REFERENCE_DELIVERY' if simulated else 'FULL_DEVICE_API',
                            demand_ns=demand*1000, reserved_ns=number(row.get('conservative_execution_us'))*1000,
                            timing_simulated=simulated, sar_mode=tags.get('sar_mode'), eo_mode=tags.get('eo_mode', 'Normal'),
                            input_source=tags.get('input_source'), function_id=number(tags.get('function_id')),
                            batch_begin=tags.get('buffer_batch_begin'), batch_end=tags.get('buffer_batch_end'),
                            input_ranges=tags.get('buffer_input_ranges'), output_ranges=tags.get('buffer_output_ranges'), compute_parameters=tags.get('compute_parameters'),
                            wall_us=number(row.get('actual_occupancy_us')), start_us=row.get('start_us'), end_us=row.get('end_us'),
                            absolute_start_us=row.get('start_monotonic_us'), absolute_end_us=row.get('finish_monotonic_us'),
                            processor_service_us=row.get('processor_service_us'), worker_queue_wait_us=number(tags.get('worker_queue_wait_us')),
                            shared_wait_us=number(tags.get('shared_resource_wait_us')), components=tags)
                if event == 'NODE_COMPLETE':
                    if simulated:
                        item['parameter_key'] = 'TIMER:' + item['parameter_key']
                    nodes.append(item)
                elif event == 'RESIDENCY_VERIFY_COMPLETE':
                    verified[(row['job_id'], row['node_id'])] = demand
                elif event == 'CONFIG_REUSE':
                    verification = verified.pop((row['job_id'], row['node_id']), -1)
                    item.update(parameter_key='REUSE:' + resource_name + ':' + tags.get('rm', 'UNKNOWN'),
                                target_rm=tags.get('rm'), category='CONFIG_REUSE', demand_ns=verification*1000,
                                eligible=not duplicate and verification >= 0, basis='RESIDENCY_VERIFICATION_API_NOT_DPR')
                    reuse.append(item)
                else:
                    configuration = number(tags.get('bitstream_id'))
                    binding = next((entry for entry in inventory if entry['resource_id'] == resource and entry['configuration_id'] == configuration), {})
                    target = binding.get('rm', 'UNKNOWN')
                    item.update(parameter_key='DPR:' + resource_name + ':' + target, category='ACTUAL_DPR',
                                source_rm=current.get(resource, 'UNKNOWN'), target_rm=target,
                                reserved_ns=number(tags.get('planned_configuration_us'))*1000,
                                prepare_us=number(tags.get('configuration_prepare_us')),
                                load_envelope_us=number(tags.get('configuration_load_call_us')),
                                restore_us=number(tags.get('configuration_restore_us')),
                                basis='FULL_CONFIGURATION_API')
                    dpr.append(item)
                    current[resource] = target
            unique_native = {}
            for record in native:
                identity = (record.get('operation'), record.get('begin_ns'), record.get('end_ns'), record.get('duration_ns'), record.get('rc'))
                unique_native.setdefault(identity, record)
            native_timings.extend(unique_native.values())
            for item in nodes + dpr:
                if item.get('source') != path.name:
                    continue
                begin, end = number(item.get('absolute_start_us')), number(item.get('absolute_end_us'))
                totals = Counter()
                if begin > 0 and end >= begin:
                    for record in unique_native.values():
                        if number(record.get('begin_ns')) >= begin*1000 and number(record.get('end_ns')) <= end*1000:
                            totals[str(record.get('operation'))] += max(0, number(record.get('duration_ns')))
                item['native_nested_components_ns_not_additive'] = dict(totals)

    def groups(rows):
        result = defaultdict(list)
        for row in rows:
            result[(row['parameter_key'], row.get('category', 'NODE'))].append(row)
        return result

    def statistics_rows(rows):
        result = []
        for (key, category), samples in sorted(groups(rows).items()):
            valid = [row for row in samples if row.get('eligible') and row['demand_ns'] >= 0]
            by_version = {version: summarize([row for row in valid if row['version'] == version])['maximum_ns'] for version in sorted({row['version'] for row in samples})}
            overruns = [row for row in valid if row.get('reserved_ns', -1) > 0 and row['demand_ns'] > row['reserved_ns']]
            result.append(dict(parameter_key=key, category=category, **summarize(valid),
                               original_r4_reserved_ns=next((item['proposed_scheduling_demand_ns'] for item in parameters['parameter_classes']+parameters['DPR'] if item['parameter_key']==key), None),
                               per_version_max_ns=by_version, budget_overruns=len(overruns),
                               maximum_overrun_ratio=max((row['demand_ns']/row['reserved_ns'] for row in overruns), default=0),
                               conditions=sorted({str(row.get('basis')) + '/' + str(row.get('sar_mode')) + '/' + str(row.get('eo_mode')) for row in valid})))
        return result

    node_stats, dpr_stats, reuse_stats = statistics_rows(nodes), statistics_rows(dpr), statistics_rows(reuse)
    model_stats = statistics_rows([row for row in nodes if str(row.get('case_id', '')).startswith('MODEL:')])
    proposals = json.loads(json.dumps(parameters))
    proposals.update(version='r17-pre-board-historical-observations-v1', eligible_for_formal_parameter_freeze=False,
                     deterministic_RTA_input_ready=False, requires_adapter_and_boundary_review=True,
                     final_r17_board_results_available=False, empirical_margin_policy='NOT_FIXED_AWAIT_R17_AND_JOINT_REVIEW',
                     minimum_is_theoretical_lower_bound=False, measured_shared_resource_concurrency=False,
                     runtime_revision='r17 range leases + phase settlement + event/boundary scheduling; pending board',
                     resource_constraints=['same RP compute/config exclusive', 'single Rec', 'FPGA W3 DMA/Router shared protection retained',
                                           'NPU timer20 single nonpreemptive; no DMA/Rec; not a real NPU measurement',
                                           'Buffer permissions apply by inode/storage and byte interval, not physical DDR noninterference'])
    comparisons = []
    for old, section in [(parameters['parameter_classes'], 'parameter_classes'), (parameters['DPR'], 'DPR')]:
        for index, entry in enumerate(old):
            key = entry['parameter_key']
            candidates = [row for row in nodes + dpr if row['parameter_key'] == key and row.get('category') != 'INITIAL_BYPASS' and row.get('eligible') and not row.get('timing_simulated')]
            observed = max((row['demand_ns'] for row in candidates), default=-1)
            floor = max(entry['proposed_scheduling_demand_ns'], ((observed+999999)//1000000)*1000000)
            proposal = proposals[section][index]
            proposal.update(original_r4_reserved_ns=entry['proposed_scheduling_demand_ns'], merged_max_observed_ns=observed,
                            merged_valid_samples=len(candidates), original_r4_formal_max_ns=entry.get('formal_max_ns'),
                            original_r4_formal_samples=entry.get('formal_samples_total', entry.get('formal_samples')),
                            formal_max_ns=observed, formal_samples_total=len(candidates),
                            observed_min_ns=min((row['demand_ns'] for row in candidates), default=None),
                            statistics_scope='valid r4 formal samples plus completed historical joint-operation observations; warmups and timers excluded',
                            proposed_scheduling_demand_ns=floor, proposal_scope='OBSERVATION_COVERAGE_FLOOR_NOT_SAFE_UPPER_BOUND',
                            suggested_final_reservation_ns=None, margin_fraction=None, recommended_margin='PENDING_R17',
                            real_activity_ns=None, energy_basis='CPU measured service; device activity unavailable unless independently instrumented; API is not pure IP energy time')
            if section == 'DPR':
                proposal['formal_samples'] = len(candidates)
            comparisons.append(dict(parameter_key=key, old_reserved_ns=entry['proposed_scheduling_demand_ns'],
                                    merged_observed_max_ns=observed, provisional_observation_coverage_floor_ns=floor,
                                    final_reservation_ns=None, status='PENDING_R17_AND_MAINLINE1_REVIEW'))
    for filename, rows in [('raw_node_samples.csv', nodes), ('raw_dpr_samples.csv', dpr), ('raw_reuse_samples.csv', reuse),
                           ('node_execution_statistics.csv', node_stats), ('dpr_statistics.csv', dpr_stats), ('reuse_statistics.csv', reuse_stats),
                           ('runtime_overhead_statistics.csv', overhead), ('old_new_parameter_comparison.csv', comparisons)]:
        write_csv(output / filename, rows)
    write_csv(output / 'model_switch_statistics.csv', model_stats)
    write_csv(output / 'raw_timing_components.csv', native_timings)
    write_csv(output / 'budget_overrun_statistics.csv', [row for row in node_stats+dpr_stats if row['budget_overruns']])
    (output / 'parameters_for_reanalysis.json').write_text(json.dumps(proposals, indent=2)+'\n')
    (output / 'source_manifest.json').write_text(json.dumps(dict(schema='historical-calibration-evidence-v1', sources=sources,
        generator_sha256=digest(Path(__file__)),
        missing_evidence=missing, warmups_excluded=True, no_outlier_removal=True, original_sources_modified=False,
        observed_versions=sorted({row['version'] for row in nodes}), samples=dict(nodes=len(nodes), dpr=len(dpr), reuse=len(reuse)),
        timer_samples_separate=True, final_freeze=False), indent=2)+'\n')
    (output / 'README.md').write_text('# Historical parameter pre-release before r17 board test\n\n'
        'Sources: r4 canonical 79-case evidence and available r12-r16 raw board archives; r17 is pending.\n'
        'Raw rows preserve warmups but statistics exclude warmups and failed/unavailable observations. No tails are removed.\n'
        'Timer NPU observations use separate TIMER keys and never update real NPU parameters.\n'
        'Completed r14 operations are retained despite run trace loss; they do not prove full-run completion or deadlines.\n'
        'DPR statistics separate ACTUAL_DPR from INITIAL_BYPASS; reuse/verification is not DPR. Load envelope is not pure configuration activity.\n'
        'Parameter classes retain frozen node aliases and CPU/RP identity. Different modes/rounds remain tagged in each raw row.\n'
        'proposed_scheduling_demand_ns is a provisional observation-coverage floor: max(old reserved, ceil observed max to 1ms).\n'
        'It is NOT a new safe upper bound or WCET. No new 25%/2x/3x margin is assumed. Final suggested budgets remain null pending r17 and joint review.\n'
        'API time, CPU service, processor energy activity and end-to-end waiting must not be interchanged.\n'
        'To add r17, place its raw results archive beside prior runs and regenerate to a new local output; review before publishing.\n')
    (output / 'scheduler_implementation_notes.md').write_text('# r17 implementation and review boundary\n\n'
        'Range leases: shared reads; overlapping read/write or writes conflict; file aliases share inode identity; acquisition is all-or-none.\n'
        'Hardware W3/Rec/RP protections remain. Byte disjointness is not a proof of DMA/DDR independence.\n'
        'DPR demand settles separately from compute, retaining per-phase cumulative debits and all previous Soft commitments.\n'
        'Only existing cooperative private CPU implementations may use distinct CPU eligibility; accelerator admission remains unchanged.\n'
        'Fatal Trace/device failures, infeasible prediction and unbounded Hard CPU work remain blocking. Measured checkpoint gaps are not certified bounds.\n'
        'Runtime uses events and predictive/budget/admission boundaries; unknown in-flight overrun monitoring is bounded and cannot authorize unsafe Soft work.\n'
        'Wall and control-thread service costs are separate. P95 is an upper histogram bound (25us buckets), not an exact percentile.\n'
        'No frozen mapping, RTA result, historical raw record or hardware protocol is rewritten. r17 board test and mainline1 reanalysis remain required.\n')
    (output / 'SHA256SUMS').write_text(''.join(digest(path)+'  '+path.name+'\n' for path in sorted(output.iterdir()) if path.is_file()))
    return dict(output=str(output), sources=len(sources), missing=missing, nodes=len(nodes), dpr=len(dpr), reuse=len(reuse), frozen=False)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description='Summarize existing evidence only; never runs hardware or changes frozen budgets')
    parser.add_argument('--shared', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--repository', type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    print(json.dumps(generate(args.shared, args.output, args.repository), indent=2))
