"""Define the soft online scheduling policy Π^S and its decision structure.

Implements the paper's §基于安全接纳集合的软实时任务在线调度策略:
- `SoftSchedulingPolicy`: weight configuration for the scoring functions.
- `SoftScheduleDecision`: combined action selection returned by the policy.
- `select_soft_schedule_actions`: score candidates and select actions
  per the paper's greedy algorithm.

Scoring functions:
    Score_C(a,t) = ω_A·G^{AoI} + ω_P·G^{prog} + ω_Q·G^Q − ω_C·C̄_a
    Score_F(b,t) = ω_A·G^{AoI} + ω_P·G^{prog} + ω_Q·G^Q + ω_B·G^{reuse}
                  − ω_R·R̄_b − ω_C·C̄_b

The policy MUST NOT modify RuntimeState, queues, schedules, or resource state.
"""

from __future__ import annotations

import math
from dataclasses import dataclass

from src.baselines import SchedulingMethod
from src.model import NodeType, Task, TaskId
from src.runtime_state import ActiveSoftJob, RuntimeState
from src.soft_schedule import SoftCPUActionCandidate, SoftFPGABatchCandidate


# ── policy configuration ──────────────────────────────────────────────────────


@dataclass(slots=True, frozen=True)
class SoftSchedulingPolicy:
    """Weight vector for the soft online scheduling scoring functions.

    Fields correspond to:
        weight_aoi           → ω_A  (AoI improvement reward)
        weight_progress      → ω_P  (DAG progress reward)
        weight_queue         → ω_Q  (queue backlog reduction reward)
        weight_reuse         → ω_B  (bitstream reuse reward, FPGA only)
        weight_reconfiguration → ω_R (Rec-port occupancy penalty, FPGA only)
        weight_occupancy     → ω_C  (resource occupancy penalty)

    All weights must be non-negative.
    """

    weight_aoi: float
    weight_progress: float
    weight_queue: float
    weight_reuse: float
    weight_reconfiguration: float
    weight_occupancy: float

    def __post_init__(self) -> None:
        for name, value in [
            ("weight_aoi", self.weight_aoi),
            ("weight_progress", self.weight_progress),
            ("weight_queue", self.weight_queue),
            ("weight_reuse", self.weight_reuse),
            ("weight_reconfiguration", self.weight_reconfiguration),
            ("weight_occupancy", self.weight_occupancy),
        ]:
            if value < 0:
                raise ValueError(
                    f"SoftSchedulingPolicy.{name} must be non-negative, got {value}."
                )


# ── decision output ───────────────────────────────────────────────────────────


@dataclass(slots=True, frozen=True)
class SoftScheduleDecision:
    """Encapsulate the combined soft scheduling action selection for one time step.

    cpu_actions: zero or more CPU action candidates selected by the policy.
        At most one action per CPU; at most one action per node-instance.
    fpga_batch: the single soft FPGA batch candidate selected by the policy,
        or None if no FPGA batch is selected this step.
    """

    cpu_actions: tuple[SoftCPUActionCandidate, ...]
    fpga_batch: SoftFPGABatchCandidate | None


@dataclass(slots=True, frozen=True)
class CPUCandidateScoreFeatures:
    """Scoring features for one soft CPU candidate."""

    raw_aoi_gain: float
    normalized_aoi_gain: float
    progress_gain: float
    raw_queue_gain: float
    normalized_queue_gain: float
    normalized_occupancy_cost: float
    total_score: float


@dataclass(slots=True, frozen=True)
class FPGACandidateScoreFeatures:
    """Scoring features for one soft FPGA batch candidate."""

    raw_aoi_gain: float
    normalized_aoi_gain: float
    node_progress_fraction: float
    batch_size_gain: float
    progress_gain: float
    raw_queue_gain: float
    normalized_queue_gain: float
    reuse_gain: float
    normalized_reconfiguration_cost: float
    normalized_occupancy_cost: float
    total_score: float


# ── internal helpers ──────────────────────────────────────────────────────────



def _normalize_nonnegative_ratio(value: float, maximum: float, *, label: str) -> float:
    """Normalize a non-negative value to [0, 1] using the provided maximum."""

    if value < 0.0:
        raise ValueError(f"{label} must be non-negative, got {value}.")
    if maximum <= 0.0:
        return 0.0
    normalized = value / maximum
    if not 0.0 <= normalized <= 1.0 + 1e-12:
        raise ValueError(
            f"{label} normalized value must lie in [0, 1], got "
            f"value={value}, maximum={maximum}, normalized={normalized}."
        )
    return min(normalized, 1.0)


def _task_total_work(task: Task) -> float:
    """Return validated total task work for score normalization."""

    total_work = task.total_work()
    if total_work <= 0.0:
        raise ValueError(
            f"Task {task.task_id} must have positive total_work for policy scoring, "
            f"got {total_work}."
        )
    return total_work


def _job_completes_on_cpu_action(
    candidate: SoftCPUActionCandidate,
    active_job: ActiveSoftJob,
    task: Task,
) -> bool:
    """Return whether this CPU action would complete the soft job."""
    return (
        candidate.ready_entry.remaining_time == 1
        and active_job.completed_node_count + 1 == len(task.nodes)
    )


def _job_aoi_gain(
    *,
    active_job: ActiveSoftJob,
    completes_job: bool,
    latest_valid_release_time: int | None,
) -> float:
    """Return AoI improvement gain: [a_i^{S,h} − u_i(t)]^+.

    Returns 0.0 when the action does not complete the job, or when no prior
    valid result exists (latest_valid_release_time is None), or when the job
    release time is not newer than the last valid result.
    """
    # 已检查
    if not completes_job:
        return 0.0
    if latest_valid_release_time is None:
        return 0.0
    return float(max(0, active_job.release_time - latest_valid_release_time))


def _cpu_progress_gain(
    candidate: SoftCPUActionCandidate,
    task: Task,
    total_work: float,
) -> float:
    """Return progress gain for one CPU action: c(v) / total_work.

    The gain equals the selected node's work fraction in its soft job.
    It is independent of remaining_time; remaining execution cost is
    represented separately by the normalized occupancy penalty.
    """
    node_id = candidate.ready_entry.node.node_id
    node = task.nodes[node_id]
    return node.node_work() / total_work


def _fpga_candidate_node_progress_fraction(
    candidate: SoftFPGABatchCandidate,
    task: Task,
    total_work: float,
) -> float:
    """Return c(v) / sum_u c(u) for the candidate's FPGA node."""

    node_id = candidate.node_id
    node = task.nodes[node_id]
    return node.node_work() / total_work


def _validate_fpga_batch_instances(
    candidate: SoftFPGABatchCandidate,
    active_jobs: dict[int, ActiveSoftJob],
) -> None:
    """Validate that the candidate references active, unfinished FPGA instances."""

    node_id = candidate.node_id
    for instance in candidate.instances:
        active_job = active_jobs.get(instance.job_id)
        if active_job is None:
            raise ValueError(
                f"FPGA batch candidate references job_id={instance.job_id} "
                f"not found in active_jobs for task {candidate.task_id}."
            )
        if node_id in active_job.completed_node_ids:
            raise ValueError(
                f"FPGA batch candidate includes already-completed node "
                f"{candidate.task_id}:{instance.job_id}:{node_id}."
            )


def _fpga_batch_size_gain(batch_size: int, max_batch_size: int) -> float:
    """Return the concave batch-size gain log(1+|b|) / log(1+B_max)."""

    if batch_size < 1:
        raise ValueError(f"batch_size must be >= 1, got {batch_size}.")
    if max_batch_size < 1:
        raise ValueError(
            f"max_batch_size must be >= 1 for FPGA scoring, got {max_batch_size}."
        )
    gain = math.log1p(batch_size) / math.log1p(max_batch_size)
    if not 0.0 < gain <= 1.0 + 1e-12:
        raise ValueError(
            "FPGA batch-size gain must lie in (0, 1], got "
            f"batch_size={batch_size}, max_batch_size={max_batch_size}, gain={gain}."
        )
    return min(gain, 1.0)


def _fpga_instance_completes_job(
    instance_job_id: int,
    active_jobs: dict[int, ActiveSoftJob],
    task: Task,
) -> bool:
    """Return whether completing one FPGA node instance would finish its job."""
    active_job = active_jobs.get(instance_job_id)
    if active_job is None:
        return False
    return active_job.completed_node_count + 1 == len(task.nodes)


def _fpga_batch_aoi_gain(
    candidate: SoftFPGABatchCandidate,
    task: Task,
    active_jobs: dict[int, ActiveSoftJob],
    latest_valid_release_time: int | None,
) -> float:
    """Return total AoI gain across all instances of an FPGA batch."""
    gain = 0.0
    for instance in candidate.instances:
        active_job = active_jobs.get(instance.job_id)
        if active_job is None:
            continue
        completes = _fpga_instance_completes_job(instance.job_id, active_jobs, task)
        gain += _job_aoi_gain(
            active_job=active_job,
            completes_job=completes,
            latest_valid_release_time=latest_valid_release_time,
        )
    return gain


def _build_cpu_candidate_features(
    candidate: SoftCPUActionCandidate,
    *,
    task: Task,
    active_job: ActiveSoftJob,
    latest_valid_release_time: int | None,
    cpu_aoi_gain_max: float,
    cpu_work_max: float,
    cpu_queue_length_max: float,
    policy: SoftSchedulingPolicy,
    runtime_state: RuntimeState,
) -> CPUCandidateScoreFeatures:
    """Build normalized scoring features for one soft CPU action candidate."""

    total_work = _task_total_work(task)
    completes_job = _job_completes_on_cpu_action(candidate, active_job, task)

    raw_aoi_gain = _job_aoi_gain(
        active_job=active_job,
        completes_job=completes_job,
        latest_valid_release_time=latest_valid_release_time,
    )
    normalized_aoi_gain = _normalize_nonnegative_ratio(
        raw_aoi_gain,
        cpu_aoi_gain_max,
        label="CPU AoI gain",
    )
    progress_gain = _cpu_progress_gain(candidate, task, total_work)

    node_id = candidate.ready_entry.node.node_id
    raw_queue_gain = float(
        len(runtime_state.soft_cpu_ready_queues[(task.task_id, node_id)])
    )
    normalized_queue_gain = _normalize_nonnegative_ratio(
        raw_queue_gain,
        cpu_queue_length_max,
        label="CPU queue gain",
    )
    normalized_work = _normalize_nonnegative_ratio(
        float(candidate.ready_entry.remaining_time),
        cpu_work_max,
        label="CPU occupancy cost",
    )

    total_score = (
        policy.weight_aoi * normalized_aoi_gain
        + policy.weight_progress * progress_gain
        + policy.weight_queue * normalized_queue_gain
        - policy.weight_occupancy * normalized_work
    )
    return CPUCandidateScoreFeatures(
        raw_aoi_gain=raw_aoi_gain,
        normalized_aoi_gain=normalized_aoi_gain,
        progress_gain=progress_gain,
        raw_queue_gain=raw_queue_gain,
        normalized_queue_gain=normalized_queue_gain,
        normalized_occupancy_cost=normalized_work,
        total_score=total_score,
    )


def _build_fpga_candidate_features(
    candidate: SoftFPGABatchCandidate,
    *,
    task: Task,
    active_jobs: dict[int, ActiveSoftJob],
    latest_valid_release_time: int | None,
    fpga_aoi_gain_max: float,
    max_batch_size: int,
    reconfiguration_max: float,
    fpga_occupancy_max: float,
    fpga_queue_gain_max: float,
    policy: SoftSchedulingPolicy,
    runtime_state: RuntimeState,
) -> FPGACandidateScoreFeatures:
    """Build normalized scoring features for one soft FPGA batch candidate.

    queue gain |Q|·ℓ_b is normalized by fpga_queue_gain_max (maximum raw
    queue gain across all hard-safe FPGA candidates at the current time step).
    """
    total_work = _task_total_work(task)
    _validate_fpga_batch_instances(candidate, active_jobs)
    node_id = candidate.node_id
    node = task.nodes[node_id]

    configuration_time = node.reconfiguration_time if candidate.requires_reconfiguration else 0
    occupancy_time = configuration_time + candidate.batch_size * node.execution_time

    raw_aoi_gain = _fpga_batch_aoi_gain(
        candidate, task, active_jobs, latest_valid_release_time
    )
    normalized_aoi_gain = _normalize_nonnegative_ratio(
        raw_aoi_gain,
        fpga_aoi_gain_max,
        label="FPGA AoI gain",
    )
    node_progress_fraction = _fpga_candidate_node_progress_fraction(
        candidate,
        task,
        total_work,
    )
    batch_size_gain = _fpga_batch_size_gain(candidate.batch_size, max_batch_size)
    progress_gain = node_progress_fraction * batch_size_gain
    if not 0.0 <= progress_gain <= node_progress_fraction + 1e-12:
        raise ValueError(
            "FPGA progress gain must lie in [0, node_progress_fraction], got "
            f"progress_gain={progress_gain}, "
            f"node_progress_fraction={node_progress_fraction}."
        )

    queue_key = (candidate.task_id, node_id)
    raw_queue_gain = float(
        len(runtime_state.soft_fpga_ready_queues[queue_key])
    )
    normalized_queue_gain = _normalize_nonnegative_ratio(
        raw_queue_gain,
        fpga_queue_gain_max,
        label="FPGA queue gain",
    )

    reuse_gain = 0.0 if candidate.requires_reconfiguration else 1.0

    normalized_rec = _normalize_nonnegative_ratio(
        float(configuration_time),
        reconfiguration_max,
        label="FPGA reconfiguration cost",
    )
    normalized_occupancy = _normalize_nonnegative_ratio(
        float(occupancy_time),
        fpga_occupancy_max,
        label="FPGA occupancy cost",
    )

    total_score = (
        policy.weight_aoi * normalized_aoi_gain
        + policy.weight_progress * progress_gain
        + policy.weight_queue * normalized_queue_gain
        + policy.weight_reuse * reuse_gain
        - policy.weight_reconfiguration * normalized_rec
        - policy.weight_occupancy * normalized_occupancy
    )
    return FPGACandidateScoreFeatures(
        raw_aoi_gain=raw_aoi_gain,
        normalized_aoi_gain=normalized_aoi_gain,
        node_progress_fraction=node_progress_fraction,
        batch_size_gain=batch_size_gain,
        progress_gain=progress_gain,
        raw_queue_gain=raw_queue_gain,
        normalized_queue_gain=normalized_queue_gain,
        reuse_gain=reuse_gain,
        normalized_reconfiguration_cost=normalized_rec,
        normalized_occupancy_cost=normalized_occupancy,
        total_score=total_score,
    )


def _score_fpga_candidate(
    candidate: SoftFPGABatchCandidate,
    *,
    task: Task,
    active_jobs: dict[int, ActiveSoftJob],
    latest_valid_release_time: int | None,
    reconfiguration_max: float,
    fpga_occupancy_max: float,
    fpga_queue_gain_max: float,
    policy: SoftSchedulingPolicy,
    runtime_state: RuntimeState,
    max_batch_size: int | None = None,
) -> float:
    """Compatibility wrapper returning one FPGA candidate's total policy score."""

    if max_batch_size is None:
        max_batch_size = candidate.batch_size
    return _build_fpga_candidate_features(
        candidate,
        task=task,
        active_jobs=active_jobs,
        latest_valid_release_time=latest_valid_release_time,
        fpga_aoi_gain_max=_fpga_batch_aoi_gain(
            candidate,
            task,
            active_jobs,
            latest_valid_release_time,
        ),
        max_batch_size=max_batch_size,
        reconfiguration_max=reconfiguration_max,
        fpga_occupancy_max=fpga_occupancy_max,
        fpga_queue_gain_max=fpga_queue_gain_max,
        policy=policy,
        runtime_state=runtime_state,
    ).total_score


# ── input validation ──────────────────────────────────────────────────────────


def _validate_soft_tasks(soft_tasks: dict[TaskId, Task]) -> None:
    for task_id, task in soft_tasks.items():
        if task_id != task.task_id:
            raise ValueError(
                f"soft_tasks dict key {task_id} does not match task.task_id {task.task_id}."
            )
        if not task.is_soft():
            raise ValueError(f"Task {task_id} in soft_tasks is not a soft task.")
        task.validate_dag()


def _validate_cpu_candidates(
    cpu_candidates: list[SoftCPUActionCandidate],
    *,
    soft_tasks: dict[TaskId, Task],
    runtime_state: RuntimeState,
) -> None:
    for candidate in cpu_candidates:
        cpu_id = candidate.cpu_id
        entry = candidate.ready_entry
        node_ref = entry.node
        task_id = node_ref.task_id
        node_id = node_ref.node_id
        job_id = node_ref.job_id

        if runtime_state.resource_executions.get(cpu_id) is not None:
            raise ValueError(
                f"CPU candidate references CPU {cpu_id} that is not idle."
            )
        if task_id not in soft_tasks:
            raise ValueError(
                f"CPU candidate references task_id={task_id} not in soft_tasks."
            )
        task = soft_tasks[task_id]
        if node_id not in task.nodes:
            raise ValueError(
                f"CPU candidate references node_id={node_id} not in task {task_id}."
            )
        node = task.nodes[node_id]
        if node.node_type is not NodeType.CPU:
            raise ValueError(
                f"CPU candidate references non-CPU node {task_id}:{node_id}."
            )
        if entry.remaining_time <= 0:
            raise ValueError(
                f"CPU candidate has remaining_time <= 0 for {task_id}:{job_id}:{node_id}."
            )
        task_jobs = runtime_state.active_soft_jobs.get(task_id, {})
        if job_id not in task_jobs:
            raise ValueError(
                f"CPU candidate references job_id={job_id} not in active_soft_jobs for task {task_id}."
            )
        active_job = task_jobs[job_id]
        if node_id in active_job.completed_node_ids:
            raise ValueError(
                f"CPU candidate references already-completed node {task_id}:{job_id}:{node_id}."
            )
        queue_key = (task_id, node_id)
        queue = runtime_state.soft_cpu_ready_queues.get(queue_key)
        if queue is None or not queue:
            raise ValueError(
                f"CPU candidate references empty or missing queue for {queue_key}."
            )
        if queue[0].node != node_ref:
            raise ValueError(
                f"CPU candidate ready_entry is not the queue head for {queue_key}; "
                f"expected job_id={queue[0].node.job_id}, got {job_id}."
            )


def _validate_fpga_candidates(
    fpga_candidates: list[SoftFPGABatchCandidate],
    *,
    soft_tasks: dict[TaskId, Task],
    runtime_state: RuntimeState,
) -> None:
    for candidate in fpga_candidates:
        task_id = candidate.task_id
        node_id = candidate.node_id

        if task_id not in soft_tasks:
            raise ValueError(
                f"FPGA candidate references task_id={task_id} not in soft_tasks."
            )
        task = soft_tasks[task_id]
        if node_id not in task.nodes:
            raise ValueError(
                f"FPGA candidate references node_id={node_id} not in task {task_id}."
            )
        node = task.nodes[node_id]
        if node.node_type is not NodeType.FPGA:
            raise ValueError(
                f"FPGA candidate references non-FPGA node {task_id}:{node_id}."
            )
        if node.mapped_resource != candidate.target_rp_id:
            raise ValueError(
                f"FPGA candidate target_rp_id={candidate.target_rp_id} does not match "
                f"node.mapped_resource={node.mapped_resource} for {task_id}:{node_id}."
            )
        if not candidate.instances:
            raise ValueError(
                f"FPGA candidate for {task_id}:{node_id} has no instances."
            )

        task_jobs = runtime_state.active_soft_jobs.get(task_id, {})
        for instance in candidate.instances:
            if instance.job_id not in task_jobs:
                raise ValueError(
                    f"FPGA candidate instance job_id={instance.job_id} not in active_soft_jobs "
                    f"for task {task_id}."
                )

        # FIFO prefix check
        queue_key = (task_id, node_id)
        queue = runtime_state.soft_fpga_ready_queues.get(queue_key)
        if queue is None:
            raise ValueError(
                f"FPGA candidate references missing queue for {queue_key}."
            )
        batch_size = candidate.batch_size
        if len(queue) < batch_size:
            raise ValueError(
                f"FPGA candidate batch_size={batch_size} exceeds queue length "
                f"{len(queue)} for {queue_key}."
            )
        for idx, instance in enumerate(candidate.instances):
            if queue[idx] != instance:
                raise ValueError(
                    f"FPGA candidate instance at position {idx} does not match "
                    f"queue[{idx}] for {queue_key}; "
                    f"expected job_id={queue[idx].job_id}, got {instance.job_id}."
                )

        # requires_reconfiguration consistency
        current_bitstream = runtime_state.rp_state.get(candidate.target_rp_id)
        expected_reconfig = (current_bitstream != node.bitstream)
        if candidate.requires_reconfiguration != expected_reconfig:
            raise ValueError(
                f"FPGA candidate requires_reconfiguration={candidate.requires_reconfiguration} "
                f"inconsistent with current RP state for {task_id}:{node_id}."
            )

        # StartOK: RP idle
        if runtime_state.resource_executions.get(candidate.target_rp_id) is not None:
            raise ValueError(
                f"FPGA candidate references RP {candidate.target_rp_id} that is not idle."
            )
        # StartOK: Rec idle when reconfiguration needed
        if candidate.requires_reconfiguration and runtime_state.rec_execution is not None:
            raise ValueError(
                f"FPGA candidate requires reconfiguration but Rec is busy for {task_id}:{node_id}."
            )


# ── normalization constants ───────────────────────────────────────────────────


def _compute_cpu_work_max(soft_tasks: dict[TaskId, Task]) -> float:
    """Return C_max^C: max execution_time over all soft CPU nodes."""
    # 已检查
    return max(
        float(node.execution_time)
        for task in soft_tasks.values()
        for node in task.cpu_nodes()
    )


def _compute_reconfiguration_max(soft_tasks: dict[TaskId, Task]) -> float:
    """Return R_max: max reconfiguration_time over all soft FPGA nodes."""
    # 已检查
    values = [
        float(node.reconfiguration_time)
        for task in soft_tasks.values()
        for node in task.fpga_nodes()
    ]
    if not values:
        return 0.0
    return max(values)


def _compute_fpga_occupancy_max(
    fpga_candidates: list[SoftFPGABatchCandidate],
    soft_tasks: dict[TaskId, Task],
) -> float:
    """Return C_max^F: max occupancy time across current hard-safe FPGA candidates.

    Note: uses the current hard-safe candidate set as the runtime normalisation
    constant for C_max^F.  If a static ell_max is added to the model later,
    replace this with the global maximum.
    """
    # 已检查
    result = max(
        float(
            (task_node.reconfiguration_time if c.requires_reconfiguration else 0)
            + c.batch_size * task_node.execution_time
        )
        for c in fpga_candidates
        for task_node in [soft_tasks[c.task_id].nodes[c.node_id]]
    )
    return result


def _compute_cpu_queue_length_max(runtime_state: RuntimeState) -> float:
    """Return Q_max^C(t): max queue length over all soft CPU ready queues."""
    lengths = [len(queue) for queue in runtime_state.soft_cpu_ready_queues.values()]
    return float(max(lengths, default=0))


def _compute_fpga_queue_gain_max(
    *,
    runtime_state: RuntimeState,
    fpga_candidates: list[SoftFPGABatchCandidate],
) -> float:
    """Return G_max^{Q,F}(t): max raw queue gain |Q|·ℓ across current FPGA candidates."""
    if not fpga_candidates:
        return 0.0
    return max(
        float(len(runtime_state.soft_fpga_ready_queues[(c.task_id, c.node_id)]))
        for c in fpga_candidates
    )


def _compute_fpga_max_batch_size(
    fpga_candidates: list[SoftFPGABatchCandidate],
) -> int:
    """Return B_max over the current FPGA candidate set."""

    if not fpga_candidates:
        raise ValueError("FPGA candidate set must be non-empty when computing B_max.")
    return max(candidate.batch_size for candidate in fpga_candidates)


def _proposed_fpga_selection_key(
    candidate: SoftFPGABatchCandidate,
    *,
    score: float,
) -> tuple[float, int, int, int, int]:
    """Return the proposed method's deterministic FPGA selection key.

    The max-batch-first tie-break is intentionally preserved in this revision
    so that feature-scaling changes can be evaluated independently.
    """

    return (
        score,
        candidate.batch_size,
        -candidate.task_id,
        -candidate.node_id,
        -candidate.target_rp_id,
    )


def _greedy_max_batch_selection_key(
    candidate: SoftFPGABatchCandidate,
    *,
    task: Task,
) -> tuple[int, int, int, int, int, int, tuple[int, ...]]:
    """Return the deterministic FPGA tie-break key for Greedy Max-Batch."""

    node = task.nodes[candidate.node_id]
    return (
        candidate.batch_size,
        1 if not candidate.requires_reconfiguration else 0,
        -(node.reconfiguration_time + candidate.batch_size * node.execution_time),
        -candidate.task_id,
        -candidate.node_id,
        -candidate.target_rp_id,
        tuple(-instance.job_id for instance in candidate.instances),
    )


# ── public API ────────────────────────────────────────────────────────────────


def select_soft_schedule_actions(
    *,
    runtime_state: RuntimeState,
    soft_tasks: dict[TaskId, Task],
    cpu_candidates: list[SoftCPUActionCandidate],
    fpga_candidates: list[SoftFPGABatchCandidate],
    policy: SoftSchedulingPolicy,
    scheduling_method: SchedulingMethod = SchedulingMethod.PROPOSED,
) -> SoftScheduleDecision:
    """Select soft scheduling actions from the candidate sets.

    Implements the paper's Algorithm (基于安全接纳集合的 soft 在线动作选择策略):

    CPU selection:
      For each idle CPU (ascending cpu_id order), pick the highest-scoring
      candidate from the remaining pool.  After selection, remove all
      candidates using the same CPU and all candidates for the same
      node-instance (task_id, job_id, node_id).

    FPGA selection:
      If fpga_candidates is non-empty, pick the highest-scoring candidate.
      At most one FPGA batch is selected per time step.

    Tie-breaking:
      CPU: (score, -task_id, -job_id, -node_id, -cpu_id) lexicographic max.
      FPGA: (score, batch_size, -task_id, -node_id, -target_rp_id) lex max.

    This function is purely analytical: it does NOT modify runtime_state,
    queues, schedules, resource_executions, or any job state.
    """
    # 已检查
    # ── validation ────────────────────────────────────────────────────────────
    _validate_soft_tasks(soft_tasks)
    _validate_cpu_candidates(cpu_candidates, soft_tasks=soft_tasks, runtime_state=runtime_state)
    _validate_fpga_candidates(fpga_candidates, soft_tasks=soft_tasks, runtime_state=runtime_state)

    # ── CPU normalization constants ───────────────────────────────────────────
    cpu_aoi_gain_max: float | None = None
    cpu_work_max: float | None = None
    cpu_queue_max: float | None = None
    if cpu_candidates:
        cpu_aoi_gain_max = max(
            _job_aoi_gain(
                active_job=runtime_state.active_soft_jobs[c.ready_entry.node.task_id][
                    c.ready_entry.node.job_id
                ],
                completes_job=_job_completes_on_cpu_action(
                    c,
                    runtime_state.active_soft_jobs[c.ready_entry.node.task_id][
                        c.ready_entry.node.job_id
                    ],
                    soft_tasks[c.ready_entry.node.task_id],
                ),
                latest_valid_release_time=runtime_state.latest_valid_release_times.get(
                    c.ready_entry.node.task_id
                ),
            )
            for c in cpu_candidates
        )
        cpu_work_max = _compute_cpu_work_max(soft_tasks)
        cpu_queue_max = _compute_cpu_queue_length_max(runtime_state)

    # ── FPGA normalization constants ──────────────────────────────────────────
    fpga_aoi_gain_max: float | None = None
    max_batch_size: int | None = None
    fpga_occ_max: float | None = None
    rec_max: float | None = None
    fpga_queue_max: float | None = None
    if fpga_candidates:
        fpga_aoi_gain_max = max(
            _fpga_batch_aoi_gain(
                c,
                soft_tasks[c.task_id],
                runtime_state.active_soft_jobs.get(c.task_id, {}),
                runtime_state.latest_valid_release_times.get(c.task_id),
            )
            for c in fpga_candidates
        )
        max_batch_size = _compute_fpga_max_batch_size(fpga_candidates)
        rec_max = _compute_reconfiguration_max(soft_tasks)
        fpga_occ_max = _compute_fpga_occupancy_max(fpga_candidates, soft_tasks)
        fpga_queue_max = _compute_fpga_queue_gain_max(
            runtime_state=runtime_state, fpga_candidates=fpga_candidates
        )

    # ── CPU score cache ───────────────────────────────────────────────────────
    # Key: (cpu_id, task_id, job_id, node_id)
    cpu_feature_cache: dict[tuple, CPUCandidateScoreFeatures] = {}

    def get_cpu_features(c: SoftCPUActionCandidate) -> CPUCandidateScoreFeatures:
        key = (
            c.cpu_id,
            c.ready_entry.node.task_id,
            c.ready_entry.node.job_id,
            c.ready_entry.node.node_id,
        )
        if key not in cpu_feature_cache:
            t = soft_tasks[c.ready_entry.node.task_id]
            aj = runtime_state.active_soft_jobs[c.ready_entry.node.task_id][
                c.ready_entry.node.job_id
            ]
            lvrt = runtime_state.latest_valid_release_times.get(c.ready_entry.node.task_id)
            cpu_feature_cache[key] = _build_cpu_candidate_features(
                c,
                task=t,
                active_job=aj,
                latest_valid_release_time=lvrt,
                cpu_aoi_gain_max=cpu_aoi_gain_max,  # type: ignore[arg-type]
                cpu_work_max=cpu_work_max,  # type: ignore[arg-type]
                cpu_queue_length_max=cpu_queue_max,  # type: ignore[arg-type]
                policy=policy,
                runtime_state=runtime_state,
            )
        return cpu_feature_cache[key]

    def get_cpu_score(c: SoftCPUActionCandidate) -> float:
        return get_cpu_features(c).total_score

    # ── FPGA score cache ──────────────────────────────────────────────────────
    # Key: (task_id, node_id, target_rp_id, instances_tuple)
    fpga_feature_cache: dict[tuple, FPGACandidateScoreFeatures] = {}

    def get_fpga_features(c: SoftFPGABatchCandidate) -> FPGACandidateScoreFeatures:
        key = (
            c.task_id,
            c.node_id,
            c.target_rp_id,
            tuple((inst.task_id, inst.job_id, inst.node_id) for inst in c.instances),
        )
        if key not in fpga_feature_cache:
            t = soft_tasks[c.task_id]
            ajs = runtime_state.active_soft_jobs.get(c.task_id, {})
            lvrt = runtime_state.latest_valid_release_times.get(c.task_id)
            fpga_feature_cache[key] = _build_fpga_candidate_features(
                c,
                task=t,
                active_jobs=ajs,
                latest_valid_release_time=lvrt,
                fpga_aoi_gain_max=fpga_aoi_gain_max,  # type: ignore[arg-type]
                max_batch_size=max_batch_size,  # type: ignore[arg-type]
                reconfiguration_max=rec_max,  # type: ignore[arg-type]
                fpga_occupancy_max=fpga_occ_max,  # type: ignore[arg-type]
                fpga_queue_gain_max=fpga_queue_max,  # type: ignore[arg-type]
                policy=policy,
                runtime_state=runtime_state,
            )
        return fpga_feature_cache[key]

    def get_fpga_score(c: SoftFPGABatchCandidate) -> float:
        return get_fpga_features(c).total_score

    # ── CPU greedy selection ──────────────────────────────────────────────────
    selected_cpu_actions: list[SoftCPUActionCandidate] = []
    remaining: list[SoftCPUActionCandidate] = list(cpu_candidates)

    for cpu_id in sorted({c.cpu_id for c in cpu_candidates}):
        pool = [c for c in remaining if c.cpu_id == cpu_id]
        if not pool:
            continue

        best = max(
            pool,
            key=lambda c: (
                get_cpu_score(c),
                -c.ready_entry.node.task_id,
                -c.ready_entry.node.job_id,
                -c.ready_entry.node.node_id,
                -c.cpu_id,
            ),
        )
        selected_cpu_actions.append(best)

        selected_instance = (
            best.ready_entry.node.task_id,
            best.ready_entry.node.job_id,
            best.ready_entry.node.node_id,
        )
        remaining = [
            c
            for c in remaining
            if c.cpu_id != cpu_id
            and (
                c.ready_entry.node.task_id,
                c.ready_entry.node.job_id,
                c.ready_entry.node.node_id,
            )
            != selected_instance
        ]

    # ── FPGA greedy selection ─────────────────────────────────────────────────
    selected_fpga: SoftFPGABatchCandidate | None = None
    if fpga_candidates:
        if scheduling_method is SchedulingMethod.GREEDY_MAX_BATCH:
            selected_fpga = max(
                fpga_candidates,
                key=lambda c: _greedy_max_batch_selection_key(
                    c,
                    task=soft_tasks[c.task_id],
                ),
            )
        else:
            selected_fpga = max(
                fpga_candidates,
                key=lambda c: _proposed_fpga_selection_key(
                    c,
                    score=get_fpga_score(c),
                ),
            )

    return SoftScheduleDecision(
        cpu_actions=tuple(selected_cpu_actions),
        fpga_batch=selected_fpga,
    )
