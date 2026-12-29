#!/usr/bin/env python3
import argparse
import csv
import json
from pathlib import Path


def export_trace(source, destination, rec_resource=99):
    source, destination = Path(source), Path(destination)
    receipt = json.loads(Path(str(source) + ".status.json").read_text())
    if not receipt.get("complete") or receipt.get("lost") or receipt.get("failed"):
        raise ValueError("incomplete trace archive; not eligible for experiment export")
    destination.mkdir(parents=True, exist_ok=False)
    columns = {
        "nodes": ["task_id", "job_id", "node_id", "request_id", "resource_id", "device_type",
                  "timing_mode", "logical_budget_us", "logical_service_us", "logical_start_us", "logical_release_us",
                  "sar_mode", "input_source", "output_source", "reference_manifest_sha256", "job_reference_binding_us",
                  "initial_planned_start_us", "initial_planned_end_us", "initial_schedule_revision",
                  "submitted_planned_start_us", "submitted_planned_end_us", "submitted_schedule_revision",
                  "actual_start_us", "actual_end_us", "estimated_execution_us", "actual_execution_us",
                  "actual_occupancy_us", "processor_service_us", "actual_cpu_core", "planned_configuration_us",
                  "worker_queue_wait_us", "shared_resource_wait_us", "device_api_us", "data_transfer_us",
                  "hardware_active_us", "shared_resource_domain", "configuration_prepare_us",
                  "configuration_load_call_us", "configuration_restore_us",
                  "actual_configuration_us", "start_error_us", "end_error_us", "potential_execution_saving_us",
                  "potential_configuration_saving_us", "certified_saving_us", "status", "error_code"],
        "jobs": ["task_id", "job_id", "release_us", "finish_us", "response_us", "deadline_us",
                 "deadline_margin_us", "deadline_miss", "completed_nodes", "total_nodes", "unsettled_nodes", "status",
                 "job_completion_scope", "actual_last_backend_end_us"],
        "resources": ["task_id", "job_id", "node_id", "request_id", "resource_id", "kind", "start_us", "end_us"],
        "ledger": ["logical_tick", "tick_ns", "event", "task_id", "job_id", "release_tick", "path_id",
                   "soft_debit_ticks", "remaining_path_slack_ticks", "initial_path_slack_ticks",
                   "candidate_execution_saving_ticks", "candidate_configuration_saving_ticks",
                   "certified_saving_ticks", "used_saving_ticks", "detail"],
        "control": ["event", "time_us", "actual_occupancy_us", "tags"],
        "logical_resources": ["task_id", "job_id", "node_id", "request_id", "resource_id", "kind", "start_us", "end_us"],
        "backends": ["task_id", "job_id", "node_id", "request_id", "resource_id", "start_us", "end_us",
                     "actual_occupancy_us", "processor_service_us", "error_code", "backend_status"],
    }
    handles, writers = {}, {}
    slices, seen_cpu = {}, set()
    logical_slices = {}
    counters, rows = {}, 0
    resource_occupancy, control_cost = {}, dict(count=0, total_us=0, max_us=0)
    runtime_state, observation_end = {}, 0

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
                observation_end = max(observation_end, row["time_us"])
                if event in ("SCHEDULER_DECISION", "PREDICTION_REPLAN", "RUNTIME_STATE"):
                    writers["control"].writerow(dict(row, tags=json.dumps(tags, sort_keys=True)))
                    if event == "RUNTIME_STATE":
                        runtime_state = tags
                    if event == "SCHEDULER_DECISION":
                        cost = row["actual_occupancy_us"]
                        control_cost["count"] += 1
                        control_cost["total_us"] += cost
                        control_cost["max_us"] = max(control_cost["max_us"], cost)
                if event == "BACKEND_COMPLETE":
                    writers["backends"].writerow(dict(row, backend_status=tags.get("backend_status")))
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
                    measured = row["processor_service_us"] if tags.get("device_type") == "CPU" else row["actual_occupancy_us"]
                    planned_start = int(tags.get("submitted_planned_start_us", -1))
                    planned_end = int(tags.get("submitted_planned_end_us", -1))
                    planned_config, actual_config = int(tags.get("planned_configuration_us", 0)), int(tags.get("actual_configuration_us", 0))
                    node = {key: row.get(key) for key in columns["nodes"]}
                    node.update(tags)
                    node.update(actual_start_us=row["start_us"], actual_end_us=row["end_us"],
                                estimated_execution_us=row["conservative_execution_us"], actual_execution_us=measured,
                                start_error_us=row["start_us"] - planned_start if planned_start >= 0 and row["start_us"] is not None else None,
                                end_error_us=row["end_us"] - planned_end if planned_end >= 0 and row["end_us"] is not None else None,
                                potential_execution_saving_us=max(0, row["conservative_execution_us"] - measured) if measured >= 0 else None,
                                potential_configuration_saving_us=max(0, planned_config - actual_config),
                                certified_saving_us=0, status=event)
                    writers["nodes"].writerow(node)
                    if tags.get("timing_mode") == "CONSERVATIVE_COMPATIBLE" and tags.get("device_type") != "CPU":
                        logical_resource(row, "DEVICE_API_BUDGET", int(tags["logical_start_us"]), int(tags["logical_release_us"]))
                    if request in slices:
                        resource(row, "CPU_SERVICE_SLICE_WALL", slices.pop(request), row["end_us"])
                    elif request not in seen_cpu and row["start_us"] is not None:
                        resource(row, tags.get("device_type", "UNKNOWN") + "_API", row["start_us"], row["end_us"])
                    seen_cpu.discard(request)
                elif event in ("CONFIG_COMPLETE", "CONFIG_FAIL"):
                    resource(row, "CONFIG", row["start_us"], row["end_us"])
                    resource(row, "CONFIG_REC", row["start_us"], row["end_us"], rec_resource)
                elif event in ("CONFIG_BUDGET_RELEASE", "CONFIG_BUDGET_CANCELLED"):
                    logical_resource(row, "CONFIG_BUDGET", int(tags["logical_start_us"]), int(tags["logical_release_us"]))
                    logical_resource(row, "REC_BUDGET", int(tags["logical_start_us"]), int(tags["logical_release_us"]), rec_resource)
                elif event in ("JOB_COMPLETE", "JOB_FAIL", "JOB_SETTLED", "JOB_DROPPED"):
                    finish, release = row.get("end_us"), row.get("start_us")
                    deadline = int(tags.get("deadline_us", -1))
                    job = dict(tags, task_id=row.get("task_id"), job_id=row.get("job_id"),
                               release_us=release if release is not None else row["time_us"], finish_us=finish,
                               response_us=finish-release if finish is not None and release is not None else None,
                               deadline_margin_us=deadline-finish if deadline >= 0 and finish is not None else None, status=event)
                    writers["jobs"].writerow(job)
        if rows != receipt["written"] or slices or seen_cpu or logical_slices:
            raise ValueError("row count mismatch or unfinished CPU slices; experiment export incomplete")
        (destination / "summary.json").write_text(json.dumps({
            "schema": "runtime-export-v1", "rows": rows, "events": counters,
            "resource_observed_occupancy_us": resource_occupancy,
            "observation_end_us": observation_end, "scheduler_decision_cost": control_cost,
            "runtime_state": runtime_state,
            "complete": True, "time_unit": "integer microseconds relative to experiment epoch",
            "cpu_slice_scope": "wall interval; actual processor service is separately reported",
            "saving_scope": "potential only; boundaries require qualification; certified credit remains zero",
            "hardware_qualification": "NOT_INFERRED_FROM_TRACE", "numerical_validation": "NOT_PERFORMED"}, indent=2) + "\n")
    except Exception:
        (destination / "INCOMPLETE").write_text("export failed; do not use partial CSV as a complete experiment\n")
        raise
    finally:
        for handle in handles.values():
            handle.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Stream a complete runtime JSONL archive into plotting CSVs; never runs hardware")
    parser.add_argument("trace", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--rec-resource", type=int, default=99)
    options = parser.parse_args()
    export_trace(options.trace, options.output, options.rec_resource)
