"""Spatial analytics: bucketed grid pairing engine + tiered adaptive query grid."""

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

# forward half-neighbourhood offsets for the pairing grid (cell size = Rmax)
PAIR_OFFSETS = (
    (0, 1), (0, 2),
    (1, -2), (1, -1), (1, 0), (1, 1), (1, 2),
    (2, -2), (2, -1), (2, 0), (2, 1), (2, 2),
)

DENSE_LIMIT = 120000
CELL_FALLBACK = 1024
MAX_QUERY_TIERS = 2
MAX_QUERY_BUCKETS = 1
QUERY_GROW = 1.1  # reuse a query grid when the scale differs by less than 10%

# D in s = S_rep / D
D_DENSE = 0.6
D_SPARSE = 1.05


def _calc_bounds_and_build(ents, inv_s, minx, miny, build_occupied):
    """Two-pass dense/sparse grid build with cell layout [cell_rmax, [recs]]."""
    max_cx = 0
    max_cy = 0
    for rec in ents:
        cx = int((rec[1] - minx) * inv_s)
        cy = int((rec[2] - miny) * inv_s)
        if cx > max_cx:
            max_cx = cx
        if cy > max_cy:
            max_cy = cy

    stride = max_cy + 5
    size = (max_cx + 3) * stride
    dense = size <= DENSE_LIMIT
    cells = [None] * size if dense else {}
    occupied = [] if build_occupied else None

    if dense:
        for rec in ents:
            cx = int((rec[1] - minx) * inv_s)
            cy = int((rec[2] - miny) * inv_s)
            key = cx * stride + cy + 2
            cell = cells[key]
            if cell is None:
                cells[key] = [rec[3], [rec]]
                if build_occupied:
                    occupied.append(key)
            else:
                if rec[3] > cell[0]:
                    cell[0] = rec[3]
                cell[1].append(rec)
    else:
        for rec in ents:
            cx = int((rec[1] - minx) * inv_s)
            cy = int((rec[2] - miny) * inv_s)
            key = cx * stride + cy + 2
            cell = cells.get(key)
            if cell is None:
                cells[key] = [rec[3], [rec]]
            else:
                if rec[3] > cell[0]:
                    cell[0] = rec[3]
                cell[1].append(rec)
        if build_occupied:
            occupied = list(cells.keys())

    return max_cx, max_cy, stride, cells, dense, occupied


def _tier_stats(ents):
    Rmax = 0.0
    minx = float("inf")
    miny = float("inf")
    for rec in ents:
        x = rec[1]
        y = rec[2]
        r = rec[3]
        if r > Rmax:
            Rmax = r
        if x < minx:
            minx = x
        if y < miny:
            miny = y
    return Rmax, minx, miny


def _build_pair_buckets(recs):
    """Radius-2x buckets; returns list of bucket tuples with built pairing grids."""
    pos_rs = sorted(r for (_, _, _, r, _, _) in recs if r > 0.0)
    caps = []
    i = 0
    npos = len(pos_rs)
    while i < npos:
        r0 = pos_rs[i]
        cap = 2.0 * r0
        j = i + 1
        while j < npos and pos_rs[j] <= cap:
            j += 1
        caps.append(cap)
        i = j

    nbr = len(caps)
    bucket_ents = [[] for _ in range(nbr)]
    zero_ents = []
    if nbr:
        for rec in recs:
            r = rec[3]
            if r <= 0.0:
                zero_ents.append(rec)
                continue
            lo = 0
            hi = nbr - 1
            while lo < hi:
                mid = (lo + hi) // 2
                if r <= caps[mid]:
                    hi = mid
                else:
                    lo = mid + 1
            bucket_ents[lo].append(rec)
    else:
        zero_ents = list(recs)

    if zero_ents:
        if bucket_ents and bucket_ents[0]:
            bucket_ents[0].extend(zero_ents)
        elif bucket_ents:
            bucket_ents[0] = zero_ents
        else:
            bucket_ents.append(zero_ents)

    # conservative merge of tiny buckets into the next larger non-empty bucket
    tiny = len(recs) // 128
    if tiny < 16:
        tiny = 16
    merged = []
    carry = None
    for ents in bucket_ents:
        if not ents:
            continue
        if carry is not None:
            ents = carry + ents
            carry = None
        if len(ents) < tiny:
            carry = ents
            continue
        merged.append(ents)
    if carry is not None:
        if merged:
            # only a tiny tail remains: merge it into the nearest (larger) bucket
            merged[-1] = merged[-1] + carry
        else:
            merged.append(carry)

    buckets = []
    for ents in merged:
        Rmax, minx, miny = _tier_stats(ents)
        s = Rmax * (1.0 + 1e-9) if Rmax > 0.0 else 1.0
        max_cx, max_cy, stride, cells, dense, occupied = _calc_bounds_and_build(
            ents, 1.0 / s, minx, miny, True
        )
        buckets.append((ents, Rmax, minx, miny, s, max_cx, max_cy, stride, cells, dense, occupied))
    return buckets


def _split_query_buckets(q_tuples):
    """Split query indices into <= MAX_QUERY_BUCKETS buckets by qr."""
    n = len(q_tuples)
    if n == 0:
        return []
    groups = [list(range(n))]
    eps = 1e-12

    while len(groups) < MAX_QUERY_BUCKETS:
        best_gap = 0.0
        best_pos = -1
        for pos, g in enumerate(groups):
            if len(g) < 2:
                continue
            g.sort(key=lambda idx: q_tuples[idx][2])
            for k in range(len(g) - 1):
                a = q_tuples[g[k]][2] + eps
                b = q_tuples[g[k + 1]][2] + eps
                ratio = b / a
                if ratio > best_gap:
                    best_gap = ratio
                    best_pos = pos
                    best_split = k + 1

        if best_pos < 0:
            break
        g = groups[best_pos]
        g.sort(key=lambda idx: q_tuples[idx][2])
        min_q = q_tuples[g[0]][2]
        max_q = q_tuples[g[-1]][2]
        ratio = (max_q + eps) / (min_q + eps)
        if best_gap >= 2.0:
            k = best_split
        elif ratio >= 2.5:
            tot = 0.0
            for idx in g:
                tot += q_tuples[idx][2]
            half = tot * 0.5
            acc = 0.0
            k = 1
            for k2, idx in enumerate(g):
                acc += q_tuples[idx][2]
                if acc >= half:
                    k = k2 + 1 if k2 + 1 < len(g) else len(g) - 1
                    break
            if k <= 0:
                k = 1
            if k >= len(g):
                k = len(g) - 1
        else:
            break
        groups[best_pos] = g[:k]
        groups.append(g[k:])

    return [g for g in groups if g]


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    """Compute circle-query aggregates and cross-group entity collision metrics."""
    hypot = math.hypot
    floor = math.floor
    sqrt = math.sqrt
    MASK = CHECKSUM_MASK
    MUL_A = CHECKSUM_MUL_A
    MUL_B = CHECKSUM_MUL_B
    INF = float("inf")

    recs = [(gid, x, y, r, mass, eid) for (eid, x, y, r, mass, gid) in entities]
    if not recs:
        return {
            "query_results": [(0, 0.0, -1) for _ in queries],
            "pair_count": 0,
            "pair_energy": 0.0,
            "pair_checksum": 0,
        }

    # ---------------- pairing ----------------
    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0

    gid_min = recs[0][0]
    gid_max = recs[0][0]
    for rec in recs:
        g = rec[0]
        if g < gid_min:
            gid_min = g
        if g > gid_max:
            gid_max = g

    buckets = _build_pair_buckets(recs)

    TOL_A = 1.000000000002
    TOL_B = 1e-12
    if gid_min != gid_max:
        for (ents, Rmax, minx, miny, s, max_cx, max_cy, stride, cells, dense, occupied) in buckets:
            cells_get = None if dense else cells.get
            deltas = [dx * stride + dy for dx, dy in PAIR_OFFSETS]

            for key in occupied:
                cell = cells[key] if dense else cells_get(key)
                lst = cell[1]
                cell_len = len(lst)
                if cell_len > 1:
                    for ii in range(cell_len - 1):
                        gi, xi, yi, ri, mi, eidi = lst[ii]
                        for jj in range(ii + 1, cell_len):
                            gj, xj, yj, rj, mj, eidj = lst[jj]
                            if gi != gj:
                                dx_ = xi - xj
                                dy_ = yi - yj
                                R = ri + rj
                                d2 = dx_ * dx_ + dy_ * dy_
                                if d2 <= R * R * TOL_A + TOL_B:
                                    d = hypot(dx_, dy_)
                                    if d <= R:
                                        pair_count += 1
                                        pair_energy += (mi * mj) / (1.0 + d)
                                        a = eidi
                                        b = eidj
                                        if a > b:
                                            a, b = b, a
                                        pair_checksum ^= ((a * MUL_A) ^ (b * MUL_B)) & MASK

                neighbors = []
                for delta in deltas:
                    other_cell = cells[key + delta] if dense else cells_get(key + delta)
                    if other_cell is not None:
                        neighbors.append(other_cell[1])
                if not neighbors:
                    continue
                for gi, xi, yi, ri, mi, eidi in lst:
                    for other in neighbors:
                        for gj, xj, yj, rj, mj, eidj in other:
                            if gi != gj:
                                dx_ = xi - xj
                                dy_ = yi - yj
                                R = ri + rj
                                d2 = dx_ * dx_ + dy_ * dy_
                                if d2 <= R * R * TOL_A + TOL_B:
                                    d = hypot(dx_, dy_)
                                    if d <= R:
                                        pair_count += 1
                                        pair_energy += (mi * mj) / (1.0 + d)
                                        a = eidi
                                        b = eidj
                                        if a > b:
                                            a, b = b, a
                                        pair_checksum ^= ((a * MUL_A) ^ (b * MUL_B)) & MASK

        nb = len(buckets)
        for bi in range(nb - 1):
            B_ents, B_Rmax, B_minx, B_miny, B_s, B_mcx, B_mcy, B_stride, B_cells, B_dense, B_occ = buckets[bi]
            for ai in range(bi + 1, nb):
                A_ents, A_Rmax, A_minx, A_miny, A_s, A_mcx, A_mcy, A_stride, A_cells, A_dense, A_occ = buckets[ai]
                sum_R = A_Rmax + B_Rmax
                cost_A = len(A_ents) * ((2.0 * sum_R / B_s + 1.0) ** 2)
                cost_B = len(B_ents) * ((2.0 * sum_R / A_s + 1.0) ** 2)
                if cost_A <= cost_B:
                    S_ents, T_Rmax, T_minx, T_miny, T_s, T_maxx, T_maxy, T_stride, T_cells, T_dense, T_ents = (
                        A_ents, B_Rmax, B_minx, B_miny, B_s, B_mcx, B_mcy, B_stride, B_cells, B_dense, B_ents
                    )
                else:
                    S_ents, T_Rmax, T_minx, T_miny, T_s, T_maxx, T_maxy, T_stride, T_cells, T_dense, T_ents = (
                        B_ents, A_Rmax, A_minx, A_miny, A_s, A_mcx, A_mcy, A_stride, A_cells, A_dense, A_ents
                    )
                T_get = None if T_dense else T_cells.get
                for gi, xi, yi, ri, mi, eidi in S_ents:
                    rad = ri + T_Rmax
                    span = rad + 1e-9 * (abs(xi) + abs(yi) + rad + 1.0)
                    cxl = floor((xi - span - T_minx) / T_s)
                    cxr = floor((xi + span - T_minx) / T_s)
                    cyl = floor((yi - span - T_miny) / T_s)
                    cyr = floor((yi + span - T_miny) / T_s)
                    if cxl < 0:
                        cxl = 0
                    if cyl < 0:
                        cyl = 0
                    if cxr > T_maxx:
                        cxr = T_maxx
                    if cyr > T_maxy:
                        cyr = T_maxy
                    if cxl > cxr or cyl > cyr:
                        continue
                    cell_count = (cxr - cxl + 1) * (cyr - cyl + 1)
                    if cell_count > CELL_FALLBACK:
                        for gj, xj, yj, rj, mj, eidj in T_ents:
                            if gi != gj:
                                dx_ = xi - xj
                                dy_ = yi - yj
                                R = ri + rj
                                d2 = dx_ * dx_ + dy_ * dy_
                                if d2 <= R * R * TOL_A + TOL_B:
                                    d = hypot(dx_, dy_)
                                    if d <= R:
                                        pair_count += 1
                                        pair_energy += (mi * mj) / (1.0 + d)
                                        a = eidi
                                        b = eidj
                                        if a > b:
                                            a, b = b, a
                                        pair_checksum ^= ((a * MUL_A) ^ (b * MUL_B)) & MASK
                    else:
                        for cx in range(cxl, cxr + 1):
                            base = cx * T_stride
                            for cy in range(cyl, cyr + 1):
                                key = base + cy + 2
                                cell = T_cells[key] if T_dense else T_get(key)
                                if cell is None:
                                    continue
                                for gj, xj, yj, rj, mj, eidj in cell[1]:
                                    if gi != gj:
                                        dx_ = xi - xj
                                        dy_ = yi - yj
                                        R = ri + rj
                                        d2 = dx_ * dx_ + dy_ * dy_
                                        if d2 <= R * R * TOL_A + TOL_B:
                                            d = hypot(dx_, dy_)
                                            if d <= R:
                                                pair_count += 1
                                                pair_energy += (mi * mj) / (1.0 + d)
                                                a = eidi
                                                b = eidj
                                                if a > b:
                                                    a, b = b, a
                                                pair_checksum ^= ((a * MUL_A) ^ (b * MUL_B)) & MASK

    # ---------------- query engine ----------------
    results: list[QueryResult] = [(0, 0.0, -1)] * len(queries)
    if queries and gid_min <= gid_max:
        q_tuples = [(float(q[0]), float(q[1]), float(q[2]), int(q[3]), int(q[4])) for q in queries]
        q_buckets = _split_query_buckets(q_tuples)

        # query entity tiers: merge raw radius buckets greedily down to <= MAX_QUERY_TIERS
        tiers_ents = [b[0] for b in buckets]
        tiers_raw = [(b[1], len(b[0])) for b in buckets]  # (Rmax, count)
        while len(tiers_ents) > MAX_QUERY_TIERS:
            best_delta = INF
            best_i = 0
            for i in range(len(tiers_ents) - 1):
                Ra, na = tiers_raw[i]
                Rb, nb_ = tiers_raw[i + 1]
                Rm = Ra if Ra >= Rb else Rb
                delta = (na + nb_) * Rm * Rm - na * Ra * Ra - nb_ * Rb * Rb
                if delta < best_delta:
                    best_delta = delta
                    best_i = i
            tiers_ents[best_i] = tiers_ents[best_i] + tiers_ents[best_i + 1]
            del tiers_ents[best_i + 1]
            Ra, na = tiers_raw[best_i]
            Rb, nb_ = tiers_raw[best_i + 1]
            tiers_raw[best_i] = (Ra if Ra >= Rb else Rb, na + nb_)
            del tiers_raw[best_i + 1]

        tier_info = []
        nrecs = len(recs)
        sparse_thresh = nrecs // 16
        if sparse_thresh < 256:
            sparse_thresh = 256
        for ents in tiers_ents:
            Rmax, minx, miny = _tier_stats(ents)
            sparse = len(ents) <= sparse_thresh
            tier_info.append((ents, Rmax, minx, miny, sparse))

        # per query-bucket, per-tier grid cache
        tier_grids = [[] for _ in tier_info]
        bucket_tiers = []
        for g in q_buckets:
            m = len(g)
            sum_qr = 0.0
            sum_qr2 = 0.0
            for idx in g:
                qr_ = q_tuples[idx][2]
                sum_qr += qr_
                sum_qr2 += qr_ * qr_
            mean_qr = sum_qr / m
            mean_qr2 = sum_qr2 / m
            lst = []
            for ti, (ents, Rmax, minx, miny, sparse) in enumerate(tier_info):
                S_rep = sqrt(mean_qr2 + 2.0 * Rmax * mean_qr + Rmax * Rmax)
                if S_rep <= 0.0:
                    s = 1.0
                else:
                    s = S_rep / (D_SPARSE if sparse else D_DENSE)
                grids = tier_grids[ti]
                found = None
                for gs, ginfo in grids:
                    if gs / QUERY_GROW <= s <= gs * QUERY_GROW:
                        found = ginfo
                        break
                if found is None:
                    inv_s = 1.0 / s
                    max_cx, max_cy, stride, cells, dense, _ = _calc_bounds_and_build(
                        ents, inv_s, minx, miny, False
                    )
                    found = (Rmax, minx, miny, inv_s, s, max_cx, max_cy, stride, cells, dense, ents)
                    grids.append((s, found))
                lst.append(found)
            bucket_tiers.append(lst)

        scratch = [0.0] * (CELL_FALLBACK + 2)
        for bi, g in enumerate(q_buckets):
            q_specs = []
            for idx in g:
                qx, qy, qr, min_gid, max_gid = q_tuples[idx]
                if min_gid > gid_max or max_gid < gid_min:
                    results[idx] = (0, 0.0, -1)
                    continue
                q_abs = abs(qx) + abs(qy)
                q_pad = 1e-9 * (q_abs + qr + 1.0)
                q_specs.append((idx, qx, qy, qr, min_gid, max_gid, q_pad, q_abs))
            if not q_specs:
                continue
            grids_here = bucket_tiers[bi]
            for idx, qx, qy, qr, min_gid, max_gid, q_pad, q_abs in q_specs:
                count = 0
                mass_sum = 0.0
                best_score = INF
                best_eid = -1
                for (T_Rmax, T_minx, T_miny, T_inv_s, T_s, T_maxx, T_maxy,
                     T_stride, T_cells, T_dense, T_ents) in grids_here:
                    search = qr + T_Rmax
                    pad = 1e-9 * (q_abs + search + 1.0) + 1e-12 * T_s
                    span = search + pad
                    cxl = int((qx - span - T_minx) * T_inv_s)
                    cxr = int((qx + span - T_minx) * T_inv_s)
                    cyl = int((qy - span - T_miny) * T_inv_s)
                    cyr = int((qy + span - T_miny) * T_inv_s)
                    if cxl < 0:
                        cxl = 0
                    if cyl < 0:
                        cyl = 0
                    if cxr > T_maxx:
                        cxr = T_maxx
                    if cyr > T_maxy:
                        cyr = T_maxy
                    if cxl > cxr or cyl > cyr:
                        continue
                    cell_count = (cxr - cxl + 1) * (cyr - cyl + 1)
                    if cell_count > CELL_FALLBACK:
                        for g2, x, y, r, mass, eid in T_ents:
                            if min_gid <= g2 <= max_gid:
                                dx_ = x - qx
                                dy_ = y - qy
                                R = r + qr
                                d2 = dx_ * dx_ + dy_ * dy_
                                if d2 <= R * R * TOL_A + TOL_B:
                                    d = hypot(dx_, dy_)
                                    if d <= R:
                                        count += 1
                                        mass_sum += mass
                                        score = d - r
                                        if score < best_score or (
                                            score == best_score and eid < best_eid
                                        ):
                                            best_score = score
                                            best_eid = eid
                        continue

                    for cy in range(cyl, cyr + 1):
                        y0 = T_miny + cy * T_s
                        if qy < y0:
                            ddy = y0 - qy
                        elif qy > y0 + T_s:
                            ddy = qy - (y0 + T_s)
                        else:
                            ddy = 0.0
                        scratch[cy - cyl] = ddy * ddy

                    cells_get = None if T_dense else T_cells.get
                    cxs = range(cxl, cxr + 1)
                    cys = range(cyl, cyr + 1)
                    for cx in cxs:
                        x0 = T_minx + cx * T_s
                        if qx < x0:
                            ddx = x0 - qx
                        elif qx > x0 + T_s:
                            ddx = qx - (x0 + T_s)
                        else:
                            ddx = 0.0
                        ddx2 = ddx * ddx
                        base = cx * T_stride + 2
                        for cy in cys:
                            key = base + cy
                            cell = T_cells[key] if T_dense else cells_get(key)
                            if cell is None:
                                continue
                            rmx, recs_cell = cell
                            limr = qr + rmx + q_pad
                            limr2 = limr * limr
                            if ddx2 + scratch[cy - cyl] > limr2:
                                continue
                            for g2, x, y, r, mass, eid in recs_cell:
                                if min_gid <= g2 <= max_gid:
                                    dx_ = x - qx
                                    dy_ = y - qy
                                    R = r + qr
                                    d2 = dx_ * dx_ + dy_ * dy_
                                    if d2 <= R * R * TOL_A + TOL_B:
                                        d = hypot(dx_, dy_)
                                        if d <= R:
                                            count += 1
                                            mass_sum += mass
                                            score = d - r
                                            if score < best_score or (
                                                score == best_score and eid < best_eid
                                            ):
                                                best_score = score
                                                best_eid = eid
                results[idx] = (count, round(mass_sum, 6), best_eid)

    return {
        "query_results": results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum,
    }
