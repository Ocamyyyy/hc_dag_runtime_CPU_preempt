import json
from pathlib import Path
import subprocess
import sys
import tempfile

binary, root = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
result = subprocess.run([str(binary), "--root", str(root), "--inspect-only"], capture_output=True, text=True, timeout=60)
assert result.returncode == 0, result.stderr
inspection = json.loads(result.stdout)
assert inspection["expected_cases"] == inspection["selected_cases"] == 79
assert inspection["warmups"] == 1 and inspection["measurements"] == 3
assert not inspection["hardware_executed"] and not inspection["periodic_scheduler_started"]
assert inspection["w3_lock_retained"] and len(inspection["firmware"]) == 6
identities = [entry["case_id"] for entry in inspection["cases"]]
assert len(set(identities)) == 79
for family, count in (("SAR", 27), ("HardEO", 17), ("SoftEO", 13), ("CONFIG", 18), ("MODEL", 4)):
    run = subprocess.run([str(binary), "--root", str(root), "--family", family, "--inspect-only"], capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stderr
    assert json.loads(run.stdout)["selected_cases"] == count
for options in (["--run", "--inspect-only"], ["--family", "not-an-application"], ["--case", "missing"],
                ["--resume-from", "."], ["--plan", "/etc/passwd"]):
    run = subprocess.run([str(binary), "--root", str(root)] + options, capture_output=True, text=True, timeout=60)
    assert run.returncode != 0
with tempfile.TemporaryDirectory(prefix="hc-calibration-resume-") as temporary:
    previous = Path(temporary) / "previous"
    previous.mkdir()
    metadata = dict(identity=inspection["identity"])
    (previous / "provenance.json").write_text(json.dumps(metadata))
    samples = [dict(case_id="SAR:S2_0:r0", phase="warmup" if index == 0 else "measurement",
                    sample_id=str(index), status="SUCCEEDED", processor_service_us=10)
               for index in range(4)]
    samples.append(dict(case_id="SAR:S2_0:r1", phase="warmup", sample_id="0", status="FAILED"))
    journal = previous / "samples.jsonl"
    journal.write_text("".join(json.dumps(row) + "\n" for row in samples))
    output = Path(temporary) / "must-not-create"
    command = [str(binary), "--root", str(root), "--inspect-only", "--resume-from", str(previous),
               "--acknowledge-device-ready", "--output", str(output)]
    resumed = subprocess.run(command, capture_output=True, text=True, timeout=60)
    assert resumed.returncode == 0, resumed.stderr
    assert json.loads(resumed.stdout)["resume_complete_cases"] == ["SAR:S2_0:r0"]
    assert not output.exists()
    journal.write_text(journal.read_text() + json.dumps(samples[0]) + "\n")
    assert subprocess.run(command, capture_output=True, timeout=60).returncode != 0
    metadata["identity"] = dict(inspection["identity"], binary_sha256="wrong")
    (previous / "provenance.json").write_text(json.dumps(metadata))
    assert subprocess.run(command, capture_output=True, timeout=60).returncode != 0
    assert subprocess.run(command + ["--resume-r2-m2-fix"], capture_output=True, timeout=60).returncode != 0
    metadata["identity"] = dict(inspection["identity"], binary_sha256="13ac50d9f44c6433a8f905fb256f28267adfb4edf142ef75e8d14b91f56deb59")
    journal.write_text("".join(json.dumps(row) + "\n" for row in samples))
    (previous / "provenance.json").write_text(json.dumps(metadata))
    assert subprocess.run(command, capture_output=True, timeout=60).returncode != 0
    resumed = subprocess.run(command + ["--resume-r3-config-fix"], capture_output=True, text=True, timeout=60)
    assert resumed.returncode == 0, resumed.stderr
    assert json.loads(resumed.stdout)["resume_complete_cases"] == ["SAR:S2_0:r0"]
    metadata["identity"] = dict(inspection["identity"], binary_sha256="188626250dafa7616b1f69a869ca8691e8b130dbd5d1eb354bd6bc928195f2af")
    metadata["boot_id"] = "old-board-boot"
    (previous / "provenance.json").write_text(json.dumps(metadata))
    for row in samples[:4]:
        row.update(completed_frames=750, batch_begin=0, batch_end=750, samples_per_frame=2048,
                   resource_id=0, function_id=100, actual_core=0)
    journal.write_text("".join(json.dumps(row) + "\n" for row in samples))
    assert subprocess.run(command, capture_output=True, timeout=60).returncode != 0
    resumed = subprocess.run(command + ["--resume-r2-m2-fix"], capture_output=True, text=True, timeout=60)
    assert resumed.returncode == 0, resumed.stderr
    assert json.loads(resumed.stdout)["resume_complete_cases"] == ["SAR:S2_0:r0"]
    metadata["identity"]["hardware_sha256"] = "wrong-shell"
    (previous / "provenance.json").write_text(json.dumps(metadata))
    assert subprocess.run(command + ["--resume-r2-m2-fix"], capture_output=True, timeout=60).returncode != 0
print("CALIBRATION_RUNNER_INSPECTION_PASS: 79 identities, six explicit RMs, filters and invalid input rejection; no board operations")
