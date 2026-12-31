#!/usr/bin/env python3
import argparse
import csv
import json
import re
from pathlib import Path


def export_trace(source, destination, rec_resource=99):
    source, destination = Path(source), Path(destination)
    receipt = json.loads(Path(str(source) + ".status.json").read_text())
    if not receipt.get("complete") or receipt.get("lost") or receipt.get("failed"):
        raise ValueError("incomplete trace archive; not eligible for experiment export")
    destination.mkdir(parents=True, exist_ok=False)
    columns = {
        "components": ["task_id", "job_id", "node_id", "request_id", "resource_id", "component", "duration_us", "scope"],
        "nodes": ["task_id", "job_id", "node_id", "request_id", "resource_id", "rm_id", "device_type",
                  "timing_mode", "logical_budget_us", "logical_service_us", "logical_start_us", "logical_release_us",
                  "sar_mode", "input_source", "output_source", "reference_manifest_sha256", "job_reference_binding_us",
                  "initial_planned_start_us", "initial_planned_end_us", "initial_schedule_revision",
                  "submitted_planned_start_us", "submitted_planned_end_us", "submitted_schedule_revision",
                  "actual_start_us", "actual_end_us", "estimated_execution_us", "actual_execution_us",
                  "actual_occupancy_us", "processor_service_us", "actual_cpu_core", "planned_configuration_us",
                  "worker_queue_wait_us", "shared_resource_wait_us", "device_api_us", "data_transfer_us",
                  "hardware_active_us", "reference_read_us", "shared_resource_domain", "configuration_prepare_us",
                  "configuration_load_call_us", "configuration_restore_us",
                  "callback_emit_monotonic_us", "completion_handler_monotonic_us", "callback_to_handler_us",
                  "eo_mode", "eo_reference_manifest_sha256", "eo_job_reference_binding_us", "compute_complete_monotonic_us",
                  "physical_resource_release_monotonic_us", "backend_resource_release_monotonic_us", "reference_dependencies_advanced_early", "eo_reference_inputs",
                  "ready_us", "submitted_us", "submit_begin_us", "accepted_return_us", "ready_to_submit_us", "compute_complete_us", "physical_resource_release_us",
                  "npu_mode", "timing_simulated", "execution_mode", "hardware_inference", "npu_output_source",
                  "buffer_batch_begin", "buffer_batch_end", "buffer_input_ranges", "buffer_output_ranges", "compute_parameters",
                  "actual_configuration_us", "start_error_us", "end_error_us", "potential_execution_saving_us",
                  "potential_configuration_saving_us", "certified_saving_us", "status", "error_code"],
        "jobs": ["task_id", "job_id", "release_us", "planned_release_us", "actual_release_us", "release_lateness_us", "actual_release_response_us", "initial_predicted_completion_us", "finish_us", "response_us", "deadline_us",
                 "deadline_margin_us", "deadline_miss", "completed_nodes", "total_nodes", "unsettled_nodes", "status",
                 "job_completion_scope", "actual_last_backend_end_us"],
        "resources": ["task_id", "job_id", "node_id", "request_id", "resource_id", "kind", "start_us", "end_us"],
        "ledger": ["logical_tick", "tick_ns", "event", "task_id", "job_id", "release_tick", "path_id",
                   "node_task_id", "node_id", "before_path_slack_ticks", "execution_delta_ticks", "configuration_delta_ticks", "overrun_debit_ticks",
                   "soft_debit_ticks", "remaining_path_slack_ticks", "initial_path_slack_ticks",
                   "candidate_execution_saving_ticks", "candidate_configuration_saving_ticks",
                   "certified_saving_ticks", "used_saving_ticks", "detail"],
        "control": ["event", "time_us", "actual_occupancy_us", "tags"],
        "logical_resources": ["task_id", "job_id", "node_id", "request_id", "resource_id", "kind", "start_us", "end_us"],
        "backends": ["task_id", "job_id", "node_id", "request_id", "resource_id", "start_us", "end_us",
                     "actual_occupancy_us", "processor_service_us", "error_code", "backend_status"],
        "soft_queues": ["task_id", "job_id", "time_us", "active", "capacity", "requested", "admitted", "rejected_full", "completed"],
        "batches": ["batch_id", "resource_id", "time_us", "members", "detail"],
        "transfer_phases": ["event", "time_us", "job_id", "node_id", "request_id", "resource_id",
                            "phase_scope", "rp_ownership_retained", "compute_overlap_proven"],
        "soft_admission_statistics": ["task_id", "job_id", "node_id", "resource_id", "event", "time_us", "reason", "ready_to_now_us"],
    }
    handles, writers = {}, {}
    slices, seen_cpu = {}, set()
    logical_slices = {}
    ready_times = {}
    submitted_times = {}
    counters, rows = {}, 0
    resource_occupancy, control_cost = {}, dict(count=0, total_us=0, max_us=0)
    runtime_state, observation_end = {}, 0
    scheduling_metrics = {}
    job_outcomes, queue_totals = {}, {}
    release_times = {}
    initial_jobs = {}
    path_credits = {}
    with source.open() as stream:
        for line in stream:
            row = json.loads(line)
            if row.get("schema") == "chapter4-scheduling-trace-v1" and row.get("event") == "PATH_RECLAIM":
                key = (str(row["node_task_id"]), str(row["job_id"]), str(row["node_id"]))
                paths = path_credits.setdefault(key, {})
                path = row["path_id"]
                paths[path] = paths.get(path, 0) + row["certified_saving_ticks"] * row["tick_ns"] // 1000

    def resource(row, kind, start, end, identity=None):
        if start is None or end is None or end < start:
            raise ValueError("invalid actual resource interval")
        writers["resources"].writerow(dict(
            {key: row.get(key) for key in ("task_id", "job_id", "node_id", "request_id")},
            resource_id=row.get("resource_id") if identity is None else identity,
            kind=kind, start_us=start, end_us=end))
        key = str(row.get("resource_id") if identity is None else identity)
        resource_occupancy[key] = resource_occupancy.get(key, 0) + end-start

    def logical_resource(row, kind, start, end, identity=None):
        if start is None or end is None or end < start:
            raise ValueError("invalid logical reservation interval")
        writers["logical_resources"].writerow(dict(
            {key: row.get(key) for key in ("task_id", "job_id", "node_id", "request_id")},
            resource_id=row.get("resource_id") if identity is None else identity,
            kind=kind, start_us=start, end_us=end))

    try:
        for name, fields in columns.items():
            handles[name] = (destination / (name + ".csv")).open("w", newline="")
            writers[name] = csv.DictWriter(handles[name], fieldnames=fields, extrasaction="ignore")
            writers[name].writeheader()
        with source.open() as stream:
            for line in stream:
                row, rows = json.loads(line), rows + 1
                event = row.get("event", "")
                counters[event] = counters.get(event, 0) + 1
                if row.get("schema") == "chapter4-scheduling-trace-v1":
                    writers["ledger"].writerow(row)
                    continue
                if row.get("schema") != "runtime-event-v2":
                    raise ValueError("unsupported event schema")
                tags, request = row.get("tags", {}), row.get("request_id")
                if event == "INITIAL_JOB_PREDICTION":
                    if row["job_id"] in initial_jobs:
                        raise ValueError("initial Job prediction overwritten")
                    initial_jobs[row["job_id"]] = int(tags["planned_finish_us"])
                if event == "RELEASE_TIMING":
                    release_times[row["job_id"]] = dict(planned_release_us=int(tags["planned_release_monotonic_us"])-row["experiment_epoch_monotonic_us"],
                        actual_release_us=int(tags["actual_release_monotonic_us"])-row["experiment_epoch_monotonic_us"],
                        release_lateness_us=int(tags["release_lateness_us"]))
                if event == "DEVICE_ADMISSION_WAIT":
                    writers["soft_admission_statistics"].writerow(dict(row, reason=tags.get("reason"), ready_to_now_us=tags.get("ready_to_now_us")))
                if event == "NODE_READY":
                    ready_times[(row["job_id"], row["node_id"])] = row["time_us"]
                if event == "SUBMIT":
                    submitted_times[(row["job_id"], row["node_id"])] = row["time_us"]
                if event == "NODE_COMPLETE":
                    for name, value in tags.items():
                        if name.startswith("component_") and name.endswith("_us"):
                            component = name[len("component_"):-len("_us")]
                            writers["components"].writerow(dict(row, component=component, duration_us=int(value),
                                scope="NESTED_NOT_ADDITIVE" if component.startswith("nested_") else "SUBOPERATION_NOT_EXTRA_NODE_DEMAND"))
                observation_end = max(observation_end, row["time_us"])
                if event in ("SCHEDULER_DECISION", "PREDICTION_REPLAN", "RUNTIME_STATE", "DEVICE_ADMISSION_WAIT", "SCHEDULER_METRICS"):
                    writers["control"].writerow(dict(row, tags=json.dumps(tags, sort_keys=True)))
                    if event == "SCHEDULER_METRICS":
                        scheduling_metrics = tags
                    if event == "RUNTIME_STATE":
                        runtime_state = tags
                        if "scheduler_calls" in tags:
                            control_cost = dict(count=int(tags["scheduler_calls"]),
                                total_us=int(tags["scheduler_total_us"]),max_us=int(tags["scheduler_max_us"]))
                    if event == "SCHEDULER_DECISION":
                        cost = row["actual_occupancy_us"]
                        control_cost["count"] += 1
                        control_cost["total_us"] += cost
                        control_cost["max_us"] = max(control_cost["max_us"], cost)
                if event == "BACKEND_COMPLETE":
                    writers["backends"].writerow(dict(row, backend_status=tags.get("backend_status")))
                if event == "SOFT_QUEUE":
                    writers["soft_queues"].writerow(dict(row, **tags))
                    queue_totals[row["task_id"]] = tags
                if event == "BATCH_COMMIT":
                    detail = row.get("detail", "")
                    members = int(detail.split("members=", 1)[1].split(";", 1)[0]) if "members=" in detail else None
                    writers["batches"].writerow(dict(batch_id=request, resource_id=row["resource_id"], time_us=row["time_us"], members=members, detail=detail))
                if event in ("CPU_LOGICAL_BEGIN", "CPU_LOGICAL_RESUME"):
                    if request in logical_slices or len(logical_slices) >= 4096:
                        raise ValueError("duplicate or excessive logical CPU reservations")
                    logical_slices[request] = row["time_us"]
                elif event in ("CPU_LOGICAL_PREEMPT", "CPU_LOGICAL_COMPLETE", "CPU_LOGICAL_CANCELLED"):
                    if request not in logical_slices:
                        raise ValueError("logical CPU reservation ended without matching begin")
                    logical_resource(row, "CPU_VIRTUAL_RESERVATION_NOT_COMPUTATION", logical_slices.pop(request), row["time_us"])
                if event in ("NODE_START", "RESUME"):
                    if request in slices or len(slices) >= 4096 or len(seen_cpu) >= 4096:
                        raise ValueError("duplicate CPU slice start or active-slice capacity exceeded")
                    slices[request] = row["time_us"]
                    seen_cpu.add(request)
                elif event == "PREEMPT":
                    if request not in slices:
                        raise ValueError("CPU pause without matching start")
                    resource(row, "CPU_SERVICE_SLICE_WALL", slices.pop(request), row["time_us"])
                elif event in ("NODE_COMPLETE", "FAIL") and row.get("node_id") and request:
                    measured = row["processor_service_us"] if tags.get("device_type") == "CPU" else int(tags.get("device_api_us", row["actual_occupancy_us"]))
                    planned_start = int(tags.get("submitted_planned_start_us", -1))
                    planned_end = int(tags.get("submitted_planned_end_us", -1))
                    planned_config, actual_config = int(tags.get("planned_configuration_us", 0)), int(tags.get("actual_configuration_us", 0))
                    node = {key: row.get(key) for key in columns["nodes"]}
                    node.update(tags)
                    ready = ready_times.pop((row["job_id"], row["node_id"]), None)
                    submitted = submitted_times.pop((row["job_id"], row["node_id"]), None)
                    node.update(actual_start_us=row["start_us"], actual_end_us=row["end_us"],
                                ready_us=ready, submitted_us=submitted,
                                ready_to_submit_us=submitted-ready if submitted is not None and ready is not None else None,
                                compute_complete_us=int(tags["compute_complete_monotonic_us"])-row["experiment_epoch_monotonic_us"] if tags.get("compute_complete_monotonic_us") else row["end_us"],
                                physical_resource_release_us=int(tags["physical_resource_release_monotonic_us"])-row["experiment_epoch_monotonic_us"] if int(tags.get("physical_resource_release_monotonic_us", 0)) > 0 else None,
                                estimated_execution_us=row["conservative_execution_us"], actual_execution_us=measured,
                                start_error_us=row["start_us"] - planned_start if planned_start >= 0 and row["start_us"] is not None else None,
                                end_error_us=row["end_us"] - planned_end if planned_end >= 0 and row["end_us"] is not None else None,
                                potential_execution_saving_us=max(0, row["conservative_execution_us"] - measured) if measured >= 0 else None,
                                potential_configuration_saving_us=max(0, planned_config - actual_config),
                                certified_saving_us=max(path_credits.get(tuple(str(tags.get(key, "")) for key in
                                    ("formal_task_id", "formal_job_id", "formal_node_id")), {}).values(), default=0), status=event)
                    writers["nodes"].writerow(node)
                    if tags.get("timing_mode") == "CONSERVATIVE_COMPATIBLE" and tags.get("device_type") != "CPU":
                        logical_resource(row, "DEVICE_API_BUDGET", int(tags["logical_start_us"]), int(tags["logical_release_us"]))
                    if request in slices:
                        resource(row, "CPU_SERVICE_SLICE_WALL", slices.pop(request), row["end_us"])
                    elif request not in seen_cpu and row["start_us"] is not None:
                        resource(row, "NPU_TIMING_SIMULATION" if tags.get("timing_simulated") == "true" else tags.get("device_type", "UNKNOWN") + "_API", row["start_us"], row["end_us"])
                    seen_cpu.discard(request)
                elif event in ("DMA_FRAME_BOUNDARY", "TRANSFER_ACQUIRED", "TRANSFER_RELEASED", "NMS_PARKED", "NMS_RESUMED", "WRITER_COMPLETE"):
                    writers["transfer_phases"].writerow(dict(
                        {key: row.get(key) for key in ("event", "time_us", "job_id", "node_id", "request_id", "resource_id")},
                        **{key: tags.get(key) for key in ("phase_scope", "rp_ownership_retained", "compute_overlap_proven")}))
                elif event in ("CONFIG_COMPLETE", "CONFIG_FAIL"):
                    resource(row, "CONFIG", row["start_us"], row["end_us"])
                    resource(row, "CONFIG_REC", row["start_us"], row["end_us"], rec_resource)
                elif event in ("RESIDENCY_VERIFY_COMPLETE", "RESIDENCY_VERIFY_FAIL"):
                    resource(row, "RESIDENCY_CHECK_NO_REC", row["start_us"], row["end_us"])
                elif event in ("CONFIG_BUDGET_RELEASE", "CONFIG_BUDGET_CANCELLED"):
                    logical_resource(row, "CONFIG_BUDGET", int(tags["logical_start_us"]), int(tags["logical_release_us"]))
                    logical_resource(row, "REC_BUDGET", int(tags["logical_start_us"]), int(tags["logical_release_us"]), rec_resource)
                elif event in ("JOB_COMPLETE", "JOB_FAIL", "JOB_SETTLED", "JOB_DROPPED"):
                    ready_times = {key: value for key, value in ready_times.items() if key[0] != row.get("job_id")}
                    finish, release = row.get("end_us"), row.get("start_us")
                    deadline = int(tags.get("deadline_us", -1))
                    job = dict(tags, task_id=row.get("task_id"), job_id=row.get("job_id"),
                               release_us=release if release is not None else row["time_us"], finish_us=finish,
                               response_us=finish-release if finish is not None and release is not None else None,
                               deadline_margin_us=deadline-finish if deadline >= 0 and finish is not None else None, status=event)
                    release = release_times.pop(row["job_id"], {})
                    job.update(release)
                    job["initial_predicted_completion_us"] = initial_jobs.pop(row["job_id"], None)
                    if release:
                        job["release_us"] = release["planned_release_us"]
                    if release and job["finish_us"] is not None:
                        job["actual_release_response_us"] = job["finish_us"]-release["actual_release_us"]
                    writers["jobs"].writerow(job)
                    job_outcomes[(job["task_id"],job["job_id"])] = job
        if rows != receipt["written"] or slices or seen_cpu or logical_slices:
            raise ValueError("row count mismatch or unfinished CPU slices; experiment export incomplete")
        plan_path=source.parent / "release_plan.jsonl"
        observed_jobs={key[1] for key in job_outcomes}
        if plan_path.is_file():
            with plan_path.open() as plan:
                for line in plan:
                    item=json.loads(line)
                    if item["job_id"] not in observed_jobs and item["job_id"] not in release_times:
                        writers["jobs"].writerow(dict(task_id=item["job_id"].rsplit("_job",1)[0],job_id=item["job_id"],
                            planned_release_us=item["planned_release_us"],deadline_us=item.get("deadline_us"),
                            total_nodes=item["nodes"],completed_nodes=0,status="NOT_RELEASED"))
        performance = {}
        for task in {key[0] for key in job_outcomes}:
            jobs = [job for key, job in job_outcomes.items() if key[0] == task]
            completed = [job for job in jobs if job["status"] == "JOB_COMPLETE"]
            responses = [job["response_us"] for job in completed if job["response_us"] is not None]
            deliveries = sorted((job["finish_us"],job["release_us"]) for job in completed)
            area, current_generation, previous_time = 0, None, None
            for finish, release in deliveries:
                if previous_time is not None:
                    elapsed = finish-previous_time
                    area += (previous_time-current_generation)*elapsed + elapsed*elapsed/2
                current_generation = max(current_generation if current_generation is not None else release,release)
                previous_time = finish
            if previous_time is not None:
                elapsed = max(0,observation_end-previous_time)
                area += (previous_time-current_generation)*elapsed + elapsed*elapsed/2
            span = observation_end-deliveries[0][0] if deliveries else 0
            performance[task] = dict(completed=len(completed), observed_terminal_jobs=len(jobs),
                response_mean_us=sum(responses)/len(responses) if responses else None, response_max_us=max(responses,default=None),
                throughput_jobs_per_second=len(completed)*1000000/observation_end if observation_end else None,
                aoi_time_average_after_first_delivery_us=area/span if span else None,
                aoi_before_first_delivery="UNKNOWN_NOT_ASSUMED_ZERO", queue_totals=queue_totals.get(task,{}))
        (destination / "summary.json").write_text(json.dumps({
            "schema": "runtime-export-v1", "rows": rows, "events": counters,
            "resource_observed_occupancy_us": resource_occupancy,
            "observation_end_us": observation_end, "scheduler_decision_cost": control_cost,
            "runtime_state": runtime_state,
            "runtime_scheduling_metrics": scheduling_metrics,
            "per_task_performance": performance,
            "actual_dpr_successes": counters.get("CONFIG_COMPLETE", 0),
            "actual_dpr_failures": counters.get("CONFIG_FAIL", 0),
            "configuration_reuse_hits": counters.get("CONFIG_REUSE", 0),
            "completed_node_records": counters.get("NODE_COMPLETE",0),
            "failed_node_records": counters.get("FAIL",0),
            "performance_scope": "ACTUAL_OBSERVATION_NOT_ASSUMED_COMPLETE_FORMAL_WINDOW",
            "complete": True, "time_unit": "integer microseconds relative to experiment epoch",
            "cpu_slice_scope": "wall interval; actual processor service is separately reported",
            "saving_scope": "certified_saving_us is maximum node credit on one affected path, NOT sum or global budget; ledger.csv is authoritative per-path accounting",
            "hardware_qualification": "NOT_INFERRED_FROM_TRACE", "numerical_validation": "NOT_PERFORMED"}, indent=2) + "\n")
        for name in ("window_summary.json", "drain_summary.json"):
            path = source.parent / name
            if path.is_file():
                (destination / name).write_bytes(path.read_bytes())
        diagnostic = Path(str(source.parent) + ".diagnostics.jsonl")
        with (destination / "memory_statistics.csv").open("w", newline="") as output:
            fields = ["monotonic_us", "stage", "VmRSS_kib", "VmHWM_kib", "VmSwap_kib", "Threads", "MemAvailable_kib"]
            writer = csv.DictWriter(output, fieldnames=fields)
            writer.writeheader()
            if diagnostic.is_file():
                with diagnostic.open() as samples:
                    for line in samples:
                        sample = json.loads(line)
                        values = dict(monotonic_us=sample.get("monotonic_us"), stage=sample.get("stage"))
                        for key, label in (("VmRSS", "VmRSS_kib"), ("VmHWM", "VmHWM_kib"), ("VmSwap", "VmSwap_kib"), ("Threads", "Threads"), ("MemAvailable", "MemAvailable_kib")):
                            text = sample.get("meminfo" if key == "MemAvailable" else "process_status", "")
                            found = re.search(r"^" + key + r":\s*(\d+)", text, re.M)
                            values[label] = int(found[1]) if found else None
                        writer.writerow(values)
    except Exception:
        (destination / "INCOMPLETE").write_text("export failed; do not use partial CSV as a complete experiment\n")
        raise
    finally:
        for handle in handles.values():
            handle.close()


def export_device_log(source, destination):
    destination = Path(destination)
    counts = {}
    with Path(source).open() as stream, (destination / "device_operations.csv").open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=["event", "operation", "detail", "begin_ns", "end_ns", "duration_ns", "rc", "raw_record_json"])
        writer.writeheader()
        for line in stream:
            row = json.loads(line)
            name = row["event"]
            counts[name] = counts.get(name, 0) + 1
            writer.writerow(dict(event=name, operation=row.get("operation"), detail=row.get("detail"),
                begin_ns=row.get("begin_ns", row.get("start_ns", row.get("ns"))), end_ns=row.get("end_ns"),
                duration_ns=row.get("duration_ns"), rc=row.get("rc"), raw_record_json=json.dumps(row, sort_keys=True)))
    (destination / "device_evidence.json").write_text(json.dumps(dict(events=counts,
        clock="absolute CLOCK_MONOTONIC nanoseconds; align using runtime experiment_epoch_monotonic_us * 1000",
        hardware_parallelism="NOT_INFERRED_FROM_API_OR_RUN_STORE_OVERLAP",
        required_evidence="current-run NPU counter progress within actual FFT DMA envelope; completion and output checks remain mandatory",
        timings="nested lease fsync/store and API suboperations must not be added twice"), indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Stream a complete runtime JSONL archive into plotting CSVs; never runs hardware")
    parser.add_argument("trace", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--rec-resource", type=int, default=99)
    parser.add_argument("--device-log", type=Path)
    options = parser.parse_args()
    export_trace(options.trace, options.output, options.rec_resource)
    if options.device_log:
        try:
            export_device_log(options.device_log, options.output)
        except Exception:
            (options.output / "DEVICE_EXPORT_INCOMPLETE").write_text("native operation export failed; preserve original JSONL\n")
            raise
