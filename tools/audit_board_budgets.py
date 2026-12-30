#!/usr/bin/env python3
import argparse
import csv
import hashlib
import json
from pathlib import Path
import tarfile


def audit(archive, parameters, output):
    archive, output = Path(archive), Path(output)
    parameter_bytes = Path(parameters).read_bytes()
    contract = json.loads(parameter_bytes)
    manifest_path = Path(__file__).resolve().parents[1] / "config/hardware/formal_joint_try9.json"
    firmware = json.loads(manifest_path.read_text())["firmware"]
    digest = hashlib.sha256()
    with archive.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    checksum = digest.hexdigest()
    receipt = Path(str(archive) + ".sha256")
    if receipt.exists() and receipt.read_text().split()[0] != checksum:
        raise ValueError("archive SHA256 mismatch")
    rows, seen, summary = [], set(), {}
    with tarfile.open(archive) as package:
        for member in package:
            if not member.isfile():
                continue
            if member.name.endswith("/summary.json"):
                summary = json.load(package.extractfile(member))
            if not member.name.endswith("/events.jsonl"):
                continue
            for line in package.extractfile(member):
                event = json.loads(line)
                kind = event.get("event")
                if kind not in ("NODE_COMPLETE", "CONFIG_COMPLETE"):
                    continue
                identity = (kind, event["job_id"], event["node_id"], event["request_id"])
                if identity in seen:
                    raise ValueError("duplicate completed operation identity")
                seen.add(identity)
                tags = event.get("tags", {})
                cpu = kind == "NODE_COMPLETE" and tags.get("device_type") == "CPU"
                reserved = int(tags.get("planned_configuration_us", 0)) if kind == "CONFIG_COMPLETE" else event["conservative_execution_us"]
                actual = event.get("processor_service_us", -1) if cpu else int(tags.get("device_api_us", -1))
                application = "soft_eo" if event["task_id"].startswith("soft_eo") else event["task_id"]
                resource = {0: "CPU0", 1: "CPU1", 10: "RP0", 11: "RP1", 20: "NPU"}.get(event["resource_id"], "UNKNOWN")
                matches = [item for item in contract["parameter_classes"] if
                    kind == "NODE_COMPLETE" and item["application"] == application and
                    item["resource"] == resource and event["node_id"] in item["node_aliases"]]
                candidate = matches[0] if len(matches) == 1 else {}
                if kind == "CONFIG_COMPLETE":
                    identity = int(tags.get("bitstream_id", -1))
                    bindings = [item for item in firmware if item["resource_id"] == event["resource_id"] and item["configuration_id"] == identity]
                    targets = [item for item in contract["DPR"] if len(bindings) == 1 and item["resource"] == resource and item["RM"] == bindings[0]["rm"]]
                    candidate = targets[0] if len(targets) == 1 else {}
                row = dict(event=kind, job_id=event["job_id"], node_id=event["node_id"],
                    request_id=event["request_id"], resource=resource, reserved_us=reserved,
                    actual_demand_us=actual, delta_us=reserved-actual if actual >= 0 else None,
                    basis="CPU_THREAD_SERVICE" if cpu else "FULL_DEVICE_API",
                    calibration_parameter=candidate.get("parameter_key"),
                    calibrated_demand_ns=candidate.get("proposed_scheduling_demand_ns"),
                    calibrated_max_ns=candidate.get("formal_max_ns"),
                    comparison_proposal_only_multiplier=3 if resource == "NPU" else 2 if kind == "NODE_COMPLETE" else None,
                    comparison_proposal_only_ns=candidate.get("formal_max_ns", 0) * (3 if resource == "NPU" else 2) if kind == "NODE_COMPLETE" and candidate else None,
                    worker_queue_wait_us=int(tags.get("worker_queue_wait_us", -1)),
                    shared_resource_wait_us=int(tags.get("shared_resource_wait_us", -1)),
                    reference_read_us=int(tags.get("reference_read_us", -1)),
                    model_select_us=int(tags.get("model_select_us", -1)),
                    configuration_prepare_us=int(tags.get("configuration_prepare_us", -1)),
                    configuration_load_call_us=int(tags.get("configuration_load_call_us", -1)),
                    configuration_restore_us=int(tags.get("configuration_restore_us", -1)),
                    components={key: value for key, value in tags.items() if key.startswith("component_")})
                rows.append(row)
    output.mkdir(parents=True, exist_ok=False)
    with (output / "operations.csv").open("w", newline="") as stream:
        fields = list(rows[0]) if rows else ["event"]
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        for row in rows:
            writer.writerow(dict(row, components=json.dumps(row["components"], sort_keys=True)))
    report = dict(schema="board-budget-audit-v1", scope="completed_operations_only", archive_sha256=checksum,
        parameter_sha256=hashlib.sha256(parameter_bytes).hexdigest(),
        operations=len(rows), over_budget=[row for row in rows if row["delta_us"] is not None and row["delta_us"] < 0],
        unavailable_internal_components="UNAVAILABLE_NOT_INFERRED_FROM_RESIDUAL",
        parameter_changes_applied=False, empirical_margin_reapplied=False,
        runtime_passed=summary.get("passed"), theoretical_WCET_or_safety_certification=False)
    (output / "audit.json").write_text(json.dumps(report, indent=2) + "\n")
    return report


def audit_series(archives, parameters, output):
    output = Path(output)
    output.mkdir(parents=True, exist_ok=False)
    reports, rows = [], []
    for index, archive in enumerate(archives):
        folder = output / ("source_%d" % index)
        report = audit(archive, parameters, folder)
        reports.append(report)
        with (folder / "operations.csv").open() as stream:
            for row in csv.DictReader(stream):
                rows.append(dict(source_archive=Path(archive).name, source_sha256=report["archive_sha256"], **row))
    with (output / "r12_r13_operations.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)
    contract = json.loads(Path(parameters).read_text())
    coverage = []
    for item in contract["parameter_classes"] + contract["DPR"]:
        measured = [row for row in rows if row["calibration_parameter"] == item["parameter_key"]]
        coverage.append(dict(parameter_key=item["parameter_key"], observations=len(measured),
            joint_max_ns=max([int(row["actual_demand_us"]) * 1000 for row in measured if int(row["actual_demand_us"]) >= 0], default=None),
            calibration_max_ns=item["formal_max_ns"], calibrated_demand_ns=item["proposed_scheduling_demand_ns"]))
    summary = dict(schema="r12-r13-budget-comparison-v1", sources=reports, coverage=coverage,
        frozen_parameter_changes_applied=False, multiplier_fields="MAINLINE1_PROPOSAL_ONLY_NOT_APPLIED_TO_RUNTIME", initialization_bypass="NOT_A_JOB_OPERATION_EXCLUDED",
        npu_tail="r13 Soft1 API 6905377us; output-capture to API return about 6479704us; flush/lease/file I/O split unavailable before r14",
        m2_tail="r13 M2 manager load-call envelope 3462961us; actual sysfs write duration unavailable before r14; not pure configuration transfer",
        missing_combinations="UNOBSERVED_NOT_ZERO; joint mapping is not a replacement for the original 79-case calibration",
        model_transition_comparison="model_select_us preserved per node; original four dedicated transition cases were not rerun")
    (output / "comparison.json").write_text(json.dumps(summary, indent=2) + "\n")
    return summary


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Read returned archives only; never runs hardware or changes budgets")
    parser.add_argument("archive", nargs="+")
    parser.add_argument("--parameters", default="config/calibration/parameters_for_reanalysis.json")
    parser.add_argument("--output", required=True)
    options = parser.parse_args()
    if len(options.archive) == 1:
        report = audit(options.archive[0], options.parameters, options.output)
        print(json.dumps({"operations": report["operations"], "over_budget": len(report["over_budget"]), "parameter_changes_applied": False}))
    else:
        report = audit_series(options.archive, options.parameters, options.output)
        print(json.dumps({"sources": len(report["sources"]), "operations": sum(item["operations"] for item in report["sources"]), "parameter_changes_applied": False}))
