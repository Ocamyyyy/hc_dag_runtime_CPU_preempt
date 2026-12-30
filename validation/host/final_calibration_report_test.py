import csv
import importlib.util
import json
from pathlib import Path
import sys
import tarfile
import tempfile
import io

root = Path(sys.argv[1])
spec = importlib.util.spec_from_file_location('final_report', root / 'tools/final_calibration_report.py')
report = importlib.util.module_from_spec(spec)
spec.loader.exec_module(report)
with tempfile.TemporaryDirectory(prefix='hc-final-calibration-') as temporary:
    shared = Path(temporary)
    calibration = shared / 'calibration'
    calibration.mkdir()
    parameters = dict(parameter_classes=[dict(parameter_key='sar:S2:CPU0', application='hard_sar', resource='CPU0',
        representative_node='S2_0', node_aliases=['S2_0'], proposed_scheduling_demand_ns=1000000)], DPR=[])
    (calibration / 'parameters_for_reanalysis.json').write_text(json.dumps(parameters))
    (calibration / 'provenance.json').write_text('{}')
    fields = ['case_id', 'resource_id', 'phase', 'status', 'processor_service_us', 'device_api_us', 'node_id', 'request_id', 'sample_id', 'function_id']
    with (calibration / 'raw_samples.csv').open('w', newline='') as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        for phase, service in [('warmup', 9999), ('measurement', 20)]:
            writer.writerow(dict(case_id='SAR:S2_0:r0', resource_id=0, phase=phase, status='SUCCEEDED',
                processor_service_us=service, device_api_us=21, node_id='S2_0', request_id=1, sample_id=0, function_id=100))
    node = dict(event='NODE_COMPLETE', job_id='soft_eo_1_job1', node_id='E2_NPU', request_id=3, resource_id=20,
        task_id='soft_eo_1', error_code=0, conservative_execution_us=480000, actual_occupancy_us=485000,
        processor_service_us=-1, start_us=0, end_us=485000,
        tags=dict(timing_simulated='true', backend_name='NpuTimingBackend', device_type='NPU', device_api_us='485000', function_id='420'))
    path = shared / 'r16-fixture.tar.gz'
    with tarfile.open(path, 'w:gz') as archive:
        for name, content in [('runs/fixture/events.jsonl', json.dumps(node)+'\n'),
                              ('runs/fixture/events.jsonl.status.json', json.dumps(dict(complete=True, lost=0)))]:
            data = content.encode()
            entry = tarfile.TarInfo(name)
            entry.size = len(data)
            archive.addfile(entry, io.BytesIO(data))
    result = report.generate(shared, shared / 'output', root)
    assert result['nodes'] == 3
    stats = list(csv.DictReader((shared / 'output/node_execution_statistics.csv').open(encoding='utf-8-sig')))
    assert next(row for row in stats if row['parameter_key']=='sar:S2:CPU0')['maximum_ns'] == '20000'
    assert any(row['parameter_key'].startswith('TIMER:') for row in stats)
    output = json.loads((shared / 'output/parameters_for_reanalysis.json').read_text())
    assert output['parameter_classes'][0]['proposed_scheduling_demand_ns'] == 1000000
    assert output['parameter_classes'][0]['suggested_final_reservation_ns'] is None
    assert not output['eligible_for_formal_parameter_freeze']
    assert any(item['version']=='r17' for item in json.loads((shared / 'output/source_manifest.json').read_text())['missing_evidence'])
    assert not output['r18_observations_available']
    assert any(item['version']=='r18' for item in json.loads((shared / 'output/source_manifest.json').read_text())['missing_evidence'])
    assert '不是安全上界' in (shared / 'output/中文参数报告.md').read_text(encoding='utf-8')
    for line in (shared / 'output/SHA256SUMS').read_text().splitlines():
        checksum, name = line.split('  ', 1)
        assert report.digest(shared / 'output' / name) == checksum
    actual = dict(node, request_id=4, tags=dict(node['tags'], timing_simulated='false', backend_name='NpuBackend'))
    with tarfile.open(shared / 'r18-fixture.tar.gz', 'w:gz') as archive:
        data = (json.dumps(actual)+'\n').encode()
        entry = tarfile.TarInfo('runs/fixture/events.jsonl')
        entry.size = len(data)
        archive.addfile(entry, io.BytesIO(data))
    report.generate(shared, shared / 'with-r18', root)
    merged = json.loads((shared / 'with-r18/parameters_for_reanalysis.json').read_text())
    assert merged['r18_observations_available'] and not merged['eligible_for_formal_parameter_freeze']
    stats = list(csv.DictReader((shared / 'with-r18/node_execution_statistics.csv').open(encoding='utf-8-sig')))
    assert len([row for row in stats if row['parameter_key'].startswith('TIMER:')]) == 1
    raw = list(csv.DictReader((shared / 'with-r18/raw_node_samples.csv').open(encoding='utf-8-sig')))
    assert all(not row['parameter_key'].startswith('TIMER:') for row in raw if row['version']=='r18')
print('FINAL_CALIBRATION_REPORT_PASS warmups excluded, timer segregated, no invented margin, missing evidence and SHA explicit')
