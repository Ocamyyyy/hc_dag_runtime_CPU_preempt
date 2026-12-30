import json
from pathlib import Path
import subprocess
import sys
import tempfile

executable, source = sys.argv[1:]
with tempfile.TemporaryDirectory() as directory:
    output = Path(directory) / 'no-hardware-output'
    base = [executable, '--root', source, '--output', str(output)]
    result = subprocess.run(base + ['--inspect-only'], capture_output=True, text=True)
    report = json.loads(result.stdout or result.stderr)
    assert result.returncode == 2
    assert report['stage'] == 'nms' and not report['hardware_executed']
    assert report['npu_sessions_created'] == 0 and report['dpr_count'] == 0
    assert not output.exists()
    for arguments in [['--boxes', '0'], ['--boxes', '8193'], ['--fft-mode', '4'], ['--run', '--inspect-only']]:
        result = subprocess.run(base + arguments, capture_output=True, text=True)
        assert result.returncode != 0 and not output.exists()
    result = subprocess.run(base + ['--run'], capture_output=True, text=True)
    assert result.returncode != 0 and not output.exists()
    result = subprocess.run(base + ['--inspect-only', '--stage', 'fft'], capture_output=True, text=True)
    report = json.loads(result.stderr)
    assert result.returncode == 2 and '--stage-a-result' in report['error']
    assert not report['hardware_executed'] and not output.exists()
print('DUAL_RP_CLI_PASS read-only default, explicit acknowledgment, no NPU/DPR, stage-A gate, bounded parameters')
