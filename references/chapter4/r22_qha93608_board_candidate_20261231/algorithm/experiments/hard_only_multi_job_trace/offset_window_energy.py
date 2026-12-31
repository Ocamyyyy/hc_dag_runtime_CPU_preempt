"""Finite-window Offset energy experiment for formal Hard seed 41001.

The script reuses the formal workload generator/RTA, the production Hard
scheduler through BudgetedEvaluator, the existing trace adapter, and the
existing three-layer ``calculate_energy`` implementation.  It does not alter
any production scheduling or energy semantics.
"""
from __future__ import annotations

import argparse
import csv
import json
from copy import deepcopy
from dataclasses import asdict
from pathlib import Path
from time import perf_counter

from experiments.budgeted_long_term_energy.evaluator import BudgetedEvaluator, formal_random_sample
from experiments.budgeted_long_term_energy.offline import exported_intervals
from experiments.crt_offset_equivalence import offset_signature, translation_witness
from experiments.hard_only_multi_job_trace.energy_model import (
    FPGAProfile,
    InitialRPState,
    PowerConfiguration,
    calculate_energy,
)


HERE = Path(__file__).resolve().parent
DEFAULT_OUTPUT = HERE / "output" / "offset_window_energy_seed41001"
REQUESTED_WINDOWS = ((20_000, 40_000), (20_000, 70_000), (20_000, 120_000))
OFFSETS = {"A": (0, 0, 0), "B": (6_000, 7_000, 8_000)}


def _active_total_power(power: PowerConfiguration) -> PowerConfiguration:
    """Adapt baseline+increment profiles to energy_model's active-total field."""
    return PowerConfiguration(
        power.cpu_dynamic_power_mw,
        {key: FPGAProfile(profile.idle_power_mw,
                          profile.idle_power_mw + profile.dynamic_power_mw)
         for key, profile in power.fpga_profiles.items()},
        power.initial_rp_states,
        power.unconfigured_static_power_mw,
        power.time_unit,
        power.power_unit,
    )


def _tasks_with_offsets(tasks, offsets: tuple[int, ...]):
    result = deepcopy(tasks)
    ordered = sorted(result, key=lambda task: task.task_id)
    if len(ordered) != len(offsets):
        raise ValueError(f"Offset vector has {len(offsets)} entries for {len(ordered)} tasks")
    for task, offset in zip(ordered, offsets):
        if not 0 <= offset < task.deadline:
            raise ValueError(f"task {task.task_id} Offset {offset} is outside [0,D={task.deadline})")
        task.phase = int(offset)
        task.build_static_analysis()
    return result


def _generate_trace(tasks, platform, power, target_time: int):
    evaluator = BudgetedEvaluator.create(tasks, platform, power, arrival_mode="lazy")
    started = perf_counter(); progress = []
    while evaluator.previous_time < target_time:
        before = evaluator.processed_boundaries
        evaluator.run(1, stop_on_exact=False)
        if evaluator.processed_boundaries == before:
            raise RuntimeError("formal scheduler stopped before the requested finite horizon")
        progress.append((evaluator.previous_time, perf_counter() - started,
                         evaluator.processed_events, evaluator.processed_boundaries))
    return evaluator, exported_intervals(evaluator), progress, perf_counter() - started


def _configuration_intervals(intervals):
    return tuple(item for item in intervals
                 if item.resource_kind == "rp" and item.event_type == "fpga_configuration")


def _legal_common_boundary(requested: int, traces: dict[str, tuple], *, lower: int = 0) -> int:
    configurations = tuple(item for trace in traces.values() for item in _configuration_intervals(trace))

    def legal(value: int) -> bool:
        return value >= lower and not any(item.start < value < item.end for item in configurations)

    if legal(requested):
        return requested
    for distance in range(1, 10_001):
        for candidate in (requested - distance, requested + distance):
            if legal(candidate):
                return candidate
    raise RuntimeError(f"no common non-ramp boundary found near {requested}")


def _window_power(power: PowerConfiguration, intervals, window_start: int) -> PowerConfiguration:
    """Replay config_end updates to construct the exact RP state at window_start."""
    initial = {}
    for rp_id, original in power.initial_rp_states.items():
        resident = original.profile
        completed = sorted(
            (item for item in intervals
             if item.resource_kind == "rp" and item.resource_id == rp_id
             and item.event_type == "fpga_configuration" and item.end <= window_start),
            key=lambda item: (item.end, item.start, item.task_id, item.job_id, item.node_id),
        )
        if completed:
            last = completed[-1]
            resident = f"{last.task_id}:{last.node_id}"
        idle = (power.unconfigured_static_power_mw if resident is None
                else power.fpga_profiles[resident].idle_power_mw)
        initial[int(rp_id)] = InitialRPState(resident, idle)
    return PowerConfiguration(
        power.cpu_dynamic_power_mw, power.fpga_profiles, initial,
        power.unconfigured_static_power_mw, power.time_unit, power.power_unit,
    )


def _analytic_dynamic(tasks, active_power: PowerConfiguration) -> tuple[float, float]:
    cpu = fpga = 0.0
    for task in tasks:
        for node_id, node in task.nodes.items():
            key = f"{task.task_id}:{node_id}"
            if node.is_cpu():
                cpu += active_power.cpu_dynamic_power_mw[key] * node.execution_time / task.period
            else:
                fpga += active_power.fpga_profiles[key].dynamic_power_mw * node.execution_time / task.period
    return cpu, fpga


def _job_finish(job_schedule, task) -> int | None:
    finishes = []
    for sink in task.sink_node_ids():
        entry = job_schedule.node_schedules[sink]
        if entry.fpga_interval is not None:
            finishes.append(entry.fpga_interval.execution_end)
        elif entry.cpu_intervals:
            finishes.append(entry.cpu_intervals[-1].end)
        else:
            return None
    return max(finishes) if finishes else None


def _completed_jobs(evaluator, start: int, end: int) -> tuple[int, dict[int, int]]:
    by_task = {task_id: 0 for task_id in evaluator.tasks}
    for (task_id, _), job_schedule in evaluator.schedule.jobs.items():
        finish = _job_finish(job_schedule, evaluator.tasks[task_id])
        if finish is not None and start <= finish < end:
            by_task[task_id] += 1
    return sum(by_task.values()), by_task


def _assert_deadlines(evaluator) -> int:
    checked = 0
    for (task_id, _), job_schedule in evaluator.schedule.jobs.items():
        finish = _job_finish(job_schedule, evaluator.tasks[task_id])
        if finish is None:
            continue
        deadline = job_schedule.job.release_time + evaluator.tasks[task_id].deadline
        if finish > deadline:
            raise AssertionError(
                f"Deadline miss task={task_id}, job={job_schedule.job.job_id}, "
                f"release={job_schedule.job.release_time}, finish={finish}, deadline={deadline}"
            )
        checked += 1
    return checked


def _elapsed_at(progress, target: int) -> tuple[float, int, int]:
    for current_time, elapsed, events, boundaries in progress:
        if current_time >= target:
            return elapsed, events, boundaries
    raise RuntimeError(f"trace progress did not reach {target}")


def _write_csv(path: Path, rows: list[dict]) -> None:
    fields = list(rows[0])
    with path.open("w", encoding="utf-8-sig", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader(); writer.writerows(rows)


def run_experiment(output: Path = DEFAULT_OUTPUT, seed: int = 41001) -> dict:
    tasks, platform, rta, metadata, power = formal_random_sample(seed)
    ordered = sorted(tasks, key=lambda task: task.task_id)
    periods = tuple(int(task.period) for task in ordered)
    deadlines = tuple(int(task.deadline) for task in ordered)
    if not rta.schedulable:
        raise RuntimeError(f"formal seed {seed} is not RTA schedulable")
    fpga_nodes = [(task.task_id, node.node_id, node.reconfiguration_time)
                  for task in ordered for node in task.fpga_nodes()]
    if not fpga_nodes or not any(reconfiguration > 0 for _, _, reconfiguration in fpga_nodes):
        raise RuntimeError(f"formal seed {seed} lacks positive-duration FPGA reconfiguration")
    if len(ordered) != 3:
        raise RuntimeError(f"seed {seed} has {len(ordered)} Hard tasks; expected three")
    signatures = {name: offset_signature(offsets, periods) for name, offsets in OFFSETS.items()}
    witness = translation_witness(OFFSETS["A"], OFFSETS["B"], periods)
    if signatures["A"] != signatures["B"] or witness is None:
        raise RuntimeError("the requested Offset vectors are not in one CRT equivalence class")

    active_power = _active_total_power(power)
    target = max(end for _, end in REQUESTED_WINDOWS) + max(node.reconfiguration_time
                                                              for task in ordered for node in task.nodes.values()) + 1
    evaluators = {}; traces = {}; progress = {}; total_generation = {}
    for name, offsets in OFFSETS.items():
        variant = _tasks_with_offsets(tasks, offsets)
        evaluator, trace, timing, elapsed = _generate_trace(variant, platform, power, target)
        evaluators[name] = evaluator; traces[name] = trace
        progress[name] = timing; total_generation[name] = elapsed
        _assert_deadlines(evaluator)

    actual_start = _legal_common_boundary(REQUESTED_WINDOWS[0][0], traces)
    actual_windows = []
    for _, requested_end in REQUESTED_WINDOWS:
        actual_end = _legal_common_boundary(requested_end, traces, lower=actual_start + 1)
        actual_windows.append((actual_start, actual_end))

    rows = []
    for window_index, ((requested_start, requested_end), (start, end)) in enumerate(
            zip(REQUESTED_WINDOWS, actual_windows), start=1):
        duration = end - start
        for name in ("A", "B"):
            evaluator = evaluators[name]; trace = traces[name]
            window_power = _window_power(active_power, trace, start)
            breakdown, ledger = calculate_energy(
                trace, window_power, window_start=start, window_end=end)
            cpu_analytic, fpga_analytic = _analytic_dynamic(evaluator.tasks.values(), active_power)
            completed, completed_by_task = _completed_jobs(evaluator, start, end)
            elapsed, events, boundaries = _elapsed_at(progress[name], end)
            cpu_mw = breakdown.cpu_dynamic_uj / duration
            fpga_mw = breakdown.fpga_dynamic_uj / duration
            row = {
                "window_id": window_index, "offset_name": name,
                "offset_vector": json.dumps(OFFSETS[name]),
                "requested_start_ms": requested_start, "requested_end_ms": requested_end,
                "actual_start_ms": start, "actual_end_ms": end, "duration_ms": duration,
                "cpu_dynamic_mw": cpu_mw,
                "fpga_dynamic_active_total_mw": fpga_mw,
                "fpga_reconfiguration_mw": breakdown.fpga_reconfiguration_uj / duration,
                "fpga_idle_gap_mw": breakdown.fpga_idle_uj / duration,
                "total_mw": breakdown.total_uj / duration,
                "analytic_cpu_dynamic_mw": cpu_analytic,
                "analytic_fpga_dynamic_active_total_mw": fpga_analytic,
                "cpu_dynamic_relative_error": abs(cpu_mw-cpu_analytic) / cpu_analytic,
                "fpga_dynamic_relative_error": abs(fpga_mw-fpga_analytic) / fpga_analytic,
                "completed_jobs": completed,
                "completed_jobs_by_task": json.dumps(completed_by_task, sort_keys=True),
                "trace_generation_seconds_to_window": elapsed,
                "processed_events_to_window": events,
                "processed_boundaries_to_window": boundaries,
                "ledger_entries": len(ledger),
            }
            rows.append(row)

    by_window = {}
    for window_index in range(1, len(actual_windows)+1):
        pair = {row["offset_name"]: row for row in rows if row["window_id"] == window_index}
        difference = pair["B"]["total_mw"] - pair["A"]["total_mw"]
        by_window[str(window_index)] = {
            "B_minus_A_total_mw": difference,
            "absolute_total_difference_mw": abs(difference),
            "relative_to_A": abs(difference) / pair["A"]["total_mw"],
        }
        for row in pair.values():
            row["B_minus_A_total_mw"] = difference
            row["absolute_A_B_total_difference_mw"] = abs(difference)

    result = {
        "schema": "finite-offset-window-energy-v1",
        "seed": seed, "periods_ms": periods, "deadlines_ms": deadlines,
        "offsets_ms": OFFSETS, "crt_signature": signatures["A"],
        "crt_translation_witness_ms": witness[0],
        "crt_translation_modulus_ms": witness[1],
        "rta_schedulable": True,
        "rta_tasks": {str(task_id): {"response_ms": row.worst_response_time,
                                     "deadline_ms": row.deadline}
                      for task_id, row in rta.task_results.items()},
        "fpga_nodes": fpga_nodes,
        "requested_windows_ms": REQUESTED_WINDOWS,
        "actual_windows_ms": actual_windows,
        "boundary_adjusted": tuple(REQUESTED_WINDOWS) != tuple(actual_windows),
        "total_trace_generation_seconds": total_generation,
        "offset_differences": by_window,
        "rows": rows,
        "power_semantics": {
            "fpga_dynamic": "active total during execution = resident idle baseline + dynamic increment",
            "fpga_idle": "resident baseline only while RP is not configuring or executing",
            "reconfiguration": "linear old-to-new resident idle ramp; Rec not charged separately",
        },
    }
    output.mkdir(parents=True, exist_ok=True)
    (output / "results.json").write_text(json.dumps(result, indent=2, ensure_ascii=False), encoding="utf-8")
    _write_csv(output / "summary.csv", rows)
    return result


def _print_table(result: dict) -> None:
    print("window offset CPU_dyn FPGA_dyn Rec FPGA_idle Total CPU_err FPGA_err jobs trace_s B-A")
    for row in result["rows"]:
        window = f"[{row['actual_start_ms']},{row['actual_end_ms']})"
        print(window, row["offset_name"],
              f"{row['cpu_dynamic_mw']:.6f}",
              f"{row['fpga_dynamic_active_total_mw']:.6f}",
              f"{row['fpga_reconfiguration_mw']:.6f}",
              f"{row['fpga_idle_gap_mw']:.6f}", f"{row['total_mw']:.6f}",
              f"{100*row['cpu_dynamic_relative_error']:.3f}%",
              f"{100*row['fpga_dynamic_relative_error']:.3f}%",
              row["completed_jobs"], f"{row['trace_generation_seconds_to_window']:.6f}",
              f"{row['B_minus_A_total_mw']:.6f}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--seed", type=int, default=41001)
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    args = parser.parse_args()
    result = run_experiment(args.output, args.seed)
    _print_table(result)


if __name__ == "__main__":
    main()
