import argparse
import csv
import json
import math
from pathlib import Path
import statistics


def cases(plan):
    result = []
    for application, nodes in plan["families"].items():
        for node in nodes:
            for resource in node["resources"]:
                result.append(dict(case_id=f'{application}:{node["node"]}:r{resource}',
                                   application=application, node=node["node"],
                                   function_id=node["function_id"], resource_id=resource,
                                   metric="processor_service_us" if resource in plan["cpu_compute"] else "device_api_us"))
    for resource, configurations in plan["configuration_domains"].items():
        for source in configurations:
            for target in configurations:
                result.append(dict(case_id=f"CONFIG:r{resource}:{source}->{target}",
                                   application="CONFIG_REUSE" if source == target else "CONFIG",
                                   node=f"{source}->{target}", resource_id=int(resource),
                                   function_id=-1, metric="reuse_check_us" if source == target else "device_api_us"))
    for source, target in plan["model_switches"]:
        result.append(dict(case_id=f"MODEL:{source}->{target}", application="MODEL",
                           node=f"{source}->{target}", resource_id=20, function_id=-1, metric="device_api_us"))
    return result


def summarize(plan, rows):
    required = cases(plan)
    grouped = {case["case_id"]: [] for case in required}
    seen = set()
    for row in rows:
        if row["case_id"] not in grouped:
            raise ValueError("unknown measurement identity: " + row["case_id"])
        if row["phase"] not in ("warmup", "measurement") or row["status"] not in ("SUCCEEDED", "FAILED"):
            raise ValueError("invalid sample phase/status")
        identity = (row["case_id"], row["phase"], row.get("sample_id"))
        if not identity[2] or identity in seen:
            raise ValueError("missing/duplicate sample identity")
        seen.add(identity)
        grouped[row["case_id"]].append(row)
    output, incomplete = [], []
    for case in required:
        samples = grouped[case["case_id"]]
        warmups = [row for row in samples if row["phase"] == "warmup" and row["status"] == "SUCCEEDED"]
        measured = [row for row in samples if row["phase"] == "measurement" and row["status"] == "SUCCEEDED"]
        values = [float(row[case["metric"]]) for row in measured]
        if any(not math.isfinite(value) or value < 0 for value in values):
            raise ValueError("missing/nonfinite/negative required timing: " + case["case_id"])
        failed = sum(row["status"] != "SUCCEEDED" for row in samples)
        complete = len(warmups) >= plan["warmups"] and len(measured) >= plan["measurements"] and not failed
        if not complete:
            incomplete.append(case["case_id"])
        output.append(dict(case, warmups=len(warmups), measurements=len(measured), failed=failed,
                           observed_min_us=min(values) if values else None,
                           observed_max_us=max(values) if values else None,
                           mean_us=statistics.mean(values) if values else None,
                           empirical_estimate_us=math.ceil(max(values) * (1 + plan["empirical_margin"])) if values else None,
                           complete=complete))
    return output, dict(schema="runtime-calibration-review-v1", expected_cases=len(required),
                        missing_or_failed_cases=incomplete, sample_coverage_complete=not incomplete,
                        hardware_evidence_independently_verified=False,
                        eligible_for_formal_parameter_freeze=False,
                        minimum_is_theoretical_lower_bound=False, estimate_is_theoretical_wcet=False,
                        reason="coverage and empirical statistics only; require board provenance, boundary review, concurrency evidence and adapter compatibility before handoff")


def parameters(plan, summary):
    applications = {"SAR": "hard_sar", "HardEO": "hard_eo", "SoftEO": "soft_eo"}
    resources = {0: "CPU0", 1: "CPU1", 10: "RP0", 11: "RP1", 20: "NPU"}
    classes, configurations, models = [], [], []
    for row in summary:
        if row["application"] not in applications:
            (models if row["application"] == "MODEL" else configurations).append(row)
            continue
        node = row["node"]
        aliases = [node]
        if row["application"] == "SAR" and node.endswith("_0"):
            aliases = [node[:-1] + str(index) for index in range(4)]
        estimate = row["empirical_estimate_us"]
        observed_min = row["observed_min_us"]
        classes.append(dict(parameter_key=f'{applications[row["application"]]}:{node}:{resources[row["resource_id"]]}',
                            application=applications[row["application"]], resource=resources[row["resource_id"]],
                            representative_node=node, node_aliases=aliases, function_id=row["function_id"],
                            basis="cpu_service_ns" if row["metric"] == "processor_service_us" else "api_ns",
                            formal_samples_total=row["measurements"], formal_max_ns=None if row["observed_max_us"] is None else round(row["observed_max_us"] * 1000),
                            proposed_scheduling_demand_ns=None if estimate is None or not row["complete"] else estimate * 1000,
                            observed_min_ns=None if observed_min is None else round(observed_min * 1000),
                            bcet_lower_bound_ns=None, margin_fraction=plan["empirical_margin"], proven_WCET=False,
                            ready_for_unconditional_hard_RTA=False, initialization_excluded=True,
                            condition="SERIAL_W3_GLOBAL_SESSION_PROTECTION", status="OBSERVED_REVIEW_REQUIRED" if row["complete"] else "MISSING_OR_FAILED",
                            sharing_qualification="same frozen stage/size/batch/gain/layout only; no new numerical qualification"))
    return dict(version="try9-runtime-calibration-review-v1", unit="ns", parameter_classes=classes,
                configuration_transitions=configurations, model_transitions=models,
                model_transition_note="target complete API after a real source inference; selection is separately recorded, not the difference of two inference times",
                minimum_is_theoretical_lower_bound=False, proven_WCET=False, eligible_for_formal_parameter_freeze=False)


def main():
    parser = argparse.ArgumentParser(description="Enumerate all required calibration combinations and review genuine board samples; never runs hardware")
    parser.add_argument("--plan", type=Path, required=True)
    parser.add_argument("--samples", type=Path)
    parser.add_argument("--journal", type=Path, help="durable samples.jsonl from runtime_calibration_board_test")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    plan = json.loads(args.plan.read_text())
    if plan.get("schema") != "runtime-calibration-plan-v1":
        raise ValueError("unsupported calibration plan")
    rows = []
    if args.samples and args.journal:
        raise ValueError("use --samples or --journal, not both")
    if args.samples:
        with args.samples.open() as stream:
            rows = list(csv.DictReader(stream))
    if args.journal:
        rows = [json.loads(line) for line in args.journal.read_text().splitlines()]
    result, status = summarize(plan, rows)
    args.output.mkdir(parents=True, exist_ok=False)
    with (args.output / "execution_statistics.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(result[0]))
        writer.writeheader()
        writer.writerows(result)
    (args.output / "calibration_status.json").write_text(json.dumps(status, indent=2) + "\n")
    (args.output / "parameters.json").write_text(json.dumps(parameters(plan, result), indent=2) + "\n")
    print(json.dumps(status, indent=2))


if __name__ == "__main__":
    main()
