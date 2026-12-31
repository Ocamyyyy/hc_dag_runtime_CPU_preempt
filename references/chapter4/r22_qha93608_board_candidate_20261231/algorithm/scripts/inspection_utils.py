"""Shared helpers for manual inspection scripts."""

from __future__ import annotations

from pathlib import Path
import re

from src.hard_rta import RTAProgressEvent, RTAProgressKind
from src.platform import Platform, Resource, ResourceType


class DualLogger:
    """Write inspection text to both stdout and an optional file."""

    def __init__(self, output_path: Path | None = None) -> None:
        self.output_path = output_path
        self._handle = None if output_path is None else output_path.open("w", encoding="utf-8")

    def log(self, text: str = "") -> None:
        """Print one line and mirror it into the output file when present."""

        print(text, flush=True)
        if self._handle is not None:
            self._handle.write(text + "\n")
            self._handle.flush()

    def close(self) -> None:
        """Close the underlying output file when one is open."""

        if self._handle is not None:
            self._handle.close()
            self._handle = None


def build_demo_platform(cpu_count: int, rp_count: int) -> Platform:
    """Build a small demo platform for inspection scripts."""

    cpus = {
        resource_id: Resource(resource_id=resource_id, resource_type=ResourceType.CPU)
        for resource_id in range(cpu_count)
    }
    rps = {
        100 + resource_id: Resource(resource_id=100 + resource_id, resource_type=ResourceType.FPGA_RP)
        for resource_id in range(rp_count)
    }
    return Platform(
        cpus=cpus,
        rps=rps,
        rec=Resource(resource_id=999, resource_type=ResourceType.REC),
        initial_rp_state={resource_id: None for resource_id in rps},
    )


def next_experiment_dir(base_dir: Path) -> Path:
    """Create and return the next experiment_n directory."""

    base_dir.mkdir(parents=True, exist_ok=True)
    pattern = re.compile(r"experiment_(\d+)$")
    max_index = 0
    for path in base_dir.iterdir():
        if not path.is_dir():
            continue
        match = pattern.match(path.name)
        if match is not None:
            max_index = max(max_index, int(match.group(1)))

    experiment_dir = base_dir / f"experiment_{max_index + 1}"
    experiment_dir.mkdir(parents=True, exist_ok=False)
    return experiment_dir


def print_workload_summary(task_set, logger: DualLogger) -> None:
    """Print one human-readable summary of the generated workload."""

    logger.log("=" * 80)
    logger.log("[WORKLOAD SUMMARY]")
    logger.log(f"  task_count = {len(task_set.tasks)}")
    logger.log("=" * 80)

    for task in task_set.tasks:
        analysis = task.static_analysis
        total_occupancy = sum(node.occupancy_time() for node in task.nodes.values())
        aggregate_work_ratio = total_occupancy / task.period
        cpu_node_count = sum(1 for node in task.nodes.values() if node.is_cpu())
        fpga_node_count = sum(1 for node in task.nodes.values() if node.is_fpga())
        path_count = None if analysis is None else len(analysis.paths)

        logger.log(
            f"[TASK] task_id={task.task_id} criticality={task.criticality.name} "
            f"priority={task.priority} period={task.period} deadline={task.deadline} "
            f"max_active_jobs={task.max_active_jobs} nodes={len(task.nodes)} paths={path_count} "
            f"cpu_nodes={cpu_node_count} fpga_nodes={fpga_node_count} "
            f"total_occupancy={total_occupancy} aggregate_work_ratio={aggregate_work_ratio:.4f}"
        )

        for node_id in task.topological_order():
            node = task.nodes[node_id]
            logger.log(
                "  "
                f"node={node.node_id} type={node.node_type.name} e={node.execution_time} "
                f"r={node.reconfiguration_time} map={node.mapped_resource} bitstream={node.bitstream}"
            )


def build_rta_progress_printer(
    task_by_id: dict[int, object],
    logger: DualLogger,
):
    """Build one formatted hard RTA progress callback bound to the task-set logger."""

    def print_rta_progress(event: RTAProgressEvent) -> None:
        task = task_by_id.get(event.task_id)

        if event.kind is RTAProgressKind.TASK_START:
            path_count = 0 if task is None else len(task.require_static_analysis().paths)
            deadline = None if task is None else task.deadline
            priority = None if task is None else task.priority
            logger.log("=" * 80)
            logger.log(
                f"[TASK START] task={event.task_id} priority={priority} deadline={deadline} paths={path_count}"
            )
            logger.log("=" * 80)
            return

        if event.kind is RTAProgressKind.PATH_START:
            logger.log(
                f"[PATH START] task={event.task_id} path_id={event.path_id} nodes={event.path}"
            )
            return

        if event.kind is RTAProgressKind.LP_ILP_START:
            logger.log(
                f"  [LP ILP START] task={event.task_id} path_id={event.path_id} "
                f"variables={event.variable_count} constraints={event.constraint_count}"
            )
            return

        if event.kind is RTAProgressKind.LP_ILP_PROGRESS:
            logger.log(
                f"  [LP ILP RUNNING] task={event.task_id} path_id={event.path_id} "
                f"elapsed={event.elapsed_seconds:.1f}s variables={event.variable_count} "
                f"constraints={event.constraint_count}"
            )
            return

        if event.kind is RTAProgressKind.LP_ILP_END:
            logger.log(
                f"  [LP ILP END] task={event.task_id} path_id={event.path_id} "
                f"elapsed={event.elapsed_seconds:.2f}s"
            )
            return

        if event.kind is RTAProgressKind.PATH_END and event.path_result is not None:
            deadline = None if task is None else task.deadline
            logger.log(
                f"[PATH END] task={event.task_id} path_id={event.path_id} nodes={event.path}"
            )
            logger.log(f"  len                 = {event.path_result.path_length}")
            logger.log(f"  hp_interference     = {event.path_result.hp_interference}")
            logger.log(f"  self_interference   = {event.path_result.self_interference}")
            logger.log(f"  hp_rec_blocking     = {event.path_result.hp_rec_blocking}")
            logger.log(f"  self_rec_blocking   = {event.path_result.self_rec_blocking}")
            logger.log(f"  lp_blocking         = {event.path_result.lp_blocking}")
            logger.log(f"  response_time       = {event.path_result.response_time}")
            logger.log(f"  deadline            = {deadline}")
            logger.log(f"  slack               = {event.path_result.slack}")
            logger.log(
                f"  schedulable         = {'YES' if event.path_result.schedulable else 'NO'}"
            )
            return

        if event.kind is RTAProgressKind.TASK_END and event.task_result is not None:
            path_count = len(event.task_result.path_results)
            minimum_path_slack = (
                min(event.task_result.delta_base.values())
                if event.task_result.delta_base
                else None
            )
            logger.log("-" * 80)
            logger.log(f"[TASK END] task={event.task_id}")
            logger.log(f"  deadline              = {event.task_result.deadline}")
            logger.log(f"  path_count            = {path_count}")
            logger.log(f"  worst_response_time   = {event.task_result.worst_response_time}")
            logger.log(f"  minimum_path_slack    = {minimum_path_slack}")
            logger.log(
                f"  schedulable           = {'YES' if event.task_result.schedulable else 'NO'}"
            )
            logger.log("-" * 80)

    return print_rta_progress
