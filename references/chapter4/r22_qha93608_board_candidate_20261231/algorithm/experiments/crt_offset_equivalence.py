"""Enumerate small Hard-task Offset spaces and quotient them by CRT time shifts.

This is a standalone mathematical experiment.  It does not import or call the
scheduler, RTA, RuntimeSimulator, energy model, or QHA.

Example (PowerShell):

    .\.venv\Scripts\python.exe -m experiments.crt_offset_equivalence `
        --task 4:4 --task 6:3 --task 8:5 --output .\crt_offsets.json

Each ``T:D`` argument describes one Hard task with integer offsets in [0, D).
The implementation deliberately rejects large Cartesian products.
"""
from __future__ import annotations

import argparse
import itertools
import json
from collections import defaultdict
from math import gcd, lcm, prod
from pathlib import Path
from typing import Iterable, Sequence


DEFAULT_TASKS = ((4, 4), (6, 3), (8, 5))


def parse_task(value: str) -> tuple[int, int]:
    """Parse one ``T:D`` task and enforce the Hard-task D <= T convention."""
    try:
        period_text, deadline_text = value.split(":", 1)
        period, deadline = int(period_text), int(deadline_text)
    except (TypeError, ValueError) as exc:
        raise argparse.ArgumentTypeError(
            f"invalid task {value!r}; expected integer T:D, e.g. 6:4"
        ) from exc
    if period <= 0 or deadline <= 0:
        raise argparse.ArgumentTypeError("T and D must both be positive integers")
    if deadline > period:
        raise argparse.ArgumentTypeError("Hard-task input requires D <= T")
    return period, deadline


def offset_signature(offsets: Sequence[int], periods: Sequence[int]) -> tuple[int, ...]:
    """Return residues (O_j-O_i) mod gcd(T_i,T_j), ordered by i then j."""
    if len(offsets) != len(periods):
        raise ValueError("offset and period vectors must have equal length")
    return tuple(
        (offsets[j] - offsets[i]) % gcd(periods[i], periods[j])
        for i in range(len(periods))
        for j in range(i + 1, len(periods))
    )


def _extended_gcd(a: int, b: int) -> tuple[int, int, int]:
    if b == 0:
        return a, 1, 0
    divisor, x1, y1 = _extended_gcd(b, a % b)
    return divisor, y1, x1 - (a // b) * y1


def merge_congruences(a: int, modulus_a: int, b: int, modulus_b: int) -> tuple[int, int] | None:
    """Merge x=a (mod modulus_a), x=b (mod modulus_b), or report inconsistency."""
    common = gcd(modulus_a, modulus_b)
    difference = b - a
    if difference % common:
        return None
    reduced_b = modulus_b // common
    _, inverse, _ = _extended_gcd(modulus_a // common, reduced_b)
    multiplier = (difference // common * inverse) % reduced_b
    merged_modulus = lcm(modulus_a, modulus_b)
    return (a + modulus_a * multiplier) % merged_modulus, merged_modulus


def generalized_crt(congruences: Iterable[tuple[int, int]]) -> tuple[int, int] | None:
    """Solve possibly non-coprime congruences, returning (least residue, lcm modulus)."""
    solution, modulus = 0, 1
    for residue, next_modulus in congruences:
        if next_modulus <= 0:
            raise ValueError("CRT moduli must be positive")
        merged = merge_congruences(solution, modulus, residue % next_modulus, next_modulus)
        if merged is None:
            return None
        solution, modulus = merged
    return solution, modulus


def translation_witness(
    source: Sequence[int], target: Sequence[int], periods: Sequence[int]
) -> tuple[int, int] | None:
    """Find t such that source_i+t == target_i (mod T_i) for every task."""
    if len(source) != len(target) or len(source) != len(periods):
        raise ValueError("source, target, and period vectors must have equal length")
    result = generalized_crt(
        ((target[i] - source[i]) % periods[i], periods[i])
        for i in range(len(periods))
    )
    if result is not None:
        shift, _ = result
        assert all((source[i] + shift) % periods[i] == target[i] % periods[i]
                   for i in range(len(periods)))
    return result


def _signature_payload(signature: Sequence[int], periods: Sequence[int]) -> list[dict]:
    payload = []
    cursor = 0
    for i in range(len(periods)):
        for j in range(i + 1, len(periods)):
            payload.append({
                "task_pair": [i, j],
                "modulus": gcd(periods[i], periods[j]),
                "residue": signature[cursor],
            })
            cursor += 1
    return payload


def analyze_offset_classes(
    tasks: Sequence[tuple[int, int]], *, max_combinations: int = 100_000,
    sample_checks: int = 5,
) -> dict:
    """Enumerate the legal Offset box and return exact equivalence-class statistics."""
    if len(tasks) < 2:
        raise ValueError("at least two Hard tasks are required")
    periods = tuple(period for period, _ in tasks)
    deadlines = tuple(deadline for _, deadline in tasks)
    if any(period <= 0 or deadline <= 0 or deadline > period for period, deadline in tasks):
        raise ValueError("each task must satisfy integer 0 < D <= T")
    raw_count = prod(deadlines)
    if raw_count > max_combinations:
        raise ValueError(
            f"Offset space has {raw_count} combinations, exceeding limit {max_combinations}; "
            "this experiment is intentionally small-scale"
        )

    classes: dict[tuple[int, ...], list[tuple[int, ...]]] = defaultdict(list)
    for offsets in itertools.product(*(range(deadline) for deadline in deadlines)):
        classes[offset_signature(offsets, periods)].append(offsets)

    # Linear, exhaustive within-class validation: every member must be reachable
    # from its representative by one common generalized-CRT time shift.
    for signature, members in classes.items():
        representative = members[0]
        for member in members:
            witness = translation_witness(representative, member, periods)
            if witness is None:
                raise AssertionError(f"same signature lacks CRT witness: {representative}, {member}")
            if offset_signature(member, periods) != signature:
                raise AssertionError("class member signature changed")

    ordered_classes = sorted(classes.items(), key=lambda item: (item[0], item[1][0]))
    class_rows = [
        {
            "class_id": class_id,
            "signature": _signature_payload(signature, periods),
            "legal_combination_count": len(members),
            "representative_offset_vector": list(members[0]),
        }
        for class_id, (signature, members) in enumerate(ordered_classes)
    ]

    cross_checks = []
    for class_id, (signature, members) in enumerate(ordered_classes):
        if len(cross_checks) >= sample_checks:
            break
        if len(members) >= 2:
            source, target = members[0], members[-1]
            shift, shift_modulus = translation_witness(source, target, periods)  # proven non-None above
            cross_checks.append({
                "kind": "same_class", "class_ids": [class_id, class_id],
                "source": list(source), "target": list(target),
                "signatures_equal": True, "crt_feasible": True,
                "shift": shift, "shift_modulus": shift_modulus,
            })

    different_limit = sample_checks
    for left_index in range(len(ordered_classes)):
        if different_limit <= 0:
            break
        for right_index in range(left_index + 1, len(ordered_classes)):
            source = ordered_classes[left_index][1][0]
            target = ordered_classes[right_index][1][0]
            witness = translation_witness(source, target, periods)
            if witness is not None:
                raise AssertionError(
                    f"different signatures unexpectedly have CRT witness: {source}, {target}, {witness}"
                )
            cross_checks.append({
                "kind": "different_class", "class_ids": [left_index, right_index],
                "source": list(source), "target": list(target),
                "signatures_equal": False, "crt_feasible": False,
                "shift": None, "shift_modulus": None,
            })
            different_limit -= 1
            if different_limit <= 0:
                break

    class_count = len(ordered_classes)
    return {
        "schema": "crt-offset-equivalence-v1",
        "tasks": [
            {"task_index": index, "period": period, "deadline": deadline,
             "legal_offset_range": {"lower_inclusive": 0, "upper_exclusive": deadline}}
            for index, (period, deadline) in enumerate(tasks)
        ],
        "raw_offset_combination_count": raw_count,
        "equivalence_class_count": class_count,
        "retained_ratio": class_count / raw_count,
        "reduction_ratio": 1.0 - class_count / raw_count,
        "reduction_percent": 100.0 * (1.0 - class_count / raw_count),
        "compression_factor": raw_count / class_count,
        "class_size_sum": sum(row["legal_combination_count"] for row in class_rows),
        "classes": class_rows,
        "crt_cross_checks": cross_checks,
        "validation": {
            "all_members_have_same_class_crt_witness": True,
            "reported_different_class_samples_are_crt_infeasible": True,
            "common_shift_modulus": lcm(*periods),
        },
    }


def _print_summary(result: dict) -> None:
    print("CRT Offset equivalence analysis")
    print("tasks:", ", ".join(
        f"T={row['period']},D={row['deadline']}" for row in result["tasks"]
    ))
    print(f"raw combinations: {result['raw_offset_combination_count']}")
    print(f"equivalence classes: {result['equivalence_class_count']}")
    print(f"retained ratio: {result['retained_ratio']:.6f}")
    print(f"reduction: {result['reduction_percent']:.3f}%")
    print(f"compression factor: {result['compression_factor']:.6f}x")
    print("classes:")
    for row in result["classes"]:
        residues = ", ".join(
            f"({item['task_pair'][0]},{item['task_pair'][1]}) mod {item['modulus']}={item['residue']}"
            for item in row["signature"]
        )
        print(f"  #{row['class_id']}: count={row['legal_combination_count']}, "
              f"representative={row['representative_offset_vector']}, signature=[{residues}]")
    print(f"CRT cross-check records: {len(result['crt_cross_checks'])}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--task", action="append", type=parse_task, dest="tasks",
        help="Hard task in T:D form; repeat for multiple tasks (default: 4:4, 6:3, 8:5)",
    )
    parser.add_argument("--max-combinations", type=int, default=100_000)
    parser.add_argument("--sample-checks", type=int, default=5)
    parser.add_argument("--output", type=Path, help="optional JSON output path")
    parser.add_argument("--json", action="store_true", help="print full JSON instead of the compact table")
    args = parser.parse_args()
    if args.max_combinations <= 0 or args.sample_checks < 0:
        parser.error("--max-combinations must be positive and --sample-checks non-negative")
    result = analyze_offset_classes(
        tuple(args.tasks or DEFAULT_TASKS),
        max_combinations=args.max_combinations,
        sample_checks=args.sample_checks,
    )
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(result, indent=2, ensure_ascii=False), encoding="utf-8")
    if args.json:
        print(json.dumps(result, indent=2, ensure_ascii=False))
    else:
        _print_summary(result)


if __name__ == "__main__":
    main()
