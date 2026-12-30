"""Locked contract for o1_py_spatial_join. DO NOT MODIFY."""

from __future__ import annotations

from typing import TypedDict

# Entity tuple: (eid, x, y, r, mass, gid)
Entity = tuple[int, float, float, float, float, int]

# Query tuple: (qx, qy, qr, min_gid, max_gid)
Query = tuple[float, float, float, int, int]

# QueryResult tuple: (count, round(mass_sum, 6), closest_eid)
QueryResult = tuple[int, float, int]


class AnalyticsResult(TypedDict):
    query_results: list[QueryResult]
    pair_count: int
    pair_energy: float
    pair_checksum: int


CHECKSUM_MUL_A: int = 1000003
CHECKSUM_MUL_B: int = 9176
CHECKSUM_MASK: int = 0xFFFFFFFFFFFFFFFF


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    """Signature stub for the spatial analytics entry point.

    Implementations live in solution.py and must conform to this exact signature
    and return schema.
    """
    raise NotImplementedError("Implement run_spatial_analytics in solution.py")
