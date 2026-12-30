"""Naive O(N^2) + O(N*M) baseline implementation for o1_py_spatial_join."""

from __future__ import annotations

import math

from contract import (
    AnalyticsResult,
    CHECKSUM_MASK,
    CHECKSUM_MUL_A,
    CHECKSUM_MUL_B,
    Entity,
    Query,
    QueryResult,
)


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    """Compute circle-query aggregates and cross-group entity collision metrics."""
    hypot = math.hypot
    n = len(entities)

    query_results: list[QueryResult] = []
    for qx, qy, qr, min_gid, max_gid in queries:
        count = 0
        mass_sum = 0.0
        best_score = float("inf")
        best_eid = -1
        for eid, x, y, r, mass, gid in entities:
            if min_gid <= gid <= max_gid:
                dist = hypot(x - qx, y - qy)
                if dist <= r + qr:
                    count += 1
                    mass_sum += mass
                    score = dist - r
                    if score < best_score or (score == best_score and eid < best_eid):
                        best_score = score
                        best_eid = eid
        query_results.append((count, round(mass_sum, 6), best_eid))

    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0
    for i in range(n):
        eid_i, xi, yi, ri, mi, gi = entities[i]
        for j in range(i + 1, n):
            eid_j, xj, yj, rj, mj, gj = entities[j]
            if gi != gj:
                dist = hypot(xi - xj, yi - yj)
                if dist <= ri + rj:
                    pair_count += 1
                    pair_energy += (mi * mj) / (1.0 + dist)
                    if eid_i < eid_j:
                        a, b = eid_i, eid_j
                    else:
                        a, b = eid_j, eid_i
                    pair_checksum ^= (
                        (a * CHECKSUM_MUL_A) ^ (b * CHECKSUM_MUL_B)
                    ) & CHECKSUM_MASK

    return {
        "query_results": query_results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum,
    }
