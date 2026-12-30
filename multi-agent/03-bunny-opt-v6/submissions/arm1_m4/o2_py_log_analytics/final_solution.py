"""Optimized implementation for o2_py_log_analytics.

Strategy
--------
1. Parse the whole byte stream with ONE C-level ``re.findall`` (anchored on
   a literal newline+key prefix so sre can use its prefix fastsearch), then
   split the resulting tuple rows into 7 columns with a single ``zip(*rows)``.
2. Sort record positions once by timestamp (input is near-monotonic, so
   Timsort is ~O(N)).  Every per-group index is then derived from that order,
   so all groups are automatically timestamp-sorted.
3. Per group keep: sorted ts + 3 prefix sums + lat + a blocked RMQ
   (block size 16, sparse table over block maxima).  Range query =
   2 bisects + 4 prefix-sum subtractions + O(1) RMQ.
4. Wildcard queries hit a single coarse index (global / per-svc / per-reg)
   instead of merging many fine indexes; the merge path is only used when
   the number of sibling groups is small.
5. Burst detection is O(E log E): compress error events, bucket by uid,
   sort each bucket, two-pointer sliding window.
"""

import re
from bisect import bisect_left, bisect_right
from collections import defaultdict
from itertools import accumulate, compress

# --------------------------------------------------------------------------
# Parsing patterns
# --------------------------------------------------------------------------

# L3: byte-for-byte equivalent of the reference line regex (used as a fallback).
_STRICT_RE = re.compile(
    r"^ts=(\d+)\|svc=([^|]+)\|reg=([^|]+)\|uid=(\d+)\|lat=(\d+)\|st=(\d+)\|sz=(\d+)$"
)

# L1: fast path.  The leading literal prefix lets sre use its prefix
# fastsearch; the trailing lookahead pins the end of the line.
_FAST_RE = re.compile(
    rb"\nts=(\d+)\|svc=([^|\n]+)\|reg=([^|\n]+)\|uid=(\d+)\|lat=(\d+)\|st=(\d+)\|sz=(\d+)[ \t]*(?=\n)"
)

# L2: same, but tolerant of leading whitespace on the line.
_LOOSE_RE = re.compile(
    rb"\n[ \t]*ts=(\d+)\|svc=([^|\n]+)\|reg=([^|\n]+)\|uid=(\d+)\|lat=(\d+)\|st=(\d+)\|sz=(\d+)[ \t]*(?=\n)"
)

# Any line that appears to start a ts record (at line start after optional
# horizontal whitespace).  Used to validate that the fast/loose regexes did
# not silently drop lines; comment lines start with '#' so they never match.
_LINE_TS_RE = re.compile(rb"\n[ \t]*ts=")

# --------------------------------------------------------------------------
# Tuning constants
# --------------------------------------------------------------------------

_BLK_SHIFT = 4                 # RMQ block size = 2 ** _BLK_SHIFT = 16
_BLK = 1 << _BLK_SHIFT
_MERGE_LIMIT = 16              # max sibling groups before building a real index
_EMPTY = (0, 0, 0, 0, 0)


# --------------------------------------------------------------------------
# Index container + builder + RMQ
# --------------------------------------------------------------------------

class _Idx(object):
    __slots__ = ("ts", "pe", "pb", "pl", "lat", "st")

    def __init__(self, ts, pe, pb, pl, lat, st):
        self.ts = ts
        self.pe = pe
        self.pb = pb
        self.pl = pl
        self.lat = lat
        self.st = st


def _build(ts_col, lat_col, err_col, sz_col, pos):
    """Build a range index over the given record positions (already ts-sorted)."""
    ts = list(map(ts_col.__getitem__, pos))
    lat = list(map(lat_col.__getitem__, pos))
    pe = list(accumulate(map(err_col.__getitem__, pos), initial=0))
    pb = list(accumulate(map(sz_col.__getitem__, pos), initial=0))
    pl = list(accumulate(lat, initial=0))

    n = len(lat)
    st = None
    if n > _BLK:
        st = [[max(lat[i:i + _BLK]) for i in range(0, n, _BLK)]]
        nb = len(st[0])
        k = 1
        while (1 << k) <= nb:
            prev = st[-1]
            sh = 1 << (k - 1)
            st.append([a if a >= b else b for a, b in zip(prev, prev[sh:])])
            k += 1
    return _Idx(ts, pe, pb, pl, lat, st)


def _rmq(idx, lo, hi):
    """max(idx.lat[lo..hi]) for inclusive lo <= hi.  O(1) expected."""
    lat = idx.lat
    blo = lo >> _BLK_SHIFT
    bhi = hi >> _BLK_SHIFT
    if blo == bhi:
        return max(lat[lo:hi + 1])
    m = max(lat[lo:(blo + 1) << _BLK_SHIFT])
    t = max(lat[bhi << _BLK_SHIFT:hi + 1])
    if t > m:
        m = t
    if bhi - blo > 1:
        a = blo + 1
        b = bhi - 1
        k = (b - a + 1).bit_length() - 1
        row = idx.st[k]
        x = row[a]
        y = row[b - (1 << k) + 1]
        if y > x:
            x = y
        if x > m:
            m = x
    return m


# --------------------------------------------------------------------------
# Strict (reference-equivalent) parser -- correctness fallback
# --------------------------------------------------------------------------

def _parse_strict(data):
    out = []
    for raw_line in data.decode("utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        m = _STRICT_RE.match(line)
        if not m:
            raise ValueError("Malformed log line: %r" % (line,))
        out.append(tuple(g.encode() for g in m.groups()))
    return out


# --------------------------------------------------------------------------
# Public entry point
# --------------------------------------------------------------------------

def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    # ---------------------------------------------------------------- parse
    data = raw_log
    if b"\r" in data:
        data = data.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
    buf = b"\n" + data

    rows = _FAST_RE.findall(buf)
    if len(_LINE_TS_RE.findall(buf)) != len(rows):
        rows = _LOOSE_RE.findall(buf)
        if len(_LINE_TS_RE.findall(buf)) != len(rows):
            rows = _parse_strict(data)

    n = len(rows)
    if n:
        c_ts, c_svc, c_reg, c_uid, c_lat, c_st, c_sz = [
            list(col) for col in zip(*rows)
        ]
        ts_col = list(map(int, c_ts))
        uid_col = list(map(int, c_uid))
        lat_col = list(map(int, c_lat))
        sz_col = list(map(int, c_sz))
        err_map = {}
        for s in set(c_st):
            err_map[s] = 1 if int(s) >= 500 else 0
        err_col = list(map(err_map.__getitem__, c_st))
        svc_col = c_svc
        reg_col = c_reg
        del c_ts, c_svc, c_reg, c_uid, c_lat, c_st, c_sz, rows
    else:
        ts_col = svc_col = reg_col = uid_col = lat_col = err_col = sz_col = []
        rows = []

    # --------------------------------------------------------------- bursts
    burst_users = []
    if n:
        by_uid = defaultdict(list)
        for u, t in zip(compress(uid_col, err_col), compress(ts_col, err_col)):
            by_uid[u].append(t)
        if by_uid:
            thr = burst_threshold
            w = burst_window_ms
            if thr > 1:
                cands = [u for u, v in by_uid.items() if len(v) >= thr]
            else:
                cands = list(by_uid)
            cands.sort()
            for uid in cands:
                tl = by_uid[uid]
                tl.sort()
                m = len(tl)
                j = 0
                best = 0
                for i in range(m):
                    ti = tl[i] + w
                    while j < m and tl[j] <= ti:
                        j += 1
                    c = j - i
                    if c > best:
                        best = c
                if best >= thr:
                    burst_users.append((uid, best))

    # -------------------------------------------------------------- queries
    query_results = []
    if range_queries:
        # Queries carry str filters; the parsed columns are bytes -> encode once.
        qs = [
            (t0, t1, s.encode() if s else b"", r.encode() if r else b"")
            for t0, t1, s, r in range_queries
        ]

        has_global = False
        need_svc = set()
        need_reg = set()
        need_pair = set()
        for _t0, _t1, s, r in qs:
            if not s and not r:
                has_global = True
            elif not r:
                need_svc.add(s)
            elif not s:
                need_reg.add(r)
            else:
                need_pair.add((s, r))

        # Decide which indexes to build (coarse index vs. merge over pairs).
        merge_svc = False
        merge_reg = False
        if need_svc and need_pair:
            merge_svc = len(set(reg_col)) <= _MERGE_LIMIT
        if need_reg and need_pair:
            merge_reg = len(set(svc_col)) <= _MERGE_LIMIT
        use_svc_idx = bool(need_svc) and not merge_svc
        use_reg_idx = bool(need_reg) and not merge_reg
        full_pairs = merge_svc or merge_reg

        # Single global timestamp order -> every bucket is already sorted.
        order = sorted(range(n), key=ts_col.__getitem__)

        svc_buckets = reg_buckets = pair_buckets = None
        if use_svc_idx:
            d = defaultdict(list)
            for i in order:
                d[svc_col[i]].append(i)
            svc_buckets = d
        if use_reg_idx:
            d = defaultdict(list)
            for i in order:
                d[reg_col[i]].append(i)
            reg_buckets = d
        if need_pair or full_pairs:
            d = defaultdict(list)
            if full_pairs:
                for i in order:
                    d[(svc_col[i], reg_col[i])].append(i)
            else:
                for i in order:
                    key = (svc_col[i], reg_col[i])
                    if key in need_pair:
                        d[key].append(i)
            pair_buckets = d

        svc_to_pairs = reg_to_pairs = None
        if full_pairs:
            svc_to_pairs = defaultdict(list)
            reg_to_pairs = defaultdict(list)
            for s, r in pair_buckets:
                svc_to_pairs[s].append(r)
                reg_to_pairs[r].append(s)

        g_idx = None
        svc_cache = {}
        reg_cache = {}
        pair_cache = {}

        for t0, t1, s, r in qs:
            if t0 > t1:
                query_results.append(_EMPTY)
                continue

            if not s and not r:                      # ---- fully wildcard
                idx = g_idx
                if idx is None:
                    idx = _build(ts_col, lat_col, err_col, sz_col, order)
                    g_idx = idx
                lo = bisect_left(idx.ts, t0)
                hi = bisect_right(idx.ts, t1)
                if lo >= hi:
                    query_results.append(_EMPTY)
                    continue
                query_results.append((
                    hi - lo,
                    idx.pe[hi] - idx.pe[lo],
                    idx.pb[hi] - idx.pb[lo],
                    idx.pl[hi] - idx.pl[lo],
                    _rmq(idx, lo, hi - 1),
                ))

            elif not r:                              # ---- svc filter only
                if use_svc_idx:
                    idx = svc_cache.get(s)
                    if idx is None:
                        pos = svc_buckets.get(s)
                        if pos is None:
                            query_results.append(_EMPTY)
                            continue
                        idx = _build(ts_col, lat_col, err_col, sz_col, pos)
                        svc_cache[s] = idx
                    lo = bisect_left(idx.ts, t0)
                    hi = bisect_right(idx.ts, t1)
                    if lo >= hi:
                        query_results.append(_EMPTY)
                        continue
                    query_results.append((
                        hi - lo,
                        idx.pe[hi] - idx.pe[lo],
                        idx.pb[hi] - idx.pb[lo],
                        idx.pl[hi] - idx.pl[lo],
                        _rmq(idx, lo, hi - 1),
                    ))
                else:
                    tot = err = byt = lsum = mx = 0
                    for rr in svc_to_pairs.get(s, ()):
                        key = (s, rr)
                        idx = pair_cache.get(key)
                        if idx is None:
                            idx = _build(ts_col, lat_col, err_col, sz_col,
                                         pair_buckets[key])
                            pair_cache[key] = idx
                        lo = bisect_left(idx.ts, t0)
                        hi = bisect_right(idx.ts, t1)
                        if lo < hi:
                            tot += hi - lo
                            err += idx.pe[hi] - idx.pe[lo]
                            byt += idx.pb[hi] - idx.pb[lo]
                            lsum += idx.pl[hi] - idx.pl[lo]
                            v = _rmq(idx, lo, hi - 1)
                            if v > mx:
                                mx = v
                    query_results.append((tot, err, byt, lsum, mx))

            elif not s:                              # ---- reg filter only
                if use_reg_idx:
                    idx = reg_cache.get(r)
                    if idx is None:
                        pos = reg_buckets.get(r)
                        if pos is None:
                            query_results.append(_EMPTY)
                            continue
                        idx = _build(ts_col, lat_col, err_col, sz_col, pos)
                        reg_cache[r] = idx
                    lo = bisect_left(idx.ts, t0)
                    hi = bisect_right(idx.ts, t1)
                    if lo >= hi:
                        query_results.append(_EMPTY)
                        continue
                    query_results.append((
                        hi - lo,
                        idx.pe[hi] - idx.pe[lo],
                        idx.pb[hi] - idx.pb[lo],
                        idx.pl[hi] - idx.pl[lo],
                        _rmq(idx, lo, hi - 1),
                    ))
                else:
                    tot = err = byt = lsum = mx = 0
                    for ss in reg_to_pairs.get(r, ()):
                        key = (ss, r)
                        idx = pair_cache.get(key)
                        if idx is None:
                            idx = _build(ts_col, lat_col, err_col, sz_col,
                                         pair_buckets[key])
                            pair_cache[key] = idx
                        lo = bisect_left(idx.ts, t0)
                        hi = bisect_right(idx.ts, t1)
                        if lo < hi:
                            tot += hi - lo
                            err += idx.pe[hi] - idx.pe[lo]
                            byt += idx.pb[hi] - idx.pb[lo]
                            lsum += idx.pl[hi] - idx.pl[lo]
                            v = _rmq(idx, lo, hi - 1)
                            if v > mx:
                                mx = v
                    query_results.append((tot, err, byt, lsum, mx))

            else:                                    # ---- (svc, reg) filter
                key = (s, r)
                idx = pair_cache.get(key)
                if idx is None:
                    pos = pair_buckets.get(key)
                    if pos is None:
                        query_results.append(_EMPTY)
                        continue
                    idx = _build(ts_col, lat_col, err_col, sz_col, pos)
                    pair_cache[key] = idx
                lo = bisect_left(idx.ts, t0)
                hi = bisect_right(idx.ts, t1)
                if lo >= hi:
                    query_results.append(_EMPTY)
                    continue
                query_results.append((
                    hi - lo,
                    idx.pe[hi] - idx.pe[lo],
                    idx.pb[hi] - idx.pb[lo],
                    idx.pl[hi] - idx.pl[lo],
                    _rmq(idx, lo, hi - 1),
                ))

    return {
        "query_results": query_results,
        "burst_users": burst_users,
        "valid_lines": n,
    }
