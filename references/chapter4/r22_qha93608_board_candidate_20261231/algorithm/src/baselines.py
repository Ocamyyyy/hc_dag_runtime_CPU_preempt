"""Define executable baseline strategy descriptors for comparison experiments."""

from __future__ import annotations

from collections.abc import Callable
from dataclasses import dataclass
from enum import Enum

from src.admission import (
    SoftCPUActionCandidate,
    SoftFPGABatchCandidate,
    generate_no_batch_safe_soft_fpga_batch_candidates,
    generate_safe_soft_fpga_batch_candidates,
    generate_soft_cpu_action_candidates,
    generate_static_window_soft_fpga_batch_candidates,
)


class SchedulingMethod(Enum):
    """Enumerate the executable soft-FPGA admission baselines."""

    STATIC_WINDOW = "static_window"
    NO_BATCH_SAFE = "no_batch_safe"
    GREEDY_MAX_BATCH = "greedy_max_batch"
    PROPOSED = "proposed"


@dataclass(slots=True, frozen=True)
class BaselineConfig:
    """Describe one baseline method used in an experiment run."""

    method: SchedulingMethod
    name: str


SoftCPUCandidateProvider = Callable[..., list[SoftCPUActionCandidate]]
SoftFPGACandidateProvider = Callable[..., list[SoftFPGABatchCandidate]]


def list_baseline_strategies() -> list[BaselineConfig]:
    """Return the supported executable baseline descriptors."""

    return [
        BaselineConfig(method=SchedulingMethod.STATIC_WINDOW, name="Static-Window"),
        BaselineConfig(method=SchedulingMethod.PROPOSED, name="Proposed"),
    ]


def get_soft_cpu_candidate_provider() -> SoftCPUCandidateProvider:
    """Return the shared soft-CPU candidate provider used by all baselines."""

    return generate_soft_cpu_action_candidates


def get_soft_fpga_candidate_provider(method: SchedulingMethod) -> SoftFPGACandidateProvider:
    """Return the soft-FPGA candidate provider for one scheduling method."""

    if method is SchedulingMethod.PROPOSED:
        return generate_safe_soft_fpga_batch_candidates
    if method is SchedulingMethod.NO_BATCH_SAFE:
        return generate_no_batch_safe_soft_fpga_batch_candidates
    if method is SchedulingMethod.GREEDY_MAX_BATCH:
        return generate_safe_soft_fpga_batch_candidates
    if method is SchedulingMethod.STATIC_WINDOW:
        return generate_static_window_soft_fpga_batch_candidates
    raise ValueError(f"Unsupported scheduling method: {method}.")


def method_uses_hard_replanning(method: SchedulingMethod) -> bool:
    """Return whether the method replans the hard schedule after soft FPGA admission."""

    return method in {
        SchedulingMethod.NO_BATCH_SAFE,
        SchedulingMethod.GREEDY_MAX_BATCH,
        SchedulingMethod.PROPOSED,
    }
