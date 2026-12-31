"""Export and plot a finite-window Hard-only multi-job runtime trace.

The prototype deliberately leaves the production scheduler and ``RuntimeTrace``
unchanged.  It records ``RuntimeSimulator.step()`` snapshots, then uses the
scheduled ``FPGAExecutionInterval`` boundaries to split a Hard RP occupancy
into configuration and execution slices.
"""

from __future__ import annotations

import argparse
import csv
import sys
from dataclasses import asdict, dataclass
from pathlib import Path

REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
if str(REPOSITORY_ROOT) not in sys.path:
    sys.path.insert(0, str(REPOSITORY_ROOT))

from src.hard_rta import HardRTAResult, analyze_hard_task_set
from src.hard_schedule import FPGAExecutionInterval, HardSchedule
from src.model import Criticality, Node, NodeType, Task
from src.platform import Platform, Resource, ResourceType
from src.runtime import RuntimeExecutionSnapshot, RuntimeSimulator
from src.runtime_state import ExecutionKind, ExecutionRef
from src.runtime_trace import RuntimeExecutionSlice, RuntimeTrace

DEFAULT_WINDOW_LENGTH = 52
DEFAULT_ZOOM_START = 0
DEFAULT_ZOOM_END = 20


@dataclass(frozen=True, slots=True)
class ExportedInterval:
    """One normalized half-open interval written to the CSV artifact."""

    resource_id: int
    resource_kind: str
    task_id: int
    job_id: int
    node_id: int
    event_type: str
    start: int
    end: int


@dataclass(frozen=True, slots=True)
class TraceRunResult:
    """Artifacts and observations returned by one finite-window run."""

    intervals: tuple[ExportedInterval, ...]
    completed_jobs: tuple[tuple[int, int], ...]
    hard_rta_result: HardRTAResult


def build_demo_workload() -> tuple[Platform, list[Task]]:
    """Build a deterministic fixed-mapping workload with offsets and preemption."""

    platform = Platform(
        cpus={
            0: Resource(resource_id=0, resource_type=ResourceType.CPU),
            1: Resource(resource_id=1, resource_type=ResourceType.CPU),
        },
        rps={
            10: Resource(resource_id=10, resource_type=ResourceType.FPGA_RP),
            11: Resource(resource_id=11, resource_type=ResourceType.FPGA_RP),
        },
        rec=Resource(resource_id=99, resource_type=ResourceType.REC),
        initial_rp_state={10: None, 11: None},
    )

    high_priority = Task(
        task_id=0,
        criticality=Criticality.HARD,
        period=12,
        deadline=12,
        phase=3,
        priority=0,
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
                node_type=NodeType.FPGA,
                execution_time=3,
                reconfiguration_time=2,
                bitstream="hp-filter",
                mapped_resource=10,
                predecessors={0},
                successors={2},
            ),
            2: Node(
                task_id=0,
                node_id=2,
                node_type=NodeType.CPU,
                execution_time=1,
                mapped_resource=1,
                predecessors={1},
            ),
        },
    )
    low_priority = Task(
        task_id=1,
        criticality=Criticality.HARD,
        period=40,
        deadline=40,
        phase=0,
        priority=1,
        nodes={
            0: Node(
                task_id=1,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=6,
                mapped_resource=0,
                successors={1},
            ),
            1: Node(
                task_id=1,
                node_id=1,
                node_type=NodeType.FPGA,
                execution_time=2,
                reconfiguration_time=1,
                bitstream="lp-aggregate",
                mapped_resource=11,
                predecessors={0},
            ),
        },
    )
    tasks = [high_priority, low_priority]
    for task in tasks:
        task.build_static_analysis()
    return platform, tasks


def _fpga_intervals(schedule: HardSchedule | None) -> dict[tuple[int, int, int], FPGAExecutionInterval]:
    """Snapshot all scheduled Hard FPGA boundaries by node-instance identity."""

    if schedule is None:
        return {}
    result: dict[tuple[int, int, int], FPGAExecutionInterval] = {}
    for (task_id, job_id), job_schedule in schedule.jobs.items():
        for node_id, entry in job_schedule.node_schedules.items():
            if entry.fpga_interval is not None:
                result[(task_id, job_id, node_id)] = entry.fpga_interval
    return result


def _hard_ref(execution: object) -> ExecutionRef | None:
    if isinstance(execution, ExecutionRef) and execution.kind is ExecutionKind.HARD_NODE:
        return execution
    return None


def _append(
    trace: RuntimeTrace,
    exported: list[ExportedInterval],
    *,
    snapshot: RuntimeExecutionSnapshot,
    resource_id: int,
    resource_kind: str,
    execution: object,
    event_type: str,
    phase: str,
) -> None:
    """Append one snapshot-width Hard interval to both normalized outputs."""

    ref = _hard_ref(execution)
    if ref is None or ref.task_id is None or ref.job_id is None or ref.node_id is None:
        return
    trace.append_slice(
        RuntimeExecutionSlice(
            start=snapshot.start,
            end=snapshot.end,
            resource_id=resource_id,
            resource_kind=resource_kind,
            execution_kind="hard_node",
            task_id=ref.task_id,
            job_id=ref.job_id,
            node_id=ref.node_id,
            phase=phase,
        )
    )
    exported.append(
        ExportedInterval(
            resource_id=resource_id,
            resource_kind=resource_kind,
            task_id=ref.task_id,
            job_id=ref.job_id,
            node_id=ref.node_id,
            event_type=event_type,
            start=snapshot.start,
            end=snapshot.end,
        )
    )


def _record_hard_snapshot(
    *,
    snapshot: RuntimeExecutionSnapshot,
    platform: Platform,
    fpga_bounds: dict[tuple[int, int, int], FPGAExecutionInterval],
    trace: RuntimeTrace,
    exported: list[ExportedInterval],
) -> None:
    """Record one unit snapshot and split Hard RP occupancy by true schedule bounds."""

    for cpu_id in sorted(platform.cpu_ids()):
        _append(
            trace,
            exported,
            snapshot=snapshot,
            resource_id=cpu_id,
            resource_kind="cpu",
            execution=snapshot.resource_executions.get(cpu_id),
            event_type="cpu_execution",
            phase="execution",
        )

    for rp_id in sorted(platform.rp_ids()):
        execution = snapshot.resource_executions.get(rp_id)
        ref = _hard_ref(execution)
        if ref is None or ref.task_id is None or ref.job_id is None or ref.node_id is None:
            continue
        key = (ref.task_id, ref.job_id, ref.node_id)
        try:
            bounds = fpga_bounds[key]
        except KeyError as exc:
            raise RuntimeError(f"Missing scheduled FPGA boundaries for Hard node {key}.") from exc

        if snapshot.end <= bounds.config_end:
            event_type, phase = "fpga_configuration", "configuration"
        elif snapshot.start >= bounds.config_end and snapshot.end <= bounds.execution_end:
            event_type, phase = "fpga_execution", "execution"
        else:
            raise RuntimeError(
                "Runtime step crosses or exceeds FPGA schedule boundaries: "
                f"node={key}, snapshot=[{snapshot.start},{snapshot.end}), bounds={bounds}."
            )
        _append(
            trace,
            exported,
            snapshot=snapshot,
            resource_id=rp_id,
            resource_kind="rp",
            execution=execution,
            event_type=event_type,
            phase=phase,
        )

    _append(
        trace,
        exported,
        snapshot=snapshot,
        resource_id=platform.rec.resource_id,
        resource_kind="rec",
        execution=snapshot.rec_execution,
        event_type="fpga_configuration",
        phase="configuration",
    )


def _merge_exported(intervals: list[ExportedInterval]) -> tuple[ExportedInterval, ...]:
    """Merge adjacent per-step records without merging preemption gaps."""

    merged: list[ExportedInterval] = []
    for current in sorted(
        intervals,
        key=lambda item: (
            item.start,
            item.resource_kind,
            item.resource_id,
            item.task_id,
            item.job_id,
            item.node_id,
            item.event_type,
        ),
    ):
        match_index = next(
            (
                index
                for index in range(len(merged) - 1, -1, -1)
                if (merged[index].resource_id, merged[index].resource_kind)
                == (current.resource_id, current.resource_kind)
            ),
            None,
        )
        if match_index is not None:
            previous = merged[match_index]
            same_identity = (
                previous.task_id,
                previous.job_id,
                previous.node_id,
                previous.event_type,
            ) == (current.task_id, current.job_id, current.node_id, current.event_type)
            if same_identity and previous.end == current.start:
                merged[match_index] = ExportedInterval(
                    **{**asdict(previous), "end": current.end}
                )
                continue
        merged.append(current)
    return tuple(sorted(merged, key=lambda item: (item.start, item.end, item.resource_id, item.event_type)))


def run_trace(*, window_length: int) -> tuple[Platform, list[Task], RuntimeTrace, TraceRunResult]:
    """Run the existing Hard-only simulator over ``[0, window_length)``."""

    if window_length <= 0:
        raise ValueError("window_length must be positive.")
    platform, hard_tasks = build_demo_workload()
    hard_rta_result = analyze_hard_task_set(hard_tasks)
    if not hard_rta_result.schedulable:
        raise RuntimeError("The demo Hard task set must pass RTA before runtime simulation.")

    simulator = RuntimeSimulator(
        hard_tasks=hard_tasks,
        soft_tasks=[],
        platform=platform,
        hard_rta_result=hard_rta_result,
    )
    simulator.initialize()
    trace = RuntimeTrace()
    raw_intervals: list[ExportedInterval] = []
    completed_jobs: list[tuple[int, int]] = []

    while simulator.state is not None and simulator.state.time < window_length:
        before = _fpga_intervals(simulator.state.hard_schedule)
        step_result = simulator.step()
        after = _fpga_intervals(simulator.state.hard_schedule)
        # The completed job may be removed during step(), while a newly renewed
        # job only appears afterwards.  The union covers both boundary cases.
        bounds = {**after, **before}
        _record_hard_snapshot(
            snapshot=step_result.execution_snapshot,
            platform=platform,
            fpga_bounds=bounds,
            trace=trace,
            exported=raw_intervals,
        )
        completed_jobs.extend(
            (event.task_id, event.job_id) for event in step_result.hard_job_completion_events
        )

    intervals = _merge_exported(raw_intervals)
    return platform, hard_tasks, trace, TraceRunResult(
        intervals=intervals,
        completed_jobs=tuple(completed_jobs),
        hard_rta_result=hard_rta_result,
    )


def clipped_trace(
    intervals: tuple[ExportedInterval, ...], *, start: int, end: int
) -> RuntimeTrace:
    """Create a ``RuntimeTrace`` clipped to the requested half-open view."""

    if start < 0 or end <= start:
        raise ValueError("Zoom range must satisfy 0 <= start < end.")
    trace = RuntimeTrace()
    for interval in intervals:
        clipped_start = max(start, interval.start)
        clipped_end = min(end, interval.end)
        if clipped_start >= clipped_end:
            continue
        trace.append_slice(
            RuntimeExecutionSlice(
                start=clipped_start,
                end=clipped_end,
                resource_id=interval.resource_id,
                resource_kind=interval.resource_kind,
                execution_kind="hard_node",
                task_id=interval.task_id,
                job_id=interval.job_id,
                node_id=interval.node_id,
                phase="configuration" if interval.event_type == "fpga_configuration" else "execution",
            )
        )
    return trace


def write_csv(intervals: tuple[ExportedInterval, ...], output_path: Path) -> None:
    """Write normalized intervals in deterministic chronological order."""

    output_path.parent.mkdir(parents=True, exist_ok=True)
    fieldnames = [
        "resource_id",
        "resource_kind",
        "task_id",
        "job_id",
        "node_id",
        "event_type",
        "start",
        "end",
    ]
    with output_path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=fieldnames)
        writer.writeheader()
        for interval in intervals:
            writer.writerow(asdict(interval))


def _parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--window", type=int, default=DEFAULT_WINDOW_LENGTH)
    parser.add_argument("--zoom-start", type=int, default=DEFAULT_ZOOM_START)
    parser.add_argument("--zoom-end", type=int, default=DEFAULT_ZOOM_END)
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=Path(__file__).resolve().parent / "output",
    )
    return parser.parse_args()


def main() -> None:
    args = _parse_args()
    if args.zoom_end > args.window:
        raise ValueError("zoom_end must not exceed window length.")
    platform, _, full_trace, result = run_trace(window_length=args.window)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    write_csv(result.intervals, args.output_dir / "hard_intervals.csv")
    full_trace.visualize(
        platform=platform,
        output_path=args.output_dir / "hard_timeline_full.png",
        show=False,
    )
    clipped_trace(result.intervals, start=args.zoom_start, end=args.zoom_end).visualize(
        platform=platform,
        output_path=args.output_dir / "hard_timeline_zoom.png",
        show=False,
    )

    jobs_seen = sorted({(item.task_id, item.job_id) for item in result.intervals})
    counts: dict[str, int] = {}
    for item in result.intervals:
        counts[item.event_type] = counts.get(item.event_type, 0) + 1
    print(f"window=[0,{args.window})")
    print(f"rta_schedulable={result.hard_rta_result.schedulable}")
    print(f"jobs_seen={jobs_seen}")
    print(f"completed_jobs={list(result.completed_jobs)}")
    print(f"merged_interval_counts={counts}")
    print(f"csv={args.output_dir / 'hard_intervals.csv'}")
    print(f"full_plot={args.output_dir / 'hard_timeline_full.png'}")
    print(f"zoom_plot={args.output_dir / 'hard_timeline_zoom.png'}")


if __name__ == "__main__":
    main()
