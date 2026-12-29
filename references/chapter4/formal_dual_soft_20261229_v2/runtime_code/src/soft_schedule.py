"""Define soft runtime lightweight references and FPGA schedule containers."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Iterator

from src.model import BatchId, Node, NodeId, NodeInstance, NodeType, ResourceId, TaskId


@dataclass(slots=True, frozen=True)
class SoftNodeInstanceRef:
    """Store a stable reference to one soft node instance."""

    task_id: TaskId
    job_id: int
    node_id: NodeId

    @classmethod
    def from_instance(cls, node_instance: NodeInstance) -> "SoftNodeInstanceRef":
        """Build a stable reference from one node instance."""

        return cls(
            task_id=node_instance.task_id,
            job_id=node_instance.job_id,
            node_id=node_instance.node_id,
        )


@dataclass(slots=True)
class SoftCPUReadyEntry:
    """Store one ready soft CPU node instance and its remaining execution time."""

    node: SoftNodeInstanceRef
    remaining_time: int

    def __post_init__(self) -> None:
        """Validate CPU ready-entry timing."""

        if self.remaining_time <= 0:
            raise ValueError("SoftCPUReadyEntry remaining_time must be positive.")

    def consume_one_unit(self) -> bool:
        """Consume one unit of execution time and report whether the node finished."""
        # 已检查

        if self.remaining_time <= 0:
            raise ValueError("SoftCPUReadyEntry cannot consume from non-positive remaining_time.")
        self.remaining_time -= 1
        return self.remaining_time == 0


@dataclass(slots=True, frozen=True)
class SoftCPUActionCandidate:
    """Pair one idle CPU resource with a soft CPU ready-queue head.

    Represents a single schedulable action: assign the head of a soft CPU ready
    queue to an idle CPU. The policy layer selects which candidates to execute
    (at most one per CPU, at most one per node-instance).
    """

    cpu_id: ResourceId
    ready_entry: SoftCPUReadyEntry


def _validate_soft_batch_instances(
    *,
    task_id: TaskId,
    node_id: NodeId,
    instances: tuple[SoftNodeInstanceRef, ...],
) -> None:
    """Validate one batch instance tuple shared by candidates and submitted batches."""

    if not instances:
        raise ValueError("Soft FPGA batch instances must be non-empty.")

    seen_instance_keys: set[tuple[TaskId, int, NodeId]] = set()
    for instance in instances:
        if instance.task_id != task_id:
            raise ValueError("Soft FPGA batch instance task_id must match batch task_id.")
        if instance.node_id != node_id:
            raise ValueError("Soft FPGA batch instance node_id must match batch node_id.")
        instance_key = (instance.task_id, instance.job_id, instance.node_id)
        if instance_key in seen_instance_keys:
            raise ValueError("Soft FPGA batch instances must not contain duplicates.")
        seen_instance_keys.add(instance_key)


@dataclass(slots=True, frozen=True)
class SoftFPGABatchCandidate:
    """Store one not-yet-submitted soft FPGA batch candidate."""

    task_id: TaskId
    node_id: NodeId
    target_rp_id: ResourceId
    requires_reconfiguration: bool
    instances: tuple[SoftNodeInstanceRef, ...]

    def __post_init__(self) -> None:
        """Validate candidate structure."""

        _validate_soft_batch_instances(
            task_id=self.task_id,
            node_id=self.node_id,
            instances=self.instances,
        )

    @property
    def batch_size(self) -> int:
        """Return the number of FIFO instances in this candidate batch."""

        return len(self.instances)


@dataclass(slots=True, frozen=True)
class SoftFPGABatch:
    """Store one submitted soft FPGA batch in the runtime schedule."""

    batch_id: BatchId
    task_id: TaskId
    node_id: NodeId
    target_rp_id: ResourceId
    requires_reconfiguration: bool
    instances: tuple[SoftNodeInstanceRef, ...]
    submit_time: int
    config_end_time: int
    execution_end_time: int

    def __post_init__(self) -> None:
        """Validate submitted batch structure and timing."""

        if self.batch_id < 0:
            raise ValueError("Soft FPGA batch_id must be non-negative.")
        if not self.submit_time <= self.config_end_time <= self.execution_end_time:
            raise ValueError(
                "Soft FPGA batch requires submit_time <= config_end_time <= execution_end_time."
            )
        if not self.requires_reconfiguration and self.submit_time != self.config_end_time:
            raise ValueError(
                "Soft FPGA batch without reconfiguration must satisfy submit_time == config_end_time."
            )
        _validate_soft_batch_instances(
            task_id=self.task_id,
            node_id=self.node_id,
            instances=self.instances,
        )

    @property
    def batch_size(self) -> int:
        """Return the number of FIFO instances in this submitted batch."""

        return len(self.instances)

    @property
    def configuration_interval(self) -> tuple[int, int]:
        """Return the half-open configuration interval."""

        return (self.submit_time, self.config_end_time)

    @property
    def execution_interval(self) -> tuple[int, int]:
        """Return the half-open execution interval."""

        return (self.config_end_time, self.execution_end_time)

    @property
    def rp_occupancy_interval(self) -> tuple[int, int]:
        """Return the half-open RP occupancy interval."""

        return (self.submit_time, self.execution_end_time)

    @property
    def configuration_time(self) -> int:
        """Return the configuration time length."""

        return self.config_end_time - self.submit_time

    @property
    def execution_time(self) -> int:
        """Return the execution time length."""

        return self.execution_end_time - self.config_end_time

    @property
    def occupancy_time(self) -> int:
        """Return the full RP occupancy time length."""

        return self.execution_end_time - self.submit_time


def submit_batch_candidate(
    candidate: SoftFPGABatchCandidate,
    *,
    batch_id: BatchId,
    submit_time: int,
    node: Node,
) -> SoftFPGABatch:
    """Convert one candidate into one submitted batch with fixed absolute times."""
    # 已检查

    if node.node_type is not NodeType.FPGA:
        raise ValueError("submit_batch_candidate requires an FPGA node template.")
    if node.task_id != candidate.task_id:
        raise ValueError("submit_batch_candidate requires node.task_id == candidate.task_id.")
    if node.node_id != candidate.node_id:
        raise ValueError("submit_batch_candidate requires node.node_id == candidate.node_id.")
    if node.mapped_resource != candidate.target_rp_id:
        raise ValueError("submit_batch_candidate requires node.mapped_resource == candidate.target_rp_id.")

    configuration_time = node.reconfiguration_time if candidate.requires_reconfiguration else 0
    execution_time = candidate.batch_size * node.execution_time
    config_end_time = submit_time + configuration_time
    execution_end_time = config_end_time + execution_time
    return SoftFPGABatch(
        batch_id=batch_id,
        task_id=candidate.task_id,
        node_id=candidate.node_id,
        target_rp_id=candidate.target_rp_id,
        requires_reconfiguration=candidate.requires_reconfiguration,
        instances=candidate.instances,
        submit_time=submit_time,
        config_end_time=config_end_time,
        execution_end_time=execution_end_time,
    )


@dataclass(slots=True)
class SoftFPGASchedule:
    """Store submitted soft FPGA batches only."""

    batches: dict[BatchId, SoftFPGABatch] = field(default_factory=dict)

    def add_batch(self, batch: SoftFPGABatch) -> None:
        """Insert one submitted batch."""

        if batch.batch_id in self.batches:
            raise ValueError(f"SoftFPGASchedule already contains batch_id {batch.batch_id}.")
        self.batches[batch.batch_id] = batch

    def get_batch(self, batch_id: BatchId) -> SoftFPGABatch:
        """Return one submitted batch by id."""

        return self.batches[batch_id]

    def remove_batch(self, batch_id: BatchId) -> SoftFPGABatch:
        """Remove and return one submitted batch by id."""

        return self.batches.pop(batch_id)

    def __len__(self) -> int:
        """Return the number of submitted batches."""

        return len(self.batches)

    def __iter__(self) -> Iterator[SoftFPGABatch]:
        """Iterate over submitted batches ordered by ascending batch id."""

        for batch_id in sorted(self.batches):
            yield self.batches[batch_id]

    def batches_starting_at(self, time: int) -> list[SoftFPGABatch]:
        """Return batches whose submission starts at the given time."""

        return sorted(
            (batch for batch in self.batches.values() if batch.submit_time == time),
            key=lambda batch: (batch.submit_time, batch.batch_id),
        )

    def configurations_ending_at(self, time: int) -> list[SoftFPGABatch]:
        """Return batches whose configuration phase ends at the given time."""
        # 已检查

        return sorted(
            (batch for batch in self.batches.values() if batch.config_end_time == time),
            key=lambda batch: (batch.submit_time, batch.batch_id),
        )

    def batches_finishing_at(self, time: int) -> list[SoftFPGABatch]:
        """Return batches whose execution phase ends at the given time."""
        # 已检查

        return sorted(
            (batch for batch in self.batches.values() if batch.execution_end_time == time),
            key=lambda batch: (batch.submit_time, batch.batch_id),
        )

    def active_batches_at(self, time: int) -> list[SoftFPGABatch]:
        """Return batches active on their RPs at the given time."""
        # 已检查

        return sorted(
            (
                batch
                for batch in self.batches.values()
                if batch.submit_time <= time < batch.execution_end_time
            ),
            key=lambda batch: (batch.submit_time, batch.batch_id),
        )
