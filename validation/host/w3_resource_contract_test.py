import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import shutil

root = Path(sys.argv[1])
spec = importlib.util.spec_from_file_location('w3_inspector', root / 'tools/inspect_w3_resources.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
report = module.inspect(root)
assert report['firmware_identities_verified'] == 6
assert not report['hardware_executed'] and not report['new_parallel_backend_implemented']
contract = json.loads((root / 'config/hardware/w3_resource_constraints.json').read_text())
assert {entry['logical_id'] for entry in contract['resources'] if 'logical_id' in entry} == {10, 11, 20, 99}
operations = contract['operation_resources_serial']
assert set(operations['rp0_fft_nms']) & set(operations['rp1_imagemake']) >= {'AXI_DMA_ROUTER', 'PS_ARENA_OWNERSHIP', 'GPIO_MAILBOX'}
assert 'STATIC_WRITER' in operations['rp1_imagemake']
assert 'REC' not in operations['npu_upload_or_full_forward']
assert 'CDMA' not in operations['rp0_fft_nms']
assert not contract['implemented_profiles']['fft-npu-window']['rta_eligible']
for stage in ['A', 'B']:
    result = subprocess.run([sys.executable, str(root / 'tools/inspect_w3_resources.py'), '--root', str(root), '--stage', stage], capture_output=True, text=True)
    assert result.returncode == (3 if stage=='B' else 0) and not json.loads(result.stdout)['hardware_executed']
assert not contract['implemented_profiles']['fixed-rm-handoff-candidate']['board_validated']
assert not contract['implemented_profiles']['fixed-rm-handoff-candidate']['generic_runtime_integrated']
with tempfile.TemporaryDirectory() as temporary:
    copy = Path(temporary)
    for relative in ['config/hardware/w3_resource_constraints.json', contract['firmware_inventory']] + [entry['path'] for entry in contract['sources']]:
        path = copy / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(root / relative, path)
    (copy / contract['sources'][0]['path']).write_text('changed evidence')
    try:
        module.inspect(copy)
    except ValueError:
        pass
    else:
        raise AssertionError('modified evidence accepted')
print('W3_RESOURCE_CONTRACT_PASS evidence SHA/native firmware identity/fail-closed stages/no false parallel claim')
