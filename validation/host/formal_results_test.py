import importlib.util
import hashlib
import json
from pathlib import Path
import sys
import tempfile


root = Path(sys.argv[1]).resolve()
spec = importlib.util.spec_from_file_location("formal_results", root / "tools/check_formal_joint_results.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


def write(path, value):
    path.write_text(json.dumps(value))


with tempfile.TemporaryDirectory(prefix="hc-four-rm-results-") as temporary:
    directory = Path(temporary) / "run"
    device = directory / "device"
    device.mkdir(parents=True)
    write(directory / "summary.json", dict(execution_scope="PHYSICAL_DEVICES", passed=True,
          completed_jobs=4, completed_nodes=51, jobs=[dict(task_id=identity, job_id=str(identity),
          status="COMPLETED", completed_nodes=count) for identity, count in enumerate((8, 31, 6, 6))]))
    write(directory / "events.jsonl.status.json", dict(complete=True, failed=False, lost=0))
    write(directory / "initialization.json", dict(manifest_sha256="bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480"))
    models = [dict(event="MODEL_SELECTED", detail=json.dumps(dict(model=model, Session_identity=session, Device_identity=1)))
              for model, session in (("hard640", 10), ("soft352", 20), ("soft352", 20))]
    records = models + [dict(event="FORMAL_CONFIG_RESTORED", rp=partition, rm=rm)
                       for partition, rm in ((0, "bypass"), (1, "bypass"), (0, "fft"), (0, "nms"), (1, "imagemake"), (1, "m2"))]
    records += [dict(event="FORMAL_DEVICE_LOG_FINAL", complete=True)]
    (device / "formal_device.jsonl").write_text("".join(json.dumps(row) + "\n" for row in records))
    (device / "identity.jsonl").write_text("".join(json.dumps(row) + "\n" for row in models + [dict(event="NPU_COLD_RESET_SEQUENCE_SUBMITTED")]))
    event_path = Path(str(directory) + ".fpga_events.jsonl")
    status_path = Path(str(event_path) + ".status.json")
    completions = [dict(domain=1, event=2, error_code=0, resource_id=resource, function_id=function)
                   for resource, function in ((10, 100), (10, 350), (11, 310), (11, 110))]
    event_path.write_text("".join(json.dumps(row) + "\n" for row in completions))
    write(status_path, dict(complete=True, failed=False, lost=0, accepted=4, written=4))
    result = module.check(directory)
    assert result["runtime_milestone_passed"], result
    assert result["observed_npu_model_calls"] == dict(hard640=1, soft352=2)
    assert result["actual_rm_execution_completions"]["M2"] == 1
    completions[-1]["domain"] = 0
    event_path.write_text("".join(json.dumps(row) + "\n" for row in completions))
    assert not module.check(directory)["runtime_milestone_passed"]
    completions[-1]["domain"] = 1
    event_path.write_text("".join(json.dumps(row) + "\n" for row in completions))
    write(status_path, dict(complete=True, failed=False, lost=0, accepted=5, written=5))
    assert not module.check(directory)["runtime_milestone_passed"]
    status_path.unlink()
    assert not module.check(directory)["runtime_milestone_passed"]
    write(status_path, dict(complete=True, failed=False, lost=0, accepted=4, written=4))
    summary = json.loads((directory / "summary.json").read_text())
    summary.update(execution_scope="MIXED_REAL_CPU_FPGA_DPR_TIMED_NPU", npu_mode="timer",
                   npu_hardware_inference=False, timed_npu_completed_nodes=4)
    write(directory / "summary.json", summary)
    (device / "formal_device.jsonl").write_text("".join(json.dumps(row) + "\n" for row in records if row not in models))
    (device / "identity.jsonl").write_text("")
    timers = [dict(event="NODE_COMPLETE", resource_id=20, job_id=str(task), node_id=node, request_id=identity,
                   tags=dict(timing_simulated="true")) for identity, (task, node) in enumerate(
                       ((0, "InputUpload"), (0, "NPU"), (2, "E2_NPU"), (3, "E2_NPU")), 1)]
    (directory / "events.jsonl").write_text("".join(json.dumps(row) + "\n" for row in timers))
    result = module.check(directory)
    assert result["runtime_milestone_passed"] and not result["npu_hardware_inference"], result
    (directory / "events.jsonl").write_text("".join(json.dumps(row) + "\n" for row in timers + timers[:1]))
    assert not module.check(directory)["runtime_milestone_passed"]
    finite_jobs, finite_events, release_plan = [], [], []
    request = 1
    for task, count in enumerate((8, 31, 6, 6)):
        for sequence in (1, 2):
            identity = f"task{task}_job{sequence}"
            finite_jobs.append(dict(task_id=task, job_id=identity, status="COMPLETED", completed_nodes=count))
            release_plan.append(dict(task_id=task, sequence=sequence, job_id=identity))
            finite_events.append(dict(event="JOB_RELEASE", job_id=identity))
            for node in range(count):
                finite_events.append(dict(event="NODE_COMPLETE", job_id=identity, node_id=str(node), request_id=request))
                request += 1
    summary.update(execution_scope="PHYSICAL_DEVICES", npu_mode="real", npu_hardware_inference=True,
                   timed_npu_completed_nodes=0, finite_functional_validation=True, finite_release_plan_sha256="a" * 64,
                   completed_jobs=8, completed_nodes=102, jobs=finite_jobs, functional_execution_completed=True)
    write(directory / "summary.json", summary)
    write(directory / "release_plan.json", dict(functional_only=True, periodic_deadline_certified=False,
          source_sha256="a" * 64, parent_manifest_sha256="bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480",
          releases=release_plan))
    write(directory / "device_workers.json", dict(rp_phase_handoff_enabled=True, all_workers_and_rps_settled=True))
    write(directory / "initialization.json", dict(manifest_sha256="bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480",
          finite_release_plan_sha256="a" * 64))
    (device / "formal_device.jsonl").write_text("".join(json.dumps(row) + "\n" for row in records + models))
    (device / "identity.jsonl").write_text(json.dumps(dict(event="NPU_COLD_RESET_SEQUENCE_SUBMITTED")) + "\n")
    (directory / "events.jsonl").write_text("".join(json.dumps(row) + "\n" for row in finite_events))
    assert module.check(directory)["runtime_milestone_passed"]
    (directory / "events.jsonl").write_text("".join(json.dumps(row) + "\n" for row in finite_events + finite_events[-1:]))
    assert not module.check(directory)["runtime_milestone_passed"]
    derived_mapping = "r21-three-rm-cpu-m2-soft-rp1-v1"
    initialization = json.loads((directory / "initialization.json").read_text())
    initialization.update(mapping_id=derived_mapping, old_mapping_rta_inherited=False,
                          functional_profile_sha256=hashlib.sha256((root / "config/experiments/three_rm_profile.json").read_bytes()).hexdigest())
    write(directory / "initialization.json", initialization)
    plan = json.loads((directory / "release_plan.json").read_text())
    plan["mapping_id"] = derived_mapping
    write(directory / "release_plan.json", plan)
    for row in finite_events:
        if row.get("event") == "NODE_COMPLETE" and row["job_id"].startswith("task1_") and int(row["node_id"]) < 12:
            row.update(resource_id=0, tags=dict(function_id="110", device_type="CPU"))
    (directory / "events.jsonl").write_text("".join(json.dumps(row) + "\n" for row in finite_events))
    derived_completions = [dict(domain=1, event=2, error_code=0, resource_id=resource, function_id=function)
                           for resource, function in [(10, 100)] * 8 + [(10, 350)] * 2 + [(11, 310)] * 4 + [(11, 410)] * 4]
    event_path.write_text("".join(json.dumps(row) + "\n" for row in derived_completions))
    write(status_path, dict(complete=True, failed=False, lost=0, accepted=18, written=18))
    assert module.check(directory)["runtime_milestone_passed"]
    initialization["functional_profile_sha256"] = "b" * 64
    write(directory / "initialization.json", initialization)
    assert not module.check(directory)["runtime_milestone_passed"]
with tempfile.TemporaryDirectory(prefix="hc-window-results-") as temporary:
    directory=Path(temporary)
    write(directory/"summary.json",dict(passed=True,completed_nodes=1,npu_mode="real"))
    write(directory/"window_summary.json",dict(duration_ms=1000))
    write(directory/"drain_summary.json",dict(window_closed=True,resources_settled=True,unreleased=0))
    write(directory/"events.jsonl.status.json",dict(complete=True,lost=0,failed=False))
    plan=dict(job_id="task_job1",task_id=0,sequence=1,hard=True,nodes=1,planned_release_us=0)
    (directory/"release_plan.jsonl").write_text(json.dumps(plan)+"\n")
    rows=[dict(event="JOB_RELEASE",job_id="task_job1"),dict(event="NODE_COMPLETE",job_id="task_job1",node_id="node",request_id=1),
          dict(event="JOB_COMPLETE",job_id="task_job1")]
    (directory/"events.jsonl").write_text("".join(json.dumps(row)+"\n" for row in rows))
    assert module.check(directory)["runtime_milestone_passed"]
    rows.append(rows[1]);(directory/"events.jsonl").write_text("".join(json.dumps(row)+"\n" for row in rows))
    assert not module.check(directory)["runtime_milestone_passed"]
    rows.pop();rows[-1]["event"]="JOB_DROPPED"
    (directory/"events.jsonl").write_text("".join(json.dumps(row)+"\n" for row in rows))
    assert not module.check(directory)["runtime_milestone_passed"]
print("FORMAL_RESULTS_PASS synthetic records only; not a board experiment")
