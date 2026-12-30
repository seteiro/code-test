"""Optimized o2_py_log_analytics: indexed views + prefix sums + segtree RMQ + O(E) bursts."""

import re
from bisect import bisect_left, bisect_right
from collections import defaultdict
from itertools import accumulate
from operator import itemgetter

_LINE_RE = re.compile(
    r"^ts=(\d+)\|svc=([^|]+)\|reg=([^|]+)\|uid=(\d+)\|lat=(\d+)\|st=(\d+)\|sz=(\d+)$"
)
_TS_KEY = itemgetter(0)
_EMPTY = (0, 0, 0, 0, 0)


def _build_view(recs):
    """recs: non-empty list of (ts, lat, err_flag, sz). Returns index tuple."""
    recs.sort(key=_TS_KEY)
    n = len(recs)
    ts = [r[0] for r in recs]
    lats = [r[1] for r in recs]
    pe = list(accumulate((r[2] for r in recs), initial=0))
    pb = list(accumulate((r[3] for r in recs), initial=0))
    pl = list(accumulate(lats, initial=0))
    size = 1 << (n - 1).bit_length()
    tree = [0] * (2 * size)
    tree[size:size + n] = lats
    i = size
    while i > 1:
        i >>= 1
        tree[i:2 * i] = map(max, tree[2 * i:4 * i:2], tree[2 * i + 1:4 * i:2])
    return ts, pe, pb, pl, tree, size


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    # 1) Which views do the queries actually need?
    need_global = False
    need_svc = set()
    need_reg = set()
    need_pair = set()
    for t0, t1, s, g in range_queries:
        if s:
            if g:
                need_pair.add((s, g))
            else:
                need_svc.add(s)
        elif g:
            need_reg.add(g)
        else:
            need_global = True

    # 2) Parse once; distribute each record into the four views.
    exact = defaultdict(list)
    by_svc = defaultdict(list)
    by_reg = defaultdict(list)
    all_recs = []
    err_by_uid = defaultdict(list)
    match = _LINE_RE.match
    for raw_line in raw_log.decode("utf-8").splitlines():
        line = raw_line.strip()
        if not line or line[0] == "#":
            continue
        m = match(line)
        if m is None:
            raise ValueError(f"Malformed log line: {line!r}")
        g = m.groups()
        ts = int(g[0])
        svc = g[1]
        reg = g[2]
        lat = int(g[4])
        st = int(g[5])
        sz = int(g[6])
        err = 1 if st >= 500 else 0
        rec = (ts, lat, err, sz)
        all_recs.append(rec)
        exact[(svc, reg)].append(rec)
        by_svc[svc].append(rec)
        by_reg[reg].append(rec)
        if err:
            err_by_uid[int(g[3])].append(ts)
    valid_lines = len(all_recs)

    # 3) Build only the needed views.
    exact_v = {k: _build_view(exact[k]) for k in need_pair if k in exact}
    svc_v = {s: _build_view(by_svc[s]) for s in need_svc if s in by_svc}
    reg_v = {g: _build_view(by_reg[g]) for g in need_reg if g in by_reg}
    glob_v = _build_view(all_recs) if need_global and all_recs else None

    # 4) Answer queries: bisect + prefix-sum diffs + segtree range max.
    out = []
    push = out.append
    bl = bisect_left
    br = bisect_right
    for t0, t1, s, g in range_queries:
        if t0 > t1:
            push(_EMPTY)
            continue
        if s:
            v = exact_v.get((s, g)) if g else svc_v.get(s)
        else:
            v = reg_v.get(g) if g else glob_v
        if v is None:
            push(_EMPTY)
            continue
        ts, pe, pb, pl, tree, size = v
        l = bl(ts, t0)
        r = br(ts, t1)
        if r <= l:
            push(_EMPTY)
            continue
        a = l + size
        b = r + size
        mx = 0
        while a < b:
            if a & 1:
                x = tree[a]
                if x > mx:
                    mx = x
                a += 1
            if b & 1:
                b -= 1
                x = tree[b]
                if x > mx:
                    mx = x
            a >>= 1
            b >>= 1
        push((r - l, pe[r] - pe[l], pb[r] - pb[l], pl[r] - pl[l], mx))

    # 5) Burst detection: sorted per-uid timestamps + two-pointer closed window.
    burst = []
    W = burst_window_ms
    for uid in sorted(err_by_uid):
        a = err_by_uid[uid]
        n = len(a)
        if n < burst_threshold:
            continue
        a.sort()
        best = 0
        left = 0
        for right in range(n):
            limit = a[right] - W
            while left <= right and a[left] < limit:
                left += 1
            c = right - left + 1
            if c > best:
                best = c
                if best == n:
                    break
        if best >= burst_threshold:
            burst.append((uid, best))

    return {"query_results": out, "burst_users": burst, "valid_lines": valid_lines}
