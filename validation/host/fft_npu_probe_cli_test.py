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
    assert len(report["fft_input_sha256"]) == 64
    assert report["fft_reference_sha256"] is None
    assert report["fft_numerical_validation"] == "NOT_PERFORMED_USER_REQUESTED"
    assert report["fft_numerical_acceptance"] is False
    assert report["pass_scope"] == "DEVICE_COMPLETION_NPU_VALIDATION_AND_REQUESTED_OVERLAP_EVIDENCE"
    assert report["probe_variant"] == "BOUNDED_MULTI_FRAME_CURRENT_EPOCH_V2"
    assert report["fft_frames"] == 8 and not report["generic_backend_parallelism_enabled"]
    assert report["preparation_boundary"] == "BEFORE_RUN_BASE_NOT_BETWEEN_BASE_SIZE_RUN"
    assert report["reverse_trigger_enabled"] is False
    assert not report["fft_reference_option_ignored"]
    ignored = subprocess.run(base + ["--inspect-only", "--fft-reference", "/not-present/ignored-fft-reference.bin"],
                             capture_output=True, text=True, timeout=30)
    assert ignored.returncode == inspected.returncode, ignored.stderr
    ignored_report = json.loads(ignored.stdout)
    assert ignored_report["fft_reference_option_ignored"] and ignored_report["fft_reference_sha256"] is None
    assert ignored_report["errors"] == report["errors"]
    assert report["firmware"]["rp_id"] == 0 and report["firmware"]["configuration_id"] == 100
    assert not output.exists()
    for arguments in (["--run"], ["--run", "--acknowledge-unverified-npu-fpga", "--acknowledge-device-ready"],
                      ["--run", "--inspect-only"], ["--mode", "invalid"], ["--fft-input", "/etc/passwd"],
                      ["--frames", "0"], ["--frames", "33"], ["--frames", "-1"], ["--frames", "2junk"]):
        result = subprocess.run(base + arguments, capture_output=True, text=True, timeout=30)
        assert result.returncode != 0
        assert not output.exists()
print("FFT_NPU_PROBE_CLI_PASS read-only and fail-closed host checks; no hardware executed")
