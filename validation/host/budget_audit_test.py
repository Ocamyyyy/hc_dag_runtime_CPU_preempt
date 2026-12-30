import importlib.util
import io
import json
from pathlib import Path
import tarfile
import tempfile
import sys

root = Path(sys.argv[1])
spec = importlib.util.spec_from_file_location("audit", root / "tools/audit_board_budgets.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
with tempfile.TemporaryDirectory(prefix="hc-budget-audit-") as temporary:
    base = Path(temporary)
    archive = base / "result.tar.gz"
    cpu = dict(event="NODE_COMPLETE", job_id="hard_sar_job1", task_id="hard_sar", node_id="S2_0",
               request_id=1, resource_id=0, conservative_execution_us=100, processor_service_us=80,
               tags=dict(device_type="CPU", device_api_us="1000", shared_resource_wait_us="500"))
    config = dict(event="CONFIG_COMPLETE", job_id="hard_sar_job1", task_id="hard_sar", node_id="S7_0",
                  request_id=2, resource_id=10, tags=dict(planned_configuration_us="100", device_api_us="120",
                  worker_queue_wait_us="900", configuration_load_call_us="80"))
    def package(rows):
        with tarfile.open(archive, "w:gz") as output:
            data = ("\n".join(json.dumps(row) for row in rows) + "\n").encode()
            entry = tarfile.TarInfo("runs/unit/events.jsonl")
            entry.size = len(data)
            output.addfile(entry, io.BytesIO(data))
    package([cpu, config])
    parameters = root / "config/calibration/parameters_for_reanalysis.json"
    report = module.audit(archive, parameters, base / "audit")
    assert report["operations"] == 2 and len(report["over_budget"]) == 1
    assert report["over_budget"][0]["delta_us"] == -20
    assert not report["parameter_changes_applied"] and not report["empirical_margin_reapplied"]
    comparison = module.audit_series([archive, archive], parameters, base / "series")
    assert len(comparison["sources"]) == 2 and not comparison["frozen_parameter_changes_applied"]
    covered = next(item for item in comparison["coverage"] if item["parameter_key"] == "hard_sar:S2:CPU0")
    assert covered["observations"] == 2 and covered["joint_max_ns"] == 80000
    assert any(item["joint_max_ns"] is None for item in comparison["coverage"])
    package([cpu, cpu])
    try:
        module.audit(archive, parameters, base / "duplicate")
    except ValueError as error:
        assert "duplicate" in str(error)
    else:
        raise AssertionError("duplicate event identity accepted")
print("BUDGET_AUDIT_PASS CPU service/API/queue boundaries; no hardware executed")
