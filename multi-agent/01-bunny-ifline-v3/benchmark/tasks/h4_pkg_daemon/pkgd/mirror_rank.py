"""Deterministic mirror ordering from recent latency and failure samples."""

from __future__ import annotations

from dataclasses import dataclass
from typing import Iterable


@dataclass(frozen=True)
class MirrorSample:
    url: str
    latency_ms: float = 0.0
    failures: int = 0
    successes: int = 0
    weight: float = 1.0


@dataclass(frozen=True)
class RankedMirror:
    url: str
    score: float
    rank: int


def failure_rate(sample: MirrorSample) -> float:
    total = sample.failures + sample.successes
    if total <= 0:
        return 0.0
    return sample.failures / total


def score_sample(sample: MirrorSample) -> float:
    latency_penalty = min(1000.0, max(0.0, sample.latency_ms)) / 1000.0
    failure_penalty = failure_rate(sample) * 4.0
    confidence = 1.0 + min(20, sample.successes) * 0.05
    weight = max(0.01, sample.weight)
    return confidence * weight / (1.0 + latency_penalty + failure_penalty)


def rank_mirrors(samples: Iterable[MirrorSample]) -> list[RankedMirror]:
    unique: dict[str, MirrorSample] = {}
    for sample in samples:
        unique[sample.url] = sample
    ordered = sorted(
        unique.values(),
        key=lambda sample: (-score_sample(sample), sample.url),
    )
    return [
        RankedMirror(sample.url, score_sample(sample), index)
        for index, sample in enumerate(ordered, start=1)
    ]


def select_mirrors(samples: Iterable[MirrorSample], limit: int = 3) -> tuple[str, ...]:
    if limit <= 0:
        return ()
    return tuple(item.url for item in rank_mirrors(samples)[:limit])


def summarize(samples: Iterable[MirrorSample]) -> dict[str, float]:
    values = list(samples)
    if not values:
        return {"count": 0.0, "mean_latency_ms": 0.0, "mean_failure_rate": 0.0}
    return {
        "count": float(len(values)),
        "mean_latency_ms": sum(item.latency_ms for item in values) / len(values),
        "mean_failure_rate": sum(failure_rate(item) for item in values) / len(values),
    }
