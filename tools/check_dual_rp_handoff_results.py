import argparse
import hashlib
import json
from pathlib import Path
import struct


def check(run, root=None):
    run = Path(run)
    root = Path(root) if root is not None else Path(__file__).resolve().parents[1]
    report = json.loads((run / 'result.json').read_text())
    if not report.get('passed') or not report.get('handoff_verified') or not report.get('hardware_executed'):
        raise ValueError('probe did not finish both numerical tests')
    if report.get('npu_sessions_created') or report.get('dpr_count'):
        raise ValueError('fixed-RM test must not introduce NPU or DPR')
    for name in ['serial', 'handoff']:
        result = report[name]
        if not result['hardware_success'] or result.get('phase') != 8 or not result['rp0_reference_bit_exact'] or not result['image_reference_bit_exact']:
            raise ValueError('hardware/numeric check failed: ' + name)
        for suffix in ['rp0', 'image']:
            data = (run / (name + '-' + suffix + '.bin')).read_bytes()
            if hashlib.sha256(data).hexdigest() != result[suffix + '_output_sha256']:
                raise ValueError('returned output SHA mismatch')
        writer = result['writer_final']
        if len(writer) != 10 or writer[0]&0x37 != 0x21 or writer[1]&0xeb != 0xeb or writer[1]&0x314 or writer[2] or writer[3] != writer[4] or writer[5] or writer[6] != 409600 or writer[7] != 204800 or writer[8] != 204800 or writer[9] != 0x57520002:
            raise ValueError('invalid Writer completion witness')
    if (report['handoff']['writer_final'][3]-report['serial']['writer_final'][3]) % 2**32 != 12800:
        raise ValueError('ImageMake second-frame Writer generation count differs')
    if report['serial'].get('generation') != 1 or report['handoff'].get('generation') != 2:
        raise ValueError('host transaction generation differs')
    if (run / 'serial-image.bin').read_bytes() != (run / 'handoff-image.bin').read_bytes():
        raise ValueError('ImageMake serial/handoff output differs')
    asset = json.loads((root / 'config/applications/eo_reference.json').read_text())['assets']['hard_tensor']
    relative = Path(asset['path'])
    if relative.is_absolute() or '..' in relative.parts:
        raise ValueError('reference path escapes deployment')
    reference = (root / relative).read_bytes()
    if len(reference) != 1638400 or hashlib.sha256(reference).hexdigest() != asset['sha256']:
        raise ValueError('ImageMake frozen reference identity differs')
    if (run / 'handoff-image.bin').read_bytes() != reference[:819200]:
        raise ValueError('actual ImageMake result differs from frozen reference')
    baseline = (run / 'serial-rp0.bin').read_bytes()
    actual = (run / 'handoff-rp0.bin').read_bytes()
    if report['stage'] == 'nms':
        if baseline[:4] != actual[:4] or baseline[8:] != actual[8:]:
            raise ValueError('NMS serial/handoff differs beyond its required per-request sequence')
        count = report['nms_boxes']
        if not 1 <= count <= 8192 or report['nms_input_source'] != 'DETERMINISTIC_DUPLICATE_PAIRS_CLASS_AWARE_EXISTING_INTEGER_ORACLE_V1':
            raise ValueError('unknown NMS test-vector contract')
        words = (count+31)//32
        expected = [0]*words
        for index in range(count):
            if index % 2 == 0 or index//2 % 5 == 0:
                expected[index//32] |= 1 << (index % 32)
        for sequence, data in [(1, baseline), (2, actual)]:
            if len(data) != 32+4*words or list(struct.unpack('<8I', data[:32])) != [0x4e4d5231, sequence, 0, count, words, 6+3*count, 0x4e4d1001, 0]:
                raise ValueError('NMS header/generation differs')
            if list(struct.unpack('<'+'I'*words, data[32:])) != expected:
                raise ValueError('actual NMS class-aware suppression mask differs')
    elif baseline != actual:
        raise ValueError('FFT serial/handoff differs')
    elif hashlib.sha256(actual).hexdigest() != report['fft_reference_sha256']:
        raise ValueError('actual FFT differs from its SHA-verified golden vector')
    order = ['rp0_input_submit_ns', 'rp0_input_dma_done_ns', 'guard2_confirm_ns', 'route1_ack_ns',
             'image_input_submit_ns', 'image_input_dma_done_ns', 'image_receiver_delivered_ns',
             'route0_ack_ns', 'guard3_confirm_ns', 'rp0_result_dma_done_ns', 'writer_last_b_observed_ns', 'both_cpu_visible_ns']
    timeline = report['handoff']['timeline']
    values = [timeline[key] for key in order]
    if any(value <= 0 for value in values) or values != sorted(values):
        raise ValueError('invalid phase handoff event order')
    if report.get('arithmetic_overlap_proven'):
        raise ValueError('current interface does not supply arithmetic-busy evidence')
    return dict(phase_handoff_numeric_passed=True, stage=report['stage'], arithmetic_overlap_proven=False,
                writer_last_b_observation_only=True, full_runtime_integration_validated=False)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description='Check returned actual outputs and phase witnesses; never executes hardware')
    parser.add_argument('run', type=Path)
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    try:
        print(json.dumps(check(args.run, args.root), indent=2))
    except (OSError, ValueError, KeyError) as error:
        print(json.dumps(dict(phase_handoff_numeric_passed=False, error=str(error))))
        raise SystemExit(2)
