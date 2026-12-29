"""Debug-only helpers for diagnosing soft-FPGA admission / replan failures."""

from __future__ import annotations

import copy
from dataclasses import dataclass

from src.admission import (
    SoftFPGAAdmissionCandidateDiagnostic,
    analyze_soft_fpga_batch_candidate_admission,
)
from src.hard_schedule import (
    HardScheduleEventKind,
    StaticHardScheduleAuxiliaryState,
    StaticHardScheduleTemporaryState,
    _push_event,
    generate_static_hard_schedule,
)
from src.model import PathId, ResourceId, Task, TaskId
from src.platform import Platform
from src.policy import SoftSchedulingPolicy
from src.runtime import (
    HardPathSlackReplanError,
    RuntimeState,
    _commit_soft_fpga_batch_and_replan_hard_schedule,
    _extract_existing_cpu_future_workload_for_soft_batch_replan,
    _extract_existing_fpga_future_workload_for_soft_batch_replan,
    _require_hard_schedule,
    _restore_active_soft_batches_to_temporary_state,
)
from src.soft_schedule import SoftFPGABatchCandidate, SoftFPGABatch


@dataclass(slots=True, frozen=True)
class HardPathFinishComparison:
    """Compare one hard path finish time across three debug branches."""

    task_id: int
    job_id: int
    path_id: int
    stored_slack: float
    old_finish: int
    replan_only_finish: int
    soft_replan_finish: int
    replan_only_delta: int
    soft_only_delta: int
    total_delta: int


@dataclass(slots=True, frozen=True)
class SoftBatchCounterfactualResult:
    """Store the full three-branch admission-failure counterfactual result."""

    current_time: int
    candidate: SoftFPGABatchCandidate
    admission: SoftFPGAAdmissionCandidateDiagnostic
    path_comparisons: tuple[HardPathFinishComparison, ...]
    replan_is_schedule_preserving: bool
    changed_path_count: int
    max_absolute_replan_only_delta: int
    original_failure_reproduced: bool
    reproduced_exception: str | None
    base_hard_schedule_text: str
    replan_only_hard_schedule_text: str
    soft_replan_hard_schedule_text: str


def render_hard_schedule_text(runtime_state: RuntimeState) -> str:
    """Render the current hard schedule into a stable plain-text snapshot."""

    hard_schedule = _require_hard_schedule(runtime_state)
    lines: list[str] = []
    for (task_id, job_id), job_schedule in sorted(hard_schedule.jobs.items()):
        lines.append(f"[JOB] task_id={task_id} job_id={job_id}")
        for node_id, entry in sorted(job_schedule.node_schedules.items()):
            if entry.cpu_intervals:
                cpu_intervals = [(interval.start, interval.end) for interval in entry.cpu_intervals]
                lines.append(f"node_id={node_id} cpu_intervals={cpu_intervals}")
            if entry.fpga_interval is not None:
                lines.append(
                    "node_id="
                    f"{node_id} fpga_interval=("
                    f"{entry.fpga_interval.config_start},"
                    f"{entry.fpga_interval.config_end},"
                    f"{entry.fpga_interval.execution_end})"
                )
    return "\n".join(lines) + "\n"


def collect_predicted_hard_path_finish_times(
    *,
    runtime_state: RuntimeState,
    hard_tasks: dict[TaskId, Task],
) -> dict[tuple[TaskId, int, PathId], int]:
    """Return predicted finish times for every hard job-path in the current hard schedule."""

    hard_schedule = _require_hard_schedule(runtime_state)
    finish_times: dict[tuple[TaskId, int, PathId], int] = {}
    for (task_id, job_id), job_schedule in sorted(hard_schedule.jobs.items()):
        task = hard_tasks[task_id]
        analysis = task.require_static_analysis()
        for path_id, path_analysis in sorted(analysis.paths.items()):
            last_node_id = path_analysis.nodes[-1]
            try:
                node_entry = job_schedule.node_schedules[last_node_id]
            except KeyError as exc:
                raise ValueError(
                    f"Hard job {task_id}:{job_id} is missing scheduled path-tail node {last_node_id} "
                    f"for path_id={path_id}."
                ) from exc
            last_node = task.nodes[last_node_id]
            if last_node.is_cpu():
                if not node_entry.cpu_intervals:
                    raise ValueError(
                        f"Hard CPU path-tail node {task_id}:{job_id}:{last_node_id} has no CPU intervals."
                    )
                finish_times[(task_id, job_id, path_id)] = node_entry.cpu_intervals[-1].end
            else:
                if node_entry.fpga_interval is None:
                    raise ValueError(
                        f"Hard FPGA path-tail node {task_id}:{job_id}:{last_node_id} has no fpga_interval."
                    )
                finish_times[(task_id, job_id, path_id)] = node_entry.fpga_interval.execution_end
    return finish_times


def _debug_replan_hard_schedule_without_slack_update(
    *,
    runtime_state: RuntimeState,
    hard_task_by_id: dict[TaskId, Task],
    platform: Platform,
) -> None:
    """Run the formal remaining-hard-schedule rebuild without path-slack updates."""

    hard_schedule = _require_hard_schedule(runtime_state)
    replan_time = runtime_state.time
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
    )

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

    _extract_existing_cpu_future_workload_for_soft_batch_replan(
        existing_job_schedules=existing_job_schedules,
        hard_task_by_id=hard_task_by_id,
        temporary_state=temporary_state,
        auxiliary_state=auxiliary_state,
        fixed_resource_ids=fixed_resource_ids,
        unreleased_job_keys=unreleased_existing_job_keys,
        replan_time=replan_time,
    )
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
    )


def _debug_apply_soft_fpga_batch_without_hard_slack_update(
    *,
    runtime_state: RuntimeState,
    candidate: SoftFPGABatchCandidate,
    hard_task_by_id: dict[TaskId, Task],
    soft_task_by_id: dict[TaskId, Task],
    platform: Platform,
) -> SoftFPGABatch:
    """Apply a soft FPGA batch to a copied runtime state without invoking hard replan."""

    return _commit_soft_fpga_batch_and_replan_hard_schedule(
        runtime_state=runtime_state,
        candidate=candidate,
        hard_task_by_id=hard_task_by_id,
        soft_task_by_id=soft_task_by_id,
        platform=platform,
        replan_hard_schedule=False,
    )


def run_soft_batch_counterfactual_validation(
    *,
    runtime_state: RuntimeState,
    candidate: SoftFPGABatchCandidate,
    hard_tasks: dict[TaskId, Task],
    soft_tasks: dict[TaskId, Task],
    platform: Platform,
    policy: SoftSchedulingPolicy,
) -> SoftBatchCounterfactualResult:
    """Run base / replan-only / soft+replan branches from one identical runtime state."""

    del policy
    base_state = copy.deepcopy(runtime_state)
    replan_only_state = copy.deepcopy(runtime_state)
    soft_state = copy.deepcopy(runtime_state)
    reproduce_state = copy.deepcopy(runtime_state)

    old_finish = collect_predicted_hard_path_finish_times(
        runtime_state=base_state,
        hard_tasks=hard_tasks,
    )

    _debug_replan_hard_schedule_without_slack_update(
        runtime_state=replan_only_state,
        hard_task_by_id=hard_tasks,
        platform=platform,
    )
    replan_only_finish = collect_predicted_hard_path_finish_times(
        runtime_state=replan_only_state,
        hard_tasks=hard_tasks,
    )

    _debug_apply_soft_fpga_batch_without_hard_slack_update(
        runtime_state=soft_state,
        candidate=candidate,
        hard_task_by_id=hard_tasks,
        soft_task_by_id=soft_tasks,
        platform=platform,
    )
    _debug_replan_hard_schedule_without_slack_update(
        runtime_state=soft_state,
        hard_task_by_id=hard_tasks,
        platform=platform,
    )
    reproduced_exception: str | None = None
    original_failure_reproduced = False
    try:
        _commit_soft_fpga_batch_and_replan_hard_schedule(
            runtime_state=reproduce_state,
            candidate=candidate,
            hard_task_by_id=hard_tasks,
            soft_task_by_id=soft_tasks,
            platform=platform,
            replan_hard_schedule=True,
        )
    except HardPathSlackReplanError as exc:
        original_failure_reproduced = True
        reproduced_exception = repr(exc)
    soft_replan_finish = collect_predicted_hard_path_finish_times(
        runtime_state=soft_state,
        hard_tasks=hard_tasks,
    )

    admission = analyze_soft_fpga_batch_candidate_admission(
        candidate=candidate,
        runtime_state=runtime_state,
        hard_tasks=hard_tasks,
        soft_tasks=soft_tasks,
        platform=platform,
    )
    stored_slack_by_path = {
        (path.task_id, path.job_id, path.path_id): path.stored_path_slack
        for path in admission.affected_paths
    }
    all_keys = sorted(set(old_finish) | set(replan_only_finish) | set(soft_replan_finish))
    comparisons: list[HardPathFinishComparison] = []
    for key in all_keys:
        base_value = old_finish[key]
        replan_value = replan_only_finish[key]
        soft_value = soft_replan_finish[key]
        comparisons.append(
            HardPathFinishComparison(
                task_id=key[0],
                job_id=key[1],
                path_id=key[2],
                stored_slack=stored_slack_by_path.get(key, float("nan")),
                old_finish=base_value,
                replan_only_finish=replan_value,
                soft_replan_finish=soft_value,
                replan_only_delta=replan_value - base_value,
                soft_only_delta=soft_value - replan_value,
                total_delta=soft_value - base_value,
            )
        )
    replan_is_schedule_preserving = all(
        comparison.replan_only_delta == 0 for comparison in comparisons
    )
    changed_path_count = sum(1 for comparison in comparisons if comparison.replan_only_delta != 0)
    max_absolute_replan_only_delta = max(
        (abs(comparison.replan_only_delta) for comparison in comparisons),
        default=0,
    )
    return SoftBatchCounterfactualResult(
        current_time=runtime_state.time,
        candidate=candidate,
        admission=admission,
        path_comparisons=tuple(comparisons),
        replan_is_schedule_preserving=replan_is_schedule_preserving,
        changed_path_count=changed_path_count,
        max_absolute_replan_only_delta=max_absolute_replan_only_delta,
        original_failure_reproduced=original_failure_reproduced,
        reproduced_exception=reproduced_exception,
        base_hard_schedule_text=render_hard_schedule_text(base_state),
        replan_only_hard_schedule_text=render_hard_schedule_text(replan_only_state),
        soft_replan_hard_schedule_text=render_hard_schedule_text(soft_state),
    )
