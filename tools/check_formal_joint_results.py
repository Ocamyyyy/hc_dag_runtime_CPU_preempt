import argparse
import hashlib
import json
from pathlib import Path
import sys


def check_window(directory):
    summary = json.loads((directory / "summary.json").read_text())
    window = json.loads((directory / "window_summary.json").read_text())
    drain = json.loads((directory / "drain_summary.json").read_text())
    receipt = json.loads((directory / "events.jsonl.status.json").read_text())
    failures = []
    plan = {}
    with (directory / "release_plan.jsonl").open() as stream:
        for line in stream:
            row = json.loads(line)
            identity = row["job_id"]
            if identity in plan or not 0 <= row["planned_release_us"] < window["duration_ms"] * 1000:
                failures.append("duplicate or out-of-window planned release")
            plan[identity] = row
    releases, terminal, nodes, requests = set(), {}, set(), set()
    real_inferences=0
    with (directory / "events.jsonl").open() as stream:
        for line in stream:
            row = json.loads(line)
            event, identity = row.get("event"), row.get("job_id")
            if event == "JOB_RELEASE":
                if identity in releases:
                    failures.append("duplicate Job release")
                releases.add(identity)
            if event == "NODE_COMPLETE":
                key = (identity, row["node_id"])
                if key in nodes or not row.get("request_id") or row["request_id"] in requests:
                    failures.append("duplicate or invalid node completion")
                nodes.add(key)
                requests.add(row["request_id"])
                tags=row.get("tags",{})
                if summary.get("execution_scope")=="PHYSICAL_DEVICES" and tags.get("device_type")=="NPU" and tags.get("function_id") in ("330","420") and tags.get("timing_simulated")!="true":
                    real_inferences+=1
            if event in ("JOB_COMPLETE", "JOB_FAIL", "JOB_DROPPED"):
                if identity in terminal:
                    failures.append("duplicate terminal Job")
                terminal[identity] = event
                if event == "JOB_DROPPED":
                    if plan.get(identity, {}).get("hard", True):
                        failures.append("Hard or unknown Job dropped")
                    releases.add(identity)
    if releases != set(plan) or set(terminal) != set(plan):
        failures.append("release or drain coverage differs from periodic plan")
    if any(identity not in plan for identity, node in nodes) or len(nodes) != summary.get("completed_nodes"):
        failures.append("orphan completion or summary/node count mismatch")
    for identity, item in plan.items():
        actual = sum(job == identity for job, node in nodes)
        expected = item["nodes"] if terminal.get(identity) == "JOB_COMPLETE" else 0
        if actual != expected:
            failures.append("incomplete or unexpectedly executed Job: " + identity)
    if not summary.get("passed") or summary.get("hard_deadline_miss") or summary.get("timed_out") or summary.get("cancelled"):
        failures.append("experiment failed, missed deadline, timed out or cancelled")
    if not drain.get("window_closed") or not drain.get("resources_settled") or drain.get("unreleased"):
        failures.append("window or safe drain incomplete")
    if not receipt.get("complete") or receipt.get("lost") or receipt.get("failed"):
        failures.append("Trace incomplete")
    if any(summary.get(key) for key in ("live_jobs", "live_requests", "live_hard_predictions")):
        failures.append("live runtime state not retired")
    if summary.get("real_npu_completed_nodes",real_inferences)!=real_inferences:
        failures.append("real NPU inference count differs from actual completion events")
    if summary.get("passed") and any(summary.get(key) is False for key in ("trace_healthy","data_archive_healthy","compute_outputs_complete")):
        failures.append("successful experiment has inconsistent Trace/data/output health")
    return dict(schema="formal-window-results-check-v1", runtime_milestone_passed=not failures,
                failures=failures, expected_jobs=len(plan), completed_nodes=len(nodes),
                real_npu_completed_nodes=real_inferences,window_closed=drain.get("window_closed"),
                trace_healthy=receipt.get("complete") and not receipt.get("lost") and not receipt.get("failed"),
                data_archive_healthy=summary.get("data_archive_healthy"),compute_outputs_complete=summary.get("compute_outputs_complete"),
                scope="WINDOW_RELEASE_DRAIN_AND_TRACE_PROTOCOL_NOT_NUMERICAL_OR_HARDWARE_CERTIFICATION",
                npu_mode=summary.get("npu_mode"), periodic_deadline_certified=False)


def check(directory):
    directory = Path(directory)
    if (directory / "window_summary.json").is_file():
        return check_window(directory)
    summary = json.loads((directory / "summary.json").read_text())
    receipt = json.loads((directory / "events.jsonl.status.json").read_text())
    failures = []
    repeats = 1
    if summary.get("finite_functional_validation"):
        plan = json.loads((directory / "release_plan.json").read_text())
        initialization = json.loads((directory / "initialization.json").read_text())
        releases = plan.get("releases", [])
        identities = {(entry["task_id"], entry["sequence"]) for entry in releases}
        expected_identities = {(task, sequence) for task in range(4) for sequence in (1, 2)}
        if (identities != expected_identities or len(releases) != 8 or not plan.get("functional_only") or
                plan.get("periodic_deadline_certified") is not False or
                plan.get("parent_manifest_sha256") != initialization.get("manifest_sha256") or
                plan.get("mapping_id") != initialization.get("mapping_id") or
                plan.get("source_sha256") != summary.get("finite_release_plan_sha256") or
                plan.get("source_sha256") != initialization.get("finite_release_plan_sha256")):
            failures.append("invalid independent finite release plan or source lineage")
        repeats = 2
        workers = json.loads((directory / "device_workers.json").read_text())
        if not workers.get("rp_phase_handoff_enabled") or not workers.get("all_workers_and_rps_settled"):
            failures.append("phased worker or RP state not settled")
    expected_jobs, expected_nodes = 4 * repeats, 51 * repeats
    timed = summary.get("execution_scope") == "MIXED_REAL_CPU_FPGA_DPR_TIMED_NPU"
    if summary.get("execution_scope") not in ("PHYSICAL_DEVICES", "MIXED_REAL_CPU_FPGA_DPR_TIMED_NPU"):
        failures.append("not a physical-device experiment")
    if not summary.get("passed") or summary.get("completed_jobs") != expected_jobs or summary.get("completed_nodes") != expected_nodes:
        failures.append(f"{expected_jobs} real Jobs / {expected_nodes} nodes did not all complete with deadline checks")
    if summary.get("hard_deadline_miss") or summary.get("timed_out") or summary.get("cancelled"):
        failures.append("deadline miss, timeout or cancellation")
    jobs = summary.get("jobs", [])
    if len(jobs) != expected_jobs or len({item.get("job_id") for item in jobs}) != expected_jobs or {item.get("task_id") for item in jobs} != {0, 1, 2, 3}:
        failures.append("four independent task identities missing")
    if any(sum(job.get("task_id") == task for job in jobs) != repeats for task in range(4)):
        failures.append("per-stream finite Job count mismatch")
    for job in jobs:
        expected = {0: 8, 1: 31, 2: 6, 3: 6}.get(job.get("task_id"))
        if job.get("status") != "COMPLETED" or job.get("completed_nodes") != expected:
            failures.append("incomplete Job: " + str(job.get("job_id")))
    if repeats == 2:
        completed, requests, releases = set(), set(), set()
        with (directory / "events.jsonl").open() as stream:
            for line in stream:
                row = json.loads(line)
                if row.get("event") == "NODE_COMPLETE":
                    identity = (row.get("job_id"), row.get("node_id"))
                    request = row.get("request_id")
                    if identity in completed or not request or request in requests:
                        failures.append("duplicate or invalid finite completion identity")
                    completed.add(identity)
                    requests.add(request)
                if row.get("event") == "JOB_RELEASE":
                    if row.get("job_id") in releases:
                        failures.append("duplicate finite Job release")
                    releases.add(row.get("job_id"))
        scheduled = {entry["job_id"] for entry in plan["releases"]}
        if len(completed) != expected_nodes or releases != scheduled or {item[0] for item in completed} != scheduled:
            failures.append("finite completion/release trace does not cover the plan")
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
        if summary.get("npu_mode") != "timer" or summary.get("timed_npu_completed_nodes") != 4 * repeats or summary.get("npu_hardware_inference") is not False:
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
        if len(identities) != 4 * repeats or len(timers) != 4 * repeats or any(event.get("resource_id") != 20 for event in timers):
            failures.append("four unique timer completion events on logical NPU resource required")
    elif len(hard) != repeats or len(soft) != 2 * repeats:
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
    three_rm = bool(initialization.get("functional_profile_sha256"))
    if three_rm:
        profile = Path(__file__).resolve().parents[1] / "config/experiments/three_rm_profile.json"
        if (not profile.is_file() or initialization.get("functional_profile_sha256") != hashlib.sha256(profile.read_bytes()).hexdigest() or
                initialization.get("mapping_id") != "r21-three-rm-cpu-m2-soft-rp1-v1" or initialization.get("old_mapping_rta_inherited") is not False):
            failures.append("three-RM profile identity or non-inherited-RTA policy mismatch")
    four_rm = not three_rm and initialization.get("manifest_sha256") == "bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480"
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
    if three_rm and (any(not executed[rm] for rm in ("FFT", "NMS", "ImageMake")) or executed["M2"]):
        failures.append("three-RM execution evidence invalid: M2 must execute on CPU, not RP1")
    if three_rm:
        cpu_m2 = 0
        with (directory / "events.jsonl").open() as stream:
            for line in stream:
                row = json.loads(line)
                if row.get("event") != "NODE_COMPLETE":
                    continue
                tags = row.get("tags", {})
                if int(tags.get("function_id", -1)) in (110, 130, 150):
                    if tags.get("device_type") != "CPU" or row.get("resource_id") not in (0, 1):
                        failures.append("M2 completion did not use its calibrated CPU implementation")
                    cpu_m2 += 1
        if cpu_m2 != 12 * repeats or executed["ImageMake"] != 4 * repeats:
            failures.append("CPU M2 or Hard/Soft RP1 ImageMake coverage incomplete")
    result = dict(schema="formal-joint-results-check-v1", runtime_milestone_passed=not failures,
                  npu_mode="timer" if timed else "real", npu_hardware_inference=not timed,
                  failures=failures, completed_nodes=summary.get("completed_nodes"),
                  expected_jobs=expected_jobs, expected_nodes=expected_nodes,
                  functional_execution_completed=summary.get("functional_execution_completed"),
                  periodic_deadline_certified=False,
                  observed_npu_model_calls=dict(hard640=len(hard), soft352=len(soft)),
                  actual_restored_configurations=len(configurations), cold_device_initializations=cold_resets,
                  four_rm_contract=four_rm, three_rm_functional_profile=three_rm, actual_rm_execution_completions=executed,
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
