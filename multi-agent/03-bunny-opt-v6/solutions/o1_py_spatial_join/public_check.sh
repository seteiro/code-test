#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PY_BIN="${PY_BIN:-python3}"

"${PY_BIN}" - "${SCRIPT_DIR}" <<'PY'
import math
import random
import sys
import time

sys.path.insert(0, sys.argv[1])
import solution  # noqa: E402


def oracle(entities, queries):
    hypot = math.hypot
    n = len(entities)
    qres = []
    for qx, qy, qr, min_gid, max_gid in queries:
        cnt = 0
        msum = 0.0
        best_score = float("inf")
        best_eid = -1
        for eid, x, y, r, mass, gid in entities:
            if min_gid <= gid <= max_gid:
                d = hypot(x - qx, y - qy)
                if d <= r + qr:
                    cnt += 1
                    msum += mass
                    score = d - r
                    if score < best_score or (score == best_score and eid < best_eid):
                        best_score = score
                        best_eid = eid
        qres.append((cnt, round(msum, 6), best_eid))

    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0
    for i in range(n):
        eid_i, xi, yi, ri, mi, gi = entities[i]
        for j in range(i + 1, n):
            eid_j, xj, yj, rj, mj, gj = entities[j]
            if gi != gj:
                d = hypot(xi - xj, yi - yj)
                if d <= ri + rj:
                    pair_count += 1
                    pair_energy += (mi * mj) / (1.0 + d)
                    a, b = (eid_i, eid_j) if eid_i < eid_j else (eid_j, eid_i)
                    pair_checksum ^= ((a * 1000003) ^ (b * 9176)) & 0xFFFFFFFFFFFFFFFF

    return {
        "query_results": qres,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum,
    }


def check_close(a, b, rel=1e-4, abs_tol=1e-5):
    return abs(a - b) <= max(abs_tol, rel * max(abs(a), abs(b)))


def verify(name, entities, queries):
    expected = oracle(entities, queries)
    t0 = time.perf_counter()
    got = solution.run_spatial_analytics(list(entities), list(queries))
    dt_ms = (time.perf_counter() - t0) * 1000.0

    assert isinstance(got, dict), f"{name}: result must be dict"
    assert got["pair_count"] == expected["pair_count"], (
        f"{name}: pair_count {got['pair_count']} != {expected['pair_count']}"
    )
    assert got["pair_checksum"] == expected["pair_checksum"], (
        f"{name}: pair_checksum {got['pair_checksum']} != {expected['pair_checksum']}"
    )
    assert check_close(got["pair_energy"], expected["pair_energy"]), (
        f"{name}: pair_energy {got['pair_energy']} != {expected['pair_energy']}"
    )
    assert len(got["query_results"]) == len(expected["query_results"]), (
        f"{name}: query_results length mismatch"
    )
    for idx, (gq, eq) in enumerate(zip(got["query_results"], expected["query_results"])):
        assert gq[0] == eq[0] and gq[2] == eq[2] and check_close(gq[1], eq[1]), (
            f"{name}: query[{idx}] {gq} != {eq}"
        )
    print(f"[public] {name}: OK ({dt_ms:.2f} ms)")


# 1. Edge cases: empty, exact tie-break, zero-radius, exact 3-4-5 boundary touch
verify("empty", [], [(0.0, 0.0, 10.0, 0, 5)])
edge_entities = [
    (20, 0.0, 0.0, 1.0, 2.0, 0),
    (10, 0.0, 0.0, 1.0, 3.0, 1),  # exact tie with eid=20, different group
    (30, 3.0, 4.0, 4.0, 5.0, 2),  # exact 3-4-5 touch with (0,0,r=1.0)
    (40, 10.0, 10.0, 0.0, 1.5, 0),
    (41, 10.0, 10.0, 0.0, 2.5, 1),  # zero-radius coincident pair
]
edge_queries = [
    (0.0, 0.0, 2.0, 0, 1),       # tie -> closest_eid must be 10
    (10.0, 10.0, 0.0, 0, 1),     # zero-radius query -> hits 40, 41 -> closest 40
    (0.0, 0.0, 1e6, 0, 2),       # giant query
    (0.0, 0.0, 5.0, 5, 6),       # no matching gid
]
verify("edge_cases", edge_entities, edge_queries)

# 2. Small public random smoke test
rng = random.Random(12345)
pub_entities = [
    (i * 2 + 1, rng.uniform(0.0, 200.0), rng.uniform(0.0, 200.0),
     rng.uniform(0.5, 6.0) if rng.random() < 0.9 else rng.uniform(12.0, 25.0),
     rng.uniform(0.5, 10.0), rng.randrange(8))
    for i in range(320)
]
pub_queries = []
for _ in range(160):
    g0 = rng.randrange(8)
    g1 = min(7, g0 + rng.randrange(4))
    pub_queries.append((rng.uniform(0.0, 200.0), rng.uniform(0.0, 200.0), rng.uniform(3.0, 25.0), g0, g1))
verify("public_smoke_320x160", pub_entities, pub_queries)

print("PUBLIC_CHECK_OK")
PY
