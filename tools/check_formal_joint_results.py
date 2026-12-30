import argparse
import json
from pathlib import Path
import sys


def check(directory):
    directory = Path(directory)
    summary = json.loads((directory / "summary.json").read_text())
    receipt = json.loads((directory / "events.jsonl.status.json").read_text())
    failures = []
    timed = summary.get("execution_scope") == "MIXED_REAL_CPU_FPGA_DPR_TIMED_NPU"
    if summary.get("execution_scope") not in ("PHYSICAL_DEVICES", "MIXED_REAL_CPU_FPGA_DPR_TIMED_NPU"):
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
    native_logs = sorted((directory / "device").rglob("*.jsonl"))
    canonical_model_logs = [path for path in native_logs if path.name == "formal_device.jsonl"]
    if len(canonical_model_logs) > 1:
        failures.append("multiple canonical shared-device logs")
    for path in native_logs:
        with path.open() as stream:
            for line in stream:
                row = json.loads(line)
                if row.get("event") == "MODEL_SELECTED" and (not canonical_model_logs or path in canonical_model_logs):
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
    if timed:
        if summary.get("npu_mode") != "timer" or summary.get("timed_npu_completed_nodes") != 4 or summary.get("npu_hardware_inference") is not False:
            failures.append("timer scope/provenance or four timed NPU nodes missing")
        if selected or cold_resets:
            failures.append("real NPU invocation/reset appeared in SDK-disabled timer mode")
        timers = []
        with (directory / "events.jsonl").open() as stream:
            for line in stream:
                event = json.loads(line)
                if event.get("event") == "NODE_COMPLETE" and event.get("tags", {}).get("timing_simulated") == "true":
                    timers.append(event)
        identities = {(event.get("job_id"), event.get("node_id"), event.get("request_id")) for event in timers}
        if len(identities) != 4 or len(timers) != 4 or any(event.get("resource_id") != 20 for event in timers):
            failures.append("four unique timer completion events on logical NPU resource required")
    elif len(hard) != 1 or len(soft) != 2:
        failures.append("expected one Hard640 and two actual Soft352 forwards")
    devices = {row.get("Device_identity") for row in selected}
    if not timed and (len(devices) != 1 or None in devices or cold_resets != 1):
        failures.append("single initialized physical NPU Device not established")
    if not timed and (len({row.get("Session_identity") for row in soft}) != 1 or (
            hard and soft and hard[0].get("Session_identity") == soft[0].get("Session_identity"))):
        failures.append("expected retained independent Hard/Soft Sessions")
    loaded = {(row.get("rp"), row.get("rm")) for row in configurations}
    required = {(0, "bypass"), (1, "bypass"), (0, "fft"), (0, "nms"), (1, "imagemake")}
    initialization_path = directory / "initialization.json"
    initialization = json.loads(initialization_path.read_text()) if initialization_path.exists() else {}
    four_rm = initialization.get("manifest_sha256") == "bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480"
    if four_rm:
        required.add((1, "m2"))
    if not required.issubset(loaded):
        failures.append("actual restored required RM CONFIG records missing")
    if not device_log_complete:
        failures.append("native device operation log did not close completely")
    legacy_events = directory / "fpga_events.jsonl"
    sidecar_events = Path(str(directory) + ".fpga_events.jsonl")
    event_path = sidecar_events if sidecar_events.exists() else legacy_events
    event_count = 0
    last_row = {}
    executed = {"FFT": 0, "NMS": 0, "ImageMake": 0, "M2": 0}
    functions = {"FFT": (10, {100, 120, 140, 160, 2048}), "NMS": (10, {350, 441}),
                 "ImageMake": (11, {310, 410}), "M2": (11, {110, 130, 150})}
    with event_path.open() as stream:
        for line in stream:
            last_row = json.loads(line)
            event_count += 1
            if last_row.get("domain") == 1 and last_row.get("event") == 2 and last_row.get("error_code") == 0:
                for rm, (resource, identifiers) in functions.items():
                    if last_row.get("resource_id") == resource and last_row.get("function_id") in identifiers:
                        executed[rm] += 1
    device_receipt = Path(str(event_path) + ".status.json")
    if device_receipt.exists():
        status = json.loads(device_receipt.read_text())
        if not status.get("complete") or status.get("failed") or status.get("lost") or (
                status.get("accepted") != event_count or status.get("written") != event_count):
            failures.append("FPGA event recording incomplete")
    elif event_path != legacy_events or not event_count or not last_row.get("recording_complete"):
        failures.append("FPGA event recording incomplete")
    if four_rm and any(not executed[rm] for rm in functions):
        failures.append("four-RM execution COMPLETE evidence missing; CONFIG is not computation")
    result = dict(schema="formal-joint-results-check-v1", runtime_milestone_passed=not failures,
                  npu_mode="timer" if timed else "real", npu_hardware_inference=not timed,
                  failures=failures, completed_nodes=summary.get("completed_nodes"),
                  observed_npu_model_calls=dict(hard640=len(hard), soft352=len(soft)),
                  actual_restored_configurations=len(configurations), cold_device_initializations=cold_resets,
                  four_rm_contract=four_rm, actual_rm_execution_completions=executed,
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
