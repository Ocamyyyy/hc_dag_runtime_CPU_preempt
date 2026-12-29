"""Provide DAG task-set generation utilities for simulation inputs.

This module focuses on reproducible hard/soft typed DAG workload generation
for the satellite-borne reconfigurable heterogeneous-platform simulator. It
does not implement hard RTA, hard schedule construction, admission control,
online policy, or runtime state-machine algorithms.
"""

from __future__ import annotations

import random
from collections import deque
from dataclasses import dataclass, field
from math import ceil, floor
from pathlib import Path as PathlibPath
from typing import Any, Iterator

import matplotlib.pyplot as plt

from src.model import Criticality, Node, NodeType, ResourceId, Task
from src.platform import Platform

try:
    import networkx as nx
except ImportError:  # pragma: no cover - fallback only matters when dependency is missing.
    nx = None


@dataclass(slots=True)
class WorkloadScenario:
    """Placeholder experiment scenario definition."""

    name: str
    parameters: dict[str, Any] = field(default_factory=dict)


@dataclass(slots=True)
class TaskSet:
    """Represent a generated task set.

    For generated hard task sets, tasks are stored in fixed-priority order.
    After generation, ``task_id`` and ``priority`` are kept identical, and a
    smaller task id means a higher priority.

    The :meth:`visualize` helper can save one PNG per task and optionally show
    figures interactively. When both ``output_dir is None`` and ``show=False``,
    the method prints a short textual summary and closes the generated figures.
    """

    tasks: list[Task]

    def hard_tasks(self) -> list[Task]:
        """Return all hard real-time tasks."""

        return [task for task in self.tasks if task.is_hard()]

    def soft_tasks(self) -> list[Task]:
        """Return all soft real-time tasks."""

        return [task for task in self.tasks if task.is_soft()]

    def __len__(self) -> int:
        """Return the number of tasks."""

        return len(self.tasks)

    def __iter__(self) -> Iterator[Task]:
        """Iterate over tasks in generation order."""

        return iter(self.tasks)

    def visualize(
        self,
        output_dir: str | PathlibPath | None = None,
        show: bool = False,
    ) -> None:
        """Visualize each task DAG for inspection only.

        If ``output_dir`` is provided, one image per task is written to that
        directory. If ``show`` is true, figures are also displayed. If neither
        saving nor showing is requested, the function prints a short textual
        summary and closes the generated figures without blocking.
        """

        save_dir: PathlibPath | None = None
        if output_dir is not None:
            save_dir = PathlibPath(output_dir)
            save_dir.mkdir(parents=True, exist_ok=True)

        if save_dir is None and not show:
            for task in self.tasks:
                total_occupancy = sum(node.occupancy_time() for node in task.nodes.values())
                aggregate_work_ratio = total_occupancy / task.period
                print(
                    f"Task {task.task_id}: criticality={task.criticality.name}, "
                    f"nodes={len(task.nodes)}, period={task.period}, deadline={task.deadline}, "
                    f"phase={task.phase}, priority={task.priority}, "
                    f"max_active_jobs={task.max_active_jobs}, "
                    f"aggregate_work_ratio={aggregate_work_ratio:.4f}"
                )

        for task in self.tasks:
            figure, axis = plt.subplots(figsize=(max(8, len(task.nodes) * 1.3), 6))
            self._draw_task(task=task, axis=axis)
            figure.tight_layout()

            if save_dir is not None:
                figure.savefig(save_dir / f"task_{task.task_id}_dag.png", dpi=150, bbox_inches="tight")

            if show:
                plt.show()

            plt.close(figure)

    @staticmethod
    def _draw_task(task: Task, axis: plt.Axes) -> None:
        """Draw one task DAG using networkx when available."""

        total_occupancy = sum(node.occupancy_time() for node in task.nodes.values())
        aggregate_work_ratio = total_occupancy / task.period
        axis.set_title(
            " | ".join(
                [
                    f"task_id={task.task_id}",
                    f"criticality={task.criticality.name}",
                    f"period={task.period}",
                    f"deadline={task.deadline}",
                    f"phase={task.phase}",
                    f"priority={task.priority}",
                    f"max_active_jobs={task.max_active_jobs}",
                    f"node_count={len(task.nodes)}",
                    f"total_occupancy={total_occupancy}",
                    f"aggregate_work_ratio={aggregate_work_ratio:.4f}",
                ]
            )
        )
        axis.axis("off")

        node_labels = {
            node_id: "\n".join(
                [
                    f"id={node.node_id}",
                    f"type={node.node_type.name}",
                    f"e={node.execution_time}",
                    f"r={node.reconfiguration_time}",
                    f"c={node.occupancy_time()}",
                    f"map={node.mapped_resource}",
                    f"bs={node.bitstream}" if node.is_fpga() else "bs=None",
                ]
            )
            for node_id, node in task.nodes.items()
        }
        positions = {
            node_id: (float(node_id), float(-len(task.predecessor_ids(node_id))))
            for node_id in sorted(task.nodes)
        }

        if nx is not None:
            graph = nx.DiGraph()
            graph.add_nodes_from(task.nodes.keys())
            graph.add_edges_from(sorted(task.edge_set()))
            node_colors = [
                "#8ecae6" if task.nodes[node_id].is_cpu() else "#ffb703"
                for node_id in graph.nodes
            ]
            nx.draw_networkx_nodes(graph, pos=positions, node_color=node_colors, node_size=2600, ax=axis)
            nx.draw_networkx_edges(graph, pos=positions, arrows=True, ax=axis)
            nx.draw_networkx_labels(graph, pos=positions, labels=node_labels, font_size=8, ax=axis)
            return

        for source_id, target_id in sorted(task.edge_set()):
            x_values = [positions[source_id][0], positions[target_id][0]]
            y_values = [positions[source_id][1], positions[target_id][1]]
            axis.annotate(
                "",
                xy=(x_values[1], y_values[1]),
                xytext=(x_values[0], y_values[0]),
                arrowprops={"arrowstyle": "->", "linewidth": 1.2},
            )

        for node_id, label in node_labels.items():
            color = "#8ecae6" if task.nodes[node_id].is_cpu() else "#ffb703"
            axis.text(
                positions[node_id][0],
                positions[node_id][1],
                label,
                ha="center",
                va="center",
                fontsize=8,
                bbox={"boxstyle": "round,pad=0.35", "facecolor": color, "edgecolor": "black"},
            )


@dataclass(slots=True)
class HardTaskSetConfig:
    """Configuration for reproducible random hard-task-set generation."""

    task_count: int
    node_count_range: tuple[int, int]
    period_range: tuple[int, int]
    deadline_ratio_range: tuple[float, float]
    node_load_ratio_range: tuple[float, float]
    fpga_node_ratio: float
    reconfiguration_ratio_range: tuple[float, float]
    edge_probability: float
    seed: int | None = None
    phase_values: list[int] | None = None


@dataclass(slots=True)
class SoftTaskSetConfig:
    """Configuration for reproducible random soft-task-set generation."""

    task_count: int
    node_count_range: tuple[int, int]
    period_range: tuple[int, int]
    node_load_ratio_range: tuple[float, float]
    fpga_node_ratio: float
    reconfiguration_ratio_range: tuple[float, float]
    edge_probability: float
    max_active_jobs_range: tuple[int, int]
    seed: int | None = None
    phase_values: list[int] | None = None


@dataclass(slots=True, frozen=True)
class ExperimentWorkloadConfig:
    """Configuration for one timing-first paper experiment workload sample."""

    time_unit_ms: int
    hard_task_count_range: tuple[int, int]
    soft_task_count_range: tuple[int, int]
    node_count_range: tuple[int, int]
    edge_probability_range: tuple[float, float]
    fpga_node_ratio_range: tuple[float, float]
    baseline_time_mean_ms: float
    baseline_time_std_ms: float
    baseline_time_min_ms: int
    baseline_time_max_ms: int
    fpga_execution_ratio_range: tuple[float, float]
    reconfiguration_time_mean_ms: float
    reconfiguration_time_std_ms: float
    reconfiguration_time_min_ms: int
    reconfiguration_time_max_ms: int
    hard_per_task_load_range: tuple[float, float]
    soft_per_task_load_range: tuple[float, float]
    hard_deadline_ratio_range: tuple[float, float]
    soft_max_active_jobs_range: tuple[int, int]
    seed: int


@dataclass(slots=True, frozen=True)
class ExperimentWorkloadMetadata:
    """Reproducibility and inspection metadata for one experiment workload."""

    seed: int
    sampled_hard_task_count: int
    sampled_soft_task_count: int
    hard_per_task_loads: dict[int, float]
    soft_per_task_loads: dict[int, float]
    hard_bottleneck_work: dict[int, float]
    soft_bottleneck_work: dict[int, float]
    hard_total_work: dict[int, int]
    soft_total_work: dict[int, int]
    hard_critical_paths: dict[int, int]
    soft_critical_paths: dict[int, int]
    hard_actual_task_loads: dict[int, float]
    soft_actual_task_loads: dict[int, float]
    hard_actual_set_load: float
    soft_actual_set_load: float
    hard_aggregate_work_ratios: dict[int, float]
    soft_aggregate_work_ratios: dict[int, float]
    cpu_resource_loads: dict[int, float]
    rp_resource_loads: dict[int, float]
    rec_resource_load: float
    baseline_node_times: dict[tuple[int, int], int]
    soft_cpu_offered_load: float


@dataclass(slots=True, frozen=True)
class _TaskWorkloadBreakdown:
    """Store the bottleneck-work decomposition for one mapped experiment task."""

    total_work: int
    critical_path: int
    cpu_work: int
    normalized_cpu_work: float
    rp_work: dict[ResourceId, int]
    maximum_rp_work: int
    rec_work: int
    bottleneck_work: float


@dataclass(slots=True, frozen=True)
class ExperimentWorkload:
    """Pair one generated mixed task set with its metadata."""

    task_set: TaskSet
    metadata: ExperimentWorkloadMetadata


class ExperimentWorkloadGenerationError(ValueError):
    """Raised when one experiment workload sample cannot be generated."""


def build_default_experiment_workload_config(
    *,
    hard_per_task_load_range: tuple[float, float],
    soft_per_task_load_range: tuple[float, float],
    seed: int,
) -> ExperimentWorkloadConfig:
    """Build the default paper-oriented experiment workload configuration."""

    return ExperimentWorkloadConfig(
        time_unit_ms=1,
        hard_task_count_range=(3, 5),
        soft_task_count_range=(2, 4),
        node_count_range=(5, 10),
        edge_probability_range=(0.20, 0.35),
        fpga_node_ratio_range=(0.30, 0.50),
        baseline_time_mean_ms=200.0,
        baseline_time_std_ms=100.0,
        baseline_time_min_ms=20,
        baseline_time_max_ms=400,
        fpga_execution_ratio_range=(0.25, 1.00),
        reconfiguration_time_mean_ms=200.0,
        reconfiguration_time_std_ms=50.0,
        reconfiguration_time_min_ms=100,
        reconfiguration_time_max_ms=300,
        hard_per_task_load_range=hard_per_task_load_range,
        soft_per_task_load_range=soft_per_task_load_range,
        hard_deadline_ratio_range=(0.70, 1.00),
        soft_max_active_jobs_range=(5, 8),
        seed=seed,
    )


def build_workload_scenario(name: str, parameters: dict[str, Any] | None = None) -> WorkloadScenario:
    """Create a placeholder workload scenario container for future experiments."""

    return WorkloadScenario(name=name, parameters=parameters or {})


def split_positive_integer(total: int, parts: int, rng: random.Random) -> list[int]:
    """Split a positive integer into positive integer parts."""

    if parts <= 0:
        raise ValueError("Parts must be positive.")
    if total < parts:
        raise ValueError("Total must be at least as large as the number of parts.")

    if parts == 1:
        return [total]

    cut_points = sorted(rng.sample(range(1, total), parts - 1))
    values: list[int] = []
    previous = 0
    for cut_point in cut_points + [total]:
        values.append(cut_point - previous)
        previous = cut_point
    return values


def generate_single_source_sink_dag(
    task_id: int,
    node_count: int,
    edge_probability: float,
    rng: random.Random,
) -> dict[int, Node]:
    """Generate a random single-source single-sink DAG with topological node ids."""

    if node_count < 2:
        raise ValueError("A single-source single-sink DAG requires at least two nodes.")

    nodes = {
        node_id: Node(
            task_id=task_id,
            node_id=node_id,
            node_type=NodeType.CPU,
            execution_time=1,
        )
        for node_id in range(node_count)
    }

    for source_id in range(node_count - 1):
        for target_id in range(source_id + 1, node_count):
            if rng.random() < edge_probability:
                _add_edge(nodes, source_id, target_id)

    for node_id in range(1, node_count):
        if not nodes[node_id].predecessors:
            predecessor_id = rng.randint(0, node_id - 1)
            _add_edge(nodes, predecessor_id, node_id)

    for node_id in range(node_count - 1):
        if not nodes[node_id].successors:
            successor_id = rng.randint(node_id + 1, node_count - 1)
            _add_edge(nodes, node_id, successor_id)

    task = Task(
        task_id=task_id,
        criticality=Criticality.HARD,
        period=1,
        deadline=1,
        priority=0,
        nodes=nodes,
    )
    task.validate_dag()
    return nodes


def fill_hard_task_node_attributes(
    task: Task,
    total_occupancy: int,
    fpga_node_ratio: float,
    reconfiguration_ratio_range: tuple[float, float],
    rng: random.Random,
) -> None:
    """Fill node types and timing attributes for one hard task."""

    node_ids = sorted(task.nodes)
    occupancy_parts = split_positive_integer(total_occupancy, len(node_ids), rng)

    for node_id, assigned_occupancy in zip(node_ids, occupancy_parts, strict=True):
        node = task.nodes[node_id]
        node_type = NodeType.FPGA if rng.random() < fpga_node_ratio else NodeType.CPU
        node.node_type = node_type

        if node_type is NodeType.CPU:
            node.execution_time = assigned_occupancy
            node.reconfiguration_time = 0
            node.bitstream = None
            continue

        beta = rng.uniform(*reconfiguration_ratio_range)
        if assigned_occupancy <= 1:
            execution_time = 1
        else:
            execution_time = round(assigned_occupancy / (1.0 + beta))
            execution_time = max(1, min(assigned_occupancy, execution_time))
        reconfiguration_time = assigned_occupancy - execution_time

        node.execution_time = execution_time
        node.reconfiguration_time = reconfiguration_time
        node.bitstream = f"bs_t{task.task_id}_n{node.node_id}_{rng.randint(0, 999999):06d}"


def fill_soft_task_node_attributes(
    task: Task,
    total_occupancy: int,
    fpga_node_ratio: float,
    reconfiguration_ratio_range: tuple[float, float],
    rng: random.Random,
) -> None:
    """Fill node types and timing attributes for one soft task."""

    node_ids = sorted(task.nodes)
    occupancy_parts = split_positive_integer(total_occupancy, len(node_ids), rng)

    for node_id, assigned_occupancy in zip(node_ids, occupancy_parts, strict=True):
        node = task.nodes[node_id]
        node_type = NodeType.FPGA if rng.random() < fpga_node_ratio else NodeType.CPU
        node.node_type = node_type
        node.mapped_resource = None

        if node_type is NodeType.CPU:
            node.execution_time = assigned_occupancy
            node.reconfiguration_time = 0
            node.bitstream = None
            continue

        beta = rng.uniform(*reconfiguration_ratio_range)
        if assigned_occupancy <= 1:
            execution_time = 1
        else:
            execution_time = round(assigned_occupancy / (1.0 + beta))
            execution_time = max(1, min(assigned_occupancy, execution_time))
        reconfiguration_time = assigned_occupancy - execution_time

        node.execution_time = execution_time
        node.reconfiguration_time = reconfiguration_time
        node.bitstream = f"bs_t{task.task_id}_n{node.node_id}_{rng.randint(0, 999999):06d}"


def map_hard_nodes_load_balanced(tasks: list[Task], platform: Platform) -> dict[int, float]:
    """Map hard nodes statically using a simple load-balancing heuristic."""

    cpu_ids = sorted(platform.cpu_ids())
    rp_ids = sorted(platform.rp_ids())
    loads: dict[int, float] = {resource_id: 0.0 for resource_id in cpu_ids + rp_ids}

    for task in sorted(tasks, key=lambda current_task: current_task.priority if current_task.priority is not None else 10**9):
        for node_id in task.topological_order():
            node = task.nodes[node_id]
            if node.is_cpu():
                if not cpu_ids:
                    raise ValueError("Platform does not provide CPU resources for CPU nodes.")
                selected_resource = min(cpu_ids, key=lambda resource_id: (loads[resource_id], resource_id))
            else:
                if not rp_ids:
                    raise ValueError("Platform does not provide RP resources for FPGA nodes.")
                selected_resource = min(rp_ids, key=lambda resource_id: (loads[resource_id], resource_id))

            node.mapped_resource = selected_resource
            loads[selected_resource] += node.occupancy_time() / task.period

    return loads


def _accumulate_mapped_resource_loads(tasks: list[Task], platform: Platform) -> dict[ResourceId, float]:
    """Accumulate per-resource load from tasks that are already fully mapped."""

    loads: dict[ResourceId, float] = {
        resource_id: 0.0 for resource_id in platform.cpu_ids() + platform.rp_ids()
    }
    for task in tasks:
        for node in task.nodes.values():
            if node.mapped_resource is None:
                raise ValueError(
                    f"Task {task.task_id} contains unmapped node {node.node_id}; "
                    "cannot accumulate mapped loads."
                )
            loads[node.mapped_resource] += node.occupancy_time() / task.period
    return loads


def map_soft_fpga_nodes_load_balanced(
    soft_tasks: list[Task],
    platform: Platform,
    existing_loads: dict[ResourceId, float],
    rng: random.Random,
) -> dict[ResourceId, float]:
    """Map only soft FPGA nodes to RPs while preserving hard loads."""

    rp_ids = sorted(platform.rp_ids())
    if not rp_ids:
        raise ValueError("Platform does not provide RP resources for soft FPGA nodes.")

    loads: dict[int, float] = {
        resource_id: float(existing_loads.get(resource_id, 0.0))
        for resource_id in platform.cpu_ids() + platform.rp_ids()
    }
    soft_fpga_nodes: list[tuple[Task, Node]] = []

    for task in soft_tasks:
        if not task.is_soft():
            raise ValueError("map_soft_fpga_nodes_load_balanced only accepts soft tasks.")
        for node in task.nodes.values():
            if node.is_cpu():
                node.mapped_resource = None
                continue
            soft_fpga_nodes.append((task, node))

    rng.shuffle(soft_fpga_nodes)
    for task, node in soft_fpga_nodes:
        selected_rp = min(
            rp_ids,
            key=lambda rp_id: (
                loads[rp_id],
                rp_id,
            ),
        )
        node.mapped_resource = selected_rp
        loads[selected_rp] += node.occupancy_time() / task.period

    return loads


def map_mixed_nodes_load_balanced(
    hard_tasks: list[Task],
    soft_tasks: list[Task],
    platform: Platform,
    rng: random.Random,
) -> dict[ResourceId, float]:
    """Map hard nodes if needed, then map only soft FPGA nodes on top of hard loads."""

    hard_nodes = [node for task in hard_tasks for node in task.nodes.values()]
    if any(node.mapped_resource is None for node in hard_nodes):
        loads = map_hard_nodes_load_balanced(tasks=hard_tasks, platform=platform)
    else:
        loads = _accumulate_mapped_resource_loads(tasks=hard_tasks, platform=platform)
    return map_soft_fpga_nodes_load_balanced(
        soft_tasks=soft_tasks,
        platform=platform,
        existing_loads=loads,
        rng=rng,
    )


def generate_random_hard_task_set(
    config: HardTaskSetConfig,
    platform: Platform,
    priority_generate: str | None = None,
) -> TaskSet:
    """Generate a reproducible hard task set in fixed-priority order.

    The generator first creates temporary task templates, then randomizes the
    hard-task priority relation, and finally renumbers tasks so that
    ``task_id == priority``. The returned ``TaskSet.tasks`` is sorted by
    increasing task id, which is also decreasing priority rank.
    """

    _validate_hard_task_set_config(config=config, platform=platform)
    if priority_generate not in {None, "EDF"}:
        raise ValueError("priority_generate must be None or 'EDF'.")
    rng = random.Random(config.seed)
    task_templates: list[tuple[Task, int]] = []

    for template_id in range(config.task_count):
        node_count = rng.randint(*config.node_count_range)
        period = rng.randint(*config.period_range)
        deadline_ratio = rng.uniform(*config.deadline_ratio_range)
        deadline = max(1, round(deadline_ratio * period))
        load_ratio = rng.uniform(*config.node_load_ratio_range)
        total_occupancy = max(node_count, round(load_ratio * deadline))

        task_template = Task(
            task_id=template_id,
            criticality=Criticality.HARD,
            period=period,
            deadline=deadline,
            phase=rng.randint(0, deadline),
            priority=None,
            max_active_jobs=None,
            nodes=generate_single_source_sink_dag(
                task_id=template_id,
                node_count=node_count,
                edge_probability=config.edge_probability,
                rng=rng,
            ),
        )
        task_template.validate_dag()
        task_templates.append((task_template, total_occupancy))

    if priority_generate == "EDF":
        task_templates.sort(key=lambda item: (item[0].deadline if item[0].deadline is not None else float("inf")))
    else:
        rng.shuffle(task_templates)

    tasks: list[Task] = []
    for rank, (task, total_occupancy) in enumerate(task_templates):
        task.task_id = rank
        task.priority = rank
        if config.phase_values is not None:
            phase = config.phase_values[rank]
            if phase > task.deadline:
                raise ValueError(
                    f"phase_values[{rank}] must satisfy 0 <= phase <= deadline; "
                    f"got phase={phase}, deadline={task.deadline}."
                )
            task.phase = phase
        for node in task.nodes.values():
            node.task_id = rank

        fill_hard_task_node_attributes(
            task=task,
            total_occupancy=total_occupancy,
            fpga_node_ratio=config.fpga_node_ratio,
            reconfiguration_ratio_range=config.reconfiguration_ratio_range,
            rng=rng,
        )
        task.validate_dag()
        tasks.append(task)

    map_hard_nodes_load_balanced(tasks=tasks, platform=platform)

    for task in tasks:
        task.build_static_analysis()

    tasks.sort(key=lambda task: task.task_id)
    return TaskSet(tasks=tasks)


def generate_random_soft_task_set(
    config: SoftTaskSetConfig,
    hard_task_count: int = 0,
) -> TaskSet:
    """Generate a reproducible soft-only task set without static resource mapping."""

    _validate_soft_task_set_config(config=config)
    if hard_task_count < 0:
        raise ValueError("hard_task_count must be non-negative.")

    rng = random.Random(config.seed)
    tasks: list[Task] = []

    for soft_index in range(config.task_count):
        task_id = hard_task_count + soft_index
        node_count = rng.randint(*config.node_count_range)
        period = rng.randint(*config.period_range)
        load_ratio = rng.uniform(*config.node_load_ratio_range)
        total_occupancy = max(node_count, round(load_ratio * period))
        phase = (
            config.phase_values[soft_index]
            if config.phase_values is not None
            else rng.randint(0, period - 1)
        )
        if phase >= period:
            raise ValueError(
                f"phase_values[{soft_index}] must satisfy 0 <= phase < period; "
                f"got phase={phase}, period={period}."
            )
        max_active_jobs = rng.randint(*config.max_active_jobs_range)

        task = Task(
            task_id=task_id,
            criticality=Criticality.SOFT,
            period=period,
            deadline=None,
            phase=phase,
            priority=None,
            max_active_jobs=max_active_jobs,
            nodes=generate_single_source_sink_dag(
                task_id=task_id,
                node_count=node_count,
                edge_probability=config.edge_probability,
                rng=rng,
            ),
        )
        fill_soft_task_node_attributes(
            task=task,
            total_occupancy=total_occupancy,
            fpga_node_ratio=config.fpga_node_ratio,
            reconfiguration_ratio_range=config.reconfiguration_ratio_range,
            rng=rng,
        )
        task.validate_dag()
        tasks.append(task)

    tasks.sort(key=lambda task: task.task_id)
    return TaskSet(tasks=tasks)


def generate_random_mixed_task_set(
    hard_config: HardTaskSetConfig,
    soft_config: SoftTaskSetConfig,
    platform: Platform,
    hard_priority_generate: str | None = None,
) -> TaskSet:
    """Generate one mixed hard/soft task set with hard-first mapping semantics."""

    hard_task_set = generate_random_hard_task_set(
        config=hard_config,
        platform=platform,
        priority_generate=hard_priority_generate,
    )
    soft_task_set = generate_random_soft_task_set(
        config=soft_config,
        hard_task_count=len(hard_task_set.tasks),
    )
    mapping_rng = random.Random(soft_config.seed)
    map_mixed_nodes_load_balanced(
        hard_tasks=hard_task_set.hard_tasks(),
        soft_tasks=soft_task_set.soft_tasks(),
        platform=platform,
        rng=mapping_rng,
    )
    return TaskSet(
        tasks=sorted(
            [*hard_task_set.tasks, *soft_task_set.tasks],
            key=lambda task: task.task_id,
        )
    )


def generate_experiment_mixed_task_set(
    config: ExperimentWorkloadConfig,
    platform: Platform,
    *,
    hard_priority_generate: str | None = None,
) -> ExperimentWorkload:
    """Generate one timing-first mixed task set for formal paper experiments."""

    _validate_experiment_workload_config(config=config, platform=platform)
    if hard_priority_generate not in {None, "EDF"}:
        raise ExperimentWorkloadGenerationError("hard_priority_generate must be None or 'EDF'.")

    rng = random.Random(config.seed)
    hard_task_count = rng.randint(*config.hard_task_count_range)
    soft_task_count = rng.randint(*config.soft_task_count_range)

    hard_templates = [
        _generate_experiment_task_template(
            rng=rng,
            template_task_id=template_id,
            criticality=Criticality.HARD,
            config=config,
        )
        for template_id in range(hard_task_count)
    ]
    if hard_priority_generate == "EDF":
        pass
    else:
        rng.shuffle(hard_templates)

    hard_target_loads: dict[int, float] = {}
    soft_target_loads: dict[int, float] = {}
    baseline_node_times: dict[tuple[int, int], int] = {}
    hard_tasks = [
        _materialize_hard_experiment_task(
            template=template,
            final_task_id=task_id,
            hard_target_loads=hard_target_loads,
            baseline_node_times=baseline_node_times,
        )
        for task_id, template in enumerate(hard_templates)
    ]
    soft_tasks = [
        _materialize_experiment_task(
            final_task_id=hard_task_count + soft_index,
            criticality=Criticality.SOFT,
            priority=None,
            template=soft_template,
            target_loads=soft_target_loads,
            baseline_node_times=baseline_node_times,
        )
        for soft_index, soft_template in enumerate(
            [
                _generate_experiment_task_template(
                    rng=rng,
                    template_task_id=hard_task_count + soft_index,
                    criticality=Criticality.SOFT,
                    config=config,
                )
                for soft_index in range(soft_task_count)
            ]
        )
    ]

    _map_experiment_nodes_by_absolute_work(
        hard_tasks=hard_tasks,
        soft_tasks=soft_tasks,
        platform=platform,
        rng=rng,
    )
    hard_breakdowns = _assign_experiment_task_periods_from_bottleneck(
        tasks=hard_tasks,
        target_loads=hard_target_loads,
        platform=platform,
    )
    soft_breakdowns = _assign_experiment_task_periods_from_bottleneck(
        tasks=soft_tasks,
        target_loads=soft_target_loads,
        platform=platform,
    )

    _run_period_aware_experiment_mapping(
        hard_tasks=hard_tasks,
        soft_tasks=soft_tasks,
        platform=platform,
        rng=rng,
    )
    hard_breakdowns = _assign_experiment_task_periods_from_bottleneck(
        tasks=hard_tasks,
        target_loads=hard_target_loads,
        platform=platform,
    )
    soft_breakdowns = _assign_experiment_task_periods_from_bottleneck(
        tasks=soft_tasks,
        target_loads=soft_target_loads,
        platform=platform,
    )

    if hard_priority_generate == "EDF":
        _assign_hard_deadlines_from_breakdowns(
            tasks=hard_tasks,
            breakdowns=hard_breakdowns,
            config=config,
            rng=rng,
        )
        hard_tasks.sort(key=lambda task: (task.deadline if task.deadline is not None else float("inf"), task.task_id))
        _renumber_hard_experiment_tasks(
            tasks=hard_tasks,
            hard_target_loads=hard_target_loads,
            baseline_node_times=baseline_node_times,
        )
        _run_period_aware_experiment_mapping(
            hard_tasks=hard_tasks,
            soft_tasks=soft_tasks,
            platform=platform,
            rng=rng,
        )
        hard_breakdowns = _assign_experiment_task_periods_from_bottleneck(
            tasks=hard_tasks,
            target_loads=hard_target_loads,
            platform=platform,
        )
        soft_breakdowns = _assign_experiment_task_periods_from_bottleneck(
            tasks=soft_tasks,
            target_loads=soft_target_loads,
            platform=platform,
        )

    _assign_hard_deadlines_from_breakdowns(
        tasks=hard_tasks,
        breakdowns=hard_breakdowns,
        config=config,
        rng=rng,
    )
    _assign_task_phases(tasks=[*hard_tasks, *soft_tasks], rng=rng)

    for task in hard_tasks:
        task.build_static_analysis()

    return ExperimentWorkload(
        task_set=TaskSet(tasks=[*hard_tasks, *soft_tasks]),
        metadata=_build_experiment_workload_metadata(
            config=config,
            hard_tasks=hard_tasks,
            soft_tasks=soft_tasks,
            platform=platform,
            hard_target_loads=hard_target_loads,
            soft_target_loads=soft_target_loads,
            baseline_node_times=baseline_node_times,
            hard_breakdowns=hard_breakdowns,
            soft_breakdowns=soft_breakdowns,
        ),
    )


def visualize_task_set(
    task_set: TaskSet,
    output_dir: str | PathlibPath | None = None,
    show: bool = False,
) -> None:
    """Visualize each task in a task set using :meth:`TaskSet.visualize`."""

    task_set.visualize(output_dir=output_dir, show=show)


def _validate_hard_task_set_config(config: HardTaskSetConfig, platform: Platform) -> None:
    """Validate hard-task-set generation inputs."""

    if config.task_count <= 0:
        raise ValueError("task_count must be positive.")
    if config.phase_values is not None:
        if len(config.phase_values) != config.task_count:
            raise ValueError("phase_values length must equal task_count.")
        if any(phase < 0 for phase in config.phase_values):
            raise ValueError("phase_values entries must be non-negative.")
    if config.node_count_range[0] < 2:
        raise ValueError("node_count_range lower bound must be at least 2.")
    if config.node_count_range[0] > config.node_count_range[1]:
        raise ValueError("node_count_range must be ordered.")
    if config.period_range[0] <= 0:
        raise ValueError("period_range lower bound must be positive.")
    if config.period_range[0] > config.period_range[1]:
        raise ValueError("period_range must be ordered.")
    if config.deadline_ratio_range[0] <= 0:
        raise ValueError("deadline_ratio_range lower bound must be positive.")
    if config.deadline_ratio_range[0] > config.deadline_ratio_range[1]:
        raise ValueError("deadline_ratio_range must be ordered.")
    if config.node_load_ratio_range[0] <= 0:
        raise ValueError("node_load_ratio_range lower bound must be positive.")
    if config.node_load_ratio_range[0] > config.node_load_ratio_range[1]:
        raise ValueError("node_load_ratio_range must be ordered.")
    if not 0.0 <= config.fpga_node_ratio <= 1.0:
        raise ValueError("fpga_node_ratio must lie in [0, 1].")
    if config.reconfiguration_ratio_range[0] < 0:
        raise ValueError("reconfiguration_ratio_range lower bound must be non-negative.")
    if config.reconfiguration_ratio_range[0] > config.reconfiguration_ratio_range[1]:
        raise ValueError("reconfiguration_ratio_range must be ordered.")
    if not 0.0 <= config.edge_probability <= 1.0:
        raise ValueError("edge_probability must lie in [0, 1].")
    if not platform.cpu_ids():
        raise ValueError("Platform must provide at least one CPU for hard-task generation.")
    if not platform.rp_ids():
        raise ValueError("Platform must provide at least one RP for hard-task generation.")


def _validate_soft_task_set_config(config: SoftTaskSetConfig) -> None:
    """Validate soft-task-set generation inputs."""

    if config.task_count <= 0:
        raise ValueError("task_count must be positive.")
    if config.phase_values is not None:
        if len(config.phase_values) != config.task_count:
            raise ValueError("phase_values length must equal task_count.")
        if any(phase < 0 for phase in config.phase_values):
            raise ValueError("phase_values entries must be non-negative.")
    if config.node_count_range[0] < 2:
        raise ValueError("node_count_range lower bound must be at least 2.")
    if config.node_count_range[0] > config.node_count_range[1]:
        raise ValueError("node_count_range must be ordered.")
    if config.period_range[0] <= 0:
        raise ValueError("period_range lower bound must be positive.")
    if config.period_range[0] > config.period_range[1]:
        raise ValueError("period_range must be ordered.")
    if config.node_load_ratio_range[0] <= 0:
        raise ValueError("node_load_ratio_range lower bound must be positive.")
    if config.node_load_ratio_range[0] > config.node_load_ratio_range[1]:
        raise ValueError("node_load_ratio_range must be ordered.")
    if not 0.0 <= config.fpga_node_ratio <= 1.0:
        raise ValueError("fpga_node_ratio must lie in [0, 1].")
    if config.reconfiguration_ratio_range[0] < 0:
        raise ValueError("reconfiguration_ratio_range lower bound must be non-negative.")
    if config.reconfiguration_ratio_range[0] > config.reconfiguration_ratio_range[1]:
        raise ValueError("reconfiguration_ratio_range must be ordered.")
    if not 0.0 <= config.edge_probability <= 1.0:
        raise ValueError("edge_probability must lie in [0, 1].")
    if config.max_active_jobs_range[0] < 1:
        raise ValueError("max_active_jobs_range lower bound must be at least 1.")
    if config.max_active_jobs_range[0] > config.max_active_jobs_range[1]:
        raise ValueError("max_active_jobs_range must be ordered.")


def _validate_experiment_workload_config(
    config: ExperimentWorkloadConfig,
    platform: Platform,
) -> None:
    """Validate one timing-first experiment workload configuration."""

    if config.time_unit_ms != 1:
        raise ExperimentWorkloadGenerationError("Experiment workloads require time_unit_ms == 1.")
    if len(platform.cpu_ids()) != 4 or len(platform.rp_ids()) != 2 or not platform.rec.is_rec():
        raise ExperimentWorkloadGenerationError(
            "Experiment platform must contain exactly 4 CPUs, 2 RPs, and 1 Rec."
        )

    _require_ordered_range(config.hard_task_count_range, "hard_task_count_range")
    _require_ordered_range(config.soft_task_count_range, "soft_task_count_range")
    _require_ordered_range(config.node_count_range, "node_count_range")
    _require_ordered_range(config.edge_probability_range, "edge_probability_range")
    _require_ordered_range(config.fpga_node_ratio_range, "fpga_node_ratio_range")
    _require_ordered_range(config.fpga_execution_ratio_range, "fpga_execution_ratio_range")
    _require_ordered_range(config.hard_per_task_load_range, "hard_per_task_load_range")
    _require_ordered_range(config.soft_per_task_load_range, "soft_per_task_load_range")
    _require_ordered_range(config.hard_deadline_ratio_range, "hard_deadline_ratio_range")
    _require_ordered_range(config.soft_max_active_jobs_range, "soft_max_active_jobs_range")

    if config.hard_task_count_range[0] <= 0 or config.soft_task_count_range[0] <= 0:
        raise ExperimentWorkloadGenerationError("Task-count ranges must be positive.")
    if config.node_count_range[0] < 2:
        raise ExperimentWorkloadGenerationError("node_count_range lower bound must be at least 2.")

    _require_probability_range(config.edge_probability_range, "edge_probability_range")
    _require_probability_range(config.fpga_node_ratio_range, "fpga_node_ratio_range")
    _require_probability_range(config.fpga_execution_ratio_range, "fpga_execution_ratio_range")

    if config.baseline_time_mean_ms <= 0.0 or config.baseline_time_std_ms <= 0.0:
        raise ExperimentWorkloadGenerationError("Baseline-time mean/std must be positive.")
    if config.reconfiguration_time_mean_ms <= 0.0 or config.reconfiguration_time_std_ms <= 0.0:
        raise ExperimentWorkloadGenerationError("Reconfiguration-time mean/std must be positive.")
    if config.baseline_time_min_ms <= 0 or config.baseline_time_max_ms <= 0:
        raise ExperimentWorkloadGenerationError("Baseline-time bounds must be positive.")
    if config.reconfiguration_time_min_ms <= 0 or config.reconfiguration_time_max_ms <= 0:
        raise ExperimentWorkloadGenerationError("Reconfiguration-time bounds must be positive.")
    if config.baseline_time_min_ms > config.baseline_time_max_ms:
        raise ExperimentWorkloadGenerationError("Baseline-time bounds must be ordered.")
    if config.reconfiguration_time_min_ms > config.reconfiguration_time_max_ms:
        raise ExperimentWorkloadGenerationError("Reconfiguration-time bounds must be ordered.")

    if config.hard_per_task_load_range[0] <= 0.0 or config.soft_per_task_load_range[0] <= 0.0:
        raise ExperimentWorkloadGenerationError("Per-task load lower bounds must be positive.")
    if config.soft_per_task_load_range[1] > 1.0:
        raise ExperimentWorkloadGenerationError("soft_per_task_load_range upper bound must not exceed 1.0.")
    if config.hard_deadline_ratio_range[0] <= 0.0 or config.hard_deadline_ratio_range[1] > 1.0:
        raise ExperimentWorkloadGenerationError("hard_deadline_ratio_range must lie in (0, 1].")
    if config.soft_max_active_jobs_range[0] < 1:
        raise ExperimentWorkloadGenerationError("soft_max_active_jobs_range lower bound must be at least 1.")


def _require_ordered_range(
    range_value: tuple[int, int] | tuple[float, float],
    name: str,
) -> None:
    if range_value[0] > range_value[1]:
        raise ExperimentWorkloadGenerationError(f"{name} must be ordered.")


def _require_probability_range(range_value: tuple[float, float], name: str) -> None:
    if range_value[0] < 0.0 or range_value[1] > 1.0:
        raise ExperimentWorkloadGenerationError(f"{name} must lie in [0, 1].")


def _sample_truncated_normal_int(
    rng: random.Random,
    *,
    mean: float,
    std: float,
    minimum: int,
    maximum: int,
    max_attempts: int = 128,
) -> int:
    """Sample one integer from a truncated normal with deterministic clamp fallback."""

    if std <= 0.0:
        raise ExperimentWorkloadGenerationError("Truncated-normal std must be positive.")
    if minimum > maximum:
        raise ExperimentWorkloadGenerationError("Truncated-normal bounds must be ordered.")
    if minimum <= 0:
        raise ExperimentWorkloadGenerationError("Truncated-normal minimum must be positive.")

    for _ in range(max_attempts):
        sampled_value = int(round(rng.gauss(mean, std)))
        if minimum <= sampled_value <= maximum:
            return sampled_value
    return max(minimum, min(maximum, int(round(mean))))


def _generate_experiment_task_template(
    *,
    rng: random.Random,
    template_task_id: int,
    criticality: Criticality,
    config: ExperimentWorkloadConfig,
) -> dict[str, Any]:
    """Generate one pre-priority experiment task template."""

    node_count = rng.randint(*config.node_count_range)
    edge_probability = rng.uniform(*config.edge_probability_range)
    nodes = generate_single_source_sink_dag(
        task_id=template_task_id,
        node_count=node_count,
        edge_probability=edge_probability,
        rng=rng,
    )
    fpga_node_ids = _select_fpga_node_ids(
        rng=rng,
        node_ids=sorted(nodes),
        fpga_ratio=rng.uniform(*config.fpga_node_ratio_range),
    )
    baseline_node_times: dict[int, int] = {}

    for node_id, node in nodes.items():
        baseline_time = _sample_truncated_normal_int(
            rng,
            mean=config.baseline_time_mean_ms,
            std=config.baseline_time_std_ms,
            minimum=config.baseline_time_min_ms,
            maximum=config.baseline_time_max_ms,
        )
        baseline_node_times[node_id] = baseline_time

        if node_id in fpga_node_ids:
            node.node_type = NodeType.FPGA
            node.execution_time = _sample_fpga_execution_time(
                rng=rng,
                baseline_time=baseline_time,
                ratio_range=config.fpga_execution_ratio_range,
            )
            node.reconfiguration_time = _sample_truncated_normal_int(
                rng,
                mean=config.reconfiguration_time_mean_ms,
                std=config.reconfiguration_time_std_ms,
                minimum=config.reconfiguration_time_min_ms,
                maximum=config.reconfiguration_time_max_ms,
            )
        else:
            node.node_type = NodeType.CPU
            node.execution_time = max(1, baseline_time)
            node.reconfiguration_time = 0
            node.bitstream = None

    per_task_load_range = (
        config.hard_per_task_load_range
        if criticality is Criticality.HARD
        else config.soft_per_task_load_range
    )
    target_load = rng.uniform(*per_task_load_range)
    max_active_jobs = (
        None
        if criticality is Criticality.HARD
        else rng.randint(*config.soft_max_active_jobs_range)
    )

    return {
        "template_task_id": template_task_id,
        "criticality": criticality,
        "nodes": nodes,
        "max_active_jobs": max_active_jobs,
        "target_load": target_load,
        "baseline_node_times": baseline_node_times,
    }


def _materialize_hard_experiment_task(
    *,
    template: dict[str, Any],
    final_task_id: int,
    hard_target_loads: dict[int, float],
    baseline_node_times: dict[tuple[int, int], int],
) -> Task:
    """Renumber one hard template after priority assignment."""

    task = Task(
        task_id=final_task_id,
        criticality=Criticality.HARD,
        period=1,
        deadline=1,
        phase=0,
        priority=final_task_id,
        max_active_jobs=None,
        nodes=template["nodes"],
    )
    template_baseline_node_times: dict[int, int] = template["baseline_node_times"]
    hard_target_loads[final_task_id] = float(template["target_load"])
    for node in task.nodes.values():
        node.task_id = final_task_id
        if node.is_cpu():
            node.bitstream = None
            node.mapped_resource = None
        else:
            node.bitstream = _make_unique_bitstream_id(
                task_id=final_task_id,
                node_id=node.node_id,
                baseline_time=template_baseline_node_times[node.node_id],
                execution_time=node.execution_time,
                reconfiguration_time=node.reconfiguration_time,
            )
            node.mapped_resource = None
        baseline_node_times[(final_task_id, node.node_id)] = template_baseline_node_times[node.node_id]
    task.validate_dag()
    return task


def _materialize_experiment_task(
    *,
    final_task_id: int,
    criticality: Criticality,
    priority: int | None,
    template: dict[str, Any],
    target_loads: dict[int, float],
    baseline_node_times: dict[tuple[int, int], int],
) -> Task:
    """Create one final-id experiment task directly."""

    task = Task(
        task_id=final_task_id,
        criticality=criticality,
        period=1,
        deadline=1 if criticality is Criticality.HARD else None,
        phase=0,
        priority=priority,
        max_active_jobs=template["max_active_jobs"],
        nodes=template["nodes"],
    )
    template_baseline_node_times: dict[int, int] = template["baseline_node_times"]
    target_loads[final_task_id] = float(template["target_load"])
    for node in task.nodes.values():
        node.task_id = final_task_id
        if node.is_cpu():
            node.bitstream = None
            node.mapped_resource = None
        else:
            node.bitstream = _make_unique_bitstream_id(
                task_id=final_task_id,
                node_id=node.node_id,
                baseline_time=template_baseline_node_times[node.node_id],
                execution_time=node.execution_time,
                reconfiguration_time=node.reconfiguration_time,
            )
            node.mapped_resource = None
        baseline_node_times[(final_task_id, node.node_id)] = template_baseline_node_times[node.node_id]
    task.validate_dag()
    return task


def _select_fpga_node_ids(
    *,
    rng: random.Random,
    node_ids: list[int],
    fpga_ratio: float,
) -> set[int]:
    """Select FPGA nodes while ensuring at least one CPU and one FPGA node."""

    node_count = len(node_ids)
    if node_count < 2:
        raise ExperimentWorkloadGenerationError("Experiment tasks require at least two nodes.")
    fpga_count = round(fpga_ratio * node_count)
    fpga_count = max(1, min(node_count - 1, fpga_count))
    shuffled_ids = list(node_ids)
    rng.shuffle(shuffled_ids)
    return set(shuffled_ids[:fpga_count])


def _map_experiment_nodes_by_absolute_work(
    *,
    hard_tasks: list[Task],
    soft_tasks: list[Task],
    platform: Platform,
    rng: random.Random,
) -> None:
    """Map experiment tasks using absolute work before periods are known."""

    del rng
    cpu_ids = sorted(platform.cpu_ids())
    rp_ids = sorted(platform.rp_ids())
    cpu_workloads = {cpu_id: 0 for cpu_id in cpu_ids}
    rp_workloads = {rp_id: 0 for rp_id in rp_ids}

    for task in sorted(hard_tasks, key=lambda current_task: current_task.priority if current_task.priority is not None else current_task.task_id):
        for node_id in task.topological_order():
            node = task.nodes[node_id]
            if node.is_cpu():
                selected_cpu = min(cpu_ids, key=lambda resource_id: (cpu_workloads[resource_id], resource_id))
                node.mapped_resource = selected_cpu
                cpu_workloads[selected_cpu] += node.execution_time
            else:
                selected_rp = min(rp_ids, key=lambda resource_id: (rp_workloads[resource_id], resource_id))
                node.mapped_resource = selected_rp
                rp_workloads[selected_rp] += node.occupancy_time()

    for task in sorted(soft_tasks, key=lambda current_task: current_task.task_id):
        for node_id in task.topological_order():
            node = task.nodes[node_id]
            if node.is_cpu():
                node.mapped_resource = None
                continue
            selected_rp = min(rp_ids, key=lambda resource_id: (rp_workloads[resource_id], resource_id))
            node.mapped_resource = selected_rp
            rp_workloads[selected_rp] += node.occupancy_time()


def _compute_experiment_task_workload(
    task: Task,
    platform: Platform,
) -> _TaskWorkloadBreakdown:
    """Compute bottleneck work for one mapped experiment task."""

    cpu_count = len(platform.cpu_ids())
    if cpu_count <= 0:
        raise ExperimentWorkloadGenerationError("Experiment platform must provide at least one CPU.")

    cpu_work = 0
    rp_work = {rp_id: 0 for rp_id in sorted(platform.rp_ids())}
    rec_work = 0
    total_work = 0

    for node in task.nodes.values():
        total_work += node.occupancy_time()
        if node.is_cpu():
            cpu_work += node.execution_time
            if task.is_hard() and node.mapped_resource is None:
                raise ExperimentWorkloadGenerationError(
                    f"Hard CPU node {task.task_id}:{node.node_id} is missing mapped_resource."
                )
            continue

        if node.mapped_resource is None:
            raise ExperimentWorkloadGenerationError(
                f"FPGA node {task.task_id}:{node.node_id} is missing mapped_resource."
            )
        rp_work[node.mapped_resource] = rp_work.get(node.mapped_resource, 0) + node.occupancy_time()
        rec_work += node.reconfiguration_time

    critical_path = ceil(max(task.path_length(path) for path in task.enumerate_source_to_sink_paths()))
    normalized_cpu_work = cpu_work / cpu_count
    maximum_rp_work = max(rp_work.values(), default=0)
    bottleneck_work = max(
        float(critical_path),
        float(normalized_cpu_work),
        float(maximum_rp_work),
        float(rec_work),
    )
    if bottleneck_work <= 0.0:
        raise ExperimentWorkloadGenerationError(f"Task {task.task_id} has non-positive bottleneck work.")

    return _TaskWorkloadBreakdown(
        total_work=total_work,
        critical_path=critical_path,
        cpu_work=cpu_work,
        normalized_cpu_work=normalized_cpu_work,
        rp_work=rp_work,
        maximum_rp_work=maximum_rp_work,
        rec_work=rec_work,
        bottleneck_work=bottleneck_work,
    )


def _assign_experiment_task_periods_from_bottleneck(
    *,
    tasks: list[Task],
    target_loads: dict[int, float],
    platform: Platform,
) -> dict[int, _TaskWorkloadBreakdown]:
    """Assign task periods from bottleneck work and return the breakdowns."""

    breakdowns: dict[int, _TaskWorkloadBreakdown] = {}
    for task in tasks:
        breakdown = _compute_experiment_task_workload(task, platform)
        breakdowns[task.task_id] = breakdown
        task.period = max(1, ceil(breakdown.bottleneck_work / target_loads[task.task_id]))
    return breakdowns


def _run_period_aware_experiment_mapping(
    *,
    hard_tasks: list[Task],
    soft_tasks: list[Task],
    platform: Platform,
    rng: random.Random,
) -> None:
    """Run one final period-aware remapping pass for experiment workloads."""

    map_hard_nodes_load_balanced(tasks=hard_tasks, platform=platform)
    hard_loads = _accumulate_mapped_resource_loads(tasks=hard_tasks, platform=platform)
    map_soft_fpga_nodes_load_balanced(
        soft_tasks=soft_tasks,
        platform=platform,
        existing_loads=hard_loads,
        rng=rng,
    )


def _assign_hard_deadlines_from_breakdowns(
    *,
    tasks: list[Task],
    breakdowns: dict[int, _TaskWorkloadBreakdown],
    config: ExperimentWorkloadConfig,
    rng: random.Random,
) -> None:
    """Assign hard-task deadlines after periods are finalized."""

    for task in tasks:
        breakdown = breakdowns[task.task_id]
        if breakdown.critical_path > task.period:
            raise ExperimentWorkloadGenerationError(
                f"Hard task {task.task_id} is individually infeasible after period assignment: "
                f"critical_path={breakdown.critical_path} > period={task.period}."
            )
        deadline_ratio = rng.uniform(*config.hard_deadline_ratio_range)
        task.deadline = max(breakdown.critical_path, floor(deadline_ratio * task.period))
        task.deadline = min(task.deadline, task.period)


def _assign_task_phases(*, tasks: list[Task], rng: random.Random) -> None:
    """Assign phases only after periods are finalized."""

    for task in tasks:
        task.phase = rng.randint(0, task.period - 1)


def _renumber_hard_experiment_tasks(
    *,
    tasks: list[Task],
    hard_target_loads: dict[int, float],
    baseline_node_times: dict[tuple[int, int], int],
) -> None:
    """Renumber hard tasks after EDF ordering and rewrite task-id-dependent metadata."""

    old_target_loads = dict(hard_target_loads)
    old_baseline_node_times = dict(baseline_node_times)
    new_target_loads: dict[int, float] = {}
    new_baseline_node_times = {
        key: value
        for key, value in old_baseline_node_times.items()
        if key[0] not in {task.task_id for task in tasks}
    }

    for new_task_id, task in enumerate(tasks):
        old_task_id = task.task_id
        task.task_id = new_task_id
        task.priority = new_task_id
        new_target_loads[new_task_id] = old_target_loads[old_task_id]
        for node in task.nodes.values():
            node.task_id = new_task_id
            if node.is_fpga():
                baseline_time = old_baseline_node_times[(old_task_id, node.node_id)]
                node.bitstream = _make_unique_bitstream_id(
                    task_id=new_task_id,
                    node_id=node.node_id,
                    baseline_time=baseline_time,
                    execution_time=node.execution_time,
                    reconfiguration_time=node.reconfiguration_time,
                )
            new_baseline_node_times[(new_task_id, node.node_id)] = old_baseline_node_times[(old_task_id, node.node_id)]

    hard_target_loads.clear()
    hard_target_loads.update(new_target_loads)
    baseline_node_times.clear()
    baseline_node_times.update(new_baseline_node_times)


def _sample_fpga_execution_time(
    *,
    rng: random.Random,
    baseline_time: int,
    ratio_range: tuple[float, float],
) -> int:
    lower_bound = max(1, ceil(ratio_range[0] * baseline_time))
    upper_bound = max(1, floor(ratio_range[1] * baseline_time))
    if lower_bound > upper_bound:
        raise ExperimentWorkloadGenerationError(
            f"Invalid FPGA execution range for baseline_time={baseline_time}: "
            f"[{lower_bound}, {upper_bound}]"
        )
    return rng.randint(lower_bound, upper_bound)


def _make_unique_bitstream_id(
    *,
    task_id: int,
    node_id: int,
    baseline_time: int,
    execution_time: int,
    reconfiguration_time: int,
) -> str:
    """Build a stable per-task-node FPGA bitstream identifier."""

    return (
        f"bs_t{task_id}_n{node_id}_"
        f"{baseline_time:04d}_{execution_time:04d}_{reconfiguration_time:04d}"
    )


def _build_experiment_workload_metadata(
    *,
    config: ExperimentWorkloadConfig,
    hard_tasks: list[Task],
    soft_tasks: list[Task],
    platform: Platform,
    hard_target_loads: dict[int, float],
    soft_target_loads: dict[int, float],
    baseline_node_times: dict[tuple[int, int], int],
    hard_breakdowns: dict[int, _TaskWorkloadBreakdown],
    soft_breakdowns: dict[int, _TaskWorkloadBreakdown],
) -> ExperimentWorkloadMetadata:
    """Compute metadata for one generated experiment workload."""
    hard_actual_loads = {
        task.task_id: hard_breakdowns[task.task_id].bottleneck_work / task.period
        for task in hard_tasks
    }
    soft_actual_loads = {
        task.task_id: soft_breakdowns[task.task_id].bottleneck_work / task.period
        for task in soft_tasks
    }
    hard_aggregate_work_ratios = {
        task.task_id: hard_breakdowns[task.task_id].total_work / task.period
        for task in hard_tasks
    }
    soft_aggregate_work_ratios = {
        task.task_id: soft_breakdowns[task.task_id].total_work / task.period
        for task in soft_tasks
    }
    cpu_resource_loads = {cpu_id: 0.0 for cpu_id in sorted(platform.cpu_ids())}
    rp_resource_loads = {rp_id: 0.0 for rp_id in sorted(platform.rp_ids())}
    rec_resource_load = 0.0
    soft_cpu_offered_load = 0.0

    for task in [*hard_tasks, *soft_tasks]:
        for node in task.nodes.values():
            if node.is_cpu():
                if node.mapped_resource is not None:
                    cpu_resource_loads[node.mapped_resource] += node.execution_time / task.period
                elif task.is_soft():
                    soft_cpu_offered_load += node.execution_time / task.period
            else:
                if node.mapped_resource is None:
                    raise ExperimentWorkloadGenerationError(
                        f"FPGA node {task.task_id}:{node.node_id} is missing mapped_resource."
                    )
                rp_resource_loads[node.mapped_resource] += node.occupancy_time() / task.period
                rec_resource_load += node.reconfiguration_time / task.period

    return ExperimentWorkloadMetadata(
        seed=config.seed,
        sampled_hard_task_count=len(hard_tasks),
        sampled_soft_task_count=len(soft_tasks),
        hard_per_task_loads=hard_target_loads,
        soft_per_task_loads=soft_target_loads,
        hard_bottleneck_work={task_id: breakdown.bottleneck_work for task_id, breakdown in hard_breakdowns.items()},
        soft_bottleneck_work={task_id: breakdown.bottleneck_work for task_id, breakdown in soft_breakdowns.items()},
        hard_total_work={task_id: breakdown.total_work for task_id, breakdown in hard_breakdowns.items()},
        soft_total_work={task_id: breakdown.total_work for task_id, breakdown in soft_breakdowns.items()},
        hard_critical_paths={task_id: breakdown.critical_path for task_id, breakdown in hard_breakdowns.items()},
        soft_critical_paths={task_id: breakdown.critical_path for task_id, breakdown in soft_breakdowns.items()},
        hard_actual_task_loads=hard_actual_loads,
        soft_actual_task_loads=soft_actual_loads,
        hard_actual_set_load=sum(hard_actual_loads.values()),
        soft_actual_set_load=sum(soft_actual_loads.values()),
        hard_aggregate_work_ratios=hard_aggregate_work_ratios,
        soft_aggregate_work_ratios=soft_aggregate_work_ratios,
        cpu_resource_loads=cpu_resource_loads,
        rp_resource_loads=rp_resource_loads,
        rec_resource_load=rec_resource_load,
        baseline_node_times=dict(baseline_node_times),
        soft_cpu_offered_load=soft_cpu_offered_load,
    )


def _add_edge(nodes: dict[int, Node], source_id: int, target_id: int) -> None:
    """Add one directed edge between two nodes."""

    nodes[source_id].successors.add(target_id)
    nodes[target_id].predecessors.add(source_id)
