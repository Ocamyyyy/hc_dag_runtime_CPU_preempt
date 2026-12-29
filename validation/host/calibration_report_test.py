import copy
import importlib.util
import json
from pathlib import Path
import sys

root = Path(sys.argv[1])
specification = importlib.util.spec_from_file_location("calibration_report", root / "tools/calibration_report.py")
module = importlib.util.module_from_spec(specification)
specification.loader.exec_module(module)
plan = json.loads((root / "config/calibration/try9_runtime.json").read_text())
required = module.cases(plan)
assert len(required) == 79
assert plan["warmups"] == 1 and plan["measurements"] == 3
assert len({case["case_id"] for case in required}) == len(required)
assert any(case["function_id"] == 130 and case["resource_id"] == 11 for case in required)
statistics, status = module.summarize(plan, [])
assert len(status["missing_or_failed_cases"]) == 79 and not status["eligible_for_formal_parameter_freeze"]
rows = []
for case in required:
    for phase, count in (("warmup", plan["warmups"]), ("measurement", plan["measurements"])):
        for index in range(count):
            rows.append(dict(case_id=case["case_id"], sample_id=str(index), phase=phase, status="SUCCEEDED", **{case["metric"]: str(100 + index)}))
statistics, status = module.summarize(plan, rows)
assert status["sample_coverage_complete"] and not status["eligible_for_formal_parameter_freeze"]
assert all(row["observed_min_us"] == 100 and row["empirical_estimate_us"] == 128 for row in statistics)
parameters = module.parameters(plan, statistics)
assert len(parameters["parameter_classes"]) == 57
assert len(parameters["configuration_transitions"]) == 18
assert len(parameters["model_transitions"]) == 4
assert all(row["proposed_scheduling_demand_ns"] == 128000 for row in parameters["parameter_classes"])
assert all(row["bcet_lower_bound_ns"] is None and not row["proven_WCET"] for row in parameters["parameter_classes"])
bad = copy.deepcopy(rows)
bad[-1]["status"] = "FAILED"
assert not module.summarize(plan, bad)[1]["sample_coverage_complete"]
bad = copy.deepcopy(rows)
bad[-1][required[-1]["metric"]] = "nan"
try:
    module.summarize(plan, bad)
except ValueError:
    pass
else:
    raise AssertionError("nonfinite samples accepted")
print("CALIBRATION_REPORT_PASS synthetic schema/statistics regression only; not board measurements")
