"""Generate soft scheduling action candidates for the online scheduling stage.

Responsibilities:
- `generate_soft_cpu_action_candidates`: enumerate all (idle-CPU, queue-head) pairs
  that are valid soft CPU actions at the current time (fully implemented).
- `generate_safe_soft_fpga_batch_candidates`: enumerate all hard-safe soft FPGA batch
  candidates according to the paper's admission algorithm (fully implemented).

Neither function may modify the RuntimeState or any queue; both are pure analysis
functions that only read the current state.

Admission algorithm reference:
    §基于硬实时调度窗口的软实时 FPGA batch 接纳
    Algorithm: 生成 hard-safe soft FPGA batch 候选集合
"""

from __future__ import annotations

from dataclasses import dataclass

from src.model import Job, NodeId, NodeType, PathId, ResourceId, Task, TaskId
from src.platform import Platform
from src.runtime_state import RuntimeState
from src.soft_schedule import SoftCPUActionCandidate, SoftCPUReadyEntry, SoftFPGABatchCandidate


# ── internal data structure ───────────────────────────────────────────────────


@dataclass(slots=True, frozen=True)
class _UnstartedHardFPGANode:
    """One unstarted hard FPGA node instance taken from the runtime hard schedule.

    An instance is "unstarted" when its config_start > current_time, meaning the
    soft-schedule-selection stage (which runs after the start-boundary advance)
    has not yet begun its configuration.
    """

    job: Job
    task: Task
    node_id: NodeId
    rp_id: ResourceId
    config_start: int


@dataclass(slots=True, frozen=True)
class SoftFPGAAdmissionPathDiagnostic:
    """Diagnose one hard job-path seen by soft-FPGA admission analysis."""

    task_id: int
    job_id: int
    path_id: int
    release_time: int
    stored_path_slack: float
    unreleased_margin: float
    effective_path_slack: float
    affected_by_rec: bool
    affected_by_target_rp: bool
    jointly_affected: bool
    predicted_rec_delay: float
    predicted_rp_delay: float
    predicted_sum_delay: float


@dataclass(slots=True, frozen=True)
class SoftFPGAAdmissionCandidateDiagnostic:
    """Store the full analytical admission picture for one soft FPGA candidate."""

    current_time: int
    soft_task_id: int
    soft_node_id: int
    batch_size: int
    target_rp_id: int
    requires_reconfiguration: bool
    configuration_time: int
    execution_time: int
    occupancy_time: int
    target_rp_earliest_hard_config_start: float
    predicted_rec_delay: float
    predicted_rp_delay: float
    min_rec_effective_slack: float
    min_rp_effective_slack: float
    rec_check_passed: bool
    rp_check_passed: bool
    affected_paths: tuple[SoftFPGAAdmissionPathDiagnostic, ...]


# ── private helpers ───────────────────────────────────────────────────────────


def _collect_unstarted_hard_fpga_nodes_by_rp(
    *,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task],
    current_time: int,
) -> dict[ResourceId, list[_UnstartedHardFPGANode]]:
    """Return J_unstart(t) grouped by target RP.

    Iterates runtime_state.hard_schedule to find all hard FPGA node instances
    whose config_start > current_time.  Validates task membership, static analysis
    presence, and FPGA interval integrity for every node encountered.
    """
    # 已检查
    assert runtime_state.hard_schedule is not None
    result: dict[ResourceId, list[_UnstartedHardFPGANode]] = {}

    for job_schedule in runtime_state.hard_schedule.jobs.values():
        job = job_schedule.job
        task_id = job.task_id

        if task_id not in hard_tasks:
            raise ValueError(
                f"Hard schedule references task_id={task_id} "
                "not found in hard_tasks dict."
            )
        task = hard_tasks[task_id]
        if task.task_id != task_id:
            raise ValueError(
                f"Hard tasks dict key {task_id} does not match "
                f"task.task_id {task.task_id}."
            )
        if not task.is_hard():
            raise ValueError(
                f"Task {task_id} in hard_tasks is not a hard real-time task."
            )

        for node_id, node_entry in job_schedule.node_schedules.items():
            if node_id not in task.nodes:
                raise ValueError(
                    f"Hard schedule references node_id={node_id} "
                    f"not found in task {task_id}."
                )
            node = task.nodes[node_id]
            if node.node_type is not NodeType.FPGA:
                continue

            if node_entry.fpga_interval is None:
                raise ValueError(
                    f"Hard schedule FPGA node {task_id}:{job.job_id}:{node_id} "
                    "is missing its fpga_interval."
                )
            interval = node_entry.fpga_interval
            if not (interval.config_start <= interval.config_end <= interval.execution_end):
                raise ValueError(
                    f"Hard FPGA interval for {task_id}:{job.job_id}:{node_id} "
                    "violates config_start <= config_end <= execution_end."
                )

            if interval.config_start <= current_time:
                continue

            if node.mapped_resource is None:
                raise ValueError(
                    f"Hard FPGA node {task_id}:{node_id} has no mapped_resource."
                )
            rp_id = node.mapped_resource

            result.setdefault(rp_id, []).append(
                _UnstartedHardFPGANode(
                    job=job,
                    task=task,
                    node_id=node_id,
                    rp_id=rp_id,
                    config_start=interval.config_start,
                )
            )

    return result


def _minimum_unstarted_config_start(
    unstarted_by_rp: dict[ResourceId, list[_UnstartedHardFPGANode]],
    rp_id: ResourceId,
) -> float:
    """Return rs_min(t, q): earliest config_start for unstarted hard FPGA nodes on rp_id.

    Returns float("inf") when no unstarted hard FPGA nodes exist on this RP.
    """
    # 已检查
    nodes = unstarted_by_rp.get(rp_id, [])
    if not nodes:
        return float("inf")
    return float(min(node.config_start for node in nodes))


def _path_ids_containing_node(task: Task, node_id: NodeId) -> tuple[PathId, ...]:
    """Return all path_ids in task.static_analysis where node_id appears."""
    # 已检查
    analysis = task.require_static_analysis()
    return tuple(
        path_id
        for path_id, path_analysis in sorted(analysis.paths.items())
        if node_id in path_analysis.nodes
    )


def _collect_affected_job_paths(
    unstarted_nodes: list[_UnstartedHardFPGANode],
) -> dict[tuple[TaskId, int, PathId], Job]:
    """Collect (task_id, job_id, path_id) → Job for all paths touched by unstarted nodes.

    Deduplicates by (task_id, job_id, path_id) so that a path shared by multiple
    unstarted nodes on the same RP contributes only a single entry.  Validates
    that every referenced path_id exists in job.path_slack.
    """
    # 已检查
    affected: dict[tuple[TaskId, int, PathId], Job] = {}
    for unstarted in unstarted_nodes:
        job = unstarted.job
        path_ids = _path_ids_containing_node(unstarted.task, unstarted.node_id)
        for path_id in path_ids:
            key = (job.task_id, job.job_id, path_id)
            if key in affected:
                continue
            if path_id not in job.path_slack:
                raise ValueError(
                    f"Hard job {job.task_id}:{job.job_id} is missing path_slack "
                    f"for path_id={path_id}.  "
                    "Ensure hard jobs are initialized from hard RTA delta_base."
                )
            affected[key] = job
    return affected


def _effective_job_path_slack(
    *,
    job: Job,
    path_id: PathId,
    current_time: int,
) -> float:
    """Return the effective path slack used in admission analysis.

    For released jobs (release_time <= current_time): stored path slack is used as-is.
    For unreleased jobs (release_time > current_time): adds an unreleased-margin
    protection window max(0, release_time - current_time).

    This function NEVER modifies job.path_slack; the extra margin is a local
    temporary value used only during candidate generation.

    Implements:
        eff_slack = Delta_i^h(p,t) + max(0, a_i^{H,h} - t)
    """
    # 已检查
    stored_path_slack = job.path_slack[path_id]
    unreleased_margin = max(0, job.release_time - current_time)
    return float(stored_path_slack) + float(unreleased_margin)


def _minimum_effective_path_slack(
    affected_job_paths: dict[tuple[TaskId, int, PathId], Job],
    *,
    current_time: int,
) -> float:
    """Return min effective path slack over the affected job-path set.

    Returns float("inf") when the affected set is empty.
    """
    # 已检查
    if not affected_job_paths:
        return float("inf")
    return min(
        _effective_job_path_slack(
            job=job,
            path_id=path_id,
            current_time=current_time,
        )
        for (_, _, path_id), job in affected_job_paths.items()
    )


def _compute_rec_direction_delay(
    *,
    current_time: int,
    configuration_time: int,
    target_rp_id: ResourceId,
    rs_min_by_rp: dict[ResourceId, float],
    platform: Platform,
) -> float:
    """Return d_b^r(t): Rec-direction potential delay for other-RP hard FPGA queues.

    When R_b = 0, returns 0.0 (no Rec occupation; no delay possible).
    Otherwise returns max_{q != q_b} max(0, t + R_b - rs_min(t, q)).
    """
    # 已检查
    if configuration_time == 0:
        return 0.0
    return max(
        [
            max(
                0.0,
                current_time
                + configuration_time
                - rs_min_by_rp.get(other_rp_id, float("inf")),
            )
            for other_rp_id in sorted(platform.rps)
            if other_rp_id != target_rp_id
        ],
        default=0.0,
    )


def analyze_soft_fpga_batch_candidate_admission(
    *,
    candidate: SoftFPGABatchCandidate,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task],
    soft_tasks: dict[TaskId, Task],
    platform: Platform,
) -> SoftFPGAAdmissionCandidateDiagnostic:
    """Return one pure diagnostic view of the formal proposed-admission checks."""

    current_time = runtime_state.time
    if runtime_state.hard_schedule is None:
        raise ValueError(
            "analyze_soft_fpga_batch_candidate_admission requires a non-None hard_schedule."
        )
    soft_task = soft_tasks[candidate.task_id]
    node = soft_task.nodes[candidate.node_id]
    configuration_time = node.reconfiguration_time if candidate.requires_reconfiguration else 0
    execution_time = candidate.batch_size * node.execution_time
    occupancy_time = configuration_time + execution_time

    unstarted_by_rp = _collect_unstarted_hard_fpga_nodes_by_rp(
        runtime_state=runtime_state,
        hard_tasks=hard_tasks,
        current_time=current_time,
    )
    rs_min_by_rp: dict[ResourceId, float] = {
        rp_id: _minimum_unstarted_config_start(unstarted_by_rp, rp_id)
        for rp_id in platform.rps
    }
    rec_direction_unstarted: list[_UnstartedHardFPGANode] = [
        unstarted
        for rp_id, nodes in unstarted_by_rp.items()
        if rp_id != candidate.target_rp_id
        for unstarted in nodes
    ]
    rp_direction_unstarted = unstarted_by_rp.get(candidate.target_rp_id, [])
    affected_rec = _collect_affected_job_paths(rec_direction_unstarted)
    affected_rp = _collect_affected_job_paths(rp_direction_unstarted)
    min_rec_slack = _minimum_effective_path_slack(affected_rec, current_time=current_time)
    min_rp_slack = _minimum_effective_path_slack(affected_rp, current_time=current_time)
    predicted_rec_delay = _compute_rec_direction_delay(
        current_time=current_time,
        configuration_time=configuration_time,
        target_rp_id=candidate.target_rp_id,
        rs_min_by_rp=rs_min_by_rp,
        platform=platform,
    )
    predicted_rp_delay = max(
        0.0,
        current_time + occupancy_time - rs_min_by_rp.get(candidate.target_rp_id, float("inf")),
    )
    rec_check_passed = predicted_rec_delay <= min_rec_slack
    rp_check_passed = predicted_rp_delay <= min_rp_slack

    all_path_keys = sorted(set(affected_rec) | set(affected_rp))
    path_diagnostics: list[SoftFPGAAdmissionPathDiagnostic] = []
    for task_id, job_id, path_id in all_path_keys:
        job = affected_rec.get((task_id, job_id, path_id), affected_rp.get((task_id, job_id, path_id)))
        if job is None:
            raise ValueError("Admission diagnostic failed to resolve one affected path job.")
        stored_path_slack = float(job.path_slack[path_id])
        unreleased_margin = float(max(0, job.release_time - current_time))
        effective_path_slack = stored_path_slack + unreleased_margin
        affected_by_rec = (task_id, job_id, path_id) in affected_rec
        affected_by_target_rp = (task_id, job_id, path_id) in affected_rp
        path_diagnostics.append(
            SoftFPGAAdmissionPathDiagnostic(
                task_id=task_id,
                job_id=job_id,
                path_id=path_id,
                release_time=job.release_time,
                stored_path_slack=stored_path_slack,
                unreleased_margin=unreleased_margin,
                effective_path_slack=effective_path_slack,
                affected_by_rec=affected_by_rec,
                affected_by_target_rp=affected_by_target_rp,
                jointly_affected=affected_by_rec and affected_by_target_rp,
                predicted_rec_delay=predicted_rec_delay if affected_by_rec else 0.0,
                predicted_rp_delay=predicted_rp_delay if affected_by_target_rp else 0.0,
                predicted_sum_delay=(
                    (predicted_rec_delay if affected_by_rec else 0.0)
                    + (predicted_rp_delay if affected_by_target_rp else 0.0)
                ),
            )
        )

    return SoftFPGAAdmissionCandidateDiagnostic(
        current_time=current_time,
        soft_task_id=candidate.task_id,
        soft_node_id=candidate.node_id,
        batch_size=candidate.batch_size,
        target_rp_id=candidate.target_rp_id,
        requires_reconfiguration=candidate.requires_reconfiguration,
        configuration_time=configuration_time,
        execution_time=execution_time,
        occupancy_time=occupancy_time,
        target_rp_earliest_hard_config_start=rs_min_by_rp.get(candidate.target_rp_id, float("inf")),
        predicted_rec_delay=predicted_rec_delay,
        predicted_rp_delay=predicted_rp_delay,
        min_rec_effective_slack=min_rec_slack,
        min_rp_effective_slack=min_rp_slack,
        rec_check_passed=rec_check_passed,
        rp_check_passed=rp_check_passed,
        affected_paths=tuple(path_diagnostics),
    )


def _half_open_intervals_overlap(
    left: tuple[int, int],
    right: tuple[int, int],
) -> bool:
    """Return whether two half-open intervals overlap."""

    return left[0] < right[1] and right[0] < left[1]


def _enumerate_structural_soft_fpga_batch_candidates(
    *,
    runtime_state: RuntimeState,
    soft_tasks: dict[TaskId, Task],
    platform: Platform,
) -> list[SoftFPGABatchCandidate]:
    """Enumerate immediate-submit soft FPGA batch candidates without hard-safety filtering."""

    candidates: list[SoftFPGABatchCandidate] = []

    for task_id, task in soft_tasks.items():
        if task.task_id != task_id:
            raise ValueError(
                f"Soft tasks dict key {task_id} does not match task.task_id {task.task_id}."
            )
        if not task.is_soft():
            raise ValueError(f"Task {task_id} in soft_tasks is not a soft real-time task.")

    for queue_key, queue in sorted(runtime_state.soft_fpga_ready_queues.items()):
        if not queue:
            continue

        task_id, node_id = queue_key
        if task_id not in soft_tasks:
            raise ValueError(
                f"Soft FPGA ready queue {queue_key} references task_id={task_id} not found in soft_tasks dict."
            )
        task = soft_tasks[task_id]
        if node_id not in task.nodes:
            raise ValueError(
                f"Soft FPGA ready queue {queue_key} references node_id={node_id} not found in task {task_id}."
            )
        node = task.nodes[node_id]
        if node.node_type is not NodeType.FPGA:
            raise ValueError(
                f"Soft FPGA ready queue {queue_key} references a non-FPGA node "
                f"(node_type={node.node_type}) in task {task_id}."
            )
        if node.mapped_resource is None:
            raise ValueError(f"Soft FPGA node {task_id}:{node_id} has no mapped_resource.")
        target_rp_id = node.mapped_resource
        if target_rp_id not in platform.rps:
            raise ValueError(
                f"Soft FPGA node {task_id}:{node_id} mapped_resource={target_rp_id} is not a valid RP in the platform."
            )
        if node.bitstream is None:
            raise ValueError(f"Soft FPGA node {task_id}:{node_id} has no bitstream defined.")
        if runtime_state.resource_executions.get(target_rp_id) is not None:
            continue

        requires_reconfiguration = runtime_state.rp_state.get(target_rp_id) != node.bitstream
        if requires_reconfiguration and runtime_state.rec_execution is not None:
            continue

        prev_job_id: int | None = None
        for inst in queue:
            if inst.task_id != task_id or inst.node_id != node_id:
                raise ValueError(
                    f"Soft FPGA queue {queue_key} contains inconsistent instance {inst}."
                )
            if inst.job_id not in runtime_state.active_soft_jobs.get(task_id, {}):
                raise ValueError(
                    f"Soft FPGA queue {queue_key} contains job_id={inst.job_id} with no corresponding active soft job."
                )
            if prev_job_id is not None and inst.job_id <= prev_job_id:
                raise ValueError(
                    f"Soft FPGA queue {queue_key} instances are not in strictly ascending job_id order: "
                    f"{prev_job_id} then {inst.job_id}."
                )
            prev_job_id = inst.job_id

        queue_list = list(queue)
        for batch_size in range(1, len(queue_list) + 1):
            candidates.append(
                SoftFPGABatchCandidate(
                    task_id=task_id,
                    node_id=node_id,
                    target_rp_id=target_rp_id,
                    requires_reconfiguration=requires_reconfiguration,
                    instances=tuple(queue_list[:batch_size]),
                )
            )

    return candidates


def _hard_fpga_intervals_for_rp(
    *,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task],
    rp_id: ResourceId,
) -> list[tuple[int, int]]:
    """Return remaining hard FPGA RP-occupancy intervals on one RP."""

    if runtime_state.hard_schedule is None:
        raise ValueError(
            "Static-window admission requires a non-None hard_schedule in runtime_state."
        )

    intervals: list[tuple[int, int]] = []
    for (task_id, _job_id), job_schedule in sorted(runtime_state.hard_schedule.jobs.items()):
        task = hard_tasks[task_id]
        for node_id, node_entry in sorted(job_schedule.node_schedules.items()):
            node = task.nodes[node_id]
            if not node.is_fpga():
                continue
            if node.mapped_resource != rp_id:
                continue
            if node_entry.fpga_interval is None:
                raise ValueError(
                    f"Hard FPGA node {task_id}:{node_id} is missing fpga_interval."
                )
            intervals.append(
                (
                    node_entry.fpga_interval.config_start,
                    node_entry.fpga_interval.execution_end,
                )
            )
    return intervals


def _all_hard_rec_intervals(
    *,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task],
) -> list[tuple[int, int]]:
    """Return remaining hard FPGA configuration intervals on the shared Rec."""

    if runtime_state.hard_schedule is None:
        raise ValueError(
            "Static-window admission requires a non-None hard_schedule in runtime_state."
        )

    intervals: list[tuple[int, int]] = []
    for (task_id, _job_id), job_schedule in sorted(runtime_state.hard_schedule.jobs.items()):
        task = hard_tasks[task_id]
        for node_id, node_entry in sorted(job_schedule.node_schedules.items()):
            node = task.nodes[node_id]
            if not node.is_fpga():
                continue
            if node_entry.fpga_interval is None:
                raise ValueError(
                    f"Hard FPGA node {task_id}:{node_id} is missing fpga_interval."
                )
            config_interval = (
                node_entry.fpga_interval.config_start,
                node_entry.fpga_interval.config_end,
            )
            if config_interval[0] < config_interval[1]:
                intervals.append(config_interval)
    return intervals


# ── public API ────────────────────────────────────────────────────────────────


def generate_soft_cpu_action_candidates(
    *,
    runtime_state: RuntimeState,
    soft_tasks: dict[TaskId, Task],
    platform: Platform,
) -> list[SoftCPUActionCandidate]:
    """Return all (idle-CPU, queue-head) pairs as soft CPU action candidates.

    Per the paper (§ soft CPU 候选动作集合):
        C^{S,C}(t) = {(u_q^C, head(Q_{s,k}^C(t))) |
                       exe(u_q^C, t) = ∅  AND  Q_{s,k}^C(t) ≠ ∅}

    Each idle CPU can be paired with the head of any non-empty soft CPU ready
    queue.  The policy layer is responsible for resolving conflicts (each CPU
    gets at most one action; each node-instance is assigned to at most one CPU).

    This function does NOT remove entries from ready queues.
    """
    # 已检查
    idle_cpu_ids: list[ResourceId] = [
        cpu_id
        for cpu_id in sorted(platform.cpus)
        if runtime_state.resource_executions.get(cpu_id) is None
    ]
    if not idle_cpu_ids:
        return []

    queue_heads: list[SoftCPUReadyEntry] = [
        queue[0]
        for (_, _), queue in sorted(runtime_state.soft_cpu_ready_queues.items())
        if queue
    ]
    if not queue_heads:
        return []

    return [
        SoftCPUActionCandidate(cpu_id=cpu_id, ready_entry=head)
        for cpu_id in idle_cpu_ids
        for head in queue_heads
    ]


def generate_safe_soft_fpga_batch_candidates(
    *,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task],
    soft_tasks: dict[TaskId, Task],
    platform: Platform,
) -> list[SoftFPGABatchCandidate]:
    """Return all hard-safe soft FPGA batch candidates at the current time.

    Implements the paper's Algorithm (生成 hard-safe soft FPGA batch 候选集合).

    For each non-empty soft FPGA ready queue, and for each FIFO prefix of length
    1 to |queue|, constructs a SoftFPGABatchCandidate that passes all three
    admission checks:

        StartOK(b,t):   resource_executions[rp] == None
                        AND (η_b = 0  OR  rec_execution == None)
        Admit_b^r(t):   d_b^r(t) <= Delta_b^r(t)   (Rec-direction)
        Admit_b^{RP}(t): d_b^{RP}(t) <= Delta_b^{RP}(t)  (RP-direction)

    where the delays are upper bounds on the potential schedule shift to future
    hard FPGA nodes, and the slacks are the minimum job-level path safety margins
    among all potentially affected hard job-path pairs.

    Unreleased hard jobs contribute an effective slack
        eff_slack = Delta_i^h(p, t) + max(0, release_time - current_time)
    as a temporary protection window.  job.path_slack is NEVER modified.

    This function is purely analytical: it does NOT modify any field of
    runtime_state, hard_schedule, soft queues, resource_executions, or job state.
    """
    # 已检查
    candidates: list[SoftFPGABatchCandidate] = []

    # ── input validation ──────────────────────────────────────────────────────
    if runtime_state.hard_schedule is None:
        raise ValueError(
            "generate_safe_soft_fpga_batch_candidates requires a non-None "
            "hard_schedule in runtime_state.  Call initialize_runtime first."
        )
    for task_id, task in hard_tasks.items():
        if task.task_id != task_id:
            raise ValueError(
                f"Hard tasks dict key {task_id} does not match "
                f"task.task_id {task.task_id}."
            )
        if not task.is_hard():
            raise ValueError(
                f"Task {task_id} in hard_tasks is not a hard real-time task."
            )
    for task_id, task in soft_tasks.items():
        if task.task_id != task_id:
            raise ValueError(
                f"Soft tasks dict key {task_id} does not match "
                f"task.task_id {task.task_id}."
            )
        if not task.is_soft():
            raise ValueError(
                f"Task {task_id} in soft_tasks is not a soft real-time task."
            )

    current_time = runtime_state.time

    # ── pre-compute J_unstart grouped by RP ──────────────────────────────────
    unstarted_by_rp = _collect_unstarted_hard_fpga_nodes_by_rp(
        runtime_state=runtime_state,
        hard_tasks=hard_tasks,
        current_time=current_time,
    )

    # ── pre-compute rs_min for every platform RP ──────────────────────────────
    rs_min_by_rp: dict[ResourceId, float] = {
        rp_id: _minimum_unstarted_config_start(unstarted_by_rp, rp_id)
        for rp_id in platform.rps
    }

    # ── enumerate soft FPGA ready queues ─────────────────────────────────────
    for queue_key, queue in sorted(runtime_state.soft_fpga_ready_queues.items()):
        if not queue:
            continue

        task_id, node_id = queue_key

        # validate soft task
        if task_id not in soft_tasks:
            raise ValueError(
                f"Soft FPGA ready queue {queue_key} references task_id={task_id} "
                "not found in soft_tasks dict."
            )
        task = soft_tasks[task_id]
        if not task.is_soft():
            raise ValueError(
                f"Soft FPGA queue task {task_id} is not a soft real-time task."
            )

        # validate soft FPGA node
        if node_id not in task.nodes:
            raise ValueError(
                f"Soft FPGA ready queue {queue_key} references node_id={node_id} "
                f"not found in task {task_id}."
            )
        node = task.nodes[node_id]
        if node.node_type is not NodeType.FPGA:
            raise ValueError(
                f"Soft FPGA ready queue {queue_key} references a non-FPGA node "
                f"(node_type={node.node_type}) in task {task_id}."
            )

        # validate target RP
        if node.mapped_resource is None:
            raise ValueError(
                f"Soft FPGA node {task_id}:{node_id} has no mapped_resource."
            )
        target_rp_id: ResourceId = node.mapped_resource
        if target_rp_id not in platform.rps:
            raise ValueError(
                f"Soft FPGA node {task_id}:{node_id} mapped_resource={target_rp_id} "
                "is not a valid RP in the platform."
            )
        if node.bitstream is None:
            raise ValueError(
                f"Soft FPGA node {task_id}:{node_id} has no bitstream defined."
            )

        # validate runtime state has the RP
        if target_rp_id not in runtime_state.resource_executions:
            raise ValueError(
                f"resource_executions is missing target_rp_id={target_rp_id}. "
                "Ensure runtime_state is properly initialized."
            )
        if target_rp_id not in runtime_state.rp_state:
            raise ValueError(
                f"rp_state is missing target_rp_id={target_rp_id}. "
                "Ensure runtime_state is properly initialized."
            )

        # validate queue instance identity and FIFO order
        prev_job_id: int | None = None
        for inst in queue:
            if inst.task_id != task_id:
                raise ValueError(
                    f"Soft FPGA queue {queue_key} contains instance with "
                    f"task_id={inst.task_id}, expected {task_id}."
                )
            if inst.node_id != node_id:
                raise ValueError(
                    f"Soft FPGA queue {queue_key} contains instance with "
                    f"node_id={inst.node_id}, expected {node_id}."
                )
            if inst.job_id not in runtime_state.active_soft_jobs.get(task_id, {}):
                raise ValueError(
                    f"Soft FPGA queue {queue_key} contains job_id={inst.job_id} "
                    "with no corresponding active soft job."
                )
            if prev_job_id is not None and inst.job_id <= prev_job_id:
                raise ValueError(
                    f"Soft FPGA queue {queue_key} instances are not in strictly "
                    f"ascending job_id order: {prev_job_id} then {inst.job_id}."
                )
            prev_job_id = inst.job_id

        # ── η_b: does this batch require reconfiguration? ─────────────────────
        requires_reconfiguration = (
            runtime_state.rp_state[target_rp_id] != node.bitstream
        )
        configuration_time = node.reconfiguration_time if requires_reconfiguration else 0

        # ── StartOK: RP must be idle (unconditional) ──────────────────────────
        if runtime_state.resource_executions.get(target_rp_id) is not None:
            continue
        # ── StartOK: Rec must additionally be idle when reconfiguration is needed ─
        if requires_reconfiguration and runtime_state.rec_execution is not None:
            continue

        # ── Z_b^r: Rec-direction affected job-paths (same for all batch sizes) ─
        rec_direction_unstarted: list[_UnstartedHardFPGANode] = [
            u
            for rp, nodes in unstarted_by_rp.items()
            if rp != target_rp_id
            for u in nodes
        ]   # 构造 Z_b^r（其他 RP 的 unstarted 节点集合）
        affected_rec = _collect_affected_job_paths(rec_direction_unstarted) # 构造 Z_b^r（其他 RP 的 unstarted 节点路径集合）
        min_rec_slack = _minimum_effective_path_slack(affected_rec, current_time=current_time)

        # ── Z_b^{RP}: RP-direction affected job-paths (same for all batch sizes) ─
        rp_direction_unstarted = unstarted_by_rp.get(target_rp_id, [])
        affected_rp = _collect_affected_job_paths(rp_direction_unstarted)   # Z_b^{RP}（目标 RP 的 unstarted 节点路径集合）
        min_rp_slack = _minimum_effective_path_slack(affected_rp, current_time=current_time)

        # ── d_b^r(t): Rec-direction delay (same for all batch sizes) ─────────
        rec_delay = _compute_rec_direction_delay(
            current_time=current_time,
            configuration_time=configuration_time,
            target_rp_id=target_rp_id,
            rs_min_by_rp=rs_min_by_rp,
            platform=platform,
        )   # 计算 rec_delay = d_b^r(t)（R_b=0 时为 0.0）—— 对所有 batch_size 不变

        queue_list = list(queue)

        # ── enumerate FIFO prefix batch sizes ────────────────────────────────
        for batch_size in range(1, len(queue) + 1):
            instances = tuple(queue_list[:batch_size])

            execution_time = batch_size * node.execution_time
            occupancy_time = configuration_time + execution_time

            # d_b^{RP}(t): RP-direction delay (varies with batch_size)
            rp_delay = max(
                0.0,
                current_time
                + occupancy_time
                - rs_min_by_rp.get(target_rp_id, float("inf")),
            )

            # Admit_b^r  AND  Admit_b^{RP}  (≤ boundary per the paper)
            if rec_delay <= min_rec_slack and rp_delay <= min_rp_slack:
                candidates.append(
                    SoftFPGABatchCandidate(
                        task_id=task_id,
                        node_id=node_id,
                        target_rp_id=target_rp_id,
                        requires_reconfiguration=requires_reconfiguration,
                        instances=instances,
                    )
                )

    return candidates


def generate_no_batch_safe_soft_fpga_batch_candidates(
    *,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task] | list[Task],
    soft_tasks: dict[TaskId, Task] | list[Task],
    platform: Platform,
) -> list[SoftFPGABatchCandidate]:
    """Return hard-safe soft FPGA candidates restricted to singleton batches."""

    return [
        candidate
        for candidate in generate_safe_soft_fpga_batch_candidates(
            runtime_state=runtime_state,
            hard_tasks=hard_tasks,
            soft_tasks=soft_tasks,
            platform=platform,
        )
        if candidate.batch_size == 1
    ]


def generate_static_window_soft_fpga_batch_candidates(
    *,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task],
    soft_tasks: dict[TaskId, Task],
    platform: Platform,
) -> list[SoftFPGABatchCandidate]:
    """Return soft FPGA batch candidates that fit entirely inside zero-hard-delay windows.

    Static-Window semantics:
    - the selected batch must start immediately at ``runtime_state.time``;
    - its full RP occupancy must not overlap any remaining hard FPGA interval on
      the same RP;
    - if reconfiguration is needed, its Rec occupancy must not overlap any
      remaining hard FPGA configuration interval;
    - no path-slack query or deduction is performed.
    """

    structural_candidates = _enumerate_structural_soft_fpga_batch_candidates(
        runtime_state=runtime_state,
        soft_tasks=soft_tasks,
        platform=platform,
    )
    current_time = runtime_state.time
    hard_rec_intervals = _all_hard_rec_intervals(
        runtime_state=runtime_state,
        hard_tasks=hard_tasks,
    )

    accepted: list[SoftFPGABatchCandidate] = []
    for candidate in structural_candidates:
        if is_static_window_safe_candidate(
            candidate=candidate,
            runtime_state=runtime_state,
            hard_tasks=hard_tasks,
            soft_tasks=soft_tasks,
            platform=platform,
            hard_rec_intervals=hard_rec_intervals,
            current_time=current_time,
        ):
            accepted.append(candidate)

    return accepted


def is_static_window_safe_candidate(
    *,
    candidate: SoftFPGABatchCandidate,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task],
    soft_tasks: dict[TaskId, Task],
    platform: Platform,
    hard_rec_intervals: list[tuple[int, int]] | None = None,
    current_time: int | None = None,
) -> bool:
    """Return whether one candidate satisfies Static-Window zero-hard-delay rules."""

    del platform
    if current_time is None:
        current_time = runtime_state.time
    if hard_rec_intervals is None:
        hard_rec_intervals = _all_hard_rec_intervals(
            runtime_state=runtime_state,
            hard_tasks=hard_tasks,
        )
    task = soft_tasks[candidate.task_id]
    node = task.nodes[candidate.node_id]
    configuration_time = node.reconfiguration_time if candidate.requires_reconfiguration else 0
    config_interval = (current_time, current_time + configuration_time)
    occupancy_interval = (
        current_time,
        current_time + configuration_time + candidate.batch_size * node.execution_time,
    )

    hard_rp_intervals = _hard_fpga_intervals_for_rp(
        runtime_state=runtime_state,
        hard_tasks=hard_tasks,
        rp_id=candidate.target_rp_id,
    )
    if any(
        _half_open_intervals_overlap(occupancy_interval, hard_interval)
        for hard_interval in hard_rp_intervals
    ):
        return False

    if candidate.requires_reconfiguration and any(
        _half_open_intervals_overlap(config_interval, hard_interval)
        for hard_interval in hard_rec_intervals
    ):
        return False

    return True
