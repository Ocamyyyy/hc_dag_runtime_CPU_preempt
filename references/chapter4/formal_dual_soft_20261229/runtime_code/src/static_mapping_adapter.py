"""Safely adapt external static node mappings for hard-task RTA.

The adapter treats ``(task_id, node_id)`` as the stable mapping key.  It
validates a complete candidate against node execution capabilities and the
actual ``Platform`` resource dictionaries, applies the resolved implementation
to independent task copies, rebuilds all mapping-dependent static analysis,
and delegates schedulability analysis to :func:`analyze_hard_task_set`.
"""

from __future__ import annotations

from collections.abc import Mapping
from copy import deepcopy
from dataclasses import dataclass, field

from src.hard_rta import HardRTAResult, analyze_hard_task_set
from src.model import BitstreamId, Node, NodeType, ResourceId, Task
from src.platform import Platform


NodeKey = tuple[int, int]
StaticMapping = Mapping[NodeKey, ResourceId]


class StaticMappingValidationError(ValueError):
    """Report an invalid external static-mapping candidate or configuration."""


@dataclass(frozen=True, slots=True)
class ExecutionParameters:
    """Type-dependent execution parameters applied to one task node."""

    execution_time: int
    reconfiguration_time: int = 0
    bitstream: BitstreamId | None = None
    minimum_execution_time: int | None = None
    minimum_reconfiguration_time: int | None = None


@dataclass(frozen=True, slots=True)
class NodeExecutionCapabilities:
    """Declare supported node types and their execution parameters.

    ``type_parameters`` is the normal configuration mechanism.  Optional
    ``resource_parameters`` entries override it for a selected resource when a
    platform genuinely has resource-level performance differences; they are
    parameter overrides, not resource eligibility whitelists.
    """

    supported_types: frozenset[NodeType]
    type_parameters: Mapping[NodeType, ExecutionParameters]
    resource_parameters: Mapping[ResourceId, ExecutionParameters] = field(default_factory=dict)
    allowed_resources: frozenset[ResourceId] | None = None

    def parameters_for(self, node_type: NodeType, resource_id: ResourceId) -> ExecutionParameters | None:
        """Resolve a resource override first, then the selected type default."""

        return self.resource_parameters.get(resource_id, self.type_parameters.get(node_type))


@dataclass(frozen=True, slots=True)
class ResolvedNodeMapping:
    """Store one validated candidate decision and its resolved parameters."""

    node_type: NodeType
    resource_id: ResourceId
    parameters: ExecutionParameters


@dataclass(slots=True)
class StaticMappingAnalysisResult:
    """Return the complete result of applying and analyzing one candidate."""

    candidate_mapping: dict[NodeKey, ResourceId]
    mapped_tasks: list[Task]
    rta_result: HardRTAResult
    schedulable: bool


def _task_nodes(hard_tasks: list[Task]) -> dict[NodeKey, Node]:
    """Collect hard-task nodes while validating stable identifiers."""

    nodes: dict[NodeKey, Node] = {}
    seen_task_ids: set[int] = set()
    for task in hard_tasks:
        if not task.is_hard():
            raise StaticMappingValidationError(
                f"Task {task.task_id} is not a hard task; static hard mapping accepts only hard tasks."
            )
        if task.task_id in seen_task_ids:
            raise StaticMappingValidationError(f"Duplicate hard task_id {task.task_id}.")
        seen_task_ids.add(task.task_id)
        task.validate_dag()
        for node_id, node in task.nodes.items():
            if node.task_id != task.task_id:
                raise StaticMappingValidationError(
                    f"Node {task.task_id}:{node_id} stores inconsistent task_id {node.task_id}."
                )
            nodes[(task.task_id, node_id)] = node
    return nodes


def _resource_node_type(platform: Platform, resource_id: ResourceId) -> NodeType:
    """Classify a candidate resource solely through the platform dictionaries."""

    if resource_id in platform.npus:
        return NodeType.NPU
    if resource_id == platform.rec.resource_id:
        raise StaticMappingValidationError(
            f"Resource {resource_id} is the shared Rec resource and cannot execute a node."
        )
    in_cpus = resource_id in platform.cpus
    in_rps = resource_id in platform.rps
    if in_cpus and in_rps:
        raise StaticMappingValidationError(
            f"Resource {resource_id} is ambiguously present in both platform.cpus and platform.rps."
        )
    if in_cpus:
        if not platform.cpus[resource_id].is_cpu():
            raise StaticMappingValidationError(f"Platform CPU entry {resource_id} has the wrong resource type.")
        return NodeType.CPU
    if in_rps:
        if not platform.rps[resource_id].is_rp():
            raise StaticMappingValidationError(f"Platform RP entry {resource_id} has the wrong resource type.")
        return NodeType.FPGA
    raise StaticMappingValidationError(f"Resource {resource_id} does not exist on the platform.")


def _validate_parameters(
    key: NodeKey,
    node_type: NodeType,
    parameters: ExecutionParameters,
) -> None:
    """Reject missing or model-inconsistent execution parameters."""

    if not isinstance(parameters.execution_time, int) or isinstance(parameters.execution_time, bool):
        raise StaticMappingValidationError(f"Node {key} execution_time must be an integer.")
    if parameters.execution_time <= 0:
        raise StaticMappingValidationError(f"Node {key} execution_time must be positive.")
    if not isinstance(parameters.reconfiguration_time, int) or isinstance(parameters.reconfiguration_time, bool):
        raise StaticMappingValidationError(f"Node {key} reconfiguration_time must be an integer.")
    if parameters.reconfiguration_time < 0:
        raise StaticMappingValidationError(f"Node {key} reconfiguration_time cannot be negative.")
    for lower, upper in ((parameters.minimum_execution_time, parameters.execution_time),
                         (parameters.minimum_reconfiguration_time, parameters.reconfiguration_time)):
        if lower is not None and (not isinstance(lower, int) or isinstance(lower, bool) or not 0 <= lower <= upper):
            raise StaticMappingValidationError(f'Node {key} has invalid duration bounds')

    if node_type in {NodeType.CPU, NodeType.NPU}:
        if parameters.reconfiguration_time != 0:
            raise StaticMappingValidationError(f"CPU node {key} must use reconfiguration_time=0.")
        if parameters.bitstream is not None:
            raise StaticMappingValidationError(f"CPU node {key} must use bitstream=None.")
    elif parameters.bitstream is None:
        raise StaticMappingValidationError(f"FPGA node {key} must define a bitstream.")


def validate_static_mapping(
    hard_tasks: list[Task],
    platform: Platform,
    candidate_mapping: StaticMapping,
    capabilities: Mapping[NodeKey, NodeExecutionCapabilities],
) -> dict[NodeKey, ResolvedNodeMapping]:
    """Validate a complete candidate without mutating tasks or their caches."""

    platform.validate_resources()
    task_nodes = _task_nodes(hard_tasks)
    expected_keys = set(task_nodes)
    candidate_keys = set(candidate_mapping)
    capability_keys = set(capabilities)

    missing_candidate = expected_keys - candidate_keys
    extra_candidate = candidate_keys - expected_keys
    if missing_candidate or extra_candidate:
        raise StaticMappingValidationError(
            f"Candidate node keys must exactly match the hard task set; "
            f"missing={sorted(missing_candidate)}, extra={sorted(extra_candidate)}."
        )
    missing_capabilities = expected_keys - capability_keys
    extra_capabilities = capability_keys - expected_keys
    if missing_capabilities or extra_capabilities:
        raise StaticMappingValidationError(
            f"Capability keys must exactly match the hard task set; "
            f"missing={sorted(missing_capabilities)}, extra={sorted(extra_capabilities)}."
        )

    resolved: dict[NodeKey, ResolvedNodeMapping] = {}
    valid_types = frozenset({NodeType.CPU, NodeType.FPGA, NodeType.NPU})
    for key in sorted(expected_keys):
        capability = capabilities[key]
        try:
            supported_types = frozenset(capability.supported_types)
        except TypeError as exc:
            raise StaticMappingValidationError(f"Node {key} supported_types must be an iterable of NodeType values.") from exc
        if not supported_types or not supported_types <= valid_types:
            raise StaticMappingValidationError(
                f"Node {key} must declare a non-empty subset of CPU/FPGA supported types."
            )
        configured_types = set(capability.type_parameters)
        missing_type_parameters = supported_types - configured_types
        extra_type_parameters = configured_types - supported_types
        if missing_type_parameters or extra_type_parameters:
            raise StaticMappingValidationError(
                f"Node {key} type parameters must exactly cover its supported types; "
                f"missing={sorted(node_type.value for node_type in missing_type_parameters)}, "
                f"extra={sorted(node_type.value for node_type in extra_type_parameters)}."
            )
        for configured_type in supported_types:
            _validate_parameters(key, configured_type, capability.type_parameters[configured_type])
        for override_resource, override_parameters in capability.resource_parameters.items():
            override_type = _resource_node_type(platform, override_resource)
            if override_type not in supported_types:
                raise StaticMappingValidationError(
                    f"Node {key} has a resource override for unsupported {override_type.value} "
                    f"resource {override_resource}."
                )
            _validate_parameters(key, override_type, override_parameters)

        resource_id = candidate_mapping[key]
        if capability.allowed_resources is not None and resource_id not in capability.allowed_resources:
            raise StaticMappingValidationError(f"Node {key} is incompatible with resource {resource_id}")
        node_type = _resource_node_type(platform, resource_id)
        if node_type not in supported_types:
            raise StaticMappingValidationError(
                f"Node {key} does not support {node_type.value} execution on resource {resource_id}."
            )
        parameters = capability.parameters_for(node_type, resource_id)
        if parameters is None:
            raise StaticMappingValidationError(
                f"Node {key} is missing execution parameters for {node_type.value} resource {resource_id}."
            )
        _validate_parameters(key, node_type, parameters)
        resolved[key] = ResolvedNodeMapping(
            node_type=node_type,
            resource_id=resource_id,
            parameters=parameters,
        )
    return resolved


def apply_static_mapping(
    hard_tasks: list[Task],
    platform: Platform,
    candidate_mapping: StaticMapping,
    capabilities: Mapping[NodeKey, NodeExecutionCapabilities],
) -> list[Task]:
    """Apply a validated candidate to independent task copies and rebuild caches."""

    resolved = validate_static_mapping(hard_tasks, platform, candidate_mapping, capabilities)
    mapped_tasks = deepcopy(hard_tasks)
    mapped_task_by_id = {task.task_id: task for task in mapped_tasks}

    for (task_id, node_id), decision in resolved.items():
        node = mapped_task_by_id[task_id].nodes[node_id]
        node.node_type = decision.node_type
        node.mapped_resource = decision.resource_id
        node.execution_time = decision.parameters.execution_time
        node.reconfiguration_time = decision.parameters.reconfiguration_time
        node.bitstream = decision.parameters.bitstream
        node.minimum_execution_time = decision.parameters.minimum_execution_time
        node.minimum_reconfiguration_time = decision.parameters.minimum_reconfiguration_time

    for task in mapped_tasks:
        task.build_static_analysis()
    return mapped_tasks


def analyze_static_mapping(
    hard_tasks: list[Task],
    platform: Platform,
    candidate_mapping: StaticMapping,
    capabilities: Mapping[NodeKey, NodeExecutionCapabilities],
) -> StaticMappingAnalysisResult:
    """Safely apply one external mapping and run the existing hard-task RTA."""

    mapped_tasks = apply_static_mapping(
        hard_tasks=hard_tasks,
        platform=platform,
        candidate_mapping=candidate_mapping,
        capabilities=capabilities,
    )
    rta_result = analyze_hard_task_set(mapped_tasks)
    return StaticMappingAnalysisResult(
        candidate_mapping=dict(candidate_mapping),
        mapped_tasks=mapped_tasks,
        rta_result=rta_result,
        schedulable=rta_result.schedulable,
    )
