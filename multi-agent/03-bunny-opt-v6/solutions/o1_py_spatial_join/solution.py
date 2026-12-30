"""Optimized pure-Python 3.12 spatial join & range analytics (stdlib only).

Uses adaptive two-tier spatial hashing (fine small-entity grid + optional coarse
4x acceleration grid + separate large-entity grid), forward-only half-neighborhood
pairing (zero deduplication), squared-distance pre-filtering with exact math.hypot
verification, and giant-query fallback to occupied-cell iteration.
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

# Record layout inside spatial grids: (x, y, r, mass, gid, eid)
_Rec = tuple[float, float, float, float, int, int]

_DIST_SQ_EPS = 1.000000000001
_CELL_PAD = 1.000001


def _build_grid(
    recs: list[_Rec],
    cs: float,
    min_x: float,
    max_x: float,
    min_y: float,
    max_y: float,
) -> tuple[dict[int, list[_Rec]], float, int, int, int]:
    """Build an integer-keyed 2D spatial hash grid with 1-based cell indices."""
    inv_cs = 1.0 / cs
    max_cx = int((max_x - min_x) * inv_cs) + 1
    max_cy = int((max_y - min_y) * inv_cs) + 1
    stride = max_cy + 3
    grid: dict[int, list[_Rec]] = {}
    for rec in recs:
        cx = int((rec[0] - min_x) * inv_cs) + 1
        cy = int((rec[1] - min_y) * inv_cs) + 1
        key = cx * stride + cy
        bucket = grid.get(key)
        if bucket is None:
            grid[key] = [rec]
        else:
            bucket.append(rec)
    return grid, inv_cs, max_cx, max_cy, stride


def _self_grid_pairs(
    grid: dict[int, list[_Rec]],
    stride: int,
) -> tuple[int, float, int]:
    """Count/accumulate all colliding cross-group pairs within a grid.

    Assumes cell_size > 2 * max_radius so every colliding pair lies either in
    the same cell or in one of the 4 strictly-forward neighbor cells.
    """
    hypot = math.hypot
    grid_get = grid.get
    eps = _DIST_SQ_EPS
    mul_a = CHECKSUM_MUL_A
    mul_b = CHECKSUM_MUL_B
    mask = CHECKSUM_MASK

    s_m1 = stride - 1
    s_p1 = stride + 1

    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0

    for key, cell in grid.items():
        clen = len(cell)
        if clen > 1:
            for i in range(clen - 1):
                xi, yi, ri, mi, gi, ei = cell[i]
                for j in range(i + 1, clen):
                    xj, yj, rj, mj, gj, ej = cell[j]
                    if gi != gj:
                        dx = xi - xj
                        dy = yi - yj
                        rs = ri + rj
                        if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                            d = hypot(dx, dy)
                            if d <= rs:
                                pair_count += 1
                                pair_energy += (mi * mj) / (1.0 + d)
                                if ei < ej:
                                    pair_checksum ^= ((ei * mul_a) ^ (ej * mul_b)) & mask
                                else:
                                    pair_checksum ^= ((ej * mul_a) ^ (ei * mul_b)) & mask

        for nkey in (key + 1, key + s_m1, key + stride, key + s_p1):
            ncell = grid_get(nkey)
            if ncell is not None:
                for xi, yi, ri, mi, gi, ei in cell:
                    for xj, yj, rj, mj, gj, ej in ncell:
                        if gi != gj:
                            dx = xi - xj
                            dy = yi - yj
                            rs = ri + rj
                            if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                d = hypot(dx, dy)
                                if d <= rs:
                                    pair_count += 1
                                    pair_energy += (mi * mj) / (1.0 + d)
                                    if ei < ej:
                                        pair_checksum ^= ((ei * mul_a) ^ (ej * mul_b)) & mask
                                    else:
                                        pair_checksum ^= ((ej * mul_a) ^ (ei * mul_b)) & mask

    return pair_count, pair_energy, pair_checksum


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    """Compute exact circle-query aggregates and cross-group pair collision metrics."""
    n = len(entities)
    if n == 0:
        return {
            "query_results": [(0, 0.0, -1)] * len(queries),
            "pair_count": 0,
            "pair_energy": 0.0,
            "pair_checksum": 0,
        }

    hypot = math.hypot
    floor = math.floor
    inf = float("inf")
    eps = _DIST_SQ_EPS
    mul_a = CHECKSUM_MUL_A
    mul_b = CHECKSUM_MUL_B
    mask = CHECKSUM_MASK

    # Detect single-group shortcut & bimodal radius tails
    first_gid = entities[0][5]
    single_group = True
    radii = [0.0] * n
    for idx, e in enumerate(entities):
        radii[idx] = e[3]
        if e[5] != first_gid:
            single_group = False

    radii.sort()
    max_r = radii[-1]
    p90_r = radii[(n * 9) // 10]
    p75_r = radii[(n * 3) // 4]

    if max_r > 1.8 * p90_r and max_r > 0.0:
        r_cut = p90_r * 1.15
    elif max_r > 1.6 * p75_r and max_r > 0.0:
        r_cut = p75_r * 1.15
    else:
        r_cut = max_r

    if r_cut < max_r:
        small: list[_Rec] = []
        large: list[_Rec] = []
        s_app = small.append
        l_app = large.append
        for eid, x, y, r, mass, gid in entities:
            rec: _Rec = (x, y, r, mass, gid, eid)
            if r <= r_cut:
                s_app(rec)
            else:
                l_app(rec)
    else:
        small = [(x, y, r, mass, gid, eid) for eid, x, y, r, mass, gid in entities]
        large = []

    ns = len(small)
    nl = len(large)

    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0

    # --- Build fine spatial grid for small tier ---
    grid: dict[int, list[_Rec]] = {}
    coarse_grid: dict[int, list[_Rec]] | None = None
    large_grid: dict[int, list[_Rec]] = {}

    min_x = max_x = min_y = max_y = 0.0
    max_small_r = 0.0
    cs = inv_cs = 0.0
    f_max_cx = f_max_cy = stride = 1

    coarse_cs = inv_coarse = 0.0
    c_max_cx = c_max_cy = coarse_stride = 1

    l_min_x = l_max_x = l_min_y = l_max_y = 0.0
    max_large_r = 0.0
    inv_lcs = 0.0
    l_max_cx = l_max_cy = l_stride = 1

    if ns > 0:
        min_x = max_x = small[0][0]
        min_y = max_y = small[0][1]
        max_small_r = small[0][2]
        for x, y, r, _, _, _ in small:
            if x < min_x:
                min_x = x
            elif x > max_x:
                max_x = x
            if y < min_y:
                min_y = y
            elif y > max_y:
                max_y = y
            if r > max_small_r:
                max_small_r = r

        span = max(max_x - min_x, max_y - min_y)
        # Strict margin above 2 * max_small_r guarantees all collisions fit in 3x3 cells
        cs = max(
            2.0 * max_small_r * _CELL_PAD + 1e-9,
            span / max(1.0, math.sqrt(ns) * 2.0),
            1e-6,
        )
        if span / cs > 1e7:
            cs = span / 1e7

        grid, inv_cs, f_max_cx, f_max_cy, stride = _build_grid(
            small, cs, min_x, max_x, min_y, max_y
        )

        # Build 4x coarse grid if large entities or large queries will benefit
        need_coarse = (nl > 0 and max_r > 2.5 * cs) or any(
            qr > 2.5 * cs for _, _, qr, _, _ in queries
        )
        if need_coarse:
            coarse_cs = cs * 4.0
            coarse_grid, inv_coarse, c_max_cx, c_max_cy, coarse_stride = _build_grid(
                small, coarse_cs, min_x, max_x, min_y, max_y
            )

    # --- Build dedicated grid for large tier ---
    if nl > 0:
        l_min_x = l_max_x = large[0][0]
        l_min_y = l_max_y = large[0][1]
        max_large_r = large[0][2]
        for x, y, r, _, _, _ in large:
            if x < l_min_x:
                l_min_x = x
            elif x > l_max_x:
                l_max_x = x
            if y < l_min_y:
                l_min_y = y
            elif y > l_max_y:
                l_max_y = y
            if r > max_large_r:
                max_large_r = r

        l_span = max(l_max_x - l_min_x, l_max_y - l_min_y)
        l_cs = max(
            2.0 * max_large_r * _CELL_PAD + 1e-9,
            l_span / max(1.0, math.sqrt(nl) * 1.5),
            1e-6,
        )
        if l_span / l_cs > 1e7:
            l_cs = l_span / 1e7

        large_grid, inv_lcs, l_max_cx, l_max_cy, l_stride = _build_grid(
            large, l_cs, l_min_x, l_max_x, l_min_y, l_max_y
        )

    # --- Pair collision analytics ---
    if not single_group:
        if ns > 1:
            pc, pe, px = _self_grid_pairs(grid, stride)
            pair_count += pc
            pair_energy += pe
            pair_checksum ^= px

        if nl > 1:
            pc, pe, px = _self_grid_pairs(large_grid, l_stride)
            pair_count += pc
            pair_energy += pe
            pair_checksum ^= px

        if nl > 0 and ns > 0:
            grid_get = grid.get
            use_coarse = coarse_grid is not None
            g_ref = coarse_grid if use_coarse else grid
            g_get = g_ref.get
            g_inv = inv_coarse if use_coarse else inv_cs
            g_stride = coarse_stride if use_coarse else stride
            g_max_cx = c_max_cx if use_coarse else f_max_cx
            g_max_cy = c_max_cy if use_coarse else f_max_cy
            n_g_cells = len(g_ref)
            n_f_cells = len(grid)

            for xi, yi, ri, mi, gi, ei in large:
                reach = (ri + max_small_r) * _CELL_PAD + 1e-9
                if use_coarse and reach <= 2.0 * cs:
                    cx0 = max(1, floor((xi - reach - min_x) * inv_cs) + 1)
                    cx1 = min(f_max_cx, floor((xi + reach - min_x) * inv_cs) + 1)
                    cy0 = max(1, floor((yi - reach - min_y) * inv_cs) + 1)
                    cy1 = min(f_max_cy, floor((yi + reach - min_y) * inv_cs) + 1)
                    if cx0 > cx1 or cy0 > cy1:
                        continue
                    if (cx1 - cx0 + 1) * (cy1 - cy0 + 1) > n_f_cells:
                        for cell in grid.values():
                            for xj, yj, rj, mj, gj, ej in cell:
                                if gi != gj:
                                    dx = xi - xj
                                    dy = yi - yj
                                    rs = ri + rj
                                    if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                        d = hypot(dx, dy)
                                        if d <= rs:
                                            pair_count += 1
                                            pair_energy += (mi * mj) / (1.0 + d)
                                            if ei < ej:
                                                pair_checksum ^= ((ei * mul_a) ^ (ej * mul_b)) & mask
                                            else:
                                                pair_checksum ^= ((ej * mul_a) ^ (ei * mul_b)) & mask
                    else:
                        for cx in range(cx0, cx1 + 1):
                            base = cx * stride
                            for cy in range(cy0, cy1 + 1):
                                cell = grid_get(base + cy)
                                if cell is not None:
                                    for xj, yj, rj, mj, gj, ej in cell:
                                        if gi != gj:
                                            dx = xi - xj
                                            dy = yi - yj
                                            rs = ri + rj
                                            if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                                d = hypot(dx, dy)
                                                if d <= rs:
                                                    pair_count += 1
                                                    pair_energy += (mi * mj) / (1.0 + d)
                                                    if ei < ej:
                                                        pair_checksum ^= ((ei * mul_a) ^ (ej * mul_b)) & mask
                                                    else:
                                                        pair_checksum ^= ((ej * mul_a) ^ (ei * mul_b)) & mask
                else:
                    cx0 = max(1, floor((xi - reach - min_x) * g_inv) + 1)
                    cx1 = min(g_max_cx, floor((xi + reach - min_x) * g_inv) + 1)
                    cy0 = max(1, floor((yi - reach - min_y) * g_inv) + 1)
                    cy1 = min(g_max_cy, floor((yi + reach - min_y) * g_inv) + 1)
                    if cx0 > cx1 or cy0 > cy1:
                        continue
                    if (cx1 - cx0 + 1) * (cy1 - cy0 + 1) > n_g_cells:
                        for cell in g_ref.values():
                            for xj, yj, rj, mj, gj, ej in cell:
                                if gi != gj:
                                    dx = xi - xj
                                    dy = yi - yj
                                    rs = ri + rj
                                    if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                        d = hypot(dx, dy)
                                        if d <= rs:
                                            pair_count += 1
                                            pair_energy += (mi * mj) / (1.0 + d)
                                            if ei < ej:
                                                pair_checksum ^= ((ei * mul_a) ^ (ej * mul_b)) & mask
                                            else:
                                                pair_checksum ^= ((ej * mul_a) ^ (ei * mul_b)) & mask
                    else:
                        for cx in range(cx0, cx1 + 1):
                            base = cx * g_stride
                            for cy in range(cy0, cy1 + 1):
                                cell = g_get(base + cy)
                                if cell is not None:
                                    for xj, yj, rj, mj, gj, ej in cell:
                                        if gi != gj:
                                            dx = xi - xj
                                            dy = yi - yj
                                            rs = ri + rj
                                            if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                                d = hypot(dx, dy)
                                                if d <= rs:
                                                    pair_count += 1
                                                    pair_energy += (mi * mj) / (1.0 + d)
                                                    if ei < ej:
                                                        pair_checksum ^= ((ei * mul_a) ^ (ej * mul_b)) & mask
                                                    else:
                                                        pair_checksum ^= ((ej * mul_a) ^ (ei * mul_b)) & mask

    # --- Range queries ---
    query_results: list[QueryResult] = []
    q_app = query_results.append
    grid_get = grid.get
    n_fine_cells = len(grid)

    c_get = coarse_grid.get if coarse_grid is not None else None
    n_coarse_cells = len(coarse_grid) if coarse_grid is not None else 0

    lg_get = large_grid.get
    n_large_cells = len(large_grid)

    for qx, qy, qr, min_g, max_g in queries:
        if min_g > max_g:
            q_app((0, 0.0, -1))
            continue

        cnt = 0
        msum = 0.0
        best_score = inf
        best_eid = -1

        if ns > 0:
            reach = (qr + max_small_r) * _CELL_PAD + 1e-9
            if coarse_grid is not None and qr > 2.5 * cs:
                cx0 = max(1, floor((qx - reach - min_x) * inv_coarse) + 1)
                cx1 = min(c_max_cx, floor((qx + reach - min_x) * inv_coarse) + 1)
                cy0 = max(1, floor((qy - reach - min_y) * inv_coarse) + 1)
                cy1 = min(c_max_cy, floor((qy + reach - min_y) * inv_coarse) + 1)
                if cx0 <= cx1 and cy0 <= cy1:
                    if (cx1 - cx0 + 1) * (cy1 - cy0 + 1) > n_coarse_cells:
                        for cell in coarse_grid.values():
                            for x, y, r, mass, gid, eid in cell:
                                if min_g <= gid <= max_g:
                                    dx = x - qx
                                    dy = y - qy
                                    rs = r + qr
                                    if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                        d = hypot(dx, dy)
                                        if d <= rs:
                                            cnt += 1
                                            msum += mass
                                            score = d - r
                                            if score < best_score or (
                                                score == best_score and eid < best_eid
                                            ):
                                                best_score = score
                                                best_eid = eid
                    else:
                        assert c_get is not None
                        for cx in range(cx0, cx1 + 1):
                            base = cx * coarse_stride
                            for cy in range(cy0, cy1 + 1):
                                cell = c_get(base + cy)
                                if cell is not None:
                                    for x, y, r, mass, gid, eid in cell:
                                        if min_g <= gid <= max_g:
                                            dx = x - qx
                                            dy = y - qy
                                            rs = r + qr
                                            if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                                d = hypot(dx, dy)
                                                if d <= rs:
                                                    cnt += 1
                                                    msum += mass
                                                    score = d - r
                                                    if score < best_score or (
                                                        score == best_score and eid < best_eid
                                                    ):
                                                        best_score = score
                                                        best_eid = eid
            else:
                cx0 = max(1, floor((qx - reach - min_x) * inv_cs) + 1)
                cx1 = min(f_max_cx, floor((qx + reach - min_x) * inv_cs) + 1)
                cy0 = max(1, floor((qy - reach - min_y) * inv_cs) + 1)
                cy1 = min(f_max_cy, floor((qy + reach - min_y) * inv_cs) + 1)
                if cx0 <= cx1 and cy0 <= cy1:
                    if (cx1 - cx0 + 1) * (cy1 - cy0 + 1) > n_fine_cells:
                        for cell in grid.values():
                            for x, y, r, mass, gid, eid in cell:
                                if min_g <= gid <= max_g:
                                    dx = x - qx
                                    dy = y - qy
                                    rs = r + qr
                                    if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                        d = hypot(dx, dy)
                                        if d <= rs:
                                            cnt += 1
                                            msum += mass
                                            score = d - r
                                            if score < best_score or (
                                                score == best_score and eid < best_eid
                                            ):
                                                best_score = score
                                                best_eid = eid
                    else:
                        for cx in range(cx0, cx1 + 1):
                            base = cx * stride
                            for cy in range(cy0, cy1 + 1):
                                cell = grid_get(base + cy)
                                if cell is not None:
                                    for x, y, r, mass, gid, eid in cell:
                                        if min_g <= gid <= max_g:
                                            dx = x - qx
                                            dy = y - qy
                                            rs = r + qr
                                            if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                                d = hypot(dx, dy)
                                                if d <= rs:
                                                    cnt += 1
                                                    msum += mass
                                                    score = d - r
                                                    if score < best_score or (
                                                        score == best_score and eid < best_eid
                                                    ):
                                                        best_score = score
                                                        best_eid = eid

        if nl > 0:
            reach = (qr + max_large_r) * _CELL_PAD + 1e-9
            cx0 = max(1, floor((qx - reach - l_min_x) * inv_lcs) + 1)
            cx1 = min(l_max_cx, floor((qx + reach - l_min_x) * inv_lcs) + 1)
            cy0 = max(1, floor((qy - reach - l_min_y) * inv_lcs) + 1)
            cy1 = min(l_max_cy, floor((qy + reach - l_min_y) * inv_lcs) + 1)
            if cx0 <= cx1 and cy0 <= cy1:
                if (cx1 - cx0 + 1) * (cy1 - cy0 + 1) > n_large_cells:
                    for cell in large_grid.values():
                        for x, y, r, mass, gid, eid in cell:
                            if min_g <= gid <= max_g:
                                dx = x - qx
                                dy = y - qy
                                rs = r + qr
                                if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                    d = hypot(dx, dy)
                                    if d <= rs:
                                        cnt += 1
                                        msum += mass
                                        score = d - r
                                        if score < best_score or (
                                            score == best_score and eid < best_eid
                                        ):
                                            best_score = score
                                            best_eid = eid
                else:
                    for cx in range(cx0, cx1 + 1):
                        base = cx * l_stride
                        for cy in range(cy0, cy1 + 1):
                            cell = lg_get(base + cy)
                            if cell is not None:
                                for x, y, r, mass, gid, eid in cell:
                                    if min_g <= gid <= max_g:
                                        dx = x - qx
                                        dy = y - qy
                                        rs = r + qr
                                        if dx * dx + dy * dy <= rs * rs * eps + 1e-30:
                                            d = hypot(dx, dy)
                                            if d <= rs:
                                                cnt += 1
                                                msum += mass
                                                score = d - r
                                                if score < best_score or (
                                                    score == best_score and eid < best_eid
                                                ):
                                                    best_score = score
                                                    best_eid = eid

        q_app((cnt, round(msum, 6), best_eid))

    return {
        "query_results": query_results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum,
    }
