"""Elite pure-Python 3.12 stdlib-only solution for o2_py_log_analytics.

Key algorithmic & CPython-level optimizations:
1. Fast memchr-based comment stripping directly on bytes (zero full-text decode).
2. Adaptive predicate pushdown / late materialization for selective (svc, reg)
   workloads: scans literal byte needles via C bytes.find and extracts error
   events via C bytes.split(b"|st="), avoiding int() conversion and sorting on
   non-matching lines.
3. Bulk C-level tokenization via bytes.translate + split + strided slices +
   map(int, ...) + unique-status error lookup table for dense mixed workloads.
4. Single Timsort + C operator.itemgetter columnar permutation, producing
   pre-sorted (svc, reg) partitions in one pass.
5. O(log N) range queries using bisect + C itertools.accumulate prefix sums +
   lazy 64-element block-max RMQ.
6. O(E log E) / O(E) sliding-window burst detection with C Counter pre-filtering
   and branch-minimal non-shrinking max-window scan.
"""

from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
from itertools import accumulate, compress
from operator import itemgetter

_TRANS = bytes.maketrans(b"\r\n|=", b"    ")


def _strip_comments(raw_log: bytes) -> bytes:
    """Remove full-line '#' comments using C memchr (bytes.find) jumps."""
    if b"#" not in raw_log:
        return raw_log
    parts = []
    append = parts.append
    idx = 0
    find = raw_log.find
    rfind = raw_log.rfind
    while True:
        pos = find(b"#", idx)
        if pos == -1:
            append(raw_log[idx:])
            break
        ls = rfind(b"\n", idx, pos)
        ls = idx if ls == -1 else ls + 1
        prefix = raw_log[ls:pos]
        if not prefix or prefix.isspace():
            append(raw_log[idx:ls])
            le = find(b"\n", pos)
            if le == -1:
                break
            idx = le + 1
        else:
            append(raw_log[idx : pos + 1])
            idx = pos + 1
    return b"".join(parts)


def _build_bucket_idx(s_ts, s_err, s_sz, s_lat):
    """Build prefix sums with lazy 64-element block-max RMQ."""
    return [
        s_ts,
        [0, *accumulate(s_err)],
        [0, *accumulate(s_sz)],
        [0, *accumulate(s_lat)],
        s_lat,
        None,
    ]


def _query_one(idx, t_start: int, t_end: int) -> tuple[int, int, int, int, int]:
    """Answer one closed-interval range query in O(log N) + O(sqrt/64) C max."""
    s_ts, p_err, p_sz, p_lat, s_lat, bmax = idx
    lo = bisect_left(s_ts, t_start)
    hi = bisect_right(s_ts, t_end, lo)
    cnt = hi - lo
    if cnt == 0:
        return (0, 0, 0, 0, 0)
    err = p_err[hi] - p_err[lo]
    tot_sz = p_sz[hi] - p_sz[lo]
    tot_lat = p_lat[hi] - p_lat[lo]
    if cnt <= 128:
        mlat = max(s_lat[lo:hi])
    else:
        if bmax is None:
            n = len(s_lat)
            bmax = [max(s_lat[k : k + 64]) for k in range(0, n, 64)]
            idx[5] = bmax
        b_lo = (lo + 63) >> 6
        b_hi = hi >> 6
        if b_lo >= b_hi:
            mlat = max(s_lat[lo:hi])
        else:
            mlat = max(bmax[b_lo:b_hi])
            lo_end = b_lo << 6
            if lo < lo_end:
                m1 = max(s_lat[lo:lo_end])
                if m1 > mlat:
                    mlat = m1
            hi_start = b_hi << 6
            if hi_start < hi:
                m2 = max(s_lat[hi_start:hi])
                if m2 > mlat:
                    mlat = m2
    return (cnt, err, tot_sz, tot_lat, mlat)


def _compute_bursts_dict(
    err_by_uid: dict[int, list[int]],
    burst_threshold: int,
    burst_window_ms: int,
) -> list[tuple[int, int]]:
    """Compute sorted (uid, max_in_window) using non-shrinking sliding window."""
    if not err_by_uid:
        return []
    if burst_window_ms < 0:
        if burst_threshold <= 0:
            return sorted((u, 0) for u in err_by_uid)
        return []
    w = burst_window_ms
    bt = burst_threshold
    init_best = bt - 1 if bt > 0 else 0
    burst_users = []
    append = burst_users.append
    for uid, tl in err_by_uid.items():
        m = len(tl)
        if m < bt:
            continue
        tl.sort()
        best = init_best
        for r in range(best, m):
            if tl[r - best] >= tl[r] - w:
                best += 1
        if best >= bt:
            append((uid, best))
    burst_users.sort()
    return burst_users


def _compute_bursts_from_streams(
    uid_raw: list[bytes],
    ts_all: list[int],
    err_all: list[int],
    burst_threshold: int,
    burst_window_ms: int,
) -> list[tuple[int, int]]:
    """Extract error timestamps using C compress + Counter pre-filter."""
    if burst_window_ms < 0:
        if burst_threshold <= 0:
            err_uids = set(map(int, compress(uid_raw, err_all)))
            return sorted((u, 0) for u in err_uids)
        return []

    err_uids = list(map(int, compress(uid_raw, err_all)))
    if not err_uids:
        return []

    bt = burst_threshold
    if bt > 1:
        cnts = Counter(err_uids)
        hot = {u: [] for u, c in cnts.items() if c >= bt}
        if not hot:
            return []
        hot_app = {u: lst.append for u, lst in hot.items()}
        get_app = hot_app.get
        for u, t in zip(err_uids, compress(ts_all, err_all)):
            fn = get_app(u)
            if fn is not None:
                fn(t)
        return _compute_bursts_dict(hot, bt, burst_window_ms)

    err_by_uid: dict[int, list[int]] = defaultdict(list)
    for u, t in zip(err_uids, compress(ts_all, err_all)):
        err_by_uid[u].append(t)
    return _compute_bursts_dict(err_by_uid, bt, burst_window_ms)


def _selective_pushdown(
    clean: bytes,
    enc_queries: list[tuple[int, int, bytes, bytes]],
    need_pairs: set[tuple[bytes, bytes]],
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    """Predicate pushdown path when queries target only a few exact (svc, reg) pairs."""
    chunks = clean.split(b"|st=")
    n = len(chunks) - 1
    if n <= 0:
        return {
            "query_results": [(0, 0, 0, 0, 0)] * len(enc_queries),
            "burst_users": [],
            "valid_lines": 0,
        }

    # 1. Scan status codes & extract (uid, ts) ONLY for error events (st >= 500)
    err_by_uid: dict[int, list[int]] = defaultdict(list)
    for i in range(1, n + 1):
        c = chunks[i]
        if len(c) > 3 and c[3] == 124:
            if c[0] < 53:
                continue
        else:
            bar = c.find(b"|")
            if int(c[:bar]) < 500:
                continue
        prev = chunks[i - 1]
        ts_pos = prev.rfind(b"ts=")
        ts_end = prev.find(b"|", ts_pos + 3)
        uid_pos = prev.rfind(b"|uid=")
        uid_end = prev.find(b"|", uid_pos + 5)
        err_by_uid[int(prev[uid_pos + 5 : uid_end])].append(
            int(prev[ts_pos + 3 : ts_end])
        )
    del chunks

    burst_users = _compute_bursts_dict(err_by_uid, burst_threshold, burst_window_ms)

    # 2. Scan ONLY the queried (svc, reg) literal needles in C
    find = clean.find
    rfind = clean.rfind
    clen = len(clean)
    pair_idx = {}
    for bs, br in need_pairs:
        needle = b"|svc=" + bs + b"|reg=" + br + b"|"
        nlen = len(needle)
        pos = find(needle)
        if pos == -1:
            continue
        ts_l = []
        err_l = []
        sz_l = []
        lat_l = []
        t_app = ts_l.append
        e_app = err_l.append
        s_app = sz_l.append
        l_app = lat_l.append
        while pos != -1:
            ls = rfind(b"\n", 0 if pos < 40 else pos - 40, pos)
            ls = 0 if ls == -1 else ls + 1
            ts_pos = find(b"ts=", ls, pos)
            t_app(int(clean[ts_pos + 3 : pos]))
            p_lat = find(b"|lat=", pos + nlen)
            p_st = find(b"|st=", p_lat + 5)
            p_sz = find(b"|sz=", p_st + 4)
            le = find(b"\n", p_sz + 4)
            if le == -1:
                le = clen
            l_app(int(clean[p_lat + 5 : p_st]))
            st_b = clean[p_st + 4 : p_sz]
            if len(st_b) == 3:
                e_app(1 if st_b[0] >= 53 else 0)
            else:
                e_app(1 if int(st_b) >= 500 else 0)
            s_app(int(clean[p_sz + 4 : le]))
            pos = find(needle, le)
        m = len(ts_l)
        if m > 1:
            order = sorted(range(m), key=ts_l.__getitem__)
            g = itemgetter(*order)
            pair_idx[(bs, br)] = _build_bucket_idx(
                g(ts_l), g(err_l), g(sz_l), g(lat_l)
            )
        else:
            pair_idx[(bs, br)] = _build_bucket_idx(ts_l, err_l, sz_l, lat_l)

    query_results = [
        (0, 0, 0, 0, 0)
        if (t_s > t_e or (idx := pair_idx.get((bs, br))) is None)
        else _query_one(idx, t_s, t_e)
        for t_s, t_e, bs, br in enc_queries
    ]
    return {
        "query_results": query_results,
        "burst_users": burst_users,
        "valid_lines": n,
    }


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    """High-throughput pure-Python log stream analyzer."""
    clean = _strip_comments(raw_log)
    if not clean or clean.isspace():
        return {
            "query_results": [(0, 0, 0, 0, 0)] * len(range_queries),
            "burst_users": [],
            "valid_lines": 0,
        }

    enc_queries = []
    need_global = False
    need_svc: set[bytes] = set()
    need_reg: set[bytes] = set()
    need_pairs: set[tuple[bytes, bytes]] = set()
    for t_s, t_e, qs, qr in range_queries:
        bs = qs.encode("utf-8") if qs else b""
        br = qr.encode("utf-8") if qr else b""
        enc_queries.append((t_s, t_e, bs, br))
        if bs and br:
            need_pairs.add((bs, br))
        elif bs:
            need_svc.add(bs)
        elif br:
            need_reg.add(br)
        else:
            need_global = True

    # Selective predicate pushdown when queries only target <= 12 exact (svc, reg) pairs
    if (
        len(clean) > 200_000
        and not need_global
        and not need_svc
        and not need_reg
        and 0 < len(need_pairs) <= 12
    ):
        return _selective_pushdown(
            clean, enc_queries, need_pairs, burst_threshold, burst_window_ms
        )

    # Bulk C tokenization path
    toks = clean.translate(_TRANS).split()
    n = len(toks) // 14
    if n == 0:
        return {
            "query_results": [(0, 0, 0, 0, 0)] * len(range_queries),
            "burst_users": [],
            "valid_lines": 0,
        }

    ts_all = list(map(int, toks[1::14]))
    svc_all = toks[3::14]
    reg_all = toks[5::14]
    uid_raw = toks[7::14]
    lat_all = list(map(int, toks[9::14]))
    st_raw = toks[11::14]
    sz_all = list(map(int, toks[13::14]))
    del toks

    st_is_err = {b: (1 if int(b) >= 500 else 0) for b in set(st_raw)}
    err_all = list(map(st_is_err.__getitem__, st_raw))
    del st_raw

    burst_users = _compute_bursts_from_streams(
        uid_raw, ts_all, err_all, burst_threshold, burst_window_ms
    )
    del uid_raw

    if not range_queries:
        return {
            "query_results": [],
            "burst_users": burst_users,
            "valid_lines": n,
        }

    # Single Timsort + C itemgetter permutation
    if n > 1:
        order = sorted(range(n), key=ts_all.__getitem__)
        getter = itemgetter(*order)
        s_ts = getter(ts_all)
        s_err = getter(err_all)
        s_sz = getter(sz_all)
        s_lat = getter(lat_all)
        s_svc = getter(svc_all)
        s_reg = getter(reg_all)
        del order, getter, ts_all, err_all, sz_all, lat_all, svc_all, reg_all
    else:
        s_ts, s_err, s_sz, s_lat, s_svc, s_reg = (
            ts_all,
            err_all,
            sz_all,
            lat_all,
            svc_all,
            reg_all,
        )

    global_idx = (
        _build_bucket_idx(s_ts, s_err, s_sz, s_lat) if need_global else None
    )

    pair_idx = {}
    by_svc: dict[bytes, list] = {}
    by_reg: dict[bytes, list] = {}
    if need_pairs or need_svc or need_reg:
        u_svcs = set(s_svc)
        u_regs = set(s_reg)
        nested = {sv: {rg: [] for rg in u_regs} for sv in u_svcs}
        nested_app = {
            sv: {rg: lst.append for rg, lst in sub.items()}
            for sv, sub in nested.items()
        }
        for i, sv, rg in zip(range(n), s_svc, s_reg):
            nested_app[sv][rg](i)
        for sv, sub in nested.items():
            sv_needed = sv in need_svc
            svc_list = [] if sv_needed else None
            if sv_needed:
                by_svc[sv] = svc_list
            for rg, idxs in sub.items():
                if not idxs:
                    continue
                rg_needed = rg in need_reg
                p_needed = (sv, rg) in need_pairs
                if not (sv_needed or rg_needed or p_needed):
                    continue
                if len(idxs) > 1:
                    g = itemgetter(*idxs)
                    idx = _build_bucket_idx(
                        g(s_ts), g(s_err), g(s_sz), g(s_lat)
                    )
                else:
                    k = idxs[0]
                    idx = _build_bucket_idx(
                        (s_ts[k],), (s_err[k],), (s_sz[k],), (s_lat[k],)
                    )
                if p_needed:
                    pair_idx[(sv, rg)] = idx
                if sv_needed:
                    svc_list.append(idx)
                if rg_needed:
                    reg_list = by_reg.get(rg)
                    if reg_list is None:
                        by_reg[rg] = [idx]
                    else:
                        reg_list.append(idx)

    query_results = []
    q_append = query_results.append
    for t_s, t_e, bs, br in enc_queries:
        if t_s > t_e:
            q_append((0, 0, 0, 0, 0))
            continue
        if bs and br:
            idx = pair_idx.get((bs, br))
            q_append(
                _query_one(idx, t_s, t_e)
                if idx is not None
                else (0, 0, 0, 0, 0)
            )
        elif bs:
            idxs = by_svc.get(bs)
            if not idxs:
                q_append((0, 0, 0, 0, 0))
            else:
                tc = te = tsz = tlt = mlt = 0
                for idx in idxs:
                    c, e, sz, lt, ml = _query_one(idx, t_s, t_e)
                    if c:
                        tc += c
                        te += e
                        tsz += sz
                        tlt += lt
                        if ml > mlt:
                            mlt = ml
                q_append((tc, te, tsz, tlt, mlt))
        elif br:
            idxs = by_reg.get(br)
            if not idxs:
                q_append((0, 0, 0, 0, 0))
            else:
                tc = te = tsz = tlt = mlt = 0
                for idx in idxs:
                    c, e, sz, lt, ml = _query_one(idx, t_s, t_e)
                    if c:
                        tc += c
                        te += e
                        tsz += sz
                        tlt += lt
                        if ml > mlt:
                            mlt = ml
                q_append((tc, te, tsz, tlt, mlt))
        else:
            q_append(_query_one(global_idx, t_s, t_e))

    return {
        "query_results": query_results,
        "burst_users": burst_users,
        "valid_lines": n,
    }
