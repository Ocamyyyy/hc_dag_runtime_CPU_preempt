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
                                   function_id=-1, metric="device_api_us"))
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


def main():
    parser = argparse.ArgumentParser(description="Enumerate all required calibration combinations and review genuine board samples; never runs hardware")
    parser.add_argument("--plan", type=Path, required=True)
    parser.add_argument("--samples", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    plan = json.loads(args.plan.read_text())
    if plan.get("schema") != "runtime-calibration-plan-v1":
        raise ValueError("unsupported calibration plan")
    rows = []
    if args.samples:
        with args.samples.open() as stream:
            rows = list(csv.DictReader(stream))
    result, status = summarize(plan, rows)
    args.output.mkdir(parents=True, exist_ok=False)
    with (args.output / "execution_statistics.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(result[0]))
        writer.writeheader()
        writer.writerows(result)
    (args.output / "calibration_status.json").write_text(json.dumps(status, indent=2) + "\n")
    print(json.dumps(status, indent=2))


if __name__ == "__main__":
    main()
