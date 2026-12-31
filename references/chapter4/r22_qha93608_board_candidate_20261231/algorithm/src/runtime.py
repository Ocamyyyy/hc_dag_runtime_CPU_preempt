"""Initialize and advance the runtime state machine for hard/soft DAG jobs.

Implemented runtime stages currently include:
- runtime-state initialization,
- schedule boundary advance,
- hard job renew,
- soft job arrival,
- soft scheduling selection and commit,
- soft CPU one-unit progress,
- next-boundary soft CPU completion propagation,
- soft job AoI update and cleanup.
"""

from __future__ import annotations

import enum
from collections import deque
from dataclasses import dataclass, field

from src.baselines import (
    SchedulingMethod,
    get_soft_fpga_candidate_provider,
    method_uses_hard_replanning,
)

from src.hard_rta import HardRTAResult
from src.hard_schedule import (
    CPUExecutionInterval,
    HardJobSchedule,
    HardNodeScheduleEntry,
    HardNodeRef,
    HardSchedule,
    HardScheduleEventKind,
    StaticHardScheduleAuxiliaryState,
    StaticHardScheduleTemporaryState,
    TemporaryHardReadyNode,
    TemporaryRunningHardCPUNode,
    TemporarySoftBatchRef,
    _enqueue_ready_node,
    _push_event,
    generate_static_hard_schedule,
)
from src.model import Job, NodeType, ResourceId, Task, TaskId
from src.platform import Platform
from src.policy import SoftScheduleDecision, SoftSchedulingPolicy
from src.runtime_state import (
    ActiveSoftJob,
    ExecutionKind,
    ExecutionRef,
    RuntimeState,
    SoftReadyQueueKey,
)
from src.soft_schedule import (
    SoftCPUReadyEntry,
    SoftFPGABatch,
    SoftFPGASchedule,
    SoftNodeInstanceRef,
    submit_batch_candidate,
)
from src.admission import (
    SoftCPUActionCandidate,
    SoftFPGABatchCandidate,
    _collect_unstarted_hard_fpga_nodes_by_rp,
    _minimum_unstarted_config_start,
    _collect_affected_job_paths,
    _compute_rec_direction_delay,
)


@dataclass(slots=True, frozen=True)
class SoftScheduleCommitResult:
    """Bundle the selected soft decision with runtime commit side effects."""

    decision: SoftScheduleDecision
    submitted_batch: SoftFPGABatch | None = None
    slack_enabled_batch_admitted: bool = False
    submitted_fpga_instance_wait_times: tuple[int, ...] = ()


@dataclass(slots=True, frozen=True)
class RuntimeExecutionSnapshot:
    """Snapshot the actual execution state over one half-open runtime interval."""

    start: int
    end: int
    resource_executions: dict[ResourceId, ExecutionRef | SoftCPUReadyEntry | None]
    rec_execution: ExecutionRef | None
    active_batches: dict[int, SoftFPGABatch]


@dataclass(slots=True, frozen=True)
class SoftJobReleaseEvent:
    """Record one observable soft-job release attempt."""

    task_id: int
    job_id: int
    release_time: int
    dropped: bool


@dataclass(slots=True, frozen=True)
class SoftJobCompletionEvent:
    """Record one observable soft-job completion."""

    task_id: int
    job_id: int
    release_time: int
    completion_time: int


@dataclass(slots=True, frozen=True)
class HardJobCompletionEvent:
    """Record one observable hard-job completion before renew."""

    task_id: int
    job_id: int
    release_time: int
    completion_time: int
    absolute_deadline: int


@dataclass(slots=True, frozen=True)
class RuntimeStepResult:
    """Return the observable result of one full runtime state-machine step."""

    time: int
    next_time: int
    hard_renew_fired: bool
    soft_cpu_actions: tuple[SoftCPUActionCandidate, ...]
    soft_fpga_batch: SoftFPGABatchCandidate | None
    submitted_fpga_batch: SoftFPGABatch | None
    execution_snapshot: RuntimeExecutionSnapshot
    soft_job_release_events: tuple[SoftJobReleaseEvent, ...] = ()
    soft_job_completion_events: tuple[SoftJobCompletionEvent, ...] = ()
    hard_job_completion_events: tuple[HardJobCompletionEvent, ...] = ()
    slack_enabled_batch_admitted: bool = False
    submitted_fpga_instance_wait_times: tuple[int, ...] = ()
    soft_npu_action: dict | None = None


@dataclass(slots=True, frozen=True)
class PathSlackUpdateRecord:
    """Record one committed soft-batch deduction applied to one hard path slack."""

    time: int
    task_id: TaskId
    job_id: int
    path_id: int
    old_slack: float
    deducted_delay: float
    new_slack: float
    soft_task_id: int
    soft_node_id: int
    batch_size: int
    target_rp_id: int


@dataclass(slots=True, frozen=True)
class HardPathSlackFailureDiagnostics:
    """Store one negative-hard-path-slack failure snapshot."""

    current_time: int
    hard_task_id: int
    hard_job_id: int
    path_id: int
    old_finish: int
    new_finish: int
    measured_delay: int
    old_slack: float
    hard_job_release_time: int
    hard_job_absolute_deadline: int
    soft_task_id: int
    soft_node_id: int
    soft_batch_size: int
    target_rp_id: int
    requires_reconfiguration: bool
    configuration_time: int
    execution_time: int
    occupancy_time: int
    candidate_config_start: int
    candidate_config_end: int
    candidate_execution_end: int


class HardPathSlackReplanError(ValueError):
    """Raised when one soft-batch replan would drive a hard-path slack negative."""

    def __init__(
        self,
        message: str,
        *,
        diagnostics: HardPathSlackFailureDiagnostics,
        admission_diagnostic: object | None = None,
    ) -> None:
        super().__init__(message)
        self.diagnostics = diagnostics
        self.admission_diagnostic = admission_diagnostic


SLACK_TOLERANCE = 1e-9


class HardSafetyValidationMode(enum.Enum):
    """Controls hard-safety validation strictness for soft FPGA batch replan."""

    SAFE_RUNTIME_FALLBACK = "safe_runtime_fallback"
    THEORY_FAIL_FAST = "theory_fail_fast"


@dataclass(slots=True, frozen=True)
class HardJobSoftDelayCharge:
    """Record one per-job charged delay applied to path slack after soft FPGA replan."""

    current_time: int
    hard_task_id: int
    hard_job_id: int
    old_sink_finish: int
    new_sink_finish: int
    observed_sink_delay: int
    affected_by_rec: bool
    affected_by_target_rp: bool
    rec_delay: float
    rp_delay: float
    analytical_soft_delay: float
    charged_soft_delay: float
    soft_task_id: int
    soft_node_id: int
    batch_size: int
    target_rp_id: int
    requires_reconfiguration: bool
    absolute_deadline: int
    new_sink_finish_safe: bool


class AnalyticalAdmissionDeadlineViolation(RuntimeError):
    """Raised when the post-replan sink finish exceeds the hard job deadline."""

    def __init__(self, message: str, *, charge: HardJobSoftDelayCharge) -> None:
        super().__init__(message)
        self.charge = charge


class ActualHardDeadlineMiss(RuntimeError):
    """Raised when a completed hard job's completion_time exceeds its absolute_deadline."""

    def __init__(
        self,
        message: str,
        *,
        event: HardJobCompletionEvent,
        charge_history: list[HardJobSoftDelayCharge],
    ) -> None:
        super().__init__(message)
        self.event = event
        self.charge_history = charge_history


def create_active_soft_job(
    task: Task,
    *,
    job_id: int,
    release_time: int,
) -> ActiveSoftJob:
    """Create one lightweight active soft job from a soft task template."""
    # 已检查

    if not task.is_soft():
        raise ValueError("create_active_soft_job only accepts soft tasks.")
    if task.deadline is not None:
        raise ValueError(f"Soft task {task.task_id} must satisfy deadline=None.")
    if task.priority is not None:
        raise ValueError(f"Soft task {task.task_id} must satisfy priority=None.")
    return ActiveSoftJob(
        task_id=task.task_id,
        job_id=job_id,
        release_time=release_time,
        remaining_pred_count={
            node_id: len(node.predecessors)
            for node_id, node in task.nodes.items()
        },
    )


def initialize_runtime(
    hard_tasks: list[Task],
    soft_tasks: list[Task],
    platform: Platform,
    hard_rta_result: HardRTAResult,
) -> RuntimeState:
    """Initialize runtime state using the first hard job of each hard task."""
    # 已检查


    # 初始化一个空的 RuntimeState
    validated_soft_task_ids: set[int] = set()
    soft_cpu_ready_queues: dict[SoftReadyQueueKey, deque[SoftCPUReadyEntry]] = {}
    soft_fpga_ready_queues: dict[SoftReadyQueueKey, deque[SoftNodeInstanceRef]] = {}
    active_soft_jobs: dict[int, dict[int, ActiveSoftJob]] = {}
    next_soft_job_ids: dict[int, int] = {}

    for task in soft_tasks:
        if not task.is_soft():
            raise ValueError("initialize_runtime only accepts soft tasks in soft_tasks.")
        if task.deadline is not None:
            raise ValueError(f"Soft task {task.task_id} must satisfy deadline=None.")
        if task.priority is not None:
            raise ValueError(f"Soft task {task.task_id} must satisfy priority=None.")
        if task.max_active_jobs is None:
            raise ValueError(f"Soft task {task.task_id} must define max_active_jobs.")
        if task.task_id in validated_soft_task_ids:
            raise ValueError(f"Duplicate soft task_id {task.task_id} in initialize_runtime.")
        validated_soft_task_ids.add(task.task_id)
        task.validate_dag()

        active_soft_jobs[task.task_id] = {}
        next_soft_job_ids[task.task_id] = 1
        for node in task.cpu_nodes():
            if node.mapped_resource is not None:
                raise ValueError(f"Soft CPU node {task.task_id}:{node.node_id} must keep mapped_resource=None.")
            soft_cpu_ready_queues[(task.task_id, node.node_id)] = deque()
        for node in task.fpga_nodes():
            if node.mapped_resource not in platform.rps:
                raise ValueError(
                    f"Soft FPGA node {task.task_id}:{node.node_id} must map to one RP resource."
                )
            soft_fpga_ready_queues[(task.task_id, node.node_id)] = deque()

    runtime_state = RuntimeState(
        time=0,
        hard_schedule=None,
        soft_fpga_schedule=SoftFPGASchedule(),
        active_soft_jobs=active_soft_jobs,
        next_soft_job_ids=next_soft_job_ids,
        soft_cpu_ready_queues=soft_cpu_ready_queues,
        soft_fpga_ready_queues=soft_fpga_ready_queues,
        resource_executions={resource_id: None for resource_id in platform.all_resource_ids()},
        rec_execution=None,
        rp_state=platform.get_initial_rp_state(),
        next_batch_id=1,
        latest_valid_release_times={task.task_id: None for task in soft_tasks},
    )
    runtime_state.unified_admission=any(node.node_type is NodeType.NPU for task in [*hard_tasks,*soft_tasks] for node in task.nodes.values())
    runtime_state.soft_npu_ready_queues={(task.task_id,node.node_id):deque()
        for task in soft_tasks for node in task.nodes.values() if node.node_type is NodeType.NPU}
    runtime_state.base_path_slacks={task_id:dict(result.delta_base)
        for task_id,result in hard_rta_result.task_results.items()}
    hard_schedule = HardSchedule()
    task_by_id = {task.task_id: task for task in hard_tasks}

    temporary_state = StaticHardScheduleTemporaryState(
        event_table=[],
        ready_queues={resource_id: [] for resource_id in platform.all_resource_ids()},
        resource_execution={resource_id: None for resource_id in platform.all_resource_ids()},
        rec_execution=None,
    )
    auxiliary_state = StaticHardScheduleAuxiliaryState(
        current_time=0,
        remaining_pred_count={},
    )

    for task in sorted(hard_tasks, key=lambda current_task: current_task.task_id):
        if not task.is_hard():
            raise ValueError("initialize_runtime only accepts hard tasks in hard_tasks.")
        try:
            task_rta_result = hard_rta_result.task_results[task.task_id]
        except KeyError as exc:
            raise ValueError(f"Missing hard RTA result for task {task.task_id}.") from exc
        if not task_rta_result.schedulable:
            raise ValueError(f"Hard task {task.task_id} is not schedulable and cannot initialize runtime.")
        # 用 hard RTA 结果创建 first hard job
        first_job = Job.from_task(
            task=task,
            job_id=1,
            release_time=task.phase,
            path_slack_template=task_rta_result.delta_base,
        )
        hard_schedule.add_job(
            HardJobSchedule(
                job=first_job,
                node_schedules={
                    node_id: HardNodeScheduleEntry(node_id=node_id)
                    for node_id in sorted(task.nodes)
                },
            )
        )
        # 初始化这个 job 的 remaining_pred_count
        auxiliary_state.remaining_pred_count[(task.task_id, 1)] = dict(first_job.remaining_pred_count)
        _push_event(
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
            time=task.phase,
            kind=HardScheduleEventKind.JOB_ARRIVAL,
            task_id=task.task_id,
            job_id=1,
        )   # 为 first job 压入一个 JOB_ARRIVAL 事件

    generate_static_hard_schedule(
        tasks=task_by_id,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=hard_schedule,
        start_time=0,
    )

    runtime_state.hard_schedule = hard_schedule
    return runtime_state


def advance_schedule_stage(
    runtime_state: RuntimeState,
    *,
    hard_tasks: dict[TaskId, Task] | list[Task],
    soft_tasks: dict[TaskId, Task] | list[Task],
    platform: Platform,
) -> RuntimeState:
    """Project schedule boundaries at ``runtime_state.time`` into runtime resource state."""
    # 已检查

    hard_task_by_id = (
        hard_tasks
        if isinstance(hard_tasks, dict)
        else {task.task_id: task for task in hard_tasks}
    )
    soft_task_by_id = (
        soft_tasks
        if isinstance(soft_tasks, dict)
        else {task.task_id: task for task in soft_tasks}
    )

    _advance_schedule_stage_with_events(
        runtime_state=runtime_state,
        hard_task_by_id=hard_task_by_id,
        soft_task_by_id=soft_task_by_id,
        platform=platform,
    )
    return runtime_state


def _advance_schedule_stage_with_events(
    *,
    runtime_state: RuntimeState,
    hard_task_by_id: dict[TaskId, Task],
    soft_task_by_id: dict[TaskId, Task],
    platform: Platform,
) -> tuple[SoftJobCompletionEvent, ...]:
    """Advance boundary stages and return soft-job completion events."""

    _process_schedule_end_boundaries(
        runtime_state,
        hard_task_by_id=hard_task_by_id,
        soft_task_by_id=soft_task_by_id,
        platform=platform,
    )
    _process_soft_cpu_completion_boundaries(
        runtime_state,
        soft_task_by_id=soft_task_by_id,
        platform=platform,
    )
    completion_events = _process_completed_soft_jobs(runtime_state, soft_task_by_id=soft_task_by_id)
    _process_schedule_start_boundaries(
        runtime_state,
        hard_task_by_id=hard_task_by_id,
        soft_task_by_id=soft_task_by_id,
        platform=platform,
    )
    return completion_events


def soft_cpu_progress_stage(
    runtime_state: RuntimeState,
    *,
    platform: Platform,
) -> RuntimeState:
    """Advance soft CPU execution by one unit over the interval ``[t, t+1)``.

    This stage only decrements ``SoftCPUReadyEntry.remaining_time`` for CPUs
    currently executing soft CPU nodes.  Node completion, CPU release,
    successor propagation, and AoI updates are deferred to the next call to
    ``advance_schedule_stage()`` at time ``t+1``.
    """

    for cpu_id in sorted(platform.cpu_ids()):
        execution = runtime_state.resource_executions.get(cpu_id)
        if execution is None:
            continue
        if isinstance(execution, SoftCPUReadyEntry):
            if execution.remaining_time <= 0:
                raise ValueError(
                    "soft_cpu_progress_stage encountered a soft CPU execution with non-positive "
                    f"remaining_time on CPU {cpu_id}: remaining_time={execution.remaining_time}."
                )
            execution.consume_one_unit()
            continue

        if isinstance(execution, ExecutionRef):
            if execution.kind is ExecutionKind.HARD_NODE:
                continue
            raise ValueError(
                "soft_cpu_progress_stage encountered an illegal non-hard execution payload on a CPU: "
                f"cpu_id={cpu_id}, execution={execution}."
            )

        raise ValueError(
            f"soft_cpu_progress_stage encountered an unsupported CPU execution payload on CPU {cpu_id}: "
            f"{execution}."
        )

    runtime_state.time += 1
    return runtime_state


def renew_hard_jobs_stage(
    runtime_state: RuntimeState,
    *,
    hard_tasks: dict[TaskId, Task] | list[Task],
    platform: Platform,
    hard_rta_result: HardRTAResult,
) -> RuntimeState:
    """Renew completed hard jobs and regenerate future hard schedule intervals."""
    hard_task_by_id = (
        hard_tasks
        if isinstance(hard_tasks, dict)
        else {task.task_id: task for task in hard_tasks}
    )
    _renew_hard_jobs_stage_with_events(
        runtime_state=runtime_state,
        hard_task_by_id=hard_task_by_id,
        platform=platform,
        hard_rta_result=hard_rta_result,
    )
    return runtime_state


def _renew_hard_jobs_stage_with_events(
    *,
    runtime_state: RuntimeState,
    hard_task_by_id: dict[TaskId, Task],
    platform: Platform,
    hard_rta_result: HardRTAResult,
    hard_safety_validation_mode: HardSafetyValidationMode = HardSafetyValidationMode.SAFE_RUNTIME_FALLBACK,
    charge_ledger: dict[tuple[int, int], list[HardJobSoftDelayCharge]] | None = None,
) -> tuple[HardJobCompletionEvent, ...]:
    """Renew completed hard jobs and return observable hard completion events."""
    # 已检查（除了对于 soft CPU 节点的抢占和 soft FPGA batch 的保持执行）

    # 判断这次是否需要 renew
    hard_schedule = _require_hard_schedule(runtime_state)
    completed_job_schedules = [
        job_schedule
        for _, job_schedule in sorted(hard_schedule.jobs.items())
        if not job_schedule.node_schedules
    ]
    if not completed_job_schedules:
        return ()

    completion_events = tuple(
        HardJobCompletionEvent(
            task_id=job_schedule.job.task_id,
            job_id=job_schedule.job.job_id,
            release_time=job_schedule.job.release_time,
            completion_time=runtime_state.time,
            absolute_deadline=job_schedule.job.absolute_deadline,
        )
        for job_schedule in completed_job_schedules
    )

    if hard_safety_validation_mode is HardSafetyValidationMode.THEORY_FAIL_FAST:
        for event in completion_events:
            if event.completion_time > event.absolute_deadline:
                raise ActualHardDeadlineMiss(
                    f"Hard job task_id={event.task_id} job_id={event.job_id} completed at "
                    f"{event.completion_time} after deadline {event.absolute_deadline}.",
                    event=event,
                    charge_history=list(charge_ledger.get((event.task_id, event.job_id), []))
                    if charge_ledger is not None
                    else [],
                )

    # 对每个 completed hard job，创建下一周期 job
    new_job_schedules: list[HardJobSchedule] = []
    for completed_job_schedule in completed_job_schedules:
        completed_job = completed_job_schedule.job
        if not completed_job.completed:
            raise ValueError(
                "Detected empty hard schedule entry for a job that is not marked completed: "
                f"task_id={completed_job.task_id}, job_id={completed_job.job_id}."
            )
        task = _require_task(hard_task_by_id, completed_job.task_id, label="hard")
        try:
            task_rta_result = hard_rta_result.task_results[completed_job.task_id]
        except KeyError as exc:
            raise ValueError(
                f"Missing hard RTA result for renewed task {completed_job.task_id}."
            ) from exc
        next_job = Job.from_task(
            task=task,
            job_id=completed_job.job_id + 1,
            release_time=completed_job.release_time + task.period,
            path_slack_template=task_rta_result.delta_base,
        )
        if runtime_state.unified_admission:
            for path_id in next_job.path_slack:
                key=(task.task_id,next_job.release_time,path_id)
                next_job.path_slack[path_id]-=runtime_state.future_path_reservations.pop(key,0.)
                if next_job.path_slack[path_id]<-SLACK_TOLERANCE:
                    raise RuntimeError('Future Job inherited negative path budget')
        new_job_schedules.append(
            HardJobSchedule(
                job=next_job,
                node_schedules={
                    node_id: HardNodeScheduleEntry(node_id=node_id)
                    for node_id in sorted(task.nodes)
                },
            )
        )

    # 计算 replan_time
    replan_time = min(job_schedule.job.release_time for job_schedule in new_job_schedules)
    if replan_time < runtime_state.time:
        raise ValueError(
            "Hard renew computed a replan_time earlier than the current runtime time: "
            f"replan_time={replan_time}, time={runtime_state.time}."
        )
    # temporary_state 对应静态规划器的四个临时变量，auxiliary_state 则主要保存每个 hard job 的临时 remaining_pred_count
    fixed_resource_ids: set[ResourceId] = set()
    temporary_state = StaticHardScheduleTemporaryState(
        event_table=[],
        ready_queues={
            resource_id: []
            for resource_id in platform.all_resource_ids()
        },
        resource_execution={
            resource_id: None
            for resource_id in platform.all_resource_ids()
        },
        rec_execution=None,
    )
    auxiliary_state = StaticHardScheduleAuxiliaryState(
        current_time=replan_time,
        remaining_pred_count={},
    )

    completed_keys = {
        (job_schedule.job.task_id, job_schedule.job.job_id)
        for job_schedule in completed_job_schedules
    }
    existing_job_schedules = [
        job_schedule
        for key, job_schedule in sorted(hard_schedule.jobs.items())
        if key not in completed_keys
    ]

    for job_schedule in existing_job_schedules:
        auxiliary_state.remaining_pred_count[(job_schedule.job.task_id, job_schedule.job.job_id)] = dict(
            job_schedule.job.remaining_pred_count
        )   # 对 existing hard jobs，复制一份当前真实的 remaining_pred_count
    for job_schedule in new_job_schedules:
        auxiliary_state.remaining_pred_count[(job_schedule.job.task_id, job_schedule.job.job_id)] = dict(
            job_schedule.job.remaining_pred_count
        )   # 对 new hard jobs，也初始化一份自己的 remaining_pred_count

    # 为 release_time > replan_time 的 existing jobs 统一注册 JOB_ARRIVAL 事件
    unreleased_existing_job_keys: set[tuple[TaskId, int]] = set()
    for job_schedule in existing_job_schedules:
        job = job_schedule.job
        if job.release_time <= replan_time:
            continue
        job_key = (job.task_id, job.job_id)
        unreleased_existing_job_keys.add(job_key)
        _push_event(
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
            time=job.release_time,
            kind=HardScheduleEventKind.JOB_ARRIVAL,
            task_id=job.task_id,
            job_id=job.job_id,
        )

    # 推演 (time, replan_time] 内必然完成的 existing hard 节点，更新临时 remaining_pred_count
    _propagate_pred_completion_until_replan(
        existing_job_schedules=existing_job_schedules,
        hard_task_by_id=hard_task_by_id,
        auxiliary_state=auxiliary_state,
        unreleased_job_keys=unreleased_existing_job_keys,
        replan_time=replan_time,
    )
    # 对 existing hard CPU 节点，把当前 remaining schedule 拆成三类
    _extract_existing_cpu_future_workload(
        existing_job_schedules=existing_job_schedules,
        new_job_schedules=new_job_schedules,
        hard_task_by_id=hard_task_by_id,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        fixed_resource_ids=fixed_resource_ids,
        unreleased_job_keys=unreleased_existing_job_keys,
        replan_time=replan_time,
    )
    # 对 existing hard FPGA 节点，把当前 remaining schedule 拆成三类
    _extract_existing_fpga_future_workload(
        existing_job_schedules=existing_job_schedules,
        hard_task_by_id=hard_task_by_id,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        fixed_resource_ids=fixed_resource_ids,
        unreleased_job_keys=unreleased_existing_job_keys,
        replan_time=replan_time,
    )
    # 把 active soft FPGA batch 恢复到 temporary planning state
    _restore_active_soft_batches_to_temporary_state(
        runtime_state=runtime_state,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        fixed_resource_ids=fixed_resource_ids,
        replan_time=replan_time,
    )

    # 把 completed old jobs 删掉，把 new jobs 和 JOB_ARRIVAL 事件加入
    for completed_job_schedule in completed_job_schedules:
        hard_schedule.jobs.pop((completed_job_schedule.job.task_id, completed_job_schedule.job.job_id), None)
    for new_job_schedule in new_job_schedules:
        hard_schedule.add_job(new_job_schedule)
        _push_event(
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
            time=new_job_schedule.job.release_time,
            kind=HardScheduleEventKind.JOB_ARRIVAL,
            task_id=new_job_schedule.job.task_id,
            job_id=new_job_schedule.job.job_id,
        )

    generate_static_hard_schedule(
        tasks=hard_task_by_id,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=hard_schedule,
        start_time=replan_time,
        validation_mode="remaining",
    )

    # replan_time == time 时，调用完静态调度器后恢复 runtime 现场
    if replan_time == runtime_state.time:
        _restore_runtime_execution_after_immediate_renew(
            runtime_state=runtime_state,
            hard_task_by_id=hard_task_by_id,
            fixed_resource_ids=fixed_resource_ids,
        )

    return completion_events


def soft_job_arrival_stage(
    runtime_state: RuntimeState,
    *,
    soft_tasks: dict[TaskId, Task] | list[Task],
) -> RuntimeState:
    """Process soft-job arrivals at the current runtime time.

    For each soft task whose periodic arrival condition is met at `runtime_state.time`,
    unconditionally allocates a new job id. If the task's active-job capacity is not yet
    exhausted, creates an `ActiveSoftJob` and enqueues all source nodes; otherwise the
    allocated job id is consumed but no job object is created (silent drop).
    """
    # 已检查
    if isinstance(soft_tasks, dict):
        soft_task_by_id = soft_tasks
    else:
        soft_task_by_id = {}
        for task in soft_tasks:
            if task.task_id in soft_task_by_id:
                raise ValueError(f"Duplicate soft task_id {task.task_id} in soft_tasks list.")
            soft_task_by_id[task.task_id] = task
    _validate_soft_arrival_inputs(runtime_state, soft_task_by_id)

    _soft_job_arrival_stage_with_events(
        runtime_state=runtime_state,
        soft_task_by_id=soft_task_by_id,
    )
    return runtime_state


def _soft_job_arrival_stage_with_events(
    *,
    runtime_state: RuntimeState,
    soft_task_by_id: dict[TaskId, Task],
) -> tuple[SoftJobReleaseEvent, ...]:
    """Process soft arrivals and return structured release events."""

    _validate_soft_arrival_inputs(runtime_state, soft_task_by_id)
    time = runtime_state.time
    events: list[SoftJobReleaseEvent] = []

    for task_id in sorted(soft_task_by_id):
        task = soft_task_by_id[task_id]
        if time < task.phase:
            continue
        if (time - task.phase) % task.period != 0:
            continue

        job_id = runtime_state.allocate_next_soft_job_id(task.task_id)
        dropped = runtime_state.active_soft_job_count(task.task_id) >= task.max_active_jobs
        events.append(
            SoftJobReleaseEvent(
                task_id=task.task_id,
                job_id=job_id,
                release_time=time,
                dropped=dropped,
            )
        )
        if dropped:
            continue

        active_job = create_active_soft_job(task, job_id=job_id, release_time=time)
        runtime_state.add_active_soft_job(active_job)

        for node_id in sorted(task.source_node_ids()):
            node = task.nodes[node_id]
            node_ref = SoftNodeInstanceRef(
                task_id=task.task_id,
                job_id=job_id,
                node_id=node_id,
            )
            if node.node_type is NodeType.CPU:
                runtime_state.enqueue_soft_cpu_node(
                    SoftCPUReadyEntry(node=node_ref, remaining_time=node.execution_time)
                )
            elif node.node_type is NodeType.NPU:
                runtime_state.enqueue_soft_npu_node(node_ref)
            else:
                runtime_state.enqueue_soft_fpga_node(node_ref)

    return tuple(events)


def _validate_soft_arrival_inputs(
    runtime_state: RuntimeState,
    soft_task_by_id: dict[TaskId, Task],
) -> tuple[SoftJobCompletionEvent, ...]:
    for task_id, task in soft_task_by_id.items():
        if task_id != task.task_id:
            raise ValueError(
                f"soft_tasks dict key {task_id} does not match task.task_id {task.task_id}."
            )

        if not task.is_soft():
            raise ValueError(f"Task {task_id} is not a soft task.")
        if task.deadline is not None:
            raise ValueError(f"Soft task {task_id} must have deadline=None.")
        if task.priority is not None:
            raise ValueError(f"Soft task {task_id} must have priority=None.")
        if task.max_active_jobs is None:
            raise ValueError(f"Soft task {task_id} must define max_active_jobs.")
        if task.max_active_jobs <= 0:
            raise ValueError(f"Soft task {task_id} max_active_jobs must be > 0.")
        if task.period <= 0:
            raise ValueError(f"Soft task {task_id} period must be > 0.")
        task.validate_dag()

        if task_id not in runtime_state.next_soft_job_ids:
            raise ValueError(
                f"Soft task {task_id} is not registered in runtime_state.next_soft_job_ids. "
                "Call initialize_runtime first."
            )
        if task_id not in runtime_state.active_soft_jobs:
            raise ValueError(
                f"Soft task {task_id} is not registered in runtime_state.active_soft_jobs. "
                "Call initialize_runtime first."
            )
        for node in task.cpu_nodes():
            key: SoftReadyQueueKey = (task_id, node.node_id)
            if key not in runtime_state.soft_cpu_ready_queues:
                raise ValueError(
                    f"Soft CPU ready queue missing for (task_id={task_id}, node_id={node.node_id}). "
                    "Call initialize_runtime first."
                )
        for node in task.fpga_nodes():
            key = (task_id, node.node_id)
            if key not in runtime_state.soft_fpga_ready_queues:
                raise ValueError(
                    f"Soft FPGA ready queue missing for (task_id={task_id}, node_id={node.node_id}). "
                    "Call initialize_runtime first."
                )


def soft_schedule_selection_stage(
    runtime_state: RuntimeState,
    *,
    hard_tasks: dict[TaskId, Task] | list[Task],
    soft_tasks: dict[TaskId, Task] | list[Task],
    platform: Platform,
    policy: "SoftSchedulingPolicy",
    scheduling_method: SchedulingMethod = SchedulingMethod.PROPOSED,
) -> RuntimeState:
    """Select and commit soft CPU and FPGA scheduling actions at the current time.

    Implements the paper's soft-schedule-selection stage:
        Σ_4(t) = F_sel(Σ_3(t), A^{S,C}(t), A^{S,F}(t))

    The stage is split into three sub-steps:
        1. Generate soft CPU action candidates (C^{S,C}(t)).
        2. Generate hard-safe soft FPGA batch candidates (C^{S,F}(t)).
        3. Apply the online policy Π^S to select and commit actions.

    This function coordinates the three sub-steps:
        cpu_candidates  ← admission.generate_soft_cpu_action_candidates(...)
        fpga_candidates ← admission.generate_safe_soft_fpga_batch_candidates(...)
        decision        ← policy.select_soft_schedule_actions(...)
        _apply_selected_soft_cpu_actions(...)
        _commit_soft_fpga_batch_and_replan_hard_schedule(...) if FPGA selected
    """
    _select_and_commit_soft_schedule_stage(
        runtime_state=runtime_state,
        hard_tasks=hard_tasks,
        soft_tasks=soft_tasks,
        platform=platform,
        policy=policy,
        scheduling_method=scheduling_method,
    )
    return runtime_state


def _select_and_commit_soft_schedule_stage(
    *,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task] | list[Task],
    soft_tasks: dict[TaskId, Task] | list[Task],
    platform: Platform,
    policy: SoftSchedulingPolicy,
    scheduling_method: SchedulingMethod = SchedulingMethod.PROPOSED,
    path_slack_update_history: list[PathSlackUpdateRecord] | None = None,
    hard_safety_validation_mode: HardSafetyValidationMode = HardSafetyValidationMode.SAFE_RUNTIME_FALLBACK,
    charge_ledger: dict[tuple[int, int], list[HardJobSoftDelayCharge]] | None = None,
) -> SoftScheduleCommitResult:
    """Generate candidates, select one soft decision, and commit it."""

    if runtime_state.unified_admission:
        from src.unified_admission import select_and_commit
        return select_and_commit(runtime_state,hard_tasks,soft_tasks,platform,policy)
    from src.admission import (
        generate_soft_cpu_action_candidates,
        is_static_window_safe_candidate,
    )
    from src.policy import select_soft_schedule_actions

    hard_task_by_id = (
        hard_tasks
        if isinstance(hard_tasks, dict)
        else {task.task_id: task for task in hard_tasks}
    )
    soft_task_by_id = (
        soft_tasks
        if isinstance(soft_tasks, dict)
        else {task.task_id: task for task in soft_tasks}
    )

    cpu_candidates = generate_soft_cpu_action_candidates(
        runtime_state=runtime_state,
        soft_tasks=soft_task_by_id,
        platform=platform,
    )

    soft_fpga_candidate_provider = get_soft_fpga_candidate_provider(scheduling_method)
    fpga_candidates = soft_fpga_candidate_provider(
        runtime_state=runtime_state,
        hard_tasks=hard_task_by_id,
        soft_tasks=soft_task_by_id,
        platform=platform,
    )

    decision = select_soft_schedule_actions(
        runtime_state=runtime_state,
        soft_tasks=soft_task_by_id,
        cpu_candidates=cpu_candidates,
        fpga_candidates=fpga_candidates,
        policy=policy,
        scheduling_method=scheduling_method,
    )

    _apply_selected_soft_cpu_actions(
        runtime_state=runtime_state,
        selected_actions=decision.cpu_actions,
    )

    submitted_batch: SoftFPGABatch | None = None
    slack_enabled_batch_admitted = False
    submitted_fpga_instance_wait_times: tuple[int, ...] = ()
    if decision.fpga_batch is not None:
        if scheduling_method is SchedulingMethod.PROPOSED:
            slack_enabled_batch_admitted = not is_static_window_safe_candidate(
                candidate=decision.fpga_batch,
                runtime_state=runtime_state,
                hard_tasks=hard_task_by_id,
                soft_tasks=soft_task_by_id,
                platform=platform,
            )
        try:
            submitted_fpga_instance_wait_times = tuple(
                runtime_state.time - runtime_state.get_soft_fpga_enqueue_time(instance)
                for instance in decision.fpga_batch.instances
            )
            submitted_batch = _commit_soft_fpga_batch_and_replan_hard_schedule(
                runtime_state=runtime_state,
                candidate=decision.fpga_batch,
                hard_task_by_id=hard_task_by_id,
                soft_task_by_id=soft_task_by_id,
                platform=platform,
                replan_hard_schedule=method_uses_hard_replanning(scheduling_method),
                path_slack_update_history=path_slack_update_history,
                hard_safety_validation_mode=hard_safety_validation_mode,
                charge_ledger=charge_ledger,
            )
        except HardPathSlackReplanError as exc:
            from src.admission import analyze_soft_fpga_batch_candidate_admission

            exc.admission_diagnostic = analyze_soft_fpga_batch_candidate_admission(
                candidate=decision.fpga_batch,
                runtime_state=runtime_state,
                hard_tasks=hard_task_by_id,
                soft_tasks=soft_task_by_id,
                platform=platform,
            )
            raise

    return SoftScheduleCommitResult(
        decision=decision,
        submitted_batch=submitted_batch,
        slack_enabled_batch_admitted=slack_enabled_batch_admitted,
        submitted_fpga_instance_wait_times=submitted_fpga_instance_wait_times,
    )


def _apply_selected_soft_cpu_actions(
    *,
    runtime_state: RuntimeState,
    selected_actions: tuple[SoftCPUActionCandidate, ...],
) -> None:
    """Dequeue selected soft CPU node instances and mark their CPUs as running.

    For each selected CPU action:
      1. Verify the selected entry is still the head of its ready queue
         (guards against stale decisions).
      2. Verify the target CPU is currently idle.
      3. Pop the entry from the soft CPU ready queue.
      4. Store the entry in runtime_state.resource_executions[cpu_id].

    remaining_time is preserved inside the SoftCPUReadyEntry so the CPU-advance
    stage can decrement it each time step.

    """
    # 已检查
    validated_entries: list[tuple[ResourceId, SoftCPUReadyEntry]] = []
    seen_cpu_ids: set[ResourceId] = set()
    seen_node_keys: set[tuple[TaskId, int, int]] = set()

    for action in selected_actions:
        cpu_id = action.cpu_id
        ready_entry = action.ready_entry
        node_ref = ready_entry.node
        node_key = (node_ref.task_id, node_ref.job_id, node_ref.node_id)

        if cpu_id in seen_cpu_ids:
            raise ValueError(f"Selected soft CPU actions contain duplicate cpu_id {cpu_id}.")
        seen_cpu_ids.add(cpu_id)

        if node_key in seen_node_keys:
            raise ValueError(f"Selected soft CPU actions contain duplicate node instance {node_key}.")
        seen_node_keys.add(node_key)

        if cpu_id not in runtime_state.resource_executions:
            raise KeyError(f"Selected CPU resource {cpu_id} does not exist in runtime_state.resource_executions.")
        if runtime_state.resource_executions[cpu_id] is not None:
            raise ValueError(f"Selected CPU resource {cpu_id} is not idle.")

        queue_key = (node_ref.task_id, node_ref.node_id)
        try:
            queue = runtime_state.soft_cpu_ready_queues[queue_key]
        except KeyError as exc:
            raise KeyError(f"Soft CPU ready queue {queue_key} has not been initialized.") from exc
        if not queue:
            raise ValueError(f"Soft CPU ready queue {queue_key} is empty.")
        if queue[0] != ready_entry:
            raise ValueError(
                "Selected soft CPU action is stale because the ready entry is not the current queue head: "
                f"queue_key={queue_key}, selected={ready_entry}, head={queue[0]}."
            )

        runtime_state.get_active_soft_job(node_ref.task_id, node_ref.job_id)
        if ready_entry.remaining_time <= 0:
            raise ValueError(
                "Selected soft CPU action must keep remaining_time > 0: "
                f"node={node_ref}, remaining_time={ready_entry.remaining_time}."
            )

        validated_entries.append((cpu_id, ready_entry))

    for cpu_id, ready_entry in validated_entries:
        queue = runtime_state.soft_cpu_ready_queues[(ready_entry.node.task_id, ready_entry.node.node_id)]
        queue.popleft()
        runtime_state.resource_executions[cpu_id] = ready_entry


def _commit_soft_fpga_batch_and_replan_hard_schedule(
    *,
    runtime_state: RuntimeState,
    candidate: SoftFPGABatchCandidate,
    hard_task_by_id: dict[TaskId, Task],
    soft_task_by_id: dict[TaskId, Task],
    platform: Platform,
    replan_hard_schedule: bool = True,
    path_slack_update_history: list[PathSlackUpdateRecord] | None = None,
    hard_safety_validation_mode: HardSafetyValidationMode = HardSafetyValidationMode.SAFE_RUNTIME_FALLBACK,
    charge_ledger: dict[tuple[int, int], list[HardJobSoftDelayCharge]] | None = None,
) -> SoftFPGABatch:
    """Submit a selected soft FPGA batch and replan future hard schedule intervals.

    This helper is the atomic commit of a soft FPGA batch acceptance. It:
      1. Validates the candidate is still feasible (queue, RP, Rec availability).
      2. Allocates a batch_id via runtime_state.allocate_next_batch_id().
      3. Calls soft_schedule.submit_batch_candidate(...) to create a SoftFPGABatch.
      4. Removes batch instances from the soft FPGA ready queue.
      5. Adds the batch to runtime_state.soft_fpga_schedule.
      6. Updates runtime_state.resource_executions[target_rp_id].
      7. Updates runtime_state.rec_execution if the batch requires reconfiguration.
      8. Updates runtime_state.next_batch_id.
      9. Calls _replan_hard_schedule_after_soft_fpga_submission(...) to regenerate
         future hard schedule intervals with the new batch as fixed occupancy.
      10. Deducts path-slack delta from each affected hard job's path_slack dict.

    """
    # 已检查
    # 全是校验
    soft_task = _require_task(soft_task_by_id, candidate.task_id, label="soft")
    if not soft_task.is_soft():
        raise ValueError(f"Soft FPGA candidate task {candidate.task_id} is not a soft task.")
    try:
        node = soft_task.nodes[candidate.node_id]
    except KeyError as exc:
        raise KeyError(
            f"Soft FPGA candidate references missing node {candidate.task_id}:{candidate.node_id}."
        ) from exc
    if node.node_type is not NodeType.FPGA:
        raise ValueError(
            f"Soft FPGA candidate node {candidate.task_id}:{candidate.node_id} must be an FPGA node."
        )
    if node.mapped_resource != candidate.target_rp_id:
        raise ValueError(
            "Soft FPGA candidate target RP does not match the node template mapping: "
            f"candidate_rp={candidate.target_rp_id}, node_rp={node.mapped_resource}."
        )
    if candidate.target_rp_id not in platform.rps:
        raise ValueError(f"Soft FPGA candidate target RP {candidate.target_rp_id} does not exist on the platform.")
    if runtime_state.resource_executions.get(candidate.target_rp_id) is not None:
        raise ValueError(f"Target RP {candidate.target_rp_id} is not idle.")

    queue_key = (candidate.task_id, candidate.node_id)
    try:
        queue = runtime_state.soft_fpga_ready_queues[queue_key]
    except KeyError as exc:
        raise KeyError(f"Soft FPGA ready queue {queue_key} has not been initialized.") from exc
    if not queue:
        raise ValueError(f"Soft FPGA ready queue {queue_key} is empty.")
    if len(queue) < len(candidate.instances):
        raise ValueError(
            f"Soft FPGA ready queue {queue_key} contains fewer than {len(candidate.instances)} instances."
        )
    fifo_prefix = tuple(queue[index] for index in range(len(candidate.instances)))
    if fifo_prefix != candidate.instances:
        raise ValueError(
            "Soft FPGA candidate is stale because its instances are not the current FIFO prefix: "
            f"queue_key={queue_key}, selected={candidate.instances}, head_prefix={fifo_prefix}."
        )

    seen_node_keys: set[tuple[TaskId, int, int]] = set()
    for instance in candidate.instances:
        node_key = (instance.task_id, instance.job_id, instance.node_id)
        if node_key in seen_node_keys:
            raise ValueError(f"Soft FPGA candidate contains duplicate node instance {node_key}.")
        seen_node_keys.add(node_key)
        runtime_state.get_active_soft_job(instance.task_id, instance.job_id)

    resident_bitstream = runtime_state.rp_state.get(candidate.target_rp_id)
    requires_reconfiguration = resident_bitstream != node.bitstream
    if candidate.requires_reconfiguration != requires_reconfiguration:
        raise ValueError(
            "Soft FPGA candidate requires_reconfiguration is inconsistent with current RP resident bitstream: "
            f"candidate={candidate.requires_reconfiguration}, actual={requires_reconfiguration}, "
            f"rp_id={candidate.target_rp_id}, resident={resident_bitstream}, target={node.bitstream}."
        )
    if candidate.requires_reconfiguration and runtime_state.rec_execution is not None:
        raise ValueError("Rec is not idle for a soft FPGA batch that requires reconfiguration.")
    # 调用 allocate_next_batch_id() 分配 batch_id，再用 submit_batch_candidate(...) 生成 SoftFPGABatch
    batch_id = runtime_state.allocate_next_batch_id()
    submitted_batch = submit_batch_candidate(
        candidate,
        batch_id=batch_id,
        submit_time=runtime_state.time,
        node=node,
    )

    runtime_state.pop_soft_fpga_prefix(
        task_id=candidate.task_id,
        node_id=candidate.node_id,
        length=len(candidate.instances),
    )   # 把对应 prefix 从 FPGA ready queue 中删除
    runtime_state.soft_fpga_schedule.add_batch(submitted_batch) # 将 batch 加入 soft_fpga_schedule
    # 并把 RP 占用写成 ExecutionRef.soft_batch(batch_id)；若需要重构，还会同时占用 rec_execution
    batch_ref = ExecutionRef.soft_batch(batch_id)
    runtime_state.resource_executions[candidate.target_rp_id] = batch_ref
    if candidate.requires_reconfiguration and submitted_batch.submit_time < submitted_batch.config_end_time:
        runtime_state.rec_execution = batch_ref
    elif candidate.requires_reconfiguration:
        runtime_state.rp_state[candidate.target_rp_id] = node.bitstream

    if replan_hard_schedule:
        _replan_hard_schedule_after_soft_fpga_submission(
            runtime_state=runtime_state,
            submitted_batch=submitted_batch,
            hard_task_by_id=hard_task_by_id,
            platform=platform,
            path_slack_update_history=path_slack_update_history,
            hard_safety_validation_mode=hard_safety_validation_mode,
            charge_ledger=charge_ledger,
        )
    return submitted_batch


def _replan_hard_schedule_after_soft_fpga_submission(
    *,
    runtime_state: RuntimeState,
    submitted_batch: SoftFPGABatch,
    hard_task_by_id: dict[TaskId, Task],
    platform: Platform,
    path_slack_update_history: list[PathSlackUpdateRecord] | None = None,
    hard_safety_validation_mode: HardSafetyValidationMode = HardSafetyValidationMode.SAFE_RUNTIME_FALLBACK,
    charge_ledger: dict[tuple[int, int], list[HardJobSoftDelayCharge]] | None = None,
) -> None:
    """Regenerate future hard schedule intervals after a soft FPGA batch is submitted.

    Called from _commit_soft_fpga_batch_and_replan_hard_schedule once the batch is
    committed to the runtime state.  Uses the same replanning machinery as
    renew_hard_jobs_stage but with the current time as the replan horizon and the
    newly submitted batch as an additional fixed RP/Rec occupancy.

    Steps (TODO):
      1. Use runtime_state.time as replan_time.
      2. Restore fixed hard CPU/FPGA intervals that cross replan_time.
      3. Include the newly submitted batch as fixed non-preemptive occupancy on the
         target RP (and Rec if reconfiguration is required).
      4. Include all other already-committed soft FPGA batches as fixed occupancies.
      5. Clear and re-enqueue remaining future hard node intervals.
      6. Build StaticHardScheduleTemporaryState and StaticHardScheduleAuxiliaryState.
      7. Call generate_static_hard_schedule(...) to regenerate the hard schedule.
      8. Write the regenerated intervals back to runtime_state.hard_schedule.
      9. Compute path-slack deductions from the delta in sink completion times and
         return them to the caller for application to job.path_slack.

    This function MUST NOT modify true hard job completion state
    (completed_node_count, remaining_pred_count) — only the future schedule intervals.
    """
    # 已检查
    hard_schedule = _require_hard_schedule(runtime_state)
    replan_time = runtime_state.time
    # 记录每个 hard job 当前 sink 的预测完成时间，作为 replan 前基线
    old_sink_finish = _snapshot_hard_job_sink_finish_times(
        hard_schedule=hard_schedule,
        hard_task_by_id=hard_task_by_id,
    )

    temporary_state = StaticHardScheduleTemporaryState(
        event_table=[],
        ready_queues={resource_id: [] for resource_id in platform.all_resource_ids()},
        resource_execution={resource_id: None for resource_id in platform.all_resource_ids()},
        rec_execution=None,
    )
    auxiliary_state = StaticHardScheduleAuxiliaryState(
        current_time=replan_time,
        remaining_pred_count={},
    )
    fixed_resource_ids: set[ResourceId] = set()
    # 把所有 hard jobs 当前真实的 remaining_pred_count 拷贝进 auxiliary state
    existing_job_schedules = [job_schedule for _, job_schedule in sorted(hard_schedule.jobs.items())]
    for job_schedule in existing_job_schedules:
        job = job_schedule.job
        auxiliary_state.remaining_pred_count[(job.task_id, job.job_id)] = dict(job.remaining_pred_count)

    _restore_active_soft_batches_to_temporary_state(
        runtime_state=runtime_state,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        fixed_resource_ids=fixed_resource_ids,
        replan_time=replan_time,
    )   # 恢复 soft_fpga_schedule 中全部 active soft batches 到 temporary planning state

    unreleased_existing_job_keys: set[tuple[TaskId, int]] = set()
    for job_schedule in existing_job_schedules:
        job = job_schedule.job
        if job.release_time <= replan_time:
            continue
        job_key = (job.task_id, job.job_id)
        unreleased_existing_job_keys.add(job_key)
        _push_event(
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
            time=job.release_time,
            kind=HardScheduleEventKind.JOB_ARRIVAL,
            task_id=job.task_id,
            job_id=job.job_id,
        )   # 对尚未释放的 hard jobs 注册 JOB_ARRIVAL 事件

    # --- Analytical pre-computation for THEORY_FAIL_FAST mode ---
    # Must run BEFORE _extract_existing_fpga_future_workload_for_soft_batch_replan,
    # which clears fpga_interval on unstarted nodes.
    if hard_safety_validation_mode is HardSafetyValidationMode.THEORY_FAIL_FAST:
        unstarted_by_rp = _collect_unstarted_hard_fpga_nodes_by_rp(
            runtime_state=runtime_state,
            hard_tasks=hard_task_by_id,
            current_time=replan_time,
        )
        rs_min_by_rp: dict[int, float] = {
            rp_id: _minimum_unstarted_config_start(unstarted_by_rp, rp_id)
            for rp_id in platform.rps
        }
        target_rp_id_batch = submitted_batch.target_rp_id
        rec_delay_batch = _compute_rec_direction_delay(
            current_time=replan_time,
            configuration_time=submitted_batch.configuration_time,
            target_rp_id=target_rp_id_batch,
            rs_min_by_rp=rs_min_by_rp,
            platform=platform,
        )
        rp_delay_batch = max(
            0.0,
            float(replan_time) + float(submitted_batch.occupancy_time)
            - rs_min_by_rp.get(target_rp_id_batch, float("inf")),
        )
        unstarted_target_rp = unstarted_by_rp.get(target_rp_id_batch, [])
        unstarted_other_rp = [
            n
            for rp, ns in unstarted_by_rp.items()
            if rp != target_rp_id_batch
            for n in ns
        ]
        affected_by_rp_paths = _collect_affected_job_paths(unstarted_target_rp)
        affected_by_rec_paths = _collect_affected_job_paths(unstarted_other_rp)
        affected_by_rp_job_keys: set[tuple[int, int]] = {
            (t, j) for (t, j, _) in affected_by_rp_paths
        }
        affected_by_rec_job_keys: set[tuple[int, int]] = {
            (t, j) for (t, j, _) in affected_by_rec_paths
        }
    else:
        rec_delay_batch = 0.0
        rp_delay_batch = 0.0
        affected_by_rp_job_keys = set()
        affected_by_rec_job_keys = set()

    _extract_existing_cpu_future_workload_for_soft_batch_replan(
        existing_job_schedules=existing_job_schedules,
        hard_task_by_id=hard_task_by_id,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        fixed_resource_ids=fixed_resource_ids,
        unreleased_job_keys=unreleased_existing_job_keys,
        replan_time=replan_time,
    )   # 固定当前时刻已经启动的 hard CPU/FPGA 区间，只把”严格未来”的区间抽出来重排
    _extract_existing_fpga_future_workload_for_soft_batch_replan(
        existing_job_schedules=existing_job_schedules,
        hard_task_by_id=hard_task_by_id,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        fixed_resource_ids=fixed_resource_ids,
        unreleased_job_keys=unreleased_existing_job_keys,
        replan_time=replan_time,
    )

    generate_static_hard_schedule(
        tasks=hard_task_by_id,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        schedule=hard_schedule,
        start_time=replan_time,
        validation_mode="remaining",
    )   # 调用 generate_static_hard_schedule(..., validation_mode="remaining") 重建未来 hard schedule

    new_sink_finish = _snapshot_hard_job_sink_finish_times(
        hard_schedule=hard_schedule,
        hard_task_by_id=hard_task_by_id,
    )   # 再读取每个 hard job 的新 sink 完成时间
    # 用 observed_delay = max(0, new - old) 更新该 job 的全部 path_slack。
    # 根据论文新版本“接纳后的 hard 调度表更新与安全余量扣减”，
    # 每条路径都按 min(observed_delay, old_slack) 扣减，保证 slack 不会被更新为负数。
    for job_key, old_finish_time in old_sink_finish.items():
        new_finish_time = new_sink_finish[job_key]
        observed_delay = max(0, new_finish_time - old_finish_time)
        if observed_delay == 0:
            continue

        job = hard_schedule.jobs[job_key].job
        per_path_deductions = {
            path_id: min(float(observed_delay), float(old_slack))
            for path_id, old_slack in job.path_slack.items()
        }

        if hard_safety_validation_mode is HardSafetyValidationMode.THEORY_FAIL_FAST:
            job_affected_by_rec = job_key in affected_by_rec_job_keys
            job_affected_by_rp = job_key in affected_by_rp_job_keys
            analytical = max(
                rec_delay_batch if job_affected_by_rec else 0.0,
                rp_delay_batch if job_affected_by_rp else 0.0,
            )
            min_path_slack = min(job.path_slack.values()) if job.path_slack else 0.0
            charged = float(min(observed_delay, min_path_slack))

            # Deadline violation check
            absolute_deadline = _require_absolute_deadline(job)
            new_sink_finish_safe = new_finish_time <= absolute_deadline
            charge = HardJobSoftDelayCharge(
                current_time=replan_time,
                hard_task_id=job.task_id,
                hard_job_id=job.job_id,
                old_sink_finish=old_finish_time,
                new_sink_finish=new_finish_time,
                observed_sink_delay=observed_delay,
                affected_by_rec=job_affected_by_rec,
                affected_by_target_rp=job_affected_by_rp,
                rec_delay=rec_delay_batch,
                rp_delay=rp_delay_batch,
                analytical_soft_delay=analytical,
                charged_soft_delay=charged,
                soft_task_id=submitted_batch.task_id,
                soft_node_id=submitted_batch.node_id,
                batch_size=submitted_batch.batch_size,
                target_rp_id=submitted_batch.target_rp_id,
                requires_reconfiguration=submitted_batch.requires_reconfiguration,
                absolute_deadline=absolute_deadline,
                new_sink_finish_safe=new_sink_finish_safe,
            )
            if charge_ledger is not None:
                charge_ledger.setdefault(job_key, []).append(charge)
            if not new_sink_finish_safe:
                raise AnalyticalAdmissionDeadlineViolation(
                    f"Post-replan sink finish {new_finish_time} exceeds deadline {absolute_deadline} "
                    f"for hard job task_id={job.task_id} job_id={job.job_id}.",
                    charge=charge,
                )
            for path_id in list(job.path_slack):
                old_slack = job.path_slack[path_id]
                delay_for_path = per_path_deductions[path_id]
                new_slack = old_slack - delay_for_path
                if path_slack_update_history is not None:
                    path_slack_update_history.append(
                        PathSlackUpdateRecord(
                            time=replan_time,
                            task_id=job.task_id,
                            job_id=job.job_id,
                            path_id=path_id,
                            old_slack=old_slack,
                            deducted_delay=delay_for_path,
                            new_slack=new_slack,
                            soft_task_id=submitted_batch.task_id,
                            soft_node_id=submitted_batch.node_id,
                            batch_size=submitted_batch.batch_size,
                            target_rp_id=submitted_batch.target_rp_id,
                        )
                    )
                job.path_slack[path_id] = new_slack
        else:
            for path_id in list(job.path_slack):
                old_slack = job.path_slack[path_id]
                delay_for_path = per_path_deductions[path_id]
                updated_slack = old_slack - delay_for_path
                if path_slack_update_history is not None:
                    path_slack_update_history.append(
                        PathSlackUpdateRecord(
                            time=replan_time,
                            task_id=job.task_id,
                            job_id=job.job_id,
                            path_id=path_id,
                            old_slack=old_slack,
                            deducted_delay=delay_for_path,
                            new_slack=updated_slack,
                            soft_task_id=submitted_batch.task_id,
                            soft_node_id=submitted_batch.node_id,
                            batch_size=submitted_batch.batch_size,
                            target_rp_id=submitted_batch.target_rp_id,
                        )
                    )
                job.path_slack[path_id] = updated_slack


def _snapshot_hard_job_sink_finish_times(
    *,
    hard_schedule: HardSchedule,
    hard_task_by_id: dict[TaskId, Task],
) -> dict[tuple[TaskId, int], int]:
    """Read predicted sink completion times from the current hard schedule."""
    # 已检查

    sink_finish_times: dict[tuple[TaskId, int], int] = {}
    for job_key, job_schedule in sorted(hard_schedule.jobs.items()):
        task = _require_task(hard_task_by_id, job_schedule.job.task_id, label="hard")
        sink_ids = task.sink_node_ids()
        if len(sink_ids) != 1:
            raise ValueError(
                f"Hard task {task.task_id} must keep the current single-sink assumption, got {sink_ids}."
            )
        sink_node_id = sink_ids[0]
        try:
            sink_entry = job_schedule.node_schedules[sink_node_id]
        except KeyError as exc:
            raise ValueError(
                f"Hard job {job_schedule.job.task_id}:{job_schedule.job.job_id} is missing sink node schedule "
                f"for node_id={sink_node_id}."
            ) from exc
        sink_node = task.nodes[sink_node_id]
        if sink_node.node_type is NodeType.CPU:
            if not sink_entry.cpu_intervals:
                raise ValueError(
                    f"Hard CPU sink node {task.task_id}:{job_schedule.job.job_id}:{sink_node_id} "
                    "is missing CPU intervals."
                )
            sink_finish_times[job_key] = sink_entry.cpu_intervals[-1].end
        elif sink_node.node_type is NodeType.NPU:
            if sink_entry.npu_interval is None:
                raise ValueError('Hard NPU sink has no interval')
            sink_finish_times[job_key]=sink_entry.npu_interval.end
        else:
            if sink_entry.fpga_interval is None:
                raise ValueError(
                    f"Hard FPGA sink node {task.task_id}:{job_schedule.job.job_id}:{sink_node_id} "
                    "is missing fpga_interval."
                )
            sink_finish_times[job_key] = sink_entry.fpga_interval.execution_end
    return sink_finish_times


def _extract_existing_cpu_future_workload_for_soft_batch_replan(
    *,
    existing_job_schedules: list[HardJobSchedule],
    hard_task_by_id: dict[TaskId, Task],
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    fixed_resource_ids: set[ResourceId],
    unreleased_job_keys: set[tuple[TaskId, int]],
    replan_time: int,
) -> None:
    """Retain fixed CPU intervals at ``replan_time`` and recover strictly future workload."""
    # 已检查

    for job_schedule in existing_job_schedules:
        job = job_schedule.job
        job_key = (job.task_id, job.job_id)
        job_released = job_key not in unreleased_job_keys
        task = _require_task(hard_task_by_id, job.task_id, label="hard")
        pred_counts = auxiliary_state.remaining_pred_count[job_key]

        for node_id in task.topological_order():
            node_entry = job_schedule.node_schedules.get(node_id)
            if node_entry is None:
                continue
            node = task.nodes[node_id]
            if node.node_type is not NodeType.CPU:
                continue

            cpu_id = _require_node_resource(task=task, node_id=node_id)
            remaining_time = 0
            kept_intervals: list[CPUExecutionInterval] = []

            for interval in list(node_entry.cpu_intervals):
                if not job_released and interval.start < job.release_time:
                    raise ValueError(
                        "Unreleased hard job has a CPU interval starting before its release_time: "
                        f"task_id={task.task_id}, job_id={job.job_id}, node_id={node_id}, "
                        f"release_time={job.release_time}, interval=({interval.start}, {interval.end})."
                    )
                if interval.end <= replan_time:
                    kept_intervals.append(interval)
                    continue
                if interval.start > replan_time:
                    remaining_time += interval.end - interval.start
                    continue
                if interval.start <= replan_time < interval.end:
                    if not job_released:
                        raise ValueError(
                            "Unreleased hard job cannot have a CPU interval active at replan_time: "
                            f"task_id={task.task_id}, job_id={job.job_id}, node_id={node_id}, "
                            f"release_time={job.release_time}, replan_time={replan_time}, "
                            f"interval=({interval.start}, {interval.end})."
                        )
                    kept_intervals.append(interval)
                    finish_sequence = _push_event(
                        temporary_state=temporary_state,
                        auxiliary_state=auxiliary_state,
                        time=interval.end,
                        kind=HardScheduleEventKind.NODE_FINISH,
                        node=HardNodeRef(task_id=task.task_id, job_id=job.job_id, node_id=node_id),
                    )
                    running_state = TemporaryRunningHardCPUNode(
                        node=HardNodeRef(task_id=task.task_id, job_id=job.job_id, node_id=node_id),
                        dispatch_start_time=interval.start,
                        remaining_at_dispatch=interval.end - interval.start,
                        finish_event_sequence=finish_sequence,
                    )
                    actual_running = temporary_state.resource_execution.get(cpu_id)
                    if actual_running is not None and actual_running != running_state:
                        raise ValueError(
                            f"CPU resource {cpu_id} already has a conflicting fixed execution during soft replan."
                        )
                    temporary_state.resource_execution[cpu_id] = running_state
                    fixed_resource_ids.add(cpu_id)

            node_entry.cpu_intervals = kept_intervals
            if remaining_time > 0 and job_released and pred_counts[node_id] == 0:
                _enqueue_ready_node(
                    task=task,
                    node_ref=HardNodeRef(task_id=task.task_id, job_id=job.job_id, node_id=node_id),
                    temporary_state=temporary_state,
                    remaining_time_override=remaining_time,
                )


def _extract_existing_fpga_future_workload_for_soft_batch_replan(
    *,
    existing_job_schedules: list[HardJobSchedule],
    hard_task_by_id: dict[TaskId, Task],
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    fixed_resource_ids: set[ResourceId],
    unreleased_job_keys: set[tuple[TaskId, int]],
    replan_time: int,
) -> None:
    """Retain fixed FPGA intervals at ``replan_time`` and re-enqueue strictly future ones."""
    # 已检查

    _extract_npu_workload(existing_job_schedules,hard_task_by_id,temporary_state,auxiliary_state,
                          fixed_resource_ids,unreleased_job_keys,replan_time,keep_at_boundary=True)
    for job_schedule in existing_job_schedules:
        job = job_schedule.job
        job_key = (job.task_id, job.job_id)
        job_released = job_key not in unreleased_job_keys
        task = _require_task(hard_task_by_id, job.task_id, label="hard")
        pred_counts = auxiliary_state.remaining_pred_count[job_key]

        for node_id in task.topological_order():
            node_entry = job_schedule.node_schedules.get(node_id)
            if node_entry is None:
                continue
            node = task.nodes[node_id]
            if node.node_type is not NodeType.FPGA:
                continue
            if node_entry.fpga_interval is None:
                raise ValueError(
                    f"Existing hard FPGA node {task.task_id}:{job.job_id}:{node_id} "
                    "must keep fpga_interval during soft-batch replan extraction."
                )

            interval = node_entry.fpga_interval
            rp_id = _require_node_resource(task=task, node_id=node_id)
            node_ref = HardNodeRef(task_id=task.task_id, job_id=job.job_id, node_id=node_id)

            if not job_released and interval.config_start < job.release_time:
                raise ValueError(
                    "Unreleased hard job has an FPGA interval starting before its release_time: "
                    f"task_id={task.task_id}, job_id={job.job_id}, node_id={node_id}, "
                    f"release_time={job.release_time}, config_start={interval.config_start}."
                )
            if interval.execution_end <= replan_time:
                continue
            if interval.config_start > replan_time:
                node_entry.fpga_interval = None
                if job_released and pred_counts[node_id] == 0:
                    _enqueue_ready_node(
                        task=task,
                        node_ref=node_ref,
                        temporary_state=temporary_state,
                    )
                continue
            if interval.config_start <= replan_time < interval.execution_end:
                if not job_released:
                    raise ValueError(
                        "Unreleased hard job cannot have an FPGA interval active at replan_time: "
                        f"task_id={task.task_id}, job_id={job.job_id}, node_id={node_id}, "
                        f"release_time={job.release_time}, replan_time={replan_time}, "
                        f"interval=({interval.config_start}, {interval.config_end}, {interval.execution_end})."
                    )
                actual_running = temporary_state.resource_execution.get(rp_id)
                if actual_running is not None and actual_running != node_ref:
                    raise ValueError(
                        f"RP resource {rp_id} already has a conflicting fixed execution during soft replan."
                    )
                temporary_state.resource_execution[rp_id] = node_ref
                fixed_resource_ids.add(rp_id)
                _push_event(
                    temporary_state=temporary_state,
                    auxiliary_state=auxiliary_state,
                    time=interval.execution_end,
                    kind=HardScheduleEventKind.NODE_FINISH,
                    node=node_ref,
                )
                if replan_time < interval.config_end:
                    if temporary_state.rec_execution is not None and temporary_state.rec_execution != node_ref:
                        raise ValueError("Rec already has a conflicting fixed execution during soft replan.")
                    temporary_state.rec_execution = node_ref
                    _push_event(
                        temporary_state=temporary_state,
                        auxiliary_state=auxiliary_state,
                        time=interval.config_end,
                        kind=HardScheduleEventKind.REC_AVAILABLE,
                        node=node_ref,
                    )


def _process_schedule_end_boundaries(
    runtime_state: RuntimeState,
    *,
    hard_task_by_id: dict[TaskId, Task],
    soft_task_by_id: dict[TaskId, Task],
    platform: Platform,
) -> None:
    """Apply all end-boundary transitions before any start-boundary transition."""
    # 已检查

    _process_hard_schedule_end_boundaries(
        runtime_state,
        hard_task_by_id=hard_task_by_id,
        platform=platform,
    )
    _process_soft_schedule_end_boundaries(
        runtime_state,
        soft_task_by_id=soft_task_by_id,
        platform=platform,
    )


def _propagate_pred_completion_until_replan(
    *,
    existing_job_schedules: list[HardJobSchedule],
    hard_task_by_id: dict[TaskId, Task],
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    unreleased_job_keys: set[tuple[TaskId, int]],
    replan_time: int,
) -> None:
    """Predict successor predecessor-count updates up to ``replan_time`` only."""
    # 已检查

    for job_schedule in existing_job_schedules:
        job = job_schedule.job
        job_key = (job.task_id, job.job_id)
        if job_key in unreleased_job_keys:
            # 未释放 job 在 replan_time 之前不可能完成任何节点；仅做一致性校验
            task_check = _require_task(hard_task_by_id, job.task_id, label="hard")
            for node_id_c, node_entry_c in job_schedule.node_schedules.items():
                node_c = task_check.nodes[node_id_c]
                if node_c.node_type is NodeType.CPU:
                    for interval in node_entry_c.cpu_intervals:
                        if interval.start < job.release_time:
                            raise ValueError(
                                "Unreleased hard job has a CPU interval starting before its release_time: "
                                f"task_id={job.task_id}, job_id={job.job_id}, "
                                f"node_id={node_id_c}, release_time={job.release_time}, "
                                f"interval=({interval.start}, {interval.end})."
                            )
                elif (
                    node_c.node_type is NodeType.FPGA
                    and node_entry_c.fpga_interval is not None
                ):
                    if node_entry_c.fpga_interval.config_start < job.release_time:
                        raise ValueError(
                            "Unreleased hard job has an FPGA interval starting before its release_time: "
                            f"task_id={job.task_id}, job_id={job.job_id}, "
                            f"node_id={node_id_c}, release_time={job.release_time}, "
                            f"config_start={node_entry_c.fpga_interval.config_start}."
                        )
            continue

        task = _require_task(hard_task_by_id, job.task_id, label="hard")
        pred_counts = auxiliary_state.remaining_pred_count[(task.task_id, job.job_id)]
        for node_id in task.topological_order():
            node_entry = job_schedule.node_schedules.get(node_id)
            if node_entry is None:
                continue
            node = task.nodes[node_id]
            completed_by_replan = False
            if node.node_type is NodeType.CPU:
                if node_entry.cpu_intervals and node_entry.cpu_intervals[-1].end <= replan_time:
                    completed_by_replan = True
            elif node.node_type is NodeType.NPU and node_entry.npu_interval is not None and node_entry.npu_interval.end<=replan_time:
                completed_by_replan=True
            elif (
                node_entry.fpga_interval is not None
                and node_entry.fpga_interval.execution_end <= replan_time
            ):
                completed_by_replan = True

            if not completed_by_replan:
                continue
            for successor_id in sorted(task.successor_ids(node_id)):
                pred_counts[successor_id] -= 1
                if pred_counts[successor_id] < 0:
                    raise ValueError(
                        "Temporary hard renew predecessor count became negative: "
                        f"task_id={task.task_id}, job_id={job.job_id}, "
                        f"successor_id={successor_id}."
                    )


def _extract_existing_cpu_future_workload(
    *,
    existing_job_schedules: list[HardJobSchedule],
    new_job_schedules: list[HardJobSchedule],
    hard_task_by_id: dict[TaskId, Task],
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    fixed_resource_ids: set[ResourceId],
    unreleased_job_keys: set[tuple[TaskId, int]],
    replan_time: int,
) -> None:
    """Retain past CPU intervals and recover replannable remaining CPU workload."""

    new_tasks = [_require_task(hard_task_by_id, js.job.task_id, label="hard") for js in new_job_schedules]

    for job_schedule in existing_job_schedules:
        job = job_schedule.job
        job_key = (job.task_id, job.job_id)
        job_released = job_key not in unreleased_job_keys

        task = _require_task(hard_task_by_id, job.task_id, label="hard")
        pred_counts = auxiliary_state.remaining_pred_count[(task.task_id, job.job_id)]
        for node_id in task.topological_order():
            node_entry = job_schedule.node_schedules.get(node_id)
            if node_entry is None:
                continue
            node = task.nodes[node_id]
            if node.node_type is not NodeType.CPU:
                continue

            cpu_id = _require_node_resource(task=task, node_id=node_id)
            remaining_time = 0
            kept_intervals: list[CPUExecutionInterval] = []
            fixed_running = False

            for interval in list(node_entry.cpu_intervals):
                if interval.end <= replan_time:
                    kept_intervals.append(interval)
                    continue
                if interval.start >= replan_time:
                    remaining_time += interval.end - interval.start
                    continue
                if interval.start < replan_time < interval.end:
                    if not job_released:
                        raise ValueError(
                            "Unreleased hard job cannot have a CPU interval active at replan_time: "
                            f"task_id={task.task_id}, job_id={job.job_id}, "
                            f"node_id={node_id}, release_time={job.release_time}, "
                            f"replan_time={replan_time}, interval=({interval.start}, {interval.end})."
                        )
                    should_preempt = any(
                        new_task.task_id < task.task_id
                        and any(
                            candidate.is_cpu() and candidate.mapped_resource == cpu_id
                            for candidate in new_task.nodes.values()
                        )
                        for new_task in new_tasks
                    )   # 这个节点在 replan_time 的当前执行段，是否必须被新来的更高优先级 hard job 抢占
                    if should_preempt:
                        remaining_time += interval.end - replan_time
                        kept_intervals.append(
                            CPUExecutionInterval(start=interval.start, end=replan_time)
                        )   # 把当前 interval 截断到 replan_time
                    else:
                        kept_intervals.append(interval)
                        finish_sequence = _push_event(
                            temporary_state=temporary_state,
                            auxiliary_state=auxiliary_state,
                            time=interval.end,
                            kind=HardScheduleEventKind.NODE_FINISH,
                            node=HardNodeRef(task_id=task.task_id, job_id=job.job_id, node_id=node_id),
                        )
                        running_state = TemporaryRunningHardCPUNode(
                            node=HardNodeRef(task_id=task.task_id, job_id=job.job_id, node_id=node_id),
                            dispatch_start_time=interval.start,
                            remaining_at_dispatch=interval.end - interval.start,
                            finish_event_sequence=finish_sequence,
                        )
                        actual_running = temporary_state.resource_execution.get(cpu_id)
                        if actual_running is not None and actual_running != running_state:
                            raise ValueError(
                                f"CPU resource {cpu_id} already has a conflicting fixed execution at renew."
                            )
                        temporary_state.resource_execution[cpu_id] = running_state
                        fixed_resource_ids.add(cpu_id)
                        fixed_running = True
                    continue

            node_entry.cpu_intervals = kept_intervals
            # 已释放且前驱均完成的节点才能进入 temporary ready queue
            if (
                remaining_time > 0
                and job_released
                and pred_counts[node_id] == 0
            ):
                _enqueue_ready_node(
                    task=task,
                    node_ref=HardNodeRef(task_id=task.task_id, job_id=job.job_id, node_id=node_id),
                    temporary_state=temporary_state,
                    remaining_time_override=remaining_time,
                )
            elif remaining_time > 0 and fixed_running:
                # fixed segment plus future remaining workload is allowed only when the node is ready.
                if pred_counts[node_id] != 0:
                    raise ValueError(
                        "Detected future remaining CPU workload for a hard node whose temporary predecessor "
                        f"count is non-zero: task_id={task.task_id}, job_id={job.job_id}, "
                        f"node_id={node_id}."
                    )


def _extract_npu_workload(existing, tasks, temp, aux, fixed, unreleased, now,keep_at_boundary):
    for js in existing:
        task=tasks[js.job.task_id]
        for nid,entry in js.node_schedules.items():
            node=task.nodes[nid]
            if node.node_type is not NodeType.NPU:
                continue
            interval=entry.npu_interval
            if interval is None:
                raise ValueError('Missing predicted NPU interval')
            if interval.end<=now:
                continue
            ref=HardNodeRef(task.task_id,js.job.job_id,nid); rid=node.mapped_resource
            if interval.start<now or (keep_at_boundary and interval.start==now):
                if temp.resource_execution.get(rid) is not None:
                    raise ValueError('Conflicting NPU occupancy')
                temp.resource_execution[rid]=ref; fixed.add(rid)
                _push_event(temporary_state=temp,auxiliary_state=aux,time=interval.end,
                            kind=HardScheduleEventKind.NODE_FINISH,node=ref)
            else:
                entry.npu_interval=None
                if (task.task_id,js.job.job_id) not in unreleased and aux.remaining_pred_count[(task.task_id,js.job.job_id)][nid]==0:
                    _enqueue_ready_node(task=task,node_ref=ref,temporary_state=temp)


def _extract_existing_fpga_future_workload(
    *,
    existing_job_schedules: list[HardJobSchedule],
    hard_task_by_id: dict[TaskId, Task],
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    fixed_resource_ids: set[ResourceId],
    unreleased_job_keys: set[tuple[TaskId, int]],
    replan_time: int,
) -> None:
    """Recover fixed and replannable existing hard FPGA nodes at ``replan_time``."""

    _extract_npu_workload(existing_job_schedules,hard_task_by_id,temporary_state,auxiliary_state,
                          fixed_resource_ids,unreleased_job_keys,replan_time,keep_at_boundary=False)
    for job_schedule in existing_job_schedules:
        job = job_schedule.job
        job_key = (job.task_id, job.job_id)
        job_released = job_key not in unreleased_job_keys

        task = _require_task(hard_task_by_id, job.task_id, label="hard")
        pred_counts = auxiliary_state.remaining_pred_count[(task.task_id, job.job_id)]
        for node_id in task.topological_order():
            node_entry = job_schedule.node_schedules.get(node_id)
            if node_entry is None:
                continue
            node = task.nodes[node_id]
            if node.node_type is not NodeType.FPGA:
                continue
            if node_entry.fpga_interval is None:
                raise ValueError(
                    f"Existing hard FPGA node {task.task_id}:{job.job_id}:{node_id} "
                    "must keep fpga_interval during renew extraction."
                )
            interval = node_entry.fpga_interval
            rp_id = _require_node_resource(task=task, node_id=node_id)
            node_ref = HardNodeRef(task_id=task.task_id, job_id=job.job_id, node_id=node_id)

            if interval.execution_end <= replan_time:
                continue
            if interval.config_start >= replan_time:
                node_entry.fpga_interval = None
                # 已释放且前驱均完成的节点才能进入 temporary ready queue
                if job_released and pred_counts[node_id] == 0:
                    _enqueue_ready_node(
                        task=task,
                        node_ref=node_ref,
                        temporary_state=temporary_state,
                        remaining_time_override=None,
                    )
                continue
            if interval.config_start < replan_time < interval.execution_end:
                if not job_released:
                    raise ValueError(
                        "Unreleased hard job cannot have an FPGA interval active at replan_time: "
                        f"task_id={task.task_id}, job_id={job.job_id}, "
                        f"node_id={node_id}, release_time={job.release_time}, "
                        f"replan_time={replan_time}, "
                        f"interval=({interval.config_start}, "
                        f"{interval.config_end}, {interval.execution_end})."
                    )
                actual_running = temporary_state.resource_execution.get(rp_id)
                if actual_running is not None and actual_running != node_ref:
                    raise ValueError(f"RP resource {rp_id} already has a conflicting fixed execution at renew.")
                temporary_state.resource_execution[rp_id] = node_ref
                fixed_resource_ids.add(rp_id)
                _push_event(
                    temporary_state=temporary_state,
                    auxiliary_state=auxiliary_state,
                    time=interval.execution_end,
                    kind=HardScheduleEventKind.NODE_FINISH,
                    node=node_ref,
                )
                if replan_time < interval.config_end:
                    if temporary_state.rec_execution is not None and temporary_state.rec_execution != node_ref:
                        raise ValueError("Rec already has a conflicting fixed execution at renew.")
                    temporary_state.rec_execution = node_ref
                    _push_event(
                        temporary_state=temporary_state,
                        auxiliary_state=auxiliary_state,
                        time=interval.config_end,
                        kind=HardScheduleEventKind.REC_AVAILABLE,
                        node=node_ref,
                    )


def _restore_active_soft_batches_to_temporary_state(
    *,
    runtime_state: RuntimeState,
    temporary_state: StaticHardScheduleTemporaryState,
    auxiliary_state: StaticHardScheduleAuxiliaryState,
    fixed_resource_ids: set[ResourceId],
    replan_time: int,
) -> None:
    """Project active soft FPGA batches at ``replan_time`` into temporary planning state."""
    # 已检查

    for resource, execution in runtime_state.active_soft_npu.items():
        ref,end=execution
        if end<=replan_time:
            continue
        temporary_ref=TemporarySoftBatchRef(batch_id=-resource-1,target_rp_id=resource)
        temporary_state.resource_execution[resource]=temporary_ref
        fixed_resource_ids.add(resource)
        _push_event(temporary_state=temporary_state,auxiliary_state=auxiliary_state,time=end,
                    kind=HardScheduleEventKind.SOFT_BATCH_FINISH,batch_id=-resource-1,resource_id=resource)
    for batch in runtime_state.soft_fpga_schedule.active_batches_at(replan_time):
        batch_ref = TemporarySoftBatchRef(
            batch_id=batch.batch_id,
            target_rp_id=batch.target_rp_id,
        )
        actual_running = temporary_state.resource_execution.get(batch.target_rp_id)
        if actual_running is not None and actual_running != batch_ref:
            raise ValueError(
                f"RP resource {batch.target_rp_id} already has a conflicting fixed execution at renew."
            )
        temporary_state.resource_execution[batch.target_rp_id] = batch_ref
        fixed_resource_ids.add(batch.target_rp_id)
        _push_event(
            temporary_state=temporary_state,
            auxiliary_state=auxiliary_state,
            time=batch.execution_end_time,
            kind=HardScheduleEventKind.SOFT_BATCH_FINISH,
            batch_id=batch.batch_id,
            resource_id=batch.target_rp_id,
        )
        if batch.requires_reconfiguration and replan_time < batch.config_end_time:
            if temporary_state.rec_execution is not None and temporary_state.rec_execution != batch_ref:
                raise ValueError("Rec already has a conflicting fixed execution at renew.")
            temporary_state.rec_execution = batch_ref
            _push_event(
                temporary_state=temporary_state,
                auxiliary_state=auxiliary_state,
                time=batch.config_end_time,
                kind=HardScheduleEventKind.REC_AVAILABLE,
                batch_id=batch.batch_id,
                resource_id=batch.target_rp_id,
                node=batch_ref,
            )


def _restore_runtime_execution_after_immediate_renew(
    *,
    runtime_state: RuntimeState,
    hard_task_by_id: dict[TaskId, Task],
    fixed_resource_ids: set[ResourceId],
) -> None:
    """Restore current-time hard start boundaries after immediate hard renew."""
    # 已检查

    hard_schedule = _require_hard_schedule(runtime_state)
    time = runtime_state.time

    for (task_id, job_id), job_schedule in sorted(hard_schedule.jobs.items()):
        task = _require_task(hard_task_by_id, task_id, label="hard")
        for node_id, node_entry in sorted(job_schedule.node_schedules.items()):
            node = task.nodes[node_id]
            mapped_resource = _require_node_resource(task=task, node_id=node_id)
            expected_ref = ExecutionRef.hard_node(task_id, job_id, node_id)

            if node.node_type is NodeType.CPU:
                if mapped_resource in fixed_resource_ids or not node_entry.cpu_intervals:
                    continue
                first_interval = node_entry.cpu_intervals[0]
                if first_interval.start == time:
                    _start_hard_cpu_interval(
                        runtime_state,
                        resource_id=mapped_resource,
                        expected_ref=expected_ref,
                        time=time,
                    )
                continue

            if node.node_type is NodeType.NPU:
                interval=node_entry.npu_interval
                if mapped_resource not in fixed_resource_ids and interval is not None and interval.start==time:
                    _require_resource_idle(runtime_state,mapped_resource,time=time)
                    runtime_state.resource_executions[mapped_resource]=expected_ref
                continue
            if mapped_resource in fixed_resource_ids or node_entry.fpga_interval is None:
                continue
            fpga_interval = node_entry.fpga_interval
            if fpga_interval.config_start != time:
                continue
            _require_resource_idle(runtime_state, mapped_resource, time=time)
            runtime_state.resource_executions[mapped_resource] = expected_ref
            if fpga_interval.config_start < fpga_interval.config_end:
                _require_rec_idle(runtime_state, time=time)
                runtime_state.rec_execution = expected_ref
            else:
                runtime_state.rp_state[mapped_resource] = node.bitstream


def _process_schedule_start_boundaries(
    runtime_state: RuntimeState,
    *,
    hard_task_by_id: dict[TaskId, Task],
    soft_task_by_id: dict[TaskId, Task],
    platform: Platform,
) -> None:
    """Apply all start-boundary transitions after end-boundary transitions."""
    # 已检查

    del soft_task_by_id
    _process_hard_schedule_start_boundaries(
        runtime_state,
        hard_task_by_id=hard_task_by_id,
        platform=platform,
    )


def _process_hard_schedule_end_boundaries(
    runtime_state: RuntimeState,
    *,
    hard_task_by_id: dict[TaskId, Task],
    platform: Platform,
) -> None:
    """Consume remaining hard schedule entries ending at the current boundary."""
    # 已检查

    del platform
    hard_schedule = _require_hard_schedule(runtime_state)   # 获取硬实时调度表
    time = runtime_state.time
    node_keys_to_delete: list[tuple[TaskId, int, int]] = []

    for (task_id, job_id), job_schedule in sorted(hard_schedule.jobs.items()):
        task = _require_task(hard_task_by_id, task_id, label="hard")
        node_ids_to_delete_in_job: list[int] = []

        for node_id, node_entry in sorted(job_schedule.node_schedules.items()):
            node = task.nodes[node_id]
            expected_ref = ExecutionRef.hard_node(task_id, job_id, node_id)
            mapped_resource = _require_node_resource(task=task, node_id=node_id)

            if node.node_type is NodeType.CPU:
                _validate_remaining_cpu_intervals(
                    task_id=task_id,
                    job_id=job_id,
                    node_id=node_id,
                    intervals=node_entry.cpu_intervals,
                    time=time,
                )
                if not node_entry.cpu_intervals:
                    node_ids_to_delete_in_job.append(node_id)
                    continue

                first_interval = node_entry.cpu_intervals[0]
                if first_interval.end != time:
                    continue

                actual = runtime_state.resource_executions.get(mapped_resource)
                _require_execution_ref(
                    actual,
                    expected_ref,
                    resource_name=f"resource {mapped_resource}",
                    time=time,
                )
                runtime_state.resource_executions[mapped_resource] = None
                del node_entry.cpu_intervals[0]
                if not node_entry.cpu_intervals:
                    # FOCUS UPDATE: hard Job DAG state is also advanced here.
                    _mark_hard_node_completed_in_job(job_schedule.job, task=task, node_id=node_id)
                    node_ids_to_delete_in_job.append(node_id)
                continue

            if node.node_type is NodeType.NPU:
                interval=node_entry.npu_interval
                if interval is None:
                    raise ValueError('Hard NPU node has no interval')
                if interval.end==time:
                    _require_execution_ref(runtime_state.resource_executions.get(mapped_resource),expected_ref,
                                           resource_name=f'NPU {mapped_resource}',time=time)
                    runtime_state.resource_executions[mapped_resource]=None
                    _mark_hard_node_completed_in_job(job_schedule.job,task=task,node_id=node_id)
                    node_ids_to_delete_in_job.append(node_id)
                continue
            if node_entry.fpga_interval is None:
                raise ValueError(f"Hard FPGA node {task_id}:{node_id} is missing fpga_interval.")
            fpga_interval = node_entry.fpga_interval
            _validate_remaining_fpga_interval(
                task_id=task_id,
                job_id=job_id,
                node_id=node_id,
                fpga_interval=fpga_interval,
                time=time,
                rec_execution=runtime_state.rec_execution,
                expected_ref=expected_ref,
            )

            if fpga_interval.execution_end == time:
                actual = runtime_state.resource_executions.get(mapped_resource)
                _require_execution_ref(
                    actual,
                    expected_ref,
                    resource_name=f"resource {mapped_resource}",
                    time=time,
                )
                runtime_state.resource_executions[mapped_resource] = None
                # FOCUS UPDATE: hard Job DAG state is also advanced here.
                _mark_hard_node_completed_in_job(job_schedule.job, task=task, node_id=node_id)
                node_ids_to_delete_in_job.append(node_id)

            if (
                fpga_interval.config_start < fpga_interval.config_end
                and fpga_interval.config_end == time
            ):
                _require_execution_ref(
                    runtime_state.rec_execution,
                    expected_ref,
                    resource_name="Rec",
                    time=time,
                )
                runtime_state.rec_execution = None
                runtime_state.rp_state[mapped_resource] = node.bitstream

        for node_id in node_ids_to_delete_in_job:
            node_keys_to_delete.append((task_id, job_id, node_id))

    for task_id, job_id, node_id in node_keys_to_delete:
        job_schedule = hard_schedule.jobs.get((task_id, job_id))
        if job_schedule is None:
            continue
        job_schedule.node_schedules.pop(node_id, None)



def _process_soft_schedule_end_boundaries(
    runtime_state: RuntimeState,
    *,
    soft_task_by_id: dict[TaskId, Task],
    platform: Platform,
) -> None:
    """Release soft-batch RP/Rec occupancy and propagate explicit batch completion."""
    # 已检查

    del platform
    time = runtime_state.time

    for resource,(ref,end) in list(runtime_state.active_soft_npu.items()):
        if end==time:
            _complete_soft_node_instance(runtime_state,node_ref=ref,soft_task_by_id=soft_task_by_id)
            runtime_state.resource_executions[resource]=None
            del runtime_state.active_soft_npu[resource]
    finishing_batches = runtime_state.soft_fpga_schedule.batches_finishing_at(time)
    for batch in finishing_batches:
        expected_ref = ExecutionRef.soft_batch(batch.batch_id)
        actual = runtime_state.resource_executions.get(batch.target_rp_id)
        _require_execution_ref(
            actual,
            expected_ref,
            resource_name=f"resource {batch.target_rp_id}",
            time=time,
        )
        runtime_state.resource_executions[batch.target_rp_id] = None
        _complete_soft_fpga_batch_instances(
            runtime_state,
            batch=batch,
            soft_task_by_id=soft_task_by_id,
        )
        runtime_state.soft_fpga_schedule.remove_batch(batch.batch_id)

    for batch in runtime_state.soft_fpga_schedule.configurations_ending_at(time):
        if not batch.requires_reconfiguration:
            continue
        if batch.submit_time >= batch.config_end_time:
            continue
        _require_execution_ref(
            runtime_state.rec_execution,
            ExecutionRef.soft_batch(batch.batch_id),
            resource_name="Rec",
            time=time,
        )
        runtime_state.rec_execution = None
        node = _require_soft_batch_node(batch=batch, soft_task_by_id=soft_task_by_id)
        runtime_state.rp_state[batch.target_rp_id] = node.bitstream


def _process_hard_schedule_start_boundaries(
    runtime_state: RuntimeState,
    *,
    hard_task_by_id: dict[TaskId, Task],
    platform: Platform,
) -> None:
    """Acquire hard CPU/RP/Rec occupancy at the current schedule boundary."""
    # 已检查

    del platform
    hard_schedule = _require_hard_schedule(runtime_state)
    time = runtime_state.time

    for (task_id, job_id), job_schedule in sorted(hard_schedule.jobs.items()):
        task = _require_task(hard_task_by_id, task_id, label="hard")
        for node_id, node_entry in sorted(job_schedule.node_schedules.items()):
            node = task.nodes[node_id]
            expected_ref = ExecutionRef.hard_node(task_id, job_id, node_id)
            mapped_resource = _require_node_resource(task=task, node_id=node_id)

            if node.node_type is NodeType.CPU:
                if not node_entry.cpu_intervals:
                    continue
                first_interval = node_entry.cpu_intervals[0]
                if first_interval.start != time:
                    continue
                _start_hard_cpu_interval(
                    runtime_state,
                    resource_id=mapped_resource,
                    expected_ref=expected_ref,
                    time=time,
                )
                continue

            if node.node_type is NodeType.NPU:
                interval=node_entry.npu_interval
                if interval is None:
                    raise ValueError('Hard NPU node has no interval')
                if interval.start==time:
                    _require_resource_idle(runtime_state,mapped_resource,time=time)
                    runtime_state.resource_executions[mapped_resource]=expected_ref
                continue
            if node_entry.fpga_interval is None:
                raise ValueError(f"Hard FPGA node {task_id}:{node_id} is missing fpga_interval.")
            fpga_interval = node_entry.fpga_interval
            if fpga_interval.config_start != time:
                continue

            _require_resource_idle(runtime_state, mapped_resource, time=time)
            runtime_state.resource_executions[mapped_resource] = expected_ref

            if fpga_interval.config_start < fpga_interval.config_end:
                _require_rec_idle(runtime_state, time=time)
                runtime_state.rec_execution = expected_ref
            else:
                runtime_state.rp_state[mapped_resource] = node.bitstream


def _process_completed_soft_jobs(
    runtime_state: RuntimeState,
    *,
    soft_task_by_id: dict[TaskId, Task],
) -> tuple[SoftJobCompletionEvent, ...]:
    """Update AoI state and remove completed soft jobs."""
    # 已检查

    completed_jobs: list[tuple[TaskId, int]] = []
    completion_events: list[SoftJobCompletionEvent] = []

    for active_job in runtime_state.iter_active_soft_jobs():
        task = _require_task(
            soft_task_by_id,
            active_job.task_id,
            label="soft",
        )

        if not active_job.is_complete(len(task.nodes)):
            continue

        previous_release_time = runtime_state.latest_valid_release_times[
            active_job.task_id
        ]

        if (
            previous_release_time is None
            or active_job.release_time > previous_release_time
        ):
            runtime_state.latest_valid_release_times[
                active_job.task_id
            ] = active_job.release_time

        completed_jobs.append((active_job.task_id, active_job.job_id))
        completion_events.append(
            SoftJobCompletionEvent(
                task_id=active_job.task_id,
                job_id=active_job.job_id,
                release_time=active_job.release_time,
                completion_time=runtime_state.time,
            )
        )

    for task_id, job_id in completed_jobs:
        runtime_state.remove_active_soft_job(task_id, job_id)

    return tuple(completion_events)


def _complete_soft_node_instance(
    runtime_state: RuntimeState,
    *,
    node_ref: SoftNodeInstanceRef,
    soft_task_by_id: dict[TaskId, Task],
) -> None:
    """Propagate one completed soft node into job state and successor ready queues."""
    # 已检查

    soft_task = _require_task(soft_task_by_id, node_ref.task_id, label="soft")
    if not soft_task.is_soft():
        raise ValueError(f"Task {node_ref.task_id} must be a soft task.")
    try:
        completed_node = soft_task.nodes[node_ref.node_id]
    except KeyError as exc:
        raise KeyError(
            f"Soft task {node_ref.task_id} is missing node_id {node_ref.node_id}."
        ) from exc

    active_job = runtime_state.get_active_soft_job(node_ref.task_id, node_ref.job_id)
    newly_ready_successors = active_job.mark_node_completed(
        node_id=node_ref.node_id,
        successor_ids=completed_node.successors,
    )
    if active_job.completed_node_count >= len(soft_task.nodes):
        active_job.completed = True

    for successor_id in newly_ready_successors:
        successor = soft_task.nodes[successor_id]
        successor_ref = SoftNodeInstanceRef(
            task_id=node_ref.task_id,
            job_id=node_ref.job_id,
            node_id=successor_id,
        )
        if successor.node_type is NodeType.CPU:
            runtime_state.enqueue_soft_cpu_node(
                SoftCPUReadyEntry(
                    node=successor_ref,
                    remaining_time=successor.execution_time,
                )
            )
            continue
        if successor.node_type is NodeType.NPU:
            runtime_state.enqueue_soft_npu_node(successor_ref)
        else:
            runtime_state.enqueue_soft_fpga_node(successor_ref)


def _process_soft_cpu_completion_boundaries(
    runtime_state: RuntimeState,
    *,
    soft_task_by_id: dict[TaskId, Task],
    platform: Platform,
) -> None:
    """Complete soft CPU nodes that reached ``remaining_time == 0`` at this boundary."""
    # 已检查

    completed_entries: list[tuple[ResourceId, SoftCPUReadyEntry]] = []

    for cpu_id in sorted(platform.cpu_ids()):
        execution = runtime_state.resource_executions.get(cpu_id)
        if execution is None:
            continue
        if isinstance(execution, ExecutionRef):
            if execution.kind is ExecutionKind.HARD_NODE:
                continue
            raise ValueError(
                "Illegal non-hard execution payload on CPU during soft CPU completion processing: "
                f"cpu_id={cpu_id}, execution={execution}."
            )
        if not isinstance(execution, SoftCPUReadyEntry):
            raise ValueError(
                "Unsupported CPU execution payload during soft CPU completion processing: "
                f"cpu_id={cpu_id}, execution={execution}."
            )
        if execution.remaining_time < 0:
            raise ValueError(
                "Soft CPU execution has negative remaining_time at completion boundary: "
                f"cpu_id={cpu_id}, execution={execution}."
            )
        if execution.remaining_time > 0:
            continue

        node_ref = execution.node
        soft_task = _require_task(soft_task_by_id, node_ref.task_id, label="soft")
        if not soft_task.is_soft():
            raise ValueError(f"Task {node_ref.task_id} must be a soft task.")
        try:
            completed_node = soft_task.nodes[node_ref.node_id]
        except KeyError as exc:
            raise KeyError(
                f"Soft task {node_ref.task_id} is missing node_id {node_ref.node_id}."
            ) from exc
        if completed_node.node_type is not NodeType.CPU:
            raise ValueError(
                "Soft CPU completion boundary encountered a non-CPU node instance: "
                f"cpu_id={cpu_id}, node={node_ref}."
            )

        active_job = runtime_state.get_active_soft_job(node_ref.task_id, node_ref.job_id)
        if node_ref.node_id in active_job.completed_node_ids:
            raise ValueError(
                "Soft CPU completion boundary would complete the same node twice: "
                f"cpu_id={cpu_id}, node={node_ref}."
            )

        completed_entries.append((cpu_id, execution))

    for cpu_id, execution in completed_entries:
        _complete_soft_node_instance(
            runtime_state,
            node_ref=execution.node,
            soft_task_by_id=soft_task_by_id,
        )
        runtime_state.resource_executions[cpu_id] = None


def _complete_soft_fpga_batch_instances(
    runtime_state: RuntimeState,
    *,
    batch: SoftFPGABatch,
    soft_task_by_id: dict[TaskId, Task],
) -> None:
    """Propagate one completed soft FPGA batch into per-job completion state and ready queues."""
    # 已检查

    for instance in batch.instances:
        _complete_soft_node_instance(
            runtime_state,
            node_ref=instance,
            soft_task_by_id=soft_task_by_id,
        )


def _start_hard_cpu_interval(
    runtime_state: RuntimeState,
    *,
    resource_id: ResourceId,
    expected_ref: ExecutionRef,
    time: int,
) -> None:
    """Start one hard CPU interval, preempting a running soft CPU node if needed."""
    # 已检查

    actual = runtime_state.resource_executions.get(resource_id)
    if actual is None:
        runtime_state.resource_executions[resource_id] = expected_ref
        return

    if isinstance(actual, SoftCPUReadyEntry):
        runtime_state.enqueue_soft_cpu_node(actual)
        runtime_state.resource_executions[resource_id] = expected_ref
        return

    actual_ref = _execution_state_to_ref(actual)
    if actual_ref.kind is ExecutionKind.HARD_NODE:
        raise ValueError(
            f"Hard schedule conflict on CPU resource {resource_id} at time {time}: "
            f"expected={expected_ref}, actual={actual_ref}."
        )
    raise ValueError(
        f"Illegal CPU execution state for hard CPU start on resource {resource_id} at time {time}: "
        f"expected={expected_ref}, actual={actual_ref}."
    )


def _require_hard_schedule(runtime_state: RuntimeState) -> HardSchedule:
    """Return the initialized hard schedule or raise clearly."""
    # 已检查

    if runtime_state.hard_schedule is None:
        raise RuntimeError("RuntimeState.hard_schedule must be initialized before schedule advancement.")
    return runtime_state.hard_schedule


def _require_absolute_deadline(job: Job) -> int:
    """Return one hard job absolute deadline or raise clearly."""

    if job.absolute_deadline is None:
        raise ValueError(
            f"Hard job {job.task_id}:{job.job_id} must carry a non-None absolute deadline."
        )
    return job.absolute_deadline


def get_minimum_active_hard_path_slack(runtime_state: RuntimeState | None) -> float:
    """Return the minimum residual path slack among active hard jobs.

    Jobs without path-slack entries are ignored. When no active hard path slack
    exists, this function returns ``0.0``.
    """

    if runtime_state is None or runtime_state.hard_schedule is None:
        return 0.0
    values = [
        slack
        for _, job_schedule in sorted(runtime_state.hard_schedule.jobs.items())
        for slack in job_schedule.job.path_slack.values()
    ]
    return min(values) if values else 0.0


def _require_task(task_by_id: dict[TaskId, Task], task_id: TaskId, *, label: str) -> Task:
    """Return one task template or raise if missing."""
    # 已检查

    try:
        return task_by_id[task_id]
    except KeyError as exc:
        raise KeyError(f"Missing {label} task metadata for task_id {task_id}.") from exc


def _require_node_resource(*, task: Task, node_id: int) -> ResourceId:
    """Return one mapped resource or raise clearly."""
    # 已检查

    mapped_resource = task.nodes[node_id].mapped_resource
    if mapped_resource is None:
        raise ValueError(f"Node {task.task_id}:{node_id} is missing mapped_resource.")
    return mapped_resource


def _require_soft_batch_node(
    *,
    batch: SoftFPGABatch,
    soft_task_by_id: dict[TaskId, Task],
):
    """Return the node template referenced by one soft FPGA batch."""
    # 已检查

    task = _require_task(soft_task_by_id, batch.task_id, label="soft")
    try:
        return task.nodes[batch.node_id]
    except KeyError as exc:
        raise KeyError(
            f"Soft FPGA batch {batch.batch_id} references missing node {batch.task_id}:{batch.node_id}."
        ) from exc


def _validate_remaining_cpu_intervals(
    *,
    task_id: TaskId,
    job_id: int,
    node_id: int,
    intervals,
    time: int,
) -> None:
    """Validate one remaining ordered CPU-interval queue before consuming its head."""

    previous_end: int | None = None
    for interval in intervals:
        if interval.start > interval.end:
            raise ValueError(
                "Invalid remaining CPU interval ordering "
                f"for hard node {task_id}:{job_id}:{node_id}: interval={interval}."
            )
        if previous_end is not None and interval.start < previous_end:
            raise ValueError(
                "Detected non-monotonic remaining CPU intervals "
                f"for hard node {task_id}:{job_id}:{node_id}: previous_end={previous_end}, "
                f"interval={interval}."
            )
        previous_end = interval.end

    if not intervals:
        return

    first_interval = intervals[0]
    if first_interval.end < time:
        raise ValueError(
            "Expired remaining CPU interval detected at schedule-advancement boundary: "
            f"time={time}, task_id={task_id}, job_id={job_id}, node_id={node_id}, "
            f"interval=({first_interval.start}, {first_interval.end})."
        )


def _validate_remaining_fpga_interval(
    *,
    task_id: TaskId,
    job_id: int,
    node_id: int,
    fpga_interval,
    time: int,
    rec_execution: ExecutionRef | None,
    expected_ref: ExecutionRef,
) -> None:
    """Validate one remaining FPGA interval before processing its end boundaries."""

    if fpga_interval.execution_end < time:
        raise ValueError(
            "Expired remaining FPGA interval detected at schedule-advancement boundary: "
            f"time={time}, task_id={task_id}, job_id={job_id}, node_id={node_id}, "
            f"interval=({fpga_interval.config_start}, {fpga_interval.config_end}, {fpga_interval.execution_end})."
        )
    if (
        fpga_interval.config_start < fpga_interval.config_end < time
        and rec_execution == expected_ref
    ):
        raise ValueError(
            "Rec execution still points to a hard FPGA node whose configuration should already have ended: "
            f"time={time}, task_id={task_id}, job_id={job_id}, node_id={node_id}, "
            f"config_end={fpga_interval.config_end}, actual={rec_execution}."
        )


def _mark_hard_node_completed_in_job(
    job: Job,
    *,
    task: Task,
    node_id: int,
) -> None:
    """Advance hard-job DAG state when one hard node fully completes in the remaining schedule.

    FOCUS UPDATE:
    - `job.completed_node_count` is updated here.
    - `job.remaining_pred_count` successors are updated here.
    If a later runtime stage also updates these fields, that stage must avoid
    double-applying completion propagation for the same hard node.
    """
    # 已检查

    node_instance = job.node_instances[node_id]
    if node_instance.completed:
        raise ValueError(
            "Hard node completion was applied more than once in schedule advancement: "
            f"task_id={job.task_id}, job_id={job.job_id}, node_id={node_id}."
        )

    job.mark_node_completed(node_id)
    for successor_id in sorted(task.successor_ids(node_id)):
        if successor_id not in job.remaining_pred_count:
            raise KeyError(
                f"Hard job {job.task_id}:{job.job_id} is missing successor node_id {successor_id}."
            )
        job.remaining_pred_count[successor_id] -= 1
        if job.remaining_pred_count[successor_id] < 0:
            raise ValueError(
                "Hard job remaining_pred_count became negative during schedule advancement: "
                f"task_id={job.task_id}, job_id={job.job_id}, successor_id={successor_id}."
            )

    if job.completed_node_count >= len(job.node_instances):
        job.completed = True


def _require_execution_ref(
    actual: ExecutionRef | SoftCPUReadyEntry | None,
    expected: ExecutionRef,
    *,
    resource_name: str,
    time: int,
) -> None:
    """Require one concrete execution reference match at a boundary."""
    # 已检查

    if _execution_state_to_ref(actual) != expected:
        raise ValueError(
            f"Execution state mismatch at time {time} on {resource_name}: "
            f"expected={expected}, actual={actual}."
        )


def _execution_state_to_ref(
    execution_state: ExecutionRef | SoftCPUReadyEntry | None,
) -> ExecutionRef | None:
    """Normalize one runtime resource-execution state into its execution reference."""

    if execution_state is None:
        return None
    if isinstance(execution_state, SoftCPUReadyEntry):
        return ExecutionRef.soft_node(
            execution_state.node.task_id,
            execution_state.node.job_id,
            execution_state.node.node_id,
        )
    return execution_state


def _require_resource_idle(
    runtime_state: RuntimeState,
    resource_id: ResourceId,
    *,
    time: int,
) -> None:
    """Require that one CPU or RP is idle before a new start boundary."""
    # 已检查

    actual = runtime_state.resource_executions.get(resource_id)
    if actual is not None:
        raise ValueError(
            f"Resource {resource_id} is not idle at time {time}: actual={actual}."
        )


def _require_rec_idle(
    runtime_state: RuntimeState,
    *,
    time: int,
) -> None:
    """Require that the global Rec port is idle before a new configuration starts."""
    # 已检查

    if runtime_state.rec_execution is not None:
        raise ValueError(
            f"Rec is not idle at time {time}: actual={runtime_state.rec_execution}."
        )


def _has_completed_hard_job(runtime_state: RuntimeState) -> bool:
    """Return whether the remaining hard schedule contains a completed job shell."""

    hard_schedule = _require_hard_schedule(runtime_state)
    return any(
        not job_schedule.node_schedules
        for job_schedule in hard_schedule.jobs.values()
    )


def _copy_soft_cpu_ready_entry(entry: SoftCPUReadyEntry) -> SoftCPUReadyEntry:
    """Clone one soft CPU ready entry for stable reporting snapshots."""

    return SoftCPUReadyEntry(
        node=SoftNodeInstanceRef(
            task_id=entry.node.task_id,
            job_id=entry.node.job_id,
            node_id=entry.node.node_id,
        ),
        remaining_time=entry.remaining_time,
    )


def _copy_execution_state(
    execution: ExecutionRef | SoftCPUReadyEntry | None,
) -> ExecutionRef | SoftCPUReadyEntry | None:
    """Clone one execution payload for interval snapshots."""

    if isinstance(execution, SoftCPUReadyEntry):
        return _copy_soft_cpu_ready_entry(execution)
    return execution


def _capture_execution_snapshot(
    runtime_state: RuntimeState,
    *,
    start: int,
    end: int,
) -> RuntimeExecutionSnapshot:
    """Capture one immutable execution snapshot for the interval ``[start, end)``."""

    return RuntimeExecutionSnapshot(
        start=start,
        end=end,
        resource_executions={
            resource_id: _copy_execution_state(execution)
            for resource_id, execution in runtime_state.resource_executions.items()
        },
        rec_execution=runtime_state.rec_execution,
        active_batches={batch.batch_id: batch for batch in runtime_state.soft_fpga_schedule},
    )


def _copy_cpu_actions_for_step_result(
    cpu_actions: tuple[SoftCPUActionCandidate, ...],
) -> tuple[SoftCPUActionCandidate, ...]:
    """Clone selected CPU actions before progress mutates their remaining time."""

    return tuple(
        SoftCPUActionCandidate(
            cpu_id=action.cpu_id,
            ready_entry=_copy_soft_cpu_ready_entry(action.ready_entry),
        )
        for action in cpu_actions
    )


@dataclass(slots=True)
class RuntimeSimulator:
    """Wrap runtime initialization for future state-machine extensions."""

    hard_tasks: list[Task]
    soft_tasks: list[Task]
    platform: Platform
    hard_rta_result: HardRTAResult
    policy: SoftSchedulingPolicy | None = None
    scheduling_method: SchedulingMethod = SchedulingMethod.PROPOSED
    hard_safety_validation_mode: HardSafetyValidationMode = HardSafetyValidationMode.SAFE_RUNTIME_FALLBACK
    state: RuntimeState | None = field(default=None)
    _last_soft_job_release_events: tuple[SoftJobReleaseEvent, ...] = field(default=(), init=False)
    _last_soft_job_completion_events: tuple[SoftJobCompletionEvent, ...] = field(default=(), init=False)
    _last_hard_job_completion_events: tuple[HardJobCompletionEvent, ...] = field(default=(), init=False)
    path_slack_update_history: list[PathSlackUpdateRecord] = field(default_factory=list, init=False)
    hard_job_soft_delay_charge_ledger: dict[tuple[int, int], list[HardJobSoftDelayCharge]] = field(
        default_factory=dict, init=False
    )

    def initialize(self) -> RuntimeState:
        """Initialize and store the runtime state."""

        self.state = initialize_runtime(
            hard_tasks=self.hard_tasks,
            soft_tasks=self.soft_tasks,
            platform=self.platform,
            hard_rta_result=self.hard_rta_result,
        )
        self._last_soft_job_release_events = ()
        self._last_soft_job_completion_events = ()
        self._last_hard_job_completion_events = ()
        self.path_slack_update_history = []
        self.hard_job_soft_delay_charge_ledger = {}
        return self.state

    @property
    def hard_task_by_id(self) -> dict[TaskId, Task]:
        """Return hard-task templates keyed by task id."""

        return {task.task_id: task for task in self.hard_tasks}

    @property
    def soft_task_by_id(self) -> dict[TaskId, Task]:
        """Return soft-task templates keyed by task id."""

        return {task.task_id: task for task in self.soft_tasks}

    def advance_schedule_stage(self) -> RuntimeState:
        """Advance only the runtime schedule-projection stage at the current time."""

        if self.state is None:
            raise RuntimeError("RuntimeSimulator must be initialized before schedule advancement.")
        self._last_soft_job_completion_events = _advance_schedule_stage_with_events(
            runtime_state=self.state,
            hard_task_by_id=self.hard_task_by_id,
            soft_task_by_id=self.soft_task_by_id,
            platform=self.platform,
        )
        return self.state

    def renew_hard_jobs_stage(self) -> RuntimeState:
        """Advance only the hard-job renew stage at the current time."""

        if self.state is None:
            raise RuntimeError("RuntimeSimulator must be initialized before hard-job renew.")
        self._last_hard_job_completion_events = _renew_hard_jobs_stage_with_events(
            runtime_state=self.state,
            hard_task_by_id=self.hard_task_by_id,
            platform=self.platform,
            hard_rta_result=self.hard_rta_result,
            hard_safety_validation_mode=self.hard_safety_validation_mode,
            charge_ledger=self.hard_job_soft_delay_charge_ledger,
        )
        return self.state

    def soft_job_arrival_stage(self) -> RuntimeState:
        """Process soft-job arrivals at the current runtime time."""

        if self.state is None:
            raise RuntimeError(
                "RuntimeSimulator must be initialized before soft-job arrival processing."
            )
        self._last_soft_job_release_events = _soft_job_arrival_stage_with_events(
            runtime_state=self.state,
            soft_task_by_id=self.soft_task_by_id,
        )
        return self.state

    def soft_cpu_progress_stage(self) -> RuntimeState:
        """Advance running soft CPU nodes by one unit and increment runtime time."""

        if self.state is None:
            raise RuntimeError(
                "RuntimeSimulator must be initialized before soft CPU progress."
            )
        return soft_cpu_progress_stage(
            self.state,
            platform=self.platform,
        )

    def soft_schedule_selection_stage(self, *, policy) -> RuntimeState:
        """Run the soft schedule selection stage at the current runtime time.

        Calls generate_soft_cpu_action_candidates, generate_safe_soft_fpga_batch_candidates,
        select_soft_schedule_actions, _apply_selected_soft_cpu_actions, and optionally
        _commit_soft_fpga_batch_and_replan_hard_schedule.
        """
        if self.state is None:
            raise RuntimeError(
                "RuntimeSimulator must be initialized before soft schedule selection."
            )
        return soft_schedule_selection_stage(
            self.state,
            hard_tasks=self.hard_tasks,
            soft_tasks=self.soft_tasks,
            platform=self.platform,
            policy=policy,
            scheduling_method=self.scheduling_method,
        )

    def step(self) -> RuntimeStepResult:
        """Advance one full runtime step from time ``t`` to ``t+1``."""

        if self.state is None:
            raise RuntimeError("RuntimeSimulator must be initialized before step().")
        if self.soft_tasks and self.policy is None:
            raise RuntimeError(
                "RuntimeSimulator.step() requires a non-None policy when soft tasks are present."
            )

        current_time = self.state.time
        if getattr(self.state,'admission_diagnostics',None) is not None:
            self.state.admission_diagnostics.clear()
        self._last_soft_job_completion_events = ()
        self.advance_schedule_stage()
        soft_job_completion_events = self._last_soft_job_completion_events
        hard_renew_fired = _has_completed_hard_job(self.state)
        self._last_hard_job_completion_events = ()
        self.renew_hard_jobs_stage()
        hard_job_completion_events = self._last_hard_job_completion_events
        self._last_soft_job_release_events = ()
        self.soft_job_arrival_stage()
        soft_job_release_events = self._last_soft_job_release_events

        if self.soft_tasks:
            commit_result = _select_and_commit_soft_schedule_stage(
                runtime_state=self.state,
                hard_tasks=self.hard_tasks,
                soft_tasks=self.soft_tasks,
                platform=self.platform,
                policy=self.policy,
                scheduling_method=self.scheduling_method,
                path_slack_update_history=self.path_slack_update_history,
                hard_safety_validation_mode=self.hard_safety_validation_mode,
                charge_ledger=self.hard_job_soft_delay_charge_ledger,
            )
        else:
            commit_result = SoftScheduleCommitResult(
                decision=SoftScheduleDecision(cpu_actions=(), fpga_batch=None),
                submitted_batch=None,
            )

        execution_snapshot = _capture_execution_snapshot(
            self.state,
            start=current_time,
            end=current_time + 1,
        )
        cpu_actions_for_result = _copy_cpu_actions_for_step_result(
            commit_result.decision.cpu_actions
        )
        self.soft_cpu_progress_stage()

        return RuntimeStepResult(
            time=current_time,
            next_time=self.state.time,
            hard_renew_fired=hard_renew_fired,
            soft_cpu_actions=cpu_actions_for_result,
            soft_fpga_batch=commit_result.decision.fpga_batch,
            submitted_fpga_batch=commit_result.submitted_batch,
            execution_snapshot=execution_snapshot,
            soft_job_release_events=soft_job_release_events,
            soft_job_completion_events=soft_job_completion_events,
            hard_job_completion_events=hard_job_completion_events,
            slack_enabled_batch_admitted=commit_result.slack_enabled_batch_admitted,
            submitted_fpga_instance_wait_times=commit_result.submitted_fpga_instance_wait_times,
            soft_npu_action=(dict(self.state.npu_action_history[-1])
                if self.state.npu_action_history and self.state.npu_action_history[-1]['time']==current_time else None),
        )
