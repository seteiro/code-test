"""Radius-layered grid spatial join (fast path) with naive baseline fallback.

Round 2 design:
  * integer, collision-free, range-normalised grid keys with dense list / sparse
    dict duality
  * per-layer row index (sorted ``v`` + parallel cell lists) for O(rows*log) bbox
    scans instead of full bbox cell enumeration
  * prelinked forward-neighbour cells for same-layer pairing (self cell + the four
    forward neighbours (0,1),(1,-1),(1,0),(1,1)) -> each cell pair visited once
  * per-layer adaptive query dispatch: whole-range bucket -> bbox area (row index)
    -> non-empty-cell scan, with zero temporary per-query dispatch lists
  * cheap axis-wise rejection before math.hypot in both pairing and queries;
    acceptance decisions still use math.hypot so boundary semantics are exact
"""

from __future__ import annotations

import math
from bisect import bisect_left, bisect_right

from contract import (
    AnalyticsResult,
    CHECKSUM_MASK,
    CHECKSUM_MUL_A,
    CHECKSUM_MUL_B,
    Entity,
    Query,
    QueryResult,
)

_MAX_LAYERS = 8
_DENSE_LIMIT = 65536


def _naive(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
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


class _Layer:
    __slots__ = (
        "r_max",
        "cell_size",
        "inv",
        "grid",
        "dense",
        "bucket",
        "min_cx",
        "max_cx",
        "min_cy",
        "max_cy",
        "height",
        "n_occ",
        "occupied",
        "row_vs",
        "row_cs",
        "links",
    )

    def __init__(self, bucket, nextafter, floor, inf):
        r_max = bucket[-1][3]
        cell_size = nextafter(2.0 * r_max, inf)
        if r_max <= 0.0 or not (cell_size > 0.0):
            cell_size = 1.0
        inv = 1.0 / cell_size

        nb = len(bucket)
        cx_arr = [0] * nb
        cy_arr = [0] * nb
        min_cx = max_cx = min_cy = max_cy = 0
        for i, rec in enumerate(bucket):
            cx = floor(rec[1] * inv)
            cy = floor(rec[2] * inv)
            cx_arr[i] = cx
            cy_arr[i] = cy
            if i == 0:
                min_cx = max_cx = cx
                min_cy = max_cy = cy
            else:
                if cx < min_cx:
                    min_cx = cx
                elif cx > max_cx:
                    max_cx = cx
                if cy < min_cy:
                    min_cy = cy
                elif cy > max_cy:
                    max_cy = cy

        width = max_cx - min_cx + 1
        height = max_cy - min_cy + 1
        span = width * height
        dense = span <= 4 * nb + 1024 and span <= _DENSE_LIMIT

        if dense:
            grid: object = [None] * span
            get = grid.__getitem__
        else:
            grid = {}
            get = grid.get

        for i in range(nb):
            rec = bucket[i]
            key = (cx_arr[i] - min_cx) * height + (cy_arr[i] - min_cy)
            cell = get(key)
            if cell is None:
                grid[key] = [rec]
            else:
                cell.append(rec)

        occupied = []
        if dense:
            for k, cell in enumerate(grid):
                if cell is not None:
                    occupied.append((k // height + min_cx, k % height + min_cy, k, cell))
        else:
            for k, cell in grid.items():
                occupied.append((k // height + min_cx, k % height + min_cy, k, cell))

        # Row index: per relative row u, sorted v positions and parallel cells.
        rv = [[] for _ in range(width)]
        rc = [[] for _ in range(width)]
        for cu, cv, _k, cell in occupied:
            u = cu - min_cx
            rv[u].append(cv - min_cy)
            rc[u].append(cell)
        row_vs = [None] * width
        row_cs = [None] * width
        for u in range(width):
            vv = rv[u]
            if len(vv) > 1 and not dense:
                pairs = sorted(zip(vv, rc[u]))
                row_vs[u] = [p[0] for p in pairs]
                row_cs[u] = [p[1] for p in pairs]
            else:
                # dense layers enumerate grid keys in ascending order => already sorted
                row_vs[u] = vv
                row_cs[u] = rc[u]

        # Prelink forward neighbour cells for same-layer pairing.
        links = []
        for cu, cv, _k, _cell in occupied:
            nb_cells = []
            for du, dv in ((0, 1), (1, -1), (1, 0), (1, 1)):
                nu = cu + du
                if nu > max_cx:
                    continue
                nv = cv + dv
                if nv < min_cy or nv > max_cy:
                    continue
                nkey = (nu - min_cx) * height + (nv - min_cy)
                oc = grid[nkey] if dense else grid.get(nkey)
                if oc is not None:
                    nb_cells.append(oc)
            links.append(nb_cells)

        self.r_max = r_max
        self.cell_size = cell_size
        self.inv = inv
        self.grid = grid
        self.dense = dense
        self.bucket = bucket
        self.min_cx = min_cx
        self.max_cx = max_cx
        self.min_cy = min_cy
        self.max_cy = max_cy
        self.height = height
        self.n_occ = len(occupied)
        self.occupied = occupied
        self.row_vs = row_vs
        self.row_cs = row_cs
        self.links = links


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    """Compute circle-query aggregates and cross-group entity collision metrics."""
    n = len(entities)
    if n < 64:
        return _naive(entities, queries)

    hypot = math.hypot
    floor = math.floor
    nextafter = math.nextafter
    inf = math.inf
    mask = CHECKSUM_MASK
    mul_a = CHECKSUM_MUL_A
    mul_b = CHECKSUM_MUL_B

    # Compact records: (eid, x, y, r, mass, gid, ca, cb)
    records = [
        (
            eid,
            x,
            y,
            r,
            mass,
            gid,
            (eid * mul_a) & mask,
            (eid * mul_b) & mask,
        )
        for eid, x, y, r, mass, gid in entities
    ]
    records.sort(key=lambda rec: rec[3])

    # Radius layering.
    layer_buckets: list[list[tuple]] = [[]]
    bases: list[float] = []
    base = 0.0
    for rec in records:
        r = rec[3]
        if not bases:
            bases.append(r if r > 0.0 else 0.0)
            base = bases[0]
            layer_buckets[-1].append(rec)
            continue
        if r > 4.0 * base and len(layer_buckets) < _MAX_LAYERS:
            bases.append(r)
            base = r
            layer_buckets.append([rec])
        else:
            layer_buckets[-1].append(rec)

    layers = [
        _Layer(bucket, nextafter, floor, inf)
        for bucket in layer_buckets
        if bucket
    ]
    num_layers = len(layers)

    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0

    distinct_gids = set(rec[5] for rec in records)
    if len(distinct_gids) > 1:
        # ---- Same layer: cell-driven over the forward half neighbourhood.
        for layer in layers:
            occ = layer.occupied
            links = layer.links
            for oi in range(len(occ)):
                cell = occ[oi][3]
                clen = len(cell)
                for i in range(clen - 1):
                    t = cell[i]
                    eid = t[0]
                    x = t[1]
                    y = t[2]
                    r = t[3]
                    mass = t[4]
                    gid = t[5]
                    ca = t[6]
                    cb = t[7]
                    for j in range(i + 1, clen):
                        o = cell[j]
                        if o[5] == gid:
                            continue
                        reach = r + o[3]
                        dx = x - o[1]
                        if -reach <= dx <= reach:
                            dy = y - o[2]
                            if -reach <= dy <= reach:
                                d = hypot(dx, dy)
                                if d <= reach:
                                    pair_count += 1
                                    pair_energy += (mass * o[4]) / (1.0 + d)
                                    if eid < o[0]:
                                        pair_checksum ^= ca ^ o[7]
                                    else:
                                        pair_checksum ^= o[6] ^ cb
                for oc in links[oi]:
                    for i in range(clen):
                        t = cell[i]
                        eid = t[0]
                        x = t[1]
                        y = t[2]
                        r = t[3]
                        mass = t[4]
                        gid = t[5]
                        ca = t[6]
                        cb = t[7]
                        for j in range(len(oc)):
                            o = oc[j]
                            if o[5] == gid:
                                continue
                            reach = r + o[3]
                            dx = x - o[1]
                            if -reach <= dx <= reach:
                                dy = y - o[2]
                                if -reach <= dy <= reach:
                                    d = hypot(dx, dy)
                                    if d <= reach:
                                        pair_count += 1
                                        pair_energy += (mass * o[4]) / (1.0 + d)
                                        if eid < o[0]:
                                            pair_checksum ^= ca ^ o[7]
                                        else:
                                            pair_checksum ^= o[6] ^ cb

        # ---- Cross layer: finer layer -> coarser layer, each pair once.
        for a in range(num_layers):
            la = layers[a]
            len_occ_a = len(la.occupied)
            for b in range(a + 1, num_layers):
                lb = layers[b]
                inv_b = lb.inv
                bmin_cx = lb.min_cx
                bmax_cx = lb.max_cx
                bmin_cy = lb.min_cy
                bmax_cy = lb.max_cy
                r_max_b = lb.r_max
                n_occ_b = lb.n_occ
                lb_bucket = lb.bucket
                lb_occupied = lb.occupied
                rvs_b = lb.row_vs
                rcs_b = lb.row_cs
                for oi in range(len_occ_a):
                    cell_a = la.occupied[oi][3]
                    for t in cell_a:
                        eid = t[0]
                        x = t[1]
                        y = t[2]
                        r = t[3]
                        mass = t[4]
                        gid = t[5]
                        ca = t[6]
                        cb = t[7]
                        reach_b = nextafter(r + r_max_b, inf)
                        lo_cx = floor(nextafter(x - reach_b, -inf) * inv_b)
                        hi_cx = floor(nextafter(x + reach_b, inf) * inv_b)
                        lo_cy = floor(nextafter(y - reach_b, -inf) * inv_b)
                        hi_cy = floor(nextafter(y + reach_b, inf) * inv_b)
                        if lo_cx < bmin_cx:
                            lo_cx = bmin_cx
                        if hi_cx > bmax_cx:
                            hi_cx = bmax_cx
                        if lo_cy < bmin_cy:
                            lo_cy = bmin_cy
                        if hi_cy > bmax_cy:
                            hi_cy = bmax_cy
                        if lo_cx > hi_cx or lo_cy > hi_cy:
                            continue
                        if (
                            lo_cx == bmin_cx
                            and hi_cx == bmax_cx
                            and lo_cy == bmin_cy
                            and hi_cy == bmax_cy
                        ):
                            cell_iter = (lb_bucket,)
                        else:
                            area = (hi_cx - lo_cx + 1) * (hi_cy - lo_cy + 1)
                            if area <= n_occ_b:
                                u0 = lo_cx - bmin_cx
                                u1 = hi_cx - bmin_cx
                                v0 = lo_cy - bmin_cy
                                v1 = hi_cy - bmin_cy
                                cells_list = []
                                for u in range(u0, u1 + 1):
                                    vs = rvs_b[u]
                                    if not vs:
                                        continue
                                    cs = rcs_b[u]
                                    if vs[0] >= v0:
                                        if vs[-1] <= v1:
                                            cells_list.extend(cs)
                                        elif vs[0] <= v1:
                                            cells_list.extend(cs[:bisect_right(vs, v1)])
                                    elif vs[-1] >= v0:
                                        cells_list.extend(
                                            cs[bisect_left(vs, v0):bisect_right(vs, v1)]
                                        )
                                cell_iter = cells_list
                            else:
                                cell_iter = [
                                    oc[3]
                                    for oc in lb_occupied
                                    if lo_cx <= oc[0] <= hi_cx and lo_cy <= oc[1] <= hi_cy
                                ]
                        for oc in cell_iter:
                            for o in oc:
                                if o[5] == gid:
                                    continue
                                reach = r + o[3]
                                dx = x - o[1]
                                if -reach <= dx <= reach:
                                    dy = y - o[2]
                                    if -reach <= dy <= reach:
                                        d = hypot(dx, dy)
                                        if d <= reach:
                                            pair_count += 1
                                            pair_energy += (mass * o[4]) / (1.0 + d)
                                            if eid < o[0]:
                                                pair_checksum ^= ca ^ o[7]
                                            else:
                                                pair_checksum ^= o[6] ^ cb

    # ---- Query stage ----
    query_results: list[QueryResult] = []
    for qx, qy, qr, min_gid, max_gid in queries:
        if min_gid > max_gid:
            query_results.append((0, 0.0, -1))
            continue
        count = 0
        mass_sum = 0.0
        best_score = inf
        best_eid = -1

        for layer in layers:
            inv = layer.inv
            reach = nextafter(qr + layer.r_max, inf)
            lo_cx = floor(nextafter(qx - reach, -inf) * inv)
            hi_cx = floor(nextafter(qx + reach, inf) * inv)
            lo_cy = floor(nextafter(qy - reach, -inf) * inv)
            hi_cy = floor(nextafter(qy + reach, inf) * inv)

            min_cx = layer.min_cx
            max_cx = layer.max_cx
            min_cy = layer.min_cy
            max_cy = layer.max_cy
            if lo_cx < min_cx:
                lo_cx = min_cx
            if hi_cx > max_cx:
                hi_cx = max_cx
            if lo_cy < min_cy:
                lo_cy = min_cy
            if hi_cy > max_cy:
                hi_cy = max_cy
            if lo_cx > hi_cx or lo_cy > hi_cy:
                continue

            # Covers the whole occupied range: scan the bucket directly.
            if (
                lo_cx == min_cx
                and hi_cx == max_cx
                and lo_cy == min_cy
                and hi_cy == max_cy
            ):
                for t in layer.bucket:
                    gid = t[5]
                    if min_gid <= gid <= max_gid:
                        r = t[3]
                        rq = r + qr
                        dx = t[1] - qx
                        if -rq <= dx <= rq:
                            dy = t[2] - qy
                            if -rq <= dy <= rq:
                                d = hypot(dx, dy)
                                if d <= rq:
                                    count += 1
                                    mass_sum += t[4]
                                    score = d - r
                                    if score < best_score or (
                                        score == best_score and t[0] < best_eid
                                    ):
                                        best_score = score
                                        best_eid = t[0]
                continue

            area = (hi_cx - lo_cx + 1) * (hi_cy - lo_cy + 1)
            if area <= layer.n_occ:
                u0 = lo_cx - min_cx
                u1 = hi_cx - min_cx
                v0 = lo_cy - min_cy
                v1 = hi_cy - min_cy
                rvs = layer.row_vs
                rcs = layer.row_cs
                for u in range(u0, u1 + 1):
                    vs = rvs[u]
                    if not vs:
                        continue
                    cs = rcs[u]
                    if vs[0] >= v0:
                        if vs[-1] <= v1:
                            cell_iter = cs
                        elif vs[0] <= v1:
                            cell_iter = cs[:bisect_right(vs, v1)]
                        else:
                            continue
                    elif vs[-1] >= v0:
                        cell_iter = cs[bisect_left(vs, v0):bisect_right(vs, v1)]
                    else:
                        continue
                    for cell in cell_iter:
                        for t in cell:
                            gid = t[5]
                            if min_gid <= gid <= max_gid:
                                r = t[3]
                                rq = r + qr
                                dx = t[1] - qx
                                if -rq <= dx <= rq:
                                    dy = t[2] - qy
                                    if -rq <= dy <= rq:
                                        d = hypot(dx, dy)
                                        if d <= rq:
                                            count += 1
                                            mass_sum += t[4]
                                            score = d - r
                                            if score < best_score or (
                                                score == best_score and t[0] < best_eid
                                            ):
                                                best_score = score
                                                best_eid = t[0]
            else:
                for cu, cv, _nk, cell in layer.occupied:
                    if lo_cx <= cu <= hi_cx and lo_cy <= cv <= hi_cy:
                        for t in cell:
                            gid = t[5]
                            if min_gid <= gid <= max_gid:
                                r = t[3]
                                rq = r + qr
                                dx = t[1] - qx
                                if -rq <= dx <= rq:
                                    dy = t[2] - qy
                                    if -rq <= dy <= rq:
                                        d = hypot(dx, dy)
                                        if d <= rq:
                                            count += 1
                                            mass_sum += t[4]
                                            score = d - r
                                            if score < best_score or (
                                                score == best_score and t[0] < best_eid
                                            ):
                                                best_score = score
                                                best_eid = t[0]

        query_results.append((count, round(mass_sum, 6), best_eid))

    return {
        "query_results": query_results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum,
    }
