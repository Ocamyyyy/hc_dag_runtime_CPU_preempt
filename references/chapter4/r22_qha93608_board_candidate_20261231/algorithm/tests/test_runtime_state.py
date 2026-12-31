"""Tests for runtime-state containers."""

from collections import deque

import pytest

from src.model import Criticality, Node, NodeType, Task
from src.runtime import create_active_soft_job
from src.runtime_state import (
    ActiveSoftJob,
    ExecutionKind,
    ExecutionRef,
    RuntimeState,
)
from src.soft_schedule import SoftCPUReadyEntry, SoftFPGASchedule, SoftNodeInstanceRef


def _build_soft_task() -> Task:
    """Create one validated soft task template."""

    task = Task(
        task_id=3,
        criticality=Criticality.SOFT,
        period=20,
        phase=2,
        priority=None,
        deadline=None,
        max_active_jobs=3,
        nodes={
            0: Node(
                task_id=3,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=3,
                mapped_resource=None,
                successors={1},
            ),
            1: Node(
                task_id=3,
                node_id=1,
                node_type=NodeType.FPGA,
                execution_time=5,
                reconfiguration_time=2,
                mapped_resource=10,
                predecessors={0},
            ),
        },
    )
    task.validate_dag()
    return task


def test_execution_ref_validates_per_kind_fields() -> None:
    """Verify execution references support only the intended field combinations."""

    assert ExecutionRef.hard_node(0, 1, 2) == ExecutionRef(
        kind=ExecutionKind.HARD_NODE,
        task_id=0,
        job_id=1,
        node_id=2,
    )
    assert ExecutionRef.soft_node(3, 4, 5) == ExecutionRef(
        kind=ExecutionKind.SOFT_NODE,
        task_id=3,
        job_id=4,
        node_id=5,
    )
    assert ExecutionRef.soft_batch(6) == ExecutionRef(
        kind=ExecutionKind.SOFT_BATCH,
        batch_id=6,
    )

    with pytest.raises(ValueError, match="requires task_id, job_id, and node_id"):
        ExecutionRef(kind=ExecutionKind.HARD_NODE, task_id=0)
    with pytest.raises(ValueError, match="must not carry batch_id"):
        ExecutionRef(kind=ExecutionKind.SOFT_NODE, task_id=0, job_id=1, node_id=2, batch_id=3)
    with pytest.raises(ValueError, match="requires batch_id"):
        ExecutionRef(kind=ExecutionKind.SOFT_BATCH)


def test_runtime_state_container_defaults_are_empty() -> None:
    """Verify runtime-state container defaults stay empty and typed."""

    runtime_state = RuntimeState()

    assert runtime_state.time == 0
    assert runtime_state.hard_schedule is None
    assert isinstance(runtime_state.soft_fpga_schedule, SoftFPGASchedule)
    assert len(runtime_state.soft_fpga_schedule) == 0
    assert runtime_state.active_soft_jobs == {}
    assert runtime_state.next_soft_job_ids == {}
    assert runtime_state.soft_cpu_ready_queues == {}
    assert runtime_state.soft_fpga_ready_queues == {}
    assert runtime_state.resource_executions == {}
    assert runtime_state.rec_execution is None
    assert runtime_state.rp_state == {}
    assert runtime_state.next_batch_id == 1


def test_active_soft_job_helpers_update_predecessor_counts() -> None:
    """Verify ActiveSoftJob keeps only mutable job-level state."""

    active_job = ActiveSoftJob(
        task_id=3,
        job_id=1,
        release_time=2,
        remaining_pred_count={0: 0, 1: 1},
    )

    newly_ready = active_job.mark_node_completed(node_id=0, successor_ids={1})
    assert newly_ready == [1]
    assert active_job.completed_node_count == 1
    assert active_job.remaining_pred_count[1] == 0
    assert active_job.is_complete(total_node_count=2) is False

    active_job.mark_node_completed(node_id=1, successor_ids=[])
    assert active_job.is_complete(total_node_count=2) is True

    with pytest.raises(ValueError, match="must be positive"):
        ActiveSoftJob(task_id=3, job_id=0, release_time=2, remaining_pred_count={})
    with pytest.raises(ValueError, match="became negative"):
        ActiveSoftJob(task_id=3, job_id=1, release_time=2, remaining_pred_count={1: 0}).mark_node_completed(
            node_id=0,
            successor_ids={1},
        )


def test_runtime_state_job_and_queue_helpers() -> None:
    """Verify lightweight active soft jobs and ready queues operate with FIFO semantics."""

    runtime_state = RuntimeState(
        active_soft_jobs={3: {}},
        next_soft_job_ids={3: 1},
        soft_cpu_ready_queues={(3, 0): deque()},
        soft_fpga_ready_queues={(3, 1): deque()},
    )
    task = _build_soft_task()
    job = create_active_soft_job(
        task=task,
        job_id=runtime_state.allocate_next_soft_job_id(task.task_id),
        release_time=2,
    )

    runtime_state.add_active_soft_job(job)
    assert runtime_state.active_soft_job_count(task.task_id) == 1
    assert runtime_state.get_active_soft_job(task.task_id, job.job_id) is job
    assert list(runtime_state.iter_active_soft_jobs()) == [job]
    assert runtime_state.next_soft_job_ids[task.task_id] == 2

    cpu_entry = SoftCPUReadyEntry(
        node=SoftNodeInstanceRef(task_id=task.task_id, job_id=job.job_id, node_id=0),
        remaining_time=task.nodes[0].execution_time,
    )
    fpga_ref = SoftNodeInstanceRef(task_id=task.task_id, job_id=job.job_id, node_id=1)
    runtime_state.enqueue_soft_cpu_node(cpu_entry)
    runtime_state.enqueue_soft_fpga_node(fpga_ref)
    assert runtime_state.peek_soft_fpga_prefix(task.task_id, 1, 1) == (fpga_ref,)
    assert runtime_state.pop_soft_cpu_node(task.task_id, 0) is cpu_entry
    assert runtime_state.pop_soft_fpga_prefix(task.task_id, 1, 1) == (fpga_ref,)
    assert runtime_state.allocate_next_batch_id() == 1
    assert runtime_state.next_batch_id == 2
    assert runtime_state.remove_active_soft_job(task.task_id, job.job_id) is job
    assert runtime_state.active_soft_jobs == {task.task_id: {}}


def test_soft_cpu_ready_queue_keeps_instances_sorted_by_job_id() -> None:
    """Verify each soft CPU node queue stays ordered by ascending instance id."""

    runtime_state = RuntimeState(
        active_soft_jobs={3: {}},
        next_soft_job_ids={3: 1},
        soft_cpu_ready_queues={(3, 0): deque()},
        soft_fpga_ready_queues={(3, 1): deque()},
    )
    task = _build_soft_task()
    for job_id in (3, 1, 2):
        runtime_state.add_active_soft_job(
            create_active_soft_job(task=task, job_id=job_id, release_time=job_id)
        )
        runtime_state.enqueue_soft_cpu_node(
            SoftCPUReadyEntry(
                node=SoftNodeInstanceRef(task_id=3, job_id=job_id, node_id=0),
                remaining_time=task.nodes[0].execution_time,
            )
        )

    queue = runtime_state.soft_cpu_ready_queues[(3, 0)]
    assert [entry.node.job_id for entry in queue] == [1, 2, 3]


def test_soft_fpga_ready_queue_keeps_instances_sorted_by_job_id() -> None:
    """Verify each soft FPGA node queue stays ordered by ascending instance id."""

    runtime_state = RuntimeState(
        active_soft_jobs={3: {}},
        next_soft_job_ids={3: 1},
        soft_cpu_ready_queues={(3, 0): deque()},
        soft_fpga_ready_queues={(3, 1): deque()},
    )
    task = _build_soft_task()
    for job_id in (3, 1, 2):
        runtime_state.add_active_soft_job(
            create_active_soft_job(task=task, job_id=job_id, release_time=job_id)
        )
        runtime_state.enqueue_soft_fpga_node(
            SoftNodeInstanceRef(task_id=3, job_id=job_id, node_id=1)
        )

    queue = runtime_state.soft_fpga_ready_queues[(3, 1)]
    assert [entry.job_id for entry in queue] == [1, 2, 3]


def test_runtime_state_rejects_invalid_soft_queue_usage() -> None:
    """Verify queue helpers reject duplicates, missing jobs, and undersized prefixes."""

    runtime_state = RuntimeState(
        active_soft_jobs={3: {}},
        next_soft_job_ids={3: 1},
        soft_cpu_ready_queues={(3, 0): deque()},
        soft_fpga_ready_queues={(3, 1): deque()},
    )
    soft_job = create_active_soft_job(task=_build_soft_task(), job_id=1, release_time=2)
    runtime_state.add_active_soft_job(soft_job)
    fpga_ref = SoftNodeInstanceRef(task_id=3, job_id=1, node_id=1)

    runtime_state.enqueue_soft_fpga_node(fpga_ref)
    with pytest.raises(ValueError, match="already queued"):
        runtime_state.enqueue_soft_fpga_node(fpga_ref)
    with pytest.raises(ValueError, match="fewer than 2"):
        runtime_state.peek_soft_fpga_prefix(3, 1, 2)
    with pytest.raises(KeyError, match="does not exist"):
        runtime_state.enqueue_soft_cpu_node(
            SoftCPUReadyEntry(
                node=SoftNodeInstanceRef(task_id=3, job_id=99, node_id=0),
                remaining_time=1,
            )
        )
    with pytest.raises(ValueError, match="already exists"):
        runtime_state.add_active_soft_job(soft_job)
    with pytest.raises(ValueError, match="has not been registered"):
        runtime_state.add_active_soft_job(
            ActiveSoftJob(task_id=99, job_id=1, release_time=0, remaining_pred_count={})
        )
    with pytest.raises(IndexError, match="is empty"):
        runtime_state.pop_soft_cpu_node(3, 0)
