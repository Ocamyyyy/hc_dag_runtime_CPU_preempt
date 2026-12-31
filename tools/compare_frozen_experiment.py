import argparse
import csv
import hashlib
import json
from pathlib import Path


PIN = "ef219a2be95a982cfd1f152f90f0925f83f82cc3888b5b26834e920792821b08"


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def records(path):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        return list(csv.DictReader(stream))


def table(path, rows):
    fields = list(dict.fromkeys(key for row in rows for key in row)) or ["no_samples"]
    with path.open("w", newline="", encoding="utf-8-sig") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)


def audit(contract, output, run=None):
    if hashlib.sha256((contract / "manifest.json").read_bytes()).hexdigest() != PIN:
        raise ValueError("unexpected frozen manifest")
    manifest = read(contract / "manifest.json")
    for item in manifest["files"]:
        path = (contract / item["path"]).resolve()
        if contract.resolve() not in path.parents or hashlib.sha256(path.read_bytes()).hexdigest() != item["sha256"]:
            raise ValueError("frozen payload changed: " + item["path"])
    output.mkdir(parents=True, exist_ok=False)
    interface = read(contract / "runtime_interface.json")
    soft = iter(interface["soft_tasks"])
    names = {}
    for task in interface["task_contracts"]:
        identity = task["priority"] if task["criticality"] == "hard" else next(soft)["task_id"]
        names[identity] = task["name"]
    inverse = {name: identity for identity, name in names.items()}
    external = interface["external_node_ids"]
    node_ids = {(names[int(key.split(":")[0])], value): int(key.split(":")[1]) for key, value in external.items()}
    overlaps = records(contract / "deployment_evidence/model_shared_domain_overlaps.csv")
    table(output / "model_resource_gaps.csv", overlaps)
    gap = dict(schema="frozen-resource-gap-review-v1", mapping_id=manifest["candidate"]["mapping_id"],
               DEPLOYMENT_APPROVED=False, MODEL_EXPERIMENT_READY=True,
               model_overlap_evidence=overlaps, serial_RTA_certificate=False,
               qualified_handoff="complete FFT frame with Hard640/Soft352 ImageMake, not pure core overlap",
               unqualified=["generic NMS parking in this workload", "active Writer plus local DPR", "NPU compute plus DPR", "arbitrary FPGA/NPU physical overlap"],
               hard_sar_response_bound_ms=70598, hard_sar_analysis_margin_ms=4402,
               margin_covers_unmodelled_shared_wait_proven=False)
    (output / "resource_gap_review.json").write_text(json.dumps(gap, indent=2) + "\n")
    actual_nodes, actual_jobs = {}, {}
    if run:
        initialization = read(run / "initialization.json")
        if initialization["manifest_sha256"] != PIN or initialization["mapping_id"] != gap["mapping_id"]:
            raise ValueError("board run is not the same frozen contract; refusing cross-mapping comparison")
        if initialization["tick_ns"] != interface["tick_ns"]:
            raise ValueError("scaled Mock time is not physical board time")
        if not read(run / "events.jsonl.status.json").get("complete"):
            raise ValueError("incomplete board Trace")
        for row in records(run / "export/nodes.csv"):
            task = inverse[row["task_id"]]
            sequence = int(row["job_id"].rsplit("_job", 1)[1])
            key = (task, sequence, node_ids[(row["task_id"], row["node_id"])])
            if key in actual_nodes:
                raise ValueError("duplicate board node identity")
            actual_nodes[key] = row
        for row in records(run / "export/jobs.csv"):
            key = (inverse[row["task_id"]], int(row["job_id"].rsplit("_job", 1)[1]))
            if key in actual_jobs:
                raise ValueError("duplicate board Job identity")
            actual_jobs[key] = row
    comparisons, job_comparisons, gantt = [], [], []
    for mode in ("BUDGET", "MEASURED_REFERENCE"):
        directory = contract / "simulation_reference" / mode
        for reference in records(directory / "nodes.csv"):
            key = tuple(int(reference[field]) for field in ("task_id", "job_id", "node_id"))
            actual = actual_nodes.get(key)
            row = dict(mode=mode, task_id=key[0], job_id=key[1], node_id=key[2],
                       node_name=external[f"{key[0]}:{key[2]}"],
                       match="MATCHED" if actual else "MISSING_BOARD" if run else "REFERENCE_ONLY",
                       simulation_start_us=round(float(reference["start"]) * 1000),
                       simulation_end_us=round(float(reference["completion"] or reference["last_observed_end"]) * 1000))
            if actual:
                row["board_execution_status"]=actual.get("status","UNKNOWN_TERMINAL_STATUS")
                for field in ("initial_planned_start_us", "initial_planned_end_us", "submitted_planned_start_us", "submitted_planned_end_us", "actual_start_us", "actual_end_us", "actual_execution_us", "estimated_execution_us", "ready_to_submit_us"):
                    row[field] = actual.get(field)
                row["simulation_start_error_us"] = int(actual["actual_start_us"])-row["simulation_start_us"]
                row["simulation_end_error_us"] = int(actual["actual_end_us"])-row["simulation_end_us"]
            elif run:
                job=actual_jobs.get(key[:2],{})
                row["board_execution_status"]="NOT_RELEASED" if job.get("status")=="NOT_RELEASED" else "NOT_EXECUTED_OR_NO_TERMINAL_EVENT"
            comparisons.append(row)
        for reference in records(directory / "jobs.csv"):
            key = (int(reference["task_id"]), int(reference["job_id"]))
            actual = actual_jobs.get(key)
            job_comparisons.append(dict(mode=mode, task_id=key[0], job_id=key[1],
                simulation_response_us=round(float(reference["response"] or 0)*1000),
                board_response_us=actual.get("response_us") if actual else None,
                board_status=actual.get("status") if actual else "MISSING_BOARD" if run else "REFERENCE_ONLY"))
        for reference in records(directory / "resources.csv"):
            gantt.append(dict(source=mode, resource_id=reference["resource"],
                              start_us=round(float(reference["start"])*1000), end_us=round(float(reference["end"])*1000),
                              kind=reference["label"]))
    if run:
        for actual in records(run / "export/resources.csv"):
            gantt.append(dict(source="BOARD", **actual))
        history, residents, pending = [], {10: "Bypass", 11: "Bypass"}, {}
        with (run / "events.jsonl").open() as stream:
            for line in stream:
                event = json.loads(line)
                kind, resource = event.get("event"), event.get("resource_id")
                if kind == "CONFIG_BEGIN":
                    pending[event["request_id"]] = event
                if kind not in ("CONFIG_COMPLETE", "CONFIG_FAIL", "CONFIG_REUSE"):
                    continue
                task = inverse[event["task_id"]]
                node = node_ids[(event["task_id"], event["node_id"])]
                definitions = next(item["nodes"] for item in interface["hard_tasks"] if item["id"] == task) if task < 2 else next(item["nodes"] for item in interface["soft_tasks"] if item["task_id"] == task)
                definition = next(item for item in definitions if item.get("id", item.get("node_id")) == node)
                required = definition.get("bit", definition.get("bitstream"))
                begin = pending.pop(event.get("request_id"), {})
                history.append(dict(resource_id=resource, job_id=event["job_id"], node_id=event["node_id"], event=kind,
                    old_rm=residents.get(resource, "UNKNOWN"), target_rm=required,
                    begin_us=event.get("start_us") if kind != "CONFIG_REUSE" else event["time_us"],
                    end_us=event.get("end_us") if kind != "CONFIG_REUSE" else event["time_us"],
                    runtime_begin_event_us=begin.get("time_us"), actual_DPR=kind=="CONFIG_COMPLETE"))
                if kind == "CONFIG_COMPLETE":
                    residents[resource] = required
                if kind == "CONFIG_FAIL":
                    residents[resource] = "INVALID"
        table(output / "rp_configuration_history.csv", history)
    table(output / "node_simulation_comparison.csv", comparisons)
    table(output / "job_response_comparison.csv", job_comparisons)
    table(output / "resource_gantt_data.csv", gantt)
    summary = dict(mapping_id=gap["mapping_id"], source_manifest_sha256=PIN, board_run_present=bool(run),
                   board_completed_nodes=sum(row.get("status")=="NODE_COMPLETE" for row in actual_nodes.values()),
                   board_failed_nodes=sum(row.get("status")=="FAIL" for row in actual_nodes.values()),
                   reference_rows_are_not_board_completion_counts=True,
                   per_mode_nodes={mode: sum(row["mode"] == mode for row in comparisons) for mode in ("BUDGET", "MEASURED_REFERENCE")},
                   missing_board_nodes=sum(row["match"] == "MISSING_BOARD" for row in comparisons),
                   scope="IDENTITY_ALIGNED_MEASUREMENTS_NOT_EXPECTED_PERFORMANCE_OR_HARDWARE_CERTIFICATION")
    (output / "comparison_summary.json").write_text(json.dumps(summary, indent=2)+"\n")
    return summary


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Audit frozen references and align by task/Job/node identity; never execute hardware")
    parser.add_argument("--contract", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--run", type=Path)
    options = parser.parse_args()
    print(json.dumps(audit(options.contract, options.output, options.run), indent=2))
