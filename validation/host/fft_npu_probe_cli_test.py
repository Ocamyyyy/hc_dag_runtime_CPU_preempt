import json
from pathlib import Path
import subprocess
import sys
import tempfile


binary, root = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
with tempfile.TemporaryDirectory(prefix="hc-compute-probe-cli-") as temporary:
    output = Path(temporary) / "must-not-create"
    base = [str(binary), "--root", str(root), "--output", str(output)]
    inspected = subprocess.run(base + ["--inspect-only"], capture_output=True, text=True, timeout=30)
    assert inspected.returncode == 2, inspected.stderr
    report = json.loads(inspected.stdout)
    assert not report["hardware_executed"] and not report["ready_for_run"]
    assert report["mode"] == "serial" and report["errors"]
    assert len(report["fft_input_sha256"]) == len(report["fft_reference_sha256"]) == 64
    assert report["firmware"]["rp_id"] == 0 and report["firmware"]["configuration_id"] == 100
    assert not output.exists()
    for arguments in (["--run"], ["--run", "--acknowledge-unverified-npu-fpga", "--acknowledge-device-ready"],
                      ["--run", "--inspect-only"], ["--mode", "invalid"], ["--fft-input", "/etc/passwd"]):
        result = subprocess.run(base + arguments, capture_output=True, text=True, timeout=30)
        assert result.returncode != 0
        assert not output.exists()
print("FFT_NPU_PROBE_CLI_PASS read-only and fail-closed host checks; no hardware executed")
