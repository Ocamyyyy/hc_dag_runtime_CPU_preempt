"""Define core data structures for typed DAG tasks, jobs, and node instances.

This module provides foundational enums, type aliases, dataclasses, DAG helper
methods, and per-task static-analysis caches. It intentionally does not
implement hard schedule generation, admission control, or runtime scheduling
algorithms.
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass, field
from enum import Enum


class NodeType(Enum):
    """Enumerate typed DAG node execution domains."""

    CPU = "cpu"
    FPGA = "fpga"
    NPU = "npu"


class Criticality(Enum):
    """Enumerate task criticality classes."""

    HARD = "hard"
    SOFT = "soft"


TaskId = int
NodeId = int
ResourceId = int
BatchId = int
PathId = int
BitstreamId = int | str
Path = tuple[int, ...]


@dataclass(slots=True, frozen=True)
class NodeWindow:
    """Store deadline-window bounds for one DAG node.

    The cached result depends on DAG edges, node type, execution time,
    reconfiguration time, mapped resource, and task deadline. If any of those
    inputs change, callers must rebuild the cache explicitly through
    ``task.build_static_analysis()``.
    """

    est: float
    lst: float
    occupancy_start: float
    occupancy_end: float
    rec_start: float | None = None
    rec_end: float | None = None


@dataclass(slots=True, frozen=True)
class PathStaticAnalysis:
    """Store static information derived for one complete DAG path."""

    path_id: PathId
    nodes: Path
    resources: frozenset[ResourceId]
    fpga_resources: frozenset[ResourceId]
    fpga_nodes: frozenset[NodeId]


@dataclass(slots=True)
class TaskStaticAnalysis:
    """Cache static DAG analysis derived from one task."""

    paths: dict[PathId, PathStaticAnalysis]
    est: dict[NodeId, float]
    lb: dict[NodeId, float]
    lst: dict[NodeId, float]
    node_windows: dict[NodeId, NodeWindow]


@dataclass(slots=True)
class Node:
    """Represent a typed DAG node with timing and mapping metadata."""

    task_id: TaskId
    node_id: NodeId
    node_type: NodeType
    execution_time: int
    reconfiguration_time: int = 0
    bitstream: BitstreamId | None = None
    mapped_resource: ResourceId | None = None
    predecessors: set[NodeId] = field(default_factory=set)
    successors: set[NodeId] = field(default_factory=set)
    minimum_execution_time: int | None = None
    minimum_reconfiguration_time: int | None = None

    def minimum_occupancy_time(self) -> int:
        """Necessary work lower bound, distinct from upper processing demand."""
        execution = self.execution_time if self.minimum_execution_time is None else self.minimum_execution_time
        rec = self.reconfiguration_time if self.minimum_reconfiguration_time is None else self.minimum_reconfiguration_time
        if not 0 <= execution <= self.execution_time or not 0 <= rec <= self.reconfiguration_time:
            raise ValueError('Node duration bounds are inconsistent')
        return execution + (rec if self.is_fpga() else 0)

    def is_cpu(self) -> bool:
        """Return whether this node executes on a CPU resource."""
        # 已检查

        return self.node_type is NodeType.CPU

    def is_fpga(self) -> bool:
        """Return whether this node executes on an FPGA RP resource."""

        return self.node_type is NodeType.FPGA

    def occupancy_time(self) -> int:
        """Return the full resource occupancy time of this node."""

        if self.is_fpga():
            return self.reconfiguration_time + self.execution_time
        return self.execution_time

    def node_work(self) -> float:
        """Return the scheduling work weight c(v) of this node.

        CPU node:  c(v) = e(v)
        FPGA node: c(v) = r(v) + e(v)
        """
        return float(self.occupancy_time())


@dataclass(slots=True)
class Task:
    """Represent a hard or soft DAG task with lightweight helper accessors."""

    task_id: TaskId
    criticality: Criticality
    period: int
    nodes: dict[NodeId, Node]
    deadline: int | None = None
    phase: int = 0
    priority: int | None = None
    max_active_jobs: int | None = None
    static_analysis: TaskStaticAnalysis | None = None

    def is_hard(self) -> bool:
        """Return whether this task is a hard real-time task."""

        return self.criticality is Criticality.HARD

    def is_soft(self) -> bool:
        """Return whether this task is a soft real-time task."""

        return self.criticality is Criticality.SOFT

    def fpga_nodes(self) -> list[Node]:
        """Return all FPGA nodes in this task."""

        return [node for node in self.nodes.values() if node.is_fpga()]

    def cpu_nodes(self) -> list[Node]:
        """Return all CPU nodes in this task."""

        return [node for node in self.nodes.values() if node.is_cpu()]

    def source_nodes(self) -> list[Node]:
        """Return nodes with no predecessors."""

        return [node for node in self.nodes.values() if not node.predecessors]

    def sink_nodes(self) -> list[Node]:
        """Return nodes with no successors."""

        return [node for node in self.nodes.values() if not node.successors]

    def predecessor_ids(self, node_id: NodeId) -> set[NodeId]:
        """Return the predecessor id set of the given node."""

        return set(self.nodes[node_id].predecessors)

    def successor_ids(self, node_id: NodeId) -> set[NodeId]:
        """Return the successor id set of the given node."""

        return set(self.nodes[node_id].successors)

    def predecessor_count(self, node_id: NodeId) -> int:
        """Return the predecessor count of the given node."""

        return len(self.nodes[node_id].predecessors)

    def edge_set(self) -> set[tuple[NodeId, NodeId]]:
        """Return the DAG edge set derived from node successor relations."""

        edges: set[tuple[NodeId, NodeId]] = set()
        for node in self.nodes.values():
            for successor_id in node.successors:
                edges.add((node.node_id, successor_id))
        return edges

    def source_node_ids(self) -> list[NodeId]:
        """Return node ids with no predecessors."""

        return [node.node_id for node in self.source_nodes()]

    def sink_node_ids(self) -> list[NodeId]:
        """Return node ids with no successors."""

        return [node.node_id for node in self.sink_nodes()]

    def topological_order(self) -> list[NodeId]:
        """Return a topological order of the DAG using Kahn's algorithm."""

        in_degree = {node_id: len(node.predecessors) for node_id, node in self.nodes.items()}
        ready = deque(sorted(node_id for node_id, degree in in_degree.items() if degree == 0))
        order: list[NodeId] = []

        while ready:
            node_id = ready.popleft()
            order.append(node_id)

            for successor_id in sorted(self.nodes[node_id].successors):
                in_degree[successor_id] -= 1
                if in_degree[successor_id] == 0:
                    ready.append(successor_id)

        if len(order) != len(self.nodes):
            raise ValueError("Task DAG contains a cycle.")

        return order

    def validate_dag(self) -> None:
        """Validate node references, edge consistency, and acyclicity."""

        node_ids = set(self.nodes.keys())

        for node_id, node in self.nodes.items():
            if node.node_id != node_id:
                raise ValueError(f"Node key {node_id} does not match node.node_id {node.node_id}.")

            for predecessor_id in node.predecessors:
                if predecessor_id not in node_ids:
                    raise ValueError(f"Node {node_id} references missing predecessor {predecessor_id}.")
                predecessor = self.nodes[predecessor_id]
                if node_id not in predecessor.successors:
                    raise ValueError(
                        f"Inconsistent edge relation: {predecessor_id} -> {node_id} missing in successors."
                    )

            for successor_id in node.successors:
                if successor_id not in node_ids:
                    raise ValueError(f"Node {node_id} references missing successor {successor_id}.")
                successor = self.nodes[successor_id]
                if node_id not in successor.predecessors:
                    raise ValueError(
                        f"Inconsistent edge relation: {node_id} -> {successor_id} missing in predecessors."
                    )

        self.topological_order()

    def _require_deadline(self) -> int:
        """Return the task deadline or raise if it is missing."""

        if self.deadline is None:
            raise ValueError(f"Task {self.task_id} must define a deadline for static DAG analysis.")
        return self.deadline

    def _require_mapped_resource(self, node_id: NodeId) -> ResourceId:
        """Return the mapped resource of one node or raise if it is missing."""

        mapped_resource = self.nodes[node_id].mapped_resource
        if mapped_resource is None:
            raise ValueError(f"Node {self.task_id}:{node_id} is missing mapped_resource.")
        return mapped_resource

    def enumerate_source_to_sink_paths(self) -> list[Path]:
        """Enumerate all complete source-to-sink DAG paths of this task."""

        self.validate_dag()
        paths: list[Path] = []
        sink_ids = set(self.sink_node_ids())

        def dfs(node_id: NodeId, prefix: list[NodeId]) -> None:
            prefix.append(node_id)
            if node_id in sink_ids:
                paths.append(tuple(prefix))
                prefix.pop()
                return

            for successor_id in sorted(self.successor_ids(node_id)):
                dfs(successor_id, prefix)
            prefix.pop()

        for source_id in sorted(self.source_node_ids()):
            dfs(source_id, [])

        return paths

    def path_length(self, path: Path) -> float:
        """Return the full occupancy length of one complete path."""

        return float(sum(self.nodes[node_id].occupancy_time() for node_id in path))

    def path_resource_set(self, path: Path) -> frozenset[ResourceId]:
        """Return the mapped CPU/RP resource set used by a path."""

        return frozenset(self._require_mapped_resource(node_id) for node_id in path)

    def path_fpga_resource_set(self, path: Path) -> frozenset[ResourceId]:
        """Return the mapped FPGA RP set used by a path."""

        return frozenset(
            self._require_mapped_resource(node_id)
            for node_id in path
            if self.nodes[node_id].is_fpga()
        )

    def path_fpga_node_ids(self, path: Path) -> frozenset[NodeId]:
        """Return the FPGA node-id set of a path."""

        return frozenset(node_id for node_id in path if self.nodes[node_id].is_fpga())

    def compute_est(self) -> dict[NodeId, float]:
        """Compute earliest-start lower bounds using necessary minimum work."""

        self.validate_dag()
        est: dict[NodeId, float] = {}
        for node_id in self.topological_order():
            predecessors = self.predecessor_ids(node_id)
            if not predecessors:
                est[node_id] = 0.0
                continue
            est[node_id] = max(
                est[predecessor_id] + self.nodes[predecessor_id].minimum_occupancy_time()
                for predecessor_id in predecessors
            )
        return est

    def compute_lb(self) -> dict[NodeId, float]:
        """Compute longest necessary minimum-work suffixes, including the node."""

        self.validate_dag()
        topo_order = self.topological_order()
        lb: dict[NodeId, float] = {}

        for node_id in reversed(topo_order):
            node = self.nodes[node_id]
            successors = self.successor_ids(node_id)
            if not successors:
                lb[node_id] = float(node.minimum_occupancy_time())
            else:
                lb[node_id] = float(node.minimum_occupancy_time()) + max(
                    lb[successor_id] for successor_id in successors
                )

        return lb

    def compute_lst(self) -> dict[NodeId, float]:
        """Compute latest-start-time values in the deadline window."""

        deadline = float(self._require_deadline())
        lb = self.compute_lb()
        return {node_id: deadline - lower_bound for node_id, lower_bound in lb.items()}

    def compute_node_windows(self) -> dict[NodeId, NodeWindow]:
        """Compute start, occupancy, and Rec windows for all task nodes."""

        est = self.compute_est()
        lst = self.compute_lst()
        windows: dict[NodeId, NodeWindow] = {}

        for node_id, node in self.nodes.items():
            occupancy = float(node.occupancy_time())
            rec_start: float | None = None
            rec_end: float | None = None
            if node.is_fpga():
                rec_start = est[node_id]
                rec_end = lst[node_id] + float(node.reconfiguration_time)

            windows[node_id] = NodeWindow(
                est=est[node_id],
                lst=lst[node_id],
                occupancy_start=est[node_id],
                occupancy_end=lst[node_id] + occupancy,
                rec_start=rec_start,
                rec_end=rec_end,
            )

        return windows

    def build_static_analysis(self) -> TaskStaticAnalysis:
        """Build and store all static DAG analysis derived from this task.

        The cached ``TaskStaticAnalysis`` depends on DAG predecessors,
        successors, node type, execution time, reconfiguration time, mapped
        resource, and task deadline. If any of those inputs changes, callers
        must rebuild the cache explicitly by calling this method again.
        """

        self.validate_dag()
        self._require_deadline()
        for node_id in self.nodes:
            self._require_mapped_resource(node_id)

        enumerated_paths = self.enumerate_source_to_sink_paths()
        path_analyses = {
            path_id: PathStaticAnalysis(
                path_id=path_id,
                nodes=path,
                resources=self.path_resource_set(path),
                fpga_resources=self.path_fpga_resource_set(path),
                fpga_nodes=self.path_fpga_node_ids(path),
            )
            for path_id, path in enumerate(enumerated_paths)
        }

        analysis = TaskStaticAnalysis(
            paths=path_analyses,
            est=self.compute_est(),
            lb=self.compute_lb(),
            lst=self.compute_lst(),
            node_windows=self.compute_node_windows(),
        )
        self.static_analysis = analysis
        return analysis

    def require_static_analysis(self) -> TaskStaticAnalysis:
        """Return cached static analysis or raise if it has not been built."""

        if self.static_analysis is None:
            raise ValueError(
                f"Task {self.task_id} static analysis has not been built. "
                "Call task.build_static_analysis() after timing and mapping are finalized."
            )
        return self.static_analysis

    def path_analysis(self, path_id: PathId) -> PathStaticAnalysis:
        """Return cached static analysis for one path id."""

        analysis = self.require_static_analysis()
        try:
            return analysis.paths[path_id]
        except KeyError as exc:
            raise KeyError(f"Task {self.task_id} does not contain path_id {path_id}.") from exc

    def total_work(self) -> float:
        """Return the sum of node_work() across all DAG nodes of this task."""
        total = sum(node.node_work() for node in self.nodes.values())
        if total <= 0:
            raise ValueError(
                f"Soft task {self.task_id} has total job work <= 0; "
                "all nodes must have positive execution time."
            )
        return total


@dataclass(slots=True)
class NodeInstance:
    """Represent one concrete node instance belonging to a released job."""

    task_id: TaskId
    job_id: int
    node_id: NodeId
    criticality: Criticality
    node_type: NodeType
    remaining_time: int
    started: bool = False
    completed: bool = False

    def key(self) -> tuple[TaskId, int, NodeId]:
        """Return a stable composite key for this node instance."""

        return (self.task_id, self.job_id, self.node_id)


@dataclass(slots=True)
class Job:
    """Represent one released hard or soft DAG job and its node instances."""

    task_id: TaskId
    job_id: int
    criticality: Criticality
    release_time: int
    absolute_deadline: int | None
    node_instances: dict[NodeId, NodeInstance]
    remaining_pred_count: dict[NodeId, int]
    completed_node_count: int = 0
    path_slack: dict[PathId, float] = field(default_factory=dict)
    dropped: bool = False
    completed: bool = False

    @classmethod
    def from_task(
        cls,
        task: Task,
        job_id: int,
        release_time: int,
        path_slack_template: dict[PathId, float] | None = None,
    ) -> "Job":
        """Create a job instance directly from a task DAG definition."""
        # 已检查（硬实时任务版）

        task.validate_dag()

        if task.is_hard():
            if task.deadline is None:
                raise ValueError("Hard tasks must define a deadline before creating a job.")
            absolute_deadline: int | None = release_time + task.deadline
        else:
            absolute_deadline = None

        node_instances = {
            node_id: NodeInstance(
                task_id=task.task_id,
                job_id=job_id,
                node_id=node.node_id,
                criticality=task.criticality,
                node_type=node.node_type,
                remaining_time=node.execution_time,
            )
            for node_id, node in task.nodes.items()
        }
        remaining_pred_count = {
            node_id: len(node.predecessors) for node_id, node in task.nodes.items()
        }

        return cls(
            task_id=task.task_id,
            job_id=job_id,
            criticality=task.criticality,
            release_time=release_time,
            absolute_deadline=absolute_deadline,
            node_instances=node_instances,
            remaining_pred_count=remaining_pred_count,
            completed_node_count=0,
            path_slack={} if path_slack_template is None else dict(path_slack_template),
            dropped=False,
            completed=False,
        )

    def ready_node_ids(self) -> list[NodeId]:
        """Return node ids whose predecessors are all satisfied and not completed."""

        ready_nodes: list[NodeId] = []
        for node_id, remaining_count in self.remaining_pred_count.items():
            node_instance = self.node_instances.get(node_id)
            if node_instance is None:
                continue
            if remaining_count == 0 and not node_instance.completed:
                ready_nodes.append(node_id)
        return ready_nodes

    def mark_node_completed(self, node_id: NodeId) -> None:
        """Mark a node instance as completed and increment the completed counter."""
        # 已检查

        node_instance = self.node_instances[node_id]
        if node_instance.completed:
            return
        node_instance.completed = True
        node_instance.started = True
        node_instance.remaining_time = 0
        self.completed_node_count += 1

    def is_complete(self, total_node_count: int | None = None) -> bool:
        """Return whether this job has completed all expected node instances."""

        if self.completed:
            return True
        if total_node_count is None:
            total_node_count = len(self.node_instances)
        return self.completed_node_count >= total_node_count
