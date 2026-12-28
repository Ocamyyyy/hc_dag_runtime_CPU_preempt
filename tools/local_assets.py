import argparse
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import sys
import tarfile
import tempfile


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1048576), b""):
            result.update(block)
    return result.hexdigest()


def local_path(root, name):
    relative = PurePosixPath(name)
    if relative.is_absolute() or ".." in relative.parts or not relative.parts or ":" in name:
        raise ValueError("unsafe asset path: " + name)
    target = root / relative
    target.resolve().relative_to(root)
    if target.is_symlink():
        raise ValueError("asset must not be a symlink: " + name)
    return target


def records_for(catalog, groups):
    records = []
    for group in groups:
        if group not in catalog["groups"]:
            raise ValueError("unknown asset group: " + group)
        records.extend(catalog["groups"][group]["files"])
    records.sort(key=lambda entry: entry["path"])
    if len({entry["path"] for entry in records}) != len(records):
        raise ValueError("duplicate catalog asset")
    return records


def verify(root, records):
    for entry in records:
        path = local_path(root, entry["path"])
        if not path.is_file():
            raise ValueError("missing local asset: " + entry["path"] + "; restore its independent package first")
        if path.stat().st_size != entry["bytes"] or digest(path) != entry["sha256"]:
            raise ValueError("asset size/SHA256 mismatch: " + entry["path"])


def export_package(root, records, groups, output):
    verify(root, records)
    output.parent.mkdir(parents=True, exist_ok=True)
    metadata = json.dumps({"schema": "hc-local-asset-package-v1", "groups": groups,
                           "files": records}, sort_keys=True).encode()
    with tarfile.open(str(output), "x:gz") as archive:
        header = tarfile.TarInfo("ASSET_PACKAGE.json")
        header.size = len(metadata)
        header.mode = 0o644
        archive.addfile(header, io.BytesIO(metadata))
        for entry in records:
            path = local_path(root, entry["path"])
            header = archive.gettarinfo(str(path), arcname=entry["path"])
            header.type = tarfile.REGTYPE
            header.linkname = ""
            header.size = entry["bytes"]
            header.uid = header.gid = header.mtime = 0
            header.uname = header.gname = ""
            with path.open("rb") as stream:
                archive.addfile(header, stream)


def restore_package(root, catalog, package, selected):
    with tarfile.open(str(package), "r:gz") as archive:
        members = archive.getmembers()
        names = [member.name for member in members]
        if len(set(names)) != len(names) or "ASSET_PACKAGE.json" not in names:
            raise ValueError("duplicate archive entry or missing package identity")
        identity = archive.getmember("ASSET_PACKAGE.json")
        if not identity.isfile() or identity.size > 1048576:
            raise ValueError("invalid package identity")
        with archive.extractfile(identity) as stream:
            metadata = json.load(stream)
        groups = metadata["groups"]
        if metadata["schema"] != "hc-local-asset-package-v1" or len(set(groups)) != len(groups):
            raise ValueError("invalid package schema/groups")
        expected = records_for(catalog, groups)
        if metadata["files"] != expected or set(names) != {"ASSET_PACKAGE.json"} | {entry["path"] for entry in expected}:
            raise ValueError("package differs from tracked asset catalog")
        for entry in expected:
            local_path(root, entry["path"])
            member = archive.getmember(entry["path"])
            if not member.isfile() or member.size != entry["bytes"]:
                raise ValueError("non-regular or incorrectly sized archive asset")
        if selected and not set(selected).issubset(groups):
            raise ValueError("requested group is not present in this package")
        records = records_for(catalog, selected or groups)
        for entry in records:
            target = local_path(root, entry["path"])
            if target.exists():
                verify(root, [entry])
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            temporary = None
            try:
                with tempfile.NamedTemporaryFile(dir=str(target.parent), prefix=".hc-asset-", delete=False) as output:
                    temporary = Path(output.name)
                    with archive.extractfile(entry["path"]) as stream:
                        for block in iter(lambda: stream.read(1048576), b""):
                            output.write(block)
                if temporary.stat().st_size != entry["bytes"] or digest(temporary) != entry["sha256"]:
                    raise ValueError("archive asset SHA256 mismatch: " + entry["path"])
                temporary.chmod(0o644)
                os.link(str(temporary), str(target))
            finally:
                if temporary is not None:
                    temporary.unlink()
        verify(root, records)
        return records


def main():
    parser = argparse.ArgumentParser(description="Verify/export/restore separate local datasets and AArch64 SDK assets; never access hardware")
    parser.add_argument("action", choices=("verify", "export", "restore"))
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--group", action="append")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--package", type=Path)
    arguments = parser.parse_args()
    root = arguments.root.resolve()
    try:
        catalog = json.loads((root / "config/assets/local_assets.json").read_text())
        if catalog["schema"] != "hc-local-assets-v1":
            raise ValueError("unknown asset catalog schema")
        if arguments.action == "restore":
            if arguments.package is None:
                parser.error("restore requires --package")
            records = restore_package(root, catalog, arguments.package, arguments.group)
        else:
            groups = arguments.group or sorted(catalog["groups"])
            records = records_for(catalog, groups)
            if arguments.action == "export":
                if arguments.output is None:
                    parser.error("export requires --output")
                export_package(root, records, groups, arguments.output)
            else:
                verify(root, records)
        print("LOCAL_ASSETS_OK action=%s files=%d bytes=%d; no hardware execution" %
              (arguments.action, len(records), sum(entry["bytes"] for entry in records)))
        return 0
    except (OSError, ValueError, KeyError, TypeError, tarfile.TarError) as error:
        print("FAIL: local assets: " + str(error), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
