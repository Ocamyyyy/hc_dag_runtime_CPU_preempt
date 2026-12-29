import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1048576), b""):
            result.update(block)
    return result.hexdigest()


def prepare(manifest, source, target, apply=False):
    source, target = Path(source).resolve(), Path(target).resolve()
    if manifest.get("schema") != "formal-pilot-firmware-inventory-v1":
        raise ValueError("unsupported firmware inventory")
    if apply and not manifest.get("selection_confirmed", False):
        raise ValueError("explicitly selected current-shell firmware manifest required; reference inventory is not a deployment")
    if not source.is_dir() or not target.is_dir():
        raise ValueError("source and firmware directories must already exist; no automatic mkdir/chmod/system changes")
    files, names = [], set()
    for entry in manifest["firmware"]:
        name = entry["basename"]
        if not name or Path(name).name != name or name in (".", "..") or name in names or any(
                not (character.isascii() and (character.isalnum() or character in "._-")) for character in name):
            raise ValueError("invalid or duplicate registered firmware basename")
        names.add(name)
        original, destination = source / name, target / name
        if original.is_symlink() or not original.is_file() or original.stat().st_size != entry["bytes"] or digest(original) != entry["sha256"]:
            raise ValueError("missing or mismatched source firmware: " + name)
        exists = destination.exists()
        if destination.is_symlink() or (exists and (not destination.is_file() or destination.stat().st_size != entry["bytes"] or digest(destination) != entry["sha256"])):
            raise ValueError("refusing to overwrite different existing firmware: " + name)
        files.append((entry, original, destination, exists))
    report = []
    for entry, original, destination, exists in files:
        if apply and not exists:
            created = False
            try:
                with destination.open("xb") as output:
                    created = True
                    with original.open("rb") as input_stream:
                        shutil.copyfileobj(input_stream, output, 1048576)
                    output.flush()
                    os.fsync(output.fileno())
                if digest(destination) != entry["sha256"]:
                    raise ValueError("copied firmware digest mismatch")
            except Exception:
                if created:
                    destination.unlink()
                raise
        report.append(dict(basename=entry["basename"], action="UNCHANGED" if exists else "COPIED" if apply else "WOULD_COPY"))
    return dict(schema="firmware-preparation-report-v1", applied=apply, files=report,
                manager_flags_written=False, manager_firmware_written=False, reconfiguration_performed=False)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Pre-stage explicitly registered firmware once; never writes FPGA Manager or loads a bitstream")
    parser.add_argument("--manifest", required=True, type=Path)
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--firmware-root", type=Path, default=Path("/lib/firmware"))
    parser.add_argument("--apply", action="store_true")
    options = parser.parse_args()
    print(json.dumps(prepare(json.loads(options.manifest.read_text()), options.source, options.firmware_root, options.apply), indent=2))
