"""Optimized implementation for o2_py_log_analytics (pure stdlib)."""

import re
from bisect import bisect_left, bisect_right
from itertools import accumulate
from operator import itemgetter

_LINE_PAT = (
    rb"ts=(\d+)\|svc=([^|\r\n]+)\|reg=([^|\r\n]+)\|uid=(\d+)"
    rb"\|lat=(\d+)\|st=(\d+)\|sz=(\d+)"
)
_WS = rb"[ \t\r\f\v]*"
_VALID_RE = re.compile(rb"(?m)^" + _WS + _LINE_PAT + _WS + rb"$")
# Whitespace bytes (for the cheap byte-level blank/comment validation).
_WS_BYTES = b" \t\r\f\v"

_GET_TS = itemgetter(0)
_GET_LAT = itemgetter(4)
_GET_ERR = itemgetter(5)
_GET_SZ = itemgetter(6)

_ZERO = (0, 0, 0, 0, 0)

# 通用记录布局: (ts, sid, rid, uid_bytes, lat, err_bool, sz)


def _run_group(grp, qlist, results, k_ts, k_lat, k_err, k_sz):
    """对单个（已按 ts 有序的）组成员列表执行该组的全部区间查询。

    grp 为通用 7 元组记录列表，由 k_* 访问器取值。
    """
    n = len(grp)
    if n == 0:
        return
    qnon = []
    for t0, t1, qi in qlist:
        l = bisect_left(grp, t0, key=k_ts)
        r = bisect_right(grp, t1, key=k_ts)
        if l < r:
            qnon.append((l, r, qi))
    if not qnon:
        return

    total_span = 0
    for l, r, _ in qnon:
        total_span += r - l

    # ---- Direct 扫描路径：查询覆盖总量小时不建前缀和 ----
    if len(qnon) == 1 or total_span <= n:
        for l, r, qi in qnon:
            seg = grp[l:r]
            lats = list(map(k_lat, seg))
            results[qi] = (
                r - l,
                sum(map(k_err, seg)),
                sum(map(k_sz, seg)),
                sum(lats),
                max(lats),
            )
        return

    # ---- 前缀和路径（流式提取，无 errs/szs 中间列表） ----
    lats = list(map(k_lat, grp))
    ep = list(accumulate(map(k_err, grp), initial=0))
    bp = list(accumulate(map(k_sz, grp), initial=0))
    lp = list(accumulate(lats, initial=0))

    use_rmq = len(qnon) >= 3 and n >= 256 and total_span > 4 * n
    if use_rmq:
        B = 32
        bmax = [max(lats[i:i + B]) for i in range(0, n, B)]
        nb = len(bmax)
        st = [bmax]
        prev = bmax
        half = 1
        while half < nb:
            cur = list(map(max, prev, prev[half:]))
            st.append(cur)
            prev = cur
            half <<= 1

    for l, r, qi in qnon:
        if use_rmq:
            bl = l // B
            br = (r - 1) // B
            if bl == br:
                mlat = max(lats[l:r])
            else:
                m1 = max(lats[l:(bl + 1) * B])
                m2 = max(lats[br * B:r])
                mlat = m1 if m1 >= m2 else m2
                fs = bl + 1
                fe = br
                if fs < fe:
                    length = fe - fs
                    k = length.bit_length() - 1
                    row = st[k]
                    span = 1 << k
                    v1 = row[fs]
                    v2 = row[fe - span]
                    if v1 > mlat:
                        mlat = v1
                    if v2 > mlat:
                        mlat = v2
        else:
            mlat = max(lats[l:r])
        results[qi] = (
            r - l,
            ep[r] - ep[l],
            bp[r] - bp[l],
            lp[r] - lp[l],
            mlat,
        )


def _burst_from_errs(errs_by_uid, thr, W):
    """对按 uid 聚合的错误时间戳列表做闭区间双指针 burst 检测。"""
    burst_users = []
    for uid, ts_list in errs_by_uid.items():
        n = len(ts_list)
        if n < thr:
            continue
        if W >= 0 and ts_list[-1] - ts_list[0] <= W:
            best = n
        else:
            j = 0
            best = 0
            for i, ti in enumerate(ts_list):
                if j < i:
                    j = i
                limit = ti + W
                while j < n and ts_list[j] <= limit:
                    j += 1
                c = j - i
                if c > best:
                    best = c
        if best >= thr:
            burst_users.append((uid, best))
    burst_users.sort()
    return burst_users


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    # ---------- 1. Parse bytes with C-level regex ----------
    matches = _VALID_RE.findall(raw_log)
    n_valid = len(matches)

    if raw_log:
        n_lines = raw_log.count(b"\n") + (0 if raw_log.endswith(b"\n") else 1)
    else:
        n_lines = 0

    if n_valid != n_lines:
        # Byte-level lightweight check (much faster than a second regex over
        # the whole buffer): drop whitespace bytes, then count blank/comment
        # lines. Semantics are equivalent to the original validation.
        t = raw_log.translate(None, _WS_BYTES)
        n_bc = 0
        for p in t.split(b"\n"):
            if not p or p[0] == 35:
                n_bc += 1
        if raw_log.endswith(b"\n"):
            n_bc -= 1
        del t
        if n_valid + n_bc != n_lines:
            raise ValueError("Malformed log line")
    valid_lines = n_valid

    # ---------- 2. Normalize + dedupe queries (ahead of log work) ----------
    q_keys = []
    q_map = {}
    q_out = []
    for t0, t1, svc, reg in range_queries:
        svc = svc or ""
        reg = reg or ""
        key = (t0, t1, svc, reg)
        idx = q_map.get(key)
        if idx is None:
            idx = len(q_keys)
            q_map[key] = idx
            q_keys.append(key)
        q_out.append(idx)

    nq = len(q_keys)
    results = [_ZERO] * nq

    svc_to_sid = {}
    reg_to_sid = {}
    group_queries = {}
    for i, (t0, t1, svc, reg) in enumerate(q_keys):
        if t0 > t1:
            continue
        if not svc and not reg:
            gk = (0,)
        elif svc and not reg:
            b = svc.encode()
            sid = svc_to_sid.get(b)
            if sid is None:
                sid = len(svc_to_sid)
                svc_to_sid[b] = sid
            gk = (1, sid)
        elif not svc and reg:
            b = reg.encode()
            rid = reg_to_sid.get(b)
            if rid is None:
                rid = len(reg_to_sid)
                reg_to_sid[b] = rid
            gk = (2, rid)
        else:
            b = svc.encode()
            sid = svc_to_sid.get(b)
            if sid is None:
                sid = len(svc_to_sid)
                svc_to_sid[b] = sid
            c = reg.encode()
            rid = reg_to_sid.get(c)
            if rid is None:
                rid = len(reg_to_sid)
                reg_to_sid[c] = rid
            gk = (3, sid, rid)
        lst = group_queries.get(gk)
        if lst is None:
            group_queries[gk] = [(t0, t1, i)]
        else:
            lst.append((t0, t1, i))

    W = burst_window_ms
    thr = burst_threshold
    need_burst = thr >= 0 and valid_lines >= thr

    if not matches:
        del matches
        return {
            "query_results": [results[i] for i in q_out],
            "burst_users": [],
            "valid_lines": valid_lines,
        }

    nsvc = len(svc_to_sid)
    nreg = len(reg_to_sid)

    # ---------- Stage B: pair-only predicate pushdown ----------
    if group_queries and all(gk[0] == 3 for gk in group_queries):
        gks = list(group_queries)
        G = len(gks)
        group_members = [[] for _ in range(G)]
        pair_lookup = [None] * nsvc
        for gid, gk in enumerate(gks):
            sid = gk[1]
            row = pair_lookup[sid]
            if row is None:
                row = pair_lookup[sid] = [-1] * nreg
            row[gk[2]] = gid
        sg_get = svc_to_sid.get
        rg_get = reg_to_sid.get
        errs_by_uid = {}
        errs_get = errs_by_uid.get
        _pair = pair_lookup
        _members = group_members

        if need_burst:
            for a, b, c, d, e, f, g in matches:
                sid = sg_get(b)
                gid = -1
                if sid is not None:
                    rid = rg_get(c)
                    if rid is not None:
                        row = _pair[sid]
                        if row is not None:
                            gid = row[rid]
                err = f >= b"500"
                if gid >= 0:
                    ts = int(a)
                    _members[gid].append((ts, None, None, None, int(e), err, int(g)))
                    if err:
                        uid = int(d)
                        lst = errs_get(uid)
                        if lst is None:
                            errs_by_uid[uid] = [ts]
                        else:
                            lst.append(ts)
                elif err:
                    ts = int(a)
                    uid = int(d)
                    lst = errs_get(uid)
                    if lst is None:
                        errs_by_uid[uid] = [ts]
                    else:
                        lst.append(ts)
        else:
            for a, b, c, d, e, f, g in matches:
                sid = sg_get(b)
                gid = -1
                if sid is not None:
                    rid = rg_get(c)
                    if rid is not None:
                        row = _pair[sid]
                        if row is not None:
                            gid = row[rid]
                if gid >= 0:
                    _members[gid].append(
                        (int(a), None, None, None, int(e), int(f) >= 500, int(g))
                    )

        del matches

        for gid, gk in enumerate(gks):
            members = group_members[gid]
            if len(members) > 1:
                members.sort(key=_GET_TS)
            _run_group(
                members, group_queries[gk], results, _GET_TS, _GET_LAT, _GET_ERR, _GET_SZ
            )

        if need_burst and errs_by_uid:
            for lst in errs_by_uid.values():
                if len(lst) > 1:
                    lst.sort()
            burst_users = _burst_from_errs(errs_by_uid, thr, W)
        else:
            burst_users = []

        return {
            "query_results": [results[i] for i in q_out],
            "burst_users": burst_users,
            "valid_lines": valid_lines,
        }

    # ---------- Stage A: general path ----------
    if svc_to_sid:
        sg_get = svc_to_sid.get
        if reg_to_sid:
            rg_get = reg_to_sid.get
            records = [
                (
                    int(a),
                    sg_get(b),
                    rg_get(c),
                    d,
                    int(e),
                    int(f) >= 500,
                    int(g),
                )
                for (a, b, c, d, e, f, g) in matches
            ]
        else:
            records = [
                (int(a), sg_get(b), None, d, int(e), int(f) >= 500, int(g))
                for (a, b, c, d, e, f, g) in matches
            ]
    elif reg_to_sid:
        rg_get = reg_to_sid.get
        records = [
            (int(a), None, rg_get(c), d, int(e), int(f) >= 500, int(g))
            for (a, b, c, d, e, f, g) in matches
        ]
    else:
        records = [
            (int(a), None, None, d, int(e), int(f) >= 500, int(g))
            for (a, b, c, d, e, f, g) in matches
        ]
    del matches
    records.sort(key=_GET_TS)

    # ---- group tables（整数 ID，无 tuple 键字典查找） ----
    all_gid = -1
    svc_gid = [-1] * nsvc
    reg_gid = [-1] * nreg
    pair_lookup = [None] * nsvc
    group_members = []
    for gk in group_queries:
        gid = len(group_members)
        group_members.append([])
        kind = gk[0]
        if kind == 0:
            all_gid = gid
        elif kind == 1:
            svc_gid[gk[1]] = gid
        elif kind == 2:
            reg_gid[gk[1]] = gid
        else:
            sid = gk[1]
            row = pair_lookup[sid]
            if row is None:
                row = pair_lookup[sid] = {}
            row[gk[2]] = gid

    need_svc = any(g != -1 for g in svc_gid)
    need_reg = any(g != -1 for g in reg_gid)
    need_pair = any(row is not None for row in pair_lookup)

    errs_by_uid = {}
    errs_get = errs_by_uid.get
    has_dispatch = need_svc or need_reg or need_pair
    _svc_gid = svc_gid
    _reg_gid = reg_gid
    _pair = pair_lookup
    _members = group_members

    if has_dispatch and need_burst:
        for rec in records:
            if rec[5]:
                uid = int(rec[3])
                lst = errs_get(uid)
                if lst is None:
                    errs_by_uid[uid] = [rec[0]]
                else:
                    lst.append(rec[0])
            sid = rec[1]
            rid = rec[2]
            if sid is not None:
                if need_svc:
                    g = _svc_gid[sid]
                    if g >= 0:
                        _members[g].append(rec)
                if need_reg and rid is not None:
                    g = _reg_gid[rid]
                    if g >= 0:
                        _members[g].append(rec)
                if need_pair and rid is not None:
                    row = _pair[sid]
                    if row is not None:
                        g = row.get(rid, -1)
                        if g >= 0:
                            _members[g].append(rec)
            elif need_reg and rid is not None:
                g = _reg_gid[rid]
                if g >= 0:
                    _members[g].append(rec)
    elif has_dispatch:
        for rec in records:
            sid = rec[1]
            rid = rec[2]
            if sid is not None:
                if need_svc:
                    g = _svc_gid[sid]
                    if g >= 0:
                        _members[g].append(rec)
                if need_reg and rid is not None:
                    g = _reg_gid[rid]
                    if g >= 0:
                        _members[g].append(rec)
                if need_pair and rid is not None:
                    row = _pair[sid]
                    if row is not None:
                        g = row.get(rid, -1)
                        if g >= 0:
                            _members[g].append(rec)
            elif need_reg and rid is not None:
                g = _reg_gid[rid]
                if g >= 0:
                    _members[g].append(rec)
    elif need_burst:
        for rec in records:
            if rec[5]:
                uid = int(rec[3])
                lst = errs_get(uid)
                if lst is None:
                    errs_by_uid[uid] = [rec[0]]
                else:
                    lst.append(rec[0])

    if all_gid >= 0:
        group_members[all_gid] = records

    for gid, gk in enumerate(group_queries):
        _run_group(
            group_members[gid], group_queries[gk], results, _GET_TS, _GET_LAT, _GET_ERR, _GET_SZ
        )

    burst_users = (
        _burst_from_errs(errs_by_uid, thr, W)
        if (need_burst and errs_by_uid)
        else []
    )

    return {
        "query_results": [results[i] for i in q_out],
        "burst_users": burst_users,
        "valid_lines": valid_lines,
    }
