"""Minimal QHA search over Hard-DAG template-node fixed mappings.

Only the search-control ideas from research 1 are retained: Q-bit heuristic
selection, phase updates, elitism, and configurable low-level mapping operators.  Job
instances, HEFT decoding, processor order, RTA, and energy evaluation are not
reimplemented here.
"""
from __future__ import annotations

import hashlib
import math
import random
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Mapping, Sequence

from experiments.budgeted_long_term_energy.evaluator import EvaluationStatus
from src.model import NodeType
from src.static_mapping_adapter import NodeExecutionCapabilities

from .optimizer import CandidateRecord, evaluate_candidate, run_budgeted_search

NodeKey = tuple[int, int]
Chromosome = tuple[int, ...]


class FixedMappingEncoding:
    """Stable one-gene-per-template-node encoding with capability domains."""

    def __init__(self, hard_tasks, platform,
                 capabilities: Mapping[NodeKey, NodeExecutionCapabilities], power=None):
        expected = {(task.task_id, node_id) for task in hard_tasks for node_id in task.nodes}
        if set(capabilities) != expected:
            raise ValueError("capability keys must exactly match all Hard template nodes")
        self.node_keys = tuple(sorted(expected))
        self.domains: dict[NodeKey, tuple[int, ...]] = {}
        self.execution_times: dict[NodeKey, dict[int, int]] = {}
        self.local_energy_proxy_uj: dict[NodeKey, dict[int, float]] = {}
        cpu_ids = {int(resource) for resource in platform.cpu_ids()}
        npu_ids = set(platform.npu_ids())
        for key in self.node_keys:
            capability = capabilities[key]
            resources: list[int] = []
            if NodeType.CPU in capability.supported_types:
                resources.extend(int(resource) for resource in platform.cpu_ids()
                                 if capability.parameters_for(NodeType.CPU, resource) is not None)
            if NodeType.FPGA in capability.supported_types:
                resources.extend(int(resource) for resource in platform.rp_ids()
                                 if capability.parameters_for(NodeType.FPGA, resource) is not None)
            if NodeType.NPU in capability.supported_types:
                resources.extend(platform.npu_ids())
            domain = tuple(sorted(resource for resource in set(resources)
                                  if capability.allowed_resources is None or resource in capability.allowed_resources))
            if not domain:
                raise ValueError(f"node {key} has no legal CPU/RP resource")
            self.domains[key] = domain
            self.execution_times[key] = {
                resource: capability.parameters_for(
                    NodeType.CPU if resource in cpu_ids else (NodeType.NPU if resource in npu_ids else NodeType.FPGA), resource
                ).execution_time
                for resource in domain
            }
            if power is not None:
                profile_key = f"{key[0]}:{key[1]}"
                local_energy = {}
                for resource in domain:
                    if profile_key in getattr(power,'local_energy_proxy_uj',{}):
                        local_energy[resource]=float(power.local_energy_proxy_uj[profile_key][resource])
                        if not math.isfinite(local_energy[resource]) or local_energy[resource]<0:
                            raise ValueError('Invalid supplied local activity-energy proxy')
                        continue
                    node_type = NodeType.CPU if resource in cpu_ids else (NodeType.NPU if resource in npu_ids else NodeType.FPGA)
                    parameters = capability.parameters_for(node_type, resource)
                    if node_type is NodeType.NPU:
                        local_energy[resource] = power.npu_dynamic_power_mw[profile_key] * parameters.execution_time
                    elif node_type is NodeType.CPU:
                        if profile_key not in power.cpu_dynamic_power_mw:
                            raise ValueError(f"missing CPU dynamic power for node {key}")
                        local_energy[resource] = (
                            float(power.cpu_dynamic_power_mw[profile_key])
                            * parameters.execution_time)
                    else:
                        if profile_key not in power.fpga_profiles:
                            raise ValueError(f"missing FPGA power profile for node {key}")
                        profile = power.fpga_profiles[profile_key]
                        # Local proxy only: execution active-total plus one mandatory
                        # same-profile ramp.  The real predecessor profile and all RP
                        # resident-gap energy remain schedule-global quantities.
                        local_energy[resource] = (
                            (profile.idle_power_mw + profile.dynamic_power_mw)
                            * parameters.execution_time
                            + profile.idle_power_mw * parameters.reconfiguration_time)
                self.local_energy_proxy_uj[key] = local_energy

    def encode(self, mapping: Mapping[NodeKey, int]) -> Chromosome:
        if set(mapping) != set(self.node_keys):
            raise ValueError("mapping keys must exactly match the encoding")
        chromosome = tuple(int(mapping[key]) for key in self.node_keys)
        self.validate(chromosome)
        return chromosome

    def decode(self, chromosome: Sequence[int]) -> dict[NodeKey, int]:
        self.validate(chromosome)
        return {key: int(chromosome[index]) for index, key in enumerate(self.node_keys)}

    def validate(self, chromosome: Sequence[int]) -> None:
        if len(chromosome) != len(self.node_keys):
            raise ValueError(f"expected {len(self.node_keys)} genes, got {len(chromosome)}")
        for key, resource in zip(self.node_keys, chromosome):
            if int(resource) not in self.domains[key]:
                raise ValueError(f"resource {resource} is illegal for node {key}")

    def random_chromosome(self, rng: random.Random) -> Chromosome:
        return tuple(rng.choice(self.domains[key]) for key in self.node_keys)


def llh1_legal_swap(chromosome: Chromosome, encoding: FixedMappingEncoding,
                    rng: random.Random) -> Chromosome:
    """Swap two resource genes only when both swapped assignments remain legal."""
    legal_pairs = []
    for left in range(len(chromosome)):
        for right in range(left + 1, len(chromosome)):
            if (chromosome[left] != chromosome[right]
                    and chromosome[right] in encoding.domains[encoding.node_keys[left]]
                    and chromosome[left] in encoding.domains[encoding.node_keys[right]]):
                legal_pairs.append((left, right))
    if not legal_pairs:
        return chromosome
    left, right = rng.choice(legal_pairs)
    result = list(chromosome)
    result[left], result[right] = result[right], result[left]
    output = tuple(result)
    encoding.validate(output)
    return output


def llh2_legal_mutation(chromosome: Chromosome, encoding: FixedMappingEncoding,
                        rng: random.Random) -> Chromosome:
    """Move one template node to another resource in its capability domain."""
    mutable = [index for index, key in enumerate(encoding.node_keys)
               if any(resource != chromosome[index] for resource in encoding.domains[key])]
    if not mutable:
        return chromosome
    index = rng.choice(mutable)
    alternatives = [resource for resource in encoding.domains[encoding.node_keys[index]]
                    if resource != chromosome[index]]
    result = list(chromosome)
    result[index] = rng.choice(alternatives)
    output = tuple(result)
    encoding.validate(output)
    return output


def llh4_faster_resource(chromosome: Chromosome, encoding: FixedMappingEncoding,
                         rng: random.Random) -> Chromosome:
    """Move a random non-empty subset of nodes to legal minimum-WCET resources."""
    improvable = []
    fastest_by_index = {}
    for index, key in enumerate(encoding.node_keys):
        times = encoding.execution_times[key]
        best_time = min(times.values())
        fastest = tuple(resource for resource in encoding.domains[key]
                        if times[resource] == best_time)
        if times[chromosome[index]] > best_time:
            improvable.append(index)
            fastest_by_index[index] = fastest
    if not improvable:
        return chromosome
    count = rng.randint(1, len(improvable))
    selected = rng.sample(improvable, count)
    result = list(chromosome)
    for index in selected:
        result[index] = rng.choice(fastest_by_index[index])
    output = tuple(result)
    encoding.validate(output)
    return output


def llh5_lower_local_energy(chromosome: Chromosome, encoding: FixedMappingEncoding,
                            rng: random.Random) -> Chromosome:
    """Move a random subset to legal minimum local-energy proxy resources.

    This operator deliberately excludes resident-gap energy and predecessor-dependent
    reconfiguration ramps.  Its proxy is only a local direction heuristic; the formal
    RTA and full energy evaluator decide whether the generated mapping is useful.
    """
    if not encoding.local_energy_proxy_uj:
        raise ValueError("LLH5 requires an explicit formal power configuration")
    improvable = []
    lowest_by_index = {}
    for index, key in enumerate(encoding.node_keys):
        energy = encoding.local_energy_proxy_uj[key]
        best = min(energy.values())
        lowest = tuple(resource for resource in encoding.domains[key]
                       if energy[resource] == best)
        if energy[chromosome[index]] > best:
            improvable.append(index)
            lowest_by_index[index] = lowest
    if not improvable:
        return chromosome
    count = rng.randint(1, len(improvable))
    selected = rng.sample(improvable, count)
    result = list(chromosome)
    for index in selected:
        result[index] = rng.choice(lowest_by_index[index])
    output = tuple(result)
    encoding.validate(output)
    return output


OPERATORS = {
    "LLH1": llh1_legal_swap,
    "LLH2": llh2_legal_mutation,
    "LLH4": llh4_faster_resource,
    "LLH5": llh5_lower_local_energy,
}
REWARD_STRATEGIES = frozenset({"legacy", "feasible_energy_only"})


def qbit_positive_reward(strategy: str, *, legacy_improved: bool,
                         parent_rta_schedulable: bool,
                         child_rta_schedulable: bool,
                         parent_score: float | None,
                         child_score: float | None) -> bool:
    """Return only the reward bit; acceptance and incumbent rules stay separate."""
    strategy = str(strategy).lower()
    if strategy not in REWARD_STRATEGIES:
        raise ValueError(f"unsupported Q-bit reward strategy {strategy!r}")
    if strategy == "legacy":
        return bool(legacy_improved)
    return bool(parent_rta_schedulable and child_rta_schedulable
                and parent_score is not None and child_score is not None
                and child_score < parent_score)


class QBitHeuristicController:
    """Dependency-free variable-dimension form of research 1's Q-bit controller."""

    def __init__(self, heuristic_count: int, rng: random.Random):
        if heuristic_count <= 0:
            raise ValueError("heuristic_count must be positive")
        amplitude = 1.0 / math.sqrt(2.0)
        self.q_bits = [[amplitude, amplitude] for _ in range(heuristic_count)]
        self.rewards = [0.0] * heuristic_count
        self.usage = [0] * heuristic_count
        self.rng = rng

    def observe(self) -> list[int]:
        selected = [index for index, (_, beta) in enumerate(self.q_bits)
                    if self.rng.random() < beta * beta]
        if selected:
            return selected
        count = self.rng.randint(1, len(self.q_bits))
        return self.rng.sample(range(len(self.q_bits)), count)

    def choose(self, selected: Sequence[int]) -> int:
        weights = [self.q_bits[index][1] ** 2 for index in selected]
        return self.rng.choices(list(selected), weights=weights, k=1)[0]

    def probabilities(self, selected: Sequence[int]) -> tuple[float, ...]:
        selected = tuple(selected)
        weights = {index: self.q_bits[index][1] ** 2 for index in selected}
        total = sum(weights.values())
        return tuple(weights.get(index, 0.0) / total for index in range(len(self.q_bits)))

    def record(self, index: int, improved: bool) -> None:
        self.usage[index] += 1
        if improved:
            self.rewards[index] += 1.0

    def update(self, selected: Sequence[int], scale: float = 20.0) -> None:
        performance = [self.rewards[index] / (self.usage[index] + 1e-6)
                       for index in range(len(self.q_bits))]
        selected_values = [performance[index] for index in selected]
        average = sum(selected_values) / len(selected_values) if selected_values else 0.0
        spread = ((max(selected_values) - min(selected_values) + 1e-6)
                  if len(selected_values) > 1 else 1.0)
        for index in selected:
            if len(selected_values) > 1:
                angle = ((performance[index] - average) / (scale * spread)) * math.pi
            else:
                angle = ((performance[index] - self.rng.random()) / scale) * math.pi
            alpha, beta = self.q_bits[index]
            new_alpha = math.cos(angle) * alpha - math.sin(angle) * beta
            new_beta = math.sin(angle) * alpha + math.cos(angle) * beta
            norm = math.hypot(new_alpha, new_beta)
            self.q_bits[index] = [new_alpha / norm, new_beta / norm]
        self.rewards = [0.0] * len(self.q_bits)
        self.usage = [0] * len(self.q_bits)


@dataclass
class QHAGenerationStatistic:
    generation: int
    population_size: int
    generated_requests: int
    unique_new_candidates: int
    generated_duplicates: int
    internal_cache_reads: int
    cumulative_unique_candidates: int
    cumulative_generated_duplicates: int
    current_population_rta_feasible: int
    new_rta_feasible_candidates: int
    cumulative_rta_feasible_candidates: int
    first_feasible_generation: int | None
    first_feasible_unique_index: int | None
    qbit_updated: bool
    cumulative_qbit_updates: int
    current_best_score: float | None
    historical_best_score: float | None
    current_best_candidate: str | None
    historical_best_candidate: str | None
    average_distance_to_initial: float
    best_distance_to_initial: int | None
    population_average_pairwise_hamming: float
    best_first_found_generation: int | None
    best_first_found_unique_index: int | None
    cpu_gene_fraction: float
    fpga_gene_fraction: float
    llh1_selections: int
    llh2_selections: int
    llh1_selection_fraction: float
    llh2_selection_fraction: float
    llh4_selections: int
    llh4_selection_fraction: float
    llh5_selections: int
    llh5_selection_fraction: float
    operator_names: tuple[str, ...]
    qbit_observation_probabilities: dict[str, float]
    operator_selection_probabilities: dict[str, float]
    active_operator_names: tuple[str, ...]
    reward_strategy: str
    operator_calls: dict[str, int]
    operator_effective_mapping_changes: dict[str, int]
    cumulative_operator_calls: dict[str, int]
    cumulative_operator_effective_mapping_changes: dict[str, int]
    operator_feasible_score_improvements: dict[str, int]
    operator_feasibility_recoveries: dict[str, int]
    operator_infeasible_reward_improvements: dict[str, int]
    operator_qbit_positive_rewards: dict[str, int]
    cumulative_operator_feasible_score_improvements: dict[str, int]
    cumulative_operator_feasibility_recoveries: dict[str, int]
    cumulative_operator_infeasible_reward_improvements: dict[str, int]
    cumulative_operator_qbit_positive_rewards: dict[str, int]
    budget_fill_generation: bool = False
    npu_gene_fraction: float = 0.0


@dataclass
class QHAFixedMappingResult:
    encoding: FixedMappingEncoding
    records: tuple[CandidateRecord, ...]
    evaluated_candidate_count: int
    cache_hit_count: int
    rta_feasible_count: int
    status_counts: dict[str, int]
    best_provisional_candidate: str | None
    best_provisional_mapping: dict[NodeKey, int] | None
    best_provisional_upper_mw: float | None
    exact_incumbent_candidate: str | None
    exact_incumbent_mapping: dict[NodeKey, int] | None
    exact_incumbent_mw: float | None
    q_bits: tuple[tuple[float, float], ...]
    qbit_update_count: int = 0
    heuristic_selection_counts: tuple[int, ...] = ()
    operator_names: tuple[str, ...] = ()
    operator_selection_counts: dict[str, int] | None = None
    operator_effective_mapping_change_counts: dict[str, int] | None = None
    operator_qbit_positive_reward_counts: dict[str, int] | None = None
    final_operator_selection_probabilities: dict[str, float] | None = None
    final_qbit_observation_probabilities: dict[str, float] | None = None
    operator_selection_mode: str = "adaptive"
    reward_strategy: str = "legacy"
    operator_evaluation_results: tuple[dict, ...] = ()
    generation_statistics: tuple[QHAGenerationStatistic, ...] = ()
    generated_request_count: int = 0
    generated_duplicate_count: int = 0
    internal_cache_read_count: int = 0
    unique_budget: int | None = None
    stop_reason: str = "configured_iterations_completed"

    @property
    def has_exact_incumbent(self) -> bool:
        return self.exact_incumbent_candidate is not None


def _candidate_name(chromosome: Chromosome) -> str:
    digest = hashlib.sha256(",".join(map(str, chromosome)).encode("ascii")).hexdigest()[:12]
    return f"qha_{digest}"


def _provisional_key(record) -> tuple[float, float, str]:
    if not record.rta_schedulable or record.bounds is None:
        return (1.0, math.inf, record.candidate)
    return (0.0, float(record.bounds.intersection.upper_mw), record.candidate)


def search_fixed_mapping(
    hard_tasks,
    platform,
    capabilities,
    power,
    *,
    initial_mappings: Sequence[Mapping[NodeKey, int]] = (),
    seed: int = 0,
    population_size: int = 8,
    iterations: int = 10,
    phase_iterations: int = 5,
    elitism_ratio: float = 0.125,
    cache_dir: Path | None = None,
    event_stages: tuple[int, ...] = (),
    candidate_evaluator: Callable = evaluate_candidate,
    budget_runner: Callable = run_budgeted_search,
    candidate_score: Callable[[CandidateRecord], float] | None = None,
    max_unique_evaluations: int | None = None,
    max_candidate_requests: int | None = None,
    progress_callback: Callable[[QHAGenerationStatistic], None] | None = None,
    operator_names: Sequence[str] = ("LLH1", "LLH2"),
    operator_selection_mode: str = "adaptive",
    fixed_operator_probabilities: Mapping[str, float] | None = None,
    reward_strategy: str = "legacy",
) -> QHAFixedMappingResult:
    """Search fixed mappings; only an existing EXACT result becomes incumbent."""
    if population_size <= 0 or iterations < 0 or phase_iterations <= 0:
        raise ValueError("invalid QHA search size")
    if not 0.0 <= elitism_ratio < 1.0:
        raise ValueError("elitism_ratio must be in [0,1)")
    if max_unique_evaluations is not None and max_unique_evaluations <= 0:
        raise ValueError("max_unique_evaluations must be positive")
    if max_candidate_requests is not None and max_candidate_requests <= 0:
        raise ValueError("max_candidate_requests must be positive")
    operator_names = tuple(str(name).upper() for name in operator_names)
    if not operator_names or len(set(operator_names)) != len(operator_names):
        raise ValueError("operator_names must be a non-empty unique sequence")
    unknown = [name for name in operator_names if name not in OPERATORS]
    if unknown:
        raise ValueError(f"unsupported fixed-mapping operators {unknown}; LLH3 is not available")
    if operator_selection_mode not in {"adaptive", "fixed"}:
        raise ValueError("operator_selection_mode must be 'adaptive' or 'fixed'")
    reward_strategy = str(reward_strategy).lower()
    if reward_strategy not in REWARD_STRATEGIES:
        raise ValueError(f"reward_strategy must be one of {sorted(REWARD_STRATEGIES)}")
    if fixed_operator_probabilities is None:
        fixed_weights = tuple(1.0 / len(operator_names) for _ in operator_names)
    else:
        extra = set(fixed_operator_probabilities) - set(operator_names)
        if extra:
            raise ValueError(f"fixed probabilities mention inactive operators {sorted(extra)}")
        raw_weights = tuple(float(fixed_operator_probabilities.get(name, 0.0))
                            for name in operator_names)
        if any(not math.isfinite(value) or value < 0 for value in raw_weights):
            raise ValueError("fixed operator probabilities must be finite and non-negative")
        total = sum(raw_weights)
        if total <= 0:
            raise ValueError("fixed operator probabilities must have positive total weight")
        fixed_weights = tuple(value / total for value in raw_weights)
    encoding = FixedMappingEncoding(hard_tasks, platform, capabilities, power)
    rng = random.Random(seed)
    evaluation_cache: dict[Chromosome, CandidateRecord] = {}
    first_seen_generation: dict[Chromosome, int] = {}
    first_seen_unique_index: dict[Chromosome, int] = {}
    generated_requests = generated_duplicates = internal_reads = 0

    def record_key(record) -> tuple[float, float, str]:
        if not record.rta_schedulable:
            return (1.0, math.inf, record.candidate)
        if candidate_score is None:
            return _provisional_key(record)
        score = float(candidate_score(record))
        if not math.isfinite(score):
            return (1.0, math.inf, record.candidate)
        return (0.0, score, record.candidate)

    def request_candidate(chromosome: Chromosome, generation: int):
        """Request one generated chromosome; parent/cache reads never enter here."""
        nonlocal generated_requests, generated_duplicates
        if max_candidate_requests is not None and generated_requests >= max_candidate_requests:
            return None, "request_limit"
        generated_requests += 1
        if chromosome in evaluation_cache:
            generated_duplicates += 1
            return evaluation_cache[chromosome], "duplicate"
        if (max_unique_evaluations is not None
                and len(evaluation_cache) >= max_unique_evaluations):
            return None, "unique_budget"
        mapping = encoding.decode(chromosome)
        record = candidate_evaluator(
            _candidate_name(chromosome), mapping, hard_tasks, platform, capabilities, power)
        evaluation_cache[chromosome] = record
        first_seen_generation[chromosome] = generation
        first_seen_unique_index[chromosome] = len(evaluation_cache)
        return record, "unique"

    def finite_score(record) -> float | None:
        key = record_key(record)
        return None if not math.isfinite(key[1]) or key[0] else float(key[1])

    def hamming(left: Chromosome, right: Chromosome) -> int:
        return sum(a != b for a, b in zip(left, right))

    def average_pairwise(population: Sequence[Chromosome]) -> float:
        pairs = [hamming(population[i], population[j])
                 for i in range(len(population)) for j in range(i + 1, len(population))]
        return sum(pairs) / len(pairs) if pairs else 0.0

    population: list[Chromosome] = []
    initial_queue = []
    for mapping in initial_mappings:
        chromosome = encoding.encode(mapping)
        if chromosome not in initial_queue:
            initial_queue.append(chromosome)
    reference = initial_queue[0] if initial_queue else None
    initial_request_start = generated_requests
    initial_unique_start = len(evaluation_cache)
    initial_duplicate_start = generated_duplicates
    while len(population) < population_size:
        chromosome = (initial_queue.pop(0) if initial_queue
                      else encoding.random_chromosome(rng))
        if reference is None:
            reference = chromosome
        record, status = request_candidate(chromosome, 0)
        if record is not None:
            population.append(chromosome)
        elif evaluation_cache:
            population.append(next(iter(evaluation_cache)))
        else:
            raise RuntimeError("QHA request limit prevented initial population evaluation")
        if status == "request_limit" and len(population) < population_size:
            population.extend([population[0]] * (population_size - len(population)))
            break

    controller = QBitHeuristicController(len(operator_names), rng)
    operators = tuple(OPERATORS[name] for name in operator_names)
    if operator_selection_mode == "fixed":
        controller.q_bits = [[math.sqrt(max(0.0, 1.0-probability)), math.sqrt(probability)]
                             for probability in fixed_weights]
        selected = list(range(len(operator_names)))
    else:
        selected = controller.observe()
    qbit_updates = 0
    heuristic_selections = [0] * len(operator_names)
    effective_mapping_changes = [0] * len(operator_names)
    operator_evaluation_results: list[dict] = []
    generation_rows: list[QHAGenerationStatistic] = []
    cpu_ids = set(platform.cpu_ids())

    def population_summary(generation, *, request_start, unique_start, duplicate_start,
                           read_start, selection_start, effective_start,
                           qbit_updated, budget_fill):
        records = [evaluation_cache[chromosome] for chromosome in population]
        feasible_pairs = [(chromosome, record) for chromosome, record in zip(population, records)
                          if finite_score(record) is not None]
        current = (min(feasible_pairs, key=lambda row: record_key(row[1]))
                   if feasible_pairs else None)
        historical_pairs = [(chromosome, record) for chromosome, record in evaluation_cache.items()
                            if finite_score(record) is not None]
        historical = (min(historical_pairs, key=lambda row: record_key(row[1]))
                      if historical_pairs else None)
        feasible_all = [(chromosome, record) for chromosome, record in evaluation_cache.items()
                        if finite_score(record) is not None]
        first_feasible = (min(feasible_all, key=lambda row: first_seen_unique_index[row[0]])
                          if feasible_all else None)
        distances = [hamming(chromosome, reference) for chromosome in population]
        cpu_genes = sum(resource in cpu_ids for chromosome in population for resource in chromosome)
        total_genes = max(1, len(population) * len(encoding.node_keys))
        selected_counts = tuple(current-previous for current, previous in
                                zip(heuristic_selections, selection_start))
        effective_counts = tuple(current-previous for current, previous in
                                 zip(effective_mapping_changes, effective_start))
        selected_total = sum(selected_counts)
        probabilities = controller.probabilities(selected)
        by_name = lambda values: {name: values[index]
                                  for index, name in enumerate(operator_names)}
        def named_value(name, values):
            return values[operator_names.index(name)] if name in operator_names else 0
        generation_events = [event for event in operator_evaluation_results
                             if event["generation"] == generation]
        def event_counts(field, events):
            return {name: sum(event["operator"] == name and bool(event[field])
                              for event in events) for name in operator_names}
        row = QHAGenerationStatistic(
            generation=generation, population_size=len(population),
            generated_requests=generated_requests-request_start,
            unique_new_candidates=len(evaluation_cache)-unique_start,
            generated_duplicates=generated_duplicates-duplicate_start,
            internal_cache_reads=internal_reads-read_start,
            cumulative_unique_candidates=len(evaluation_cache),
            cumulative_generated_duplicates=generated_duplicates,
            current_population_rta_feasible=len(feasible_pairs),
            new_rta_feasible_candidates=sum(
                finite_score(record) is not None
                and first_seen_unique_index[chromosome] > unique_start
                for chromosome, record in evaluation_cache.items()),
            cumulative_rta_feasible_candidates=len(feasible_all),
            first_feasible_generation=(None if first_feasible is None else
                                       first_seen_generation[first_feasible[0]]),
            first_feasible_unique_index=(None if first_feasible is None else
                                         first_seen_unique_index[first_feasible[0]]),
            qbit_updated=qbit_updated, cumulative_qbit_updates=qbit_updates,
            current_best_score=None if current is None else finite_score(current[1]),
            historical_best_score=None if historical is None else finite_score(historical[1]),
            current_best_candidate=None if current is None else current[1].candidate,
            historical_best_candidate=None if historical is None else historical[1].candidate,
            average_distance_to_initial=sum(distances)/len(distances),
            best_distance_to_initial=(None if current is None else hamming(current[0], reference)),
            population_average_pairwise_hamming=average_pairwise(population),
            best_first_found_generation=(None if historical is None else
                                         first_seen_generation[historical[0]]),
            best_first_found_unique_index=(None if historical is None else
                                           first_seen_unique_index[historical[0]]),
            cpu_gene_fraction=cpu_genes/total_genes,
            fpga_gene_fraction=sum(resource in platform.rps for chromosome in population for resource in chromosome)/total_genes,
            npu_gene_fraction=sum(resource in platform.npus for chromosome in population for resource in chromosome)/total_genes,
            llh1_selections=named_value("LLH1", selected_counts),
            llh2_selections=named_value("LLH2", selected_counts),
            llh4_selections=named_value("LLH4", selected_counts),
            llh5_selections=named_value("LLH5", selected_counts),
            llh1_selection_fraction=(named_value("LLH1", selected_counts)/selected_total
                                     if selected_total else 0.0),
            llh2_selection_fraction=(named_value("LLH2", selected_counts)/selected_total
                                     if selected_total else 0.0),
            llh4_selection_fraction=(named_value("LLH4", selected_counts)/selected_total
                                     if selected_total else 0.0),
            llh5_selection_fraction=(named_value("LLH5", selected_counts)/selected_total
                                     if selected_total else 0.0),
            operator_names=operator_names,
            qbit_observation_probabilities=by_name(
                tuple(beta * beta for _, beta in controller.q_bits)),
            operator_selection_probabilities=by_name(probabilities),
            active_operator_names=tuple(operator_names[index] for index in selected),
            reward_strategy=reward_strategy,
            operator_calls=by_name(selected_counts),
            operator_effective_mapping_changes=by_name(effective_counts),
            cumulative_operator_calls=by_name(heuristic_selections),
            cumulative_operator_effective_mapping_changes=by_name(effective_mapping_changes),
            operator_feasible_score_improvements=event_counts(
                "feasible_score_improved", generation_events),
            operator_feasibility_recoveries=event_counts(
                "feasibility_recovery", generation_events),
            operator_infeasible_reward_improvements=event_counts(
                "infeasible_reward_improved", generation_events),
            operator_qbit_positive_rewards=event_counts(
                "qbit_positive_reward", generation_events),
            cumulative_operator_feasible_score_improvements=event_counts(
                "feasible_score_improved", operator_evaluation_results),
            cumulative_operator_feasibility_recoveries=event_counts(
                "feasibility_recovery", operator_evaluation_results),
            cumulative_operator_infeasible_reward_improvements=event_counts(
                "infeasible_reward_improved", operator_evaluation_results),
            cumulative_operator_qbit_positive_rewards=event_counts(
                "qbit_positive_reward", operator_evaluation_results),
            budget_fill_generation=budget_fill)
        generation_rows.append(row)
        if progress_callback is not None:
            progress_callback(row)

    population_summary(0, request_start=initial_request_start,
                       unique_start=initial_unique_start,
                       duplicate_start=initial_duplicate_start, read_start=0,
                       selection_start=tuple(heuristic_selections),
                       effective_start=tuple(effective_mapping_changes),
                       qbit_updated=False, budget_fill=False)
    iteration = 0
    stop_reason = "configured_iterations_completed"
    domain_size = math.prod(len(encoding.domains[key]) for key in encoding.node_keys)
    while True:
        target_reached = (max_unique_evaluations is not None
                          and len(evaluation_cache) >= max_unique_evaluations)
        request_limit = (max_candidate_requests is not None
                         and generated_requests >= max_candidate_requests)
        domain_exhausted = len(evaluation_cache) >= domain_size
        if target_reached:
            stop_reason = "unique_budget_reached"; break
        if request_limit:
            stop_reason = "maximum_candidate_requests_reached"; break
        if domain_exhausted:
            stop_reason = "search_space_exhausted"; break
        budget_fill = iteration >= iterations
        if budget_fill and max_unique_evaluations is None:
            stop_reason = "configured_iterations_completed"; break

        request_start = generated_requests; unique_start = len(evaluation_cache)
        duplicate_start = generated_duplicates; read_start = internal_reads
        selection_start = tuple(heuristic_selections)
        effective_start = tuple(effective_mapping_changes)
        qbit_updated = False
        if (operator_selection_mode == "adaptive" and iteration
                and iteration % phase_iterations == 0):
            controller.update(selected)
            qbit_updates += 1
            selected = controller.observe()
            qbit_updated = True
        parent_records = []
        for chromosome in population:
            internal_reads += 1
            parent_records.append(evaluation_cache[chromosome])
        elite_count = min(len(population), int(elitism_ratio * population_size))
        elite_indices = sorted(range(len(population)),
                               key=lambda index: record_key(parent_records[index]))[:elite_count]
        elites = [population[index] for index in elite_indices]
        offspring = []
        for chromosome, parent_record in zip(population, parent_records):
            operator_index = controller.choose(selected)
            operator_name = operator_names[operator_index]
            heuristic_selections[operator_index] += 1
            child = operators[operator_index](chromosome, encoding, rng)
            generated_child = child
            mapping_changed = child != chromosome
            if mapping_changed:
                effective_mapping_changes[operator_index] += 1
            child_record, status = request_candidate(child, iteration + 1)
            evaluated_record = child_record
            if child_record is None:
                child = chromosome; child_record = parent_record
            improved = record_key(child_record) < record_key(parent_record)
            parent_score = finite_score(parent_record)
            child_score = (None if evaluated_record is None else finite_score(evaluated_record))
            feasible_score_improved = (parent_score is not None and child_score is not None
                                       and child_score < parent_score)
            feasibility_recovery = parent_score is None and child_score is not None
            infeasible_reward_improved = (improved and child_score is None)
            positive_reward = qbit_positive_reward(
                reward_strategy, legacy_improved=improved,
                parent_rta_schedulable=bool(parent_record.rta_schedulable),
                child_rta_schedulable=(False if evaluated_record is None else
                                       bool(evaluated_record.rta_schedulable)),
                parent_score=parent_score, child_score=child_score)
            controller.record(operator_index, positive_reward)
            operator_evaluation_results.append({
                "generation": iteration + 1,
                "operator": operator_name,
                "parent_candidate": parent_record.candidate,
                "generated_candidate": _candidate_name(generated_child),
                "evaluated_candidate": (None if evaluated_record is None else
                                        evaluated_record.candidate),
                "mapping_changed": mapping_changed,
                "request_status": status,
                "new_unique_evaluation": status == "unique",
                "rta_schedulable": (None if evaluated_record is None else
                                    bool(evaluated_record.rta_schedulable)),
                "evaluation_status": (None if evaluated_record is None else
                                      evaluated_record.budget_status),
                "score_mw": (None if evaluated_record is None else
                             finite_score(evaluated_record)),
                "improved_parent_score": improved,
                "parent_rta_schedulable": bool(parent_record.rta_schedulable),
                "parent_score_mw": parent_score,
                "feasible_score_improved": feasible_score_improved,
                "feasibility_recovery": feasibility_recovery,
                "infeasible_reward_improved": infeasible_reward_improved,
                "qbit_positive_reward": positive_reward,
                "reward_strategy": reward_strategy,
            })
            offspring.append(child)
        population = elites + offspring[:population_size - elite_count]
        population_summary(iteration + 1, request_start=request_start,
                           unique_start=unique_start, duplicate_start=duplicate_start,
                           read_start=read_start, selection_start=selection_start,
                           effective_start=effective_start,
                           qbit_updated=qbit_updated, budget_fill=budget_fill)
        iteration += 1

    records = list(evaluation_cache.values())
    feasible = [record for record in records if record.rta_schedulable]
    provisional = min(feasible, key=record_key) if feasible else None

    budget_summary = {"exact_incumbent": None, "exact_incumbent_mw": None}
    if event_stages and feasible:
        if cache_dir is None:
            raise ValueError("cache_dir is required when event_stages are requested")
        budget_summary = budget_runner(feasible, platform, power, cache_dir, event_stages)
    exact_name = budget_summary.get("exact_incumbent")
    exact_record = next((record for record in feasible if record.candidate == exact_name), None)
    status_counts: dict[str, int] = {}
    for record in records:
        status = record.budget_status
        status_counts[status] = status_counts.get(status, 0) + 1
    return QHAFixedMappingResult(
        encoding=encoding,
        records=tuple(records),
        evaluated_candidate_count=len(records),
        cache_hit_count=generated_duplicates + internal_reads,
        rta_feasible_count=len(feasible),
        status_counts=status_counts,
        best_provisional_candidate=None if provisional is None else provisional.candidate,
        best_provisional_mapping=None if provisional is None else dict(provisional.mapping),
        best_provisional_upper_mw=(None if provisional is None else
            (provisional.bounds.intersection.upper_mw if provisional.bounds is not None
             else float(candidate_score(provisional)))),
        exact_incumbent_candidate=exact_name,
        exact_incumbent_mapping=None if exact_record is None else dict(exact_record.mapping),
        exact_incumbent_mw=budget_summary.get("exact_incumbent_mw"),
        q_bits=tuple(tuple(row) for row in controller.q_bits),
        qbit_update_count=qbit_updates,
        heuristic_selection_counts=tuple(heuristic_selections),
        operator_names=operator_names,
        operator_selection_counts={name: heuristic_selections[index]
                                   for index, name in enumerate(operator_names)},
        operator_effective_mapping_change_counts={name: effective_mapping_changes[index]
                                                  for index, name in enumerate(operator_names)},
        operator_qbit_positive_reward_counts={
            name: sum(event["operator"] == name and event["qbit_positive_reward"]
                      for event in operator_evaluation_results)
            for name in operator_names},
        final_operator_selection_probabilities={name: controller.probabilities(selected)[index]
                                                for index, name in enumerate(operator_names)},
        final_qbit_observation_probabilities={name: controller.q_bits[index][1] ** 2
                                              for index, name in enumerate(operator_names)},
        operator_selection_mode=operator_selection_mode,
        reward_strategy=reward_strategy,
        operator_evaluation_results=tuple(operator_evaluation_results),
        generation_statistics=tuple(generation_rows),
        generated_request_count=generated_requests,
        generated_duplicate_count=generated_duplicates,
        internal_cache_read_count=internal_reads,
        unique_budget=max_unique_evaluations,
        stop_reason=stop_reason,
    )

