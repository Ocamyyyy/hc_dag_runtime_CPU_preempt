"""Tests for static hard schedule generation."""

from pathlib import Path

from src.hard_schedule import (
    CPUExecutionInterval,
    FPGAExecutionInterval,
    HardJobSchedule,
    HardNodeScheduleEntry,
    HardNodeRef,
    HardSchedule,
    HardScheduleEvent,
    HardScheduleEventKind,
    StaticHardScheduleAuxiliaryState,
    StaticHardScheduleTemporaryState,
    TemporaryHardReadyNode,
    TemporaryRunningHardCPUNode,
    _validate_static_hard_schedule,
    _enqueue_ready_node,
    _preempt_cpu_node,
    _start_cpu_node,
    _submit_one_hard_fpga_node,
    generate_static_hard_schedule,
)
from src.model import Criticality, Job, Node, NodeType, Task
from src.platform import Platform, Resource, ResourceType


def _build_task(
    *,
    task_id: int,
    phase: int,
    period: int = 20,
    deadline: int = 20,
    nodes: dict[int, Node],
) -> Task:
    """Create a hard task with validated DAG metadata."""

    task = Task(
        task_id=task_id,
        criticality=Criticality.HARD,
        period=period,
        deadline=deadline,
        phase=phase,
        priority=task_id,
        nodes=nodes,
    )
    task.validate_dag()
    return task


def _build_schedule_inputs(
    tasks: list[Task],
) -> tuple[dict[int, Task], StaticHardScheduleTemporaryState, StaticHardScheduleAuxiliaryState, HardSchedule]:
    """Create first-job planning inputs for hard schedule generation."""

    task_by_id = {task.task_id: task for task in tasks}
    resource_ids = sorted(
        {
            node.mapped_resource
            for task in tasks
            for node in task.nodes.values()
            if node.mapped_resource is not None
        }
    )
    temporary_state = StaticHardScheduleTemporaryState(
        event_table=[],
        ready_queues={resource_id: [] for resource_id in resource_ids},
        resource_execution={resource_id: None for resource_id in resource_ids},
        rec_execution=None,
    )
    auxiliary_state = StaticHardScheduleAuxiliaryState(
        current_time=0,
        remaining_pred_count={},
    )
    schedule = HardSchedule()

    for task in tasks:
        job = Job.from_task(task=task, job_id=1, release_time=task.phase, path_slack_template={})
        schedule.add_job(
            HardJobSchedule(
                job=job,
                node_schedules={
                    node_id: HardNodeScheduleEntry(node_id=node_id)
                    for node_id in sorted(task.nodes)
                },
            )
        )
        auxiliary_state.remaining_pred_count[(task.task_id, 1)] = dict(job.remaining_pred_count)
        temporary_state.event_table.append(
            HardScheduleEvent(
                time=task.phase,
                sequence=auxiliary_state.next_event_sequence,
                kind=HardScheduleEventKind.JOB_ARRIVAL,
                task_id=task.task_id,
                job_id=1,
            )
        )
        auxiliary_state.next_event_sequence += 1

    return task_by_id, temporary_state, auxiliary_state, schedule


def _build_platform() -> Platform:
    """Create a compact platform for hard-schedule tests."""

    return Platform(
        cpus={0: Resource(resource_id=0, resource_type=ResourceType.CPU)},
        rps={10: Resource(resource_id=10, resource_type=ResourceType.FPGA_RP)},
        rec=Resource(resource_id=999, resource_type=ResourceType.REC),
        initial_rp_state={10: None},
    )


def test_static_hard_schedule_state_models_paper_variables() -> None:
    """Verify temporary and auxiliary states explicitly model the paper variables."""

    task = _build_task(
        task_id=0,
        phase=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=2,
                mapped_resource=0,
            ),
            1: Node(
                task_id=0,
                node_id=1,
                node_type=NodeType.FPGA,
                execution_time=1,
                reconfiguration_time=1,
                mapped_resource=10,
            ),
        },
    )
    task_by_id, temporary_state, auxiliary_state, _ = _build_schedule_inputs([task])
    del task_by_id

    cpu_ref = HardNodeRef(task_id=0, job_id=1, node_id=0)
    fpga_ref = HardNodeRef(task_id=0, job_id=1, node_id=1)
    temporary_state.ready_queues[0].append(TemporaryHardReadyNode(node=cpu_ref, remaining_time=2))
    temporary_state.ready_queues[10].append(TemporaryHardReadyNode(node=fpga_ref, remaining_time=None))

    assert hasattr(temporary_state, "event_table")
    assert hasattr(temporary_state, "ready_queues")
    assert hasattr(temporary_state, "resource_execution")
    assert hasattr(temporary_state, "rec_execution")
    assert temporary_state.ready_queues[0][0].remaining_time == 2
    assert temporary_state.ready_queues[10][0].remaining_time is None
    assert temporary_state.resource_execution[0] is None
    assert temporary_state.rec_execution is None
    assert (0, 1) in auxiliary_state.remaining_pred_count


def test_cpu_ready_entry_stores_initial_remaining_time() -> None:
    """Verify first CPU ready entries keep node.execution_time as remaining_time."""

    task = _build_task(
        task_id=0,
        phase=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=5,
                mapped_resource=0,
            )
        },
    )
    _, temporary_state, _, _ = _build_schedule_inputs([task])
    node_ref = HardNodeRef(task_id=0, job_id=1, node_id=0)

    _enqueue_ready_node(task=task, node_ref=node_ref, temporary_state=temporary_state)

    assert temporary_state.ready_queues[0] == [
        TemporaryHardReadyNode(node=node_ref, remaining_time=5)
    ]


def test_start_cpu_node_records_running_state_and_finish_event() -> None:
    """Verify CPU dispatch moves state from ready to running with segment metadata."""

    task = _build_task(
        task_id=0,
        phase=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=4,
                mapped_resource=0,
            )
        },
    )
    _, temporary_state, auxiliary_state, schedule = _build_schedule_inputs([task])
    temporary_state.event_table = []
    auxiliary_state.next_event_sequence = 0
    ready_entry = TemporaryHardReadyNode(
        node=HardNodeRef(task_id=0, job_id=1, node_id=0),
        remaining_time=4,
    )

    _start_cpu_node(
        ready_entry=ready_entry,
        cpu_id=0,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=schedule,
    )

    running = temporary_state.resource_execution[0]
    assert isinstance(running, TemporaryRunningHardCPUNode)
    assert running.node == ready_entry.node
    assert running.dispatch_start_time == 0
    assert running.remaining_at_dispatch == 4
    assert len(temporary_state.event_table) == 1
    assert temporary_state.event_table[0].kind is HardScheduleEventKind.NODE_FINISH
    assert temporary_state.event_table[0].sequence == running.finish_event_sequence
    assert temporary_state.event_table[0].time == 4


def test_preempted_cpu_node_returns_to_ready_queue_with_updated_remaining_time() -> None:
    """Verify CPU preemption truncates the interval and requeues the remaining work."""

    high_task = _build_task(
        task_id=0,
        phase=1,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=1,
                mapped_resource=0,
            )
        },
    )
    low_task = _build_task(
        task_id=1,
        phase=0,
        nodes={
            0: Node(
                task_id=1,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=3,
                mapped_resource=0,
            )
        },
    )
    task_by_id, temporary_state, auxiliary_state, schedule = _build_schedule_inputs([high_task, low_task])
    temporary_state.event_table = []
    auxiliary_state.next_event_sequence = 0
    low_ref = HardNodeRef(task_id=1, job_id=1, node_id=0)

    _start_cpu_node(
        ready_entry=TemporaryHardReadyNode(node=low_ref, remaining_time=3),
        cpu_id=0,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=schedule,
    )
    running = temporary_state.resource_execution[0]
    assert isinstance(running, TemporaryRunningHardCPUNode)
    auxiliary_state.current_time = 1

    _preempt_cpu_node(
        tasks=task_by_id,
        cpu_id=0,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=schedule,
    )

    assert temporary_state.resource_execution[0] is None
    assert auxiliary_state.cancelled_event_sequences == {running.finish_event_sequence}
    assert [(it.start, it.end) for it in schedule.get_node_entry(1, 1, 0).cpu_intervals] == [(0, 1)]
    assert temporary_state.ready_queues[0][-1] == TemporaryHardReadyNode(node=low_ref, remaining_time=2)


def test_resumed_cpu_node_uses_ready_remaining_time_and_creates_second_interval() -> None:
    """Verify resumed CPU execution reuses the ready remaining_time as dispatch input."""

    task = _build_task(
        task_id=0,
        phase=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=3,
                mapped_resource=0,
            )
        },
    )
    _, temporary_state, auxiliary_state, schedule = _build_schedule_inputs([task])
    temporary_state.event_table = []
    auxiliary_state.next_event_sequence = 0
    node_ref = HardNodeRef(task_id=0, job_id=1, node_id=0)

    _start_cpu_node(
        ready_entry=TemporaryHardReadyNode(node=node_ref, remaining_time=3),
        cpu_id=0,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=schedule,
    )
    auxiliary_state.current_time = 1
    _preempt_cpu_node(
        tasks={0: task},
        cpu_id=0,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=schedule,
    )
    resumed_entry = temporary_state.ready_queues[0].pop()
    auxiliary_state.current_time = 4

    _start_cpu_node(
        ready_entry=resumed_entry,
        cpu_id=0,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=schedule,
    )

    running = temporary_state.resource_execution[0]
    assert isinstance(running, TemporaryRunningHardCPUNode)
    assert running.remaining_at_dispatch == 2
    assert [(it.start, it.end) for it in schedule.get_node_entry(0, 1, 0).cpu_intervals] == [(0, 1), (4, 6)]
    assert sum(it.end - it.start for it in schedule.get_node_entry(0, 1, 0).cpu_intervals) == 3


def test_fpga_resource_execution_keeps_hard_node_ref_only() -> None:
    """Verify FPGA temporary execution state stays lightweight."""

    task = _build_task(
        task_id=0,
        phase=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.FPGA,
                execution_time=2,
                reconfiguration_time=1,
                mapped_resource=10,
            )
        },
    )
    _, temporary_state, auxiliary_state, schedule = _build_schedule_inputs([task])
    temporary_state.event_table = []
    node_ref = HardNodeRef(task_id=0, job_id=1, node_id=0)
    temporary_state.ready_queues[10].append(TemporaryHardReadyNode(node=node_ref, remaining_time=None))

    _submit_one_hard_fpga_node(
        tasks={0: task},
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=schedule,
    )

    assert temporary_state.resource_execution[10] == node_ref
    assert not isinstance(temporary_state.resource_execution[10], TemporaryRunningHardCPUNode)
    assert temporary_state.rec_execution == node_ref


def test_auxiliary_state_only_keeps_time_pred_counts_and_event_helpers() -> None:
    """Verify auxiliary state no longer stores per-node CPU execution dictionaries."""

    auxiliary_state = StaticHardScheduleAuxiliaryState(
        current_time=0,
        remaining_pred_count={},
    )

    assert hasattr(auxiliary_state, "current_time")
    assert hasattr(auxiliary_state, "remaining_pred_count")
    assert hasattr(auxiliary_state, "cancelled_event_sequences")
    assert hasattr(auxiliary_state, "next_event_sequence")
    assert not hasattr(auxiliary_state, "remaining_time")
    assert not hasattr(auxiliary_state, "dispatch_start_time")
    assert not hasattr(auxiliary_state, "finish_event_sequence")


def test_generate_static_hard_schedule_cpu_chain() -> None:
    """Verify one CPU chain is scheduled serially on its mapped CPU."""

    task = _build_task(
        task_id=0,
        phase=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=2,
                mapped_resource=0,
                successors={1},
            ),
            1: Node(
                task_id=0,
                node_id=1,
                node_type=NodeType.CPU,
                execution_time=3,
                mapped_resource=0,
                predecessors={0},
            ),
        },
    )
    task_by_id, temporary_state, auxiliary_state, schedule = _build_schedule_inputs([task])

    generate_static_hard_schedule(task_by_id, temporary_state, auxiliary_state, schedule, start_time=0)

    job_schedule = schedule.get_job(0, 1)
    assert [(it.start, it.end) for it in job_schedule.node_schedules[0].cpu_intervals] == [(0, 2)]
    assert [(it.start, it.end) for it in job_schedule.node_schedules[1].cpu_intervals] == [(2, 5)]


def test_generate_static_hard_schedule_cpu_preemption() -> None:
    """Verify a higher-priority hard CPU node preempts a lower-priority one."""

    high_task = _build_task(
        task_id=0,
        phase=1,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=1,
                mapped_resource=0,
            )
        },
    )
    low_task = _build_task(
        task_id=1,
        phase=0,
        nodes={
            0: Node(
                task_id=1,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=3,
                mapped_resource=0,
            )
        },
    )
    task_by_id, temporary_state, auxiliary_state, schedule = _build_schedule_inputs([high_task, low_task])

    generate_static_hard_schedule(task_by_id, temporary_state, auxiliary_state, schedule, start_time=0)

    high_entry = schedule.get_node_entry(0, 1, 0)
    low_entry = schedule.get_node_entry(1, 1, 0)

    assert [(it.start, it.end) for it in high_entry.cpu_intervals] == [(1, 2)]
    assert [(it.start, it.end) for it in low_entry.cpu_intervals] == [(0, 1), (2, 4)]
    assert auxiliary_state.cancelled_event_sequences == set()


def test_generate_static_hard_schedule_fpga_rec_mutual_exclusion() -> None:
    """Verify two FPGA nodes on different RPs are still serialized by the Rec port."""

    high_task = _build_task(
        task_id=0,
        phase=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.FPGA,
                execution_time=2,
                reconfiguration_time=2,
                mapped_resource=10,
            )
        },
    )
    low_task = _build_task(
        task_id=1,
        phase=0,
        nodes={
            0: Node(
                task_id=1,
                node_id=0,
                node_type=NodeType.FPGA,
                execution_time=1,
                reconfiguration_time=1,
                mapped_resource=11,
            )
        },
    )
    task_by_id, temporary_state, auxiliary_state, schedule = _build_schedule_inputs([high_task, low_task])

    generate_static_hard_schedule(task_by_id, temporary_state, auxiliary_state, schedule, start_time=0)

    high_interval = schedule.get_node_entry(0, 1, 0).fpga_interval
    low_interval = schedule.get_node_entry(1, 1, 0).fpga_interval

    assert high_interval is not None
    assert low_interval is not None
    assert (high_interval.config_start, high_interval.config_end, high_interval.execution_end) == (0, 2, 4)
    assert (low_interval.config_start, low_interval.config_end, low_interval.execution_end) == (2, 3, 4)
    assert temporary_state.resource_execution == {10: None, 11: None}
    assert temporary_state.rec_execution is None


def test_generate_static_hard_schedule_same_rp_is_non_preemptive() -> None:
    """Verify FPGA nodes on the same RP execute one after another without preemption."""

    high_task = _build_task(
        task_id=0,
        phase=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.FPGA,
                execution_time=2,
                reconfiguration_time=1,
                mapped_resource=10,
            )
        },
    )
    low_task = _build_task(
        task_id=1,
        phase=0,
        nodes={
            0: Node(
                task_id=1,
                node_id=0,
                node_type=NodeType.FPGA,
                execution_time=1,
                reconfiguration_time=1,
                mapped_resource=10,
            )
        },
    )
    task_by_id, temporary_state, auxiliary_state, schedule = _build_schedule_inputs([high_task, low_task])

    generate_static_hard_schedule(task_by_id, temporary_state, auxiliary_state, schedule, start_time=0)

    high_interval = schedule.get_node_entry(0, 1, 0).fpga_interval
    low_interval = schedule.get_node_entry(1, 1, 0).fpga_interval

    assert high_interval is not None
    assert low_interval is not None
    assert (high_interval.config_start, high_interval.config_end, high_interval.execution_end) == (0, 1, 3)
    assert (low_interval.config_start, low_interval.config_end, low_interval.execution_end) == (3, 4, 5)


def test_collect_visualization_intervals_splits_cpu_and_fpga_blocks() -> None:
    """Verify visualization interval collection splits CPU and FPGA schedule blocks correctly."""

    platform = _build_platform()
    task = _build_task(
        task_id=0,
        phase=10,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=3,
                mapped_resource=0,
            ),
            1: Node(
                task_id=0,
                node_id=1,
                node_type=NodeType.FPGA,
                execution_time=2,
                reconfiguration_time=1,
                mapped_resource=10,
            ),
        },
    )
    schedule = HardSchedule(
        jobs={
            (0, 1): HardJobSchedule(
                job=Job.from_task(task=task, job_id=1, release_time=10, path_slack_template={}),
                node_schedules={
                    0: HardNodeScheduleEntry(
                        node_id=0,
                        cpu_intervals=[
                            CPUExecutionInterval(start=10, end=11),
                            CPUExecutionInterval(start=12, end=14),
                        ],
                    ),
                    1: HardNodeScheduleEntry(
                        node_id=1,
                        fpga_interval=FPGAExecutionInterval(
                            config_start=14,
                            config_end=15,
                            execution_end=17,
                        ),
                    ),
                },
            )
        }
    )

    intervals = schedule._collect_visualization_intervals({0: task}, platform)

    assert [(item.kind, item.resource_id, item.start, item.end) for item in intervals] == [
        ("cpu_execution", 0, 10, 11),
        ("cpu_execution", 0, 12, 14),
        ("fpga_configuration", 10, 14, 15),
        ("rec_configuration", 999, 14, 15),
        ("fpga_execution", 10, 15, 17),
    ]


def test_hard_schedule_visualize_writes_resource_timeline_png(tmp_path: Path) -> None:
    """Verify schedule visualization writes a non-empty PNG file."""

    platform = _build_platform()
    cpu_task = _build_task(
        task_id=0,
        phase=10,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=2,
                mapped_resource=0,
            )
        },
    )
    fpga_task = _build_task(
        task_id=1,
        phase=12,
        nodes={
            0: Node(
                task_id=1,
                node_id=0,
                node_type=NodeType.FPGA,
                execution_time=2,
                reconfiguration_time=1,
                mapped_resource=10,
            )
        },
    )
    task_by_id, temporary_state, auxiliary_state, schedule = _build_schedule_inputs([cpu_task, fpga_task])
    generate_static_hard_schedule(task_by_id, temporary_state, auxiliary_state, schedule, start_time=0)

    output_path = tmp_path / "schedule.png"
    schedule.visualize(tasks=[cpu_task, fpga_task], platform=platform, output_path=output_path)

    assert output_path.exists()
    assert output_path.stat().st_size > 0


def test_validate_static_hard_schedule_allows_remaining_cpu_intervals_shorter_than_full_execution() -> None:
    """Verify remaining-mode validation accepts partially consumed hard CPU nodes."""

    task = _build_task(
        task_id=0,
        phase=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=6,
                mapped_resource=0,
            )
        },
    )
    schedule = HardSchedule(
        jobs={
            (0, 1): HardJobSchedule(
                job=Job.from_task(task=task, job_id=1, release_time=0, path_slack_template={}),
                node_schedules={
                    0: HardNodeScheduleEntry(
                        node_id=0,
                        cpu_intervals=[CPUExecutionInterval(start=112, end=117)],
                    )
                },
            )
        }
    )

    _validate_static_hard_schedule(
        tasks={0: task},
        schedule=schedule,
        validation_mode="remaining",
    )
