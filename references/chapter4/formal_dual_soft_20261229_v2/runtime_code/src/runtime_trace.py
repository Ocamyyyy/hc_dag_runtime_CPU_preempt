"""Record and visualize actual runtime execution intervals."""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path

import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle

from src.model import NodeId, ResourceId, Task, TaskId
from src.platform import Platform
from src.runtime import RuntimeExecutionSnapshot
from src.runtime_state import ExecutionKind, ExecutionRef
from src.soft_schedule import SoftCPUReadyEntry, SoftFPGABatch

FULL_LABEL_MIN_WIDTH = 3
SHORT_LABEL_MIN_WIDTH = 2


@dataclass(slots=True, frozen=True)
class RuntimeExecutionSlice:
    """Record one half-open execution interval on one runtime resource."""

    start: int
    end: int
    resource_id: ResourceId
    resource_kind: str
    execution_kind: str
    task_id: TaskId | None = None
    job_id: int | None = None
    node_id: NodeId | None = None
    batch_id: int | None = None
    batch_job_ids: tuple[int, ...] = ()
    phase: str | None = None


def _as_task_dict(tasks: dict[TaskId, Task] | list[Task]) -> dict[TaskId, Task]:
    if isinstance(tasks, dict):
        return tasks
    return {task.task_id: task for task in tasks}


def _slice_identity(slice_: RuntimeExecutionSlice) -> tuple[object, ...]:
    return (
        slice_.resource_id,
        slice_.resource_kind,
        slice_.execution_kind,
        slice_.task_id,
        slice_.job_id,
        slice_.node_id,
        slice_.batch_id,
        slice_.batch_job_ids,
        slice_.phase,
    )


def _resource_rows(platform: Platform) -> list[tuple[ResourceId, str, str]]:
    rows: list[tuple[ResourceId, str, str]] = []
    for cpu_id in sorted(platform.cpu_ids()):
        rows.append((cpu_id, "cpu", f"CPU {cpu_id}"))
    for rp_id in sorted(platform.rp_ids()):
        rows.append((rp_id, "rp", f"RP {rp_id}"))
    rows.append((platform.rec.resource_id, "rec", "Rec"))
    return rows


def _task_color(task_id: int | None) -> str:
    palette = [
        "#4e79a7",
        "#f28e2b",
        "#e15759",
        "#76b7b2",
        "#59a14f",
        "#edc948",
        "#b07aa1",
        "#ff9da7",
        "#9c755f",
        "#bab0ab",
    ]
    if task_id is None:
        return "#d0d0d0"
    return palette[task_id % len(palette)]


def _slice_style(slice_: RuntimeExecutionSlice) -> tuple[str, float, str | None]:
    color = _task_color(slice_.task_id)
    alpha = 1.0
    hatch: str | None = None

    if slice_.execution_kind == "soft_cpu_node":
        alpha = 0.75
        hatch = "//"
    elif slice_.execution_kind == "soft_fpga_batch":
        alpha = 0.75
        hatch = "//" if slice_.phase != "configuration" else "xx"
    elif slice_.phase == "configuration":
        hatch = "xx"

    return color, alpha, hatch


def _slice_label(slice_: RuntimeExecutionSlice) -> str:
    if slice_.execution_kind == "hard_node":
        prefix = "CFG " if slice_.resource_kind == "rec" else "H "
        return f"{prefix}T{slice_.task_id}:J{slice_.job_id}:N{slice_.node_id}"
    if slice_.execution_kind == "soft_cpu_node":
        return f"S T{slice_.task_id}:J{slice_.job_id}:N{slice_.node_id}"
    if slice_.execution_kind == "soft_fpga_batch":
        if slice_.resource_kind == "rec":
            return f"CFG B{slice_.batch_id}\nJ{list(slice_.batch_job_ids)}"
        if slice_.task_id is None or slice_.node_id is None:
            return f"S-B{slice_.batch_id}\nJ{list(slice_.batch_job_ids)}"
        return (
            f"S-B{slice_.batch_id} T{slice_.task_id}:N{slice_.node_id}\n"
            f"J{list(slice_.batch_job_ids)}"
        )
    return "IDLE"


@dataclass(slots=True)
class RuntimeTrace:
    """Store merged runtime execution slices and render them as a timeline."""

    slices: list[RuntimeExecutionSlice] = field(default_factory=list)
    include_idle: bool = False
    _last_slice_index_by_resource: dict[tuple[ResourceId, str], int] = field(
        default_factory=dict,
        init=False,
        repr=False,
    )

    def append_slice(self, slice_: RuntimeExecutionSlice) -> None:
        """Append one slice, merging it with the previous slice when possible."""

        if slice_.start >= slice_.end:
            raise ValueError("RuntimeExecutionSlice requires start < end.")

        resource_key = (slice_.resource_id, slice_.resource_kind)
        previous_index = self._last_slice_index_by_resource.get(resource_key)
        if previous_index is not None:
            previous = self.slices[previous_index]
            if previous.end == slice_.start and _slice_identity(previous) == _slice_identity(slice_):
                self.slices[previous_index] = RuntimeExecutionSlice(
                    start=previous.start,
                    end=slice_.end,
                    resource_id=previous.resource_id,
                    resource_kind=previous.resource_kind,
                    execution_kind=previous.execution_kind,
                    task_id=previous.task_id,
                    job_id=previous.job_id,
                    node_id=previous.node_id,
                    batch_id=previous.batch_id,
                    batch_job_ids=previous.batch_job_ids,
                    phase=previous.phase,
                )
                return

        self.slices.append(slice_)
        self._last_slice_index_by_resource[resource_key] = len(self.slices) - 1

    def record_interval(
        self,
        snapshot: RuntimeExecutionSnapshot,
        *,
        hard_tasks: dict[TaskId, Task] | list[Task],
        soft_tasks: dict[TaskId, Task] | list[Task],
        platform: Platform,
    ) -> None:
        """Record one runtime interval snapshot into merged execution slices."""

        hard_task_by_id = _as_task_dict(hard_tasks)
        soft_task_by_id = _as_task_dict(soft_tasks)
        del hard_task_by_id, soft_task_by_id

        for resource_id, _, _ in _resource_rows(platform):
            if resource_id == platform.rec.resource_id:
                execution = snapshot.rec_execution
                resource_kind = "rec"
            else:
                execution = snapshot.resource_executions.get(resource_id)
                resource_kind = "cpu" if resource_id in platform.cpus else "rp"

            slice_ = _build_slice_from_execution(
                snapshot=snapshot,
                resource_id=resource_id,
                resource_kind=resource_kind,
                execution=execution,
            )
            if slice_ is None:
                continue
            self.append_slice(slice_)

    def visualize(
        self,
        *,
        platform: Platform,
        output_path: Path,
        show: bool = False,
    ) -> None:
        """Render the merged runtime trace as one timeline PNG."""

        rows = _resource_rows(platform)
        figure_height = max(3.5, 0.8 * len(rows) + 1.0)
        if self.slices:
            min_start = min(slice_.start for slice_ in self.slices)
            max_end = max(slice_.end for slice_ in self.slices)
            time_span = max_end - min_start
        else:
            min_start = 0
            max_end = 1
            time_span = 1

        figure_width = max(14.0, min(30.0, time_span * 0.35))
        figure, axis = plt.subplots(figsize=(figure_width, figure_height))
        y_positions = {
            (resource_id, resource_kind): index
            for index, (resource_id, resource_kind, _) in enumerate(rows)
        }

        for slice_ in self.slices:
            y = y_positions[(slice_.resource_id, slice_.resource_kind)]
            color, alpha, hatch = _slice_style(slice_)
            rectangle = Rectangle(
                (slice_.start, y - 0.35),
                slice_.end - slice_.start,
                0.7,
                facecolor=color,
                edgecolor="black",
                linewidth=1.0,
                alpha=alpha,
                hatch=hatch,
            )
            axis.add_patch(rectangle)
            label, fontsize = _label_for_width(slice_)
            if label is not None:
                axis.text(
                    (slice_.start + slice_.end) / 2.0,
                    y,
                    label,
                    ha="center",
                    va="center",
                    fontsize=fontsize,
                    clip_on=True,
                )

        axis.set_yticks(list(range(len(rows))))
        axis.set_yticklabels([label for _, _, label in rows])
        axis.set_xlabel("Time")
        axis.set_title("Runtime Execution Timeline")
        axis.grid(axis="x", linestyle="--", alpha=0.4)
        axis.set_axisbelow(True)

        axis.set_xlim(min_start, max_end)

        axis.set_ylim(len(rows) - 0.5, -0.5)
        figure.tight_layout()
        output_path.parent.mkdir(parents=True, exist_ok=True)
        figure.savefig(output_path, dpi=150, bbox_inches="tight")
        if show:
            plt.show()
        plt.close(figure)


def _label_for_width(slice_: RuntimeExecutionSlice) -> tuple[str | None, int]:
    """Return the label text and font size appropriate for one slice width."""

    width = slice_.end - slice_.start
    full_label = _slice_label(slice_)
    if width >= FULL_LABEL_MIN_WIDTH:
        return full_label, 8
    if width >= SHORT_LABEL_MIN_WIDTH:
        return full_label.split("\n")[0], 6
    return None, 0


def _build_slice_from_execution(
    *,
    snapshot: RuntimeExecutionSnapshot,
    resource_id: ResourceId,
    resource_kind: str,
    execution: ExecutionRef | SoftCPUReadyEntry | None,
) -> RuntimeExecutionSlice | None:
    """Convert one resource execution payload into one trace slice."""

    if execution is None:
        return None

    if isinstance(execution, SoftCPUReadyEntry):
        return RuntimeExecutionSlice(
            start=snapshot.start,
            end=snapshot.end,
            resource_id=resource_id,
            resource_kind=resource_kind,
            execution_kind="soft_cpu_node",
            task_id=execution.node.task_id,
            job_id=execution.node.job_id,
            node_id=execution.node.node_id,
            phase="execution",
        )

    if execution.kind is ExecutionKind.HARD_NODE:
        return RuntimeExecutionSlice(
            start=snapshot.start,
            end=snapshot.end,
            resource_id=resource_id,
            resource_kind=resource_kind,
            execution_kind="hard_node",
            task_id=execution.task_id,
            job_id=execution.job_id,
            node_id=execution.node_id,
            phase="configuration" if resource_kind == "rec" else "execution",
        )

    if execution.kind is not ExecutionKind.SOFT_BATCH:
        raise ValueError(
            f"Unsupported execution kind in runtime trace: resource_id={resource_id}, execution={execution}."
        )

    batch: SoftFPGABatch | None = snapshot.active_batches.get(execution.batch_id)

    phase = "configuration"
    if resource_kind == "rp" and batch is not None:
        phase = (
            "configuration"
            if snapshot.start < batch.config_end_time
            else "execution"
        )
    elif resource_kind == "rp":
        phase = "execution"

    if batch is None:
        return RuntimeExecutionSlice(
            start=snapshot.start,
            end=snapshot.end,
            resource_id=resource_id,
            resource_kind=resource_kind,
            execution_kind="soft_fpga_batch",
            batch_id=execution.batch_id,
            phase=phase,
        )

    return RuntimeExecutionSlice(
        start=snapshot.start,
        end=snapshot.end,
        resource_id=resource_id,
        resource_kind=resource_kind,
        execution_kind="soft_fpga_batch",
        task_id=batch.task_id,
        node_id=batch.node_id,
        batch_id=batch.batch_id,
        batch_job_ids=tuple(instance.job_id for instance in batch.instances),
        phase=phase,
    )
