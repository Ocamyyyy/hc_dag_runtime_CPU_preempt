"""Fair fixed-mapping search front-end for QHA, random and LLH-only."""
from __future__ import annotations

import math
import random
from dataclasses import asdict, dataclass
from enum import Enum
from functools import reduce
from operator import mul

from src.model import NodeType
from src.static_mapping_adapter import NodeExecutionCapabilities

from ..qha_fixed_mapping import (
    OPERATORS, FixedMappingEncoding, search_fixed_mapping,
)


class SearchMethod(str, Enum):
    QHA = "QHA"
    RANDOM = "RANDOM"
    LLH_ONLY = "LLH_ONLY"


class SearchSpace(str, Enum):
    RP_ONLY = "RP_ONLY"
    FULL_ELIGIBLE = "FULL_ELIGIBLE"


@dataclass
class SearchResult:
    method: str
    records: tuple
    unique_candidates: int
    duplicate_requests: int
    request_count: int
    best_candidate: str | None
    best_mapping: dict | None
    best_score: float | None
    incumbent_trajectory: tuple[dict, ...]
    qbit_updates: int = 0
    heuristic_selections: tuple[int, ...] = ()
    capability_notes: tuple[str, ...] = ()
    generation_statistics: tuple[dict, ...] = ()
    generated_requests: int = 0
    generated_duplicates: int = 0
    internal_cache_reads: int = 0
    stop_reason: str = "unique_budget_reached"
    operator_names: tuple[str, ...] = ()
    operator_selection_counts: dict[str, int] | None = None
    operator_effective_mapping_change_counts: dict[str, int] | None = None
    operator_qbit_positive_reward_counts: dict[str, int] | None = None
    final_operator_selection_probabilities: dict[str, float] | None = None
    final_qbit_observation_probabilities: dict[str, float] | None = None
    operator_selection_mode: str = "adaptive"
    reward_strategy: str = "legacy"
    q_bits: tuple[tuple[float, float], ...] = ()
    operator_evaluation_results: tuple[dict, ...] = ()


def capabilities_for_space(tasks, platform, capabilities, space: SearchSpace | str):
    """Keep actual capability in FULL; pin each node's current type in RP_ONLY."""
    space = SearchSpace(space)
    if space is SearchSpace.FULL_ELIGIBLE:
        notes = tuple(f"{key}:no_cross_type_capability" for key, cap in sorted(capabilities.items())
                      if len(cap.supported_types) < 2)
        return dict(capabilities), notes
    current = {(task.task_id, node_id): node.node_type
               for task in tasks for node_id, node in task.nodes.items()}
    restricted = {}
    for key, cap in capabilities.items():
        kind = current[key]
        if kind not in cap.supported_types:
            raise ValueError(f"current node type {kind} is not legal for {key}")
        restricted[key] = NodeExecutionCapabilities(
            frozenset({kind}), {kind: cap.type_parameters[kind]},
            getattr(cap, "resource_parameters", {}))
    return restricted, ("RP_ONLY pins the generated CPU/FPGA node type",)


def search_space_statistics(tasks, platform, capabilities, space: SearchSpace | str):
    """Return exact chromosome-domain statistics without enumerating mappings."""
    scoped, notes = capabilities_for_space(tasks, platform, capabilities, space)
    encoding = FixedMappingEncoding(tasks, platform, scoped)
    sizes = tuple(len(encoding.domains[key]) for key in encoding.node_keys)
    dual = sum({NodeType.CPU, NodeType.FPGA}.issubset(cap.supported_types)
               for cap in scoped.values())
    return scoped, notes, {
        "node_count": len(sizes),
        "cross_type_node_count": dual,
        "gene_domain_sizes": sizes,
        "legal_mapping_domain_size": reduce(mul, sizes, 1),
    }


def _score(record) -> float:
    value = getattr(record, "batch_score", None)
    return math.inf if value is None else float(value)


def _name(chromosome) -> str:
    return "batch_" + "_".join(map(str, chromosome))


def run_mapping_search(method, tasks, platform, capabilities, power, initial_mapping,
                       evaluator, *, seed: int, unique_budget: int,
                       population_size: int = 6, iterations: int = 2,
                       phase_iterations: int = 1, elitism_ratio: float = 1/6,
                       max_attempts: int | None = None,
                       progress_interval: int = 32,
                       progress_callback=None,
                       operator_names=("LLH1", "LLH2"),
                       operator_selection_mode="adaptive",
                       fixed_operator_probabilities=None,
                       reward_strategy="legacy",
                       additional_initial_mappings=()) -> SearchResult:
    """Run one method with a hard cap on distinct mappings sent to the evaluator."""
    method = SearchMethod(method); max_attempts = max_attempts or unique_budget * 20
    operator_selection_mode = str(operator_selection_mode).lower()
    if operator_selection_mode not in {"adaptive", "fixed"}:
        raise ValueError("operator_selection_mode must be 'adaptive' or 'fixed'")
    reward_strategy = str(reward_strategy).lower()
    if reward_strategy not in {"legacy", "feasible_energy_only"}:
        raise ValueError("reward_strategy must be 'legacy' or 'feasible_energy_only'")
    encoding = FixedMappingEncoding(tasks, platform, capabilities, power)
    initial = encoding.encode(initial_mapping)
    initial_chromosomes = [initial]
    for mapping in additional_initial_mappings:
        chromosome = encoding.encode(mapping)
        if chromosome not in initial_chromosomes:
            initial_chromosomes.append(chromosome)
    if len(initial_chromosomes) > unique_budget:
        raise ValueError('Unique budget cannot omit declared initial candidates')
    if method is SearchMethod.QHA and len(initial_chromosomes) > population_size:
        raise ValueError('Initial candidates exceed the QHA population')
    seen = {}; duplicate = 0; requests = 0; trajectory = []; best = None
    feasible_seen = 0; first_feasible_unique_index = None; best_first_found_unique_index = None

    def evaluate_chromosome(chromosome):
        nonlocal duplicate, requests, best, feasible_seen
        nonlocal first_feasible_unique_index, best_first_found_unique_index
        chromosome = tuple(chromosome); requests += 1
        if chromosome in seen:
            duplicate += 1; return seen[chromosome]
        if len(seen) >= unique_budget:
            return None
        record = evaluator(_name(chromosome), encoding.decode(chromosome), tasks,
                           platform, capabilities, power)
        seen[chromosome] = record
        feasible = getattr(record, "rta_schedulable", False) and math.isfinite(_score(record))
        if feasible:
            feasible_seen += 1
            if first_feasible_unique_index is None:
                first_feasible_unique_index = len(seen)
        incumbent_updated = False
        if feasible and (best is None or _score(record) < _score(best)):
            best = record; incumbent_updated = True
            best_first_found_unique_index = len(seen)
        trajectory.append({"unique_index": len(seen),
                           "rta_schedulable": bool(feasible),
                           "cumulative_rta_feasible_candidates": feasible_seen,
                           "first_feasible_unique_index": first_feasible_unique_index,
                           "incumbent": None if best is None else best.candidate,
                           "score_mw": None if best is None else _score(best),
                           "incumbent_updated": incumbent_updated,
                           "incumbent_first_found_unique_index": best_first_found_unique_index})
        if (method is not SearchMethod.QHA and progress_callback is not None
                and (len(seen) % max(1, progress_interval) == 0
                     or len(seen) == unique_budget)):
            progress_callback({"event": "unique_progress", "method": method.value,
                               "unique_candidates": len(seen), "unique_budget": unique_budget,
                               "best_score": None if best is None else _score(best)})
        return record

    if method is SearchMethod.QHA:
        def callback(name, mapping, *_args):
            return evaluate_chromosome(encoding.encode(mapping))
        raw = search_fixed_mapping(
            tasks, platform, capabilities, power,
            initial_mappings=tuple(encoding.decode(c) for c in initial_chromosomes),
            seed=seed, population_size=population_size, iterations=iterations,
            phase_iterations=phase_iterations, elitism_ratio=elitism_ratio,
            candidate_evaluator=callback, candidate_score=_score,
            max_unique_evaluations=unique_budget,
            max_candidate_requests=max_attempts,
            operator_names=operator_names,
            operator_selection_mode=operator_selection_mode,
            fixed_operator_probabilities=fixed_operator_probabilities,
            reward_strategy=reward_strategy,
            progress_callback=(None if progress_callback is None else
                               lambda row: progress_callback({"event": "qha_generation",
                                                              "statistic": asdict(row),
                                                              "configured_iterations": iterations,
                                                              "unique_budget": unique_budget})))
        duplicate = raw.generated_duplicate_count; requests = raw.generated_request_count
        q_updates = raw.qbit_update_count; selections = raw.heuristic_selection_counts
        generation_statistics = tuple(asdict(row) for row in raw.generation_statistics)
        internal_reads = raw.internal_cache_read_count; stop_reason = raw.stop_reason
        active_operator_names = raw.operator_names
        operator_counts = raw.operator_selection_counts
        effective_counts = raw.operator_effective_mapping_change_counts
        reward_counts = raw.operator_qbit_positive_reward_counts
        final_probabilities = raw.final_operator_selection_probabilities
        observation_probabilities = raw.final_qbit_observation_probabilities
        selection_mode = raw.operator_selection_mode
        active_reward_strategy = raw.reward_strategy
        q_bits = raw.q_bits
        operator_evaluations = raw.operator_evaluation_results
    else:
        rng = random.Random(seed); current = initial
        active_operator_names = tuple(str(name).upper() for name in operator_names)
        if (not active_operator_names or len(set(active_operator_names)) != len(active_operator_names)
                or any(name not in OPERATORS for name in active_operator_names)):
            raise ValueError("operator_names must be unique supported fixed-mapping operators")
        operators = tuple(OPERATORS[name] for name in active_operator_names)
        if operator_selection_mode == "fixed" and fixed_operator_probabilities is not None:
            extra = set(fixed_operator_probabilities) - set(active_operator_names)
            if extra:
                raise ValueError(f"fixed probabilities mention inactive operators {sorted(extra)}")
            weights = [float(fixed_operator_probabilities.get(name, 0.0))
                       for name in active_operator_names]
            if (any(not math.isfinite(value) or value < 0 for value in weights)
                    or sum(weights) <= 0):
                raise ValueError("fixed operator weights must be finite, non-negative and non-zero")
        else:
            weights = [1.0] * len(operators)
        operator_counts = {name: 0 for name in active_operator_names}
        effective_counts = {name: 0 for name in active_operator_names}
        operator_evaluations = []
        for chromosome in initial_chromosomes:
            record = evaluate_chromosome(chromosome)
            if record is not None and record.rta_schedulable and _score(record) < _score(seen[current]):
                current = chromosome
        while len(seen) < unique_budget and requests < max_attempts:
            if method is SearchMethod.RANDOM:
                candidate = encoding.random_chromosome(rng)
            else:
                parent = current
                parent_record = seen[parent]
                operator_index = rng.choices(range(len(operators)), weights=weights, k=1)[0]
                operator_name = active_operator_names[operator_index]
                operator_counts[operator_name] += 1
                candidate = operators[operator_index](current, encoding, rng)
                if candidate != current: effective_counts[operator_name] += 1
                was_known = candidate in seen
            record = evaluate_chromosome(candidate)
            if method is SearchMethod.LLH_ONLY:
                parent_score = (_score(parent_record) if parent_record.rta_schedulable
                                and math.isfinite(_score(parent_record)) else None)
                child_score = (_score(record) if record is not None and record.rta_schedulable
                               and math.isfinite(_score(record)) else None)
                feasible_score_improved = (parent_score is not None and child_score is not None
                                           and child_score < parent_score)
                feasibility_recovery = parent_score is None and child_score is not None
                improved = False if record is None else _score(record) < _score(parent_record)
                operator_evaluations.append({
                    "generation": None,
                    "operator": operator_name,
                    "parent_candidate": parent_record.candidate,
                    "generated_candidate": _name(candidate),
                    "evaluated_candidate": None if record is None else record.candidate,
                    "mapping_changed": candidate != parent,
                    "request_status": ("duplicate" if was_known else
                                       "unique" if record is not None else "unique_budget"),
                    "new_unique_evaluation": not was_known and record is not None,
                    "rta_schedulable": (None if record is None else
                                        bool(record.rta_schedulable)),
                    "evaluation_status": (None if record is None else
                                          record.budget_status),
                    "score_mw": (None if record is None or not math.isfinite(_score(record))
                                 else _score(record)),
                    "improved_parent_score": improved,
                    "parent_rta_schedulable": bool(parent_record.rta_schedulable),
                    "parent_score_mw": parent_score,
                    "feasible_score_improved": feasible_score_improved,
                    "feasibility_recovery": feasibility_recovery,
                    "infeasible_reward_improved": improved and child_score is None,
                })
            if (record is not None and record.rta_schedulable and
                    (best is record or rng.random() < .10)):
                current = candidate
        q_updates = 0; selections = ()
        generation_statistics = (); internal_reads = 0
        total_weight = sum(weights)
        final_probabilities = {name: weights[index]/total_weight
                               for index, name in enumerate(active_operator_names)}
        observation_probabilities = dict(final_probabilities)
        selection_mode = operator_selection_mode
        active_reward_strategy = reward_strategy
        q_bits = ()
        reward_counts = {name: 0 for name in active_operator_names}
        stop_reason = ("unique_budget_reached" if len(seen) >= unique_budget
                       else "maximum_candidate_requests_reached")
    if progress_callback is not None:
        progress_callback({"event": "search_stop", "method": method.value,
                           "reason": stop_reason, "unique_candidates": len(seen),
                           "unique_budget": unique_budget,
                           "best_score": None if best is None else _score(best)})
    records = tuple(seen.values())
    feasible = [row for row in records if row.rta_schedulable and math.isfinite(_score(row))]
    winner = min(feasible, key=lambda row: (_score(row), row.candidate)) if feasible else None
    return SearchResult(
        method=method.value, records=records, unique_candidates=len(records),
        duplicate_requests=duplicate, request_count=requests,
        best_candidate=None if winner is None else winner.candidate,
        best_mapping=None if winner is None else dict(winner.mapping),
        best_score=None if winner is None else _score(winner),
        incumbent_trajectory=tuple(trajectory), qbit_updates=q_updates,
        heuristic_selections=tuple(selections), capability_notes=(),
        generation_statistics=generation_statistics,
        generated_requests=requests, generated_duplicates=duplicate,
        internal_cache_reads=internal_reads, stop_reason=stop_reason,
        operator_names=active_operator_names,
        operator_selection_counts=operator_counts,
        operator_effective_mapping_change_counts=effective_counts,
        operator_qbit_positive_reward_counts=reward_counts,
        final_operator_selection_probabilities=final_probabilities,
        final_qbit_observation_probabilities=observation_probabilities,
        operator_selection_mode=selection_mode, reward_strategy=active_reward_strategy,
        q_bits=q_bits,
        operator_evaluation_results=tuple(operator_evaluations))
