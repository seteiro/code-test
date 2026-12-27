"""Thread-safe in-process counters and latency summaries."""

from __future__ import annotations

import time
from collections import defaultdict
from contextlib import contextmanager
from threading import Lock
from typing import Iterator


class Telemetry:
    def __init__(self) -> None:
        self._lock = Lock()
        self._counters: dict[str, int] = defaultdict(int)
        self._timings: dict[str, list[float]] = defaultdict(list)

    def increment(self, name: str, amount: int = 1) -> None:
        with self._lock:
            self._counters[name] += amount

    def set(self, name: str, value: int) -> None:
        with self._lock:
            self._counters[name] = value

    def value(self, name: str) -> int:
        with self._lock:
            return self._counters.get(name, 0)

    def observe(self, name: str, seconds: float) -> None:
        with self._lock:
            self._timings[name].append(max(0.0, seconds))

    @contextmanager
    def measure(self, name: str) -> Iterator[None]:
        started = time.monotonic()
        try:
            yield
        finally:
            self.observe(name, time.monotonic() - started)

    def snapshot(self) -> dict[str, object]:
        with self._lock:
            counters = dict(sorted(self._counters.items()))
            timings: dict[str, dict[str, float]] = {}
            for name, values in sorted(self._timings.items()):
                if not values:
                    continue
                ordered = sorted(values)
                middle = len(ordered) // 2
                median = ordered[middle]
                if len(ordered) % 2 == 0:
                    median = (ordered[middle - 1] + ordered[middle]) / 2.0
                timings[name] = {
                    "count": float(len(values)),
                    "mean": sum(values) / len(values),
                    "max": max(values),
                    "p95": ordered[min(len(ordered) - 1, int(len(ordered) * 0.95))],
                    "median": median,
                }
            return {"counters": counters, "timings": timings}

    def reset(self) -> None:
        with self._lock:
            self._counters.clear()
            self._timings.clear()
