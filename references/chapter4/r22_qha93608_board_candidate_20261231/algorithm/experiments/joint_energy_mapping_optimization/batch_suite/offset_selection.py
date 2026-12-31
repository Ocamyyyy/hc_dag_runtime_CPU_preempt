"""Deterministic Offset scenario generation over the formal [0,T_i) domain."""
from __future__ import annotations

import random
from dataclasses import asdict, dataclass
from enum import Enum
from math import floor

from experiments.crt_offset_equivalence import offset_signature


class OffsetStrategy(str, Enum):
    SYNCHRONOUS = "SYNCHRONOUS"
    RANDOM = "RANDOM"
    STRATIFIED = "STRATIFIED"
    MIXED = "MIXED"


@dataclass(frozen=True)
class OffsetScenario:
    name: str
    split: str
    offsets: tuple[int, ...]
    generation_seed: int
    category: str
    crt_signature: tuple[int, ...] | None = None

    def payload(self) -> dict:
        return asdict(self)


def _validate_periods(periods) -> tuple[int, ...]:
    values = tuple(int(period) for period in periods)
    if not values or any(period <= 0 for period in values):
        raise ValueError("periods must be non-empty positive integers")
    return values


def _random_vector(periods, rng):
    return tuple(rng.randrange(period) for period in periods)


def _stratified_vector(periods, index, count, rng):
    result = []
    for task_index, period in enumerate(periods):
        stratum = (index + task_index) % count
        low = floor(stratum * period / count)
        high = max(low + 1, floor((stratum + 1) * period / count))
        result.append(rng.randrange(low, min(high, period)))
    return tuple(result)


def _mixed_vectors(periods, count, rng):
    candidates = []
    if count:
        candidates.append((tuple(0 for _ in periods), "synchronous"))
    if len(candidates) < count:
        anchor = rng.random() * 0.25
        candidates.append((tuple(min(period - 1, int((anchor + .01 * index) * period))
                                 for index, period in enumerate(periods)), "clustered"))
    if len(candidates) < count:
        n = len(periods)
        candidates.append((tuple(int(((index + .5) / n % 1.0) * period)
                                 for index, period in enumerate(periods)), "dispersed"))
    while len(candidates) < count:
        candidates.append((_random_vector(periods, rng), "fixed_random"))
    return candidates


def _generate_split(periods, strategy, count, seed, split, forbidden, crt_diagnostic):
    if count < 0:
        raise ValueError("Offset scenario count cannot be negative")
    if strategy is OffsetStrategy.SYNCHRONOUS and count > 1:
        raise ValueError("SYNCHRONOUS has only one unique Offset vector")
    rng = random.Random(seed)
    raw = []
    if strategy is OffsetStrategy.SYNCHRONOUS:
        raw = [(tuple(0 for _ in periods), "synchronous")] if count else []
    elif strategy is OffsetStrategy.RANDOM:
        raw = [(_random_vector(periods, rng), "uniform_random") for _ in range(count)]
    elif strategy is OffsetStrategy.STRATIFIED:
        raw = [(_stratified_vector(periods, index, count, rng), "stratified")
               for index in range(count)]
    else:
        raw = _mixed_vectors(periods, count, rng)

    output = []; used = set(forbidden); attempts = 0
    for vector, category in raw:
        candidate = vector
        while candidate in used:
            attempts += 1
            if attempts > max(1000, count * 100):
                raise ValueError("Offset domain is too small for disjoint unique scenarios")
            candidate = _random_vector(periods, rng)
            category = "deduplicated_random"
        if any(offset < 0 or offset >= period for offset, period in zip(candidate, periods)):
            raise AssertionError("generated Offset escaped [0,T_i)")
        used.add(candidate)
        output.append(OffsetScenario(
            name=f"{split}_{len(output):02d}", split=split, offsets=candidate,
            generation_seed=seed, category=category,
            crt_signature=(offset_signature(candidate, periods) if crt_diagnostic else None)))
    return output


def generate_offset_scenarios(periods, *, strategy: OffsetStrategy | str = OffsetStrategy.MIXED,
                              train_count: int = 8, validation_count: int = 8,
                              train_seed: int, validation_seed: int,
                              crt_diagnostic: bool = False):
    """Generate disjoint training/validation scenarios without enumerating H."""
    periods = _validate_periods(periods)
    strategy = OffsetStrategy(strategy)
    train = _generate_split(periods, strategy, train_count, train_seed, "train", set(),
                            crt_diagnostic)
    validation = _generate_split(
        periods, strategy, validation_count, validation_seed, "validation",
        {row.offsets for row in train}, crt_diagnostic)
    return tuple(train), tuple(validation)

