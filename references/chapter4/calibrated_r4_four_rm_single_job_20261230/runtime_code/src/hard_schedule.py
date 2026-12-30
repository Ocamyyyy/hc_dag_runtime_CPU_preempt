"""Build static hard schedules from explicit temporary planning variables.

This module models the paper's temporary static-planning variables from the
``运行时状态初始化`` subsection and the accompanying generic static hard
schedule generation algorithm. The public entry point
``generate_static_hard_schedule(...)`` consumes already constructed temporary
inputs and updates a ``HardSchedule`` in place.
"""

from __future__ import annotations

import heapq
from dataclasses import dataclass, field
from enum import Enum
from pathlib import Path
from typing import TYPE_CHECKING, Callable

from src.model import Job, NodeId, NodeType, ResourceId, Task, TaskId

if TYPE_CHECKING:
    from src.platform import Platform


@dataclass(slots=True)
class _SchedulePlotInterval:
    """Store one temporary visualization interval on one resource timeline."""

    resource_id: ResourceId
    resource_label: str
    start: int
    end: int
    task_id: TaskId
    job_id: int
    node_id: NodeId
    kind: str


@dataclass(slots=True)
class CPUExecutionInterval:
    """Store one half-open CPU execution interval ``[start, end)``."""

    start: int
    end: int

    def __post_init__(self) -> None:
        """Validate interval ordering."""

        if self.start > self.end:
            raise ValueError("CPU execution interval requires start <= end.")


@dataclass(slots=True)
class FPGAExecutionInterval:
    """Store one FPGA occupancy interval ``[config_start, config_end, execution_end)``."""

    config_start: int
    config_end: int
    execution_end: int

    def __post_init__(self) -> None:
        """Validate configuration and execution ordering."""

        if not self.config_start <= self.config_end <= self.execution_end:
            raise ValueError(
                "FPGA execution interval requires config_start <= config_end <= execution_end."
            )


@dataclass(slots=True)
class HardNodeScheduleEntry:
    """Store the generated static schedule of one hard node instance."""

    node_id: NodeId
    cpu_intervals: list[CPUExecutionInterval] = field(default_factory=list)
    fpga_interval: FPGAExecutionInterval | None = None
    npu_interval: CPUExecutionInterval | None = None


@dataclass(slots=True)
class HardJobSchedule:
    """Store the static schedule of one hard job and all node instances."""

    job: Job
    node_schedules: dict[NodeId, HardNodeScheduleEntry]


@dataclass(slots=True)
class HardSchedule:
    """Store all generated hard-job schedules keyed by ``(task_id, job_id)``."""

    jobs: dict[tuple[TaskId, int], HardJobSchedule] = field(default_factory=dict)

    def add_job(self, job_schedule: HardJobSchedule) -> None:
        """Insert one hard job schedule into the table."""

        self.jobs[(job_schedule.job.task_id, job_schedule.job.job_id)] = job_schedule

    def get_job(self, task_id: TaskId, job_id: int) -> HardJobSchedule:
        """Return one hard job schedule by its composite key."""

        return self.jobs[(task_id, job_id)]

    def get_node_entry(self, task_id: TaskId, job_id: int, node_id: NodeId) -> HardNodeScheduleEntry:
        """Return one scheduled hard node entry."""

        return self.get_job(task_id, job_id).node_schedules[node_id]

    def _collect_visualization_intervals(
        self,
        task_by_id: dict[TaskId, Task],
        platform: Platform,
    ) -> list[_SchedulePlotInterval]:
        """Collect resource-timeline intervals for plotting."""

        intervals: list[_SchedulePlotInterval] = []
        resource_labels = {
            **{resource_id: f"CPU {resource_id}" for resource_id in sorted(platform.cpu_ids())},
            **{resource_id: f"RP {resource_id}" for resource_id in sorted(platform.rp_ids())},
            **{resource_id: f"NPU {resource_id}" for resource_id in sorted(platform.npu_ids())},
            platform.rec.resource_id: f"Rec {platform.rec.resource_id}",
        }

        for (task_id, job_id), job_schedule in sorted(self.jobs.items()):
            try:
                task = task_by_id[task_id]
            except KeyError as exc:
                raise ValueError(f"Missing task metadata for scheduled task {task_id}.") from exc

            for node_id, node_entry in sorted(job_schedule.node_schedules.items()):
                if node_id not in task.nodes:
                    raise ValueError(f"Scheduled node {task_id}:{node_id} is missing from task metadata.")
                node = task.nodes[node_id]
                mapped_resource = _require_mapped_resource(task, node_id)

                if node.is_cpu():
                    if mapped_resource not in platform.cpus:
                        raise ValueError(f"CPU node {task_id}:{node_id} must be plotted on a CPU resource.")
                    for interval in node_entry.cpu_intervals:
                        if interval.start > interval.end:
                            raise ValueError("CPU visualization interval requires start <= end.")
                        intervals.append(
                            _SchedulePlotInterval(
                                resource_id=mapped_resource,
                                resource_label=resource_labels[mapped_resource],
                                start=interval.start,
                                end=interval.end,
                                task_id=task_id,
                                job_id=job_id,
                                node_id=node_id,
                                kind="cpu_execution",
                            )
                        )
                    continue

                if node.node_type is NodeType.NPU:
                    interval = node_entry.npu_interval
                    if mapped_resource not in platform.npus or interval is None:
                        raise ValueError("NPU plot requires a dedicated resource and interval")
                    intervals.append(_SchedulePlotInterval(mapped_resource, resource_labels[mapped_resource],
                        interval.start, interval.end, task_id, job_id, node_id, "npu_execution"))
                    continue
                if mapped_resource not in platform.rps:
                    raise ValueError(f"FPGA node {task_id}:{node_id} must be plotted on an RP resource.")
                if node_entry.fpga_interval is None:
                    raise ValueError(f"FPGA node {task_id}:{node_id} is missing fpga_interval.")

                fpga_interval = node_entry.fpga_interval
                if fpga_interval.config_start > fpga_interval.config_end:
                    raise ValueError("FPGA configuration interval requires start <= end.")
                if fpga_interval.config_end > fpga_interval.execution_end:
                    raise ValueError("FPGA execution interval requires config_end <= execution_end.")

                if fpga_interval.config_start < fpga_interval.config_end:
                    intervals.append(
                        _SchedulePlotInterval(
                            resource_id=mapped_resource,
                            resource_label=resource_labels[mapped_resource],
                            start=fpga_interval.config_start,
                            end=fpga_interval.config_end,
                            task_id=task_id,
                            job_id=job_id,
                            node_id=node_id,
                            kind="fpga_configuration",
                        )
                    )
                    intervals.append(
                        _SchedulePlotInterval(
                            resource_id=platform.rec.resource_id,
                            resource_label=resource_labels[platform.rec.resource_id],
                            start=fpga_interval.config_start,
                            end=fpga_interval.config_end,
                            task_id=task_id,
                            job_id=job_id,
                            node_id=node_id,
                            kind="rec_configuration",
                        )
                    )

                if fpga_interval.config_end < fpga_interval.execution_end:
                    intervals.append(
                        _SchedulePlotInterval(
                            resource_id=mapped_resource,
                            resource_label=resource_labels[mapped_resource],
                            start=fpga_interval.config_end,
                            end=fpga_interval.execution_end,
                            task_id=task_id,
                            job_id=job_id,
                            node_id=node_id,
                            kind="fpga_execution",
                        )
                    )

        return intervals

    def visualize(
        self,
        tasks: dict[TaskId, Task] | list[Task],
        platform: Platform,
        output_path: str | Path,
        show: bool = False,
    ) -> None:
        """Visualize the hard schedule on per-resource timelines."""

        import matplotlib.pyplot as plt
        from matplotlib.patches import Patch, Rectangle

        task_by_id = tasks if isinstance(tasks, dict) else {task.task_id: task for task in tasks}
        intervals = self._collect_visualization_intervals(task_by_id=task_by_id, platform=platform)
        if not intervals:
            raise ValueError("No scheduled intervals are available for visualization.")

        minimum_start_time = min(interval.start for interval in intervals)
        maximum_end_time = max(interval.end for interval in intervals)
        time_span = maximum_end_time - minimum_start_time
        padding = max(1.0, time_span * 0.03)

        output_path = Path(output_path)
        output_path.parent.mkdir(parents=True, exist_ok=True)

        resource_order: list[tuple[ResourceId, str]] = [
            *[(resource_id, f"CPU {resource_id}") for resource_id in sorted(platform.cpu_ids())],
            *[(resource_id, f"RP {resource_id}") for resource_id in sorted(platform.rp_ids())],
            *[(resource_id, f"NPU {resource_id}") for resource_id in sorted(platform.npu_ids())],
            (platform.rec.resource_id, f"Rec {platform.rec.resource_id}"),
        ]
        y_positions = {
            resource_id: len(resource_order) - index - 1
            for index, (resource_id, _) in enumerate(resource_order)
        }

        unique_task_ids = sorted({interval.task_id for interval in intervals})
        cmap = plt.get_cmap("tab20")
        task_colors = {
            task_id: cmap(index % cmap.N)
            for index, task_id in enumerate(unique_task_ids)
        }

        figure_height = max(3.5, len(resource_order) * 1.1)
        figure, axis = plt.subplots(figsize=(14, figure_height))
        bar_height = 0.7

        def _label_text(interval: _SchedulePlotInterval) -> str:
            if interval.kind == "fpga_configuration":
                return f"CFG T{interval.task_id}:N{interval.node_id}"
            return f"T{interval.task_id}:N{interval.node_id}"

        def _draw_label(interval: _SchedulePlotInterval, y_center: float) -> None:
            if interval.end <= interval.start:
                return
            x_center = (interval.start + interval.end) / 2
            label = _label_text(interval)
            width = interval.end - interval.start
            if width >= 2:
                axis.text(x_center, y_center, label, ha="center", va="center", fontsize=8)
            else:
                axis.text(interval.start, y_center + 0.48, label, ha="left", va="bottom", fontsize=7)

        for interval in intervals:
            if interval.start > interval.end:
                raise ValueError("Visualization interval requires start <= end.")
            if interval.end == interval.start:
                continue

            y_center = y_positions[interval.resource_id]
            y_bottom = y_center - bar_height / 2
            color = task_colors[interval.task_id]
            hatch = "///" if interval.kind in {"fpga_configuration", "rec_configuration"} else None

            axis.add_patch(
                Rectangle(
                    (interval.start, y_bottom),
                    interval.end - interval.start,
                    bar_height,
                    facecolor=color,
                    edgecolor="black",
                    hatch=hatch,
                    linewidth=1.0,
                )
            )
            _draw_label(interval, y_center)

        axis.set_xlim(minimum_start_time - padding, maximum_end_time + padding)
        axis.set_ylim(-1, len(resource_order))
        axis.set_yticks([y_positions[resource_id] for resource_id, _ in resource_order])
        axis.set_yticklabels([label for _, label in resource_order])
        axis.set_xlabel("Time")
        axis.set_title(
            "Initial Static Hard Schedule\n"
            f"job_count={len(self.jobs)} | resource_count={len(resource_order)} | "
            f"time_range=[{minimum_start_time}, {maximum_end_time}]"
        )
        axis.grid(axis="x", linestyle="--", alpha=0.4)
        axis.legend(
            handles=[
                Patch(facecolor="lightgray", edgecolor="black", label="Execution"),
                Patch(facecolor="lightgray", edgecolor="black", hatch="///", label="Configuration"),
            ],
            loc="upper right",
        )
        figure.tight_layout()
        figure.savefig(output_path, dpi=150, bbox_inches="tight")
        if show:
            plt.show()
        plt.close(figure)


class HardScheduleEventKind(Enum):
    """Enumerate temporary planning events used by static hard scheduling."""

    JOB_ARRIVAL = "job_arrival"
    NODE_FINISH = "node_finish"
    REC_AVAILABLE = "rec_available"
    SOFT_BATCH_FINISH = "soft_batch_finish"


@dataclass(slots=True, frozen=True)
class HardNodeRef:
    """Store the unified reference of one hard node instance."""

    task_id: TaskId
    job_id: int
    node_id: NodeId


@dataclass(slots=True, frozen=True)
class TemporarySoftBatchRef:
    """Store one lightweight temporary reference to an active soft FPGA batch."""

    batch_id: int
    target_rp_id: ResourceId


@dataclass(order=True, slots=True)  # 事件比较时，先比 time，时间更小的更靠前；如果时间相同，再比 sequence
class HardScheduleEvent:
    """Store one sortable temporary planning event."""

    time: int
    sequence: int
    kind: HardScheduleEventKind = field(compare=False)
    node: HardNodeRef | TemporarySoftBatchRef | None = field(default=None, compare=False)
    task_id: TaskId | None = field(default=None, compare=False)
    job_id: int | None = field(default=None, compare=False)
    batch_id: int | None = field(default=None, compare=False)
    resource_id: ResourceId | None = field(default=None, compare=False)


@dataclass(slots=True)
class TemporaryHardReadyNode:
    """Store one temporary hard ready node in ``\\widehat Q^H(u_q)``.

    CPU ready entries use ``remaining_time`` to represent
    ``\\widehat{\\zeta}(J_{i,l}^{H,h})``. FPGA ready entries keep
    ``remaining_time=None``.
    """

    node: HardNodeRef
    remaining_time: int | None = None


@dataclass(slots=True)
class TemporaryRunningHardCPUNode:
    """Store one currently running hard CPU node segment."""

    node: HardNodeRef
    dispatch_start_time: int
    remaining_at_dispatch: int
    finish_event_sequence: int


TemporaryHardResourceExecution = (
    TemporaryRunningHardCPUNode
    | HardNodeRef
    | TemporarySoftBatchRef
    | None
)


@dataclass(slots=True)
class StaticHardScheduleTemporaryState:
    """Store the paper's four temporary planning variables.

    Field correspondence:
    - ``event_table`` <-> ``\\widehat{\\mathscr T}``
    - ``ready_queues`` <-> ``\\widehat Q^H(u_q)``
    - ``resource_execution`` <-> ``\\widehat{exe}(u_q)``
    - ``rec_execution`` <-> ``\\widehat{exe}(Rec)``

    These variables are only used during static hard schedule generation and do
    not belong to ``RuntimeState``. ``resource_execution`` still models the
    paper's ``\\widehat{exe}(u_q)``, while allowing different concrete payloads
    for CPU and FPGA resources in the implementation.
    """

    event_table: list[HardScheduleEvent]
    ready_queues: dict[ResourceId, list[TemporaryHardReadyNode]]
    resource_execution: dict[ResourceId, TemporaryHardResourceExecution]
    rec_execution: HardNodeRef | TemporarySoftBatchRef | None


@dataclass(slots=True)
class StaticHardScheduleAuxiliaryState:
    """Store implementation-only helper state for static hard planning."""

    current_time: int
    remaining_pred_count: dict[tuple[TaskId, int], dict[NodeId, int]]
    cancelled_event_sequences: set[int] = field(default_factory=set)
    next_event_sequence: int = 0


@dataclass(slots=True, frozen=True)
class HardScheduleObservation:
    """Borrowed read-only views at a canonical post-dispatch boundary.

    The callback is invoked after all same-time events are handled, CPU
    dispatch/preemption is complete, and at most one FPGA node is submitted.
    Observers must not mutate the referenced scheduler objects.
    """

    current_time: int
    processed_events: tuple[HardScheduleEvent, ...]
    temporary_state: StaticHardScheduleTemporaryState
    auxiliary_state: StaticHardScheduleAuxiliaryState
    schedule: HardSchedule


HardScheduleObserver = Callable[[HardScheduleObservation], None]


def generate_static_hard_schedule(
    tasks: dict[TaskId, Task],
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    schedule: HardSchedule,
    start_time: int,
    validation_mode: str = "full",
    observer: HardScheduleObserver | None = None,
    max_event_boundaries: int | None = None,
) -> HardSchedule:
    """Generate or update a static hard schedule from prepared temporary inputs.

    This public function corresponds to the paper's generic static hard
    schedule generation algorithm. It does not:
    - create the first hard jobs,
    - extract state from ``RuntimeState``,
    - decide which nodes or intervals are already fixed,
    - construct reschedule inputs.

    It only consumes already prepared temporary variables
    ``\\widehat{\\mathscr T}``, ``\\widehat Q^H(u_q)``, ``\\widehat{exe}(u_q)``,
    and ``\\widehat{exe}(Rec)``, then continues generating or updating the
    static hard schedule table.
    """
    # 已检查（除_validate_static_hard_schedule函数）

    for task in tasks.values():
        if not task.is_hard():
            raise ValueError("generate_static_hard_schedule only accepts hard tasks.")

    if max_event_boundaries is not None and max_event_boundaries < 0:
        raise ValueError("max_event_boundaries must be non-negative or None.")
    auxiliary_state.current_time = start_time
    heapq.heapify(temporary_state.event_table)
    processed_boundaries = 0

    while temporary_state.event_table and (
        max_event_boundaries is None or processed_boundaries < max_event_boundaries
    ):
        # 每次先取“下一个未被取消的最早事件时刻”，再一次性弹出该时刻全部有效事件
        current_time = _pop_next_valid_event_time(
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
        )
        if current_time is None:
            break

        auxiliary_state.current_time = current_time
        events = _pop_all_events_at_time(
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
            current_time=current_time,
        )
        # 事件处理
        for event in events:
            if event.kind is HardScheduleEventKind.JOB_ARRIVAL:     # JOB_ARRIVAL 把 source 节点放入对应 ready queue
                _handle_job_arrival(
                    event=event,
                    tasks=tasks,
                    temporary_state=temporary_state,
                )
            elif event.kind is HardScheduleEventKind.NODE_FINISH:   # NODE_FINISH 释放 CPU/RP 占用并递减后继前驱计数
                _handle_node_finish(
                    event=event,
                    tasks=tasks,
                    temporary_state=temporary_state,
                    auxiliary_state=auxiliary_state,
                )
            elif event.kind is HardScheduleEventKind.REC_AVAILABLE: # REC_AVAILABLE 释放 rec_execution
                if event.node is not None and temporary_state.rec_execution == event.node:
                    temporary_state.rec_execution = None
                elif event.batch_id is not None and event.resource_id is not None:
                    expected_batch_ref = TemporarySoftBatchRef(
                        batch_id=event.batch_id,
                        target_rp_id=event.resource_id,
                    )
                    if temporary_state.rec_execution == expected_batch_ref:
                        temporary_state.rec_execution = None
            elif event.kind is HardScheduleEventKind.SOFT_BATCH_FINISH:
                if event.batch_id is None or event.resource_id is None:
                    raise ValueError("SOFT_BATCH_FINISH event must carry batch_id and resource_id.")
                expected_batch_ref = TemporarySoftBatchRef(
                    batch_id=event.batch_id,
                    target_rp_id=event.resource_id,
                )
                actual = temporary_state.resource_execution.get(event.resource_id)
                if actual != expected_batch_ref:
                    raise ValueError(
                        "SOFT_BATCH_FINISH event does not match the current RP execution state: "
                        f"expected={expected_batch_ref}, actual={actual}."
                    )
                temporary_state.resource_execution[event.resource_id] = None
            else:
                raise ValueError(f"Unsupported hard schedule event kind: {event.kind}.")
        # 调用 _dispatch_hard_cpu_nodes() 做 CPU 固定优先级分派；如果发现更高优先级 ready CPU 节点，会截断旧区间、取消旧完成事件、计算剩余时间并回队。
        _dispatch_hard_cpu_nodes(
            tasks=tasks,
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
            schedule=schedule,
        )
        # 在当前时刻，如果 Rec 空闲，就从所有“当前可提交的 FPGA ready 节点”里选出固定优先级最高的那一个，提交到它映射的 RP 上运行，并同时预约两个未来事件
        _dispatch_hard_npu_nodes(tasks, temporary_state, auxiliary_state, schedule)
        _submit_one_hard_fpga_node(
            tasks=tasks,
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
            schedule=schedule,
        )

        processed_boundaries += 1
        if observer is not None:
            observer(
                HardScheduleObservation(
                    current_time=current_time,
                    processed_events=tuple(events),
                    temporary_state=temporary_state,
                    auxiliary_state=auxiliary_state,
                    schedule=schedule,
                )
            )

    # Budgeted runs intentionally preserve the event heap for a later call.
    # Complete/default runs retain the original validation behavior.
    if not temporary_state.event_table:
        _validate_static_hard_schedule(tasks=tasks, schedule=schedule, validation_mode=validation_mode)
    return schedule


def _push_event(
    *,
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    time: int,
    kind: HardScheduleEventKind,
    node: HardNodeRef | TemporarySoftBatchRef | None = None,
    task_id: TaskId | None = None,
    job_id: int | None = None,
    batch_id: int | None = None,
    resource_id: ResourceId | None = None,
) -> int:
    """Push one temporary planning event and return its sequence id."""
    # 已检查

    sequence = auxiliary_state.next_event_sequence
    auxiliary_state.next_event_sequence += 1
    # 会把新事件放进堆里，并自动维护“最小元素在堆顶”
    heapq.heappush(
        temporary_state.event_table,
        HardScheduleEvent(
            time=time,
            sequence=sequence,
            kind=kind,
            node=node,
            task_id=task_id,
            job_id=job_id,
            batch_id=batch_id,
            resource_id=resource_id,
        ),
    )
    return sequence


def _pop_next_valid_event_time(
    *,
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
) -> int | None:
    """Return the next valid event time while skipping cancelled events."""
    # 已检查

    while temporary_state.event_table:
        event = temporary_state.event_table[0]
        if event.sequence in auxiliary_state.cancelled_event_sequences:
            heapq.heappop(temporary_state.event_table)
            auxiliary_state.cancelled_event_sequences.remove(event.sequence)
            continue
        return event.time
    return None


def _pop_all_events_at_time(
    *,
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    current_time: int,
) -> list[HardScheduleEvent]:
    """Pop all valid events that happen at ``current_time``."""
    # 已检查

    popped_events: list[HardScheduleEvent] = []
    while temporary_state.event_table and temporary_state.event_table[0].time == current_time:
        event = heapq.heappop(temporary_state.event_table)
        if event.sequence in auxiliary_state.cancelled_event_sequences:
            auxiliary_state.cancelled_event_sequences.remove(event.sequence)
            continue
        popped_events.append(event)
    return popped_events


def _handle_job_arrival(
    *,
    event: HardScheduleEvent,
    tasks: dict[TaskId, Task],
    temporary_state: StaticHardScheduleTemporaryState,
) -> None:
    """Release all source nodes of one arrived hard job into ready queues."""
    # 已检查

    if event.task_id is None or event.job_id is None:
        raise ValueError("JOB_ARRIVAL event must carry task_id and job_id.")
    task = tasks[event.task_id]
    for node_id in sorted(task.source_node_ids()):
        _enqueue_ready_node(
            task=task,
            node_ref=HardNodeRef(task_id=task.task_id, job_id=event.job_id, node_id=node_id),
            temporary_state=temporary_state,
        )


def _handle_node_finish(
    *,
    event: HardScheduleEvent,
    tasks: dict[TaskId, Task],
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
) -> None:
    """Complete one hard node and release newly ready successors."""
    # 已检查

    if event.node is None:
        raise ValueError("NODE_FINISH event must carry a node reference.")

    node_ref = event.node
    task = tasks[node_ref.task_id]
    node = task.nodes[node_ref.node_id]
    mapped_resource = _require_mapped_resource(task, node_ref.node_id)

    # 释放CPU/RP资源
    running = temporary_state.resource_execution.get(mapped_resource)
    if node.node_type is NodeType.CPU:
        if not isinstance(running, TemporaryRunningHardCPUNode):
            raise ValueError("CPU NODE_FINISH event must match a running TemporaryRunningHardCPUNode.")
        if running.node != node_ref:
            raise ValueError("CPU NODE_FINISH event does not match the current running CPU node.")
        temporary_state.resource_execution[mapped_resource] = None
        has_pending_same_node = any(
            entry.node == node_ref
            for entry in temporary_state.ready_queues.get(mapped_resource, [])
        )   
        # renew 场景里，同一个 hard CPU node 可能在 replan_time 有一段 fixed running interval，同时 future 被删掉的区间又作为 remaining workload 回到了 ready queue，这时“fixed interval 结束”并不等于“节点真正完成”
        if has_pending_same_node:
            return
    else:
        if running != node_ref:
            raise ValueError("FPGA NODE_FINISH event does not match the current RP execution state.")
        temporary_state.resource_execution[mapped_resource] = None
    if temporary_state.rec_execution == node_ref:
        temporary_state.rec_execution = None
    # 递减后继前驱计数，把 ready 节点放入对应 ready queue
    job_pred_counts = auxiliary_state.remaining_pred_count[(node_ref.task_id, node_ref.job_id)]
    for successor_id in sorted(task.successor_ids(node_ref.node_id)):
        job_pred_counts[successor_id] -= 1
        if job_pred_counts[successor_id] == 0:
            successor_ref = HardNodeRef(
                task_id=node_ref.task_id,
                job_id=node_ref.job_id,
                node_id=successor_id,
            )
            successor_resource = _require_mapped_resource(task, successor_id)
            if any(
                entry.node == successor_ref
                for entry in temporary_state.ready_queues.get(successor_resource, [])
            ):
                raise ValueError(
                    "Detected duplicate hard ready enqueue while releasing successors: "
                    f"node={successor_ref}, resource_id={successor_resource}."
                )
            _enqueue_ready_node(
                task=task,
                node_ref=successor_ref,
                temporary_state=temporary_state,
            )


def _enqueue_ready_node(
    *,
    task: Task,
    node_ref: HardNodeRef,
    temporary_state: StaticHardScheduleTemporaryState,
    remaining_time_override: int | None = None,
) -> None:
    """Append one hard node instance to its mapped ready queue."""
    # 已检查

    mapped_resource = _require_mapped_resource(task, node_ref.node_id)
    node = task.nodes[node_ref.node_id]
    ready_queue = temporary_state.ready_queues.setdefault(mapped_resource, [])
    if any(entry.node == node_ref for entry in ready_queue):
        raise ValueError(
            "Detected duplicate hard ready enqueue on mapped resource queue: "
            f"node={node_ref}, resource_id={mapped_resource}."
        )
    temporary_state.ready_queues.setdefault(mapped_resource, []).append(
        TemporaryHardReadyNode(
            node=node_ref,
            remaining_time=(
                remaining_time_override
                if node.node_type is NodeType.CPU
                else None
            ) if remaining_time_override is not None else (
                node.execution_time if node.node_type is NodeType.CPU else None
            ),
        )
    )


def _dispatch_hard_cpu_nodes(
    *,
    tasks: dict[TaskId, Task],
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    schedule: HardSchedule,
) -> None:
    """Dispatch hard CPU nodes with fixed priority and support preemption."""
    # 已检查

    for resource_id, ready_queue in temporary_state.ready_queues.items():
        if not ready_queue:
            continue

        cpu_candidates = [
            entry
            for entry in ready_queue
            if tasks[entry.node.task_id].nodes[entry.node.node_id].node_type is NodeType.CPU
        ]
        if not cpu_candidates:
            continue

        best_ready = min(cpu_candidates, key=lambda entry: _ready_node_sort_key(entry.node))    # 选出最高优先级 ready CPU 节点 best_ready
        running = temporary_state.resource_execution.get(resource_id)
        if isinstance(running, HardNodeRef):    # 这说明一个本应由 CPU 分派的资源位上，竟然写进了 FPGA 风格状态
            raise ValueError(f"CPU resource {resource_id} unexpectedly stores an FPGA-style HardNodeRef state.")
        if running is not None:
            # 如果 best_ready 的排序 key 严格小于 running.node 的 key，就说明有更高优先级节点 ready 了，要触发抢占
            if _ready_node_sort_key(best_ready.node) < _ready_node_sort_key(running.node):
                _preempt_cpu_node(
                    tasks=tasks,
                    cpu_id=resource_id,
                    temporary_state=temporary_state,
                    auxiliary_state=auxiliary_state,
                    schedule=schedule,
                )
            else:
                continue

        if temporary_state.resource_execution.get(resource_id) is not None:
            continue
        # 正式启动一个 CPU 节点
        selected = min(cpu_candidates, key=lambda entry: _ready_node_sort_key(entry.node))
        ready_queue.remove(selected)
        _start_cpu_node(
            ready_entry=selected,
            cpu_id=resource_id,
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
            schedule=schedule,
        )


def _preempt_cpu_node(
    *,
    tasks: dict[TaskId, Task],
    cpu_id: ResourceId,
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    schedule: HardSchedule,
) -> None:
    """Preempt one running hard CPU node and push it back into the ready queue."""
    # 已检查

    running_node = temporary_state.resource_execution.get(cpu_id)
    if running_node is None:
        return
    if not isinstance(running_node, TemporaryRunningHardCPUNode):
        raise ValueError(f"CPU resource {cpu_id} must store TemporaryRunningHardCPUNode while dispatching.")

    task = tasks[running_node.node.task_id]
    if task.nodes[running_node.node.node_id].node_type is not NodeType.CPU:
        raise ValueError("CPU preemption encountered a non-CPU mapped node.")

    # 计算这段已经执行了多久，计算现在还剩多少
    executed_time = auxiliary_state.current_time - running_node.dispatch_start_time
    remaining_time = running_node.remaining_at_dispatch - executed_time
    if remaining_time < 0:
        raise ValueError("CPU preemption computed a negative remaining execution time.")

    auxiliary_state.cancelled_event_sequences.add(running_node.finish_event_sequence)   # 取消旧的完成事件

    node_entry = schedule.get_node_entry(
        running_node.node.task_id,
        running_node.node.job_id,
        running_node.node.node_id,
    )
    if not node_entry.cpu_intervals:
        raise ValueError("Preempted CPU node is missing a recorded CPU interval.")
    node_entry.cpu_intervals[-1].end = auxiliary_state.current_time # 截断调度表里的最后一个 CPU 区间

    if remaining_time > 0:  # 如果还有剩余时间，就重新入队
        temporary_state.ready_queues[cpu_id].append(
            TemporaryHardReadyNode(
                node=running_node.node,
                remaining_time=remaining_time,
            )
        )
    temporary_state.resource_execution[cpu_id] = None   # 把 CPU 资源标记为空闲


def _start_cpu_node(
    *,
    ready_entry: TemporaryHardReadyNode,
    cpu_id: ResourceId,
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    schedule: HardSchedule,
) -> None:
    """Start one hard CPU node and create its finish event."""

    if ready_entry.remaining_time is None:
        raise ValueError("CPU ready entry must carry remaining_time.")

    node_ref = ready_entry.node
    finish_time = auxiliary_state.current_time + ready_entry.remaining_time
    node_entry = schedule.get_node_entry(node_ref.task_id, node_ref.job_id, node_ref.node_id)
    node_entry.cpu_intervals.append(
        CPUExecutionInterval(
            start=auxiliary_state.current_time,
            end=finish_time,
        )
    )   # 在最终静态调度表里先追加一个 CPU 区间

    finish_sequence = _push_event(
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        time=finish_time,
        kind=HardScheduleEventKind.NODE_FINISH,
        node=node_ref,
    )   # 压入一个未来的 NODE_FINISH 事件
    temporary_state.resource_execution[cpu_id] = TemporaryRunningHardCPUNode(
        node=node_ref,
        dispatch_start_time=auxiliary_state.current_time,
        remaining_at_dispatch=ready_entry.remaining_time,
        finish_event_sequence=finish_sequence,
    )   # 标记CPU在执行的节点


def _submit_one_hard_fpga_node(
    *,
    tasks: dict[TaskId, Task],
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    schedule: HardSchedule,
) -> None:
    """Submit at most one hard FPGA node globally while Rec is available."""
    # 已检查

    if temporary_state.rec_execution is not None:
        return

    # 从所有资源的 ready queue 中收集“可提交的 FPGA 候选”
    submit_candidates: list[tuple[tuple[int, int, int], ResourceId, TemporaryHardReadyNode]] = []
    for resource_id, ready_queue in temporary_state.ready_queues.items():
        # 如果这个资源当前已经在运行某个节点，就跳过
        if temporary_state.resource_execution.get(resource_id) is not None:
            continue

        fpga_candidates = [
            entry
            for entry in ready_queue
            if tasks[entry.node.task_id].nodes[entry.node.node_id].node_type is NodeType.FPGA
        ]
        if not fpga_candidates:
            continue

        # 对每个空闲 RP，只保留它本地优先级最高的 FPGA ready 节点
        best_entry = min(fpga_candidates, key=lambda entry: _ready_node_sort_key(entry.node))
        submit_candidates.append((_ready_node_sort_key(best_entry.node), resource_id, best_entry))

    if not submit_candidates:
        return

    # 在所有 RP 的本地最优候选里，再选一个全局最优提交
    _, rp_id, selected_entry = min(submit_candidates, key=lambda item: (item[0], item[1]))
    temporary_state.ready_queues[rp_id].remove(selected_entry)  # 把选中的节点从 ready queue 移除

    node_ref = selected_entry.node
    task = tasks[node_ref.task_id]
    node = task.nodes[node_ref.node_id]
    config_start = auxiliary_state.current_time
    config_end = config_start + node.reconfiguration_time
    execution_end = config_start + node.occupancy_time()    # 计算它的 FPGA 区间时间

    node_entry = schedule.get_node_entry(node_ref.task_id, node_ref.job_id, node_ref.node_id)
    node_entry.fpga_interval = FPGAExecutionInterval(   # 把这个区间写入最终静态调度表
        config_start=config_start,
        config_end=config_end,
        execution_end=execution_end,
    )
    # 更新临时运行状态，压入两个未来事件
    temporary_state.resource_execution[rp_id] = node_ref
    temporary_state.rec_execution = node_ref
    _push_event(
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        time=config_end,
        kind=HardScheduleEventKind.REC_AVAILABLE,
        node=node_ref,
    )
    _push_event(
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        time=execution_end,
        kind=HardScheduleEventKind.NODE_FINISH,
        node=node_ref,
    )


def _dispatch_hard_npu_nodes(tasks, temporary_state, auxiliary_state, schedule):
    """Dispatch non-preemptive dedicated nodes after same-time readiness updates."""
    for resource_id, queue in sorted(temporary_state.ready_queues.items()):
        if temporary_state.resource_execution.get(resource_id) is not None:
            continue
        candidates = [entry for entry in queue
                      if tasks[entry.node.task_id].nodes[entry.node.node_id].node_type is NodeType.NPU]
        if not candidates:
            continue
        ready = min(candidates, key=lambda entry: _ready_node_sort_key(entry.node))
        node = tasks[ready.node.task_id].nodes[ready.node.node_id]
        if node.execution_time <= 0 or node.reconfiguration_time or node.bitstream is not None:
            raise ValueError("NPU requires positive occupancy, zero reconfiguration and no bitstream")
        queue.remove(ready)
        start = auxiliary_state.current_time
        schedule.get_node_entry(ready.node.task_id, ready.node.job_id, ready.node.node_id).npu_interval = CPUExecutionInterval(start, start + node.execution_time)
        temporary_state.resource_execution[resource_id] = ready.node
        _push_event(temporary_state=temporary_state, auxiliary_state=auxiliary_state,
                    time=start + node.execution_time, kind=HardScheduleEventKind.NODE_FINISH,
                    node=ready.node, resource_id=resource_id)


def _ready_node_sort_key(node_ref: HardNodeRef) -> tuple[int, int, int]:
    """Return the fixed-priority ordering key of one hard ready node."""
    # 表示优先级从高到低依次比较，task_id 更小的 task 优先级更高，同一 task 中 job_id 更小的先，同一 job 中 node_id 更小的先

    return (node_ref.task_id, node_ref.job_id, node_ref.node_id)


def _require_mapped_resource(task: Task, node_id: NodeId) -> ResourceId:
    """Return one hard node mapped resource or raise if missing."""
    # 已检查

    mapped_resource = task.nodes[node_id].mapped_resource
    if mapped_resource is None:
        raise ValueError(f"Hard node {task.task_id}:{node_id} is missing mapped_resource.")
    return mapped_resource


def _validate_static_hard_schedule(
    *,
    tasks: dict[TaskId, Task],
    schedule: HardSchedule,
    validation_mode: str = "full",
) -> None:
    """Validate basic consistency properties of the generated hard schedule."""

    if validation_mode not in {"full", "remaining"}:
        raise ValueError(f"Unsupported hard schedule validation_mode: {validation_mode}.")

    resource_intervals: dict[ResourceId, list[tuple[int, int, HardNodeRef]]] = {}
    rec_intervals: list[tuple[int, int, HardNodeRef]] = []

    for (task_id, job_id), job_schedule in schedule.jobs.items():
        task = tasks[task_id]
        if validation_mode == "full":
            if set(job_schedule.node_schedules) != set(task.nodes):
                raise ValueError("Hard job schedule does not cover all task nodes.")
        elif not set(job_schedule.node_schedules).issubset(set(task.nodes)):
            raise ValueError("Hard job schedule does not cover all task nodes.")

        node_start_times: dict[NodeId, int] = {}
        node_finish_times: dict[NodeId, int] = {}

        for node_id, node_entry in job_schedule.node_schedules.items():
            node = task.nodes[node_id]
            node_ref = HardNodeRef(task_id=task_id, job_id=job_id, node_id=node_id)
            if node.node_type is NodeType.CPU:
                if not node_entry.cpu_intervals:
                    raise ValueError("CPU node is missing scheduled CPU intervals.")
                total_length = sum(interval.end - interval.start for interval in node_entry.cpu_intervals)
                if validation_mode == "full":
                    if total_length != node.execution_time:
                        raise ValueError("CPU execution intervals do not sum to node.execution_time.")
                else:
                    if total_length <= 0 or total_length > node.execution_time:
                        raise ValueError(
                            "Remaining CPU execution intervals must sum to a positive value not exceeding "
                            "node.execution_time."
                        )
                node_start_times[node_id] = node_entry.cpu_intervals[0].start
                node_finish_times[node_id] = node_entry.cpu_intervals[-1].end
                mapped_resource = _require_mapped_resource(task, node_id)
                for interval in node_entry.cpu_intervals:
                    resource_intervals.setdefault(mapped_resource, []).append(
                        (interval.start, interval.end, node_ref)
                    )
            else:
                if node.node_type is NodeType.NPU:
                    interval = node_entry.npu_interval
                    if interval is None or interval.end - interval.start != node.execution_time:
                        raise ValueError("NPU interval must equal full occupancy")
                    node_start_times[node_id] = interval.start
                    node_finish_times[node_id] = interval.end
                    mapped_resource = _require_mapped_resource(task, node_id)
                    resource_intervals.setdefault(mapped_resource, []).append((interval.start, interval.end, node_ref))
                    continue
                if node_entry.fpga_interval is None:
                    raise ValueError("FPGA node is missing its scheduled FPGA interval.")
                fpga_interval = node_entry.fpga_interval
                if fpga_interval.execution_end - fpga_interval.config_start != node.occupancy_time():
                    raise ValueError("FPGA interval length must equal node occupancy time.")
                node_start_times[node_id] = fpga_interval.config_start
                node_finish_times[node_id] = fpga_interval.execution_end
                mapped_resource = _require_mapped_resource(task, node_id)
                resource_intervals.setdefault(mapped_resource, []).append(
                    (fpga_interval.config_start, fpga_interval.execution_end, node_ref)
                )
                rec_intervals.append((fpga_interval.config_start, fpga_interval.config_end, node_ref))

        for predecessor_id, successor_id in sorted(task.edge_set()):
            if predecessor_id not in node_finish_times or successor_id not in node_start_times:
                if validation_mode == "remaining":
                    continue
                raise ValueError("Hard schedule violates predecessor coverage consistency.")
            if node_finish_times[predecessor_id] > node_start_times[successor_id]:
                raise ValueError("Hard schedule violates predecessor-finish-before-successor-start.")

    for resource_id, intervals in resource_intervals.items():
        _validate_non_overlapping_intervals(intervals, label=f"resource {resource_id}")
    _validate_non_overlapping_intervals(rec_intervals, label="Rec")


def _validate_non_overlapping_intervals(
    intervals: list[tuple[int, int, HardNodeRef]],
    *,
    label: str,
) -> None:
    """Validate that a set of half-open intervals is pairwise non-overlapping."""

    previous_end: int | None = None
    for start, end, _ in sorted(intervals, key=lambda item: (item[0], item[1], item[2].task_id, item[2].job_id)):
        if previous_end is not None and start < previous_end:
            raise ValueError(f"Detected overlapping hard schedule intervals on {label}.")
        previous_end = end
