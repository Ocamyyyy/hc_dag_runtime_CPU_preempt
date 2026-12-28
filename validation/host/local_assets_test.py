import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest


TOOL = Path(__file__).resolve().parents[2] / "tools/local_assets.py"


class LocalAssetsTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="hc-local-assets-")
        self.root = Path(self.temporary.name)
        self.source = self.root / "data/unit/input.bin"
        self.source.parent.mkdir(parents=True)
        self.content = b"small unit asset, not SAR or SDK data"
        self.source.write_bytes(self.content)
        self.record = {"path": "data/unit/input.bin", "bytes": len(self.content),
                       "sha256": hashlib.sha256(self.content).hexdigest()}
        catalog = {"schema": "hc-local-assets-v1", "groups": {
            "unit": {"files": [self.record]},
            "missing": {"files": [dict(self.record, path="data/absent.bin")]}}}
        configuration = self.root / "config/assets"
        configuration.mkdir(parents=True)
        (configuration / "local_assets.json").write_text(json.dumps(catalog))

    def tearDown(self):
        self.temporary.cleanup()

    def run_tool(self, *arguments, success=True):
        result = subprocess.run([sys.executable, str(TOOL), *arguments, "--root", str(self.root)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result

    def make_archive(self, mode):
        package = self.root / "invalid.tar.gz"
        metadata = {"schema": "hc-local-asset-package-v1", "groups": ["unit"], "files": [self.record]}
        with tarfile.open(str(package), "w:gz") as archive:
            content = json.dumps(metadata).encode()
            header = tarfile.TarInfo("ASSET_PACKAGE.json")
            header.size = len(content)
            archive.addfile(header, io.BytesIO(content))
            header = tarfile.TarInfo(self.record["path"])
            header.size = len(self.content)
            if mode == "link":
                header.type = tarfile.SYMTYPE
                header.linkname = "../../outside"
                archive.addfile(header)
            else:
                archive.addfile(header, io.BytesIO(b"x" * len(self.content)))
            if mode == "traversal":
                header = tarfile.TarInfo("../../outside")
                archive.addfile(header, io.BytesIO())
            if mode == "duplicate":
                header = tarfile.TarInfo("ASSET_PACKAGE.json")
                archive.addfile(header, io.BytesIO())
        return package

    def test_group_verification_and_missing_asset(self):
        self.run_tool("verify", "--group", "unit")
        result = self.run_tool("verify", "--group", "missing", success=False)
        self.assertIn("missing local asset", result.stderr)

    def test_export_restore_and_existing_content_protection(self):
        package = self.root / "build/unit.tar.gz"
        self.run_tool("export", "--group", "unit", "--output", str(package))
        self.run_tool("export", "--group", "unit", "--output", str(package), success=False)
        self.source.unlink()
        self.run_tool("restore", "--package", str(package))
        self.assertEqual(self.source.read_bytes(), self.content)
        self.run_tool("restore", "--package", str(package))
        self.source.write_bytes(b"user local changes")
        self.run_tool("restore", "--package", str(package), success=False)
        self.assertEqual(self.source.read_bytes(), b"user local changes")

    def test_corrupt_source_rejected_before_export(self):
        self.source.write_bytes(b"different")
        package = self.root / "unit.tar.gz"
        self.run_tool("export", "--group", "unit", "--output", str(package), success=False)
        self.assertFalse(package.exists())

    def test_unregistered_traversal_member_rejected(self):
        package = self.make_archive("traversal")
        self.source.unlink()
        self.run_tool("restore", "--package", str(package), success=False)
        self.assertFalse(self.source.exists())

    def test_link_member_rejected(self):
        package = self.make_archive("link")
        self.source.unlink()
        self.run_tool("restore", "--package", str(package), success=False)
        self.assertFalse(self.source.exists())

    def test_corrupt_archive_does_not_publish_output(self):
        package = self.make_archive("corrupt")
        self.source.unlink()
        self.run_tool("restore", "--package", str(package), success=False)
        self.assertFalse(self.source.exists())
        self.assertFalse(list(self.source.parent.glob(".hc-asset-*")))

    def test_duplicate_member_rejected(self):
        package = self.make_archive("duplicate")
        self.source.unlink()
        self.run_tool("restore", "--package", str(package), success=False)
        self.assertFalse(self.source.exists())


if __name__ == "__main__":
    unittest.main()
