"""Optimized implementation for o2_py_log_analytics."""
from bisect import bisect_left, bisect_right
from itertools import accumulate
from operator import itemgetter

_B = 64
_BS = 6  # bit shift for _B (64 == 1 << 6)
_EMPTY = (0, 0, 0, 0, 0)


def _build_index(recs):
    """recs: list of (ts, svc_id, reg_id, uid, lat, err, sz) sorted by ts."""
    ts = list(map(itemgetter(0), recs))
    lat = list(map(itemgetter(4), recs))
    err_ps = list(accumulate(map(itemgetter(5), recs), initial=0))
    sz_ps = list(accumulate(map(itemgetter(6), recs), initial=0))
    lat_ps = list(accumulate(lat, initial=0))
    n = len(ts)
    blocks = None
    supers = None
    if n > 2 * _B:
        blocks = [max(lat[i:i + _B]) for i in range(0, n, _B)]
        supers = [max(blocks[i:i + _B]) for i in range(0, len(blocks), _B)]
    return (ts, err_ps, sz_ps, lat_ps, lat, blocks, supers)


def _range_max(lat, blocks, supers, lo, hi):
    """Max of lat[lo:hi]; caller guarantees hi > lo."""
    if blocks is None:
        return max(lat[lo:hi])
    b0 = lo >> _BS
    b1 = (hi - 1) >> _BS
    if b0 == b1:
        return max(lat[lo:hi])
    # partial head / tail blocks
    m = max(lat[lo:(b0 + 1) << _BS])
    m2 = max(lat[b1 << _BS:hi])
    if m2 > m:
        m = m2
    # full blocks [fb0, fb1)
    fb0 = b0 + 1
    fb1 = b1
    if fb1 > fb0:
        sb0 = fb0 >> _BS
        sb1 = (fb1 - 1) >> _BS
        if sb0 == sb1:
            m2 = max(blocks[fb0:fb1])
        else:
            m2 = max(blocks[fb0:(sb0 + 1) << _BS])
            m3 = max(blocks[sb1 << _BS:fb1])
            if m3 > m2:
                m2 = m3
            sb0 += 1
            sb1 -= 1
            if sb1 >= sb0:
                m3 = max(supers[sb0:sb1 + 1])
                if m3 > m2:
                    m2 = m3
        if m2 > m:
            m = m2
    return m


def _query(idx, t_start, t_end):
    ts, err_ps, sz_ps, lat_ps, lat, blocks, supers = idx
    lo = bisect_left(ts, t_start)
    hi = bisect_right(ts, t_end)
    if hi <= lo:
        return _EMPTY
    return (
        hi - lo,
        err_ps[hi] - err_ps[lo],
        sz_ps[hi] - sz_ps[lo],
        lat_ps[hi] - lat_ps[lo],
        _range_max(lat, blocks, supers, lo, hi),
    )


def analyze_log_stream(raw_log, range_queries, burst_threshold, burst_window_ms):
    # ---------------- 1. Parse ----------------
    text = raw_log.decode("utf-8")
    svc_ids = {}
    reg_ids = {}
    recs = []
    append = recs.append
    svc_setdefault = svc_ids.setdefault
    reg_setdefault = reg_ids.setdefault
    for line in text.splitlines():
        s = line.strip()
        if not s or s[0] == "#":
            continue
        p = s.split("|")
        if (
            len(p) != 7
            or p[0][:3] != "ts="
            or p[1][:4] != "svc="
            or p[2][:4] != "reg="
            or p[3][:4] != "uid="
            or p[4][:4] != "lat="
            or p[5][:3] != "st="
            or p[6][:3] != "sz="
        ):
            raise ValueError(f"Malformed log line: {s!r}")
        ts_s = p[0][3:]
        uid_s = p[3][4:]
        lat_s = p[4][4:]
        st_s = p[5][3:]
        sz_s = p[6][3:]
        if not (
            ts_s.isdecimal()
            and uid_s.isdecimal()
            and lat_s.isdecimal()
            and st_s.isdecimal()
            and sz_s.isdecimal()
        ):
            raise ValueError(f"Malformed log line: {s!r}")
        svc = p[1][4:]
        reg = p[2][4:]
        if not svc or not reg:
            raise ValueError(f"Malformed log line: {s!r}")
        append(
            (
                int(ts_s),
                svc_setdefault(svc, len(svc_ids)),
                reg_setdefault(reg, len(reg_ids)),
                int(uid_s),
                int(lat_s),
                1 if int(st_s) >= 500 else 0,
                int(sz_s),
            )
        )

    # ---------------- 2. Global time order ----------------
    recs.sort(key=itemgetter(0))

    # ---------------- 3. Which indexes are actually needed ----------------
    need_all = False
    svc_names = set()
    reg_names = set()
    pair_names = set()
    for _qs, _qe, q_svc, q_reg in range_queries:
        if q_svc == "":
            if q_reg == "":
                need_all = True
            else:
                reg_names.add(q_reg)
        elif q_reg == "":
            svc_names.add(q_svc)
        else:
            pair_names.add((q_svc, q_reg))

    svc_ids_get = svc_ids.get
    reg_ids_get = reg_ids.get
    pair_groups = {
        (svc_ids_get(a), reg_ids_get(b)): []
        for a, b in pair_names
        if a in svc_ids and b in reg_ids
    }
    svc_groups = {svc_ids[a]: [] for a in svc_names if a in svc_ids}
    reg_groups = {reg_ids[a]: [] for a in reg_names if a in reg_ids}

    # ---------------- 4. Group records (predicate pushdown) ----------------
    do_pair = bool(pair_groups)
    do_svc = bool(svc_groups)
    do_reg = bool(reg_groups)
    if do_pair or do_svc or do_reg:
        pg_get = pair_groups.get
        sg_get = svc_groups.get
        rg_get = reg_groups.get
        for r in recs:
            if do_pair:
                g = pg_get((r[1], r[2]))
                if g is not None:
                    g.append(r)
            if do_svc:
                g = sg_get(r[1])
                if g is not None:
                    g.append(r)
            if do_reg:
                g = rg_get(r[2])
                if g is not None:
                    g.append(r)

    pair_index = {k: _build_index(g) for k, g in pair_groups.items()}
    svc_index = {k: _build_index(g) for k, g in svc_groups.items()}
    reg_index = {k: _build_index(g) for k, g in reg_groups.items()}
    all_index = _build_index(recs) if need_all else None

    # ---------------- 5. Queries ----------------
    results = []
    res_append = results.append
    pair_index_get = pair_index.get
    svc_index_get = svc_index.get
    reg_index_get = reg_index.get
    for t_start, t_end, q_svc, q_reg in range_queries:
        if q_svc == "":
            if q_reg == "":
                idx = all_index
            else:
                idx = reg_index_get(reg_ids_get(q_reg))
        elif q_reg == "":
            idx = svc_index_get(svc_ids_get(q_svc))
        else:
            idx = pair_index_get((svc_ids_get(q_svc), reg_ids_get(q_reg)))
        if idx is None:
            res_append(_EMPTY)
        else:
            res_append(_query(idx, t_start, t_end))

    # ---------------- 6. Burst detection ----------------
    by_uid = {}
    uid_get = by_uid.get
    for r in recs:
        if r[5]:
            u = r[3]
            l = uid_get(u)
            if l is None:
                by_uid[u] = [r[0]]
            else:
                l.append(r[0])

    burst_users = []
    W = burst_window_ms
    for u in sorted(by_uid):
        ts_list = by_uid[u]
        n = len(ts_list)
        if n < burst_threshold:
            continue
        best = 0
        prev = -1
        for i in range(n):
            t = ts_list[i]
            if t == prev:
                continue  # duplicate start ts cannot beat the first occurrence
            prev = t
            c = bisect_right(ts_list, t + W) - i
            if c > best:
                best = c
        if best >= burst_threshold:
            burst_users.append((u, best))

    return {
        "query_results": results,
        "burst_users": burst_users,
        "valid_lines": len(recs),
    }
