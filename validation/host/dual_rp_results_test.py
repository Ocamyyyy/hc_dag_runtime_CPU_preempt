import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys
import tempfile

root = Path(sys.argv[1])
spec = importlib.util.spec_from_file_location('checker', root / 'tools/check_dual_rp_handoff_results.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
with tempfile.TemporaryDirectory() as directory:
    run = Path(directory)
    (run / 'config/applications').mkdir(parents=True)
    golden = bytes(1638400)
    (run / 'golden.bin').write_bytes(golden)
    (run / 'config/applications/eo_reference.json').write_text(json.dumps(dict(assets=dict(hard_tensor=dict(
        path='golden.bin', sha256=hashlib.sha256(golden).hexdigest())))))
    report = dict(passed=True, handoff_verified=True, hardware_executed=True, npu_sessions_created=0,
                  dpr_count=0, arithmetic_overlap_proven=False, stage='nms', nms_boxes=3,
                  nms_input_source='DETERMINISTIC_DUPLICATE_PAIRS_CLASS_AWARE_EXISTING_INTEGER_ORACLE_V1')
    order = ['rp0_input_submit_ns', 'rp0_input_dma_done_ns', 'guard2_confirm_ns', 'route1_ack_ns',
             'image_input_submit_ns', 'image_input_dma_done_ns', 'image_receiver_delivered_ns',
             'route0_ack_ns', 'guard3_confirm_ns', 'rp0_result_dma_done_ns', 'writer_last_b_observed_ns', 'both_cpu_visible_ns']
    for sequence, prefix in [(1, 'serial'), (2, 'handoff')]:
        packet = struct.pack('<9I', 0x4e4d5231, sequence, 0, 3, 1, 15, 0x4e4d1001, 0, 7)
        (run / (prefix+'-rp0.bin')).write_bytes(packet)
        (run / (prefix+'-image.bin')).write_bytes(golden[:819200])
        report[prefix] = dict(hardware_success=True, phase=8, generation=sequence, rp0_reference_bit_exact=True, image_reference_bit_exact=True,
            rp0_output_sha256=hashlib.sha256(packet).hexdigest(), image_output_sha256=hashlib.sha256(golden[:819200]).hexdigest(),
            writer_final=[0x21, 0xeb, 0, sequence*12800, sequence*12800, 0, 409600, 204800, 204800, 0x57520002],
            timeline={key: index+1 for index, key in enumerate(order)})
    (run / 'result.json').write_text(json.dumps(report))
    assert module.check(run, run)['phase_handoff_numeric_passed']
    for mutation in ['bad_reference', 'wrong_mask', 'wrong_timeline', 'overlap_claim']:
        changed = json.loads(json.dumps(report))
        if mutation == 'bad_reference':
            (run / 'golden.bin').write_bytes(b'wrong')
        elif mutation == 'wrong_mask':
            data = bytearray((run / 'handoff-rp0.bin').read_bytes());data[-1]=1
            (run / 'handoff-rp0.bin').write_bytes(data)
            changed['handoff']['rp0_output_sha256']=hashlib.sha256(data).hexdigest()
        elif mutation == 'wrong_timeline':
            changed['handoff']['timeline']['guard2_confirm_ns']=99
        else:
            changed['arithmetic_overlap_proven']=True
        (run / 'result.json').write_text(json.dumps(changed))
        try:
            module.check(run, run)
        except ValueError:
            pass
        else:
            raise AssertionError('invalid evidence accepted: '+mutation)
        (run / 'golden.bin').write_bytes(golden)
        (run / 'handoff-rp0.bin').write_bytes(struct.pack('<9I', 0x4e4d5231, 2, 0, 3, 1, 15, 0x4e4d1001, 0, 7))
print('DUAL_RP_RESULTS_PASS independent actual bytes/reference/generation/timeline checks; no unsupported compute-overlap claim')
