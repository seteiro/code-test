"""Optimized pure-Python 2D spatial join & range analytics (o1_py_spatial_join).

Strategy
--------
* n <= 96  -> exact naive path (bit-identical to the reference oracle)
* otherwise: two-tier uniform grid
    - tier A ("main")     : entities with r <= T   -> fine grid, cell ~2T
    - tier B ("outliers") : entities with r >  T   -> coarse grid, cell ~2*rmaxB
  pairs   : A-A and B-B via a forward-only half neighbourhood (each cell pair
            exactly once, no dedup set); A-B via one range query per outlier.
  queries : per-tier cell-range scan, squared-distance pre-filter with a tiny
            relative slack, then an exact math.hypot verification.
  giant queries (cover the whole bounding box): per-gid totals + expanding
            ring search for the closest entity.
"""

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

_STRIDE = 1 << 21          # key stride; max cells per axis is clamped to 1e6
_EPS = 1.000000001         # relative slack for the squared-distance pre-filter
_NAIVE_MAX_N = 96          # below this the exact naive path is used


# --------------------------------------------------------------------------- #
# exact naive path (small inputs) -- DO NOT change the arithmetic order
# --------------------------------------------------------------------------- #
def _naive(entities: list[Entity], queries: list[Query]) -> AnalyticsResult:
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


# --------------------------------------------------------------------------- #
# grid helpers
# --------------------------------------------------------------------------- #
def _build_cells(recs: list[tuple], c: float, minx: float, miny: float) -> dict:
    """Bucket records by their centre cell. Key = iy*_STRIDE + ix."""
    cells: dict = {}
    inv = 1.0 / c
    get = cells.get
    for rec in recs:
        key = int((rec[1] - miny) * inv) * _STRIDE + int((rec[0] - minx) * inv)
        lst = get(key)
        if lst is None:
            cells[key] = [rec]
        else:
            lst.append(rec)
    return cells


def _ring_closest(cells, c, inv, minx, miny, qx, qy, rmax, g0, g1, best, beste):
    """Expanding-ring search for argmin(hypot(x-qx, y-qy) - r), gid filtered.

    A cell at Chebyshev ring `ring` is at least (ring-1)*c away from the query
    point, so its best possible score is (ring-1)*c - rmax.  Stop as soon as
    that lower bound is strictly greater than the current best (strict, so ties
    are still examined and the smallest eid wins).
    """
    hypot = math.hypot
    get = cells.get
    cix = int((qx - minx) * inv)
    ciy = int((qy - miny) * inv)
    if cix < 0:
        cix = 0
    if ciy < 0:
        ciy = 0
    ring = 0
    while True:
        if ring > 0 and (ring - 1) * c - rmax > best:
            break
        if ring == 0:
            cell = get(ciy * _STRIDE + cix)
            if cell is not None:
                for x, y, r, m, e, g in cell:
                    if g0 <= g <= g1:
                        d = hypot(x - qx, y - qy)
                        sc = d - r
                        if sc < best or (sc == best and e < beste):
                            best = sc
                            beste = e
        else:
            for dxk in range(-ring, ring + 1):
                for dyk in (-ring, ring):
                    cell = get((ciy + dyk) * _STRIDE + cix + dxk)
                    if cell is not None:
                        for x, y, r, m, e, g in cell:
                            if g0 <= g <= g1:
                                d = hypot(x - qx, y - qy)
                                sc = d - r
                                if sc < best or (sc == best and e < beste):
                                    best = sc
                                    beste = e
            for dyk in range(-ring + 1, ring):
                for dxk in (-ring, ring):
                    cell = get((ciy + dyk) * _STRIDE + cix + dxk)
                    if cell is not None:
                        for x, y, r, m, e, g in cell:
                            if g0 <= g <= g1:
                                d = hypot(x - qx, y - qy)
                                sc = d - r
                                if sc < best or (sc == best and e < beste):
                                    best = sc
                                    beste = e
        ring += 1
    return best, beste


# --------------------------------------------------------------------------- #
# main entry point
# --------------------------------------------------------------------------- #
def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    n = len(entities)
    if n <= _NAIVE_MAX_N:
        return _naive(entities, queries)

    hypot = math.hypot
    floor = math.floor
    ceil = math.ceil
    MA = CHECKSUM_MUL_A
    MB = CHECKSUM_MUL_B
    MASK = CHECKSUM_MASK
    EPS = _EPS
    STRIDE = _STRIDE
    inf = float("inf")

    # ---- records: (x, y, r, mass, eid, gid) -------------------------------- #
    recs = [(e[1], e[2], e[3], e[4], e[0], e[5]) for e in entities]
    xs = [r[0] for r in recs]
    ys = [r[1] for r in recs]
    rs = [r[2] for r in recs]
    minx = min(xs)
    maxx = max(xs)
    miny = min(ys)
    maxy = max(ys)
    W = maxx - minx
    H = maxy - miny
    area = W * H
    rmax = max(rs)

    # ---- tier split -------------------------------------------------------- #
    step = n // 512
    if step < 1:
        step = 1
    samp = sorted(rs[::step])
    T = samp[int(len(samp) * 0.9)]
    if T > rmax:
        T = rmax
    if rmax <= 2.0 * T:          # homogeneous radii -> single tier
        T = rmax

    main: list = []
    outl: list = []
    for rec in recs:
        if rec[2] <= T:
            main.append(rec)
        else:
            outl.append(rec)
    nA = len(main)
    nB = len(outl)
    rmaxB = 0.0
    for rec in outl:
        if rec[2] > rmaxB:
            rmaxB = rec[2]

    # cell-size floor that keeps ix,iy <= 1e6  (key uniqueness)
    wcap = (W if W > H else H) * 1e-6
    if wcap < 1e-9:
        wcap = 1e-9

    # ---- tier A grid ------------------------------------------------------- #
    cA = 2.0 * T
    if area > 0.0 and nA > 0:
        cd = math.sqrt(area / nA) * 0.5
        if cd > cA:
            cA = cd
    if cA < wcap:
        cA = wcap
    cellsA = _build_cells(main, cA, minx, miny)
    for _ in range(2):
        if cellsA and max(map(len, cellsA.values())) > 24:
            c2 = cA * 0.5
            if c2 < wcap:
                c2 = wcap
            if c2 >= cA:
                break
            cA = c2
            cellsA = _build_cells(main, cA, minx, miny)
        else:
            break
    invA = 1.0 / cA
    ixmaxA = int(W * invA)
    iymaxA = int(H * invA)
    kcA = int(ceil(2.0 * T / cA))

    # ---- tier B grid ------------------------------------------------------- #
    cB = 2.0 * rmaxB
    if area > 0.0 and nB > 0:
        cdB = math.sqrt(area / nB) * 0.5
        if cdB > cB:
            cB = cdB
    if cB < wcap:
        cB = wcap
    cellsB = _build_cells(outl, cB, minx, miny)
    if cellsB and max(map(len, cellsB.values())) > 24:
        c2 = cB * 0.5
        if c2 < wcap:
            c2 = wcap
        if c2 < cB:
            cB = c2
            cellsB = _build_cells(outl, cB, minx, miny)
    invB = 1.0 / cB
    ixmaxB = int(W * invB)
    iymaxB = int(H * invB)
    kcB = int(ceil(2.0 * rmaxB / cB))

    # ======================= PAIRS ========================================== #
    pc = 0
    en = 0.0
    ck = 0
    getA = cellsA.get
    getB = cellsB.get

    # ---- A-A : forward-only half neighbourhood ----------------------------- #
    for key, home in cellsA.items():
        L = len(home)
        if L > 1:
            for i in range(L - 1):
                ax, ay, ar, am, ae, ag = home[i]
                for bx, by, br, bm, be, bg in home[i + 1:]:
                    if ag != bg:
                        dx = ax - bx
                        dy = ay - by
                        lim = ar + br
                        if dx * dx + dy * dy <= lim * lim * EPS:
                            d = hypot(dx, dy)
                            if d <= lim:
                                pc += 1
                                en += am * bm / (1.0 + d)
                                if ae < be:
                                    ck ^= (ae * MA ^ be * MB) & MASK
                                else:
                                    ck ^= (be * MA ^ ae * MB) & MASK
        if kcA:
            for dyk in range(1, kcA + 1):
                base = key + dyk * STRIDE
                for dxk in range(-kcA, kcA + 1):
                    other = getA(base + dxk)
                    if other is None:
                        continue
                    for ax, ay, ar, am, ae, ag in home:
                        for bx, by, br, bm, be, bg in other:
                            if ag != bg:
                                dx = ax - bx
                                dy = ay - by
                                lim = ar + br
                                if dx * dx + dy * dy <= lim * lim * EPS:
                                    d = hypot(dx, dy)
                                    if d <= lim:
                                        pc += 1
                                        en += am * bm / (1.0 + d)
                                        if ae < be:
                                            ck ^= (ae * MA ^ be * MB) & MASK
                                        else:
                                            ck ^= (be * MA ^ ae * MB) & MASK
            for dxk in range(1, kcA + 1):
                other = getA(key + dxk)
                if other is None:
                    continue
                for ax, ay, ar, am, ae, ag in home:
                    for bx, by, br, bm, be, bg in other:
                        if ag != bg:
                            dx = ax - bx
                            dy = ay - by
                            lim = ar + br
                            if dx * dx + dy * dy <= lim * lim * EPS:
                                d = hypot(dx, dy)
                                if d <= lim:
                                    pc += 1
                                    en += am * bm / (1.0 + d)
                                    if ae < be:
                                        ck ^= (ae * MA ^ be * MB) & MASK
                                    else:
                                        ck ^= (be * MA ^ ae * MB) & MASK

    # ---- B-B : same construction on the coarse grid ------------------------ #
    for key, home in cellsB.items():
        L = len(home)
        if L > 1:
            for i in range(L - 1):
                ax, ay, ar, am, ae, ag = home[i]
                for bx, by, br, bm, be, bg in home[i + 1:]:
                    if ag != bg:
                        dx = ax - bx
                        dy = ay - by
                        lim = ar + br
                        if dx * dx + dy * dy <= lim * lim * EPS:
                            d = hypot(dx, dy)
                            if d <= lim:
                                pc += 1
                                en += am * bm / (1.0 + d)
                                if ae < be:
                                    ck ^= (ae * MA ^ be * MB) & MASK
                                else:
                                    ck ^= (be * MA ^ ae * MB) & MASK
        if kcB:
            for dyk in range(1, kcB + 1):
                base = key + dyk * STRIDE
                for dxk in range(-kcB, kcB + 1):
                    other = getB(base + dxk)
                    if other is None:
                        continue
                    for ax, ay, ar, am, ae, ag in home:
                        for bx, by, br, bm, be, bg in other:
                            if ag != bg:
                                dx = ax - bx
                                dy = ay - by
                                lim = ar + br
                                if dx * dx + dy * dy <= lim * lim * EPS:
                                    d = hypot(dx, dy)
                                    if d <= lim:
                                        pc += 1
                                        en += am * bm / (1.0 + d)
                                        if ae < be:
                                            ck ^= (ae * MA ^ be * MB) & MASK
                                        else:
                                            ck ^= (be * MA ^ ae * MB) & MASK
            for dxk in range(1, kcB + 1):
                other = getB(key + dxk)
                if other is None:
                    continue
                for ax, ay, ar, am, ae, ag in home:
                    for bx, by, br, bm, be, bg in other:
                        if ag != bg:
                            dx = ax - bx
                            dy = ay - by
                            lim = ar + br
                            if dx * dx + dy * dy <= lim * lim * EPS:
                                d = hypot(dx, dy)
                                if d <= lim:
                                    pc += 1
                                    en += am * bm / (1.0 + d)
                                    if ae < be:
                                        ck ^= (ae * MA ^ be * MB) & MASK
                                    else:
                                        ck ^= (be * MA ^ ae * MB) & MASK

    # ---- A-B : one range query per outlier on the fine grid ---------------- #
    for bx, by, br, bm, be, bg in outl:
        reach = br + T
        ix0 = floor((bx - reach - minx) * invA)
        ix1 = floor((bx + reach - minx) * invA)
        iy0 = floor((by - reach - miny) * invA)
        iy1 = floor((by + reach - miny) * invA)
        if ix0 < 0:
            ix0 = 0
        if iy0 < 0:
            iy0 = 0
        if ix1 > ixmaxA:
            ix1 = ixmaxA
        if iy1 > iymaxA:
            iy1 = iymaxA
        for iy in range(iy0, iy1 + 1):
            base = iy * STRIDE
            for ix in range(ix0, ix1 + 1):
                cell = getA(base + ix)
                if cell is None:
                    continue
                for ax, ay, ar, am, ae, ag in cell:
                    if ag != bg:
                        dx = ax - bx
                        dy = ay - by
                        lim = ar + br
                        if dx * dx + dy * dy <= lim * lim * EPS:
                            d = hypot(dx, dy)
                            if d <= lim:
                                pc += 1
                                en += am * bm / (1.0 + d)
                                if ae < be:
                                    ck ^= (ae * MA ^ be * MB) & MASK
                                else:
                                    ck ^= (be * MA ^ ae * MB) & MASK

    # ======================= QUERIES ======================================== #
    qres: list[QueryResult] = []
    halfdiag = 0.5 * math.sqrt(W * W + H * H)
    totals = None

    for qx, qy, qr, g0, g1 in queries:
        if g0 > g1:
            qres.append((0, 0.0, -1))
            continue

        # ---- giant query: every entity overlaps -> totals + ring search ---- #
        if qr >= halfdiag:
            ddx = max(abs(qx - minx), abs(qx - maxx))
            ddy = max(abs(qy - miny), abs(qy - maxy))
            if ddx * ddx + ddy * ddy <= qr * qr:
                if totals is None:
                    totals = {}
                    for rec in recs:
                        g = rec[5]
                        t = totals.get(g)
                        if t is None:
                            totals[g] = [1, rec[3]]
                        else:
                            t[0] += 1
                            t[1] += rec[3]
                cnt = 0
                ms = 0.0
                for g, t in totals.items():
                    if g0 <= g <= g1:
                        cnt += t[0]
                        ms += t[1]
                if cnt == 0:
                    qres.append((0, 0.0, -1))
                    continue
                best = inf
                beste = -1
                best, beste = _ring_closest(
                    cellsA, cA, invA, minx, miny, qx, qy, T, g0, g1, best, beste
                )
                best, beste = _ring_closest(
                    cellsB, cB, invB, minx, miny, qx, qy, rmaxB, g0, g1, best, beste
                )
                qres.append((cnt, round(ms, 6), beste))
                continue

        # ---- normal query -------------------------------------------------- #
        cnt = 0
        ms = 0.0
        best = inf
        beste = -1

        reach = qr + T
        ix0 = floor((qx - reach - minx) * invA)
        ix1 = floor((qx + reach - minx) * invA)
        iy0 = floor((qy - reach - miny) * invA)
        iy1 = floor((qy + reach - miny) * invA)
        if ix0 < 0:
            ix0 = 0
        if iy0 < 0:
            iy0 = 0
        if ix1 > ixmaxA:
            ix1 = ixmaxA
        if iy1 > iymaxA:
            iy1 = iymaxA
        for iy in range(iy0, iy1 + 1):
            base = iy * STRIDE
            for ix in range(ix0, ix1 + 1):
                cell = getA(base + ix)
                if cell is None:
                    continue
                for x, y, r, m, e, g in cell:
                    if g0 <= g <= g1:
                        dx = x - qx
                        dy = y - qy
                        lim = r + qr
                        if dx * dx + dy * dy <= lim * lim * EPS:
                            d = hypot(dx, dy)
                            if d <= lim:
                                cnt += 1
                                ms += m
                                sc = d - r
                                if sc < best or (sc == best and e < beste):
                                    best = sc
                                    beste = e

        if cellsB:
            reach = qr + rmaxB
            ix0 = floor((qx - reach - minx) * invB)
            ix1 = floor((qx + reach - minx) * invB)
            iy0 = floor((qy - reach - miny) * invB)
            iy1 = floor((qy + reach - miny) * invB)
            if ix0 < 0:
                ix0 = 0
            if iy0 < 0:
                iy0 = 0
            if ix1 > ixmaxB:
                ix1 = ixmaxB
            if iy1 > iymaxB:
                iy1 = iymaxB
            for iy in range(iy0, iy1 + 1):
                base = iy * STRIDE
                for ix in range(ix0, ix1 + 1):
                    cell = getB(base + ix)
                    if cell is None:
                        continue
                    for x, y, r, m, e, g in cell:
                        if g0 <= g <= g1:
                            dx = x - qx
                            dy = y - qy
                            lim = r + qr
                            if dx * dx + dy * dy <= lim * lim * EPS:
                                d = hypot(dx, dy)
                                if d <= lim:
                                    cnt += 1
                                    ms += m
                                    sc = d - r
                                    if sc < best or (sc == best and e < beste):
                                        best = sc
                                        beste = e

        qres.append((cnt, round(ms, 6), beste))

    return {
        "query_results": qres,
        "pair_count": pc,
        "pair_energy": round(en, 4),
        "pair_checksum": ck,
    }
