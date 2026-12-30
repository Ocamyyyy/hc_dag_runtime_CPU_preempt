"""Define platform resource data structures for CPUs, FPGA RPs, and Rec.

This module only models static platform metadata and initial RP resident
bitstream state. It does not implement scheduling, occupancy transitions, or
reconfiguration logic.
"""

from dataclasses import dataclass, field
from enum import Enum

from src.model import BitstreamId, ResourceId


class ResourceType(Enum):
    """Enumerate platform resource categories."""

    CPU = "cpu"
    FPGA_RP = "fpga_rp"
    REC = "rec"
    NPU = "npu"


@dataclass(slots=True)
class Resource:
    """Represent one platform resource."""

    resource_id: ResourceId
    resource_type: ResourceType

    def is_cpu(self) -> bool:
        """Return whether this resource is a CPU."""

        return self.resource_type is ResourceType.CPU

    def is_rp(self) -> bool:
        """Return whether this resource is an FPGA RP."""

        return self.resource_type is ResourceType.FPGA_RP

    def is_rec(self) -> bool:
        """Return whether this resource is the global Rec port."""

        return self.resource_type is ResourceType.REC


@dataclass(slots=True)
class Platform:
    """Represent the static hardware platform configuration."""

    cpus: dict[ResourceId, Resource]
    rps: dict[ResourceId, Resource]
    rec: Resource
    initial_rp_state: dict[ResourceId, BitstreamId | None] = field(default_factory=dict)
    npus: dict[ResourceId, Resource] = field(default_factory=dict)

    def all_resource_ids(self) -> list[ResourceId]:
        """Return all CPU and RP resource ids."""

        return self.cpu_ids() + self.rp_ids() + self.npu_ids()

    def npu_ids(self) -> list[ResourceId]:
        return list(self.npus)

    def validate_resources(self) -> None:
        groups = (self.cpus, self.rps, self.npus)
        ids = [key for group in groups for key in group] + [self.rec.resource_id]
        if len(ids) != len(set(ids)):
            raise ValueError("Compute and Rec resource IDs must be disjoint")
        for group, kind in zip(groups, (ResourceType.CPU, ResourceType.FPGA_RP, ResourceType.NPU)):
            if any(key != resource.resource_id or resource.resource_type is not kind
                   for key, resource in group.items()):
                raise ValueError("Resource dictionary and type disagree")

    def validate_resources(self) -> None:
        groups = (self.cpus, self.rps, self.npus)
        ids = [key for group in groups for key in group] + [self.rec.resource_id]
        if len(ids) != len(set(ids)):
            raise ValueError("Compute and Rec resource IDs must be disjoint")
        for group, kind in zip(groups, (ResourceType.CPU, ResourceType.FPGA_RP, ResourceType.NPU)):
            if any(key != resource.resource_id or resource.resource_type is not kind
                   for key, resource in group.items()):
                raise ValueError("Resource dictionary and type disagree")

    def cpu_ids(self) -> list[ResourceId]:
        """Return all CPU resource ids."""

        return list(self.cpus.keys())

    def rp_ids(self) -> list[ResourceId]:
        """Return all FPGA RP resource ids."""

        return list(self.rps.keys())

    def get_initial_rp_state(self) -> dict[ResourceId, BitstreamId | None]:
        """Return RP resident bitstream state with defaults filled as None."""

        return {rp_id: self.initial_rp_state.get(rp_id) for rp_id in self.rp_ids()}
