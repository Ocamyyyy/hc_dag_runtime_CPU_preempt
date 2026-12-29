import argparse
import json
from pathlib import Path
import sys


def check(directory):
    directory = Path(directory)
    summary = json.loads((directory / "summary.json").read_text())
    receipt = json.loads((directory / "events.jsonl.status.json").read_text())
    failures = []
    if summary.get("execution_scope") != "PHYSICAL_DEVICES":
        failures.append("not a physical-device experiment")
    if not summary.get("passed") or summary.get("completed_jobs") != 4 or summary.get("completed_nodes") != 51:
        failures.append("four real Jobs / 51 nodes did not all complete")
    if summary.get("hard_deadline_miss") or summary.get("timed_out") or summary.get("cancelled"):
        failures.append("deadline miss, timeout or cancellation")
    jobs = summary.get("jobs", [])
    if len(jobs) != 4 or {item.get("task_id") for item in jobs} != {0, 1, 2, 3}:
        failures.append("four independent task identities missing")
    for job in jobs:
        expected = {0: 8, 1: 31, 2: 6, 3: 6}.get(job.get("task_id"))
        if job.get("status") != "COMPLETED" or job.get("completed_nodes") != expected:
            failures.append("incomplete Job: " + str(job.get("job_id")))
    if not receipt.get("complete") or receipt.get("failed") or receipt.get("lost"):
        failures.append("runtime trace archive is incomplete")
    if any(summary.get(name) for name in ("live_jobs", "live_requests", "live_hard_predictions")):
        failures.append("runtime Job/request/prediction state not retired")
    selected = []
    configurations = []
    cold_resets = 0
    device_log_complete = False
    for path in sorted((directory / "device").rglob("*.jsonl")):
        with path.open() as stream:
            for line in stream:
                row = json.loads(line)
                if row.get("event") == "MODEL_SELECTED":
                    detail = row.get("detail", {})
                    selected.append(json.loads(detail) if isinstance(detail, str) else detail)
                if row.get("event") == "FORMAL_CONFIG_RESTORED":
                    configurations.append(row)
                if row.get("event") == "NPU_COLD_RESET_SEQUENCE_SUBMITTED":
                    cold_resets += 1
                if row.get("event") == "FORMAL_DEVICE_LOG_FINAL" and row.get("complete"):
                    device_log_complete = True
    hard = [row for row in selected if row.get("model") == "hard640"]
    soft = [row for row in selected if row.get("model") == "soft352"]
    if len(hard) != 1 or len(soft) != 2:
        failures.append("expected one Hard640 and two actual Soft352 forwards")
    devices = {row.get("Device_identity") for row in selected}
    if len(devices) != 1 or None in devices or cold_resets != 1:
        failures.append("single initialized physical NPU Device not established")
    if len({row.get("Session_identity") for row in soft}) != 1 or (
            hard and soft and hard[0].get("Session_identity") == soft[0].get("Session_identity")):
        failures.append("expected retained independent Hard/Soft Sessions")
    loaded = {(row.get("rp"), row.get("rm")) for row in configurations}
    required = {(0, "bypass"), (1, "bypass"), (0, "fft"), (0, "nms"), (1, "imagemake")}
    if not required.issubset(loaded):
        failures.append("actual restored Bypass/FFT/NMS/ImageMake CONFIG records missing")
    if not device_log_complete:
        failures.append("native device operation log did not close completely")
    with (directory / "fpga_events.jsonl").open() as stream:
        device_rows = [json.loads(line) for line in stream]
    if not device_rows or not device_rows[-1].get("recording_complete"):
        failures.append("FPGA event recording incomplete")
    result = dict(schema="formal-joint-results-check-v1", runtime_milestone_passed=not failures,
                  failures=failures, completed_nodes=summary.get("completed_nodes"),
                  observed_npu_model_calls=dict(hard640=len(hard), soft352=len(soft)),
                  actual_restored_configurations=len(configurations), cold_device_initializations=cold_resets,
                  numerical_acceptance="NOT_PERFORMED_REFERENCE_REPLAY_IS_NOT_SAR_NUMERICAL_ACCEPTANCE",
                  dpr_npu_overlap_proven=False, hardware_safety_certified=False)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Check the real four-task single-Job milestone; never infer numerical correctness from completion")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    try:
        result = check(args.directory)
        print(json.dumps(result, indent=2))
        sys.exit(0 if result["runtime_milestone_passed"] else 1)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print("INCOMPLETE_EXPERIMENT_RECORDS: " + str(error), file=sys.stderr)
        sys.exit(1)
