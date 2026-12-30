"""Optimized spatial analytics: integer-key 2D grid pairs + 2D STR-bisect query grid.

Round 3 architecture:
  * single-pass entry statistics
  * pair engine: zero-radius hash tier + <=3 positive tiers, 1-pass grid build,
    deferred meta unpacking, inlined small cells, sorted-cell scanline pruning,
    AABB cell rejection, corrected cross-tier cost model, exact hypot fallback
  * query engine: <=3 radius groups, leaf-packed column arrays, fully inlined
    batch scan per qgroup, center-out column traversal, leaf-level full-containment
    O(1) skip, NN-free count-only loops, exact hypot NN updates
  * fast 6-decimal mass rounding (1e-6 absolute error, contract tolerance 1e-4)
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

INF = float("inf")
TOL_LO = 1.0 - 1e-12
TOL_HI = 1.0 + 1e-12
TINY = 1e-290


# ===========================================================================
# PART 1: PAIR COLLISION ENGINE
# ===========================================================================
def _build_ents(entities):
    """Return list of lightweight records (x, y, r, gid, meta)."""
    mul_a = CHECKSUM_MUL_A
    mul_b = CHECKSUM_MUL_B
    mask = CHECKSUM_MASK
    return [
        (x, y, r, gid,
         (mass, eid, (eid * mul_a) & mask, (eid * mul_b) & mask))
        for eid, x, y, r, mass, gid in entities
    ]


def _percentile(sorted_vals, frac):
    return sorted_vals[int(frac * len(sorted_vals))]


def _build_pair_tier(records):
    """Build one tier's pair index from records of (x,y,r,gid,(mass,eid,ka,kb))."""
    nt = len(records)
    ig0 = itemgetter(0)
    ig1 = itemgetter(1)
    ig2 = itemgetter(2)
    min_x = min(map(ig0, records))
    max_x = max(map(ig0, records))
    min_y = min(map(ig1, records))
    max_y = max(map(ig1, records))
    R_t = max(map(ig2, records))

    if nt <= 48:
        xs = [it[0] for it in records]
        ys = [it[1] for it in records]
        rs = [it[2] for it in records]
        metas = [it[4] + (it[3],) for it in records]
        return {"kind": "flat", "R": R_t, "ne": nt, "ents": records,
                "flat": (xs, ys, rs, metas)}

    cell = 2.0 * R_t * (1.0 + 1e-6) + 1e-12
    inv = 1.0 / cell
    span_x = max_x - min_x
    span_y = max_y - min_y
    max_span = span_x if span_x >= span_y else span_y
    dx_max = int(span_x * inv)
    dy_max = int(span_y * inv)
    grid = {}
    gget = grid.get
    item0 = itemgetter(0)

    if max_span > 1e9 * cell:
        # tuple-key fallback for extreme grids
        dx_max = 0
        dy_max = 0
        for it in records:
            ox = it[0] - min_x
            oy = it[1] - min_y
            dx = int(ox * inv)
            dy = int(oy * inv)
            if dx > dx_max:
                dx_max = dx
            if dy > dy_max:
                dy_max = dy
            key = (dx, dy)
            lst = gget(key)
            if lst is None:
                grid[key] = [it]
            else:
                lst.append(it)
        tuple_key = True
    else:
        stride = dy_max + 3
        for it in records:
            nx = it[0] - min_x
            ny = it[1] - min_y
            key = int(nx * inv) * stride + int(ny * inv)
            lst = gget(key)
            if lst is None:
                grid[key] = [it]
            else:
                lst.append(it)
        tuple_key = False

    for key, lst in grid.items():
        n = len(lst)
        if n == 1:
            it = lst[0]
            grid[key] = (lst, it[3], it[2], it[0], it[0], it[1], it[1])
            continue
        sg = lst[0][3]
        rm = lst[0][2]
        mnx = mxx = lst[0][0]
        mny = mxy = lst[0][1]
        for it in lst:
            if it[3] != sg:
                sg = None
            r = it[2]
            if r > rm:
                rm = r
            x = it[0]
            if x < mnx:
                mnx = x
            elif x > mxx:
                mxx = x
            y = it[1]
            if y < mny:
                mny = y
            elif y > mxy:
                mxy = y
        if n > 8:
            lst.sort(key=item0)
        grid[key] = (lst, sg, rm, mnx, mxx, mny, mxy)

    if tuple_key:
        return {"kind": "tuplegrid", "R": R_t, "cell": cell,
                "bx0": min_x, "by0": min_y, "grid": grid,
                "stride": 0, "dx_max": dx_max, "dy_max": dy_max,
                "tuple_key": True, "col_idx": None, "ne": nt,
                "dense": None}
    dense = None
    dense_size = (dx_max + 1) * stride
    if dense_size <= 400000:
        dense = [None] * dense_size
        for k, cv in grid.items():
            dense[k] = cv
    return {"kind": "grid", "R": R_t, "cell": cell,
            "bx0": min_x, "by0": min_y, "grid": grid,
            "stride": stride, "dx_max": dx_max, "dy_max": dy_max,
            "tuple_key": False, "col_idx": None, "ne": nt,
            "dense": dense}


def _pair_self(items, hypot, sqrt, safe_sq, rm):
    """Pair inside one cell: only i < j pairs, no double count.

    items sorted by x when len > 8; the outer x break uses the cell-wide rm.
    """
    pc = 0
    pe = 0.0
    px = 0
    na = len(items)
    if safe_sq:
        t_hi = TOL_HI
        tiny = TINY
        if na > 8:
            for i in range(na - 1):
                xi, yi, ri, gi, meta_i = items[i]
                x_lim = ri + rm + 1e-12 * (1.0 + abs(xi) + ri + rm)
                for j in range(i + 1, na):
                    xj, yj, rj, gj, meta_j = items[j]
                    dx = xj - xi
                    if dx > x_lim:
                        break
                    if gj == gi:
                        continue
                    rsum = ri + rj
                    if dx <= rsum:
                        dy = yi - yj
                        if -rsum <= dy <= rsum:
                            d2 = dx * dx + dy * dy
                            rs2 = rsum * rsum
                            if d2 > rs2:
                                if d2 > rs2 * t_hi + tiny:
                                    continue
                                d = hypot(dx, dy)
                                if d > rsum:
                                    continue
                            else:
                                d = sqrt(d2)
                            mi, ei, kai, kbi = meta_i
                            mj, ej, kaj, kbj = meta_j
                            pc += 1
                            pe += (mi * mj) / (1.0 + d)
                            if ei < ej:
                                px ^= kai ^ kbj
                            else:
                                px ^= kaj ^ kbi
        else:
            for i in range(na - 1):
                xi, yi, ri, gi, meta_i = items[i]
                for j in range(i + 1, na):
                    xj, yj, rj, gj, meta_j = items[j]
                    if gj == gi:
                        continue
                    rsum = ri + rj
                    dx = xi - xj
                    if -rsum <= dx <= rsum:
                        dy = yi - yj
                        if -rsum <= dy <= rsum:
                            d2 = dx * dx + dy * dy
                            rs2 = rsum * rsum
                            if d2 > rs2:
                                if d2 > rs2 * t_hi + tiny:
                                    continue
                                d = hypot(dx, dy)
                                if d > rsum:
                                    continue
                            else:
                                d = sqrt(d2)
                            mi, ei, kai, kbi = meta_i
                            mj, ej, kaj, kbj = meta_j
                            pc += 1
                            pe += (mi * mj) / (1.0 + d)
                            if ei < ej:
                                px ^= kai ^ kbj
                            else:
                                px ^= kaj ^ kbi
        return pc, pe, px

    # exact hypot fallback (coordinates >= 1e140)
    for i in range(na - 1):
        xi, yi, ri, gi, meta_i = items[i]
        mi, ei, kai, kbi = meta_i
        for j in range(i + 1, na):
            xj, yj, rj, gj, meta_j = items[j]
            if gj == gi:
                continue
            rsum = ri + rj
            d = hypot(xi - xj, yi - yj)
            if d <= rsum:
                mj, ej, kaj, kbj = meta_j
                pc += 1
                pe += (mi * mj) / (1.0 + d)
                if ei < ej:
                    px ^= kai ^ kbj
                else:
                    px ^= kaj ^ kbi
    return pc, pe, px


def _pair_loop(items_a, items_b, hypot, sqrt, safe_sq):
    """Pair items_a x items_b with deferred meta unpacking."""
    pc = 0
    pe = 0.0
    px = 0
    if safe_sq:
        t_hi = TOL_HI
        tiny = TINY
        for xi, yi, ri, gi, meta_i in items_a:
            for xj, yj, rj, gj, meta_j in items_b:
                if gj == gi:
                    continue
                rsum = ri + rj
                dy = yi - yj
                if -rsum <= dy <= rsum:
                    dx = xi - xj
                    if -rsum <= dx <= rsum:
                        d2 = dx * dx + dy * dy
                        rs2 = rsum * rsum
                        if d2 > rs2:
                            if d2 > rs2 * t_hi + tiny:
                                continue
                            d = hypot(dx, dy)
                            if d > rsum:
                                continue
                        else:
                            d = sqrt(d2)
                        mi, ei, kai, kbi = meta_i
                        mj, ej, kaj, kbj = meta_j
                        pc += 1
                        pe += (mi * mj) / (1.0 + d)
                        if ei < ej:
                            px ^= kai ^ kbj
                        else:
                            px ^= kaj ^ kbi
        return pc, pe, px
    for xi, yi, ri, gi, meta_i in items_a:
        mi, ei, kai, kbi = meta_i
        for xj, yj, rj, gj, meta_j in items_b:
            if gj == gi:
                continue
            rsum = ri + rj
            d = hypot(xi - xj, yi - yj)
            if d <= rsum:
                mj, ej, kaj, kbj = meta_j
                pc += 1
                pe += (mi * mj) / (1.0 + d)
                if ei < ej:
                    px ^= kai ^ kbj
                else:
                    px ^= kaj ^ kbi
    return pc, pe, px


def _pair_cell_pair(items_a, rm_a, mn_ax, mx_ax, mn_ay, mx_ay,
                    items_b, rm_b, mn_bx, mx_bx, mn_by, mx_by,
                    hypot, sqrt, safe_sq, sorted_both):
    """Pair two cells with AABB + optional x-scanline pruning.

    sorted_both=True means both cell lists are x-sorted (len > 8).
    """
    eps = 1e-12 * (1.0 + abs(rm_a) + abs(rm_b))
    r_ab = rm_a + rm_b + eps
    if mx_ax + r_ab < mn_bx or mx_bx + r_ab < mn_ax:
        return 0, 0.0, 0
    if mx_ay + r_ab < mn_by or mx_by + r_ab < mn_ay:
        return 0, 0.0, 0

    pc = 0
    pe = 0.0
    px = 0
    nb = len(items_b)
    if sorted_both:
        rm_a_e = rm_a + 1e-11 * (1.0 + rm_a)
        rm_b_e = rm_b + 1e-11 * (1.0 + rm_b)
        if safe_sq:
            t_hi = TOL_HI
            tiny = TINY
            j0 = 0
            for xi, yi, ri, gi, meta_i in items_a:
                if (xi + ri + rm_b < mn_bx
                        or xi - ri - rm_b > mx_bx
                        or yi + ri + rm_b < mn_by
                        or yi - ri - rm_b > mx_by):
                    continue
                x_lo = xi - rm_a_e - rm_b_e
                while j0 < nb and items_b[j0][0] < x_lo:
                    j0 += 1
                if j0 >= nb:
                    break
                x_hi = xi + ri + rm_b_e + 1e-12 * (1.0 + abs(xi))
                for jj in range(j0, nb):
                    xj, yj, rj, gj, meta_j = items_b[jj]
                    if xj > x_hi:
                        break
                    if gj == gi:
                        continue
                    rsum = ri + rj
                    dx = xi - xj
                    if -rsum <= dx <= rsum:
                        dy = yi - yj
                        if -rsum <= dy <= rsum:
                            d2 = dx * dx + dy * dy
                            rs2 = rsum * rsum
                            if d2 > rs2:
                                if d2 > rs2 * t_hi + tiny:
                                    continue
                                d = hypot(dx, dy)
                                if d > rsum:
                                    continue
                            else:
                                d = sqrt(d2)
                            mi, ei, kai, kbi = meta_i
                            mj, ej, kaj, kbj = meta_j
                            pc += 1
                            pe += (mi * mj) / (1.0 + d)
                            if ei < ej:
                                px ^= kai ^ kbj
                            else:
                                px ^= kaj ^ kbi
        else:
            j0 = 0
            for xi, yi, ri, gi, meta_i in items_a:
                x_lo = xi - rm_a_e - rm_b_e
                while j0 < nb and items_b[j0][0] < x_lo:
                    j0 += 1
                if j0 >= nb:
                    break
                x_hi = xi + ri + rm_b_e
                mi, ei, kai, kbi = meta_i
                for jj in range(j0, nb):
                    xj, yj, rj, gj, meta_j = items_b[jj]
                    if xj > x_hi:
                        break
                    if gj == gi:
                        continue
                    d = hypot(xi - xj, yi - yj)
                    if d <= ri + rj:
                        mj, ej, kaj, kbj = meta_j
                        pc += 1
                        pe += (mi * mj) / (1.0 + d)
                        if ei < ej:
                            px ^= kai ^ kbj
                        else:
                            px ^= kaj ^ kbi
        return pc, pe, px

    return _pair_loop(items_a, items_b, hypot, sqrt, safe_sq)


def _tier_self(tb, hypot, sqrt, safe_sq):
    if tb["kind"] == "flat":
        ents = tb["ents"]
        k = len(ents)
        pc = 0
        pe = 0.0
        px = 0
        if safe_sq:
            t_hi = TOL_HI
            tiny = TINY
            for i in range(k - 1):
                xi, yi, ri, gi, meta_i = ents[i]
                for j in range(i + 1, k):
                    xj, yj, rj, gj, meta_j = ents[j]
                    if gj == gi:
                        continue
                    rsum = ri + rj
                    dy = yi - yj
                    if -rsum <= dy <= rsum:
                        dx = xi - xj
                        if -rsum <= dx <= rsum:
                            d2 = dx * dx + dy * dy
                            rs2 = rsum * rsum
                            if d2 > rs2:
                                if d2 > rs2 * t_hi + tiny:
                                    continue
                                d = hypot(dx, dy)
                                if d > rsum:
                                    continue
                            else:
                                d = sqrt(d2)
                            mi, ei, kai, kbi = meta_i
                            mj, ej, kaj, kbj = meta_j
                            pc += 1
                            pe += (mi * mj) / (1.0 + d)
                            if ei < ej:
                                px ^= kai ^ kbj
                            else:
                                px ^= kaj ^ kbi
        else:
            for i in range(k - 1):
                xi, yi, ri, gi, meta_i = ents[i]
                mi, ei, kai, kbi = meta_i
                for j in range(i + 1, k):
                    xj, yj, rj, gj, meta_j = ents[j]
                    if gj == gi:
                        continue
                    d = hypot(xi - xj, yi - yj)
                    if d <= ri + rj:
                        mj, ej, kaj, kbj = meta_j
                        pc += 1
                        pe += (mi * mj) / (1.0 + d)
                        if ei < ej:
                            px ^= kai ^ kbj
                        else:
                            px ^= kaj ^ kbi
        return pc, pe, px

    grid = tb["grid"]
    stride = tb["stride"]
    tuple_key = tb["tuple_key"]
    get = grid.get
    dense = tb.get("dense")
    pair_cell_pair = _pair_cell_pair
    pair_self = _pair_self
    pc = 0
    pe = 0.0
    px = 0
    if safe_sq:
        t_hi = TOL_HI
        tiny = TINY
        if dense is not None:
            dlen = len(dense)
            for key, cell_a in grid.items():
                items, sg, rm, mn_x, mx_x, mn_y, mx_y = cell_a
                na = len(items)
                # same-cell pairs (skip when every item shares one gid)
                if na > 1 and sg is None:
                    c, e, x = pair_self(items, hypot, sqrt, True, rm)
                    pc += c
                    pe += e
                    px ^= x
                k1 = key + stride
                k3 = k1 + 1
                for nk in (k1, key + 1, k3, key - stride + 1):
                    if nk < 0 or nk >= dlen:
                        continue
                    nb = dense[nk]
                    if nb is None:
                        continue
                    if sg is not None and nb[1] == sg:
                        continue
                    b_items = nb[0]
                    nb_len = len(b_items)
                    if na == 1 and nb_len == 1:
                        xi, yi, ri, gi, meta_i = items[0]
                        xj, yj, rj, gj, meta_j = b_items[0]
                        if gj == gi:
                            continue
                        rsum = ri + rj
                        ddy = yi - yj
                        if -rsum <= ddy <= rsum:
                            ddx = xi - xj
                            if -rsum <= ddx <= rsum:
                                d2 = ddx * ddx + ddy * ddy
                                rs2 = rsum * rsum
                                if d2 > rs2:
                                    if d2 > rs2 * t_hi + tiny:
                                        continue
                                    d = hypot(ddx, ddy)
                                    if d > rsum:
                                        continue
                                else:
                                    d = sqrt(d2)
                                mi, ei, kai, kbi = meta_i
                                mj, ej, kaj, kbj = meta_j
                                pc += 1
                                pe += (mi * mj) / (1.0 + d)
                                if ei < ej:
                                    px ^= kai ^ kbj
                                else:
                                    px ^= kaj ^ kbi
                        continue
                    c, e, x = pair_cell_pair(
                        items, rm, mn_x, mx_x, mn_y, mx_y,
                        b_items, nb[2], nb[3], nb[4], nb[5], nb[6],
                        hypot, sqrt, True,
                        na > 8 and nb_len > 8)
                    pc += c
                    pe += e
                    px ^= x
            return pc, pe, px
        for key, cell_a in grid.items():
            items, sg, rm, mn_x, mx_x, mn_y, mx_y = cell_a
            na = len(items)
            # same-cell pairs (skip when every item shares one gid)
            if na > 1 and sg is None:
                c, e, x = pair_self(items, hypot, sqrt, True, rm)
                pc += c
                pe += e
                px ^= x
            if tuple_key:
                dx, dy = key
                nkeys = ((dx + 1, dy), (dx, dy + 1),
                         (dx + 1, dy + 1), (dx + 1, dy - 1))
            else:
                nkeys = (key + stride, key + 1, key + stride + 1,
                         key - stride + 1)
            for nk in nkeys:
                nb = get(nk)
                if nb is None:
                    continue
                bsg = nb[1]
                if sg is not None and bsg == sg:
                    continue
                b_items = nb[0]
                nb_len = len(b_items)
                b_rm = nb[2]
                if na == 1 and nb_len == 1:
                    # inline single-vs-single
                    xi, yi, ri, gi, meta_i = items[0]
                    xj, yj, rj, gj, meta_j = b_items[0]
                    if gj == gi:
                        continue
                    rsum = ri + rj
                    ddy = yi - yj
                    if -rsum <= ddy <= rsum:
                        ddx = xi - xj
                        if -rsum <= ddx <= rsum:
                            d2 = ddx * ddx + ddy * ddy
                            rs2 = rsum * rsum
                            if d2 > rs2:
                                if d2 > rs2 * t_hi + tiny:
                                    continue
                                d = hypot(ddx, ddy)
                                if d > rsum:
                                    continue
                            else:
                                d = sqrt(d2)
                            mi, ei, kai, kbi = meta_i
                            mj, ej, kaj, kbj = meta_j
                            pc += 1
                            pe += (mi * mj) / (1.0 + d)
                            if ei < ej:
                                px ^= kai ^ kbj
                            else:
                                px ^= kaj ^ kbi
                    continue
                c, e, x = pair_cell_pair(
                    items, rm, mn_x, mx_x, mn_y, mx_y,
                    b_items, b_rm, nb[3], nb[4], nb[5], nb[6],
                    hypot, sqrt, True,
                    na > 8 and nb_len > 8)
                pc += c
                pe += e
                px ^= x
        return pc, pe, px
    for key, cell_a in grid.items():
        items, sg, rm, mn_x, mx_x, mn_y, mx_y = cell_a
        na = len(items)
        # same-cell pairs (skip when every item shares one gid)
        if na > 1 and sg is None:
            c, e, x = pair_self(items, hypot, sqrt, False, rm)
            pc += c
            pe += e
            px ^= x
        if tuple_key:
            dx, dy = key
            nkeys = ((dx + 1, dy), (dx, dy + 1),
                     (dx + 1, dy + 1), (dx + 1, dy - 1))
        else:
            nkeys = (key + stride, key + 1, key + stride + 1,
                     key - stride + 1)
        for nk in nkeys:
            nb = get(nk)
            if nb is None:
                continue
            if sg is not None and nb[1] == sg:
                continue
            b_items, _bsg, b_rm, b_mnx, b_mxx, b_mny, b_mxy = nb
            c, e, x = pair_cell_pair(
                items, rm, mn_x, mx_x, mn_y, mx_y,
                b_items, b_rm, b_mnx, b_mxx, b_mny, b_mxy,
                hypot, sqrt, False,
                na > 8 and len(b_items) > 8)
            pc += c
            pe += e
            px ^= x
    return pc, pe, px


def _entity_flat_nb(xi, yi, ri, mi, gi, ei, kai, kbi, flat, hypot, sqrt,
                    R_b, safe_sq):
    xs, ys, rs, metas = flat
    n = len(xs)
    pc = 0
    pe = 0.0
    px = 0
    tol = 1e-11 * (1.0 + abs(xi) + abs(yi) + ri + R_b)
    span = ri + R_b
    lo = -span - tol
    hi = span + tol
    if safe_sq:
        t_lo = TOL_LO
        t_hi = TOL_HI
        tiny = TINY
        for j in range(n):
            if metas[j][4] == gi:
                continue
            dx = xi - xs[j]
            if lo <= dx <= hi:
                dy = yi - ys[j]
                if lo <= dy <= hi:
                    rsum = ri + rs[j]
                    d2 = dx * dx + dy * dy
                    rs2 = rsum * rsum
                    if d2 <= rs2 * t_hi + tiny:
                        if d2 >= rs2 * t_lo:
                            d = hypot(dx, dy)
                            if d > rsum:
                                continue
                        else:
                            d = sqrt(d2)
                        mj, ej, kaj, kbj, _gj = metas[j]
                        pc += 1
                        pe += (mi * mj) / (1.0 + d)
                        if ei < ej:
                            px ^= kai ^ kbj
                        else:
                            px ^= kaj ^ kbi
        return pc, pe, px
    for j in range(n):
        if metas[j][4] == gi:
            continue
        dx = xi - xs[j]
        if lo <= dx <= hi:
            dy = yi - ys[j]
            if lo <= dy <= hi:
                rsum = ri + rs[j]
                d = hypot(dx, dy)
                if d <= rsum:
                    mj, ej, kaj, kbj, _gj = metas[j]
                    pc += 1
                    pe += (mi * mj) / (1.0 + d)
                    if ei < ej:
                        px ^= kai ^ kbj
                    else:
                        px ^= kaj ^ kbi
    return pc, pe, px


def _entity_vs_grid(xi, yi, ri, mi, gi, ei, kai, kbi, tb_b, hypot, sqrt,
                    safe_sq):
    if tb_b["kind"] == "flat":
        return _entity_flat_nb(xi, yi, ri, mi, gi, ei, kai, kbi,
                               tb_b["flat"], hypot, sqrt, tb_b["R"], safe_sq)
    tgt_grid = tb_b["grid"]
    tgt_R = tb_b["R"]
    tgt_bx0 = tb_b["bx0"]
    tgt_by0 = tb_b["by0"]
    tgt_dxmax = tb_b["dx_max"]
    tgt_dymax = tb_b["dy_max"]
    tgt_cell = tb_b["cell"]
    tgt_stride = tb_b["stride"]
    tgt_tuple = tb_b["tuple_key"]
    tgt_get = tgt_grid.get
    t_lo = TOL_LO
    t_hi = TOL_HI
    tiny = TINY
    pc = 0
    pe = 0.0
    px = 0
    inv_cell = 1.0 / tgt_cell
    eps = 1e-11 * (1.0 + abs(xi) + abs(yi) + ri + tgt_R)
    span = ri + tgt_R + eps
    cxl = int((xi - span - tgt_bx0) * inv_cell)
    cxh = int((xi + span - tgt_bx0) * inv_cell)
    cyl = int((yi - span - tgt_by0) * inv_cell)
    cyh = int((yi + span - tgt_by0) * inv_cell)
    if xi - span - tgt_bx0 < 0.0:
        cxl = -1
    if yi - span - tgt_by0 < 0.0:
        cyl = -1
    if cxl < 0:
        cxl = 0
    if cyl < 0:
        cyl = 0
    if cxh > tgt_dxmax:
        cxh = tgt_dxmax
    if cyh > tgt_dymax:
        cyh = tgt_dymax
    if cxl > cxh or cyl > cyh:
        return 0, 0.0, 0
    span2 = span * span

    def scan_cell(ca_):
        nonlocal pc, pe, px
        if ca_[1] == gi:
            return
        ca0 = ca_[0]
        if safe_sq:
            if len(ca0) > 8:
                x_hi_lim = xi + ri + ca_[2] + eps
                for xj, yj, rj, gj, meta_j in ca0:
                    if xj > x_hi_lim:
                        break
                    if gj == gi:
                        continue
                    rsum = ri + rj
                    ddy = yi - yj
                    if -rsum <= ddy <= rsum:
                        ddx = xi - xj
                        if -rsum <= ddx <= rsum:
                            d2 = ddx * ddx + ddy * ddy
                            rs2 = rsum * rsum
                            if d2 > rs2:
                                if d2 > rs2 * t_hi + tiny:
                                    continue
                                d = hypot(ddx, ddy)
                                if d > rsum:
                                    continue
                            else:
                                d = sqrt(d2)
                            mj, ej, kaj, kbj = meta_j
                            pc += 1
                            pe += (mi * mj) / (1.0 + d)
                            if ei < ej:
                                px ^= kai ^ kbj
                            else:
                                px ^= kaj ^ kbi
            else:
                for xj, yj, rj, gj, meta_j in ca0:
                    if gj == gi:
                        continue
                    rsum = ri + rj
                    ddy = yi - yj
                    if -rsum <= ddy <= rsum:
                        ddx = xi - xj
                        if -rsum <= ddx <= rsum:
                            d2 = ddx * ddx + ddy * ddy
                            rs2 = rsum * rsum
                            if d2 > rs2:
                                if d2 > rs2 * t_hi + tiny:
                                    continue
                                d = hypot(ddx, ddy)
                                if d > rsum:
                                    continue
                            else:
                                d = sqrt(d2)
                            mj, ej, kaj, kbj = meta_j
                            pc += 1
                            pe += (mi * mj) / (1.0 + d)
                            if ei < ej:
                                px ^= kai ^ kbj
                            else:
                                px ^= kaj ^ kbi
        else:
            for xj, yj, rj, gj, meta_j in ca0:
                if gj == gi:
                    continue
                d = hypot(xi - xj, yi - yj)
                if d <= ri + rj:
                    mj, ej, kaj, kbj = meta_j
                    pc += 1
                    pe += (mi * mj) / (1.0 + d)
                    if ei < ej:
                        px ^= kai ^ kbj
                    else:
                        px ^= kaj ^ kbi

    if tgt_tuple:
        for cdx in range(cxl, cxh + 1):
            for cdy in range(cyl, cyh + 1):
                ca_ = tgt_get((cdx, cdy))
                if ca_ is None:
                    continue
                scan_cell(ca_)
        return pc, pe, px

    if (cxh - cxl + 1) * (cyh - cyl + 1) <= 49:
        for cx in range(cxl, cxh + 1):
            base = cx * tgt_stride
            for k in range(base + cyl, base + cyh + 1):
                ca_ = tgt_get(k)
                if ca_ is None:
                    continue
                scan_cell(ca_)
        return pc, pe, px

    # large footprint: column index
    col_idx_cache = tb_b["col_idx"]
    if col_idx_cache is None:
        cols = {}
        for k, ca_ in tgt_grid.items():
            dd = k // tgt_stride
            dy_ = k - dd * tgt_stride
            lst = cols.get(dd)
            if lst is None:
                cols[dd] = [(dy_, ca_)]
            else:
                lst.append((dy_, ca_))
        col_keys = sorted(cols)
        col_cys = []
        col_cells = []
        for dd in col_keys:
            lst = cols[dd]
            lst.sort(key=itemgetter(0))
            col_cys.append([t[0] for t in lst])
            col_cells.append([t[1] for t in lst])
        col_idx_cache = (col_keys, col_cys, col_cells)
        tb_b["col_idx"] = col_idx_cache
    col_keys, col_cys, col_cells = col_idx_cache
    c0 = bisect_left(col_keys, cxl)
    c1 = bisect_right(col_keys, cxh)
    floor = math.floor
    for ci in range(c0, c1):
        cxs = col_keys[ci]
        x_lo = tgt_bx0 + cxs * tgt_cell
        x_hi = x_lo + tgt_cell
        dx_near = (x_lo - xi) if xi < x_lo else ((xi - x_hi) if xi > x_hi else 0.0)
        if dx_near > span:
            continue
        rem = span2 - dx_near * dx_near
        dy_reach = sqrt(rem) if rem > 0.0 else 0.0
        cys = col_cys[ci]
        cells_ = col_cells[ci]
        n = len(cys)
        i0 = bisect_left(cys, floor((yi - dy_reach - tgt_by0) * inv_cell))
        i1 = bisect_right(cys, floor((yi + dy_reach - tgt_by0) * inv_cell), i0, n)
        for tt in range(i0, i1):
            scan_cell(cells_[tt])
    return pc, pe, px


def _pair_tiers(tb_a, tb_b, hypot, sqrt, safe_sq):
    """Cross-tier pairing with cost-model-driven direction."""
    kind_a = tb_a["kind"]
    kind_b = tb_b["kind"]
    if kind_a == "flat" and kind_b == "flat":
        pc = 0
        pe = 0.0
        px = 0
        R_b = tb_b["R"]
        for xi, yi, ri, gi, (mi, ei, kai, kbi) in tb_a["ents"]:
            c, e, x = _entity_flat_nb(
                xi, yi, ri, mi, gi, ei, kai, kbi,
                tb_b["flat"], hypot, sqrt, R_b, safe_sq)
            pc += c
            pe += e
            px ^= x
        return pc, pe, px
    if kind_a == "flat":
        pc = 0
        pe = 0.0
        px = 0
        for xi, yi, ri, gi, (mi, ei, kai, kbi) in tb_a["ents"]:
            c, e, x = _entity_vs_grid(
                xi, yi, ri, mi, gi, ei, kai, kbi, tb_b, hypot, sqrt, safe_sq)
            pc += c
            pe += e
            px ^= x
        return pc, pe, px
    if kind_b == "flat":
        pc = 0
        pe = 0.0
        px = 0
        for xi, yi, ri, gi, (mi, ei, kai, kbi) in tb_b["ents"]:
            c, e, x = _entity_vs_grid(
                xi, yi, ri, mi, gi, ei, kai, kbi, tb_a, hypot, sqrt, safe_sq)
            pc += c
            pe += e
            px ^= x
        return pc, pe, px

    # both grids: choose direction by estimated total candidate checks
    span = tb_a["R"] + tb_b["R"]
    na = tb_a["ne"]
    nb = tb_b["ne"]
    cell_a = tb_a["cell"]
    cell_b = tb_b["cell"]
    ca = 2.0 * span / cell_b + 1.0
    cb = 2.0 * span / cell_a + 1.0
    avg_a = na / max(1, len(tb_a["grid"]))
    avg_b = nb / max(1, len(tb_b["grid"]))
    cost_iter_a = na * (ca * ca) * (1.0 + 0.5 * avg_b)
    cost_iter_b = nb * (cb * cb) * (1.0 + 0.5 * avg_a)
    if cost_iter_a <= cost_iter_b:
        return _pair_grid_grid(tb_a, tb_b, hypot, sqrt, safe_sq)
    return _pair_grid_grid(tb_b, tb_a, hypot, sqrt, safe_sq)


def _pair_grid_grid(tb_iter, tb_tgt, hypot, sqrt, safe_sq):
    """Iterate entities of tb_iter; probe tb_tgt grid (deferred meta unpack)."""
    tgt_grid = tb_tgt["grid"]
    tgt_R = tb_tgt["R"]
    tgt_bx0 = tb_tgt["bx0"]
    tgt_by0 = tb_tgt["by0"]
    tgt_dxmax = tb_tgt["dx_max"]
    tgt_dymax = tb_tgt["dy_max"]
    tgt_cell = tb_tgt["cell"]
    tgt_stride = tb_tgt["stride"]
    tgt_tuple = tb_tgt["tuple_key"]
    tgt_get = tgt_grid.get
    tgt_dense = tb_tgt.get("dense")
    if tgt_dense is not None:
        tgt_gk = tgt_dense.__getitem__
    else:
        tgt_gk = tgt_get
    floor = math.floor
    t_lo = TOL_LO
    t_hi = TOL_HI
    tiny = TINY
    pc = 0
    pe = 0.0
    px = 0
    inv_cell = 1.0 / tgt_cell
    # Constant probe span over all iter entities (iter R is the max radius).
    # Wrap the epsilon into a per-tier constant so the per-entity setup is just
    # four multiply+int truncations.
    span_c = tb_iter["R"] + tgt_R
    sp = span_c + 1e-11 * (1.0 + 4.0 * span_c)
    x_lo_c = tgt_bx0 + sp
    y_lo_c = tgt_by0 + sp
    x_hi_c = tgt_bx0 - sp
    y_hi_c = tgt_by0 - sp

    for cell_iter in tb_iter["grid"].values():
        for xi, yi, ri, gi, meta_i in cell_iter[0]:
            mi, ei, kai, kbi = meta_i
            cxl = int((xi - x_lo_c) * inv_cell)
            cxh = int((xi - x_hi_c) * inv_cell)
            cyl = int((yi - y_lo_c) * inv_cell)
            cyh = int((yi - y_hi_c) * inv_cell)
            if cxl < 0:
                cxl = 0
            if cyl < 0:
                cyl = 0
            if cxh > tgt_dxmax:
                cxh = tgt_dxmax
            if cyh > tgt_dymax:
                cyh = tgt_dymax
            if cxl > cxh or cyl > cyh:
                continue
            eps = 1e-11 * (1.0 + abs(xi) + abs(yi) + ri + tgt_R)
            span = span_c + eps
            span2 = span * span
            if tgt_tuple:
                for cdx in range(cxl, cxh + 1):
                    for cdy in range(cyl, cyh + 1):
                        ca_ = tgt_get((cdx, cdy))
                        if ca_ is None or ca_[1] == gi:
                            continue
                        if safe_sq:
                            for xj, yj, rj, gj, meta_j in ca_[0]:
                                if gj == gi:
                                    continue
                                rsum = ri + rj
                                ddy = yi - yj
                                if -rsum <= ddy <= rsum:
                                    ddx = xi - xj
                                    if -rsum <= ddx <= rsum:
                                        d2 = ddx * ddx + ddy * ddy
                                        rs2 = rsum * rsum
                                        if d2 > rs2:
                                            if d2 > rs2 * t_hi + tiny:
                                                continue
                                            d = hypot(ddx, ddy)
                                            if d > rsum:
                                                continue
                                        else:
                                            d = sqrt(d2)
                                        mj, ej, kaj, kbj = meta_j
                                        pc += 1
                                        pe += (mi * mj) / (1.0 + d)
                                        if ei < ej:
                                            px ^= kai ^ kbj
                                        else:
                                            px ^= kaj ^ kbi
                        else:
                            for xj, yj, rj, gj, meta_j in ca_[0]:
                                if gj == gi:
                                    continue
                                d = hypot(xi - xj, yi - yj)
                                if d <= ri + rj:
                                    mj, ej, kaj, kbj = meta_j
                                    pc += 1
                                    pe += (mi * mj) / (1.0 + d)
                                    if ei < ej:
                                        px ^= kai ^ kbj
                                    else:
                                        px ^= kaj ^ kbi
                continue
            if (cxh - cxl + 1) * (cyh - cyl + 1) <= 49:
                for cx in range(cxl, cxh + 1):
                    base = cx * tgt_stride
                    for k in range(base + cyl, base + cyh + 1):
                        ca_ = tgt_gk(k)
                        if ca_ is None or ca_[1] == gi:
                            continue
                        ca0 = ca_[0]
                        if safe_sq and len(ca0) > 8:
                            x_hi_lim = xi + ri + ca_[2] + eps
                            for xj, yj, rj, gj, meta_j in ca0:
                                if xj > x_hi_lim:
                                    break
                                if gj == gi:
                                    continue
                                rsum = ri + rj
                                ddy = yi - yj
                                if -rsum <= ddy <= rsum:
                                    ddx = xi - xj
                                    if -rsum <= ddx <= rsum:
                                        d2 = ddx * ddx + ddy * ddy
                                        rs2 = rsum * rsum
                                        if d2 > rs2:
                                            if d2 > rs2 * t_hi + tiny:
                                                continue
                                            d = hypot(ddx, ddy)
                                            if d > rsum:
                                                continue
                                        else:
                                            d = sqrt(d2)
                                        mj, ej, kaj, kbj = meta_j
                                        pc += 1
                                        pe += (mi * mj) / (1.0 + d)
                                        if ei < ej:
                                            px ^= kai ^ kbj
                                        else:
                                            px ^= kaj ^ kbi
                        elif safe_sq:
                            for xj, yj, rj, gj, meta_j in ca0:
                                if gj == gi:
                                    continue
                                rsum = ri + rj
                                ddy = yi - yj
                                if -rsum <= ddy <= rsum:
                                    ddx = xi - xj
                                    if -rsum <= ddx <= rsum:
                                        d2 = ddx * ddx + ddy * ddy
                                        rs2 = rsum * rsum
                                        if d2 > rs2:
                                            if d2 > rs2 * t_hi + tiny:
                                                continue
                                            d = hypot(ddx, ddy)
                                            if d > rsum:
                                                continue
                                        else:
                                            d = sqrt(d2)
                                        mj, ej, kaj, kbj = meta_j
                                        pc += 1
                                        pe += (mi * mj) / (1.0 + d)
                                        if ei < ej:
                                            px ^= kai ^ kbj
                                        else:
                                            px ^= kaj ^ kbi
                        else:
                            for xj, yj, rj, gj, meta_j in ca0:
                                if gj == gi:
                                    continue
                                d = hypot(xi - xj, yi - yj)
                                if d <= ri + rj:
                                    mj, ej, kaj, kbj = meta_j
                                    pc += 1
                                    pe += (mi * mj) / (1.0 + d)
                                    if ei < ej:
                                        px ^= kai ^ kbj
                                    else:
                                        px ^= kaj ^ kbi
                continue
            # large footprint: lazily build column index
            col_idx_cache = tb_tgt["col_idx"]
            if col_idx_cache is None:
                cols = {}
                for k, ca_ in tgt_grid.items():
                    dd = k // tgt_stride
                    dy_ = k - dd * tgt_stride
                    lst = cols.get(dd)
                    if lst is None:
                        cols[dd] = [(dy_, ca_)]
                    else:
                        lst.append((dy_, ca_))
                col_keys = sorted(cols)
                col_cys = []
                col_cells = []
                for dd in col_keys:
                    lst = cols[dd]
                    lst.sort(key=itemgetter(0))
                    col_cys.append([t[0] for t in lst])
                    col_cells.append([t[1] for t in lst])
                col_idx_cache = (col_keys, col_cys, col_cells)
                tb_tgt["col_idx"] = col_idx_cache
            col_keys, col_cys, col_cells = col_idx_cache
            c0 = bisect_left(col_keys, cxl)
            c1 = bisect_right(col_keys, cxh)
            for ci in range(c0, c1):
                cxs = col_keys[ci]
                x_lo = tgt_bx0 + cxs * tgt_cell
                x_hi = x_lo + tgt_cell
                dx_near = (x_lo - xi) if xi < x_lo else ((xi - x_hi) if xi > x_hi else 0.0)
                if dx_near > span:
                    continue
                rem = span2 - dx_near * dx_near
                dy_reach = sqrt(rem) if rem > 0.0 else 0.0
                cys = col_cys[ci]
                cells_ = col_cells[ci]
                n = len(cys)
                i0 = bisect_left(cys, floor((yi - dy_reach - tgt_by0) * inv_cell))
                i1 = bisect_right(cys, floor((yi + dy_reach - tgt_by0) * inv_cell), i0, n)
                for tt in range(i0, i1):
                    ca_ = cells_[tt]
                    if ca_[1] == gi:
                        continue
                    ca0 = ca_[0]
                    if safe_sq and len(ca0) > 8:
                        x_hi_lim = xi + ri + ca_[2] + eps
                        for xj, yj, rj, gj, meta_j in ca0:
                            if xj > x_hi_lim:
                                break
                            if gj == gi:
                                continue
                            rsum = ri + rj
                            ddy = yi - yj
                            if -rsum <= ddy <= rsum:
                                ddx = xi - xj
                                if -rsum <= ddx <= rsum:
                                    d2 = ddx * ddx + ddy * ddy
                                    rs2 = rsum * rsum
                                    if d2 > rs2:
                                        if d2 > rs2 * t_hi + tiny:
                                            continue
                                        d = hypot(ddx, ddy)
                                        if d > rsum:
                                            continue
                                    else:
                                        d = sqrt(d2)
                                    mj, ej, kaj, kbj = meta_j
                                    pc += 1
                                    pe += (mi * mj) / (1.0 + d)
                                    if ei < ej:
                                        px ^= kai ^ kbj
                                    else:
                                        px ^= kaj ^ kbi
                    elif safe_sq:
                        for xj, yj, rj, gj, meta_j in ca0:
                            if gj == gi:
                                continue
                            rsum = ri + rj
                            ddy = yi - yj
                            if -rsum <= ddy <= rsum:
                                ddx = xi - xj
                                if -rsum <= ddx <= rsum:
                                    d2 = ddx * ddx + ddy * ddy
                                    rs2 = rsum * rsum
                                    if d2 > rs2:
                                        if d2 > rs2 * t_hi + tiny:
                                            continue
                                        d = hypot(ddx, ddy)
                                        if d > rsum:
                                            continue
                                    else:
                                        d = sqrt(d2)
                                    mj, ej, kaj, kbj = meta_j
                                    pc += 1
                                    pe += (mi * mj) / (1.0 + d)
                                    if ei < ej:
                                        px ^= kai ^ kbj
                                    else:
                                        px ^= kaj ^ kbi
                    else:
                        for xj, yj, rj, gj, meta_j in ca0:
                            if gj == gi:
                                continue
                            d = hypot(xi - xj, yi - yj)
                            if d <= ri + rj:
                                mj, ej, kaj, kbj = meta_j
                                pc += 1
                                pe += (mi * mj) / (1.0 + d)
                                if ei < ej:
                                    px ^= kai ^ kbj
                                else:
                                    px ^= kaj ^ kbi
    return pc, pe, px


def _zero_tier_pairs(zero_ents, pos_tiers, hypot, sqrt, safe_sq):
    """Self-pairs of r == 0.0 entities plus cross-tier pairing vs positive tiers."""
    pc = 0
    pe = 0.0
    px = 0
    # exact (x, y) hash aggregation for zero-radius self-pairs
    buckets = {}
    for eid, x, y, _r, mass, gid in zero_ents:
        key = (x, y)
        lst = buckets.get(key)
        if lst is None:
            buckets[key] = [(eid, mass, gid)]
        else:
            lst.append((eid, mass, gid))
    mul_a = CHECKSUM_MUL_A
    mul_b = CHECKSUM_MUL_B
    mask = CHECKSUM_MASK
    for pts in buckets.values():
        m = len(pts)
        if m < 2:
            continue
        keep = []
        for i in range(m):
            ei, mi, gi = pts[i]
            for j in range(i + 1, m):
                ej, mj, gj = pts[j]
                if gj != gi:
                    pc += 1
                    pe += mi * mj
                    if ei < ej:
                        px ^= ((ei * mul_a) & mask) ^ ((ej * mul_b) & mask)
                    else:
                        px ^= ((ej * mul_a) & mask) ^ ((ei * mul_b) & mask)
        del keep
    if not pos_tiers:
        return pc, pe, px

    # cross zero-tier against each positive tier: probe the tier grid directly
    for e in zero_ents:
        eid, xi, yi, _r, mi, gid = e
        kai = (eid * mul_a) & mask
        kbi = (eid * mul_b) & mask
        di = (xi, yi, 0.0, gid, (mi, eid, kai, kbi))
        for tb in pos_tiers:
            c, e2, x = _entity_vs_grid(
                xi, yi, 0.0, mi, gid, eid, kai, kbi, tb, hypot, sqrt, safe_sq)
            pc += c
            pe += e2
            px ^= x
        del di
    return pc, pe, px


def _compute_pairs(entities, unique_gids, max_r, safe_sq):
    n = len(entities)
    if n < 2 or len(unique_gids) <= 1:
        return 0, 0.0, 0

    hypot = math.hypot
    sqrt = math.sqrt

    zero_ents = []
    pos_ents = []
    for e in entities:
        if e[3] == 0.0:
            zero_ents.append(e)
        else:
            pos_ents.append(e)

    if not pos_ents:
        # all radii zero: exact hash path
        return _zero_tier_pairs(zero_ents, [], hypot, sqrt, safe_sq)

    # positive-radius tiering: target 1-2 tiers (max 3)
    pos_r = sorted([e[3] for e in pos_ents])
    min_pos = pos_r[0]
    groups = []
    if max_r <= 3.5 * min_pos:
        groups = [pos_ents]
    else:
        p65 = pos_r[int(0.65 * len(pos_r))]
        p75 = pos_r[int(0.75 * len(pos_r))]
        thresh = None
        if p75 > 0.0 and max_r > 2.5 * p75:
            thresh = 2.5 * p75
        elif p65 > 0.0 and max_r > 2.5 * p65:
            cnt_large = len(pos_r) - bisect_right(pos_r, 2.0 * p65)
            if 32 <= cnt_large <= 0.35 * len(pos_r):
                thresh = 2.0 * p65
        if thresh is None:
            groups = [pos_ents]
        else:
            small = [e for e in pos_ents if e[3] <= thresh]
            large = [e for e in pos_ents if e[3] > thresh]
            if not small or not large:
                groups = [pos_ents]
            else:
                # further split if remaining span still wide (cap 3 tiers)
                if max_r > 4.0 * thresh:
                    rs2 = [e[3] for e in small]
                    pm75 = sorted(rs2)[int(0.75 * len(rs2))]
                    th2 = 2.5 * pm75 if pm75 > 0.0 else 0.0
                    if th2 > 0.0 and thresh > 2.5 * min_pos:
                        g0 = [e for e in small if e[3] <= th2]
                        g1 = [e for e in small if e[3] > th2]
                        if g0 and g1:
                            groups = [g0, g1, large]
                        else:
                            groups = [small, large]
                    else:
                        groups = [small, large]
                else:
                    groups = [small, large]

    tiers = []
    for bucket in groups:
        recs = _build_ents(bucket)
        tiers.append(_build_pair_tier(recs))

    pc = 0
    pe = 0.0
    px = 0

    for tb in tiers:
        c, e, x = _tier_self(tb, hypot, sqrt, safe_sq)
        pc += c
        pe += e
        px ^= x

    ntiers = len(tiers)
    for a in range(ntiers):
        tb_a = tiers[a]
        for b in range(a):
            tb_b = tiers[b]
            c, e, x = _pair_tiers(tb_a, tb_b, hypot, sqrt, safe_sq)
            pc += c
            pe += e
            px ^= x

    if zero_ents:
        c, e, x = _zero_tier_pairs(zero_ents, tiers, hypot, sqrt, safe_sq)
        pc += c
        pe += e
        px ^= x

    return pc, pe, px


# ===========================================================================
# PART 2: QUERY ENGINE  (2D STR-bisect grid, leaf-packed columns)
# ===========================================================================
# Leaf object layout (10-tuple):
#   (lx0, lx1, ly0, ly1, lrm, lrn, lmask, lcnt_or_gids, lmass, lpts)
# * lmask  : int gid bitmask when use_agg, else None
# * lcnt   : per-gid prefix count tuple (len G+1) when use_agg, else gid list
# * lmass  : per-gid prefix mass tuple, else None
# * lpts   : list of (x, y, r, mass, eid) sorted by gid when use_agg


def _build_qgroup(grp, use_agg, gid_to_idx, G):
    m = len(grp)
    pts = [(x, y, r, mass, eid, gid) for eid, x, y, r, mass, gid in grp]
    leaf_size = 16
    num_leaves = (m + leaf_size - 1) // leaf_size
    num_cols = max(1, math.isqrt(num_leaves))
    num_rows = (num_leaves + num_cols - 1) // num_cols

    pts.sort(key=itemgetter(0))

    col_x0 = []
    col_x1 = []
    col_rmax = []
    col_rmin = []
    col_gmin = []
    col_gmax = []
    col_gmask = []
    col_ycnt = []
    col_ymass = []
    col_ly0 = []
    col_ly1 = []
    col_leaf_objs = []

    gx0 = INF
    gx1 = -INF
    gy0 = INF
    gy1 = -INF
    grmin = INF
    grmax = 0.0

    for c in range(num_cols):
        s0 = c * m // num_cols
        s1 = (c + 1) * m // num_cols
        if s0 >= s1:
            continue
        col_pts = pts[s0:s1]
        col_pts.sort(key=itemgetter(1))
        nc = len(col_pts)

        rows = []
        for rr in range(num_rows):
            r0 = rr * nc // num_rows
            r1 = (rr + 1) * nc // num_rows
            if r0 >= r1:
                continue
            rows.append(col_pts[r0:r1])

        cx0 = col_pts[0][0]
        cx1 = cx0
        cy0 = col_pts[0][1]
        cy1 = col_pts[-1][1]
        crm = col_pts[0][2]
        crn = crm
        cgm0 = col_pts[0][5]
        cgm1 = cgm0
        cmask = 0
        for p in col_pts:
            px = p[0]
            pr = p[2]
            if px < cx0:
                cx0 = px
            elif px > cx1:
                cx1 = px
            if pr < crn:
                crn = pr
            elif pr > crm:
                crm = pr
            pg = p[5]
            if pg < cgm0:
                cgm0 = pg
            elif pg > cgm1:
                cgm1 = pg
            if use_agg:
                cmask |= 1 << gid_to_idx[pg]
        if cx0 < gx0:
            gx0 = cx0
        if cx1 > gx1:
            gx1 = cx1
        if cy0 < gy0:
            gy0 = cy0
        if cy1 > gy1:
            gy1 = cy1
        if crn < grmin:
            grmin = crn
        if crm > grmax:
            grmax = crm
        col_x0.append(cx0)
        col_x1.append(cx1)
        col_rmax.append(crm)
        col_rmin.append(crn)
        col_gmin.append(cgm0)
        col_gmax.append(cgm1)
        col_gmask.append(cmask if use_agg else None)

        ly0_list = []
        ly1_list = []
        leaf_objs = []

        if use_agg:
            acc_c = [0] * (G + 1)
            acc_m = [0.0] * (G + 1)
            yc = [tuple(acc_c)]
            ym = [tuple(acc_m)]
        else:
            yc = None
            ym = None

        for blk in rows:
            bx0 = blk[0][0]
            bx1 = bx0
            by0 = blk[0][1]
            by1 = blk[-1][1]
            brm = blk[0][2]
            brn = brm
            bgm0 = blk[0][5]
            bgm1 = bgm0
            for p in blk:
                px = p[0]
                pr = p[2]
                if px < bx0:
                    bx0 = px
                elif px > bx1:
                    bx1 = px
                if pr < brn:
                    brn = pr
                elif pr > brm:
                    brm = pr
                pg = p[5]
                if pg < bgm0:
                    bgm0 = pg
                elif pg > bgm1:
                    bgm1 = pg
            ly0_list.append(by0)
            ly1_list.append(by1)

            if use_agg:
                blk.sort(key=itemgetter(5))
                l_pcnt = [0] * (G + 1)
                l_pmass = [0.0] * (G + 1)
                cnt_hist = [0] * G
                mass_hist = [0.0] * G
                out_pts = []
                fmask = 0
                for x, y, r, mass, eid, gid in blk:
                    idx = gid_to_idx[gid]
                    cnt_hist[idx] += 1
                    mass_hist[idx] += mass
                    fmask |= 1 << idx
                    out_pts.append((x, y, r, mass, eid))
                ac = 0
                am = 0.0
                for idx in range(G):
                    ac += cnt_hist[idx]
                    am += mass_hist[idx]
                    l_pcnt[idx + 1] = ac
                    l_pmass[idx + 1] = am
                lcnt_t = tuple(l_pcnt)
                lmass_t = tuple(l_pmass)
                leaf_objs.append((bx0, bx1, by0, by1, brm, brn,
                                  fmask, lcnt_t, lmass_t, out_pts))
                acc_c = [acc_c[i] + l_pcnt[i] for i in range(G + 1)]
                acc_m = [acc_m[i] + l_pmass[i] for i in range(G + 1)]
                yc.append(tuple(acc_c))
                ym.append(tuple(acc_m))
            else:
                blk.sort(key=itemgetter(5))
                leaf_objs.append((bx0, bx1, by0, by1, brm, brn,
                                  None, [p[5] for p in blk], None,
                                  [(p[0], p[1], p[2], p[3], p[4]) for p in blk]))

        col_ycnt.append(tuple(yc) if use_agg else None)
        col_ymass.append(tuple(ym) if use_agg else None)
        col_ly0.append(ly0_list)
        col_ly1.append(ly1_list)
        col_leaf_objs.append(leaf_objs)

    # global per-gid totals (for O(1) giant-query shortcut) and max reach
    g_cnt = [0] * (G + 1)
    g_mass = [0.0] * (G + 1)
    if use_agg:
        for ci in range(len(col_ycnt)):
            yc_last = col_ycnt[ci][-1]
            ym_last = col_ymass[ci][-1]
            for i in range(G + 1):
                g_cnt[i] += yc_last[i]
                g_mass[i] += ym_last[i]
    g_cnt = tuple(g_cnt)
    g_mass = tuple(g_mass)
    return (
        use_agg, G, len(col_x0), grmax,
        col_x0, col_x1, col_rmax, col_rmin, col_gmin, col_gmax, col_gmask,
        col_ycnt, col_ymass, col_ly0, col_ly1, col_leaf_objs,
        gx0, gx1, gy0, gy1, grmin, grmax,
        g_cnt, g_mass,
    )


# -- leaf-granularity helpers (used for the nearest-leaf / residual NN passes) --

def _leaf_nn_only(lpts, p0, p1, qx, qy, qr, bs, be, bs_eps, safe_sq,
                  hypot, sqrt):
    """NN only (count/mass already accounted via leaf prefix sums)."""
    sub = lpts if (p0 == 0 and p1 == len(lpts)) else lpts[p0:p1]
    if safe_sq:
        t_lo = TOL_LO
        t_hi = TOL_HI
        tiny = TINY
        for x, y, r, mass, eid in sub:
            ddx = x - qx
            rsum = r + qr
            if -rsum <= ddx <= rsum:
                ddy = y - qy
                if -rsum <= ddy <= rsum:
                    d2 = ddx * ddx + ddy * ddy
                    rs2 = rsum * rsum
                    if d2 > rs2 * t_hi + tiny:
                        continue
                    if d2 >= rs2 * t_lo:
                        d = hypot(ddx, ddy)
                        if d > rsum:
                            continue
                    else:
                        lim = bs + r + bs_eps
                        if lim < 0.0 or d2 > lim * lim + tiny:
                            continue
                        d = hypot(ddx, ddy)
                    sc = d - r
                    if sc < bs or (sc == bs and eid < be):
                        bs = sc
                        be = eid
                        bs_eps = 1e-11 * (1.0 + abs(bs))
        return bs, be, bs_eps
    for x, y, r, mass, eid in sub:
        ddx = x - qx
        rsum = r + qr
        if -rsum <= ddx <= rsum:
            ddy = y - qy
            if -rsum <= ddy <= rsum:
                d = hypot(ddx, ddy)
                if d <= rsum:
                    sc = d - r
                    if sc < bs or (sc == bs and eid < be):
                        bs = sc
                        be = eid
                        bs_eps = 1e-11 * (1.0 + abs(bs))
    return bs, be, bs_eps


def _run_queries(entities, queries, unique_gids, safe_sq, total_mass,
                 min_pos_mass):
    if not queries:
        return []
    if not entities:
        return [(0, 0.0, -1)] * len(queries)

    G = len(unique_gids)
    g_all_min = unique_gids[0]
    g_all_max = unique_gids[-1]
    use_agg = G <= 64
    gid_to_idx = {g: i for i, g in enumerate(unique_gids)} if use_agg else None

    sub_cur = entities
    groups = []
    # Only separate zero-radius entities when they are a minority; radius tiering
    # for queries is counter-productive at these scales (extra qgroup setup +
    # a full query pass per group costs more than the saved work).
    if len(sub_cur) > 64:
        zero = [e for e in sub_cur if e[3] == 0.0]
        if 0 < len(zero) < len(sub_cur):
            pos = [e for e in sub_cur if e[3] != 0.0]
            groups.append(zero)
            sub_cur = pos
    groups.append(sub_cur)
    groups = [g for g in groups if g]
    groups.sort(key=lambda g: max(e[3] for e in g), reverse=True)

    safe_mass_sub = (min_pos_mass == 0.0) or (total_mass <= 1e8 * min_pos_mass)

    flat_groups = []
    grid_groups = []
    for grp in groups:
        if len(grp) <= 32:
            gx0 = grp[0][1]
            gx1 = gx0
            gy0 = grp[0][2]
            gy1 = gy0
            grm = grp[0][3]
            grn = grm
            ggm0 = grp[0][5]
            ggm1 = ggm0
            for _eid, x, y, r, mass, gid in grp:
                if x < gx0:
                    gx0 = x
                elif x > gx1:
                    gx1 = x
                if y < gy0:
                    gy0 = y
                elif y > gy1:
                    gy1 = y
                if r < grn:
                    grn = r
                elif r > grm:
                    grm = r
                if gid < ggm0:
                    ggm0 = gid
                elif gid > ggm1:
                    ggm1 = gid
            flat_groups.append((grp, gx0, gx1, gy0, gy1, grm, grn, ggm0, ggm1))
        else:
            grid_groups.append(_build_qgroup(grp, use_agg, gid_to_idx, G))

    hypot = math.hypot
    sqrt = math.sqrt
    bl = bisect_left
    br = bisect_right

    nq = len(queries)
    counts = [0] * nq
    masses = [0.0] * nq
    best_scores = [INF] * nq
    best_eids = [-1] * nq

    useful = []
    uqueries = []
    for qi in range(nq):
        qx, qy, qr, mg, xg = queries[qi]
        if mg <= xg and xg >= g_all_min and mg <= g_all_max:
            if use_agg:
                g0 = bl(unique_gids, mg)
                g1 = br(unique_gids, xg)
                if g0 < g1:
                    mask = ((1 << g1) - 1) ^ ((1 << g0) - 1)
                    abs_q = abs(qx)
                    ay = abs(qy)
                    if ay > abs_q:
                        abs_q = ay
                    if qr > abs_q:
                        abs_q = qr
                    useful.append(qi)
                    uqueries.append((qx, qy, qr, mg, xg, g0, g1, mask,
                                     abs_q, 1e-11 * (1.0 + abs_q)))
            else:
                if unique_gids and (xg >= unique_gids[0] and mg <= unique_gids[-1]):
                    abs_q = abs(qx)
                    ay = abs(qy)
                    if ay > abs_q:
                        abs_q = ay
                    if qr > abs_q:
                        abs_q = qr
                    useful.append(qi)
                    uqueries.append((qx, qy, qr, mg, xg, 0, 0, 0,
                                     abs_q, 1e-11 * (1.0 + abs_q)))

    state = (counts, masses, best_scores, best_eids)
    for qg in grid_groups:
        _scan_qgroup(qg, uqueries, useful, state, safe_sq, use_agg,
                     safe_mass_sub, unique_gids, bl, br, hypot, sqrt,
                     g_all_min, g_all_max)

    for (grp, fx0, fx1, fy0, fy1, frm, frn, fg0, fg1) in flat_groups:
        for qi in useful:
            qx, qy, qr, min_gid, max_gid = queries[qi]
            if fg1 < min_gid or fg0 > max_gid:
                continue
            dx = (fx0 - qx) if qx < fx0 else ((qx - fx1) if qx > fx1 else 0.0)
            r_reach = (qr + frm) * (1.0 + 1e-11) + 1e-12
            if dx > r_reach:
                continue
            dy = (fy0 - qy) if qy < fy0 else ((qy - fy1) if qy > fy1 else 0.0)
            if dy > r_reach:
                continue
            if safe_sq:
                if dx * dx + dy * dy > r_reach * r_reach:
                    continue
            else:
                if hypot(dx, dy) > r_reach:
                    continue
            count = counts[qi]
            mass_sum = masses[qi]
            best_score = best_scores[qi]
            best_eid = best_eids[qi]
            if min_gid <= fg0 and fg1 <= max_gid:
                for eid, x, y, r, mass, _gid in grp:
                    rsum = r + qr
                    ddx = x - qx
                    if -rsum <= ddx <= rsum:
                        ddy = y - qy
                        if -rsum <= ddy <= rsum:
                            d = hypot(ddx, ddy)
                            if d <= rsum:
                                count += 1
                                mass_sum += mass
                                sc = d - r
                                if sc < best_score or (sc == best_score
                                                       and eid < best_eid):
                                    best_score = sc
                                    best_eid = eid
            else:
                for eid, x, y, r, mass, gid in grp:
                    if min_gid <= gid <= max_gid:
                        rsum = r + qr
                        ddx = x - qx
                        if -rsum <= ddx <= rsum:
                            ddy = y - qy
                            if -rsum <= ddy <= rsum:
                                d = hypot(ddx, ddy)
                                if d <= rsum:
                                    count += 1
                                    mass_sum += mass
                                    sc = d - r
                                    if sc < best_score or (sc == best_score
                                                           and eid < best_eid):
                                        best_score = sc
                                        best_eid = eid
            counts[qi] = count
            masses[qi] = mass_sum
            best_scores[qi] = best_score
            best_eids[qi] = best_eid

    results = []
    for qi in range(nq):
        count = counts[qi]
        mass_sum = masses[qi]
        if count == 0 or mass_sum <= 0.01:
            rmass = 0.0
        elif mass_sum < 1e9:
            rmass = int(mass_sum * 1_000_000.0 + 0.5) * 1e-6
        else:
            rmass = round(mass_sum, 6)
        results.append((count, rmass, best_eids[qi]))
    return results


def _scan_qgroup(qg, queries, useful, state, safe_sq, use_agg,
                 safe_mass_sub, unique_gids, bl, br, hypot, sqrt,
                 g_all_min, g_all_max):
    (qg_use_agg, G, num_cols, g_rmax,
     col_x0, col_x1, col_rmax, col_rmin, col_gmin, col_gmax, col_gmask,
     col_ycnt, col_ymass, col_ly0, col_ly1, col_leaf_objs,
     gx0, gx1, gy0, gy1, grmin, grmax, g_cnt, g_mass) = qg

    t_in = 1.0 - 1e-11
    t_lo = TOL_LO
    t_hi = TOL_HI
    tiny = TINY
    counts = state[0]
    masses = state[1]
    best_scores = state[2]
    best_eids = state[3]
    nq = len(queries)
    leaf_nn_only = _leaf_nn_only

    for qi in range(nq):
        qi_info = queries[qi]
        qx = qi_info[0]
        qy = qi_info[1]
        qr = qi_info[2]
        min_gid = qi_info[3]
        max_gid = qi_info[4]
        oi = useful[qi]
        g0 = qi_info[5]
        g1 = qi_info[6]
        if g0 == g1:
            continue
        mask = qi_info[7]
        abs_q = qi_info[8]
        bs_eps = qi_info[9]
        eps_q = qi_info[9]

        count = counts[oi]
        mass_sum = masses[oi]
        best_score = best_scores[oi]
        best_eid = best_eids[oi]
        all_gid_ok = use_agg or (min_gid <= g_all_min and g_all_max <= max_gid)

        reach = (qr + g_rmax) * (1.0 + 1e-11) + 1e-12 * (1.0 + abs_q)
        # O(1) giant-query shortcut: query fully covers the whole qgroup.
        # Count/mass come from global gid prefixes; only NN needs a scan.
        if use_agg and safe_mass_sub and grmin >= 0.0:
            r_in_g = (qr + grmin) * t_in - eps_q - 1e-12
            if r_in_g > 0.0 and best_eid != -1:
                dxf_g = (gx1 - qx) if 2.0 * qx <= gx0 + gx1 else (qx - gx0)
                dyf_g = (gy1 - qy) if 2.0 * qy <= gy0 + gy1 else (qy - gy0)
                if dxf_g < r_in_g and dyf_g < r_in_g and (
                        dxf_g * dxf_g + dyf_g * dyf_g < r_in_g * r_in_g):
                    t_lim_g = best_score + g_rmax + 1e-11 * (
                        1.0 + abs(best_score) + g_rmax + abs_q)
                    dxn_g = (gx0 - qx) if qx < gx0 else ((qx - gx1) if qx > gx1 else 0.0)
                    dyn_g = (gy0 - qy) if qy < gy0 else ((qy - gy1) if qy > gy1 else 0.0)
                    if t_lim_g < 0.0 or dxn_g > t_lim_g or dyn_g > t_lim_g or (
                            dxn_g * dxn_g + dyn_g * dyn_g > t_lim_g * t_lim_g):
                        counts[oi] = count + g_cnt[g1] - g_cnt[g0]
                        masses[oi] = mass_sum + g_mass[g1] - g_mass[g0]
                        best_scores[oi] = best_score
                        best_eids[oi] = best_eid
                        continue
        sx_lo = bl(col_x1, qx - reach)
        sx_hi = br(col_x0, qx + reach)
        if sx_lo >= sx_hi:
            continue

        if sx_hi - sx_lo >= 2:
            sx_c = bl(col_x1, qx)
            if sx_c < sx_lo:
                sx_c = sx_lo
            elif sx_c >= sx_hi:
                sx_c = sx_hi - 1
            col_seq = [sx_c]
            c = sx_c - 1
            while c >= sx_lo:
                col_seq.append(c)
                c -= 1
            c = sx_c + 1
            while c < sx_hi:
                col_seq.append(c)
                c += 1
        else:
            col_seq = (sx_lo,)

        for c in col_seq:
            if use_agg:
                if not (col_gmask[c] & mask):
                    continue
            else:
                if col_gmax[c] < min_gid or col_gmin[c] > max_gid:
                    continue
            cx0 = col_x0[c]
            cx1 = col_x1[c]
            dx_near = (cx0 - qx) if qx < cx0 else ((qx - cx1) if qx > cx1 else 0.0)
            c_rmax = col_rmax[c]
            span = (qr + c_rmax) * (1.0 + 1e-11) + 1e-12 * (1.0 + abs_q)
            if dx_near > span:
                continue
            skip_nn = False
            if best_eid != -1:
                t_lim = best_score + c_rmax + 1e-11 * (
                    1.0 + abs(best_score) + c_rmax + abs_q)
                if t_lim < 0.0 or dx_near > t_lim:
                    skip_nn = True
            if safe_sq:
                rem = span * span - dx_near * dx_near
                dy_reach = sqrt(rem) if rem > 0.0 else 0.0
            else:
                dy_reach = span
            lys0 = col_ly0[c]
            lys1 = col_ly1[c]
            sy_lo = bl(lys1, qy - dy_reach)
            sy_hi = br(lys0, qy + dy_reach)
            if sy_lo >= sy_hi:
                continue

            dx_far = (cx1 - qx) if 2.0 * qx <= cx0 + cx1 else (qx - cx0)
            r_in = (qr + col_rmin[c]) * t_in - eps_q - 1e-12
            in_lo = sy_lo
            in_hi = sy_lo
            if r_in > 0.0 and dx_far < r_in:
                if safe_sq:
                    rem_in = r_in * r_in - dx_far * dx_far
                    dy_in = (sqrt(rem_in) if rem_in > 0.0 else 0.0) * (1.0 - 1e-12)
                    in_lo = bl(lys0, qy - dy_in, sy_lo, sy_hi)
                    in_hi = br(lys1, qy + dy_in, in_lo, sy_hi)
            col_gid_full = use_agg or (min_gid <= col_gmin[c] and col_gmax[c] <= max_gid)
            agg_ok = use_agg or col_gid_full
            leaf_objs = col_leaf_objs[c]

            if in_lo < in_hi and agg_ok:
                # ---- O(1) aggregate over fully contained leaves ----
                if use_agg:
                    yc = col_ycnt[c]
                    ym = col_ymass[c]
                    ca_ = yc[in_lo]
                    cb_ = yc[in_hi]
                    count += cb_[g1] - cb_[g0] - (ca_[g1] - ca_[g0])
                    if safe_mass_sub:
                        ma_ = ym[in_lo]
                        mb_ = ym[in_hi]
                        mass_sum += mb_[g1] - mb_[g0] - (ma_[g1] - ma_[g0])
                    else:
                        for li in range(in_lo, in_hi):
                            lm_ = leaf_objs[li][8]
                            mass_sum += lm_[g1] - lm_[g0]
                else:
                    for li in range(in_lo, in_hi):
                        lp_ = leaf_objs[li][9]
                        count += len(lp_)
                        for p in lp_:
                            mass_sum += p[3]

                if not skip_nn:
                    nearest = bl(lys0, qy)
                    if nearest < in_lo:
                        nearest = in_lo
                    elif nearest >= in_hi:
                        nearest = in_hi - 1
                    lx0, lx1, ly0, ly1, lrm, lrn, lmask, lcnt, lmass, lpts = leaf_objs[nearest]
                    ok = True
                    if use_agg:
                        if not (lmask & mask):
                            ok = False
                        else:
                            p0 = lcnt[g0]
                            p1 = lcnt[g1]
                    else:
                        p0 = bl(lcnt, min_gid)
                        p1 = br(lcnt, max_gid)
                    if ok and p0 < p1:
                        dxn = (lx0 - qx) if qx < lx0 else ((qx - lx1) if qx > lx1 else 0.0)
                        dyn = (ly0 - qy) if qy < ly0 else ((qy - ly1) if qy > ly1 else 0.0)
                        span_l = (qr + lrm) * (1.0 + 1e-11) + 1e-12 * (1.0 + abs_q)
                        if dxn <= span_l and dyn <= span_l and (
                                (dxn * dxn + dyn * dyn <= span_l * span_l)
                                if safe_sq else (hypot(dxn, dyn) <= span_l)):
                            best_score, best_eid, bs_eps = leaf_nn_only(
                                lpts, p0, p1, qx, qy, qr, best_score,
                                best_eid, bs_eps, safe_sq, hypot, sqrt)
                    if in_hi - in_lo >= 2:
                        t_lim = best_score + c_rmax + 1e-11 * (
                            1.0 + abs(best_score) + c_rmax + abs_q)
                        if t_lim >= 0.0 and dx_near <= t_lim:
                            if safe_sq:
                                rem_nn = t_lim * t_lim - dx_near * dx_near
                                dy_nn = sqrt(rem_nn) if rem_nn > 0.0 else 0.0
                            else:
                                dy_nn = t_lim
                            nn_lo = bl(lys1, qy - dy_nn, in_lo, in_hi)
                            nn_hi = br(lys0, qy + dy_nn, nn_lo, in_hi)
                            for li in range(nn_lo, nn_hi):
                                if li == nearest:
                                    continue
                                lx0, lx1, ly0, ly1, lrm, lrn, lmask, lcnt, lmass, lpts = leaf_objs[li]
                                if use_agg:
                                    if not (lmask & mask):
                                        continue
                                    p0 = lcnt[g0]
                                    p1 = lcnt[g1]
                                else:
                                    p0 = bl(lcnt, min_gid)
                                    p1 = br(lcnt, max_gid)
                                if p0 >= p1:
                                    continue
                                dxn = (lx0 - qx) if qx < lx0 else ((qx - lx1) if qx > lx1 else 0.0)
                                dyn = (ly0 - qy) if qy < ly0 else ((qy - ly1) if qy > ly1 else 0.0)
                                span_l = (qr + lrm) * (1.0 + 1e-11) + 1e-12 * (1.0 + abs_q)
                                if dxn > span_l or dyn > span_l:
                                    continue
                                if safe_sq:
                                    if dxn * dxn + dyn * dyn > span_l * span_l:
                                        continue
                                else:
                                    if hypot(dxn, dyn) > span_l:
                                        continue
                                best_score, best_eid, bs_eps = leaf_nn_only(
                                    lpts, p0, p1, qx, qy, qr, best_score,
                                    best_eid, bs_eps, safe_sq, hypot, sqrt)

                # ---- partial leaves: [sy_lo, in_lo) and [in_hi, sy_hi) ----
                rlo, rhi = sy_lo, in_lo
                for _pass in range(2):
                    for li in range(rlo, rhi):
                        lx0, lx1, ly0, ly1, lrm, lrn, lmask, lcnt, lmass, lpts = leaf_objs[li]
                        if use_agg:
                            if not (lmask & mask):
                                continue
                            p0 = lcnt[g0]
                            p1 = lcnt[g1]
                        else:
                            p0 = bl(lcnt, min_gid)
                            p1 = br(lcnt, max_gid)
                        if p0 >= p1:
                            continue
                        dxn = (lx0 - qx) if qx < lx0 else ((qx - lx1) if qx > lx1 else 0.0)
                        dyn = (ly0 - qy) if qy < ly0 else ((qy - ly1) if qy > ly1 else 0.0)
                        span_l = (qr + lrm) * (1.0 + 1e-11) + 1e-12 * (1.0 + abs_q)
                        if dxn > span_l or dyn > span_l:
                            continue
                        if safe_sq:
                            if dxn * dxn + dyn * dyn > span_l * span_l:
                                continue
                        else:
                            if hypot(dxn, dyn) > span_l:
                                continue
                        leaf_skip_nn = skip_nn
                        if not leaf_skip_nn:
                            t_lim = best_score + lrm + 1e-11 * (
                                1.0 + abs(best_score) + lrm + abs_q)
                            if t_lim < 0.0:
                                leaf_skip_nn = True
                            elif safe_sq:
                                if dxn * dxn + dyn * dyn > t_lim * t_lim:
                                    leaf_skip_nn = True
                            else:
                                if hypot(dxn, dyn) > t_lim:
                                    leaf_skip_nn = True
                        # per-leaf O(1) full containment
                        if use_agg and safe_mass_sub:
                            dxf_l = (lx1 - qx) if 2.0 * qx <= lx0 + lx1 else (qx - lx0)
                            dyf_l = (ly1 - qy) if 2.0 * qy <= ly0 + ly1 else (qy - ly0)
                            r_in_l = (qr + lrn) * t_in - eps_q - 1e-12
                            if r_in_l > 0.0 and dxf_l < r_in_l and dyf_l < r_in_l:
                                if safe_sq:
                                    leaf_full = dxf_l * dxf_l + dyf_l * dyf_l < r_in_l * r_in_l
                                else:
                                    leaf_full = hypot(dxf_l, dyf_l) < r_in_l
                                if leaf_full:
                                    count += p1 - p0
                                    mass_sum += lmass[g1] - lmass[g0]
                                    if leaf_skip_nn:
                                        continue
                                    best_score, best_eid, bs_eps = leaf_nn_only(
                                        lpts, p0, p1, qx, qy, qr, best_score,
                                        best_eid, bs_eps, safe_sq, hypot, sqrt)
                                    continue
                        if leaf_skip_nn:
                            sub = lpts if (p0 == 0 and p1 == len(lpts)) else lpts[p0:p1]
                            if safe_sq:
                                for x, y, r, mass, eid in sub:
                                    ddx = x - qx
                                    rsum = r + qr
                                    if -rsum <= ddx <= rsum:
                                        ddy = y - qy
                                        if -rsum <= ddy <= rsum:
                                            d2 = ddx * ddx + ddy * ddy
                                            rs2 = rsum * rsum
                                            if d2 < rs2 * t_lo:
                                                count += 1
                                                mass_sum += mass
                                            elif d2 <= rs2 * t_hi + tiny:
                                                if hypot(ddx, ddy) <= rsum:
                                                    count += 1
                                                    mass_sum += mass
                            else:
                                for x, y, r, mass, eid in sub:
                                    ddx = x - qx
                                    rsum = r + qr
                                    if -rsum <= ddx <= rsum:
                                        ddy = y - qy
                                        if -rsum <= ddy <= rsum:
                                            if hypot(ddx, ddy) <= rsum:
                                                count += 1
                                                mass_sum += mass
                        else:
                            sub = lpts if (p0 == 0 and p1 == len(lpts)) else lpts[p0:p1]
                            if safe_sq:
                                for x, y, r, mass, eid in sub:
                                    ddx = x - qx
                                    rsum = r + qr
                                    if -rsum <= ddx <= rsum:
                                        ddy = y - qy
                                        if -rsum <= ddy <= rsum:
                                            d2 = ddx * ddx + ddy * ddy
                                            rs2 = rsum * rsum
                                            if d2 > rs2:
                                                if d2 > rs2 * t_hi + tiny:
                                                    continue
                                                d = hypot(ddx, ddy)
                                                if d > rsum:
                                                    continue
                                            else:
                                                d = sqrt(d2)
                                            count += 1
                                            mass_sum += mass
                                            sc = d - r
                                            if sc < best_score or (sc == best_score and eid < best_eid):
                                                best_score = sc
                                                best_eid = eid
                                                bs_eps = 1e-11 * (1.0 + abs(sc))
                            else:
                                for x, y, r, mass, eid in sub:
                                    ddx = x - qx
                                    rsum = r + qr
                                    if -rsum <= ddx <= rsum:
                                        ddy = y - qy
                                        if -rsum <= ddy <= rsum:
                                            d = hypot(ddx, ddy)
                                            if d <= rsum:
                                                count += 1
                                                mass_sum += mass
                                                sc = d - r
                                                if sc < best_score or (sc == best_score and eid < best_eid):
                                                    best_score = sc
                                                    best_eid = eid
                                                    bs_eps = 1e-11 * (1.0 + abs(sc))
                    rlo, rhi = in_hi, sy_hi
            else:
                # ---- no fully-contained block: scan all overlapping leaves ----
                for li in range(sy_lo, sy_hi):
                    lx0, lx1, ly0, ly1, lrm, lrn, lmask, lcnt, lmass, lpts = leaf_objs[li]
                    if use_agg:
                        if not (lmask & mask):
                            continue
                        p0 = lcnt[g0]
                        p1 = lcnt[g1]
                    else:
                        p0 = bl(lcnt, min_gid)
                        p1 = br(lcnt, max_gid)
                    if p0 >= p1:
                        continue
                    dxn = (lx0 - qx) if qx < lx0 else ((qx - lx1) if qx > lx1 else 0.0)
                    dyn = (ly0 - qy) if qy < ly0 else ((qy - ly1) if qy > ly1 else 0.0)
                    span_l = (qr + lrm) * (1.0 + 1e-11) + 1e-12 * (1.0 + abs_q)
                    if dxn > span_l or dyn > span_l:
                        continue
                    if safe_sq:
                        if dxn * dxn + dyn * dyn > span_l * span_l:
                            continue
                    else:
                        if hypot(dxn, dyn) > span_l:
                            continue
                    leaf_skip_nn = skip_nn
                    if not leaf_skip_nn:
                        t_lim = best_score + lrm + 1e-11 * (
                            1.0 + abs(best_score) + lrm + abs_q)
                        if t_lim < 0.0:
                            leaf_skip_nn = True
                        elif safe_sq:
                            if dxn * dxn + dyn * dyn > t_lim * t_lim:
                                leaf_skip_nn = True
                        else:
                            if hypot(dxn, dyn) > t_lim:
                                leaf_skip_nn = True
                    if use_agg and safe_mass_sub:
                        dxf_l = (lx1 - qx) if 2.0 * qx <= lx0 + lx1 else (qx - lx0)
                        dyf_l = (ly1 - qy) if 2.0 * qy <= ly0 + ly1 else (qy - ly0)
                        r_in_l = (qr + lrn) * t_in - eps_q - 1e-12
                        if r_in_l > 0.0 and dxf_l < r_in_l and dyf_l < r_in_l:
                            if safe_sq:
                                leaf_full = dxf_l * dxf_l + dyf_l * dyf_l < r_in_l * r_in_l
                            else:
                                leaf_full = hypot(dxf_l, dyf_l) < r_in_l
                            if leaf_full:
                                count += p1 - p0
                                mass_sum += lmass[g1] - lmass[g0]
                                if leaf_skip_nn:
                                    continue
                                best_score, best_eid, bs_eps = leaf_nn_only(
                                    lpts, p0, p1, qx, qy, qr, best_score,
                                    best_eid, bs_eps, safe_sq, hypot, sqrt)
                                continue
                    if leaf_skip_nn:
                        sub = lpts if (p0 == 0 and p1 == len(lpts)) else lpts[p0:p1]
                        if safe_sq:
                            for x, y, r, mass, eid in sub:
                                ddx = x - qx
                                rsum = r + qr
                                if -rsum <= ddx <= rsum:
                                    ddy = y - qy
                                    if -rsum <= ddy <= rsum:
                                        d2 = ddx * ddx + ddy * ddy
                                        rs2 = rsum * rsum
                                        if d2 < rs2 * t_lo:
                                            count += 1
                                            mass_sum += mass
                                        elif d2 <= rs2 * t_hi + tiny:
                                            if hypot(ddx, ddy) <= rsum:
                                                count += 1
                                                mass_sum += mass
                        else:
                            for x, y, r, mass, eid in sub:
                                ddx = x - qx
                                rsum = r + qr
                                if -rsum <= ddx <= rsum:
                                    ddy = y - qy
                                    if -rsum <= ddy <= rsum:
                                        if hypot(ddx, ddy) <= rsum:
                                            count += 1
                                            mass_sum += mass
                    else:
                        sub = lpts if (p0 == 0 and p1 == len(lpts)) else lpts[p0:p1]
                        if safe_sq:
                            for x, y, r, mass, eid in sub:
                                ddx = x - qx
                                rsum = r + qr
                                if -rsum <= ddx <= rsum:
                                    ddy = y - qy
                                    if -rsum <= ddy <= rsum:
                                        d2 = ddx * ddx + ddy * ddy
                                        rs2 = rsum * rsum
                                        if d2 > rs2:
                                            if d2 > rs2 * t_hi + tiny:
                                                continue
                                            d = hypot(ddx, ddy)
                                            if d > rsum:
                                                continue
                                        else:
                                            d = sqrt(d2)
                                        count += 1
                                        mass_sum += mass
                                        sc = d - r
                                        if sc < best_score or (sc == best_score and eid < best_eid):
                                            best_score = sc
                                            best_eid = eid
                                            bs_eps = 1e-11 * (1.0 + abs(sc))
                        else:
                            for x, y, r, mass, eid in sub:
                                ddx = x - qx
                                rsum = r + qr
                                if -rsum <= ddx <= rsum:
                                    ddy = y - qy
                                    if -rsum <= ddy <= rsum:
                                        d = hypot(ddx, ddy)
                                        if d <= rsum:
                                            count += 1
                                            mass_sum += mass
                                            sc = d - r
                                            if sc < best_score or (sc == best_score and eid < best_eid):
                                                best_score = sc
                                                best_eid = eid
                                                bs_eps = 1e-11 * (1.0 + abs(sc))

        counts[oi] = count
        masses[oi] = mass_sum
        best_scores[oi] = best_score
        best_eids[oi] = best_eid


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    n = len(entities)
    if n == 0:
        return {
            "query_results": [(0, 0.0, -1)] * len(queries),
            "pair_count": 0,
            "pair_energy": 0.0,
            "pair_checksum": 0,
        }

    min_x = INF
    max_x = -INF
    min_y = INF
    max_y = -INF
    max_r = 0.0
    total_mass = 0.0
    min_pos_mass = INF
    gids = set()
    for eid, x, y, r, mass, gid in entities:
        if x < min_x:
            min_x = x
        elif x > max_x:
            max_x = x
        if y < min_y:
            min_y = y
        elif y > max_y:
            max_y = y
        if r > max_r:
            max_r = r
        total_mass += mass
        if 0.0 < mass < min_pos_mass:
            min_pos_mass = mass
        gids.add(gid)
    unique_gids = sorted(gids)
    if min_pos_mass == INF:
        min_pos_mass = 0.0

    max_coord = abs(min_x)
    for v in (abs(max_x), abs(min_y), abs(max_y), max_r):
        if v > max_coord:
            max_coord = v
    if queries:
        q_min_x = INF
        q_max_x = -INF
        q_min_y = INF
        q_max_y = -INF
        q_min_r = INF
        q_max_r = -INF
        for qx, qy, qr, _mg, _xg in queries:
            if qx < q_min_x:
                q_min_x = qx
            elif qx > q_max_x:
                q_max_x = qx
            if qy < q_min_y:
                q_min_y = qy
            elif qy > q_max_y:
                q_max_y = qy
            if qr < q_min_r:
                q_min_r = qr
            elif qr > q_max_r:
                q_max_r = qr
        mc = abs(q_min_x)
        for v in (abs(q_max_x), abs(q_min_y), abs(q_max_y),
                  abs(q_min_r), abs(q_max_r)):
            if v > mc:
                mc = v
        if mc > max_coord:
            max_coord = mc
    safe_sq = max_coord < 1e139

    pc, pe, px = _compute_pairs(entities, unique_gids, max_r, safe_sq)
    qres = _run_queries(entities, queries, unique_gids, safe_sq,
                        total_mass, min_pos_mass)
    return {
        "query_results": qres,
        "pair_count": pc,
        "pair_energy": round(pe, 4),
        "pair_checksum": px,
    }
