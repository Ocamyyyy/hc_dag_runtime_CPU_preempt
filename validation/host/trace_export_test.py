import csv
import json
import runpy
import sys
import tempfile
from pathlib import Path


def main():
    export = runpy.run_path(str(Path(sys.argv[1]) / "tools/export_runtime_trace.py"))["export_trace"]
    with tempfile.TemporaryDirectory(prefix="hc-trace-export-") as scratch:
        root = Path(scratch)
        source = root / "events.jsonl"
        rows = []

        def event(name, time, **fields):
            row = dict(schema="runtime-event-v2", event=name, time_us=time, task_id="hard", job_id="hard:1",
                       node_id="cpu", request_id=1, resource_id=0, tags={}, start_us=None, end_us=None)
            row.update(fields)
            rows.append(row)

        event("NODE_START", 20)
        event("PREEMPT", 30)
        event("RESUME", 40)
        event("NODE_COMPLETE", 50, start_us=20, end_us=50, conservative_execution_us=40,
              actual_occupancy_us=30, processor_service_us=20, actual_cpu_core=0, error_code=0,
              tags=dict(device_type="CPU", initial_planned_start_us="10", initial_planned_end_us="80",
                        reference_read_us="3",
                        component_stage_forward_ready_us="9",
                        formal_task_id="0", formal_job_id="1", formal_node_id="0",
                        initial_schedule_revision="1", submitted_planned_start_us="15",
                        submitted_planned_end_us="70", submitted_schedule_revision="2"))
        event("BACKEND_COMPLETE", 51, start_us=20, end_us=50, actual_occupancy_us=30,
              processor_service_us=20, error_code=0, tags=dict(backend_status="0"))
        event("CPU_LOGICAL_BEGIN", 51)
        event("CPU_LOGICAL_PREEMPT", 55)
        event("CPU_LOGICAL_RESUME", 58)
        event("CPU_LOGICAL_COMPLETE", 65)
        event("CONFIG_COMPLETE", 80, node_id="fft", request_id=2, resource_id=10, start_us=60, end_us=80)
        event("CONFIG_BUDGET_RELEASE", 85, node_id="fft", request_id=2, resource_id=10,
              start_us=60, end_us=80, tags=dict(logical_start_us="60", logical_release_us="85"))
        event("JOB_COMPLETE", 90, node_id="", start_us=0, end_us=90,
              tags=dict(deadline_us="100", completed_nodes="2", total_nodes="2", unsettled_nodes="0", deadline_miss="false"))
        event("RUNTIME_STATE",91,actual_occupancy_us=0,tags=dict(scheduler_calls="123",scheduler_total_us="456",scheduler_max_us="78"))
        rows.append(dict(schema="chapter4-scheduling-trace-v1", event="PATH_RETIRED", logical_tick=1, tick_ns=1000000,
                         remaining_path_slack_ticks=5, certified_saving_ticks=0))
        rows.append(dict(schema="chapter4-scheduling-trace-v1", event="PATH_RECLAIM", logical_tick=1,tick_ns=1000,
                         node_task_id=0,job_id=1,node_id=0,path_id=0,certified_saving_ticks=7))
        rows.append(dict(schema="chapter4-scheduling-trace-v1", event="PATH_RECLAIM", logical_tick=1,tick_ns=1000,
                         node_task_id=0,job_id=1,node_id=0,path_id=1,certified_saving_ticks=5))
        source.write_text("".join(json.dumps(row) + "\n" for row in rows))
        status = Path(str(source) + ".status.json")
        status.write_text(json.dumps(dict(complete=True, written=len(rows), lost=0, failed=False)))
        destination = root / "output"
        export(source, destination)
        with (destination / "nodes.csv").open() as stream:
            node = next(csv.DictReader(stream))
            assert node["actual_execution_us"] == "20" and node["actual_occupancy_us"] == "30"
            assert node["start_error_us"] == "5" and node["end_error_us"] == "-20"
            assert node["potential_execution_saving_us"] == "20" and node["certified_saving_us"] == "7"
            assert node["reference_read_us"] == "3"
        with (destination / "resources.csv").open() as stream:
            intervals = list(csv.DictReader(stream))
            assert len(intervals) == 4
            assert [(row["start_us"], row["end_us"]) for row in intervals[:2]] == [("20", "30"), ("40", "50")]
            assert [row["resource_id"] for row in intervals[2:]] == ["10", "99"]
        with (destination / "jobs.csv").open() as stream:
            job = next(csv.DictReader(stream))
            assert job["response_us"] == "90" and job["deadline_margin_us"] == "10"
        with (destination / "logical_resources.csv").open() as stream:
            intervals = list(csv.DictReader(stream))
            assert len(intervals) == 4
            assert [(row["start_us"], row["end_us"]) for row in intervals[:2]] == [("51", "55"), ("58", "65")]
            assert intervals[-1]["kind"] == "REC_BUDGET" and intervals[-1]["resource_id"] == "99"
        with (destination / "backends.csv").open() as stream:
            backend = next(csv.DictReader(stream))
            assert backend["end_us"] == "50" and backend["processor_service_us"] == "20"
        assert json.loads((destination / "summary.json").read_text())["complete"]
        native = root / "formal_device.jsonl"
        native.write_text(json.dumps(dict(event="DEVICE_OPERATION_TIMING", operation="W3_LEASE_STORE", begin_ns=10, end_ns=20, duration_ns=10, rc=0)) + "\n")
        exporter = runpy.run_path(str(Path(sys.argv[1]) / "tools/export_runtime_trace.py"))["export_device_log"]
        exporter(native, destination)
        assert json.loads((destination / "device_evidence.json").read_text())["events"]["DEVICE_OPERATION_TIMING"] == 1
        with (destination / "device_operations.csv").open() as stream:
            assert next(csv.DictReader(stream))["duration_ns"] == "10"
        with (destination / "components.csv").open() as stream:
            component = next(csv.DictReader(stream))
            assert component["duration_us"] == "9" and component["component"] == "stage_forward_ready"
        assert json.loads((destination / "summary.json").read_text())["scheduler_decision_cost"] == dict(count=123,total_us=456,max_us=78)
        event("NODE_READY", 101, node_id="timer", request_id=0, resource_id=20)
        event("SUBMIT", 102, node_id="timer", request_id=5, resource_id=20)
        event("NODE_COMPLETE", 110, node_id="timer", request_id=5, resource_id=20, start_us=102, end_us=110,
              actual_occupancy_us=8, conservative_execution_us=8, processor_service_us=-1, error_code=0,
              tags=dict(device_type="NPU", timing_simulated="true", npu_mode="timer", hardware_inference="false"))
        timer_source = root / "timer.jsonl"
        timer_source.write_text("".join(json.dumps(row) + "\n" for row in rows))
        Path(str(timer_source) + ".status.json").write_text(json.dumps(dict(complete=True, written=len(rows), lost=0, failed=False)))
        export(timer_source, root / "timer-export")
        with (root / "timer-export/resources.csv").open() as stream:
            assert list(csv.DictReader(stream))[-1]["kind"] == "NPU_TIMING_SIMULATION"
        with (root / "timer-export/nodes.csv").open() as stream:
            timer = list(csv.DictReader(stream))[-1]
            assert timer["timing_simulated"] == "true" and timer["ready_to_submit_us"] == "1"
        status.write_text(json.dumps(dict(complete=False, written=len(rows), lost=1, failed=False)))
        try:
            export(source, root / "invalid")
        except ValueError:
            pass
        else:
            raise AssertionError("incomplete trace must be rejected")
        assert not (root / "invalid").exists()
    print("TRACE_EXPORT_PASS CPU slices, prediction deltas, CONFIG/Rec separation, Job metrics, lost-trace rejection; fixture only")


if __name__ == "__main__":
    main()
