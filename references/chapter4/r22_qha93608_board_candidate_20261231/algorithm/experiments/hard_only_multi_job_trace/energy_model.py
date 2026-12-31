"""Compute the research-1 three-layer energy model from an exported Hard trace.

This module consumes ``hard_intervals.csv`` only.  It never invokes the RTA,
static scheduler, or ``RuntimeSimulator``.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
from dataclasses import asdict, dataclass, field
from pathlib import Path

from experiments.hard_only_multi_job_trace.hard_only_trace import ExportedInterval


class EnergyModelError(ValueError):
    """Reject an incomplete or internally inconsistent energy input."""


@dataclass(frozen=True, slots=True)
class FPGAProfile:
    """Configuration-dependent FPGA idle and dynamic power in mW."""

    idle_power_mw: float
    dynamic_power_mw: float


@dataclass(frozen=True, slots=True)
class InitialRPState:
    """Externally supplied RP state at the evaluation-window boundary."""

    profile: str | None
    idle_power_mw: float


@dataclass(frozen=True, slots=True)
class PowerConfiguration:
    """All power values required to evaluate one trace without assumptions."""

    cpu_dynamic_power_mw: dict[str, float]
    fpga_profiles: dict[str, FPGAProfile]
    initial_rp_states: dict[int, InitialRPState]
    unconfigured_static_power_mw: float
    time_unit: str = "ms"
    power_unit: str = "mW"
    npu_dynamic_power_mw: dict[str, float] = field(default_factory=dict)
    npu_resident_power_mw: dict[int, float] = field(default_factory=dict)
    local_energy_proxy_uj: dict[str, dict[int,float]] = field(default_factory=dict)


@dataclass(frozen=True, slots=True)
class EnergyLedgerEntry:
    """One non-overlapping accounted interval, expressed in mW, ms, and uJ."""

    category: str
    resource_id: int
    task_id: int | None
    job_id: int | None
    node_id: int | None
    start: int
    end: int
    power_start_mw: float
    power_end_mw: float
    energy_uj: float


@dataclass(frozen=True, slots=True)
class EnergyBreakdown:
    """Scheduling-dependent energy components over one finite window."""

    window_start_ms: int
    window_end_ms: int
    cpu_dynamic_uj: float
    fpga_reconfiguration_uj: float
    fpga_idle_uj: float
    fpga_dynamic_uj: float
    total_uj: float

    @property
    def total_mj(self) -> float:
        return self.total_uj / 1000.0


def _node_key(task_id: int, node_id: int) -> str:
    return f"{task_id}:{node_id}"


def _valid_power(value: object, *, field_name: str) -> float:
    try:
        power = float(value)
    except (TypeError, ValueError) as exc:
        raise EnergyModelError(f"{field_name} must be a finite non-negative number.") from exc
    if not math.isfinite(power) or power < 0:
        raise EnergyModelError(f"{field_name} must be a finite non-negative number.")
    return power


def load_power_configuration(path: Path) -> PowerConfiguration:
    """Load and strictly validate the explicit example power configuration."""

    with path.open(encoding="utf-8") as stream:
        raw = json.load(stream)
    if raw.get("time_unit") != "ms" or raw.get("power_unit") != "mW":
        raise EnergyModelError("This prototype requires time_unit='ms' and power_unit='mW'.")

    cpu = {
        key: _valid_power(value, field_name=f"cpu_dynamic_power_mw[{key}]")
        for key, value in raw.get("cpu_dynamic_power_mw", {}).items()
    }
    fpga = {
        key: FPGAProfile(
            idle_power_mw=_valid_power(value.get("idle_power_mw"), field_name=f"fpga_profiles[{key}].idle_power_mw"),
            dynamic_power_mw=_valid_power(
                value.get("dynamic_power_mw"), field_name=f"fpga_profiles[{key}].dynamic_power_mw"
            ),
        )
        for key, value in raw.get("fpga_profiles", {}).items()
    }
    unconfigured_static_power = _valid_power(
        raw.get("unconfigured_static_power_mw"),
        field_name="unconfigured_static_power_mw",
    )
    initial = {
        int(resource_id): InitialRPState(
            profile=value.get("profile"),
            idle_power_mw=(
                unconfigured_static_power
                if value.get("profile") is None
                else fpga[value["profile"]].idle_power_mw
            ),
        )
        for resource_id, value in raw.get("initial_rp_states", {}).items()
    }
    if not cpu or not fpga or not initial:
        raise EnergyModelError("CPU powers, FPGA profiles, and initial RP states must all be provided.")
    for resource_id, state in initial.items():
        if state.profile is not None and state.profile not in fpga:
            raise EnergyModelError(f"Initial RP {resource_id} references unknown profile {state.profile!r}.")
    return PowerConfiguration(cpu, fpga, initial, unconfigured_static_power)


def load_trace_csv(path: Path) -> tuple[ExportedInterval, ...]:
    """Load the existing normalized trace without regenerating a schedule."""

    intervals: list[ExportedInterval] = []
    with path.open(newline="", encoding="utf-8") as stream:
        for row in csv.DictReader(stream):
            interval = ExportedInterval(
                resource_id=int(row["resource_id"]),
                resource_kind=row["resource_kind"],
                task_id=int(row["task_id"]),
                job_id=int(row["job_id"]),
                node_id=int(row["node_id"]),
                event_type=row["event_type"],
                start=int(row["start"]),
                end=int(row["end"]),
            )
            if interval.start >= interval.end:
                raise EnergyModelError(f"Invalid trace interval: {interval}.")
            intervals.append(interval)
    if not intervals:
        raise EnergyModelError("The trace CSV is empty.")
    return tuple(intervals)


def _clip_execution(interval: ExportedInterval, start: int, end: int) -> tuple[int, int] | None:
    clipped_start = max(start, interval.start)
    clipped_end = min(end, interval.end)
    return None if clipped_start >= clipped_end else (clipped_start, clipped_end)


def _validate_rec_mirror(intervals: tuple[ExportedInterval, ...]) -> None:
    """Require each RP configuration to have one identical shared-Rec event."""

    rp_events = {
        (item.task_id, item.job_id, item.node_id, item.start, item.end)
        for item in intervals
        if item.resource_kind == "rp" and item.event_type == "fpga_configuration"
    }
    rec_events = {
        (item.task_id, item.job_id, item.node_id, item.start, item.end)
        for item in intervals
        if item.resource_kind == "rec" and item.event_type == "fpga_configuration"
    }
    if rp_events != rec_events:
        raise EnergyModelError("RP configuration intervals and shared-Rec intervals do not match.")


def _entry(
    *,
    category: str,
    resource_id: int,
    start: int,
    end: int,
    power_start_mw: float,
    power_end_mw: float,
    interval: ExportedInterval | None = None,
) -> EnergyLedgerEntry:
    # Linear power transition also covers constant-power dynamic/idle entries.
    energy_uj = (end - start) * (power_start_mw + power_end_mw) / 2.0
    return EnergyLedgerEntry(
        category=category,
        resource_id=resource_id,
        task_id=None if interval is None else interval.task_id,
        job_id=None if interval is None else interval.job_id,
        node_id=None if interval is None else interval.node_id,
        start=start,
        end=end,
        power_start_mw=power_start_mw,
        power_end_mw=power_end_mw,
        energy_uj=energy_uj,
    )


def calculate_energy(
    intervals: tuple[ExportedInterval, ...],
    power: PowerConfiguration,
    *,
    window_start: int,
    window_end: int,
) -> tuple[EnergyBreakdown, tuple[EnergyLedgerEntry, ...]]:
    """Integrate mutually exclusive CPU/FPGA energy layers over one window."""

    if window_start < 0 or window_end <= window_start:
        raise EnergyModelError("Evaluation window must satisfy 0 <= start < end.")
    _validate_rec_mirror(intervals)
    trace_rp_ids = {item.resource_id for item in intervals if item.resource_kind == "rp"}
    configured_rp_ids = set(power.initial_rp_states)
    if trace_rp_ids != configured_rp_ids:
        raise EnergyModelError(
            "Every traced RP requires exactly one explicit initial RP state: "
            f"trace={sorted(trace_rp_ids)}, configured={sorted(configured_rp_ids)}."
        )
    ledger: list[EnergyLedgerEntry] = []

    # CPU static power is intentionally omitted, matching research 1.  Dynamic
    # execution may overlap across distinct CPUs but not on the same CPU.
    for cpu_id in sorted({item.resource_id for item in intervals if item.resource_kind == "cpu"}):
        cursor = window_start
        cpu_intervals = sorted(
            (item for item in intervals if item.resource_kind == "cpu" and item.resource_id == cpu_id),
            key=lambda item: (item.start, item.end),
        )
        for item in cpu_intervals:
            clipped = _clip_execution(item, window_start, window_end)
            if clipped is None:
                continue
            start, end = clipped
            if start < cursor:
                raise EnergyModelError(f"Overlapping CPU intervals on resource {cpu_id}.")
            key = _node_key(item.task_id, item.node_id)
            try:
                dynamic_power = power.cpu_dynamic_power_mw[key]
            except KeyError as exc:
                raise EnergyModelError(f"Missing CPU dynamic power for node {key}.") from exc
            ledger.append(
                _entry(
                    category="cpu_dynamic",
                    resource_id=cpu_id,
                    start=start,
                    end=end,
                    power_start_mw=dynamic_power,
                    power_end_mw=dynamic_power,
                    interval=item,
                )
            )
            cursor = end

    # Rec mirrors the RP configuration event and is not charged independently:
    # doing so would double-count the same physical reconfiguration energy.
    for rp_id, initial_state in sorted(power.initial_rp_states.items()):
        cursor = window_start
        resident_profile = initial_state.profile
        resident_idle_power = initial_state.idle_power_mw
        rp_intervals = sorted(
            (
                item
                for item in intervals
                if item.resource_kind == "rp"
                and item.resource_id == rp_id
                and item.end > window_start
                and item.start < window_end
            ),
            key=lambda item: (item.start, 0 if item.event_type == "fpga_configuration" else 1),
        )
        for item in rp_intervals:
            if item.event_type == "fpga_configuration" and (
                item.start < window_start or item.end > window_end
            ):
                raise EnergyModelError(
                    "A reconfiguration crosses the evaluation boundary; the clipped CSV does not contain "
                    "enough ramp metadata for exact partial integration."
                )
            start, end = max(window_start, item.start), min(window_end, item.end)
            if start < cursor:
                raise EnergyModelError(f"Overlapping FPGA intervals on RP {rp_id}.")
            if cursor < start:
                ledger.append(
                    _entry(
                        category="fpga_idle",
                        resource_id=rp_id,
                        start=cursor,
                        end=start,
                        power_start_mw=resident_idle_power,
                        power_end_mw=resident_idle_power,
                    )
                )

            key = _node_key(item.task_id, item.node_id)
            try:
                profile = power.fpga_profiles[key]
            except KeyError as exc:
                raise EnergyModelError(f"Missing FPGA power profile for node {key}.") from exc
            if item.event_type == "fpga_configuration":
                ledger.append(
                    _entry(
                        category="fpga_reconfiguration",
                        resource_id=rp_id,
                        start=start,
                        end=end,
                        power_start_mw=resident_idle_power,
                        power_end_mw=profile.idle_power_mw,
                        interval=item,
                    )
                )
                resident_profile = key
                resident_idle_power = profile.idle_power_mw
            elif item.event_type == "fpga_execution":
                if resident_profile != key:
                    raise EnergyModelError(
                        f"RP {rp_id} executes profile {key} while resident profile is {resident_profile!r}."
                    )
                ledger.append(
                    _entry(
                        category="fpga_dynamic",
                        resource_id=rp_id,
                        start=start,
                        end=end,
                        power_start_mw=profile.dynamic_power_mw,
                        power_end_mw=profile.dynamic_power_mw,
                        interval=item,
                    )
                )
            else:
                raise EnergyModelError(f"Unsupported RP event type {item.event_type!r}.")
            cursor = end

        if cursor < window_end:
            ledger.append(
                _entry(
                    category="fpga_idle",
                    resource_id=rp_id,
                    start=cursor,
                    end=window_end,
                    power_start_mw=resident_idle_power,
                    power_end_mw=resident_idle_power,
                )
            )

    totals = {
        category: sum(item.energy_uj for item in ledger if item.category == category)
        for category in ("cpu_dynamic", "fpga_reconfiguration", "fpga_idle", "fpga_dynamic")
    }
    component_sum = sum(totals.values())
    breakdown = EnergyBreakdown(
        window_start_ms=window_start,
        window_end_ms=window_end,
        cpu_dynamic_uj=totals["cpu_dynamic"],
        fpga_reconfiguration_uj=totals["fpga_reconfiguration"],
        fpga_idle_uj=totals["fpga_idle"],
        fpga_dynamic_uj=totals["fpga_dynamic"],
        total_uj=component_sum,
    )
    return breakdown, tuple(sorted(ledger, key=lambda item: (item.start, item.resource_id, item.category)))


def write_results(
    breakdown: EnergyBreakdown,
    ledger: tuple[EnergyLedgerEntry, ...],
    *,
    output_dir: Path,
) -> None:
    """Write one JSON summary and an auditable interval-level energy ledger."""

    output_dir.mkdir(parents=True, exist_ok=True)
    summary = asdict(breakdown)
    summary["total_mj"] = breakdown.total_mj
    with (output_dir / "energy_breakdown.json").open("w", encoding="utf-8") as stream:
        json.dump(summary, stream, indent=2, ensure_ascii=False)
        stream.write("\n")

    fieldnames = list(asdict(ledger[0]).keys()) if ledger else []
    with (output_dir / "energy_ledger.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=fieldnames)
        writer.writeheader()
        for item in ledger:
            writer.writerow(asdict(item))


def _parse_args() -> argparse.Namespace:
    directory = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--trace", type=Path, default=directory / "output" / "hard_intervals.csv")
    parser.add_argument("--power-config", type=Path, default=directory / "power_config.json")
    parser.add_argument("--window-start", type=int, default=0)
    parser.add_argument("--window-end", type=int, default=52)
    parser.add_argument("--output-dir", type=Path, default=directory / "output")
    return parser.parse_args()


def main() -> None:
    args = _parse_args()
    intervals = load_trace_csv(args.trace)
    power = load_power_configuration(args.power_config)
    breakdown, ledger = calculate_energy(
        intervals,
        power,
        window_start=args.window_start,
        window_end=args.window_end,
    )
    write_results(breakdown, ledger, output_dir=args.output_dir)
    print(f"window=[{breakdown.window_start_ms},{breakdown.window_end_ms}) ms")
    print(f"cpu_dynamic={breakdown.cpu_dynamic_uj:.3f} uJ")
    print(f"fpga_reconfiguration={breakdown.fpga_reconfiguration_uj:.3f} uJ")
    print(f"fpga_idle={breakdown.fpga_idle_uj:.3f} uJ")
    print(f"fpga_dynamic={breakdown.fpga_dynamic_uj:.3f} uJ")
    print(f"total={breakdown.total_uj:.3f} uJ ({breakdown.total_mj:.6f} mJ)")


if __name__ == "__main__":
    main()
