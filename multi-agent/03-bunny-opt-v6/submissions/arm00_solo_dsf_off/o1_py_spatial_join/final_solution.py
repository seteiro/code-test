"""Fast spatial join and range analytics using tiered spatial hashing.

Pure Python (stdlib only).  Strategy:

* Pairs: entities are split into radius tiers whose radius range is tight
  (geometric bucketing with a radix that guarantees only a few tiers).  Within
  a tier a grid with cell = 2*tier_max covers all pairs.  Between tiers the
  coarse tier probes each finer tier through a two-level index: the fine tier
  is cut into x-bands of width 2*smax and each band is y-sorted, so a probe is
  a bisect per band.  Inner loops are inlined with flat locals.
* Queries: entities are partitioned into "small" and "outlier" sets by the
  95th-percentile radius.  The small set lives in a uniform grid; each cell
  keeps its entities sorted by gid plus a parallel gid list so a gid range is
  a bisect'd slice.  Queries expand a cell box from the grid cell size, prune
  empty / too-distant cells using the per-cell max-radius bounding test, and
  scan only the surviving slices.  Outliers are probed from a coarse grid.
* All squared-distance pre-filters are followed by the exact
  ``hypot(...) <= r_i + r_j`` test so results match the oracle exactly.
"""

from __future__ import annotations

import bisect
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

_HYPOT = math.hypot
_FLOOR = math.floor
_SQRT = math.sqrt
_BISECT_LEFT = bisect.bisect_left
_BISECT_RIGHT = bisect.bisect_right
_MASK = CHECKSUM_MASK
_MUL_A = CHECKSUM_MUL_A
_MUL_B = CHECKSUM_MUL_B
_INF = float("inf")

# Forward half-neighborhood cell offsets (same-cell handled separately).
_OFFSETS = ((0, 1), (1, -1), (1, 0), (1, 1))


def _build_grid(items, cell):
    """Bucket items (x=item[1], y=item[2]) into a uniform grid."""
    grid = {}
    inv = 1.0 / cell
    floor = _FLOOR
    get = grid.get
    for e in items:
        key = (floor(e[1] * inv), floor(e[2] * inv))
        lst = get(key)
        if lst is None:
            grid[key] = [e]
        else:
            lst.append(e)
    return grid, inv


def _grid_pairs_tier(items, cell, hypot):
    """All colliding pairs among `items` where every r <= cell/2."""
    floor = _FLOOR
    mask = _MASK
    mul_a = _MUL_A
    mul_b = _MUL_B
    inv = 1.0 / cell
    grid = {}
    get = grid.get
    for e in items:
        key = (floor(e[1] * inv), floor(e[2] * inv))
        lst = get(key)
        if lst is None:
            grid[key] = [e]
        else:
            lst.append(e)

    cnt = 0
    energy = 0.0
    cxor = 0
    offsets = _OFFSETS
    for key, cl in grid.items():
        la = len(cl)
        if la > 1:
            for i in range(la):
                eid_i, xi, yi, ri, mi, gi = cl[i]
                for j in range(i + 1, la):
                    eid_j, xj, yj, rj, mj, gj = cl[j]
                    if gi == gj:
                        continue
                    dx = xi - xj
                    dy = yi - yj
                    rs = ri + rj
                    if dx * dx + dy * dy <= rs * rs:
                        d = hypot(dx, dy)
                        if d <= rs:
                            cnt += 1
                            energy += (mi * mj) / (1.0 + d)
                            if eid_i < eid_j:
                                cxor ^= ((eid_i * mul_a) ^ (eid_j * mul_b)) & mask
                            else:
                                cxor ^= ((eid_j * mul_a) ^ (eid_i * mul_b)) & mask
        gx, gy = key
        for ddx, ddy in offsets:
            other = get((gx + ddx, gy + ddy))
            if other is None:
                continue
            if la > len(other):
                a, b = other, cl
            else:
                a, b = cl, other
            for eid_i, xi, yi, ri, mi, gi in a:
                for eid_j, xj, yj, rj, mj, gj in b:
                    if gi == gj:
                        continue
                    dx = xi - xj
                    dy = yi - yj
                    rs = ri + rj
                    if dx * dx + dy * dy <= rs * rs:
                        d = hypot(dx, dy)
                        if d <= rs:
                            cnt += 1
                            energy += (mi * mj) / (1.0 + d)
                            if eid_i < eid_j:
                                cxor ^= ((eid_i * mul_a) ^ (eid_j * mul_b)) & mask
                            else:
                                cxor ^= ((eid_j * mul_a) ^ (eid_i * mul_b)) & mask
    return cnt, energy, cxor


def _tiers(entities):
    """Split entities into radius tiers."""
    n = len(entities)
    radii = sorted(e[3] for e in entities)
    maxr = radii[-1]
    if maxr <= 0.0:
        return [(list(entities), 0.0)]

    rmin = radii[0]
    if rmin <= 0.0:
        for r in radii:
            if r > 0.0:
                rmin = r
                break
        else:
            rmin = maxr

    # Log-radix tiers: tier k holds r in (rmin*4^k, rmin*4^(k+1)].
    levels = int(math.log(maxr / rmin) / math.log(4.0)) + 1
    if levels > 20:
        levels = 20
    if levels <= 1:
        return [(list(entities), maxr)]

    buckets = {}
    base = rmin
    for e in entities:
        r = e[3]
        lvl = 0
        lo = base
        while r > lo * 4.0 and lvl < levels - 1:
            lo *= 4.0
            lvl += 1
        b = buckets.get(lvl)
        if b is None:
            buckets[lvl] = [e]
        else:
            b.append(e)

    # Fold tiny tiers into their coarser neighbour so every grid is worthwhile.
    min_tier = max(4, int(_SQRT(float(n))))
    tiers = []
    pending = []
    for lvl in sorted(buckets):
        pending.extend(buckets[lvl])
        if len(pending) >= min_tier:
            tiers.append(pending)
            pending = []
    if pending:
        if tiers:
            tiers[-1].extend(pending)
        else:
            tiers.append(pending)
    return [(items, max(e[3] for e in items)) for items in tiers]


def _pair_all(entities, hypot):
    """All colliding cross-group pairs, tiered by radius."""
    n = len(entities)
    if n < 2:
        return 0, 0.0, 0

    tiers = _tiers(entities)
    if not tiers:
        return 0, 0.0, 0

    cnt = 0
    energy = 0.0
    cxor = 0
    for items, tmax in tiers:
        if len(items) > 1:
            c, e, x = _grid_pairs_tier(
                items, 2.0 * tmax if tmax > 0.0 else 1.0, hypot
            )
            cnt += c
            energy += e
            cxor ^= x

    # Cross-tier pairs: probe coarse-tier entities against each finer tier
    # through a two-level index.  The fine tier is cut into x-bands of width
    # 2*smax; inside each band entities are y-sorted so a query is one bisect
    # per band instead of a linear scan of the whole x-range.
    nt = len(tiers)
    if nt > 1:
        floor = _FLOOR
        bisect_left = _BISECT_LEFT
        bisect_right = _BISECT_RIGHT
        mask = _MASK
        mul_a = _MUL_A
        mul_b = _MUL_B
        for lo in range(nt - 1):
            small_items, smax = tiers[lo]
            if not small_items:
                continue
            band_w = 2.0 * smax
            if band_w <= 0.0:
                band_w = 1.0
            inv_b = 1.0 / band_w
            bands = {}
            bget = bands.get
            for e in small_items:
                bkey = floor(e[1] * inv_b)
                lst = bget(bkey)
                if lst is None:
                    bands[bkey] = [e]
                else:
                    lst.append(e)
            for bkey in list(bands):
                lst = bands[bkey]
                lst.sort(key=lambda e: e[2])
                bands[bkey] = (lst, [e[2] for e in lst])
            nbands = len(bands)
            for hi in range(lo + 1, nt):
                big_items = tiers[hi][0]
                if not big_items:
                    continue
                slist = small_items
                for eid_i, xi, yi, ri, mi, gi in big_items:
                    reach = ri + smax
                    bx0 = floor((xi - reach) * inv_b)
                    bx1 = floor((xi + reach) * inv_b)
                    if bx1 - bx0 + 1 > nbands + 2:
                        for k in range(len(slist)):
                            eid_j, xj, yj, rj, mj, gj = slist[k]
                            if gi == gj:
                                continue
                            dx = xi - xj
                            dy = yi - yj
                            rk = ri + rj
                            if dx * dx + dy * dy <= rk * rk:
                                d = hypot(dx, dy)
                                if d <= rk:
                                    cnt += 1
                                    energy += (mi * mj) / (1.0 + d)
                                    if eid_i < eid_j:
                                        cxor ^= (
                                            ((eid_i * mul_a) ^ (eid_j * mul_b))
                                            & mask
                                        )
                                    else:
                                        cxor ^= (
                                            ((eid_j * mul_a) ^ (eid_i * mul_b))
                                            & mask
                                        )
                        continue
                    for bkey in range(bx0, bx1 + 1):
                        t = bget(bkey)
                        if t is None:
                            continue
                        lst, ys_b = t
                        a = bisect_left(ys_b, yi - reach)
                        b = bisect_right(ys_b, yi + reach)
                        for k in range(a, b):
                            eid_j, xj, yj, rj, mj, gj = lst[k]
                            if gi == gj:
                                continue
                            dx = xi - xj
                            dy = yi - yj
                            rk = ri + rj
                            if dx * dx + dy * dy <= rk * rk:
                                d = hypot(dx, dy)
                                if d <= rk:
                                    cnt += 1
                                    energy += (mi * mj) / (1.0 + d)
                                    if eid_i < eid_j:
                                        cxor ^= (
                                            ((eid_i * mul_a) ^ (eid_j * mul_b))
                                            & mask
                                        )
                                    else:
                                        cxor ^= (
                                            ((eid_j * mul_a) ^ (eid_i * mul_b))
                                            & mask
                                        )

    return cnt, energy, cxor


def _query_all(entities, queries, hypot):
    """Answer all queries: fine grid for small entities, coarse grid for outliers."""
    n = len(entities)
    radii = sorted(e[3] for e in entities)
    maxr = radii[-1]
    xs0 = min(e[1] for e in entities)
    xs1 = max(e[1] for e in entities)
    ys0 = min(e[2] for e in entities)
    ys1 = max(e[2] for e in entities)
    span = max(xs1 - xs0, ys1 - ys0)
    if span <= 0.0:
        span = maxr if maxr > 0.0 else 1.0
    gmin = min(e[5] for e in entities)
    gmax = max(e[5] for e in entities)
    sqrt = _SQRT
    floor = _FLOOR
    inf = _INF
    bisect_left = _BISECT_LEFT
    bisect_right = _BISECT_RIGHT

    # ---- pick the fine-grid cell size and split outliers ----
    p95 = radii[(n * 95) // 100]
    t_small = p95 if p95 > 0.0 else (maxr if maxr > 0.0 else 1.0)
    cell_q = 2.0 * t_small
    if cell_q <= 1e-12:
        cell_q = 1.0
    target = span / max(sqrt(float(n)), 1.0)
    if cell_q < target:
        cell_q = target
    half = cell_q * 0.5

    small = []
    big_e = []
    for e in entities:
        if e[3] <= half:
            small.append(e)
        else:
            big_e.append(e)
    if len(big_e) * 8 > n and small:
        # too many "outliers": use one grid sized for the max radius
        t_small = maxr if maxr > 0.0 else 1.0
        cell_q = 2.0 * t_small
        if cell_q < target:
            cell_q = target
        half = cell_q * 0.5
        small = []
        big_e = []
        for e in entities:
            if e[3] <= half:
                small.append(e)
            else:
                big_e.append(e)

    inv = 1.0 / cell_q
    grid = {}
    get = grid.get
    for e in small:
        key = (floor(e[1] * inv), floor(e[2] * inv))
        lst = get(key)
        if lst is None:
            grid[key] = [e]
        else:
            lst.append(e)
    ngrid = len(grid)

    # Pack each cell as (entities sorted by gid, gid list, max radius).  Sorting
    # by gid turns a gid-range filter into a bisect'd slice.
    cells = {}
    for key, v in grid.items():
        v.sort(key=lambda e: e[5])
        m = 0.0
        gids = [0] * len(v)
        for i, e in enumerate(v):
            gids[i] = e[5]
            if e[3] > m:
                m = e[3]
        cells[key] = (v, gids, m)
    cget = cells.get

    bgrid = None
    bget = None
    binv = 0.0
    bmax = 0.0
    bngrid = 0
    if big_e:
        bmax = max(e[3] for e in big_e)
        bcell = 2.0 * bmax
        if len(big_e) >= 32 and bcell > 0.0:
            bgrid, binv = _build_grid(big_e, bcell)
            bget = bgrid.get
            bngrid = len(bgrid)

    out = []
    for qx, qy, qr, min_gid, max_gid in queries:
        full_gid = min_gid <= gmin and max_gid >= gmax
        count = 0
        mass_sum = 0.0
        best_score = inf
        best_eid = -1

        reach = qr + half
        gx0 = floor((qx - reach) * inv)
        gx1 = floor((qx + reach) * inv)
        gy0 = floor((qy - reach) * inv)
        gy1 = floor((qy + reach) * inv)
        ncell = (gx1 - gx0 + 1) * (gy1 - gy0 + 1)

        if ncell > ngrid + 8:
            if full_gid:
                for eid, x, y, r, mass, gid in small:
                    dx = x - qx
                    dy = y - qy
                    rr = r + qr
                    if dx * dx + dy * dy <= rr * rr:
                        d = hypot(dx, dy)
                        if d <= rr:
                            count += 1
                            mass_sum += mass
                            score = d - r
                            if score < best_score or (
                                score == best_score and eid < best_eid
                            ):
                                best_score = score
                                best_eid = eid
            else:
                for eid, x, y, r, mass, gid in small:
                    if min_gid <= gid <= max_gid:
                        dx = x - qx
                        dy = y - qy
                        rr = r + qr
                        if dx * dx + dy * dy <= rr * rr:
                            d = hypot(dx, dy)
                            if d <= rr:
                                count += 1
                                mass_sum += mass
                                score = d - r
                                if score < best_score or (
                                    score == best_score and eid < best_eid
                                ):
                                    best_score = score
                                    best_eid = eid
        else:
            for gx in range(gx0, gx1 + 1):
                x0 = gx * cell_q
                if x0 <= qx <= x0 + cell_q:
                    dxc = 0.0
                elif qx < x0:
                    dxc = x0 - qx
                else:
                    dxc = qx - x0 - cell_q
                dxc2 = dxc * dxc
                for gy in range(gy0, gy1 + 1):
                    ci = cget((gx, gy))
                    if ci is None:
                        continue
                    y0 = gy * cell_q
                    if y0 <= qy <= y0 + cell_q:
                        dyc = 0.0
                    elif qy < y0:
                        dyc = y0 - qy
                    else:
                        dyc = qy - y0 - cell_q
                    rrc = qr + ci[2]
                    if dxc2 + dyc * dyc > rrc * rrc:
                        continue
                    v = ci[0]
                    if full_gid:
                        for eid, x, y, r, mass, gid in v:
                            dx = x - qx
                            dy = y - qy
                            rr = r + qr
                            if dx * dx + dy * dy <= rr * rr:
                                d = hypot(dx, dy)
                                if d <= rr:
                                    count += 1
                                    mass_sum += mass
                                    score = d - r
                                    if score < best_score or (
                                        score == best_score and eid < best_eid
                                    ):
                                        best_score = score
                                        best_eid = eid
                    else:
                        gids = ci[1]
                        a = bisect_left(gids, min_gid)
                        b = bisect_right(gids, max_gid)
                        for k in range(a, b):
                            eid, x, y, r, mass, gid = v[k]
                            dx = x - qx
                            dy = y - qy
                            rr = r + qr
                            if dx * dx + dy * dy <= rr * rr:
                                d = hypot(dx, dy)
                                if d <= rr:
                                    count += 1
                                    mass_sum += mass
                                    score = d - r
                                    if score < best_score or (
                                        score == best_score and eid < best_eid
                                    ):
                                        best_score = score
                                        best_eid = eid

        if bgrid is not None:
            breach = qr + bmax
            bx0 = floor((qx - breach) * binv)
            bx1 = floor((qx + breach) * binv)
            by0 = floor((qy - breach) * binv)
            by1 = floor((qy + breach) * binv)
            if (bx1 - bx0 + 1) * (by1 - by0 + 1) > bngrid + 8:
                for eid, x, y, r, mass, gid in big_e:
                    if full_gid or (min_gid <= gid <= max_gid):
                        dx = x - qx
                        dy = y - qy
                        rr = r + qr
                        if dx * dx + dy * dy <= rr * rr:
                            d = hypot(dx, dy)
                            if d <= rr:
                                count += 1
                                mass_sum += mass
                                score = d - r
                                if score < best_score or (
                                    score == best_score and eid < best_eid
                                ):
                                    best_score = score
                                    best_eid = eid
            else:
                for bx in range(bx0, bx1 + 1):
                    for by in range(by0, by1 + 1):
                        cl = bget((bx, by))
                        if cl is None:
                            continue
                        for eid, x, y, r, mass, gid in cl:
                            if full_gid or (min_gid <= gid <= max_gid):
                                dx = x - qx
                                dy = y - qy
                                rr = r + qr
                                if dx * dx + dy * dy <= rr * rr:
                                    d = hypot(dx, dy)
                                    if d <= rr:
                                        count += 1
                                        mass_sum += mass
                                        score = d - r
                                        if score < best_score or (
                                            score == best_score and eid < best_eid
                                        ):
                                            best_score = score
                                            best_eid = eid
        elif big_e:
            for eid, x, y, r, mass, gid in big_e:
                if full_gid or (min_gid <= gid <= max_gid):
                    dx = x - qx
                    dy = y - qy
                    rr = r + qr
                    if dx * dx + dy * dy <= rr * rr:
                        d = hypot(dx, dy)
                        if d <= rr:
                            count += 1
                            mass_sum += mass
                            score = d - r
                            if score < best_score or (
                                score == best_score and eid < best_eid
                            ):
                                best_score = score
                                best_eid = eid
        out.append((count, round(mass_sum, 6), best_eid))
    return out


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    hypot = _HYPOT
    n = len(entities)
    nq = len(queries)

    if n == 0:
        return {
            "query_results": [(0, 0.0, -1) for _ in range(nq)],
            "pair_count": 0,
            "pair_energy": 0.0,
            "pair_checksum": 0,
        }

    pair_count, pair_energy, pair_checksum = _pair_all(entities, hypot)
    query_results = _query_all(entities, queries, hypot) if nq else []

    return {
        "query_results": query_results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum,
    }
