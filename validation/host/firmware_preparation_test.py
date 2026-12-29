import hashlib
import runpy
import sys
import tempfile
from pathlib import Path


def main():
    prepare = runpy.run_path(str(Path(sys.argv[1]) / "tools/prepare_runtime_firmware.py"))["prepare"]
    with tempfile.TemporaryDirectory(prefix="hc-firmware-preparation-") as scratch:
        root = Path(scratch)
        source, target = root / "source", root / "target"
        source.mkdir()
        target.mkdir()
        data = b"HOST_FIXTURE_NOT_A_BITSTREAM"
        (source / "unit.bin").write_bytes(data)
        entry = dict(basename="unit.bin", bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
        manifest = dict(schema="formal-pilot-firmware-inventory-v1", selection_confirmed=True, firmware=[entry])
        result = prepare(manifest, source, target)
        assert result["files"][0]["action"] == "WOULD_COPY" and not (target / "unit.bin").exists()
        result = prepare(manifest, source, target, True)
        assert result["files"][0]["action"] == "COPIED" and (target / "unit.bin").read_bytes() == data
        stamp = (target / "unit.bin").stat().st_mtime_ns
        assert prepare(manifest, source, target, True)["files"][0]["action"] == "UNCHANGED"
        assert (target / "unit.bin").stat().st_mtime_ns == stamp
        (target / "unit.bin").write_bytes(b"different version")
        try:
            prepare(manifest, source, target, True)
        except ValueError:
            pass
        else:
            raise AssertionError("different firmware must never be overwritten")
        assert (target / "unit.bin").read_bytes() == b"different version"
        manifest["selection_confirmed"] = False
        try:
            prepare(manifest, source, target, True)
        except ValueError:
            pass
        else:
            raise AssertionError("reference-only hardware must not be selected implicitly")
        manifest["selection_confirmed"] = True
        manifest["firmware"] = [dict(entry, basename="../escape.bin")]
        try:
            prepare(manifest, source, target)
        except ValueError:
            pass
        else:
            raise AssertionError("path traversal rejected")
    print("FIRMWARE_PREPARATION_PASS dry-run, explicit selection, hashes, no overwrite, path validation; no sysfs accessed")


if __name__ == "__main__":
    main()
