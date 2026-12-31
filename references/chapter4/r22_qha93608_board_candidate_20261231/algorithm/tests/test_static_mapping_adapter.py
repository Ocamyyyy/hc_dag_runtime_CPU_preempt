"""Regression tests for the production static-mapping/RTA adapter."""

from __future__ import annotations

from copy import deepcopy

import pytest

from src.model import Criticality, Node, NodeType, Task
from src.platform import Platform, Resource, ResourceType
from src.static_mapping_adapter import (
    ExecutionParameters,
    NodeExecutionCapabilities,
    StaticMappingValidationError,
    analyze_static_mapping,
)


def _platform() -> Platform:
    return Platform(
        cpus={
            0: Resource(resource_id=0, resource_type=ResourceType.CPU),
            1: Resource(resource_id=1, resource_type=ResourceType.CPU),
        },
        rps={
            10: Resource(resource_id=10, resource_type=ResourceType.FPGA_RP),
            11: Resource(resource_id=11, resource_type=ResourceType.FPGA_RP),
        },
        rec=Resource(resource_id=99, resource_type=ResourceType.REC),
        initial_rp_state={10: None, 11: None},
    )


def _hard_tasks() -> list[Task]:
    task = Task(
        task_id=0,
        criticality=Criticality.HARD,
        period=20,
        deadline=6,
        phase=0,
        priority=0,
        nodes={
            0: Node(
                task_id=0,
                node_id=0,
                node_type=NodeType.CPU,
                execution_time=1,
                mapped_resource=0,
                successors={1},
            ),
            1: Node(
                task_id=0,
                node_id=1,
                node_type=NodeType.CPU,
                execution_time=2,
                mapped_resource=0,
                predecessors={0},
                successors={2},
            ),
            2: Node(
                task_id=0,
                node_id=2,
                node_type=NodeType.CPU,
                execution_time=1,
                mapped_resource=1,
                predecessors={1},
            ),
        },
    )
    task.build_static_analysis()
    return [task]


def _capabilities() -> dict[tuple[int, int], NodeExecutionCapabilities]:
    cpu_only = NodeExecutionCapabilities(
        supported_types=frozenset({NodeType.CPU}),
        type_parameters={NodeType.CPU: ExecutionParameters(execution_time=1)},
    )
    switchable = NodeExecutionCapabilities(
        supported_types=frozenset({NodeType.CPU, NodeType.FPGA}),
        type_parameters={
            NodeType.CPU: ExecutionParameters(execution_time=2),
            NodeType.FPGA: ExecutionParameters(
                execution_time=3,
                reconfiguration_time=3,
                bitstream="switchable-kernel",
            ),
        },
    )
    return {(0, 0): cpu_only, (0, 1): switchable, (0, 2): cpu_only}


def _candidate(middle_resource: int) -> dict[tuple[int, int], int]:
    return {(0, 0): 0, (0, 1): middle_resource, (0, 2): 1}


def _original_signature(tasks: list[Task]) -> tuple[object, ...]:
    task = tasks[0]
    return tuple(
        (
            node.node_id,
            node.node_type,
            node.mapped_resource,
            node.execution_time,
            node.reconfiguration_time,
            node.bitstream,
        )
        for node in task.nodes.values()
    )


def test_mapping_switch_updates_all_parameters_and_accepts_every_typed_resource() -> None:
    """A CPU/FPGA-capable node may select every CPU and RP in the platform."""

    base_tasks = _hard_tasks()
    cases = (
        (0, NodeType.CPU, 2, 0, None, True),
        (1, NodeType.CPU, 2, 0, None, True),
        (10, NodeType.FPGA, 3, 3, "switchable-kernel", False),
        (11, NodeType.FPGA, 3, 3, "switchable-kernel", False),
    )

    for resource_id, node_type, execution, reconfiguration, bitstream, schedulable in cases:
        result = analyze_static_mapping(
            hard_tasks=base_tasks,
            platform=_platform(),
            candidate_mapping=_candidate(resource_id),
            capabilities=_capabilities(),
        )
        mapped_node = result.mapped_tasks[0].nodes[1]
        assert mapped_node.node_type is node_type
        assert mapped_node.mapped_resource == resource_id
        assert mapped_node.execution_time == execution
        assert mapped_node.reconfiguration_time == reconfiguration
        assert mapped_node.bitstream == bitstream
        assert result.candidate_mapping == _candidate(resource_id)
        assert result.schedulable is schedulable
        assert result.rta_result.schedulable is schedulable
        assert result.mapped_tasks[0].static_analysis is not None


def test_repeated_a_b_a_analysis_does_not_mutate_or_pollute_the_source_tasks() -> None:
    """Every candidate starts from the unchanged source task and its cache."""

    base_tasks = _hard_tasks()
    original_signature = _original_signature(base_tasks)
    original_cache = base_tasks[0].static_analysis
    original_cache_snapshot = deepcopy(original_cache)

    result_a1 = analyze_static_mapping(base_tasks, _platform(), _candidate(0), _capabilities())
    result_b = analyze_static_mapping(base_tasks, _platform(), _candidate(10), _capabilities())
    result_a2 = analyze_static_mapping(base_tasks, _platform(), _candidate(0), _capabilities())

    assert result_a1.rta_result == result_a2.rta_result
    assert result_a1.mapped_tasks == result_a2.mapped_tasks
    assert result_b.mapped_tasks[0].nodes[1].node_type is NodeType.FPGA
    assert result_a1.mapped_tasks[0] is not base_tasks[0]
    assert result_b.mapped_tasks[0] is not base_tasks[0]
    assert _original_signature(base_tasks) == original_signature
    assert base_tasks[0].static_analysis is original_cache
    assert base_tasks[0].static_analysis == original_cache_snapshot


def test_invalid_candidates_are_rejected_without_mutating_the_source_tasks() -> None:
    """Representative mapping and parameter errors fail explicitly and atomically."""

    base_tasks = _hard_tasks()
    original_signature = _original_signature(base_tasks)
    original_cache = base_tasks[0].static_analysis

    missing_fpga_parameters = _capabilities()
    missing_fpga_parameters[(0, 1)] = NodeExecutionCapabilities(
        supported_types=frozenset({NodeType.CPU, NodeType.FPGA}),
        type_parameters={NodeType.CPU: ExecutionParameters(execution_time=2)},
    )
    invalid_execution = _capabilities()
    invalid_execution[(0, 1)] = NodeExecutionCapabilities(
        supported_types=frozenset({NodeType.CPU, NodeType.FPGA}),
        type_parameters={
            NodeType.CPU: ExecutionParameters(execution_time=2),
            NodeType.FPGA: ExecutionParameters(
                execution_time=0,
                reconfiguration_time=3,
                bitstream="invalid-kernel",
            ),
        },
    )

    cases = (
        (_candidate(1234), _capabilities(), "does not exist"),
        (_candidate(99), _capabilities(), "shared Rec"),
        ({(0, 0): 10, (0, 1): 0, (0, 2): 1}, _capabilities(), "does not support"),
        (_candidate(10), missing_fpga_parameters, "type parameters must exactly cover"),
        (_candidate(10), invalid_execution, "execution_time must be positive"),
        ({(0, 0): 0, (0, 1): 0}, _capabilities(), "must exactly match"),
    )

    for candidate, capabilities, message in cases:
        with pytest.raises(StaticMappingValidationError, match=message):
            analyze_static_mapping(base_tasks, _platform(), candidate, capabilities)
        assert _original_signature(base_tasks) == original_signature
        assert base_tasks[0].static_analysis is original_cache
