"""Define the runtime state containers corresponding to \\(\\Sigma(t)\\).

This module only provides foundational runtime data structures and small helper
methods. It intentionally leaves hard schedule internals, admission logic, and
runtime state-machine algorithms to later modules.
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass, field
from enum import Enum
from typing import Iterator

from src.hard_schedule import HardSchedule
from src.model import BitstreamId, NodeId, ResourceId, TaskId
from src.soft_schedule import SoftCPUReadyEntry, SoftFPGASchedule, SoftNodeInstanceRef


SoftReadyQueueKey = tuple[TaskId, NodeId]


@dataclass(slots=True)
class ActiveSoftJob:
    """Store only mutable runtime state of one active soft job."""

    task_id: TaskId
    job_id: int
    release_time: int
    remaining_pred_count: dict[NodeId, int]
    completed_node_count: int = 0
    completed_node_ids: set[NodeId] = field(default_factory=set)
    dropped: bool = False
    completed: bool = False

    def __post_init__(self) -> None:
        """Validate lightweight active-soft-job state."""

        if self.job_id <= 0:
            raise ValueError("ActiveSoftJob job_id must be positive.")
        if self.completed_node_count < 0:
            raise ValueError("ActiveSoftJob completed_node_count must be non-negative.")
        if any(remaining_count < 0 for remaining_count in self.remaining_pred_count.values()):
            raise ValueError("ActiveSoftJob remaining_pred_count values must be non-negative.")

    def mark_node_completed(
        self,
        *,
        node_id: NodeId,
        successor_ids: set[NodeId] | list[NodeId],
    ) -> list[NodeId]:
        """Update successor predecessor counts after one node completes."""
        # 已检查

        if node_id in self.completed_node_ids:
            raise ValueError(
                f"ActiveSoftJob node_id {node_id} has already been marked completed."
            )
        self.completed_node_ids.add(node_id)
        self.completed_node_count += 1
        newly_ready_successors: list[NodeId] = []
        for successor_id in sorted(successor_ids):
            if successor_id not in self.remaining_pred_count:
                raise KeyError(f"ActiveSoftJob is missing successor node_id {successor_id}.")
            self.remaining_pred_count[successor_id] -= 1
            if self.remaining_pred_count[successor_id] < 0:
                raise ValueError(
                    f"ActiveSoftJob remaining_pred_count[{successor_id}] became negative."
                )
            if self.remaining_pred_count[successor_id] == 0:
                newly_ready_successors.append(successor_id)
        return newly_ready_successors

    def is_complete(self, total_node_count: int) -> bool:
        """Return whether this active soft job has completed all nodes."""
        # 已检查

        return self.completed or self.completed_node_count >= total_node_count


class ExecutionKind(Enum):
    """Enumerate execution reference categories tracked by runtime state."""

    HARD_NODE = "hard_node"
    SOFT_NODE = "soft_node"
    SOFT_BATCH = "soft_batch"


@dataclass(slots=True, frozen=True)
class ExecutionRef:
    """Reference one active hard node, soft node, or soft FPGA batch."""

    kind: ExecutionKind
    task_id: TaskId | None = None
    job_id: int | None = None
    node_id: int | None = None
    batch_id: int | None = None

    def __post_init__(self) -> None:
        """Validate per-kind field combinations."""

        if self.kind in {ExecutionKind.HARD_NODE, ExecutionKind.SOFT_NODE}:
            if self.task_id is None or self.job_id is None or self.node_id is None:
                raise ValueError(f"{self.kind.value} execution ref requires task_id, job_id, and node_id.")
            if self.batch_id is not None:
                raise ValueError(f"{self.kind.value} execution ref must not carry batch_id.")
            return

        if self.kind is ExecutionKind.SOFT_BATCH:
            if self.batch_id is None:
                raise ValueError("soft_batch execution ref requires batch_id.")
            if any(value is not None for value in (self.task_id, self.job_id, self.node_id)):
                raise ValueError("soft_batch execution ref must not carry task_id, job_id, or node_id.")
            return

        raise ValueError(f"Unsupported execution ref kind: {self.kind}.")

    @classmethod
    def hard_node(cls, task_id: TaskId, job_id: int, node_id: NodeId) -> "ExecutionRef":
        """Build one hard-node execution reference."""
        # 已检查

        return cls(kind=ExecutionKind.HARD_NODE, task_id=task_id, job_id=job_id, node_id=node_id)

    @classmethod
    def soft_node(cls, task_id: TaskId, job_id: int, node_id: NodeId) -> "ExecutionRef":
        """Build one soft-node execution reference."""

        return cls(kind=ExecutionKind.SOFT_NODE, task_id=task_id, job_id=job_id, node_id=node_id)

    @classmethod
    def soft_batch(cls, batch_id: int) -> "ExecutionRef":
        """Build one soft-batch execution reference."""
        # 已检查

        return cls(kind=ExecutionKind.SOFT_BATCH, batch_id=batch_id)

@dataclass(slots=True)
class RuntimeState:
    """Represent the explicit runtime state variables used by the simulator."""

    time: int = 0
    hard_schedule: HardSchedule | None = None
    soft_fpga_schedule: SoftFPGASchedule = field(default_factory=SoftFPGASchedule)
    active_soft_jobs: dict[TaskId, dict[int, ActiveSoftJob]] = field(default_factory=dict)
    next_soft_job_ids: dict[TaskId, int] = field(default_factory=dict)
    soft_cpu_ready_queues: dict[SoftReadyQueueKey, deque[SoftCPUReadyEntry]] = field(default_factory=dict)
    soft_fpga_ready_queues: dict[SoftReadyQueueKey, deque[SoftNodeInstanceRef]] = field(default_factory=dict)
    soft_fpga_enqueue_times: dict[tuple[TaskId, int, NodeId], int] = field(default_factory=dict)
    resource_executions: dict[ResourceId, ExecutionRef | SoftCPUReadyEntry | None] = field(default_factory=dict)
    rec_execution: ExecutionRef | None = None
    rp_state: dict[ResourceId, BitstreamId | None] = field(default_factory=dict)
    next_batch_id: int = 1
    latest_valid_release_times: dict[TaskId, int | None] = field(default_factory=dict)
    unified_admission: bool = False
    soft_npu_ready_queues: dict = field(default_factory=dict)
    active_soft_npu: dict = field(default_factory=dict)
    future_path_reservations: dict = field(default_factory=dict)
    unified_admission_ledger: list = field(default_factory=list)
    base_path_slacks: dict = field(default_factory=dict)
    npu_action_history: list = field(default_factory=list)
    # Optional model-feedback certificate. None preserves the frozen protocol.
    admission_guard: object | None = field(default=None, repr=False)
    planning_task_provider: object | None = field(default=None, repr=False)
    admission_diagnostics: dict | None = field(default=None, repr=False)

    def enqueue_soft_npu_node(self, node_ref):
        key=(node_ref.task_id,node_ref.node_id)
        queue=self.soft_npu_ready_queues[key]
        if node_ref in queue:
            raise ValueError('Duplicate Soft NPU enqueue')
        index=next((index for index,value in enumerate(queue) if value.job_id>node_ref.job_id),len(queue))
        queue.insert(index,node_ref)

    def is_resource_idle(self, resource_id: ResourceId) -> bool:
        """Return whether the given CPU or RP is currently idle."""

        return self.resource_executions.get(resource_id) is None

    def is_rec_idle(self) -> bool:
        """Return whether the Rec port is currently idle."""

        return self.rec_execution is None

    def active_soft_job_count(self, task_id: TaskId) -> int:
        """Return the number of active soft jobs for one task."""

        return len(self.active_soft_jobs.get(task_id, {}))

    def add_active_soft_job(self, job: ActiveSoftJob) -> None:
        """Insert one active soft job into the runtime state."""
        # 已检查

        if job.task_id not in self.next_soft_job_ids:
            raise ValueError(f"Soft task {job.task_id} has not been registered in next_soft_job_ids.")
        task_jobs = self.active_soft_jobs.setdefault(job.task_id, {})
        if job.job_id in task_jobs:
            raise ValueError(f"Active soft job {job.task_id}:{job.job_id} already exists.")
        task_jobs[job.job_id] = job

    def remove_active_soft_job(self, task_id: TaskId, job_id: int) -> ActiveSoftJob | None:
        """Remove one active soft job from the runtime state if present."""

        task_jobs = self.active_soft_jobs.get(task_id)
        if task_jobs is None:
            return None
        return task_jobs.pop(job_id, None)

    def get_active_soft_job(self, task_id: TaskId, job_id: int) -> ActiveSoftJob:
        """Return one active soft job or raise if missing."""
        # 已检查

        try:
            return self.active_soft_jobs[task_id][job_id]
        except KeyError as exc:
            raise KeyError(f"Active soft job {task_id}:{job_id} does not exist.") from exc

    def iter_active_soft_jobs(self) -> Iterator[ActiveSoftJob]:
        """Iterate over active soft jobs in stable key order."""

        for task_id in sorted(self.active_soft_jobs):
            for job_id in sorted(self.active_soft_jobs[task_id]):
                yield self.active_soft_jobs[task_id][job_id]

    def allocate_next_soft_job_id(self, task_id: TaskId) -> int:
        """Allocate and advance the next soft job id for one soft task."""
        # 已检查

        if task_id not in self.next_soft_job_ids:
            raise KeyError(f"Soft task {task_id} is missing from next_soft_job_ids.")
        job_id = self.next_soft_job_ids[task_id]
        self.next_soft_job_ids[task_id] += 1
        return job_id

    def allocate_next_batch_id(self) -> int:
        """Allocate and advance the next soft FPGA batch id."""
        # 已检查

        batch_id = self.next_batch_id
        self.next_batch_id += 1
        return batch_id

    def enqueue_soft_cpu_node(self, entry: SoftCPUReadyEntry) -> None:
        """Append one soft CPU ready entry into its preinitialized ready queue."""
        # 已检查

        queue_key = (entry.node.task_id, entry.node.node_id)
        if queue_key not in self.soft_cpu_ready_queues:
            raise KeyError(f"Soft CPU ready queue key {queue_key} has not been initialized.")
        try:
            self.active_soft_jobs[entry.node.task_id][entry.node.job_id]
        except KeyError as exc:
            raise KeyError(
                f"Active soft job {entry.node.task_id}:{entry.node.job_id} does not exist."
            ) from exc
        queue = self.soft_cpu_ready_queues[queue_key]
        if any(queued_entry.node == entry.node for queued_entry in queue):
            raise ValueError(f"Soft CPU node instance {entry.node} is already queued.")
        insert_index = len(queue)
        for index, queued_entry in enumerate(queue):
            if entry.node.job_id < queued_entry.node.job_id:
                insert_index = index
                break
        queue.insert(insert_index, entry)

    def enqueue_soft_fpga_node(self, node_ref: SoftNodeInstanceRef) -> None:
        """Append one soft FPGA node reference into its preinitialized ready queue."""
        # 已检查

        queue_key = (node_ref.task_id, node_ref.node_id)
        if queue_key not in self.soft_fpga_ready_queues:
            raise KeyError(f"Soft FPGA ready queue key {queue_key} has not been initialized.")
        try:
            self.active_soft_jobs[node_ref.task_id][node_ref.job_id]
        except KeyError as exc:
            raise KeyError(f"Active soft job {node_ref.task_id}:{node_ref.job_id} does not exist.") from exc
        queue = self.soft_fpga_ready_queues[queue_key]
        if any(queued_ref == node_ref for queued_ref in queue):
            raise ValueError(f"Soft FPGA node instance {node_ref} is already queued.")
        insert_index = len(queue)
        for index, queued_ref in enumerate(queue):
            if node_ref.job_id < queued_ref.job_id:
                insert_index = index
                break
        queue.insert(insert_index, node_ref)
        node_key = (node_ref.task_id, node_ref.job_id, node_ref.node_id)
        if node_key in self.soft_fpga_enqueue_times:
            raise ValueError(f"Soft FPGA enqueue time for node instance {node_ref} is already tracked.")
        self.soft_fpga_enqueue_times[node_key] = self.time

    def get_soft_fpga_enqueue_time(self, node_ref: SoftNodeInstanceRef) -> int:
        """Return the ready-enqueue time of one queued soft FPGA node instance."""

        node_key = (node_ref.task_id, node_ref.job_id, node_ref.node_id)
        try:
            return self.soft_fpga_enqueue_times[node_key]
        except KeyError as exc:
            raise KeyError(
                f"Soft FPGA enqueue time for node instance {node_ref} does not exist."
            ) from exc

    def peek_soft_fpga_prefix(
        self,
        task_id: TaskId,
        node_id: NodeId,
        length: int,
    ) -> tuple[SoftNodeInstanceRef, ...]:
        """Return a FIFO prefix from one soft FPGA ready queue without removing it."""

        if length <= 0:
            raise ValueError("peek_soft_fpga_prefix requires length > 0.")
        queue_key = (task_id, node_id)
        try:
            queue = self.soft_fpga_ready_queues[queue_key]
        except KeyError as exc:
            raise KeyError(f"Soft FPGA ready queue key {queue_key} has not been initialized.") from exc
        if len(queue) < length:
            raise ValueError(f"Soft FPGA ready queue {queue_key} contains fewer than {length} instances.")
        return tuple(queue[index] for index in range(length))

    def pop_soft_fpga_prefix(
        self,
        task_id: TaskId,
        node_id: NodeId,
        length: int,
    ) -> tuple[SoftNodeInstanceRef, ...]:
        """Remove and return a FIFO prefix from one soft FPGA ready queue."""

        instances = self.peek_soft_fpga_prefix(task_id=task_id, node_id=node_id, length=length)
        queue = self.soft_fpga_ready_queues[(task_id, node_id)]
        for _ in range(length):
            queue.popleft()
        for instance in instances:
            self.soft_fpga_enqueue_times.pop((instance.task_id, instance.job_id, instance.node_id), None)
        return instances

    def pop_soft_cpu_node(self, task_id: TaskId, node_id: NodeId) -> SoftCPUReadyEntry:
        """Remove and return the FIFO head of one soft CPU ready queue."""

        queue_key = (task_id, node_id)
        try:
            queue = self.soft_cpu_ready_queues[queue_key]
        except KeyError as exc:
            raise KeyError(f"Soft CPU ready queue key {queue_key} has not been initialized.") from exc
        if not queue:
            raise IndexError(f"Soft CPU ready queue {queue_key} is empty.")
        return queue.popleft()
