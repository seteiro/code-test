"""Optimized implementation for o2_py_log_analytics."""

import re
from bisect import bisect_left, bisect_right
from itertools import accumulate

_LINE_RE = re.compile(
    rb"^[ \t]*ts=([0-9]+)\|svc=([^|\r\n]+)\|reg=([^|\r\n]+)\|"
    rb"uid=([0-9]+)\|lat=([0-9]+)\|st=([0-9]+)\|sz=([0-9]+)[ \t\r]*$",
    re.MULTILINE,
)

_ZERO_RESULT = (0, 0, 0, 0, 0)


def _build_index(records):
    """Build sorted timestamp list, prefix sums, and optional max-latency tree."""
    if not records:
        return None

    records.sort()
    ts_list, lats, sizes, errs = map(list, zip(*records))

    n = len(lats)
    err_prefix = list(accumulate(errs, initial=0))
    bytes_prefix = list(accumulate(sizes, initial=0))
    lat_prefix = list(accumulate(lats, initial=0))

    tree = None
    size = 0
    if n > 128:
        size = 1 << (n - 1).bit_length()
        tree = [0] * (2 * size)
        tree[size:size + n] = lats
        for i in range(size - 1, 0, -1):
            left = tree[i << 1]
            right = tree[(i << 1) | 1]
            tree[i] = left if left >= right else right

    return (ts_list, err_prefix, bytes_prefix, lat_prefix, size, tree, lats)


def _range_max(tree, size, lo, hi, lats):
    """Half-open [lo, hi) maximum query over the iterative segment tree."""
    if tree is None or hi - lo <= 32:
        return max(lats[lo:hi])
    lo += size
    hi += size
    best = 0
    while lo < hi:
        if lo & 1:
            value = tree[lo]
            if value > best:
                best = value
            lo += 1
        if hi & 1:
            hi -= 1
            value = tree[hi]
            if value > best:
                best = value
        lo >>= 1
        hi >>= 1
    return best


def _eval_index(index, t_start, t_end):
    if index is None:
        return _ZERO_RESULT
    ts_list, err_prefix, bytes_prefix, lat_prefix, size, tree, lats = index
    lo = bisect_left(ts_list, t_start)
    hi = bisect_right(ts_list, t_end)
    if lo == hi:
        return _ZERO_RESULT
    lat = max(lats[lo:hi]) if (tree is None or hi - lo <= 32) else _range_max(tree, size, lo, hi, lats)
    return (
        hi - lo,
        err_prefix[hi] - err_prefix[lo],
        bytes_prefix[hi] - bytes_prefix[lo],
        lat_prefix[hi] - lat_prefix[lo],
        lat,
    )


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    """Bytes-regex parse + mutually-exclusive pair postings + burst detection."""
    # ---- 1. Normalize queries and plan indexes ----
    norm_queries = []
    need_all = False
    needed_svcs = set()
    needed_regs = set()
    needed_pairs = set()

    for t_start, t_end, q_svc, q_reg in range_queries:
        svc_bytes = q_svc.encode() if q_svc else b""
        reg_bytes = q_reg.encode() if q_reg else b""
        norm_queries.append((t_start, t_end, svc_bytes, reg_bytes))
        if t_start <= t_end:
            if not svc_bytes and not reg_bytes:
                need_all = True
            elif not reg_bytes:
                needed_svcs.add(svc_bytes)
            elif not svc_bytes:
                needed_regs.add(reg_bytes)
            else:
                needed_pairs.add((svc_bytes, reg_bytes))

    use_routes = bool(needed_svcs or needed_regs or needed_pairs)
    only_all = need_all and not use_routes

    # ---- 2. Stream parse: regex hot path + single-route lookup ----
    all_records = [] if need_all else None
    pair_routes = {} if use_routes else None
    pair_buckets = {}
    errors_by_uid = {}
    valid_lines = 0

    have_all = all_records is not None
    pair_get = pair_routes.get if use_routes else None
    svc_contains = needed_svcs.__contains__
    reg_contains = needed_regs.__contains__
    pair_contains = needed_pairs.__contains__
    uid_get = errors_by_uid.get
    int_ = int

    if have_all and not use_routes:
        append_all = all_records.append
        for match in _LINE_RE.finditer(raw_log):
            ts_b, svc, reg, uid_b, lat_b, st_b, sz_b = match.groups()
            is_err = int_(st_b) >= 500
            ts = int_(ts_b)
            if is_err:
                uid = int_(uid_b)
                lst = uid_get(uid)
                if lst is None:
                    errors_by_uid[uid] = [ts]
                else:
                    lst.append(ts)
            append_all((ts, int_(lat_b), int_(sz_b), 1 if is_err else 0))
            valid_lines += 1
    elif use_routes:
        for match in _LINE_RE.finditer(raw_log):
            ts_b, svc, reg, uid_b, lat_b, st_b, sz_b = match.groups()

            key = (svc, reg)
            dst = pair_get(key)
            if dst is None:
                if key in pair_routes:
                    dst = None
                elif (
                    svc_contains(svc)
                    or reg_contains(reg)
                    or pair_contains(key)
                ):
                    dst = pair_buckets[key] = []
                    pair_routes[key] = dst
                else:
                    pair_routes[key] = None
            needed = have_all or dst is not None

            is_err = int_(st_b) >= 500
            if not needed and not is_err:
                valid_lines += 1
                continue

            ts = int_(ts_b)

            if is_err:
                uid = int_(uid_b)
                lst = uid_get(uid)
                if lst is None:
                    errors_by_uid[uid] = [ts]
                else:
                    lst.append(ts)

            if needed:
                rec = (ts, int_(lat_b), int_(sz_b), 1 if is_err else 0)
                if have_all:
                    all_records.append(rec)
                if dst is not None:
                    dst.append(rec)

            valid_lines += 1
    else:
        for match in _LINE_RE.finditer(raw_log):
            ts_b, svc, reg, uid_b, lat_b, st_b, sz_b = match.groups()
            is_err = int_(st_b) >= 500
            if not is_err:
                valid_lines += 1
                continue
            ts = int_(ts_b)
            uid = int_(uid_b)
            lst = uid_get(uid)
            if lst is None:
                errors_by_uid[uid] = [ts]
            else:
                lst.append(ts)
            valid_lines += 1

    # ---- 3. Build indexes ----
    all_index = _build_index(all_records) if all_records is not None else None
    pair_indices = {k: _build_index(v) for k, v in pair_buckets.items()}

    # ---- 4. Pre-compile filter index tuples ----
    all_tuple = (all_index,) if all_index is not None else ()
    filter_indices = {}
    if need_all:
        filter_indices[(b"", b"")] = all_tuple

    for svc, reg, idx_tuple in _compile_filters(pair_indices, norm_queries):
        filter_indices[(svc, reg)] = idx_tuple

    # ---- 5. Evaluate queries ----
    query_results = []
    eval_cache = {}
    for t_start, t_end, svc_bytes, reg_bytes in norm_queries:
        if t_start > t_end:
            query_results.append(_ZERO_RESULT)
            continue
        fkey = (t_start, t_end, svc_bytes, reg_bytes)
        res = eval_cache.get(fkey)
        if res is None:
            indices = filter_indices.get((svc_bytes, reg_bytes), ())
            if not indices:
                res = _ZERO_RESULT
            elif len(indices) == 1:
                res = _eval_index(indices[0], t_start, t_end)
            else:
                c = e = b = l = m = 0
                for idx in indices:
                    r = _eval_index(idx, t_start, t_end)
                    c += r[0]
                    e += r[1]
                    b += r[2]
                    l += r[3]
                    if r[4] > m:
                        m = r[4]
                res = (c, e, b, l, m) if c else _ZERO_RESULT
            eval_cache[fkey] = res
        query_results.append(res)

    # ---- 6. Burst detection: pre-filter, sort surviving uids only ----
    burst_users = []
    if burst_window_ms >= 0:
        threshold = burst_threshold
        window = burst_window_ms
        candidates = []
        for uid, times in errors_by_uid.items():
            n = len(times)
            if n >= threshold:
                candidates.append((uid, times, n))
        for uid, times, n in candidates:
            times.sort()
            left = 0
            best = 0
            for right in range(n):
                cutoff = times[right] - window
                while times[left] < cutoff:
                    left += 1
                count = right - left + 1
                if count > best:
                    best = count
                    if best == n:
                        break
                elif n - left <= best:
                    break
            if best >= threshold:
                burst_users.append((uid, best))
        burst_users.sort()

    return {
        "query_results": query_results,
        "burst_users": burst_users,
        "valid_lines": valid_lines,
    }


def _compile_filters(pair_indices, norm_queries):
    """Build distinct (svc, reg) filter keys -> tuple of indexes."""
    keys = set()
    for _, _, svc, reg in norm_queries:
        keys.add((svc, reg))
    pairs_of_svc = {}
    pairs_of_reg = {}
    for k in pair_indices:
        pairs_of_svc.setdefault(k[0], []).append(k)
        pairs_of_reg.setdefault(k[1], []).append(k)
    out = []
    for svc, reg in keys:
        if not svc and not reg:
            continue
        if svc and reg:
            idx = pair_indices.get((svc, reg))
            out.append((svc, reg, (idx,) if idx is not None else ()))
            continue
        if svc:
            members = [
                pair_indices[k] for k in pairs_of_svc.get(svc, ())
            ]
        else:
            members = [
                pair_indices[k] for k in pairs_of_reg.get(reg, ())
            ]
        out.append((svc, reg, tuple(m for m in members if m is not None)))
    return out
