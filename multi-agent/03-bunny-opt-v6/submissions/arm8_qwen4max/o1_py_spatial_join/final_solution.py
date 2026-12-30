"""Two-tier adaptive spatial hashing for o1_py_spatial_join (exact hypot semantics).

Round-2 design:
  * single global grid per tier (per-cell gid-sorted parallel arrays + bisect slice)
  * no +/-1 box padding (floor monotonicity guarantees safety)
  * coarse F=8 grid adaptively used for large boxes, flat fallback only for huge boxes
  * same-tier pairs via forward half-neighbourhood (4 offsets) over global grid
  * large x small pairs: per-large adaptive box scan over tied small global grid
  * large-tier queries: global l_grid box scan (same shape as small tier)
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

_FWD = ((1, -1), (1, 0), (1, 1), (0, 1))
_G = itemgetter(5)
_COARSE_F = 8.0
_FLAT_FRAC = 0.55
_COARSE_FLAT_MAX = 64
_FINE_FLAT_MAX = 4096
_COARSE_EDGE = 16
_COARSE_LOOKUP_COST = 2.0


def _cell_index(ents, invC):
    """Map (cx, cy) -> (gids, ents, xmin, ymin, xmax, ymax)."""
    floor = math.floor
    d = {}
    for ent in ents:
        k = (floor(ent[1] * invC), floor(ent[2] * invC))
        if k in d:
            d[k].append(ent)
        else:
            d[k] = [ent]
    grid = {}
    for k, cell in d.items():
        cell.sort(key=_G)
        xs = [e[1] for e in cell]
        ys = [e[2] for e in cell]
        grid[k] = (
            [e[5] for e in cell],
            cell,
            min(xs),
            min(ys),
            max(xs),
            max(ys),
            max(e[3] for e in cell),
        )
    flat = sorted(ents, key=_G)
    return grid, flat, [e[5] for e in flat]


def _build_tier(ents, rmax):
    """Build (grid, flat, fgids, invC, coarse-or-None) for one tier."""
    C = 2.0 * rmax * (1.0 + 1e-9) if rmax > 0.0 else 1.0
    invC = 1.0 / C
    grid, flat, fgids = _cell_index(ents, invC)
    coarse = _cell_index(ents, invC / _COARSE_F)
    return grid, flat, fgids, invC, coarse


def _slice_part(cell, glo, ghi):
    """Return ents slice for gid window; None means skip."""
    gids = cell[0]
    ents = cell[1]
    if glo <= gids[0] and ghi >= gids[-1]:
        return ents
    lo = bisect_left(gids, glo)
    hi = bisect_right(gids, ghi)
    if lo >= hi:
        return None
    return ents[lo:hi]


def _same_tier_pairs(grid, any_gids, cnt, energy, chk):
    """Cross-group pairs within one tier via forward half-neighbourhood."""
    hypot = math.hypot
    A = CHECKSUM_MUL_A
    B = CHECKSUM_MUL_B
    MASK = CHECKSUM_MASK
    get = grid.get
    # skip work entirely for a single-group tier
    if len(any_gids) < 2:
        return cnt, energy, chk
    # cells grouped by gid (ascending) so equal-gid blocks are skipped wholesale
    cell_groups = {}
    for (cx, cy), (gids_a, la, *_rest) in grid.items():
        ngrp = len(gids_a) - 1  # number of group boundaries in this cell
        if ngrp <= 0:
            cell_groups[(cx, cy)] = ((gids_a[0], la),) if la else ()
        else:
            grps = []
            start = 0
            for k in range(1, len(gids_a) + 1):
                if k == len(gids_a) or gids_a[k] != gids_a[start]:
                    grps.append((gids_a[start], la[start:k]))
                    start = k
            cell_groups[(cx, cy)] = tuple(grps)
    cg_get = cell_groups.get
    for (cx, cy), grps_a in cell_groups.items():
        # self-cell: only cross-group blocks (single-group cells contribute nothing)
        if len(grps_a) > 1:
            for ai in range(len(grps_a)):
                ga, la = grps_a[ai]
                for bi in range(ai + 1, len(grps_a)):
                    gb, lb = grps_a[bi]
                    for ei, xi, yi, ri, mi, gi in la:
                        for ej, xj, yj, rj, mj, gj in lb:
                            R = ri + rj
                            dx = xi - xj
                            if dx > R or dx < -R:
                                continue
                            dy = yi - yj
                            if dy > R or dy < -R:
                                continue
                            d = hypot(dx, dy)
                            if d <= R:
                                cnt += 1
                                energy += mi * mj / (1.0 + d)
                                if ei < ej:
                                    a, b = ei, ej
                                else:
                                    a, b = ej, ei
                                chk ^= ((a * A) ^ (b * B)) & MASK
        # 4 forward neighbour cells: cross product over distinct gid blocks
        for ox, oy in _FWD:
            grps_b = cg_get((cx + ox, cy + oy))
            if grps_b is None:
                continue
            for ga, la in grps_a:
                for gb, lb in grps_b:
                    if ga == gb:
                        continue
                    for ei, xi, yi, ri, mi, gi in la:
                        for ej, xj, yj, rj, mj, gj in lb:
                            R = ri + rj
                            dx = xi - xj
                            if dx > R or dx < -R:
                                continue
                            dy = yi - yj
                            if dy > R or dy < -R:
                                continue
                            d = hypot(dx, dy)
                            if d <= R:
                                cnt += 1
                                energy += mi * mj / (1.0 + d)
                                if ei < ej:
                                    a, b = ei, ej
                                else:
                                    a, b = ej, ei
                                chk ^= ((a * A) ^ (b * B)) & MASK
    return cnt, energy, chk


def _fallback(entities, queries):
    """Verbatim naive baseline (used only when >64 distinct gids)."""
    hypot = math.hypot
    n = len(entities)
    query_results = []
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
                    pair_checksum ^= ((a * CHECKSUM_MUL_A) ^ (b * CHECKSUM_MUL_B)) & CHECKSUM_MASK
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
    n = len(entities)
    hypot = math.hypot
    floor = math.floor
    A = CHECKSUM_MUL_A
    B = CHECKSUM_MUL_B
    MASK = CHECKSUM_MASK

    # --- 1. radius-gap tier split ---
    T = float("inf")
    if n >= 8:
        radii = sorted(ent[3] for ent in entities)
        for k in range(n // 2, n - 1):
            rk = radii[k]
            if rk > 0.0 and radii[k + 1] >= 2.0 * rk:
                T = rk
                break
    small = []
    large = []
    for ent in entities:
        if ent[3] <= T:
            small.append(ent)
        else:
            large.append(ent)

    all_gids = sorted({ent[5] for ent in entities})
    if len(all_gids) > 64:
        return _fallback(entities, queries)

    s_rmax = 0.0
    for ent in small:
        if ent[3] > s_rmax:
            s_rmax = ent[3]
    l_rmax = 0.0
    for ent in large:
        if ent[3] > l_rmax:
            l_rmax = ent[3]

    s_grid, s_flat, s_fgids, s_invC, (s_cgrid, s_cflat, s_cfgids) = _build_tier(small, s_rmax)
    l_grid, l_flat, l_fgids, l_invC, _ = _build_tier(large, l_rmax)
    s_cinvC = s_invC / _COARSE_F
    s_ngrid = len(s_grid)
    s_ncgrid = len(s_cgrid)
    l_ngrid = len(l_grid)
    # average entities per grid cell (used to price box-scan vs flat-slice)
    s_ng = len(small)
    l_ng = len(large)
    s_avg_fine = (s_ng / s_ngrid) if s_ngrid else 0.0
    s_avg_coarse = (s_ng / s_ncgrid) if s_ncgrid else 0.0
    l_avg_fine = (l_ng / l_ngrid) if l_ngrid else 0.0

    # --- 2. same-tier pairs (SS, LL) ---
    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0
    s_tier_gids = {ent[5] for ent in small}
    l_tier_gids = {ent[5] for ent in large}
    pair_count, pair_energy, pair_checksum = _same_tier_pairs(
        s_grid, s_tier_gids, pair_count, pair_energy, pair_checksum
    )
    pair_count, pair_energy, pair_checksum = _same_tier_pairs(
        l_grid, l_tier_gids, pair_count, pair_energy, pair_checksum
    )

    # --- 3. pairs: large x small, cost-compared scan over tied small grids ---
    if small and large:
        s_get = s_grid.get
        sc_get = s_cgrid.get
        s_nsmall = len(small)
        for eL, xL, yL, rL, mL, gL in large:
            R = rL + s_rmax
            # option A: fine grid
            fx0 = floor((xL - R) * s_invC)
            fx1 = floor((xL + R) * s_invC)
            fy0 = floor((yL - R) * s_invC)
            fy1 = floor((yL + R) * s_invC)
            fn = (fx1 - fx0 + 1) * (fy1 - fy0 + 1)
            # option B: coarse grid
            cx0 = floor((xL - R) * s_cinvC)
            cx1 = floor((xL + R) * s_cinvC)
            cy0 = floor((yL - R) * s_cinvC)
            cy1 = floor((yL + R) * s_cinvC)
            cn = (cx1 - cx0 + 1) * (cy1 - cy0 + 1)
            # option C: flat gid-ordered scan
            cost_fine = fn
            cost_coarse = cn * _COARSE_LOOKUP_COST
            cost_flat = _FLAT_FRAC * s_nsmall
            if cost_coarse <= cost_fine and cost_coarse <= cost_flat:
                cells = []
                for cx in range(cx0, cx1 + 1):
                    for cy in range(cy0, cy1 + 1):
                        cell = sc_get((cx, cy))
                        if cell is not None:
                            cells.append(cell[1])
                for cell_ents in cells:
                    for eS, xS, yS, rS, mS, gS in cell_ents:
                        if gS == gL:
                            continue
                        RR = rL + rS
                        dx = xL - xS
                        if dx > RR or dx < -RR:
                            continue
                        dy = yL - yS
                        if dy > RR or dy < -RR:
                            continue
                        d = hypot(dx, dy)
                        if d <= RR:
                            pair_count += 1
                            pair_energy += mL * mS / (1.0 + d)
                            if eL < eS:
                                a, b = eL, eS
                            else:
                                a, b = eS, eL
                            pair_checksum ^= ((a * A) ^ (b * B)) & MASK
                continue
            if cost_fine <= cost_flat:
                cells = []
                for cx in range(fx0, fx1 + 1):
                    for cy in range(fy0, fy1 + 1):
                        cell = s_get((cx, cy))
                        if cell is not None:
                            cells.append(cell[1])
                for cell_ents in cells:
                    for eS, xS, yS, rS, mS, gS in cell_ents:
                        if gS == gL:
                            continue
                        RR = rL + rS
                        dx = xL - xS
                        if dx > RR or dx < -RR:
                            continue
                        dy = yL - yS
                        if dy > RR or dy < -RR:
                            continue
                        d = hypot(dx, dy)
                        if d <= RR:
                            pair_count += 1
                            pair_energy += (mL * mS) / (1.0 + d)
                            if eL < eS:
                                a, b = eL, eS
                            else:
                                a, b = eS, eL
                            pair_checksum ^= ((a * A) ^ (b * B)) & MASK
                continue
            for eS, xS, yS, rS, mS, gS in s_cflat:
                if gS == gL:
                    continue
                RR = rL + rS
                dx = xL - xS
                if dx > RR or dx < -RR:
                    continue
                dy = yL - yS
                if dy > RR or dy < -RR:
                    continue
                d = hypot(dx, dy)
                if d <= RR:
                    pair_count += 1
                    pair_energy += (mL * mS) / (1.0 + d)
                    if eL < eS:
                        a, b = eL, eS
                    else:
                        a, b = eS, eL
                    pair_checksum ^= ((a * A) ^ (b * B)) & MASK

    # --- 4. queries ---
    query_results: list[QueryResult] = []
    inf = float("inf")
    s_get = s_grid.get
    sc_get = s_cgrid.get
    l_get = l_grid.get
    for qx, qy, qr, glo, ghi in queries:
        count = 0
        msum = 0.0
        best = inf
        beste = -1
        if glo <= ghi:
            # ---- small tier ----
            if small:
                R = qr + s_rmax
                cx0 = floor((qx - R) * s_invC)
                cx1 = floor((qx + R) * s_invC)
                cy0 = floor((qy - R) * s_invC)
                cy1 = floor((qy + R) * s_invC)
                nx = cx1 - cx0 + 1
                ny = cy1 - cy0 + 1
                if nx > _COARSE_EDGE or ny > _COARSE_EDGE:
                    cx0 = floor((qx - R) * s_cinvC)
                    cx1 = floor((qx + R) * s_cinvC)
                    cy0 = floor((qy - R) * s_cinvC)
                    cy1 = floor((qy + R) * s_cinvC)
                    nx = cx1 - cx0 + 1
                    ny = cy1 - cy0 + 1
                    if nx * ny * s_avg_coarse > _FLAT_FRAC * (s_ng or 1) or nx * ny > _COARSE_FLAT_MAX:
                        lo = bisect_left(s_cfgids, glo)
                        hi = bisect_right(s_cfgids, ghi)
                        for eid, x, y, r, mass, gid in s_cflat[lo:hi]:
                            R2 = r + qr
                            dx = x - qx
                            if dx > R2 or dx < -R2:
                                continue
                            dy = y - qy
                            if dy > R2 or dy < -R2:
                                continue
                            d = hypot(dx, dy)
                            if d <= R2:
                                count += 1
                                msum += mass
                                score = d - r
                                if score < best or (score == best and eid < beste):
                                    best = score
                                    beste = eid
                    else:
                        for cx in range(cx0, cx1 + 1):
                            for cy in range(cy0, cy1 + 1):
                                cell = sc_get((cx, cy))
                                if cell is None:
                                    continue
                                bx0 = cell[2]
                                by0 = cell[3]
                                bx1 = cell[4]
                                by1 = cell[5]
                                crmax = cell[6]
                                # bbox-based skip: nearest point of cell bbox to query
                                if qx < bx0:
                                    ddx = bx0 - qx
                                elif qx > bx1:
                                    ddx = qx - bx1
                                else:
                                    ddx = 0.0
                                if qy < by0:
                                    ddy = by0 - qy
                                elif qy > by1:
                                    ddy = qy - by1
                                else:
                                    ddy = 0.0
                                # hit requires d <= r + qr with r <= rmax_cell
                                if ddx * ddx + ddy * ddy > (crmax + qr) ** 2:
                                    continue
                                part = _slice_part(cell, glo, ghi)
                                if part is None:
                                    continue
                                for eid, x, y, r, mass, gid in part:
                                    R2 = r + qr
                                    dx = x - qx
                                    if dx > R2 or dx < -R2:
                                        continue
                                    dy = y - qy
                                    if dy > R2 or dy < -R2:
                                        continue
                                    d = hypot(dx, dy)
                                    if d <= R2:
                                        count += 1
                                        msum += mass
                                        score = d - r
                                        if score < best or (score == best and eid < beste):
                                            best = score
                                            beste = eid
                elif nx * ny * s_avg_fine > _FLAT_FRAC * (s_ng or 1) or nx * ny > _FINE_FLAT_MAX:
                    lo = bisect_left(s_fgids, glo)
                    hi = bisect_right(s_fgids, ghi)
                    for eid, x, y, r, mass, gid in s_flat[lo:hi]:
                        R2 = r + qr
                        dx = x - qx
                        if dx > R2 or dx < -R2:
                            continue
                        dy = y - qy
                        if dy > R2 or dy < -R2:
                            continue
                        d = hypot(dx, dy)
                        if d <= R2:
                            count += 1
                            msum += mass
                            score = d - r
                            if score < best or (score == best and eid < beste):
                                best = score
                                beste = eid
                else:
                    for cx in range(cx0, cx1 + 1):
                        for cy in range(cy0, cy1 + 1):
                            cell = s_get((cx, cy))
                            if cell is None:
                                continue
                            part = _slice_part(cell, glo, ghi)
                            if part is None:
                                continue
                            for eid, x, y, r, mass, gid in part:
                                R2 = r + qr
                                dx = x - qx
                                if dx > R2 or dx < -R2:
                                    continue
                                dy = y - qy
                                if dy > R2 or dy < -R2:
                                    continue
                                d = hypot(dx, dy)
                                if d <= R2:
                                    count += 1
                                    msum += mass
                                    score = d - r
                                    if score < best or (score == best and eid < beste):
                                        best = score
                                        beste = eid

            # ---- large tier via global l_grid box scan ----
            if large:
                R = qr + l_rmax
                cx0 = floor((qx - R) * l_invC)
                cx1 = floor((qx + R) * l_invC)
                cy0 = floor((qy - R) * l_invC)
                cy1 = floor((qy + R) * l_invC)
                nx = cx1 - cx0 + 1
                ny = cy1 - cy0 + 1
                if nx * ny * l_avg_fine > _FLAT_FRAC * (l_ng or 1) or nx * ny > _FINE_FLAT_MAX:
                    lo = bisect_left(l_fgids, glo)
                    hi = bisect_right(l_fgids, ghi)
                    for eid, x, y, r, mass, gid in l_flat[lo:hi]:
                        R2 = r + qr
                        dx = x - qx
                        if dx > R2 or dx < -R2:
                            continue
                        dy = y - qy
                        if dy > R2 or dy < -R2:
                            continue
                        d = hypot(dx, dy)
                        if d <= R2:
                            count += 1
                            msum += mass
                            score = d - r
                            if score < best or (score == best and eid < beste):
                                best = score
                                beste = eid
                else:
                    for cx in range(cx0, cx1 + 1):
                        for cy in range(cy0, cy1 + 1):
                            cell = l_get((cx, cy))
                            if cell is None:
                                continue
                            part = _slice_part(cell, glo, ghi)
                            if part is None:
                                continue
                            for eid, x, y, r, mass, gid in part:
                                R2 = r + qr
                                dx = x - qx
                                if dx > R2 or dx < -R2:
                                    continue
                                dy = y - qy
                                if dy > R2 or dy < -R2:
                                    continue
                                d = hypot(dx, dy)
                                if d <= R2:
                                    count += 1
                                    msum += mass
                                    score = d - r
                                    if score < best or (score == best and eid < beste):
                                        best = score
                                        beste = eid
        query_results.append((count, round(msum, 6), beste))

    return {
        "query_results": query_results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum,
    }
