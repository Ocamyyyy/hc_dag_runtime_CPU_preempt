"""Verify a detached, read-only handoff package without the parent repository."""
import argparse
import hashlib
import json
from pathlib import Path


def verify(root):
    root=Path(root).resolve();manifest=json.loads((root/'manifest.json').read_text(encoding='utf-8'))
    for item in manifest['files']:
        path=(root/item['path']).resolve()
        if not path.is_relative_to(root):raise ValueError('Manifest path escapes package')
        if hashlib.sha256(path.read_bytes()).hexdigest()!=item['sha256']:
            raise ValueError(f'Payload SHA mismatch: {item["path"]}')
    data=json.loads((root/'runtime_interface.json').read_text(encoding='utf-8'))
    digest=data.pop('input_sha256')
    if hashlib.sha256(json.dumps(data,sort_keys=True).encode()).hexdigest()!=digest:
        raise ValueError('Runtime interface canonical SHA mismatch')
    data['input_sha256']=digest
    schema=json.loads((root/'runtime_interface.schema.json').read_text(encoding='utf-8'))
    if set(schema['required'])-data.keys():raise ValueError('Missing schema-required fields')
    if data['schema']!=schema['properties']['schema']['const']:raise ValueError('Schema version mismatch')
    for item in [*data['sources'],*(t['graph_contract'] for t in data['task_contracts'])]:
        path=Path(item['path'])
        if path.is_absolute() or '\\' in item['path'] or ':' in item['path']:
            raise ValueError('Deployment source reference is not package-relative')
        resolved=(root/path).resolve()
        if not resolved.is_relative_to(root):raise ValueError('Source reference escapes package')
        if hashlib.sha256(resolved.read_bytes()).hexdigest()!=item['sha256']:
            raise ValueError('Graph/source evidence mismatch')
    expected={p['path'] for p in manifest['files']}|{'manifest.json','SHA256SUMS'}
    actual={p.relative_to(root).as_posix() for p in root.rglob('*') if p.is_file()
            and '__pycache__' not in p.parts and p.suffix!='.pyc'}
    if actual!=expected:raise ValueError('Unlisted/missing package payload')
    sums={line.split('  ',1)[1]:line.split('  ',1)[0] for line in (root/'SHA256SUMS').read_text().splitlines()}
    for path,digest in sums.items():
        if hashlib.sha256((root/path).read_bytes()).hexdigest()!=digest:raise ValueError('SHA256SUMS mismatch')
    return dict(status='VERIFIED',payload_files=len(manifest['files']),
        source_commit=manifest['source_commit'],schema_check='required fields/version; not full JSONSchema evaluation')


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--package',type=Path,default=Path(__file__).resolve().parents[1])
    a=p.parse_args();print(json.dumps(verify(a.package),ensure_ascii=False))


if __name__=='__main__':main()
