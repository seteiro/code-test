"""Adaptive multi-tier spatial join and range analytics implementation."""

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


def _build_tier(
    ent_list: list[Entity],
    use_gid_mask: bool,
    gid_base: int,
) -> dict:
    """Build a two-level (fine cells + 8x8 macro blocks) spatial index for one tier."""
    floor = math.floor
    eps_mul = 1.000000000002
    eps_add = 1e-24

    first = ent_list[0]
    min_x = max_x = first[1]
    min_y = max_y = first[2]
    min_r = max_r = first[3]
    t_min_gid = t_max_gid = first[5]
    t_gid_mask = 0

    for eid, x, y, r, mass, gid in ent_list:
        if x < min_x:
            min_x = x
        elif x > max_x:
            max_x = x
        if y < min_y:
            min_y = y
        elif y > max_y:
            max_y = y
        if r < min_r:
            min_r = r
        elif r > max_r:
            max_r = r
        if gid < t_min_gid:
            t_min_gid = gid
        elif gid > t_max_gid:
            t_max_gid = gid
        if use_gid_mask:
            t_gid_mask |= 1 << (gid - gid_base)

    span = max_x - min_x
    span_y = max_y - min_y
    if span_y > span:
        span = span_y
    target_h = 2.002 * max_r
    ratio = span / 256.0
    if ratio > target_h:
        target_h = ratio
    if target_h <= 0.0:
        target_h = 1.0
    exp_k = math.ceil(math.log2(target_h))
    if exp_k < -30:
        exp_k = -30
    elif exp_k > 60:
        exp_k = 60
    h = math.ldexp(1.0, exp_k)
    inv_h = math.ldexp(1.0, -exp_k)

    min_cx = floor(min_x * inv_h)
    max_cx = floor(max_x * inv_h)
    min_cy = floor(min_y * inv_h)
    max_cy = floor(max_y * inv_h)
    W = max_cx - min_cx + 1
    H_cells = max_cy - min_cy + 1
    use_flat = (W * H_cells) <= 131072

    tier: dict = {
        "ent_list": ent_list,
        "min_x": min_x,
        "max_x": max_x,
        "min_y": min_y,
        "max_y": max_y,
        "min_r": min_r,
        "max_r": max_r,
        "t_min_gid": t_min_gid,
        "t_max_gid": t_max_gid,
        "t_gid_mask": t_gid_mask,
        "h": h,
        "inv_h": inv_h,
        "min_cx": min_cx,
        "max_cx": max_cx,
        "min_cy": min_cy,
        "max_cy": max_cy,
        "W": W,
        "H_cells": H_cells,
        "use_flat": use_flat,
    }

    if use_flat:
        stride = W + 1
        fine_grid: list[list[Entity] | None] = [None] * ((H_cells + 2) * stride)
        non_empty_f_indices: list[int] = []

        BW = ((W - 1) >> 3) + 1
        BH = ((H_cells - 1) >> 3) + 1
        raw_blocks: list[list[Entity] | None] = [None] * (BW * BH)

        for e in ent_list:
            cx = floor(e[1] * inv_h) - min_cx
            cy = floor(e[2] * inv_h) - min_cy
            f_idx = (cy + 1) * stride + cx
            cell = fine_grid[f_idx]
            if cell is None:
                fine_grid[f_idx] = [e]
                non_empty_f_indices.append(f_idx)
            else:
                cell.append(e)
            b_idx = (cy >> 3) * BW + (cx >> 3)
            bcell = raw_blocks[b_idx]
            if bcell is None:
                raw_blocks[b_idx] = [e]
            else:
                bcell.append(e)

        coarse_grid: list[tuple | None] = [None] * (BW * BH)
        non_empty_blocks: list[tuple] = []
        for b_idx in range(BW * BH):
            b_ents = raw_blocks[b_idx]
            if b_ents is None:
                continue
            b_xmin = b_xmax = b_ents[0][1]
            b_ymin = b_ymax = b_ents[0][2]
            b_min_r = b_max_r = b_ents[0][3]
            b_mass_sum = 0.0
            b_min_gid = b_max_gid = b_ents[0][5]
            b_gid_mask = 0
            for eid, x, y, r, mass, gid in b_ents:
                if x < b_xmin:
                    b_xmin = x
                elif x > b_xmax:
                    b_xmax = x
                if y < b_ymin:
                    b_ymin = y
                elif y > b_ymax:
                    b_ymax = y
                if r < b_min_r:
                    b_min_r = r
                elif r > b_max_r:
                    b_max_r = r
                b_mass_sum += mass
                if gid < b_min_gid:
                    b_min_gid = gid
                elif gid > b_max_gid:
                    b_max_gid = gid
                if use_gid_mask:
                    b_gid_mask |= 1 << (gid - gid_base)
            by = b_idx // BW
            bx = b_idx - by * BW
            blk = (
                b_idx,
                bx,
                by,
                b_ents,
                b_xmin,
                b_ymin,
                b_xmax,
                b_ymax,
                b_min_r,
                b_max_r,
                len(b_ents),
                b_mass_sum,
                b_min_gid,
                b_max_gid,
                b_gid_mask,
            )
            coarse_grid[b_idx] = blk
            non_empty_blocks.append(blk)

        tier["stride"] = stride
        tier["fine_grid"] = fine_grid
        tier["non_empty_f_indices"] = non_empty_f_indices
        tier["BW"] = BW
        tier["BH"] = BH
        tier["coarse_grid"] = coarse_grid
        tier["non_empty_blocks"] = non_empty_blocks
    else:
        fine_dict: dict[tuple[int, int], list[Entity]] = {}
        raw_bdict: dict[tuple[int, int], list[Entity]] = {}
        for e in ent_list:
            cx = floor(e[1] * inv_h)
            cy = floor(e[2] * inv_h)
            key = (cx, cy)
            cell = fine_dict.get(key)
            if cell is None:
                fine_dict[key] = [e]
            else:
                cell.append(e)
            bkey = (cx >> 3, cy >> 3)
            bcell = raw_bdict.get(bkey)
            if bcell is None:
                raw_bdict[bkey] = [e]
            else:
                bcell.append(e)

        coarse_dict: dict[tuple[int, int], tuple] = {}
        non_empty_blocks = []
        for bkey, b_ents in raw_bdict.items():
            b_xmin = b_xmax = b_ents[0][1]
            b_ymin = b_ymax = b_ents[0][2]
            b_min_r = b_max_r = b_ents[0][3]
            b_mass_sum = 0.0
            b_min_gid = b_max_gid = b_ents[0][5]
            b_gid_mask = 0
            for eid, x, y, r, mass, gid in b_ents:
                if x < b_xmin:
                    b_xmin = x
                elif x > b_xmax:
                    b_xmax = x
                if y < b_ymin:
                    b_ymin = y
                elif y > b_ymax:
                    b_ymax = y
                if r < b_min_r:
                    b_min_r = r
                elif r > b_max_r:
                    b_max_r = r
                b_mass_sum += mass
                if gid < b_min_gid:
                    b_min_gid = gid
                elif gid > b_max_gid:
                    b_max_gid = gid
                if use_gid_mask:
                    b_gid_mask |= 1 << (gid - gid_base)
            blk = (
                bkey,
                bkey[0],
                bkey[1],
                b_ents,
                b_xmin,
                b_ymin,
                b_xmax,
                b_ymax,
                b_min_r,
                b_max_r,
                len(b_ents),
                b_mass_sum,
                b_min_gid,
                b_max_gid,
                b_gid_mask,
            )
            coarse_dict[bkey] = blk
            non_empty_blocks.append(blk)

        tier["fine_dict"] = fine_dict
        tier["coarse_dict"] = coarse_dict
        tier["non_empty_blocks"] = non_empty_blocks

    return tier


def run_spatial_analytics(
    entities: list[Entity],
    queries: list[Query],
) -> AnalyticsResult:
    """Compute circle-query aggregates and cross-group entity collision metrics."""
    hypot = math.hypot
    floor = math.floor
    mul_a = CHECKSUM_MUL_A
    mul_b = CHECKSUM_MUL_B
    mask = CHECKSUM_MASK
    eps_mul = 1.000000000002
    eps_add = 1e-24
    inf = float("inf")

    if not entities:
        return {
            "query_results": [(0, 0.0, -1)] * len(queries),
            "pair_count": 0,
            "pair_energy": 0.0,
            "pair_checksum": 0,
        }

    sorted_entities = sorted(entities)
    n = len(sorted_entities)

    radii = [0.0] * n
    first = sorted_entities[0]
    global_min_gid = first[5]
    global_max_gid = first[5]
    for i in range(n):
        e = sorted_entities[i]
        radii[i] = e[3]
        gid = e[5]
        if gid < global_min_gid:
            global_min_gid = gid
        elif gid > global_max_gid:
            global_max_gid = gid

    has_multi_gid = global_min_gid != global_max_gid
    use_gid_mask = (global_max_gid - global_min_gid) <= 255
    gid_base = global_min_gid

    # Step 2: adaptive 1-3 tier radius partitioning
    sorted_radii = sorted(radii)
    r_p50 = sorted_radii[n >> 1]
    r_max = sorted_radii[-1]

    tier_entity_lists: list[list[Entity]]
    if n < 64 or r_max == 0.0:
        tier_entity_lists = [sorted_entities]
    else:
        r_ref = r_p50 if r_p50 > 0.0 else sorted_radii[(n * 3) >> 2]
        if r_ref > 0.0 and r_max <= r_ref * 2.6:
            tier_entity_lists = [sorted_entities]
        else:
            cut0 = r_ref * 2.5 if r_ref > 0.0 else 0.0
            t0: list[Entity] = []
            rem: list[Entity] = []
            for e in sorted_entities:
                if e[3] <= cut0:
                    t0.append(e)
                else:
                    rem.append(e)
            if not rem:
                tier_entity_lists = [t0] if t0 else [sorted_entities]
            elif len(rem) < 24:
                tier_entity_lists = [t0, rem] if t0 else [rem]
            else:
                rem_r = sorted(e[3] for e in rem)
                rem_p75 = rem_r[(len(rem_r) * 3) >> 2]
                rem_max = rem_r[-1]
                if rem_p75 > 0.0 and rem_max <= rem_p75 * 2.6:
                    tier_entity_lists = [lst for lst in (t0, rem) if lst]
                else:
                    cut1 = rem_p75 * 2.5
                    t1: list[Entity] = []
                    t2: list[Entity] = []
                    for e in rem:
                        if e[3] <= cut1:
                            t1.append(e)
                        else:
                            t2.append(e)
                    tier_entity_lists = [lst for lst in (t0, t1, t2) if lst]

    tiers = [_build_tier(lst, use_gid_mask, gid_base) for lst in tier_entity_lists]

    # ------------------------------------------------------------------
    # Step 4: queries
    # ------------------------------------------------------------------
    query_results: list[QueryResult] = []
    for qx, qy, qr, min_gid, max_gid in queries:
        if min_gid > max_gid or max_gid < global_min_gid or min_gid > global_max_gid:
            query_results.append((0, 0.0, -1))
            continue

        if use_gid_mask:
            lo = (min_gid if min_gid > global_min_gid else global_min_gid) - gid_base
            hi = (max_gid if max_gid < global_max_gid else global_max_gid) - gid_base
            q_mask = ((1 << (hi - lo + 1)) - 1) << lo
        else:
            q_mask = 0

        count = 0
        mass_sum = 0.0
        best_score = inf
        best_eid = -1

        abs_q = abs(qx) + abs(qy)

        for tier in tiers:
            if use_gid_mask:
                if (tier["t_gid_mask"] & q_mask) == 0:
                    continue
            else:
                if tier["t_max_gid"] < min_gid or tier["t_min_gid"] > max_gid:
                    continue

            reach = qr + tier["max_r"]
            reach_pad = reach + (reach * 1e-12 + abs_q * 1e-14 + 1e-12)
            if (qx + reach_pad < tier["min_x"] or qx - reach_pad > tier["max_x"]
                    or qy + reach_pad < tier["min_y"] or qy - reach_pad > tier["max_y"]):
                continue

            inv_h = tier["inv_h"]
            use_flat = tier["use_flat"]
            if use_flat:
                cx0 = floor((qx - reach_pad) * inv_h) - tier["min_cx"]
                cx1 = floor((qx + reach_pad) * inv_h) - tier["min_cx"]
                cy0 = floor((qy - reach_pad) * inv_h) - tier["min_cy"]
                cy1 = floor((qy + reach_pad) * inv_h) - tier["min_cy"]
                if cx0 < 0:
                    cx0 = 0
                if cx1 >= tier["W"]:
                    cx1 = tier["W"] - 1
                if cy0 < 0:
                    cy0 = 0
                if cy1 >= tier["H_cells"]:
                    cy1 = tier["H_cells"] - 1
            else:
                cx0 = floor((qx - reach_pad) * inv_h)
                cx1 = floor((qx + reach_pad) * inv_h)
                cy0 = floor((qy - reach_pad) * inv_h)
                cy1 = floor((qy + reach_pad) * inv_h)
                if cx0 < tier["min_cx"]:
                    cx0 = tier["min_cx"]
                if cx1 > tier["max_cx"]:
                    cx1 = tier["max_cx"]
                if cy0 < tier["min_cy"]:
                    cy0 = tier["min_cy"]
                if cy1 > tier["max_cy"]:
                    cy1 = tier["max_cy"]

            if cx0 > cx1 or cy0 > cy1:
                continue

            num_fine_cells = (cx1 - cx0 + 1) * (cy1 - cy0 + 1)
            all_tier_gid = use_gid_mask and (tier["t_gid_mask"] & q_mask) == tier["t_gid_mask"]
            if not use_gid_mask:
                all_tier_gid = min_gid <= tier["t_min_gid"] and tier["t_max_gid"] <= max_gid

            if num_fine_cells <= 64:
                if use_flat:
                    fine_grid = tier["fine_grid"]
                    stride = tier["stride"]
                    if all_tier_gid:
                        for cy in range(cy0, cy1 + 1):
                            row_base = (cy + 1) * stride
                            for cell in fine_grid[row_base + cx0 : row_base + cx1 + 1]:
                                if cell is not None:
                                    for eid, x, y, r, mass, gid in cell:
                                        dx = x - qx
                                        dy = y - qy
                                        s = r + qr
                                        if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                            dist = hypot(dx, dy)
                                            if dist <= s:
                                                count += 1
                                                mass_sum += mass
                                                score = dist - r
                                                if score <= best_score:
                                                    if score < best_score or eid < best_eid:
                                                        best_score = score
                                                        best_eid = eid
                    else:
                        for cy in range(cy0, cy1 + 1):
                            row_base = (cy + 1) * stride
                            for cell in fine_grid[row_base + cx0 : row_base + cx1 + 1]:
                                if cell is not None:
                                    for eid, x, y, r, mass, gid in cell:
                                        if min_gid <= gid <= max_gid:
                                            dx = x - qx
                                            dy = y - qy
                                            s = r + qr
                                            if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                                dist = hypot(dx, dy)
                                                if dist <= s:
                                                    count += 1
                                                    mass_sum += mass
                                                    score = dist - r
                                                    if score <= best_score:
                                                        if score < best_score or eid < best_eid:
                                                            best_score = score
                                                            best_eid = eid
                else:
                    fine_dict = tier["fine_dict"]
                    for cx in range(cx0, cx1 + 1):
                        for cy in range(cy0, cy1 + 1):
                            cell = fine_dict.get((cx, cy))
                            if cell is not None:
                                for eid, x, y, r, mass, gid in cell:
                                    if min_gid <= gid <= max_gid:
                                        dx = x - qx
                                        dy = y - qy
                                        s = r + qr
                                        if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                            dist = hypot(dx, dy)
                                            if dist <= s:
                                                count += 1
                                                mass_sum += mass
                                                score = dist - r
                                                if score <= best_score:
                                                    if score < best_score or eid < best_eid:
                                                        best_score = score
                                                        best_eid = eid
                continue

            # Path 2: coarse block accelerated query
            bx0 = cx0 >> 3
            bx1 = cx1 >> 3
            by0 = cy0 >> 3
            by1 = cy1 >> 3
            non_empty_blocks = tier["non_empty_blocks"]
            BW = tier.get("BW", 0)

            def _process_blk(blk):  # closes over count/mass_sum/best_score/best_eid
                nonlocal count, mass_sum, best_score, best_eid
                b_idx, bx, by, b_ents, b_xmin, b_ymin, b_xmax, b_ymax, b_min_r, b_max_r, b_count, b_mass_sum, b_min_gid, b_max_gid, b_gid_mask = blk
                if use_gid_mask:
                    if (b_gid_mask & q_mask) == 0:
                        return
                    all_blk_gid = (b_gid_mask & q_mask) == b_gid_mask
                else:
                    if b_max_gid < min_gid or b_min_gid > max_gid:
                        return
                    all_blk_gid = min_gid <= b_min_gid and b_max_gid <= max_gid

                dx_min = b_xmin - qx if qx < b_xmin else (qx - b_xmax if qx > b_xmax else 0.0)
                dy_min = b_ymin - qy if qy < b_ymin else (qy - b_ymax if qy > b_ymax else 0.0)
                dist_min_sq = dx_min * dx_min + dy_min * dy_min
                r_hi = qr + b_max_r
                if dist_min_sq > r_hi * r_hi:
                    return
                dist_min = hypot(dx_min, dy_min)
                if dist_min - b_max_r > reach_pad:
                    return

                dx_max = qx - b_xmin if qx - b_xmin >= b_xmax - qx else b_xmax - qx
                dy_max = qy - b_ymin if qy - b_ymin >= b_ymax - qy else b_ymax - qy
                r_lo = qr + b_min_r
                fully_contained = (
                    r_lo > 1e-100
                    and (dx_max * dx_max + dy_max * dy_max) < (r_lo * r_lo) * 0.999999999998
                )
                if fully_contained and all_blk_gid and best_score < inf and (
                    dist_min * 0.999999999999 - b_max_r - 1e-12 > best_score
                ):
                    count += b_count
                    mass_sum += b_mass_sum
                    return

                if b_count <= 40 or not use_flat:
                    if all_blk_gid:
                        for eid, x, y, r, mass, gid in b_ents:
                            dx = x - qx
                            dy = y - qy
                            s = r + qr
                            if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                dist = hypot(dx, dy)
                                if dist <= s:
                                    count += 1
                                    mass_sum += mass
                                    score = dist - r
                                    if score <= best_score:
                                        if score < best_score or eid < best_eid:
                                            best_score = score
                                            best_eid = eid
                    else:
                        for eid, x, y, r, mass, gid in b_ents:
                            if min_gid <= gid <= max_gid:
                                dx = x - qx
                                dy = y - qy
                                s = r + qr
                                if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                    dist = hypot(dx, dy)
                                    if dist <= s:
                                        count += 1
                                        mass_sum += mass
                                        score = dist - r
                                        if score <= best_score:
                                            if score < best_score or eid < best_eid:
                                                best_score = score
                                                best_eid = eid
                else:
                    sub_cx0 = cx0 if cx0 > (bx << 3) else (bx << 3)
                    sub_cx1 = cx1 if cx1 < (bx << 3) + 7 else (bx << 3) + 7
                    sub_cy0 = cy0 if cy0 > (by << 3) else (by << 3)
                    sub_cy1 = cy1 if cy1 < (by << 3) + 7 else (by << 3) + 7
                    fine_grid = tier["fine_grid"]
                    stride = tier["stride"]
                    if all_blk_gid:
                        for cy in range(sub_cy0, sub_cy1 + 1):
                            row_base = (cy + 1) * stride
                            for cell in fine_grid[row_base + sub_cx0 : row_base + sub_cx1 + 1]:
                                if cell is not None:
                                    for eid, x, y, r, mass, gid in cell:
                                        dx = x - qx
                                        dy = y - qy
                                        s = r + qr
                                        if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                            dist = hypot(dx, dy)
                                            if dist <= s:
                                                count += 1
                                                mass_sum += mass
                                                score = dist - r
                                                if score <= best_score:
                                                    if score < best_score or eid < best_eid:
                                                        best_score = score
                                                        best_eid = eid
                    else:
                        for cy in range(sub_cy0, sub_cy1 + 1):
                            row_base = (cy + 1) * stride
                            for cell in fine_grid[row_base + sub_cx0 : row_base + sub_cx1 + 1]:
                                if cell is not None:
                                    for eid, x, y, r, mass, gid in cell:
                                        if min_gid <= gid <= max_gid:
                                            dx = x - qx
                                            dy = y - qy
                                            s = r + qr
                                            if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                                dist = hypot(dx, dy)
                                                if dist <= s:
                                                    count += 1
                                                    mass_sum += mass
                                                    score = dist - r
                                                    if score <= best_score:
                                                        if score < best_score or eid < best_eid:
                                                            best_score = score
                                                            best_eid = eid
                return
            if use_flat:
                coarse_grid = tier["coarse_grid"]
                q_cx = floor(qx * inv_h) - tier["min_cx"]
                q_cy = floor(qy * inv_h) - tier["min_cy"]
                q_bx = q_cx >> 3
                q_by = q_cy >> 3
                skip_key = -1
                if bx0 <= q_bx <= bx1 and by0 <= q_by <= by1:
                    center_blk = coarse_grid[q_by * BW + q_bx]
                    if center_blk is not None:
                        skip_key = center_blk[0]
                        _process_blk(center_blk)
                if (bx1 - bx0 + 1) * (by1 - by0 + 1) <= len(non_empty_blocks) * 2:
                    for by in range(by0, by1 + 1):
                        row = by * BW
                        for blk in coarse_grid[row + bx0 : row + bx1 + 1]:
                            if blk is None or blk[0] == skip_key:
                                continue
                            _process_blk(blk)
                else:
                    for blk in non_empty_blocks:
                        if blk[0] == skip_key:
                            continue
                        bx = blk[1]
                        by = blk[2]
                        if bx < bx0 or bx > bx1 or by < by0 or by > by1:
                            continue
                        _process_blk(blk)
            else:
                for blk in non_empty_blocks:
                    bx = blk[1]
                    by = blk[2]
                    if bx < bx0 or bx > bx1 or by < by0 or by > by1:
                        continue
                    _process_blk(blk)

        query_results.append((count, round(mass_sum, 6), best_eid))

    # ------------------------------------------------------------------
    # Step 5: pair join
    # ------------------------------------------------------------------
    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0

    if has_multi_gid and n >= 2:
        # 5.1 intra-tier
        for tier in tiers:
            ent_list = tier["ent_list"]
            m = len(ent_list)
            if m < 2 or tier["t_min_gid"] == tier["t_max_gid"]:
                continue
            if m <= 36:
                for i in range(m):
                    eid_i, xi, yi, ri, mi, gi = ent_list[i]
                    for j in range(i + 1, m):
                        eid_j, xj, yj, rj, mj, gj = ent_list[j]
                        if gi != gj:
                            dx = xi - xj
                            dy = yi - yj
                            s = ri + rj
                            if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                dist = hypot(dx, dy)
                                if dist <= s:
                                    pair_count += 1
                                    pair_energy += (mi * mj) / (1.0 + dist)
                                    if eid_i < eid_j:
                                        a, b = eid_i, eid_j
                                    else:
                                        a, b = eid_j, eid_i
                                    pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask
                continue

            use_flat = tier["use_flat"]
            if use_flat:
                fine_grid = tier["fine_grid"]
                stride = tier["stride"]
                off0 = 1 - stride
                off1 = 1
                off2 = 1 + stride
                off3 = stride
                for f_idx in tier["non_empty_f_indices"]:
                    cell = fine_grid[f_idx]
                    c_len = len(cell)
                    gid_only = -1
                    if c_len >= 24:
                        by_gid: dict[int, list[Entity]] = {}
                        for e in cell:
                            gl = by_gid.get(e[5])
                            if gl is None:
                                by_gid[e[5]] = [e]
                            else:
                                gl.append(e)
                        if len(by_gid) > 1:
                            groups = list(by_gid.values())
                            ng = len(groups)
                            for u in range(ng):
                                gu = groups[u]
                                for v in range(u + 1, ng):
                                    gv = groups[v]
                                    for eid_i, xi, yi, ri, mi, gi in gu:
                                        for eid_j, xj, yj, rj, mj, gj in gv:
                                            dx = xi - xj
                                            dy = yi - yj
                                            s = ri + rj
                                            if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                                dist = hypot(dx, dy)
                                                if dist <= s:
                                                    pair_count += 1
                                                    pair_energy += (mi * mj) / (1.0 + dist)
                                                    if eid_i < eid_j:
                                                        a, b = eid_i, eid_j
                                                    else:
                                                        a, b = eid_j, eid_i
                                                    pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask
                        if len(by_gid) == 1:
                            gid_only = next(iter(by_gid))
                    elif c_len > 1:
                        for i in range(c_len - 1):
                            eid_i, xi, yi, ri, mi, gi = cell[i]
                            for j in range(i + 1, c_len):
                                eid_j, xj, yj, rj, mj, gj = cell[j]
                                if gi != gj:
                                    dx = xi - xj
                                    dy = yi - yj
                                    s = ri + rj
                                    if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                        dist = hypot(dx, dy)
                                        if dist <= s:
                                            pair_count += 1
                                            pair_energy += (mi * mj) / (1.0 + dist)
                                            pair_checksum ^= ((eid_i * mul_a) ^ (eid_j * mul_b)) & mask

                    for nb_idx in (f_idx + off0, f_idx + off1, f_idx + off2, f_idx + off3):
                        nb = fine_grid[nb_idx]
                        if nb is None:
                            continue
                        if gid_only != -1 and c_len >= 24 and len(nb) >= 24:
                            for eid_i, xi, yi, ri, mi, gi in cell:
                                for eid_j, xj, yj, rj, mj, gj in nb:
                                    if gj != gi:
                                        dx = xi - xj
                                        dy = yi - yj
                                        s = ri + rj
                                        if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                            dist = hypot(dx, dy)
                                            if dist <= s:
                                                pair_count += 1
                                                pair_energy += (mi * mj) / (1.0 + dist)
                                                if eid_i < eid_j:
                                                    a, b = eid_i, eid_j
                                                else:
                                                    a, b = eid_j, eid_i
                                                pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask
                        else:
                            for eid_i, xi, yi, ri, mi, gi in cell:
                                for eid_j, xj, yj, rj, mj, gj in nb:
                                    if gi != gj:
                                        dx = xi - xj
                                        dy = yi - yj
                                        s = ri + rj
                                        if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                            dist = hypot(dx, dy)
                                            if dist <= s:
                                                pair_count += 1
                                                pair_energy += (mi * mj) / (1.0 + dist)
                                                if eid_i < eid_j:
                                                    a, b = eid_i, eid_j
                                                else:
                                                    a, b = eid_j, eid_i
                                                pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask
            else:
                fine_dict = tier["fine_dict"]
                for (cx, cy), cell in fine_dict.items():
                    c_len = len(cell)
                    if c_len > 1:
                        for i in range(c_len - 1):
                            eid_i, xi, yi, ri, mi, gi = cell[i]
                            for j in range(i + 1, c_len):
                                eid_j, xj, yj, rj, mj, gj = cell[j]
                                if gi != gj:
                                    dx = xi - xj
                                    dy = yi - yj
                                    s = ri + rj
                                    if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                        dist = hypot(dx, dy)
                                        if dist <= s:
                                            pair_count += 1
                                            pair_energy += (mi * mj) / (1.0 + dist)
                                            if eid_i < eid_j:
                                                a, b = eid_i, eid_j
                                            else:
                                                a, b = eid_j, eid_i
                                            pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask
                    for nkey in ((cx + 1, cy - 1), (cx + 1, cy), (cx + 1, cy + 1), (cx, cy + 1)):
                        nb = fine_dict.get(nkey)
                        if nb is None:
                            continue
                        for eid_i, xi, yi, ri, mi, gi in cell:
                            for eid_j, xj, yj, rj, mj, gj in nb:
                                if gi != gj:
                                    dx = xi - xj
                                    dy = yi - yj
                                    s = ri + rj
                                    if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                        dist = hypot(dx, dy)
                                        if dist <= s:
                                            pair_count += 1
                                            pair_energy += (mi * mj) / (1.0 + dist)
                                            if eid_i < eid_j:
                                                a, b = eid_i, eid_j
                                            else:
                                                a, b = eid_j, eid_i
                                            pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask

        # 5.2 inter-tier
        nt = len(tiers)
        for ia in range(nt):
            t_small = tiers[ia]
            for ib in range(ia + 1, nt):
                t_large = tiers[ib]
                s_min_gid = t_small["t_min_gid"]
                s_max_gid = t_small["t_max_gid"]
                s_inv_h = t_small["inv_h"]
                s_mcx = t_small["min_cx"]
                s_mcy = t_small["min_cy"]
                s_W = t_small["W"]
                s_Hc = t_small["H_cells"]
                s_useflat = t_small["use_flat"]
                s_nonempty = t_small["non_empty_blocks"]
                s_max_r = t_small["max_r"]
                s_minx = t_small["min_x"]
                s_maxx = t_small["max_x"]
                s_miny = t_small["min_y"]
                s_maxy = t_small["max_y"]

                for eid1, x1, y1, r1, m1, g1 in t_large["ent_list"]:
                    if s_min_gid == s_max_gid == g1:
                        continue
                    reach = r1 + s_max_r
                    abs_e = abs(x1) + abs(y1)
                    reach_pad = reach + (reach * 1e-12 + abs_e * 1e-14 + 1e-12)
                    if (x1 + reach_pad < s_minx or x1 - reach_pad > s_maxx
                            or y1 + reach_pad < s_miny or y1 - reach_pad > s_maxy):
                        continue

                    if s_useflat:
                        cx0 = floor((x1 - reach_pad) * s_inv_h) - s_mcx
                        cx1 = floor((x1 + reach_pad) * s_inv_h) - s_mcx
                        cy0 = floor((y1 - reach_pad) * s_inv_h) - s_mcy
                        cy1 = floor((y1 + reach_pad) * s_inv_h) - s_mcy
                        if cx0 < 0:
                            cx0 = 0
                        if cx1 >= s_W:
                            cx1 = s_W - 1
                        if cy0 < 0:
                            cy0 = 0
                        if cy1 >= s_Hc:
                            cy1 = s_Hc - 1
                    else:
                        cx0 = floor((x1 - reach_pad) * s_inv_h)
                        cx1 = floor((x1 + reach_pad) * s_inv_h)
                        cy0 = floor((y1 - reach_pad) * s_inv_h)
                        cy1 = floor((y1 + reach_pad) * s_inv_h)
                        if cx0 < t_small["min_cx"]:
                            cx0 = t_small["min_cx"]
                        if cx1 > t_small["max_cx"]:
                            cx1 = t_small["max_cx"]
                        if cy0 < t_small["min_cy"]:
                            cy0 = t_small["min_cy"]
                        if cy1 > t_small["max_cy"]:
                            cy1 = t_small["max_cy"]
                    if cx0 > cx1 or cy0 > cy1:
                        continue

                    num_fine = (cx1 - cx0 + 1) * (cy1 - cy0 + 1)
                    if num_fine <= 64:
                        if s_useflat:
                            fine_grid = t_small["fine_grid"]
                            stride = t_small["stride"]
                            for cy in range(cy0, cy1 + 1):
                                row_base = (cy + 1) * stride
                                for cell in fine_grid[row_base + cx0 : row_base + cx1 + 1]:
                                    if cell is not None:
                                        for eid0, x0, y0, r0, m0, g0 in cell:
                                            if g0 != g1:
                                                dx = x1 - x0
                                                dy = y1 - y0
                                                s = r1 + r0
                                                if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                                    dist = hypot(dx, dy)
                                                    if dist <= s:
                                                        pair_count += 1
                                                        pair_energy += (m1 * m0) / (1.0 + dist)
                                                        if eid1 < eid0:
                                                            a, b = eid1, eid0
                                                        else:
                                                            a, b = eid0, eid1
                                                        pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask
                        else:
                            fine_dict = t_small["fine_dict"]
                            for cx in range(cx0, cx1 + 1):
                                for cy in range(cy0, cy1 + 1):
                                    cell = fine_dict.get((cx, cy))
                                    if cell is not None:
                                        for eid0, x0, y0, r0, m0, g0 in cell:
                                            if g0 != g1:
                                                dx = x1 - x0
                                                dy = y1 - y0
                                                s = r1 + r0
                                                if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                                    dist = hypot(dx, dy)
                                                    if dist <= s:
                                                        pair_count += 1
                                                        pair_energy += (m1 * m0) / (1.0 + dist)
                                                        if eid1 < eid0:
                                                            a, b = eid1, eid0
                                                        else:
                                                            a, b = eid0, eid1
                                                        pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask
                        continue

                    bx0 = cx0 >> 3
                    bx1 = cx1 >> 3
                    by0 = cy0 >> 3
                    by1 = cy1 >> 3

                    if s_useflat:
                        coarse_grid = t_small["coarse_grid"]
                        s_BW = t_small["BW"]
                        if (bx1 - bx0 + 1) * (by1 - by0 + 1) <= len(s_nonempty) * 2:
                            cand_blocks = []
                            for by in range(by0, by1 + 1):
                                row = by * s_BW
                                for blk in coarse_grid[row + bx0 : row + bx1 + 1]:
                                    if blk is not None:
                                        cand_blocks.append(blk)
                        else:
                            cand_blocks = [
                                blk for blk in s_nonempty
                                if bx0 <= blk[1] <= bx1 and by0 <= blk[2] <= by1
                            ]
                    else:
                        cand_blocks = [
                            blk for blk in s_nonempty
                            if bx0 <= blk[1] <= bx1 and by0 <= blk[2] <= by1
                        ]

                    for blk in cand_blocks:
                        b_idx, bx, by, b_ents, b_xmin, b_ymin, b_xmax, b_ymax, b_min_r, b_max_r, b_count, b_mass_sum, b_min_gid, b_max_gid, b_gid_mask = blk
                        if b_min_gid == b_max_gid == g1:
                            continue
                        dx_min = b_xmin - x1 if x1 < b_xmin else (x1 - b_xmax if x1 > b_xmax else 0.0)
                        dy_min = b_ymin - y1 if y1 < b_ymin else (y1 - b_ymax if y1 > b_ymax else 0.0)
                        r_hi = r1 + b_max_r
                        if dx_min * dx_min + dy_min * dy_min > r_hi * r_hi * eps_mul + eps_add:
                            continue
                        if b_count <= 40 or not s_useflat:
                            for eid0, x0, y0, r0, m0, g0 in b_ents:
                                if g0 != g1:
                                    dx = x1 - x0
                                    dy = y1 - y0
                                    s = r1 + r0
                                    if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                        dist = hypot(dx, dy)
                                        if dist <= s:
                                            pair_count += 1
                                            pair_energy += (m1 * m0) / (1.0 + dist)
                                            if eid1 < eid0:
                                                a, b = eid1, eid0
                                            else:
                                                a, b = eid0, eid1
                                            pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask
                        else:
                            sub_cx0 = cx0 if cx0 > (bx << 3) else (bx << 3)
                            sub_cx1 = cx1 if cx1 < (bx << 3) + 7 else (bx << 3) + 7
                            sub_cy0 = cy0 if cy0 > (by << 3) else (by << 3)
                            sub_cy1 = cy1 if cy1 < (by << 3) + 7 else (by << 3) + 7
                            fine_grid = t_small["fine_grid"]
                            stride = t_small["stride"]
                            for cy in range(sub_cy0, sub_cy1 + 1):
                                row_base = (cy + 1) * stride
                                for cell in fine_grid[row_base + sub_cx0 : row_base + sub_cx1 + 1]:
                                    if cell is not None:
                                        for eid0, x0, y0, r0, m0, g0 in cell:
                                            if g0 != g1:
                                                dx = x1 - x0
                                                dy = y1 - y0
                                                s = r1 + r0
                                                if dx * dx + dy * dy <= s * s * eps_mul + eps_add:
                                                    dist = hypot(dx, dy)
                                                    if dist <= s:
                                                        pair_count += 1
                                                        pair_energy += (m1 * m0) / (1.0 + dist)
                                                        if eid1 < eid0:
                                                            a, b = eid1, eid0
                                                        else:
                                                            a, b = eid0, eid1
                                                        pair_checksum ^= ((a * mul_a) ^ (b * mul_b)) & mask

    return {
        "query_results": query_results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum,
    }
