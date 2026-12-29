r"""Implement offline hard real-time path analysis in the deadline window.

This module implements the paper-level hard RTA analysis from the
``硬实时任务可调度性分析`` section of ``state machine.tex``. Task-local static
DAG analysis is expected to be built and cached on each ``Task`` through
``task.build_static_analysis()`` after timing and mapping are finalized. This
module then consumes that cache to compute per-path response-time upper bounds
``\widehat R_i^H(p)`` and task-level base slack templates
``\Delta_i^{base}(p)``.
"""

from __future__ import annotations

import math
import threading
import time
from collections.abc import Callable
from dataclasses import dataclass
from enum import Enum

from src.model import (
    Node,
    NodeId,
    NodeType,
    NodeWindow,
    Path,
    PathId,
    PathStaticAnalysis,
    ResourceId,
    Task,
)


@dataclass(slots=True)
class PathAnalysisResult:
    """Store the complete hard RTA breakdown for one source-to-sink path."""

    task_id: int
    path_id: PathId
    path: Path
    path_length: float
    hp_interference: float
    self_interference: float
    hp_rec_blocking: float
    self_rec_blocking: float
    lp_blocking: float
    response_time: float
    slack: float
    schedulable: bool

    lp_npu_blocking: float = 0.0


@dataclass(slots=True)
class TaskRTAResult:
    """Store all path-level hard RTA results for one hard task."""

    task_id: int
    deadline: int
    path_results: dict[PathId, PathAnalysisResult]
    worst_response_time: float
    schedulable: bool
    delta_base: dict[PathId, float]


@dataclass(slots=True)
class HardRTAResult:
    """Store the aggregate offline hard-task-set analysis result."""

    task_results: dict[int, TaskRTAResult]
    schedulable: bool


class RTAProgressKind(Enum):
    """Enumerate optional progress events emitted during hard RTA analysis."""

    TASK_START = "task_start"
    PATH_START = "path_start"
    LP_ILP_START = "lp_ilp_start"
    LP_ILP_PROGRESS = "lp_ilp_progress"
    LP_ILP_END = "lp_ilp_end"
    PATH_END = "path_end"
    TASK_END = "task_end"


@dataclass(slots=True, frozen=True)
class RTAProgressEvent:
    """Store one optional hard RTA progress event."""

    kind: RTAProgressKind
    task_id: int
    path_id: int | None = None
    path: Path | None = None
    elapsed_seconds: float | None = None
    variable_count: int | None = None
    constraint_count: int | None = None
    path_result: PathAnalysisResult | None = None
    task_result: TaskRTAResult | None = None


RTAProgressCallback = Callable[[RTAProgressEvent], None]


def _emit_progress(
    callback: RTAProgressCallback | None,
    event: RTAProgressEvent,
) -> None:
    """Emit one optional hard RTA progress event."""

    if callback is not None:
        callback(event)


def _require_hard_task(task: Task) -> None:
    """Validate that the given task is a hard real-time task."""

    if not task.is_hard():
        raise ValueError(f"Task {task.task_id} must be a hard real-time task.")
    if task.deadline is None:
        raise ValueError(f"Task {task.task_id} must define a hard deadline.")
    for node in task.nodes.values():
        if node.node_type is NodeType.NPU and (node.execution_time <= 0 or
                node.reconfiguration_time != 0 or node.bitstream is not None):
            raise ValueError("NPU analysis requires positive occupancy, no bitstream and zero configuration time")


def _require_mapped_resource(node: Node) -> ResourceId:
    """Return the mapped resource of a node or raise if it is missing."""

    if node.mapped_resource is None:
        raise ValueError(f"Node {node.task_id}:{node.node_id} is missing mapped_resource.")
    return node.mapped_resource


def instance_count(
    analyzed_task: Task,
    other_task: Task,
    known_task_response_times: dict[int, float],
) -> int:
    """Return the number of other-task instances covered in the analyzed deadline window."""

    _require_hard_task(analyzed_task)
    _require_hard_task(other_task)

    if other_task.task_id < analyzed_task.task_id:
        try:
            response_upper_bound = known_task_response_times[other_task.task_id]
        except KeyError as exc:
            raise ValueError(
                f"Missing known response time for higher-priority task {other_task.task_id}."
            ) from exc
    elif other_task.task_id > analyzed_task.task_id:
        response_upper_bound = float(other_task.deadline)
    else:
        raise ValueError("instance_count expects a different hard task.")

    return int(math.ceil((analyzed_task.deadline + response_upper_bound) / other_task.period))


def _resource_workload(task: Task) -> dict[int, float]:
    """Aggregate the full occupancy workload of a hard task by mapped resource."""

    workload: dict[int, float] = {}
    for node in task.nodes.values():
        resource_id = _require_mapped_resource(node)
        workload[resource_id] = workload.get(resource_id, 0.0) + float(node.occupancy_time())
    return workload


def ancestor_ids(task: Task, node_id: int) -> set[int]:
    """Return the transitive predecessor set of a node."""

    task.validate_dag()
    visited: set[int] = set()
    stack = list(task.predecessor_ids(node_id))

    while stack:
        current = stack.pop()
        if current in visited:
            continue
        visited.add(current)
        stack.extend(task.predecessor_ids(current) - visited)

    return visited


def descendant_ids(task: Task, node_id: int) -> set[int]:
    """Return the transitive successor set of a node."""

    task.validate_dag()
    visited: set[int] = set()
    stack = list(task.successor_ids(node_id))

    while stack:
        current = stack.pop()
        if current in visited:
            continue
        visited.add(current)
        stack.extend(task.successor_ids(current) - visited)

    return visited


def compute_hp_interference(
    analyzed_task: Task,
    path_analysis: PathStaticAnalysis,
    hard_tasks: list[Task],
    known_task_response_times: dict[int, float],
) -> float:
    """Compute higher-priority ordinary interference on the path resource set."""

    _require_hard_task(analyzed_task)
    interference = 0.0

    for other_task in hard_tasks:
        _require_hard_task(other_task)
        if other_task.task_id >= analyzed_task.task_id:
            continue

        task_instances = instance_count(analyzed_task, other_task, known_task_response_times)
        workload_by_resource = _resource_workload(other_task)
        path_resource_workload = sum(
            workload_by_resource.get(resource_id, 0.0) for resource_id in path_analysis.resources
        )
        interference += float(task_instances) * path_resource_workload

    return interference


def compute_self_interference(
    task: Task,
    path_analysis: PathStaticAnalysis,
) -> float:
    """Compute same-job ordinary resource self-interference outside the path."""

    interfering_node_ids: set[int] = set()

    for path_node_id in path_analysis.nodes:
        path_node = task.nodes[path_node_id]
        path_resource = _require_mapped_resource(path_node)
        disallowed = ancestor_ids(task, path_node_id) | descendant_ids(task, path_node_id) | {path_node_id}

        for other_node in task.nodes.values():
            if other_node.node_id in disallowed:
                continue
            if _require_mapped_resource(other_node) != path_resource:
                continue
            interfering_node_ids.add(other_node.node_id)

    return float(sum(task.nodes[node_id].occupancy_time() for node_id in interfering_node_ids))


def compute_hp_rec_blocking(
    analyzed_task: Task,
    path_analysis: PathStaticAnalysis,
    hard_tasks: list[Task],
    known_task_response_times: dict[int, float],
) -> float:
    """Compute higher-priority Rec blocking on FPGA path nodes."""

    _require_hard_task(analyzed_task)
    if not path_analysis.fpga_nodes:
        return 0.0

    blocking = 0.0

    for other_task in hard_tasks:
        _require_hard_task(other_task)
        if other_task.task_id >= analyzed_task.task_id:
            continue

        task_instances = instance_count(analyzed_task, other_task, known_task_response_times)
        for node in other_task.fpga_nodes():
            if _require_mapped_resource(node) in path_analysis.fpga_resources:
                continue
            blocking += float(task_instances) * float(node.reconfiguration_time)

    return blocking


def compute_self_rec_blocking(task: Task, path_analysis: PathStaticAnalysis) -> float:
    """Compute same-job Rec self-blocking from path-external FPGA nodes."""

    if not path_analysis.fpga_nodes:
        return 0.0

    path_node_set = set(path_analysis.nodes)
    blocking_node_ids: set[int] = set()

    for path_node_id in path_analysis.fpga_nodes:
        disallowed = ancestor_ids(task, path_node_id) | descendant_ids(task, path_node_id) | path_node_set
        for other_node in task.fpga_nodes():
            if other_node.node_id in disallowed:
                continue
            if _require_mapped_resource(other_node) in path_analysis.fpga_resources:
                continue
            blocking_node_ids.add(other_node.node_id)

    return float(sum(task.nodes[node_id].reconfiguration_time for node_id in blocking_node_ids))


def intervals_overlap(left: tuple[float, float], right: tuple[float, float]) -> bool:
    """Return whether two closed intervals overlap."""

    return max(left[0], right[0]) <= min(left[1], right[1])


def _instance_window(
    base_window: NodeWindow,
    period: int,
    instance_no: int,
    response_upper_bound: float,
) -> NodeWindow:
    """Shift a single-job node window to one task-instance window."""

    release_shift = float((instance_no - 1) * period)
    est = release_shift + base_window.est - response_upper_bound
    lst = release_shift + base_window.lst
    rec_end = None if base_window.rec_end is None else release_shift + base_window.rec_end

    return NodeWindow(
        est=est,
        lst=lst,
        occupancy_start=est,
        occupancy_end=release_shift + base_window.occupancy_end,
        rec_start=None if base_window.rec_start is None else est,
        rec_end=rec_end,
    )


def compute_lp_blocking(
    analyzed_task: Task,
    path_analysis: PathStaticAnalysis,
    hard_tasks: list[Task],
    known_task_response_times: dict[int, float],
    progress_callback: RTAProgressCallback | None = None,
    progress_interval_seconds: float = 5.0,
) -> float:
    """Compute low-priority non-preemptive FPGA blocking via a 0-1 ILP."""

    _require_hard_task(analyzed_task)
    analyzed_windows = analyzed_task.require_static_analysis().node_windows

    variable_metadata: list[tuple[str, int, int, int, int, float]] = []
    path_constraint_groups: dict[int, list[int]] = {}
    instance_constraint_groups: dict[tuple[int, int, int], list[int]] = {}

    for other_task in hard_tasks:
        _require_hard_task(other_task)
        if other_task.task_id <= analyzed_task.task_id:
            continue

        task_instances = instance_count(analyzed_task, other_task, known_task_response_times)
        other_windows = other_task.require_static_analysis().node_windows
        response_upper_bound = float(other_task.deadline)

        for other_node in other_task.fpga_nodes():
            other_resource = _require_mapped_resource(other_node)
            for instance_no in range(1, task_instances + 1):
                instance_window = _instance_window(
                    base_window=other_windows[other_node.node_id],
                    period=other_task.period,
                    instance_no=instance_no,
                    response_upper_bound=response_upper_bound,
                )

                for path_position, path_node_id in enumerate(path_analysis.nodes, start=1):
                    path_node = analyzed_task.nodes[path_node_id]
                    if path_node.node_type is not NodeType.FPGA:
                        continue

                    path_resource = _require_mapped_resource(path_node)
                    path_start_window = (
                        analyzed_windows[path_node_id].est,
                        analyzed_windows[path_node_id].lst,
                    )

                    forbid_same_rp_reblock = False
                    if path_position >= 2:
                        previous_node = analyzed_task.nodes[path_analysis.nodes[path_position - 2]]
                        forbid_same_rp_reblock = (
                            previous_node.node_type is NodeType.FPGA
                            and path_node.node_type is NodeType.FPGA
                            and _require_mapped_resource(previous_node) == path_resource
                        )
                        if any(n.minimum_execution_time is not None or n.minimum_reconfiguration_time is not None
                               for n in analyzed_task.nodes.values()):
                            forbid_same_rp_reblock = forbid_same_rp_reblock and (
                                analyzed_task.predecessor_ids(path_node_id) <=
                                (ancestor_ids(analyzed_task,previous_node.node_id)|{previous_node.node_id}))

                    if (
                        not forbid_same_rp_reblock
                        and other_resource == path_resource
                        and intervals_overlap(
                            (instance_window.occupancy_start, instance_window.occupancy_end),
                            path_start_window,
                        )
                    ):
                        variable_index = len(variable_metadata)
                        variable_metadata.append(
                            (
                                "rp",
                                other_task.task_id,
                                other_node.node_id,
                                instance_no,
                                path_position,
                                float(other_node.occupancy_time()),
                            )
                        )
                        path_constraint_groups.setdefault(path_position, []).append(variable_index)
                        instance_constraint_groups.setdefault(
                            (other_task.task_id, other_node.node_id, instance_no),
                            [],
                        ).append(variable_index)

                    if (
                        instance_window.rec_start is not None
                        and instance_window.rec_end is not None
                        and intervals_overlap(
                            (instance_window.rec_start, instance_window.rec_end),
                            path_start_window,
                        )
                    ):
                        variable_index = len(variable_metadata)
                        variable_metadata.append(
                            (
                                "rec",
                                other_task.task_id,
                                other_node.node_id,
                                instance_no,
                                path_position,
                                float(other_node.reconfiguration_time),
                            )
                        )
                        path_constraint_groups.setdefault(path_position, []).append(variable_index)
                        instance_constraint_groups.setdefault(
                            (other_task.task_id, other_node.node_id, instance_no),
                            [],
                        ).append(variable_index)

    if not variable_metadata:
        _emit_progress(
            progress_callback,
            RTAProgressEvent(
                kind=RTAProgressKind.LP_ILP_START,
                task_id=analyzed_task.task_id,
                path_id=path_analysis.path_id,
                path=path_analysis.nodes,
                elapsed_seconds=0.0,
                variable_count=0,
                constraint_count=0,
            ),
        )
        _emit_progress(
            progress_callback,
            RTAProgressEvent(
                kind=RTAProgressKind.LP_ILP_END,
                task_id=analyzed_task.task_id,
                path_id=path_analysis.path_id,
                path=path_analysis.nodes,
                elapsed_seconds=0.0,
                variable_count=0,
                constraint_count=0,
            ),
        )
        return 0.0

    try:
        import numpy as np
        from scipy.optimize import Bounds, LinearConstraint, milp
    except ImportError as exc:
        raise ImportError(
            "compute_lp_blocking requires scipy.optimize.milp. Install scipy to enable paper-level hard RTA."
        ) from exc

    variable_count = len(variable_metadata)
    objective = np.array([-metadata[5] for metadata in variable_metadata], dtype=float)
    integrality = np.ones(variable_count, dtype=int)
    bounds = Bounds(lb=np.zeros(variable_count), ub=np.ones(variable_count))
    constraints: list[LinearConstraint] = []

    for indices in path_constraint_groups.values():
        row = np.zeros(variable_count, dtype=float)
        for index in indices:
            row[index] = 1.0
        constraints.append(LinearConstraint(A=np.array([row]), lb=-np.inf, ub=np.array([1.0])))

    for indices in instance_constraint_groups.values():
        row = np.zeros(variable_count, dtype=float)
        for index in indices:
            row[index] = 1.0
        constraints.append(LinearConstraint(A=np.array([row]), lb=-np.inf, ub=np.array([1.0])))

    constraint_count = len(constraints)
    _emit_progress(
        progress_callback,
        RTAProgressEvent(
            kind=RTAProgressKind.LP_ILP_START,
            task_id=analyzed_task.task_id,
            path_id=path_analysis.path_id,
            path=path_analysis.nodes,
            elapsed_seconds=0.0,
            variable_count=variable_count,
            constraint_count=constraint_count,
        ),
    )

    stop_event = threading.Event()
    start_time = time.perf_counter()
    progress_thread: threading.Thread | None = None

    if progress_callback is not None and progress_interval_seconds > 0:

        def report_progress() -> None:
            while not stop_event.wait(progress_interval_seconds):
                elapsed = time.perf_counter() - start_time
                _emit_progress(
                    progress_callback,
                    RTAProgressEvent(
                        kind=RTAProgressKind.LP_ILP_PROGRESS,
                        task_id=analyzed_task.task_id,
                        path_id=path_analysis.path_id,
                        path=path_analysis.nodes,
                        elapsed_seconds=elapsed,
                        variable_count=variable_count,
                        constraint_count=constraint_count,
                    ),
                )

        progress_thread = threading.Thread(target=report_progress, daemon=True)
        progress_thread.start()

    try:
        result = milp(c=objective, constraints=constraints, bounds=bounds, integrality=integrality)
        if not result.success or result.x is None:
            raise RuntimeError("Low-priority blocking ILP did not converge to a valid solution.")
        blocking = float(
            sum(metadata[5] * value for metadata, value in zip(variable_metadata, result.x, strict=True))
        )
    finally:
        stop_event.set()
        if progress_thread is not None:
            progress_thread.join()
        elapsed = time.perf_counter() - start_time
        _emit_progress(
            progress_callback,
            RTAProgressEvent(
                kind=RTAProgressKind.LP_ILP_END,
                task_id=analyzed_task.task_id,
                path_id=path_analysis.path_id,
                path=path_analysis.nodes,
                elapsed_seconds=elapsed,
                variable_count=variable_count,
                constraint_count=constraint_count,
            ),
        )

    return blocking


def compute_lp_npu_blocking(task, path_analysis, hard_tasks, known_task_response_times):
    """Chapter 4 dedicated non-preemptive resource blocking (fixed durations).

    A general enumerated path is not necessarily the actual ready critical path.
    Exclude a reblock only when all other predecessors are guaranteed complete
    by the previous path node's completion, using DAG ancestry alone.
    """
    variables = []
    positions = {}
    instances = {}
    windows = task.require_static_analysis().node_windows
    for other in hard_tasks:
        if other.task_id <= task.task_id:
            continue
        for node in other.nodes.values():
            if node.node_type is not NodeType.NPU:
                continue
            for instance in range(1, instance_count(task, other, known_task_response_times) + 1):
                window = _instance_window(base_window=other.require_static_analysis().node_windows[node.node_id],
                                          period=other.period, instance_no=instance,
                                          response_upper_bound=float(other.deadline))
                for index, nid in enumerate(path_analysis.nodes):
                    target = task.nodes[nid]
                    if target.node_type is not NodeType.NPU or target.mapped_resource != node.mapped_resource:
                        continue
                    if index:
                        prev = task.nodes[path_analysis.nodes[index - 1]]
                        if (prev.node_type is NodeType.NPU and prev.mapped_resource == target.mapped_resource
                                and task.predecessor_ids(nid) <= (ancestor_ids(task, prev.node_id) | {prev.node_id})):
                            continue
                    if not intervals_overlap((window.occupancy_start, window.occupancy_end),
                                             (windows[nid].est, windows[nid].lst)):
                        continue
                    k = len(variables)
                    variables.append(float(node.execution_time))
                    positions.setdefault(index, []).append(k)
                    instances.setdefault((other.task_id, node.node_id, instance), []).append(k)
    if not variables:
        return 0.0
    import numpy as np
    from scipy.optimize import Bounds, LinearConstraint, milp
    matrix = []
    for indices in list(positions.values()) + list(instances.values()):
        row = np.zeros(len(variables)); row[indices] = 1
        matrix.append(row)
    result = milp(c=-np.array(variables), integrality=np.ones(len(variables)),
                  bounds=Bounds(0, 1), constraints=LinearConstraint(np.array(matrix), 0, 1))
    if not result.success:
        raise RuntimeError("NPU blocking ILP failed")
    return float(np.dot(variables, np.rint(result.x)))


def analyze_hard_task(
    task: Task,
    hard_tasks: list[Task],
    known_task_response_times: dict[int, float],
    progress_callback: RTAProgressCallback | None = None,
    ilp_progress_interval_seconds: float = 5.0,
) -> TaskRTAResult:
    """Analyze one hard task and return all path-level response bounds."""

    _require_hard_task(task)
    analysis = task.require_static_analysis()
    _emit_progress(
        progress_callback,
        RTAProgressEvent(
            kind=RTAProgressKind.TASK_START,
            task_id=task.task_id,
        ),
    )
    path_results: dict[PathId, PathAnalysisResult] = {}
    delta_base: dict[PathId, float] = {}
    worst_response_time = 0.0

    for path_id, path_analysis in analysis.paths.items():
        path = path_analysis.nodes
        _emit_progress(
            progress_callback,
            RTAProgressEvent(
                kind=RTAProgressKind.PATH_START,
                task_id=task.task_id,
                path_id=path_id,
                path=path,
            ),
        )
        base_length = task.path_length(path)
        hp_interference = compute_hp_interference(task, path_analysis, hard_tasks, known_task_response_times)
        self_interference = compute_self_interference(task, path_analysis)
        hp_rec_blocking = compute_hp_rec_blocking(task, path_analysis, hard_tasks, known_task_response_times)
        self_rec_blocking = compute_self_rec_blocking(task, path_analysis)
        lp_blocking = compute_lp_blocking(
            task,
            path_analysis,
            hard_tasks,
            known_task_response_times,
            progress_callback=progress_callback,
            progress_interval_seconds=ilp_progress_interval_seconds,
        )

        lp_npu_blocking = compute_lp_npu_blocking(task, path_analysis, hard_tasks, known_task_response_times)
        response_time = (
            base_length
            + hp_interference
            + self_interference
            + hp_rec_blocking
            + self_rec_blocking
            + lp_blocking
            + lp_npu_blocking
        )
        slack = float(task.deadline) - response_time
        schedulable = response_time <= float(task.deadline)

        path_result = PathAnalysisResult(
            task_id=task.task_id,
            path_id=path_id,
            path=path,
            path_length=base_length,
            hp_interference=hp_interference,
            self_interference=self_interference,
            hp_rec_blocking=hp_rec_blocking,
            self_rec_blocking=self_rec_blocking,
            lp_blocking=lp_blocking,
            lp_npu_blocking=lp_npu_blocking,
            response_time=response_time,
            slack=slack,
            schedulable=schedulable,
        )
        path_results[path_id] = path_result
        delta_base[path_id] = slack
        worst_response_time = max(worst_response_time, response_time)
        _emit_progress(
            progress_callback,
            RTAProgressEvent(
                kind=RTAProgressKind.PATH_END,
                task_id=task.task_id,
                path_id=path_id,
                path=path,
                path_result=path_result,
            ),
        )

    task_result = TaskRTAResult(
        task_id=task.task_id,
        deadline=task.deadline,
        path_results=path_results,
        worst_response_time=worst_response_time,
        schedulable=all(path_result.schedulable for path_result in path_results.values()),
        delta_base=delta_base,
    )
    _emit_progress(
        progress_callback,
        RTAProgressEvent(
            kind=RTAProgressKind.TASK_END,
            task_id=task.task_id,
            task_result=task_result,
        ),
    )
    return task_result


def analyze_hard_task_set(
    tasks: list[Task],
    progress_callback: RTAProgressCallback | None = None,
    ilp_progress_interval_seconds: float = 5.0,
) -> HardRTAResult:
    """Analyze a hard-task set ordered by fixed priority.

    TODO:
    - Add the closure-style filtering procedure that degrades unschedulable hard
      tasks before later soft-stage analysis. The current implementation keeps
      all tasks in the hard set and marks failures in-place.
    """

    sorted_tasks = sorted(tasks, key=lambda task: task.task_id)
    known_task_response_times: dict[int, float] = {}
    task_results: dict[int, TaskRTAResult] = {}
    all_schedulable = True

    for task in sorted_tasks:
        _require_hard_task(task)
        if task.priority != task.task_id:
            raise ValueError(
                f"Hard task {task.task_id} must satisfy task_id == priority for paper-level RTA."
            )

        try:
            task_result = analyze_hard_task(
                task,
                sorted_tasks,
                known_task_response_times,
                progress_callback=progress_callback,
                ilp_progress_interval_seconds=ilp_progress_interval_seconds,
            )
        except ValueError as exc:
            if "higher-priority task" not in str(exc):
                raise
            task_result = TaskRTAResult(
                task_id=task.task_id,
                deadline=task.deadline,
                path_results={},
                worst_response_time=float("inf"),
                schedulable=False,
                delta_base={},
            )

        task_results[task.task_id] = task_result
        if task_result.schedulable:
            known_task_response_times[task.task_id] = task_result.worst_response_time
        else:
            all_schedulable = False

    return HardRTAResult(task_results=task_results, schedulable=all_schedulable)
