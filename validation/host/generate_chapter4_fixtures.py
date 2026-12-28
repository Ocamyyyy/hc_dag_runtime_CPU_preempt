import argparse
import hashlib
import json
from pathlib import Path
import random
import subprocess
import sys
from types import SimpleNamespace
from collections import deque


def main():
    if sys.version_info < (3,10):
        raise RuntimeError("the unchanged reference requires Python >= 3.10; do not rewrite it for Python 3.8")
    parser = argparse.ArgumentParser()
    parser.add_argument("--reference", type=Path, required=True)
    parser.add_argument("--interface", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    arguments = parser.parse_args()
    reference = arguments.reference.resolve()
    revision = subprocess.check_output(["git", "-C", str(reference), "rev-parse", "HEAD"], text=True).strip()
    if revision != "8cddf3bcf70299b9098b9e36d494c21c979d5ca8":
        raise ValueError("unreviewed algorithm revision")
    source_files = ["src/model.py", "src/hard_schedule.py", "src/unified_admission.py", "src/policy.py"]
    for relative in source_files:
        frozen = subprocess.check_output(["git","-C",str(reference),"show","HEAD:"+relative])
        if frozen != (reference/relative).read_bytes():
            raise ValueError("reference worktree differs from frozen source: "+relative)
    sys.path.insert(0, str(reference))
    from src.model import Criticality, Job, Node, NodeType, Task
    from src.hard_schedule import (HardSchedule, HardJobSchedule, HardNodeScheduleEntry,
        HardScheduleEvent, HardScheduleEventKind, StaticHardScheduleTemporaryState,
        StaticHardScheduleAuxiliaryState, generate_static_hard_schedule)
    from src.unified_admission import charges, deduct, waiting_windows
    from src.policy import SoftSchedulingPolicy, select_soft_schedule_actions
    from src.runtime_state import ActiveSoftJob, RuntimeState
    from src.soft_schedule import SoftCPUReadyEntry, SoftCPUActionCandidate, SoftNodeInstanceRef, SoftFPGABatchCandidate
    document = json.loads(arguments.interface.read_text())
    tasks = {}
    for source in document["hard_tasks"]:
        nodes = {}
        for item in source["nodes"]:
            nodes[item["id"]] = Node(source["id"], item["id"], NodeType(item["type"]),
                item["e"], item["r"], item["bit"], item["map"], set(item["pred"]),
                minimum_execution_time=item["minimum_e"], minimum_reconfiguration_time=item["minimum_r"])
        for node in nodes.values():
            for predecessor in node.predecessors:
                nodes[predecessor].successors.add(node.node_id)
        task = Task(source["id"], Criticality.HARD, source["T"], nodes,
            source["D"], source["O"], source["priority"])
        task.build_static_analysis()
        tasks[task.task_id] = task
    resources = document["resources"]
    all_resources = resources["cpu"] + resources["rp"] + resources["npu"]

    def initial(releases):
        schedule = HardSchedule()
        events = []
        counts = {}
        for sequence, (task_id, job_id, release) in enumerate(releases):
            task = tasks[task_id]
            slacks = {int(key): value for key, value in document["hard_rta"][str(task_id)]["path_slacks_ticks"].items()}
            job = Job.from_task(task, job_id, release, slacks)
            schedule.add_job(HardJobSchedule(job, {node_id: HardNodeScheduleEntry(node_id) for node_id in task.nodes}))
            counts[(task_id, job_id)] = dict(job.remaining_pred_count)
            events.append(HardScheduleEvent(release, sequence, HardScheduleEventKind.JOB_ARRIVAL, task_id=task_id, job_id=job_id))
        temporary = StaticHardScheduleTemporaryState(events, {resource: [] for resource in all_resources},
            {resource: None for resource in all_resources}, None)
        auxiliary = StaticHardScheduleAuxiliaryState(0, counts, next_event_sequence=len(events))
        generate_static_hard_schedule(tasks, temporary, auxiliary, schedule, 0)
        return schedule

    def serialize(schedule):
        rows = []
        for key, entry in sorted(schedule.jobs.items()):
            predictions = {}
            for node_id, node in sorted(entry.node_schedules.items()):
                row = {"cpu": [[interval.start, interval.end] for interval in node.cpu_intervals]}
                if node.fpga_interval:
                    row["device"] = [node.fpga_interval.config_start, node.fpga_interval.execution_end]
                    row["config_end"] = node.fpga_interval.config_end
                if node.npu_interval:
                    row["device"] = [node.npu_interval.start, node.npu_interval.end]
                    row["config_end"] = node.npu_interval.start
                predictions[str(node_id)] = row
            rows.append({"task": key[0], "job": key[1], "release": entry.job.release_time,
                "completed": sorted(node_id for node_id, node in entry.job.node_instances.items() if node.completed),
                "predictions": predictions})
        return rows

    planner = []
    for releases in [[(0, 1, 0), (1, 1, 0)], [(0, 1, 1800), (1, 1, 0)],
                     [(0, 1, 0), (0, 2, 15007), (1, 1, 0)]]:
        schedule = initial(releases)
        planner.append({"releases": releases, "expected": serialize(schedule)})
    rng = random.Random(20261228)
    admissions = []
    for case_id in range(24):
        schedule = initial([(0, 1, 0), (1, 1, 0)])
        now = [0, 5083, 5370, 14800][case_id] if case_id < 4 else rng.randrange(0, 15007)
        for entry in schedule.jobs.values():
            for node_id in tasks[entry.job.task_id].topological_order():
                prediction = entry.node_schedules[node_id]
                finish = (prediction.fpga_interval.execution_end if prediction.fpga_interval else
                          prediction.npu_interval.end if prediction.npu_interval else prediction.cpu_intervals[-1].end)
                if finish <= now:
                    entry.job.mark_node_completed(node_id)
        state = SimpleNamespace(time=now, hard_schedule=schedule,
            base_path_slacks={task_id: {int(key): value for key, value in document["hard_rta"][str(task_id)]["path_slacks_ticks"].items()} for task_id in tasks},
            future_path_reservations={}, unified_admission_ledger=[])
        windows = [{"task": key[0], "job": key[1], "values": {str(node_id): list(interval)
                    for node_id, interval in waiting_windows(tasks[key[0]], entry, entry.job.release_time, now).items()}}
                   for key, entry in sorted(schedule.jobs.items())]
        before = serialize(schedule)
        actions = []
        for action_id in range(3):
            kind = "fpga" if action_id < 2 else "npu"
            resource = [11, 10, 20][action_id]
            duration = rng.randrange(1, 3000)
            if case_id == 3:
                duration = 1 if kind == "fpga" else 6500
            rec = min(duration, rng.choice([0, 175, 180])) if kind == "fpga" else 0
            items = charges(state, tasks, kind, resource, duration, rec)
            debits = None if items is None else [{"key": list(key), "cost": cost, "future": job is None} for key, cost, job in items]
            if items is not None:
                deduct(state, items, kind)
            actions.append({"kind": kind, "resource": resource, "duration": duration, "rec": rec, "debits": debits})
        admissions.append({"now": now, "schedule": before, "windows": windows, "actions": actions})
    policies = []
    for fpga_profile in [False, True]:
        for scenario in range(3):
            source = document["soft_tasks"][0]
            nodes = {}
            for item in source["nodes"]:
                node = Node(source["task_id"],item["node_id"],NodeType(item["type"]),
                    item["execution_ticks"],item["reconfiguration_ticks"],item["bitstream"],item["resource"],
                    set(item["predecessors"]))
                if fpga_profile and node.node_id in (1,4):
                    capability = next(value for value in document["capabilities"] if value["task_id"] == 2 and value["node_id"] == node.node_id)
                    parameters = capability["parameters"]["fpga"]
                    node.node_type = NodeType.FPGA
                    node.execution_time = parameters["execution_time"]
                    node.reconfiguration_time = parameters["reconfiguration_time"]
                    node.bitstream = parameters["bitstream"]
                    node.mapped_resource = 11 if node.node_id == 1 else 10
                nodes[node.node_id] = node
            for node in nodes.values():
                for predecessor in node.predecessors:
                    nodes[predecessor].successors.add(node.node_id)
            task = Task(2,Criticality.SOFT,source["period_ticks"],nodes)
            state = RuntimeState(resource_executions={resource: None for resource in all_resources},
                active_soft_jobs={2:{}},latest_valid_release_times={2:10},
                rp_state={10:"NMS" if scenario == 0 else "FFT",11:"ImageMake" if scenario == 0 else "M2"})
            entries = []
            for node_id,node in nodes.items():
                cpu_queue,fpga_queue,npu_queue = deque(),deque(),deque()
                for ordinal in range(1,2+(node_id+scenario)%3):
                    job_id = node_id*10+ordinal
                    ref = SoftNodeInstanceRef(2,job_id,node_id)
                    remaining = 1 if node_id == 5 else node.execution_time
                    state.active_soft_jobs[2][job_id] = ActiveSoftJob(2,job_id,100+job_id,{},
                        completed_node_count=node_id,completed_node_ids=set(range(node_id)))
                    entries.append({"task":2,"job":job_id,"node":node_id,"release":100+job_id,
                        "remaining":remaining,"completed":node_id,"latest":10})
                    if node.is_cpu(): cpu_queue.append(SoftCPUReadyEntry(ref,remaining))
                    elif node.is_fpga(): fpga_queue.append(ref)
                    else: npu_queue.append(ref)
                state.soft_cpu_ready_queues[(2,node_id)] = cpu_queue
                state.soft_fpga_ready_queues[(2,node_id)] = fpga_queue
                state.soft_npu_ready_queues[(2,node_id)] = npu_queue
            cpu = [SoftCPUActionCandidate(resource,queue[0]) for resource in resources["cpu"]
                   for queue in state.soft_cpu_ready_queues.values() if queue]
            fpga = []
            rec_idle = scenario != 2
            for (task_id,node_id),queue in state.soft_fpga_ready_queues.items():
                if not queue: continue
                node = nodes[node_id]
                requires = state.rp_state[node.mapped_resource] != node.bitstream
                if requires and not rec_idle: continue
                for size in range(1,len(queue)+1):
                    fpga.append(SoftFPGABatchCandidate(2,node_id,node.mapped_resource,requires,tuple(list(queue)[:size])))
            decision = select_soft_schedule_actions(runtime_state=state,soft_tasks={2:task},cpu_candidates=cpu,
                fpga_candidates=fpga,policy=SoftSchedulingPolicy(1,1,.5,.5,.25,.25))
            policies.append({"fpga_profile":fpga_profile,"resident":state.rp_state,"rec_idle":rec_idle,"entries":entries,
                "soft_nodes":[{"id":node.node_id,"type":node.node_type.value,"resource":node.mapped_resource,
                    "execution":node.execution_time,"rec":node.reconfiguration_time,"rm":node.bitstream}
                    for node in nodes.values()],
                "cpu":[[action.cpu_id,action.ready_entry.node.task_id,action.ready_entry.node.job_id,action.ready_entry.node.node_id]
                    for action in decision.cpu_actions],
                "fpga":None if decision.fpga_batch is None else {"resource":decision.fpga_batch.target_rp_id,
                    "node":decision.fpga_batch.node_id,"jobs":[item.job_id for item in decision.fpga_batch.instances]}})
    result = {"reference_commit": revision,
        "interface_file_sha256": hashlib.sha256(arguments.interface.read_bytes()).hexdigest(),
        "source_sha256": {relative: hashlib.sha256((reference / relative).read_bytes()).hexdigest()
            for relative in source_files},
        "planner": planner, "admissions": admissions,"policies":policies}
    arguments.output.write_text(json.dumps(result, indent=2) + "\n")
    print(f"generated {len(planner)} predictions, {len(admissions)} window snapshots, 72 ordered actions, {len(policies)} policies")


if __name__ == "__main__":
    main()
