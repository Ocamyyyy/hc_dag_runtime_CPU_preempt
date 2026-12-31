"""Tests for runtime-state bookkeeping helpers."""

from src.runtime_state import ActiveSoftJob, RuntimeState


def test_runtime_state_soft_job_bookkeeping() -> None:
    """Verify empty runtime state still supports active soft-job bookkeeping."""

    state = RuntimeState()

    assert state.time == 0
    assert state.is_rec_idle()
    assert state.active_soft_job_count(7) == 0

    state.next_soft_job_ids[7] = 1

    job = ActiveSoftJob(
        task_id=7,
        job_id=3,
        release_time=0,
        remaining_pred_count={},
    )
    state.add_active_soft_job(job)

    assert state.active_soft_job_count(7) == 1
    assert state.active_soft_jobs[7][3] is job

    state.remove_active_soft_job(7, 3)

    assert state.active_soft_job_count(7) == 0
