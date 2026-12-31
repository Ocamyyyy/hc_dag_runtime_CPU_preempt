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
                for version in ['r12', 'r13', 'r14', 'r15', 'r16', 'r17', 'r18', 'r20', 'r21', 'r22']}
    archives['r21'] = sorted(shared.glob('r21-three-rm-*.tar.gz'))
    archives['r22'] = sorted(set(shared.glob('r22-three-rm-*.tar.gz')) | set(shared.glob('r22-directed-*.tar.gz')))
    for version, paths in archives.items():
        if not paths:
            missing.append(dict(version=version, reason='PENDING_BOARD_RUN' if version in ['r17', 'r18', 'r22'] else 'RAW_ARCHIVE_NOT_FOUND'))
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
                            if row.get('event') in ['NODE_READY', 'SUBMIT', 'NODE_COMPLETE', 'CONFIG_COMPLETE', 'CONFIG_REUSE', 'RESIDENCY_VERIFY_COMPLETE', 'RUNTIME_STATE', 'SCHEDULER_METRICS']:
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
            ready_times, submit_times = {}, {}
            for row in events:
                event, tags = row['event'], row.get('tags', {})
                key = (row.get('job_id'), row.get('node_id'))
                if event == 'NODE_READY':
                    ready_times[key] = row.get('time_us')
                    continue
                if event == 'SUBMIT':
                    submit_times[key] = row.get('time_us')
                    continue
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
                            ready_us=ready_times.get(key), submit_begin_us=tags.get('submit_begin_us', submit_times.get(key)),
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
            walls = [number(row.get('wall_us')) * 1000 for row in valid if number(row.get('wall_us')) >= 0]
            result.append(dict(parameter_key=key, category=category, **summarize(valid),
                               wall_minimum_ns=min(walls) if walls else None,
                               wall_mean_ns=statistics.mean(walls) if walls else None,
                               wall_maximum_ns=max(walls) if walls else None,
                               original_r4_reserved_ns=next((item['proposed_scheduling_demand_ns'] for item in parameters['parameter_classes']+parameters['DPR'] if item['parameter_key']==key), None),
                               per_version_max_ns=by_version, budget_overruns=len(overruns),
                               maximum_overrun_ratio=max((row['demand_ns']/row['reserved_ns'] for row in overruns), default=0),
                               conditions=sorted({str(row.get('basis')) + '/' + str(row.get('sar_mode')) + '/' + str(row.get('eo_mode')) + '/' + str(row.get('components', {}).get('lease_mode', 'legacy_unspecified')) + '/' + str(row.get('components', {}).get('sar_reference_storage', 'legacy_unspecified')) for row in valid})))
        return result

    node_stats, dpr_stats, reuse_stats = statistics_rows(nodes), statistics_rows(dpr), statistics_rows(reuse)
    model_stats = statistics_rows([row for row in nodes if str(row.get('case_id', '')).startswith('MODEL:')])
    proposals = json.loads(json.dumps(parameters))
    observed_versions = sorted({row['version'] for row in nodes})
    review_status = 'PENDING_MAINLINE1_AND_MAINLINE2_REVIEW' if 'r18' in observed_versions else 'PENDING_R18_AND_JOINT_REVIEW'
    proposals.update(version='r22-preboard-final-parameter-observations-v1', eligible_for_formal_parameter_freeze=False,
                     deterministic_RTA_input_ready=False, requires_adapter_and_boundary_review=True,
                     final_r17_board_results_available='r17' in observed_versions,
                     r21_three_rm_board_results_available='r21' in observed_versions,
                     r22_board_results_available='r22' in observed_versions,
                     r18_observations_available='r18' in observed_versions,
                     empirical_margin_policy='NOT_FIXED_' + review_status,
                     minimum_is_theoretical_lower_bound=False, measured_shared_resource_concurrency=False,
                     runtime_revision='r17 interval leases/event boundaries retained; r18 acceptance reviewed separately from parameter observations',
                     resource_constraints=['same RP compute/config exclusive', 'single Rec', 'FPGA W3 DMA/Router shared protection retained',
                                           'NPU timer20 single nonpreemptive; no DMA/Rec; not a real NPU measurement',
                                           'real NPU20 uses resident Hard640/Soft352 sessions; serial W3 shared protection retained',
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
                            energy_activity_basis='CPU_THREAD_SERVICE' if entry.get('resource', '').startswith('CPU') else 'UNAVAILABLE_PURE_ACCELERATOR_ACTIVITY_NOT_MEASURED',
                            energy_activity_reference_ns=observed if entry.get('resource', '').startswith('CPU') and observed >= 0 else None,
                            merged_valid_samples=len(candidates), original_r4_formal_max_ns=entry.get('formal_max_ns'),
                            original_r4_formal_samples=entry.get('formal_samples_total', entry.get('formal_samples')),
                            formal_max_ns=observed, formal_samples_total=len(candidates),
                            observed_min_ns=min((row['demand_ns'] for row in candidates), default=None),
                            statistics_scope='valid r4 formal samples plus all available completed historical joint-operation observations; warmups and timers excluded; physical and timer populations separated',
                            proposed_scheduling_demand_ns=floor, proposal_scope='OBSERVATION_COVERAGE_FLOOR_NOT_SAFE_UPPER_BOUND',
                            suggested_final_reservation_ns=None, margin_fraction=None, recommended_margin=review_status,
                            real_activity_ns=None, energy_basis='CPU measured service; device activity unavailable unless independently instrumented; API is not pure IP energy time')
            if section == 'DPR':
                proposal['formal_samples'] = len(candidates)
            comparisons.append(dict(parameter_key=key, old_reserved_ns=entry['proposed_scheduling_demand_ns'],
                                    merged_observed_max_ns=observed, provisional_observation_coverage_floor_ns=floor,
                                    final_reservation_ns=None, status=review_status))
    for filename, rows in [('raw_node_samples.csv', nodes), ('raw_dpr_samples.csv', dpr), ('raw_reuse_samples.csv', reuse),
                           ('node_execution_statistics.csv', node_stats), ('dpr_statistics.csv', dpr_stats), ('reuse_statistics.csv', reuse_stats),
                           ('runtime_overhead_statistics.csv', overhead), ('old_new_parameter_comparison.csv', comparisons)]:
        write_csv(output / filename, rows)
    write_csv(output / 'model_switch_statistics.csv', model_stats)
    write_csv(output / 'raw_timing_components.csv', native_timings)
    write_csv(output / 'budget_overrun_statistics.csv', [row for row in node_stats+dpr_stats if row['budget_overruns']])
    (output / 'parameters_for_reanalysis.json').write_text(json.dumps(proposals, indent=2)+'\n')
    write_csv(output / 'execution_statistics.csv', node_stats)
    components = []
    predictions = []
    for sample in nodes + dpr:
        tags = sample.get('components', {})
        for name, value in tags.items():
            if name.startswith('component_') or name in ('worker_queue_wait_us', 'shared_resource_wait_us', 'reference_read_us', 'device_api_us', 'hardware_active_us'):
                components.append(dict(version=sample['version'], source=sample['source'], job_id=sample.get('job_id'),
                    node_id=sample.get('node_id'), resource=sample.get('resource'), component=name,
                    value_us=number(value), additive=False, included_in_full_API=True,
                    timing_simulated=sample.get('timing_simulated', False)))
        if sample.get('category', 'NODE') == 'NODE' and number(tags.get('initial_planned_start_us')) >= 0:
            predictions.append(dict(version=sample['version'], source=sample['source'], job_id=sample.get('job_id'),
                node_id=sample.get('node_id'), resource=sample.get('resource'),
                **{key: number(tags.get(key)) for key in ('initial_planned_start_us', 'initial_planned_end_us',
                    'submitted_planned_start_us', 'submitted_planned_end_us', 'submit_begin_us', 'accepted_return_us')},
                actual_start_us=sample.get('start_us'), actual_end_us=sample.get('end_us'),
                ready_us=sample.get('ready_us'),
                actual_demand_ns=sample['demand_ns'], prediction_is_RTA_bound=False))
    write_csv(output / 'timing_components.csv', components)
    write_csv(output / 'prediction_actual_comparison.csv', predictions)
    local_probe = shared / 'r21-local-dpr-20230302-130821.logs.tar.gz'
    local_verified = local_probe.is_file() and source(local_probe, 'r21-local-preservation') == '1c54d545dab7b2faf80ab94f469a2eb5971ee6f0ec6cb08d5788f08ceafa3d08'
    r21_verified = any(item['version'] == 'r21' and item['sha256'] == '5c5049e58e8f421a9cd68e7dec179347158a2268a5a622912abdf5290f89138e' for item in sources)
    resource_constraints = dict(schema='verified-resource-analysis-boundary-v1', status='R22_BOARD_REVIEW_PENDING_NOT_FINAL_FROZEN',
        analysis_default_serial_device_domain=True, same_RP_compute_and_DPR_exclusive=True,
        shared_Rec_exclusive=True, NPU_single_nonpreemptive=True, NPU_uses_Rec=False,
        shared_DMA_Router_requires_generation_complete_and_RX_ownership=True,
        range_disjoint_buffers_prove_physical_independence=False,
        verified_evidence=[dict(scope='r21 finite three-RM 8Job/102node completion with original shared-domain protection',
                                raw_evidence_verified=r21_verified, real_NPU=True, runtime_handoff_triggered=False, compute_overlap_proven=False),
                           dict(scope='r21 local RP0 DPR preserves completed RP1 Soft352 output',
                                raw_evidence_verified=local_verified, non_target_compute_active=False, compute_DPR_overlap_proven=False)],
        excluded_analysis_assumptions=['unqualified generic dual-RP handoff', 'RP1 active Writer plus RP0 DPR',
                                       'real NPU active plus DPR', 'API overlap equals pure core overlap'],
        safety_guarantee='No new RTA certificate; use candidates only after matched board evidence and analysis review')
    (output / 'resource_constraints.json').write_text(json.dumps(resource_constraints, indent=2)+'\n')
    (output / 'three_rm_mapping.json').write_text((repository / 'config/experiments/three_rm_profile.json').read_text())
    (output / 'source_manifest.json').write_text(json.dumps(dict(schema='historical-calibration-evidence-v1', sources=sources,
        generator_sha256=digest(Path(__file__)),
        missing_evidence=missing, warmups_excluded=True, no_outlier_removal=True, original_sources_modified=False,
        observed_versions=observed_versions, samples=dict(nodes=len(nodes), dpr=len(dpr), reuse=len(reuse)),
        timer_samples_separate=True, final_freeze=False), indent=2)+'\n')
    (output / 'README.md').write_text('# r22前最终参数整理预版本（未冻结）\n\n'
        + 'Observed node versions: ' + ', '.join(observed_versions) + '. Missing evidence is listed in source_manifest.json.\n'
        + 'Sources: r4 canonical 79-case evidence and available r12-r22 raw board archives. r22 samples remain pending until user board return. See 中文参数报告.md.\n'
        'Raw rows preserve warmups but statistics exclude warmups and failed/unavailable observations. No tails are removed.\n'
        'Timer NPU observations use separate TIMER keys and never update real NPU parameters.\n'
        'Completed r14 operations are retained despite run trace loss; they do not prove full-run completion or deadlines.\n'
        'DPR statistics separate ACTUAL_DPR from INITIAL_BYPASS; reuse/verification is not DPR. Load envelope is not pure configuration activity.\n'
        'Parameter classes retain frozen node aliases and CPU/RP identity. Different modes/rounds remain tagged in each raw row.\n'
        'proposed_scheduling_demand_ns is a provisional observation-coverage floor: max(old reserved, ceil observed max to 1ms).\n'
        'It is NOT a new safe upper bound or WCET. No new 25%/2x/3x margin is assumed. Final suggested budgets remain null pending joint review.\n'
        'API time, CPU service, processor energy activity and end-to-end waiting must not be interchanged.\n'
        'To add r18, place its raw results archive beside prior runs and regenerate to a new local output; review before publishing.\n')
    chinese = ['# 历史参数汇总与r18真实NPU对照准备', '',
        '节点证据版本：' + '、'.join(observed_versions) + '。r18是否已收到原始节点证据：' + str('r18' in observed_versions) + '。',
        '此报告不是最终参数冻结或板级验收结论。具体缺项、原始包路径与SHA见source_manifest.json。', '',
        '## 统计边界',
        '- CPU以线程服务时间统计；墙钟占用、排队、文件I/O和安全点间隔另见原始行及components，不得忽略其响应时间影响。',
        '- FPGA/NPU以完整设备API统计；RUN至层完成、上传、回传、lease/fsync为分项，不将嵌套项相加，也不将完整API当作纯硬核活动。',
        '- TIMER类别不进入真实NPU参数；预热、失败及不可用值不进入有效样本统计；保留历史长尾及部分实验中已完成操作。',
        '- DPR、初始化Bypass、配置复用及驻留验证分开统计；未取得独立活动时间时能耗输入为不可用。',
        '- proposed_scheduling_demand_ns仅覆盖旧预算与向上取整至1ms的历史最大观测，不是安全上界；最终建议仍为空，不重复叠加经验裕量。', '',
        '## 节点有效样本与最大观测', '', '| 参数类别 | 样本数 | 最大观测/ms | 超预算数 |', '|---|---:|---:|---:|']
    for row in node_stats:
        chinese.append('| {} | {} | {} | {} |'.format(row['parameter_key'], row['samples'],
            '-' if row['maximum_ns'] is None else f"{row['maximum_ns']/1000000:.6f}", row['budget_overruns']))
    chinese += ['', '## 当前资源约束', *['- ' + item for item in proposals['resource_constraints']], '',
        '本轮不修改部署合同、RTA、映射或历史原始数据；r22结果回传后再增量整理并与主线①共同确认正式预留。']
    (output / '中文参数报告.md').write_text('\n'.join(chinese)+'\n', encoding='utf-8')
    (output / 'scheduler_implementation_notes.md').write_text('# r17 implementation and review boundary\n\n'
        'Range leases: shared reads; overlapping read/write or writes conflict; file aliases share inode identity; acquisition is all-or-none.\n'
        'Hardware W3/Rec/RP protections remain. Byte disjointness is not a proof of DMA/DDR independence.\n'
        'DPR demand settles separately from compute, retaining per-phase cumulative debits and all previous Soft commitments.\n'
        'Only existing cooperative private CPU implementations may use distinct CPU eligibility; accelerator admission remains unchanged.\n'
        'Fatal Trace/device failures, infeasible prediction and unbounded Hard CPU work remain blocking. Measured checkpoint gaps are not certified bounds.\n'
        'Runtime uses events and predictive/budget/admission boundaries; unknown in-flight overrun monitoring is bounded and cannot authorize unsafe Soft work.\n'
        'Wall and control-thread service costs are separate. P95 is an upper histogram bound (25us buckets), not an exact percentile.\n'
        'No frozen mapping, RTA result, historical raw record or hardware protocol is rewritten. Board acceptance is reviewed separately; mainline1 reanalysis remains required.\n')
    (output / 'SHA256SUMS').write_text(''.join(digest(path)+'  '+path.name+'\n' for path in sorted(output.iterdir()) if path.is_file()))
    return dict(output=str(output), sources=len(sources), missing=missing, nodes=len(nodes), dpr=len(dpr), reuse=len(reuse), frozen=False)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description='Summarize existing evidence only; never runs hardware or changes frozen budgets')
    parser.add_argument('--shared', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--repository', type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    print(json.dumps(generate(args.shared, args.output, args.repository), indent=2))
