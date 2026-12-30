import argparse
import hashlib
import json
from pathlib import Path


def inspect(root):
    root = Path(root).resolve()
    contract = json.loads((root / 'config/hardware/w3_resource_constraints.json').read_text())

    def checked(relative, checksum):
        path = Path(relative)
        if path.is_absolute() or '..' in path.parts:
            raise ValueError('invalid evidence path')
        if hashlib.sha256((root / path).read_bytes()).hexdigest() != checksum:
            raise ValueError('evidence SHA mismatch: ' + relative)

    checked(contract['firmware_inventory'], contract['firmware_inventory_sha256'])
    for source in contract['sources']:
        checked(source['path'], source['sha256'])
    inventory = json.loads((root / contract['firmware_inventory']).read_text())
    manifest = json.loads((root / contract['sources'][1]['path']).read_text())
    native = {entry['filename']: entry['archive_BIN'] for entry in manifest['six_standard_RMs']}
    if len(native) != 6 or len(inventory['firmware']) != 6:
        raise ValueError('six firmware identities required')
    for entry in inventory['firmware']:
        source = native.get(entry['basename'], {})
        if any(source.get(key) != entry[key] for key in ['bytes', 'sha256']):
            raise ValueError('firmware identity differs from TRY9 native release: ' + entry['basename'])
    return dict(schema='w3-resource-inspection-v1', evidence_verified=True, firmware_identities_verified=6,
                hardware_executed=False, live_sysfs_or_memory_checked=False,
                resources=contract['resources'], stages=contract['validation_stages'],
                release_conditions=contract['release_conditions'], requires_hardware_reply=contract['requires_hardware_reply'],
                runtime_resource_contract_loaded=False, new_parallel_backend_implemented=False,
                standalone_phased_probe_implemented=True, candidate_board_validated=False)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description='Read-only constraint inspection; never configures or starts hardware')
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument('--stage', choices=['A', 'B', 'C', 'D'])
    args = parser.parse_args()
    try:
        report = inspect(args.root)
        if args.stage:
            report['selected_stage'] = report['stages'][args.stage]
        print(json.dumps(report, indent=2))
        raise SystemExit(3 if args.stage == 'B' else 0)
    except (OSError, ValueError, KeyError) as error:
        print(json.dumps(dict(evidence_verified=False, hardware_executed=False, error=str(error))))
        raise SystemExit(2)
