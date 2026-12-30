"""Adaptive radius-layer + Y-strip / X-bisect spatial join for o1_py_spatial_join."""

from __future__ import annotations

import math
from bisect import bisect_left, bisect_right
from operator import itemgetter

# Python >= 3.12 supports a step count for math.nextafter (keyword-only).
_HAS_STEPS = False
try:
    math.nextafter(0.0, math.inf, steps=2)
    _HAS_STEPS = True
except TypeError:  # pragma: no cover - older runtime
    _HAS_STEPS = False

from contract import (
    AnalyticsResult,
    CHECKSUM_MASK,
    CHECKSUM_MUL_A,
    CHECKSUM_MUL_B,
    Entity,
    Query,
    QueryResult,
)


def _naive(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    """Reference O(N^2) + O(N*M) baseline."""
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


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    """Compute circle-query aggregates and cross-group entity collision metrics."""
    n = len(entities)
    if n <= 64:
        return _naive(entities, queries)

    isfinite = math.isfinite
    rmax = 0.0
    for eid, x, y, r, mass, gid in entities:
        if not (isfinite(x) and isfinite(y) and isfinite(r) and isfinite(mass)):
            return _naive(entities, queries)
        if r > rmax:
            rmax = r
    for qx, qy, qr, g0, g1 in queries:
        if not (isfinite(qx) and isfinite(qy) and isfinite(qr)):
            return _naive(entities, queries)

    bl = bisect_left
    br = bisect_right
    hypot = math.hypot
    bump = math.nextafter
    inf = math.inf
    isqrt = math.isqrt
    if _HAS_STEPS:
        _B2 = lambda z: bump(z, inf, steps=2)
    else:
        _B2 = lambda z: bump(bump(z, inf), inf)
    mul_a = CHECKSUM_MUL_A
    mul_b = CHECKSUM_MUL_B

    # ---- build adaptive multi-level index ----
    kr = itemgetter(3)
    k80 = 4 * n // 5
    big = 0
    for e in entities:
        if 1.5 * e[3] >= rmax:
            big += 1
    if big >= n - k80:
        # When >= 20% of entities satisfy 1.5*r >= rmax the layering loop
        # provably yields a single level; skip the radius sort.
        raw_levels = [(sorted(entities, key=itemgetter(2)), rmax)]
    else:
        pending = sorted(entities, key=kr)
        raw_levels = []
        while pending:
            cnt = len(pending)
            if len(raw_levels) < 2 and cnt > 32:
                cutoff = 1.5 * pending[4 * cnt // 5][3]
                j = br(pending, cutoff, key=kr)
            else:
                j = cnt

            part, pending = pending[:j], pending[j:]
            raw_levels.append((part, part[-1][3]))

    levels = []
    for part, R in raw_levels:
        if big < n - k80:
            part.sort(key=itemgetter(2))
        width = max(16, 2 * isqrt(len(part)))

        ylo = []
        yhi = []
        rows = []

        kx = itemgetter(1)
        for p in range(0, len(part), width):
            chunk = part[p:p + width]
            ylo.append(chunk[0][2])
            yhi.append(chunk[-1][2])

            chunk.sort(key=kx)
            xs = [e[1] for e in chunk]
            rows.append((xs, chunk))

        levels.append((R, ylo, yhi, rows))

    # ---- queries ----
    query_results: list[QueryResult] = []
    append_result = query_results.append

    for qx, qy, qr, g0, g1 in queries:
        count = 0
        mass_sum = 0.0
        best_score = inf
        best_eid = -1

        if g0 <= g1:
            for R, ylo, yhi, rows in levels:
                t = _B2(qr + R)
                xl = qx - t
                xr = qx + t

                yb = qy - t
                yt = qy + t
                a = bl(yhi, yb)
                b = br(ylo, yt, a)

                for xs, records in rows[a:b]:
                    l = bl(xs, xl)
                    h = br(xs, xr, l)
                    if l == h:
                        continue

                    segment = (
                        records if l == 0 and h == len(records) else records[l:h]
                    )
                    for rec in segment:
                        if g0 <= rec[5] <= g1 and yb <= rec[2] <= yt:
                            d = hypot(rec[1] - qx, rec[2] - qy)
                            r = rec[3]
                            if d <= r + qr:
                                count += 1
                                mass_sum += rec[4]
                                score = d - r
                                eid = rec[0]
                                if (score < best_score or
                                        (score == best_score and eid < best_eid)):
                                    best_score = score
                                    best_eid = eid

        if count:
            append_result((count, round(mass_sum, 6), best_eid))
        else:
            append_result((0, 0.0, -1))

    # ---- entity collisions: single-direction, no duplicates ----
    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0

    first_gid = entities[0][5]
    all_same_gid = True
    for e in entities:
        if e[5] != first_gid:
            all_same_gid = False
            break

    if not all_same_gid:
        nlevels = len(levels)
        for ti, (R, ylo, yhi, rows) in enumerate(levels):
            nr = len(rows)

            for si in range(ti, nlevels):
                same_level = si == ti
                source_rows = levels[si][3]

                for b, (src_xs, src) in enumerate(source_rows):
                    src_len = len(src)
                    for i, (u, x, y, r, m, g) in enumerate(src):
                        t = _B2(r + R)
                        xl = x - t
                        xr = x + t
                        top = y + t
                        bottom = y - t

                        if same_level:
                            j = i + 1
                            while j < src_len:
                                rec = src[j]
                                j += 1
                                X = rec[1]
                                if X > xr:
                                    break
                                if g != rec[5] and bottom <= rec[2] <= top:
                                    d = hypot(x - X, y - rec[2])
                                    if d <= r + rec[3]:
                                        pair_count += 1
                                        pair_energy += (m * rec[4]) / (1.0 + d)
                                        v = rec[0]
                                        if u < v:
                                            pair_checksum ^= (u * mul_a) ^ (v * mul_b)
                                        else:
                                            pair_checksum ^= (v * mul_a) ^ (u * mul_b)
                            k = b + 1
                        else:
                            k = bl(yhi, bottom)

                        while k < nr and ylo[k] <= top:
                            xs, dst = rows[k]
                            k += 1

                            l = bl(xs, xl)
                            h = br(xs, xr, l)
                            if l == h:
                                continue

                            for rec in dst[l:h]:
                                if g != rec[5] and bottom <= rec[2] <= top:
                                    d = hypot(x - rec[1], y - rec[2])
                                    if d <= r + rec[3]:
                                        pair_count += 1
                                        pair_energy += (m * rec[4]) / (1.0 + d)
                                        v = rec[0]
                                        if u < v:
                                            pair_checksum ^= (u * mul_a) ^ (v * mul_b)
                                        else:
                                            pair_checksum ^= (v * mul_a) ^ (u * mul_b)

    return {
        "query_results": query_results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum & CHECKSUM_MASK,
    }
