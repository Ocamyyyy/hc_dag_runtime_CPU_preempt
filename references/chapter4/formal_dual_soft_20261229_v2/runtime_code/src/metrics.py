"""Collect reusable experiment metrics from structured runtime events."""

from __future__ import annotations

from dataclasses import dataclass, field
from math import ceil

from src.runtime import (
    HardJobSoftDelayCharge,
    RuntimeState,
    RuntimeStepResult,
    get_minimum_active_hard_path_slack,
)


PATH_SLACK_TOLERANCE = 1e-9


def nearest_rank_percentile(values: list[float], probability: float) -> float:
    """Return one nearest-rank percentile with a reproducible discrete rule."""

    if not 0.0 <= probability <= 1.0:
        raise ValueError("probability must lie in [0, 1].")
    if not values:
        raise ValueError("nearest_rank_percentile requires a non-empty value list.")
    sorted_values = sorted(values)
    rank = ceil(probability * len(sorted_values))
    return sorted_values[max(0, rank - 1)]


@dataclass(slots=True, frozen=True)
class SoftJobMetrics:
    """Store finalized soft-job and soft-FPGA mechanism metrics."""

    measurement_start: int
    measurement_end: int
    measurement_duration: int
    released_soft_jobs: int
    dropped_soft_jobs: int
    completed_soft_jobs: int
    pending_soft_jobs: int
    soft_throughput: float
    soft_job_completion_ratio: float
    soft_job_drop_ratio: float
    pending_soft_job_ratio: float
    mean_soft_job_response_time: float
    median_soft_job_response_time: float
    p95_soft_job_response_time: float
    submitted_soft_fpga_batch_count: int
    slack_enabled_batch_count: int
    slack_enabled_batch_ratio: float


@dataclass(slots=True)
class SoftJobMetricsCollector:
    """Collect soft release/drop/completion counts from runtime step results."""

    measurement_start: int
    measurement_end: int
    released_soft_jobs: int = 0
    dropped_soft_jobs: int = 0
    completed_soft_jobs: int = 0
    submitted_soft_fpga_batch_count: int = 0
    slack_enabled_batch_count: int = 0
    response_times: list[int] = field(default_factory=list)
    _seen_releases: set[tuple[int, int]] = field(default_factory=set)
    _seen_completions: set[tuple[int, int]] = field(default_factory=set)

    def __post_init__(self) -> None:
        if self.measurement_end < self.measurement_start:
            raise ValueError("measurement_end must be >= measurement_start.")

    def observe_step(self, step_result: RuntimeStepResult) -> None:
        """Accumulate metrics from one runtime step result."""

        for event in step_result.soft_job_release_events:
            key = (event.task_id, event.job_id)
            if key in self._seen_releases:
                raise ValueError(f"Duplicate soft job release event for {key}.")
            self._seen_releases.add(key)
            if self.measurement_start <= event.release_time < self.measurement_end:
                self.released_soft_jobs += 1
                if event.dropped:
                    self.dropped_soft_jobs += 1

        for event in step_result.soft_job_completion_events:
            key = (event.task_id, event.job_id)
            if key in self._seen_completions:
                raise ValueError(f"Duplicate soft job completion event for {key}.")
            self._seen_completions.add(key)
            if self.measurement_start <= event.completion_time <= self.measurement_end:
                self.completed_soft_jobs += 1
                self.response_times.append(event.completion_time - event.release_time)

        if step_result.submitted_fpga_batch is not None:
            self.submitted_soft_fpga_batch_count += 1
            if step_result.slack_enabled_batch_admitted:
                self.slack_enabled_batch_count += 1

    def finalize(self) -> SoftJobMetrics:
        """Finalize one immutable metrics snapshot."""

        duration = self.measurement_end - self.measurement_start
        throughput = 0.0 if duration == 0 else self.completed_soft_jobs / duration
        completion_ratio = (
            0.0
            if self.released_soft_jobs == 0
            else self.completed_soft_jobs / self.released_soft_jobs
        )
        drop_ratio = (
            0.0
            if self.released_soft_jobs == 0
            else self.dropped_soft_jobs / self.released_soft_jobs
        )
        pending_soft_jobs = max(
            0,
            self.released_soft_jobs - self.dropped_soft_jobs - self.completed_soft_jobs,
        )
        pending_ratio = (
            0.0
            if self.released_soft_jobs == 0
            else pending_soft_jobs / self.released_soft_jobs
        )
        if self.response_times:
            mean_response_time = sum(self.response_times) / len(self.response_times)
            median_response_time = nearest_rank_percentile(self.response_times, 0.50)
            p95_response_time = nearest_rank_percentile(self.response_times, 0.95)
        else:
            mean_response_time = 0.0
            median_response_time = 0.0
            p95_response_time = 0.0
        slack_enabled_batch_ratio = (
            0.0
            if self.submitted_soft_fpga_batch_count == 0
            else self.slack_enabled_batch_count / self.submitted_soft_fpga_batch_count
        )
        return SoftJobMetrics(
            measurement_start=self.measurement_start,
            measurement_end=self.measurement_end,
            measurement_duration=duration,
            released_soft_jobs=self.released_soft_jobs,
            dropped_soft_jobs=self.dropped_soft_jobs,
            completed_soft_jobs=self.completed_soft_jobs,
            pending_soft_jobs=pending_soft_jobs,
            soft_throughput=throughput,
            soft_job_completion_ratio=completion_ratio,
            soft_job_drop_ratio=drop_ratio,
            pending_soft_job_ratio=pending_ratio,
            mean_soft_job_response_time=mean_response_time,
            median_soft_job_response_time=median_response_time,
            p95_soft_job_response_time=p95_response_time,
            submitted_soft_fpga_batch_count=self.submitted_soft_fpga_batch_count,
            slack_enabled_batch_count=self.slack_enabled_batch_count,
            slack_enabled_batch_ratio=slack_enabled_batch_ratio,
        )


@dataclass(slots=True, frozen=True)
class HardSafetyMetrics:
    """Store finalized hard-safety metrics observed during one runtime run."""

    measurement_start: int
    measurement_end: int
    measurement_duration: int
    completed_hard_jobs: int
    missed_hard_jobs: int
    hard_deadline_miss_ratio: float
    minimum_residual_path_slack: float
    maximum_normalized_path_slack_consumption: float
    maximum_hard_sink_finish_shift: float


@dataclass(slots=True)
class HardSafetyMetricsCollector:
    """Collect reusable hard-safety metrics from runtime states and events."""

    measurement_start: int
    measurement_end: int
    base_path_slacks: dict[tuple[int, int], float]
    completed_hard_jobs: int = 0
    missed_hard_jobs: int = 0
    minimum_residual_path_slack: float = float("inf")
    maximum_normalized_path_slack_consumption: float = 0.0
    maximum_hard_sink_finish_shift: float = 0.0
    _seen_completions: set[tuple[int, int]] = field(default_factory=set)
    _observed_any_path: bool = False

    def __post_init__(self) -> None:
        if self.measurement_end < self.measurement_start:
            raise ValueError("measurement_end must be >= measurement_start.")
        normalized_bases: dict[tuple[int, int], float] = {}
        for key, value in self.base_path_slacks.items():
            if value < 0.0:
                raise ValueError(f"Base path slack must be non-negative for {key}: {value}.")
            normalized_bases[key] = float(value)
        self.base_path_slacks = normalized_bases

    def observe_initial_state(self, runtime_state: RuntimeState | None) -> None:
        """Capture the initial hard-path slack state at measurement start."""

        self._observe_runtime_state(runtime_state)

    def observe_step(
        self,
        step_result: RuntimeStepResult,
        runtime_state: RuntimeState | None,
    ) -> None:
        """Accumulate one runtime step of hard completion and slack observations."""

        for event in step_result.hard_job_completion_events:
            key = (event.task_id, event.job_id)
            if key in self._seen_completions:
                raise ValueError(f"Duplicate hard job completion event for {key}.")
            self._seen_completions.add(key)
            if self.measurement_start <= event.completion_time < self.measurement_end:
                self.completed_hard_jobs += 1
                if event.completion_time > event.absolute_deadline:
                    self.missed_hard_jobs += 1
        self._observe_runtime_state(runtime_state)

    def observe_delay_charge(self, charge: HardJobSoftDelayCharge) -> None:
        """Accumulate one observed hard sink-finish shift from the charge ledger."""

        if charge.observed_sink_delay < 0:
            raise ValueError("Hard sink finish shift must be non-negative.")
        if self.measurement_start <= charge.current_time < self.measurement_end:
            self.maximum_hard_sink_finish_shift = max(
                self.maximum_hard_sink_finish_shift,
                float(charge.observed_sink_delay),
            )

    def finalize(self) -> HardSafetyMetrics:
        """Finalize one immutable hard-safety snapshot."""

        if not self._observed_any_path:
            raise ValueError("No active hard path slack was observed in the measurement window.")
        duration = self.measurement_end - self.measurement_start
        miss_ratio = (
            0.0
            if self.completed_hard_jobs == 0
            else self.missed_hard_jobs / self.completed_hard_jobs
        )
        max_consumption = min(
            1.0,
            max(0.0, self.maximum_normalized_path_slack_consumption),
        )
        return HardSafetyMetrics(
            measurement_start=self.measurement_start,
            measurement_end=self.measurement_end,
            measurement_duration=duration,
            completed_hard_jobs=self.completed_hard_jobs,
            missed_hard_jobs=self.missed_hard_jobs,
            hard_deadline_miss_ratio=miss_ratio,
            minimum_residual_path_slack=self.minimum_residual_path_slack,
            maximum_normalized_path_slack_consumption=max_consumption,
            maximum_hard_sink_finish_shift=self.maximum_hard_sink_finish_shift,
        )

    def _observe_runtime_state(self, runtime_state: RuntimeState | None) -> None:
        if runtime_state is None or runtime_state.hard_schedule is None:
            return
        minimum_slack = get_minimum_active_hard_path_slack(runtime_state)
        if runtime_state.hard_schedule.jobs:
            self.minimum_residual_path_slack = min(
                self.minimum_residual_path_slack,
                minimum_slack,
            )
        for _, job_schedule in sorted(runtime_state.hard_schedule.jobs.items()):
            task_id = int(job_schedule.job.task_id)
            observed_path_ids = set(job_schedule.job.path_slack.keys())
            base_keys = {
                path_id
                for (base_task_id, path_id), _ in self.base_path_slacks.items()
                if base_task_id == task_id
            }
            if observed_path_ids != base_keys:
                raise ValueError(
                    "Active hard job path IDs do not match the configured base path IDs: "
                    f"task_id={task_id}, observed={sorted(observed_path_ids)}, "
                    f"expected={sorted(base_keys)}."
                )
            for path_id, residual in sorted(job_schedule.job.path_slack.items()):
                self._observed_any_path = True
                self._observe_path_slack(
                    task_id=task_id,
                    path_id=int(path_id),
                    residual=float(residual),
                )

    def _observe_path_slack(self, *, task_id: int, path_id: int, residual: float) -> None:
        key = (task_id, path_id)
        if key not in self.base_path_slacks:
            raise ValueError(f"Missing base path slack for hard path {key}.")
        base = self.base_path_slacks[key]
        if base == 0.0:
            if residual < -PATH_SLACK_TOLERANCE:
                raise ValueError(
                    "Residual slack became negative for a zero-base hard path: "
                    f"path={key}, residual={residual}."
                )
            consumption = 0.0
        else:
            consumption = (base - residual) / base
            if consumption < -PATH_SLACK_TOLERANCE:
                raise ValueError(
                    "Residual slack exceeded base slack outside tolerance: "
                    f"path={key}, base={base}, residual={residual}, consumption={consumption}."
                )
            if consumption > 1.0 + PATH_SLACK_TOLERANCE:
                raise ValueError(
                    "Residual slack became negative outside tolerance: "
                    f"path={key}, base={base}, residual={residual}, consumption={consumption}."
                )
            if consumption < 0.0:
                consumption = 0.0
            elif consumption > 1.0:
                consumption = 1.0
        self.maximum_normalized_path_slack_consumption = max(
            self.maximum_normalized_path_slack_consumption,
            consumption,
        )
