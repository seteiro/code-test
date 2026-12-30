"""Radius-layered grid spatial analytics for o1_py_spatial_join.

Pipeline
--------
1. Flatten entities into SoA (radius-sorted via C-level ``sorted``+``zip``).
2. Split into <= 6 contiguous radius layers (``r <= 2 * r_min``).
3. Per layer one fine grid (cell = 2*rmax, stores entity indices, used for
   same-layer pairs) and one coarse grid (cell = 16*rmax = 8 * fine cell, keys
   derived from the fine key by ``>> 3``; stores x-sorted records + parallel x
   list for bisect slicing).
4. Queries: per layer coarse-grid bbox scan with x-slice + |dy| prefilter,
   1x1-cell fast path, linear fallback for giant queries.
5. Same-layer pairs: half-neighbourhood on the fine grid (self cell j>i plus
   E/S/SE/SW), all via SoA indexing with precomputed checksum keys and
   eps-inflated radii (2 multiplications per prefilter instead of 3).
6. Cross-layer pairs (a < b): every entity of the *smaller* layer performs a
   disc scan of the other layer's coarse grid with R = r_entity + rmax_other,
   so candidates are output-sensitive.  Each unordered pair is still tested
   exactly once.
"""

from __future__ import annotations

import math
from bisect import bisect_left, bisect_right
from operator import itemgetter

from contract import (
    AnalyticsResult,
    CHECKSUM_MASK,
    CHECKSUM_MUL_A,
    CHECKSUM_MUL_B,
    Entity,
    Query,
    QueryResult,
)

_EPS = 1.0 + 1e-9
_RE = 1.0 + 1e-9
_OFF = 1 << 20
_COFF = _OFF >> 3  # coarse-grid origin: coarse index of fine idx 0
_MW = 1 << 39
_MAX_LAYERS = 6
_SHIFT = 3  # coarse cell = 8 * fine cell


def _layer_ranges(rs: list[float], n: int):
    """Return ``(start, stop, rmax)`` for each contiguous radius layer."""
    min_layer = max(8, n // 25)
    cuts: list[list[int]] = []
    i = 0
    while i < n:
        r0 = rs[i]
        limit = r0 + r0
        j = i + 1
        while j < n and rs[j] <= limit:
            j += 1
        if n - j < min_layer:
            j = n
        cuts.append([i, j])
        i = j
    while len(cuts) > _MAX_LAYERS:
        cuts[-2][1] = cuts[-1][1]
        cuts.pop()
    return [(a, b, rs[b - 1]) for a, b in cuts]


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    hypot = math.hypot
    floor = math.floor
    n = len(entities)
    m_queries = len(queries)

    if n == 0:
        return {
            "query_results": [(0, 0.0, -1) for _ in range(m_queries)],
            "pair_count": 0,
            "pair_energy": 0.0,
            "pair_checksum": 0,
        }

    # ---- flatten (C-level transpose of radius-sorted tuples) -----------
    ents = sorted(entities, key=itemgetter(3))
    le, lx, ly, lr, lm, lg = [list(col) for col in zip(*ents)]
    mul_a = CHECKSUM_MUL_A
    mul_b = CHECKSUM_MUL_B
    mask = CHECKSUM_MASK
    ka = [e * mul_a for e in le]
    kb = [e * mul_b for e in le]
    re = [r * _RE for r in lr]  # eps-inflated radius for 2-mul prefilter

    ranges = _layer_ranges(lr, n)
    n_layers = len(ranges)
    layer_rmax = [rm for _, _, rm in ranges]
    layer_size = [b - a for a, b, _ in ranges]

    # ---- per-layer cell sizes -------------------------------------------
    fine_inv: list[float] = []
    coarse_inv: list[float] = []
    for a, b, rmax in ranges:
        xs_l = lx[a:b]
        ys_l = ly[a:b]
        span = max(xs_l) - min(xs_l)
        sy = max(ys_l) - min(ys_l)
        if sy > span:
            span = sy
        if span <= 0.0:
            span = 1.0
        cf = 2.0 * rmax * _RE
        tiny = 1e-6 * span
        if cf < tiny:
            cf = tiny
        inv = 1.0 / cf
        fine_inv.append(inv)
        coarse_inv.append(inv * 0.125)  # exactly (1/cf)/8

    # ---- build fine (index buckets) and coarse (x-sorted records) grids -
    fine: list[dict[int, list[int]]] = []
    coarse: list[dict[int, tuple]] = []
    for li in range(n_layers):
        a, b, _ = ranges[li]
        inv_f = fine_inv[li]
        fg: dict[int, list[int]] = {}
        cg: dict[int, list] = {}
        fg_get = fg.get
        cg_get = cg.get
        for pos in range(a, b):
            x = lx[pos]
            y = ly[pos]
            kx = floor(x * inv_f) + _OFF
            ky = floor(y * inv_f) + _OFF
            key = kx * _MW + ky
            bucket = fg_get(key)
            if bucket is None:
                fg[key] = [pos]
            else:
                bucket.append(pos)
            ckey = (kx >> _SHIFT) * _MW + (ky >> _SHIFT)
            bucket = cg_get(ckey)
            rec = (x, y, lr[pos], lm[pos], le[pos], lg[pos])
            if bucket is None:
                cg[ckey] = [rec]
            else:
                bucket.append(rec)
        for ckey, cell in cg.items():
            cell.sort()
            cg[ckey] = (cell, [rec[0] for rec in cell])
        fine.append(fg)
        coarse.append(cg)

    # ---- queries ---------------------------------------------------------
    query_results: list[QueryResult] = []
    if m_queries:
        layers = [
            (
                layer_rmax[li] * _RE,
                coarse_inv[li],
                coarse[li],
                ranges[li][0],
                ranges[li][1],
                4 * layer_size[li],
            )
            for li in range(n_layers)
        ]
        inf = math.inf
        for qx, qy, qr, lo, hi in queries:
            count = 0
            mass_sum = 0.0
            best_score = inf
            best_eid = -1
            for rmax_e, inv_c, cg, a, b, lim in layers:
                R = qr + rmax_e
                T2 = R * R * _EPS
                xlo = qx - R
                xhi = qx + R
                cx0 = floor(xlo * inv_c)
                cx1 = floor(xhi * inv_c)
                cy0 = floor((qy - R) * inv_c)
                cy1 = floor((qy + R) * inv_c)
                if (cx1 - cx0 + 1) * (cy1 - cy0 + 1) > lim:
                    # giant query: linear scan of the layer
                    for pos in range(a, b):
                        if lo <= lg[pos] <= hi:
                            dx = lx[pos] - qx
                            dy = ly[pos] - qy
                            if dx * dx + dy * dy <= T2:
                                dist = hypot(dx, dy)
                                r = lr[pos]
                                if dist <= r + qr:
                                    count += 1
                                    mass_sum += lm[pos]
                                    score = dist - r
                                    eid = le[pos]
                                    if score < best_score or (
                                        score == best_score and eid < best_eid
                                    ):
                                        best_score = score
                                        best_eid = eid
                    continue
                if cx0 == cx1 and cy0 == cy1:
                    cell = cg.get((cx0 + _COFF) * _MW + cy0 + _COFF)
                    cells = (cell,) if cell is not None else ()
                    for recs, xs in cells:
                        i0 = bisect_left(xs, xlo)
                        i1 = bisect_right(xs, xhi)
                        for x, y, r, mass, eid, g in recs[i0:i1]:
                            if lo <= g <= hi:
                                dy = y - qy
                                if -R <= dy <= R:
                                    dx = x - qx
                                    if dx * dx + dy * dy <= T2:
                                        dist = hypot(dx, dy)
                                        if dist <= r + qr:
                                            count += 1
                                            mass_sum += mass
                                            score = dist - r
                                            if score < best_score or (
                                                score == best_score and eid < best_eid
                                            ):
                                                best_score = score
                                                best_eid = eid
                    continue
                cells = []
                cells_append = cells.append
                cg_get = cg.get
                coff = _COFF
                for cx in range(cx0, cx1 + 1):
                    base = (cx + coff) * _MW + coff
                    for cy in range(cy0, cy1 + 1):
                        cell = cg_get(base + cy)
                        if cell is not None:
                            cells_append(cell)
                for recs, xs in cells:
                    i0 = bisect_left(xs, xlo)
                    i1 = bisect_right(xs, xhi)
                    for x, y, r, mass, eid, g in recs[i0:i1]:
                        if lo <= g <= hi:
                            dy = y - qy
                            if -R <= dy <= R:
                                dx = x - qx
                                if dx * dx + dy * dy <= T2:
                                    dist = hypot(dx, dy)
                                    if dist <= r + qr:
                                        count += 1
                                        mass_sum += mass
                                        score = dist - r
                                        if score < best_score or (
                                            score == best_score and eid < best_eid
                                        ):
                                            best_score = score
                                            best_eid = eid
            query_results.append((count, round(mass_sum, 6), best_eid))

    # ---- same-layer pairs (fine grid, half neighbourhood, SoA) ----------
    pair_count = 0
    pair_energy = 0.0
    checksum = 0
    for li in range(n_layers):
        fg = fine[li]
        fg_get = fg.get
        for key, cell in fg.items():
            nc = len(cell)
            for ii in range(nc):
                i = cell[ii]
                g1 = lg[i]
                x1 = lx[i]
                y1 = ly[i]
                r1 = lr[i]
                m1 = lm[i]
                e1 = le[i]
                t1 = re[i]
                a1 = ka[i]
                b1 = kb[i]
                for jj in range(ii + 1, nc):
                    j = cell[jj]
                    if lg[j] != g1:
                        dx = lx[j] - x1
                        dy = ly[j] - y1
                        d2 = dx * dx + dy * dy
                        te = t1 + re[j]
                        if d2 <= te * te:
                            dist = hypot(dx, dy)
                            if dist <= r1 + lr[j]:
                                pair_count += 1
                                pair_energy += (m1 * lm[j]) / (1.0 + dist)
                                if e1 < le[j]:
                                    checksum ^= a1 ^ kb[j]
                                else:
                                    checksum ^= ka[j] ^ b1
                for nk in (key + 1, key + _MW, key + _MW + 1, key + _MW - 1):
                    nb = fg_get(nk)
                    if nb is None:
                        continue
                    for j in nb:
                        if lg[j] != g1:
                            dx = lx[j] - x1
                            dy = ly[j] - y1
                            d2 = dx * dx + dy * dy
                            te = t1 + re[j]
                            if d2 <= te * te:
                                dist = hypot(dx, dy)
                                if dist <= r1 + lr[j]:
                                    pair_count += 1
                                    pair_energy += (m1 * lm[j]) / (1.0 + dist)
                                    if e1 < le[j]:
                                        checksum ^= a1 ^ kb[j]
                                    else:
                                        checksum ^= ka[j] ^ b1

    # ---- cross-layer pairs: smaller layer scans the other's coarse grid -
    for li in range(n_layers):
        na = layer_size[li]
        for lj in range(li + 1, n_layers):
            if layer_size[lj] <= na:
                src, dst = lj, li
            else:
                src, dst = li, lj
            cg = coarse[dst]
            cg_get = cg.get
            inv_c = coarse_inv[dst]
            rmax_d = layer_rmax[dst] * _RE
            a_s, b_s, _ = ranges[src]
            for pos in range(a_s, b_s):
                x1 = lx[pos]
                y1 = ly[pos]
                r1 = lr[pos]
                m1 = lm[pos]
                e1 = le[pos]
                g1 = lg[pos]
                a1 = ka[pos]
                b1 = kb[pos]
                R = r1 * _RE + rmax_d
                T2 = R * R * _EPS
                xlo = x1 - R
                xhi = x1 + R
                cx0 = floor(xlo * inv_c)
                cx1 = floor(xhi * inv_c)
                cy0 = floor((y1 - R) * inv_c)
                cy1 = floor((y1 + R) * inv_c)
                negR = -R
                coff = _COFF
                for cx in range(cx0, cx1 + 1):
                    base = (cx + coff) * _MW + coff
                    inner = cx0 < cx < cx1  # whole column inside bbox
                    for cy in range(cy0, cy1 + 1):
                        cell = cg_get(base + cy)
                        if cell is None:
                            continue
                        recs, xs = cell
                        if inner:
                            sub = recs
                        else:
                            i0 = bisect_left(xs, xlo)
                            sub = recs[i0:bisect_right(xs, xhi, i0)]
                        for x, y, r2, m2, e2, g2 in sub:
                            if g2 != g1:
                                dy = y - y1
                                if negR <= dy <= R:
                                    dx = x - x1
                                    if dx * dx + dy * dy <= T2:
                                        dist = hypot(dx, dy)
                                        if dist <= r1 + r2:
                                            pair_count += 1
                                            pair_energy += (m1 * m2) / (1.0 + dist)
                                            if e1 < e2:
                                                checksum ^= a1 ^ (e2 * mul_b)
                                            else:
                                                checksum ^= (e2 * mul_a) ^ b1

    return {
        "query_results": query_results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": checksum & CHECKSUM_MASK,
    }
