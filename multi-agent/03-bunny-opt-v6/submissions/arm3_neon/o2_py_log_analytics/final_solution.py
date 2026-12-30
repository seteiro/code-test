"""Optimized implementation for o2_py_log_analytics."""

from bisect import bisect_left, bisect_right
from collections import defaultdict, deque
from itertools import accumulate, compress, islice, repeat
from operator import add, call, itemgetter, le, methodcaller, sub
import re

_ERR_ST_RE = re.compile(
    rb"\|st=(?:[5-9]\d\d|[1-4]\d{3}|0+(?:[5-9]\d\d|[1-9]\d{3}))"
)
_VALID_LINE_START_RE = re.compile(rb"(?:^|\n)[ \t\x0b\x0c]*ts=")
_LINE_BYTES_RE = re.compile(
    rb"^ts=(\d+)\|svc=([^|]+)\|reg=([^|]+)\|uid=(\d+)\|lat=(\d+)\|st=(\d+)\|sz=(\d+)$"
)

_SLICE3 = itemgetter(slice(3, None))
_SLICE4 = itemgetter(slice(4, None))
_COMMON_ST_ERR = {f"st={c}".encode(): (1 if c >= 500 else 0) for c in range(1000)}

_BLOCK = 128
_BLOCK_SHIFT = 7
_BLOCK_MASK = 127
_WHITESPACE = b" \t\n\x0b\x0c"
_WS_SINGLE = frozenset(b" \t\n\x0b\x0c")


class _NoopCallable:
    __slots__ = ()

    def __call__(self, *args):
        return None


_NOOP = _NoopCallable()


def _fallback_parse(buf):
    """Safe per-line regex fallback for malformed/partial numeric fields."""
    ts_list = []
    svc_list = []
    reg_list = []
    uid_list = []
    lat_list = []
    st_list = []
    sz_list = []
    for ln in buf.split(b"\n"):
        if not ln:
            continue
        m = _LINE_BYTES_RE.match(ln)
        if m is None:
            raise ValueError(f"Malformed log line: {ln!r}")
        parts = ln.split(b"|")
        if len(parts) != 7:
            raise ValueError(f"Malformed log line: {ln!r}")
        ts_b, svc_b, reg_b, uid_b, lat_b, st_b, sz_b = parts
        if (
            not ts_b.startswith(b"ts=")
            or not svc_b.startswith(b"svc=")
            or not reg_b.startswith(b"reg=")
            or not uid_b.startswith(b"uid=")
            or not lat_b.startswith(b"lat=")
            or not st_b.startswith(b"st=")
            or not sz_b.startswith(b"sz=")
        ):
            raise ValueError(f"Malformed log line: {ln!r}")
        ts_s = ts_b[3:]
        svc = svc_b[4:]
        reg = reg_b[4:]
        uid_s = uid_b[4:]
        lat_s = lat_b[4:]
        st_s = st_b[3:]
        sz_s = sz_b[3:]
        if (
            not ts_s.isdigit()
            or not svc
            or not reg
            or not uid_s.isdigit()
            or not lat_s.isdigit()
            or not st_s.isdigit()
            or not sz_s.isdigit()
        ):
            raise ValueError(f"Malformed log line: {ln!r}")
        ts_list.append(int(ts_s))
        svc_list.append(b"svc=" + svc)
        reg_list.append(b"reg=" + reg)
        uid_list.append(b"uid=" + uid_s)
        lat_list.append(int(lat_s))
        st_list.append(b"st=" + st_s)
        sz_list.append(int(sz_s))
    return ts_list, svc_list, reg_list, uid_list, lat_list, st_list, sz_list


def _group_errors(uid_iter, ts_iter, err_flags):
    """Group error timestamps per uid using bound list.append (zero-overhead catches)."""
    errors_by_uid_raw = {}
    uid_appends = {}
    for uid_b, ts in zip(
        compress(uid_iter, err_flags), compress(ts_iter, err_flags)
    ):
        try:
            uid_appends[uid_b](ts)
        except KeyError:
            lst = [ts]
            errors_by_uid_raw[uid_b] = lst
            uid_appends[uid_b] = lst.append
    return errors_by_uid_raw


def _extract_errors_via_regex(raw_log: bytes) -> dict:
    """Extract error timestamps per uid using a backtracking-free status regex."""
    err_prefixes = []
    append_prefix = err_prefixes.append
    raw_rfind = raw_log.rfind
    raw_find = raw_log.find
    len_log = len(raw_log)

    for m in _ERR_ST_RE.finditer(raw_log):
        pos = m.start()
        if pos < 4:
            continue
        nl = raw_rfind(b"\n", 0, pos)
        ls = nl + 1
        if ls + 3 <= len_log and raw_log[ls : ls + 3] != b"ts=":
            c0 = raw_log[ls]
            if c0 == 32 or c0 == 9 or c0 == 11 or c0 == 12:
                p = ls
                while p < pos and raw_log[p] in (32, 9, 11, 12):
                    p += 1
                if raw_log[p : p + 3] != b"ts=":
                    continue
                ls = p
            else:
                continue
        if ls + 4 > pos:
            continue
        append_prefix(raw_log[ls:pos])

    if not err_prefixes:
        return {}

    tokens = b"|".join(err_prefixes).split(b"|")
    if len(tokens) == len(err_prefixes) * 5:
        try:
            ts_iter = map(int, map(_SLICE3, islice(tokens, 0, None, 5)))
            uid_iter = islice(tokens, 3, None, 5)
            errors_by_uid_raw = {}
            uid_appends = {}
            for uid_b, ts in zip(uid_iter, ts_iter):
                try:
                    uid_appends[uid_b](ts)
                except KeyError:
                    lst = [ts]
                    errors_by_uid_raw[uid_b] = lst
                    uid_appends[uid_b] = lst.append
            return errors_by_uid_raw
        except ValueError:
            pass

    errors_by_uid_raw = defaultdict(list)
    int_fn = int
    for pref in err_prefixes:
        parts = pref.split(b"|")
        if len(parts) < 4:
            continue
        ts_b = parts[0]
        uid_b = parts[3]
        if not ts_b.startswith(b"ts=") or not uid_b.startswith(b"uid="):
            continue
        try:
            ts = int_fn(ts_b[3:])
        except ValueError:
            continue
        errors_by_uid_raw[uid_b].append(ts)
    return errors_by_uid_raw


def _build_block_st(b_lat, span_len):
    """Build sparse table over 128-element block maxima."""
    nb = (span_len + _BLOCK_MASK) >> _BLOCK_SHIFT
    block_max = [
        max(b_lat[i : i + _BLOCK]) for i in range(0, span_len, _BLOCK)
    ]
    st = [block_max]
    step = 1
    prev = block_max
    while (step << 1) <= nb:
        curr = list(map(max, prev, prev[step:]))
        st.append(curr)
        prev = curr
        step <<= 1
    return st


def _rmq_max(b_lat, lo, hi, st):
    if hi - lo <= 256:
        return max(b_lat[lo:hi])
    bl = lo >> _BLOCK_SHIFT
    br = (hi - 1) >> _BLOCK_SHIFT
    if br - bl <= 1:
        return max(b_lat[lo:hi])
    if lo & _BLOCK_MASK:
        max_lat = max(b_lat[lo : (bl + 1) << _BLOCK_SHIFT])
        l_blk = bl + 1
    else:
        max_lat = 0
        l_blk = bl
    if hi & _BLOCK_MASK:
        rm = max(b_lat[br << _BLOCK_SHIFT : hi])
        if rm > max_lat:
            max_lat = rm
        r_blk = br
    else:
        r_blk = br + 1
    span = r_blk - l_blk
    if span > 0:
        k = span.bit_length() - 1
        row = st[k]
        m1 = row[l_blk]
        if m1 > max_lat:
            max_lat = m1
        m2 = row[r_blk - (1 << k)]
        if m2 > max_lat:
            max_lat = m2
    return max_lat


def _run_bucket_queries(
    b_ts,
    b_err,
    b_sz,
    b_lat,
    q_list,
    query_results,
):
    """Run range queries on a single ordered bucket (direct write)."""
    m = len(b_ts)
    if m == 0:
        return
    min_ts = b_ts[0]
    max_ts = b_ts[-1]
    active = []
    bis_l = bisect_left
    bis_r = bisect_right
    for q_idx, t_start, t_end in q_list:
        if t_end < min_ts or t_start > max_ts:
            continue
        lo = 0 if t_start <= min_ts else bis_l(b_ts, t_start)
        hi = m if t_end >= max_ts else bis_r(b_ts, t_end, lo)
        if lo >= hi:
            continue
        active.append((q_idx, lo, hi))
    if not active:
        return

    span_lo = min(a[1] for a in active)
    span_hi = max(a[2] for a in active)
    span_len = span_hi - span_lo
    total_span = 0
    for a in active:
        total_span += a[2] - a[1]

    if span_lo == 0 and span_hi == m:
        rel = active
    else:
        rel = [(q, lo - span_lo, hi - span_lo) for q, lo, hi in active]
        b_sz = b_sz[span_lo:span_hi]
        b_lat = b_lat[span_lo:span_hi]
        if b_err is not None:
            b_err = b_err[span_lo:span_hi]

    if total_span <= span_len or len(rel) <= 2 or span_len <= 128:
        for q_idx, lo, hi in rel:
            ec = 0 if b_err is None else sum(b_err[lo:hi])
            query_results[q_idx] = (
                hi - lo,
                ec,
                sum(b_sz[lo:hi]),
                sum(b_lat[lo:hi]),
                max(b_lat[lo:hi]),
            )
        return

    pref_sz = list(accumulate(b_sz, initial=0))
    pref_lat = list(accumulate(b_lat, initial=0))
    pref_err = None if b_err is None else list(accumulate(b_err, initial=0))

    if total_span <= span_len * 3 or span_len <= 512 or len(rel) < 12:
        for q_idx, lo, hi in rel:
            ec = 0 if pref_err is None else (pref_err[hi] - pref_err[lo])
            query_results[q_idx] = (
                hi - lo,
                ec,
                pref_sz[hi] - pref_sz[lo],
                pref_lat[hi] - pref_lat[lo],
                max(b_lat[lo:hi]),
            )
        return

    st = _build_block_st(b_lat, span_len)
    for q_idx, lo, hi in rel:
        ec = 0 if pref_err is None else (pref_err[hi] - pref_err[lo])
        query_results[q_idx] = (
            hi - lo,
            ec,
            pref_sz[hi] - pref_sz[lo],
            pref_lat[hi] - pref_lat[lo],
            _rmq_max(b_lat, lo, hi, st),
        )


def _materialize_and_query(
    idxs,
    ts_list,
    err_list,
    sz_list,
    lat_list,
    has_any_err,
    direct_qs,
    agg_qs,
    query_results,
    acc,
    sorted_idxs=False,
):
    """Lazily materialize a cell and run its direct and/or aggregate queries.

    `direct_qs` (list or None) writes results straight to query_results.
    `agg_qs` (list or None) accumulates into the 5 flat lists in `acc`.
    """
    if not direct_qs and not agg_qs:
        return
    if not idxs:
        return
    if not sorted_idxs:
        idxs.sort(key=ts_list.__getitem__)
    b_ts = list(map(ts_list.__getitem__, idxs))
    m = len(b_ts)
    if m == 0:
        return
    min_ts = b_ts[0]
    max_ts = b_ts[-1]
    bis_l = bisect_left
    bis_r = bisect_right

    active_direct = []
    if direct_qs:
        for q_idx, t_start, t_end in direct_qs:
            if t_end < min_ts or t_start > max_ts:
                continue
            lo = 0 if t_start <= min_ts else bis_l(b_ts, t_start)
            hi = m if t_end >= max_ts else bis_r(b_ts, t_end, lo)
            if lo >= hi:
                continue
            active_direct.append((q_idx, lo, hi))

    active_agg = []
    if agg_qs:
        for q_idx, t_start, t_end in agg_qs:
            if t_end < min_ts or t_start > max_ts:
                continue
            lo = 0 if t_start <= min_ts else bis_l(b_ts, t_start)
            hi = m if t_end >= max_ts else bis_r(b_ts, t_end, lo)
            if lo >= hi:
                continue
            active_agg.append((q_idx, lo, hi))

    active = active_direct + active_agg
    if not active:
        return

    span_lo = min(a[1] for a in active)
    span_hi = max(a[2] for a in active)
    span_len = span_hi - span_lo
    total_span = 0
    for a in active:
        total_span += a[2] - a[1]

    if span_lo == 0 and span_hi == m:
        sub_idxs = idxs
    else:
        sub_idxs = idxs[span_lo:span_hi]
    b_lat = list(map(lat_list.__getitem__, sub_idxs))
    b_sz = list(map(sz_list.__getitem__, sub_idxs))
    if has_any_err:
        b_err = list(map(err_list.__getitem__, sub_idxs))
        if not any(b_err):
            b_err = None
    else:
        b_err = None

    # ---- Fast path 1: no prefix sums / no RMQ ----
    if total_span <= span_len or len(active) <= 2 or span_len <= 128:
        for q_idx, lo, hi in active_direct:
            lo -= span_lo
            hi -= span_lo
            ec = 0 if b_err is None else sum(b_err[lo:hi])
            query_results[q_idx] = (
                hi - lo,
                ec,
                sum(b_sz[lo:hi]),
                sum(b_lat[lo:hi]),
                max(b_lat[lo:hi]),
            )
        if active_agg:
            acc_cnt, acc_err, acc_sz, acc_lat, acc_max = acc
            for q_idx, lo, hi in active_agg:
                lo -= span_lo
                hi -= span_lo
                ec = 0 if b_err is None else sum(b_err[lo:hi])
                acc_cnt[q_idx] += hi - lo
                acc_err[q_idx] += ec
                acc_sz[q_idx] += sum(b_sz[lo:hi])
                acc_lat[q_idx] += sum(b_lat[lo:hi])
                ml = max(b_lat[lo:hi])
                if ml > acc_max[q_idx]:
                    acc_max[q_idx] = ml
        return

    # ---- Prefix sums ----
    pref_sz = list(accumulate(b_sz, initial=0))
    pref_lat = list(accumulate(b_lat, initial=0))
    pref_err = None if b_err is None else list(accumulate(b_err, initial=0))

    # ---- Fast path 2: prefix sums + direct C max ----
    if total_span <= span_len * 3 or span_len <= 512 or len(active) < 12:
        for q_idx, lo, hi in active_direct:
            lo -= span_lo
            hi -= span_lo
            ec = 0 if pref_err is None else (pref_err[hi] - pref_err[lo])
            query_results[q_idx] = (
                hi - lo,
                ec,
                pref_sz[hi] - pref_sz[lo],
                pref_lat[hi] - pref_lat[lo],
                max(b_lat[lo:hi]),
            )
        if active_agg:
            acc_cnt, acc_err, acc_sz, acc_lat, acc_max = acc
            for q_idx, lo, hi in active_agg:
                lo -= span_lo
                hi -= span_lo
                ec = 0 if pref_err is None else (pref_err[hi] - pref_err[lo])
                acc_cnt[q_idx] += hi - lo
                acc_err[q_idx] += ec
                acc_sz[q_idx] += pref_sz[hi] - pref_sz[lo]
                acc_lat[q_idx] += pref_lat[hi] - pref_lat[lo]
                ml = max(b_lat[lo:hi])
                if ml > acc_max[q_idx]:
                    acc_max[q_idx] = ml
        return

    # ---- Fast path 3: prefix sums + Block-128 Sparse Table RMQ ----
    st = _build_block_st(b_lat, span_len)
    for q_idx, lo, hi in active_direct:
        lo -= span_lo
        hi -= span_lo
        ec = 0 if pref_err is None else (pref_err[hi] - pref_err[lo])
        query_results[q_idx] = (
            hi - lo,
            ec,
            pref_sz[hi] - pref_sz[lo],
            pref_lat[hi] - pref_lat[lo],
            _rmq_max(b_lat, lo, hi, st),
        )
    if active_agg:
        acc_cnt, acc_err, acc_sz, acc_lat, acc_max = acc
        for q_idx, lo, hi in active_agg:
            lo -= span_lo
            hi -= span_lo
            ec = 0 if pref_err is None else (pref_err[hi] - pref_err[lo])
            acc_cnt[q_idx] += hi - lo
            acc_err[q_idx] += ec
            acc_sz[q_idx] += pref_sz[hi] - pref_sz[lo]
            acc_lat[q_idx] += pref_lat[hi] - pref_lat[lo]
            ml = _rmq_max(b_lat, lo, hi, st)
            if ml > acc_max[q_idx]:
                acc_max[q_idx] = ml


def _detect_bursts(errors_by_uid_raw, burst_threshold, burst_window_ms):
    if not errors_by_uid_raw:
        return []

    has_leading_zero = False
    for uid_b in errors_by_uid_raw:
        if len(uid_b) > 5 and uid_b[4] == 48:
            has_leading_zero = True
            break

    if not has_leading_zero:
        errors_by_uid = {}
        for uid_b, ts_list in errors_by_uid_raw.items():
            if len(ts_list) < burst_threshold:
                continue
            uid = int(uid_b[4:])
            prev = errors_by_uid.get(uid)
            if prev is None:
                errors_by_uid[uid] = ts_list
            else:
                prev.extend(ts_list)
    else:
        errors_by_uid = {}
        for uid_b, ts_list in errors_by_uid_raw.items():
            uid = int(uid_b[4:])
            prev = errors_by_uid.get(uid)
            if prev is None:
                errors_by_uid[uid] = ts_list
            else:
                prev.extend(ts_list)

    if burst_window_ms < 0:
        if burst_threshold <= 0:
            return [(uid, 0) for uid in sorted(errors_by_uid)]
        return []

    w = burst_window_ms
    init_best = burst_threshold - 1 if burst_threshold > 1 else 0
    burst_users = []
    for uid in sorted(errors_by_uid):
        ts = errors_by_uid[uid]
        n = len(ts)
        if n < burst_threshold:
            continue
        ts.sort()
        if ts[-1] - ts[0] <= w:
            burst_users.append((uid, n))
            continue
        if n >= 32 and burst_threshold > 1:
            b0 = burst_threshold - 1
            if not any(
                map(le, map(sub, islice(ts, b0, None), ts), repeat(w))
            ):
                continue
        best = init_best
        for i in range(best, n):
            ti = ts[i]
            if ti - ts[i - best] <= w:
                limit = ti - w
                best += 1
                while best <= i and ts[i - best] >= limit:
                    best += 1
        if best >= burst_threshold:
            burst_users.append((uid, best))
    return burst_users


def _fast_valid_lines(raw_log):
    """Count valid (non-blank, non-comment) lines with minimal byte scans."""
    n_ts = raw_log.count(b"\nts=") + (1 if raw_log.startswith(b"ts=") else 0)
    ends_nl = raw_log.endswith(b"\n")
    n_nl = raw_log.count(b"\n") + (0 if ends_nl else 1)
    if n_ts == n_nl:
        return n_ts
    if n_nl > n_ts:
        extra = n_nl - n_ts
        n_hash = raw_log.count(b"\n#") + (1 if raw_log.startswith(b"#") else 0)
        n_blank = raw_log.count(b"\n\n") + (1 if raw_log.startswith(b"\n") else 0)
        if n_hash + n_blank == extra:
            return n_ts
    return len(_VALID_LINE_START_RE.findall(raw_log))


def _bucket_by_dimension(col, key_to_id, n_buckets, valid_lines):
    """Pure-C single-dimension bucketing: returns list of index lists."""
    idxs = [[] for _ in range(n_buckets)]
    appends = [lst.append for lst in idxs]
    lookup = appends + [_NOOP]
    get_id = key_to_id.get
    get_l = lookup.__getitem__
    deque(
        map(
            call,
            map(get_l, map(get_id, col, repeat(n_buckets))),
            range(valid_lines),
        ),
        maxlen=0,
    )
    return idxs


def _analyze_rows(
    ts_list,
    svc_list,
    reg_list,
    lat_list,
    sz_list,
    err_list,
    has_any_err,
    queries_by_bucket,
    need_all,
    need_svcs,
    need_regs,
    need_pairs,
    query_results,
    num_q,
    valid_lines,
    pre_sorted=False,
):
    """Shared 2D-cell query engine over parsed columns."""
    if valid_lines == 0:
        return None

    active_svcs = sorted(need_svcs | {s for s, _ in need_pairs})
    active_regs = sorted(need_regs | {r for _, r in need_pairs})
    ns = len(active_svcs)
    nr = len(active_regs)
    stride = nr + 1
    grid_size = (ns + 1) * stride

    q_all = queries_by_bucket.get((b"", b""), ())
    q_svc_map = {s: queries_by_bucket[(s, b"")] for s in need_svcs}
    q_reg_map = {r: queries_by_bucket[(b"", r)] for r in need_regs}
    q_pair_map = {(s, r): queries_by_bucket[(s, r)] for s, r in need_pairs}
    q_svc_total = 0
    for q in q_svc_map.values():
        q_svc_total += len(q)
    q_reg_total = 0
    for q in q_reg_map.values():
        q_reg_total += len(q)
    q_all_total = len(q_all)

    use_cell_svc = (
        bool(need_svcs)
        and grid_size <= 2048
        and q_svc_total * (nr + 1) <= 8000
    )
    use_cell_reg = (
        bool(need_regs)
        and grid_size <= 2048
        and q_reg_total * (ns + 1) <= 8000
    )
    use_cell_all = need_all and grid_size <= 128 and q_all_total * grid_size <= 500
    need_global_bucket = need_all and not use_cell_all

    need_svc_col = bool(active_svcs)
    need_reg_col = bool(active_regs)

    is_sorted = pre_sorted
    if not is_sorted:
        if valid_lines <= 1 or all(map(le, ts_list, islice(ts_list, 1, None))):
            is_sorted = True

    sorted_idxs = False
    if need_global_bucket:
        if not is_sorted:
            order = sorted(range(valid_lines), key=ts_list.__getitem__)
            ts_list = list(map(ts_list.__getitem__, order))
            lat_list = list(map(lat_list.__getitem__, order))
            sz_list = list(map(sz_list.__getitem__, order))
            if has_any_err:
                err_list = list(map(err_list.__getitem__, order))
            if need_svc_col:
                svc_list = list(map(svc_list.__getitem__, order))
            if need_reg_col:
                reg_list = list(map(reg_list.__getitem__, order))
            del order
        sorted_idxs = True
        _run_bucket_queries(
            ts_list,
            err_list if has_any_err else None,
            sz_list,
            lat_list,
            q_all,
            query_results,
        )

    if ns == 0 and nr == 0:
        return None

    use_dim_svc_buckets = bool(need_svcs) and not use_cell_svc
    use_dim_reg_buckets = bool(need_regs) and not use_cell_reg

    cell_direct_qs = {}
    cell_agg_qs = {}
    cell_need_idxs = set()

    if need_pairs:
        s_index = {s: i for i, s in enumerate(active_svcs)}
        r_index = {r: j for j, r in enumerate(active_regs)}
        for (s, r), qs in q_pair_map.items():
            if not qs:
                continue
            cid = s_index[s] * stride + r_index[r]
            cell_direct_qs[cid] = qs
            cell_need_idxs.add(cid)

    dim_svc_idxs = None
    dim_svc_map = None
    if use_dim_svc_buckets:
        dim_svc_map = {s: idx for idx, s in enumerate(active_svcs)}
        dim_svc_idxs = _bucket_by_dimension(
            svc_list, dim_svc_map, ns, valid_lines
        )
    elif need_svcs and use_cell_svc:
        for i, s in enumerate(active_svcs):
            qs = q_svc_map.get(s)
            if not qs:
                continue
            base = i * stride
            for j in range(nr + 1):
                cid = base + j
                cell_agg_qs.setdefault(cid, []).append(qs)
                cell_need_idxs.add(cid)

    dim_reg_idxs = None
    dim_reg_map = None
    if use_dim_reg_buckets:
        dim_reg_map = {r: idx for idx, r in enumerate(active_regs)}
        dim_reg_idxs = _bucket_by_dimension(
            reg_list, dim_reg_map, nr, valid_lines
        )
    elif need_regs and use_cell_reg:
        for j, r in enumerate(active_regs):
            qs = q_reg_map.get(r)
            if not qs:
                continue
            for i in range(ns + 1):
                cid = i * stride + j
                cell_agg_qs.setdefault(cid, []).append(qs)
                cell_need_idxs.add(cid)

    if need_all and use_cell_all and q_all:
        for cid in range(grid_size):
            cell_agg_qs.setdefault(cid, []).append(q_all)
            cell_need_idxs.add(cid)

    cell_idxs = [None] * grid_size
    cell_appends = [None] * grid_size

    if cell_need_idxs and active_svcs and active_regs:
        for cid in cell_need_idxs:
            lst = []
            cell_idxs[cid] = lst
            cell_appends[cid] = lst.append
        s_to_base = {s: i * stride for i, s in enumerate(active_svcs)}
        r_to_off = {r: j for j, r in enumerate(active_regs)}
        other_s_base = ns * stride
        other_r_off = nr
        lookup = [None] * grid_size
        for cid in cell_need_idxs:
            lookup[cid] = cell_appends[cid]
        noop_local = _NOOP
        for k in range(grid_size):
            if lookup[k] is None:
                lookup[k] = noop_local
        get_l = lookup.__getitem__
        get_sb = s_to_base.get
        get_ro = r_to_off.get
        deque(
            map(
                call,
                map(
                    get_l,
                    map(
                        add,
                        map(get_sb, svc_list, repeat(other_s_base)),
                        map(get_ro, reg_list, repeat(other_r_off)),
                    ),
                ),
                range(valid_lines),
            ),
            maxlen=0,
        )
    elif cell_need_idxs and active_svcs and not active_regs:
        for cid in cell_need_idxs:
            lst = []
            cell_idxs[cid] = lst
            cell_appends[cid] = lst.append
        s_to_base = {s: i * stride for i, s in enumerate(active_svcs)}
        other_s_base = ns * stride
        lookup = [_NOOP] * grid_size
        for cid in cell_need_idxs:
            if cell_appends[cid] is not None:
                lookup[cid] = cell_appends[cid]
        get_l = lookup.__getitem__
        get_sb = s_to_base.get
        deque(
            map(
                call,
                map(get_l, map(get_sb, svc_list, repeat(other_s_base))),
                range(valid_lines),
            ),
            maxlen=0,
        )
    elif cell_need_idxs and active_regs and not active_svcs:
        for cid in cell_need_idxs:
            lst = []
            cell_idxs[cid] = lst
            cell_appends[cid] = lst.append
        r_to_off = {r: j for j, r in enumerate(active_regs)}
        other_r_off = nr
        lookup = [_NOOP] * grid_size
        for cid in cell_need_idxs:
            if cell_appends[cid] is not None:
                lookup[cid] = cell_appends[cid]
        get_l = lookup.__getitem__
        get_ro = r_to_off.get
        deque(
            map(
                call,
                map(get_l, map(get_ro, reg_list, repeat(other_r_off))),
                range(valid_lines),
            ),
            maxlen=0,
        )

    acc_needed = bool(cell_agg_qs)
    if acc_needed:
        acc_cnt = [0] * num_q
        acc_err = [0] * num_q
        acc_sz = [0] * num_q
        acc_lat = [0] * num_q
        acc_max = [0] * num_q
        acc = (acc_cnt, acc_err, acc_sz, acc_lat, acc_max)
    else:
        acc = None
        acc_cnt = None

    for cid in cell_need_idxs:
        idxs = cell_idxs[cid]
        if not idxs:
            continue
        dqs = cell_direct_qs.get(cid)
        aq_lists = cell_agg_qs.get(cid)
        agg_qs = None
        if aq_lists:
            agg_qs = []
            for qs in aq_lists:
                agg_qs.extend(qs)
        _materialize_and_query(
            idxs, ts_list, err_list, sz_list, lat_list, has_any_err,
            dqs, agg_qs, query_results, acc, sorted_idxs,
        )

    if acc_needed:
        for q_idx in range(num_q):
            c = acc_cnt[q_idx]
            if c:
                query_results[q_idx] = (
                    c,
                    acc_err[q_idx],
                    acc_sz[q_idx],
                    acc_lat[q_idx],
                    acc_max[q_idx],
                )

    if (dim_svc_idxs is None) and need_svcs and not use_cell_svc:
        dim_svc_map = {s: idx for idx, s in enumerate(active_svcs)}
        dim_svc_idxs = _bucket_by_dimension(
            svc_list, dim_svc_map, ns, valid_lines
        )
    if dim_svc_idxs is not None:
        for idx, s in enumerate(active_svcs):
            qs = q_svc_map.get(s)
            if not qs:
                continue
            idxs = dim_svc_idxs[idx]
            if idxs:
                _materialize_and_query(
                    idxs, ts_list, err_list, sz_list, lat_list, has_any_err,
                    qs, None, query_results, None, sorted_idxs,
                )
    if (dim_reg_idxs is None) and need_regs and not use_cell_reg:
        dim_reg_map = {r: idx for idx, r in enumerate(active_regs)}
        dim_reg_idxs = _bucket_by_dimension(
            reg_list, dim_reg_map, nr, valid_lines
        )
    if dim_reg_idxs is not None:
        for idx, r in enumerate(active_regs):
            qs = q_reg_map.get(r)
            if not qs:
                continue
            idxs = dim_reg_idxs[idx]
            if idxs:
                _materialize_and_query(
                    idxs, ts_list, err_list, sz_list, lat_list, has_any_err,
                    qs, None, query_results, None, sorted_idxs,
                )

    return None


def _run_path_b_queries(
    matched_lines,
    queries_by_bucket,
    query_results,
    num_q,
    need_svcs,
    need_regs,
    need_pairs,
    need_all,
    pre_sorted=False,
):
    """Parse matched lines in one batch and run the 2D-cell query engine."""
    if not matched_lines:
        return
    tokens = b"|".join(matched_lines).split(b"|")
    n_lines = len(matched_lines)
    if len(tokens) == n_lines * 7:
        try:
            ts_list = list(map(int, map(_SLICE3, islice(tokens, 0, None, 7))))
            lat_list = list(map(int, map(_SLICE4, islice(tokens, 4, None, 7))))
            sz_list = list(map(int, map(_SLICE3, islice(tokens, 6, None, 7))))
            svc_list = tokens[1::7]
            reg_list = tokens[2::7]
            st_list = tokens[5::7]
            try:
                err_list = list(map(_COMMON_ST_ERR.__getitem__, st_list))
            except KeyError:
                st_err_map = {
                    s: (1 if int(s[3:]) >= 500 else 0) for s in set(st_list)
                }
                err_list = list(map(st_err_map.__getitem__, st_list))
            has_any_err = any(err_list)
            del tokens, st_list
        except ValueError:
            ts_list = []
            svc_list = []
            reg_list = []
            lat_list = []
            sz_list = []
            err_list = []
    else:
        ts_list = []

    if not ts_list:
        ts_list = []
        svc_list = []
        reg_list = []
        lat_list = []
        sz_list = []
        err_list = []
        for ln in matched_lines:
            m = _LINE_BYTES_RE.match(ln)
            if not m:
                continue
            ts_list.append(int(m.group(1)))
            svc_list.append(b"svc=" + m.group(2))
            reg_list.append(b"reg=" + m.group(3))
            lat_list.append(int(m.group(5)))
            st_s = int(m.group(6))
            err_list.append(1 if st_s >= 500 else 0)
            sz_list.append(int(m.group(7)))
        has_any_err = any(err_list)

    valid_lines = len(ts_list)
    if valid_lines == 0:
        return

    _analyze_rows(
        ts_list,
        svc_list,
        reg_list,
        lat_list,
        sz_list,
        err_list,
        has_any_err,
        queries_by_bucket,
        need_all,
        need_svcs,
        need_regs,
        need_pairs,
        query_results,
        num_q,
        valid_lines,
        pre_sorted=pre_sorted,
    )


def _path_b_scan(raw_log, queries_by_bucket, vlines):
    """Single-pass whole-line collection for needle-pushdown Path B.

    Returns (matched_lines, abort). Lines are whole raw lines (CR stripped),
    with duplicate line-start offsets de-duplicated across search needles.
    """
    raw_len = len(raw_log)
    limit_hits = int(vlines * 0.45)
    raw_find = raw_log.find
    raw_rfind = raw_log.rfind

    # Build the search needles (one per queried bucket key). For a small
    # number of distinct keys, per-needle bytes.find is fastest; otherwise a
    # grouped regex scans the buffer in a single pass.
    needles = []
    for (svc_b, reg_b) in queries_by_bucket:
        if svc_b and reg_b:
            needles.append(b"|" + svc_b + b"|" + reg_b + b"|")
        elif svc_b:
            needles.append(b"|" + svc_b + b"|")
        else:
            needles.append(b"|" + reg_b + b"|")

    matched_lines = []
    append_ln = matched_lines.append
    seen_ls = set()

    def _collect(pos):
        if pos < 4:
            return False
        nl = raw_rfind(b"\n", 0, pos)
        ls = nl + 1
        if ls in seen_ls:
            return False
        c0 = raw_log[ls]
        if c0 == 35:
            return False
        if c0 == 116:
            if raw_log[ls : ls + 3] != b"ts=":
                return False
        elif c0 in (32, 9, 11, 12):
            p = ls
            while p < pos and raw_log[p] in (32, 9, 11, 12):
                p += 1
            if raw_log[p : p + 3] != b"ts=":
                return False
            ls = p
        else:
            return False
        if ls + 4 > pos:
            return False
        seen_ls.add(ls)
        le2 = raw_find(b"\n", pos)
        if le2 < 0:
            le2 = raw_len
        ln = raw_log[ls:le2]
        if ln.endswith(b"\r"):
            ln = ln[:-1]
        append_ln(ln)
        return len(matched_lines) > limit_hits

    if len(needles) == 1:
        # Single-needle fast path: no seen-offset set needed, inline the
        # whole-line collection to minimize per-hit overhead.
        needle = needles[0]
        nlen = len(needle)
        start = 0
        while True:
            pos = raw_find(needle, start)
            if pos < 0:
                break
            if pos >= 4:
                nl = raw_rfind(b"\n", 0, pos)
                ls = nl + 1
                if ls + 4 <= pos:
                    c0 = raw_log[ls]
                    ok = False
                    if c0 == 116:
                        ok = raw_log[ls : ls + 3] == b"ts="
                    elif c0 in (32, 9, 11, 12):
                        p = ls
                        while p < pos and raw_log[p] in (32, 9, 11, 12):
                            p += 1
                        if raw_log[p : p + 3] == b"ts=":
                            ls = p
                            ok = True
                    if ok:
                        le2 = raw_find(b"\n", pos)
                        if le2 < 0:
                            le2 = raw_len
                        ln = raw_log[ls:le2]
                        if ln.endswith(b"\r"):
                            ln = ln[:-1]
                        append_ln(ln)
                        if len(matched_lines) > limit_hits:
                            return matched_lines, True
            start = pos + nlen
        return matched_lines, False

    if len(needles) <= 3:
        for needle in needles:
            nlen = len(needle)
            start = 0
            while True:
                pos = raw_find(needle, start)
                if pos < 0:
                    break
                if _collect(pos):
                    return matched_lines, True
                start = pos + nlen
        return matched_lines, False

    # Grouped alternation regex: single C scan over the buffer.
    alt = b"|".join(re.escape(n) for n in needles)
    pat = re.compile(b"(?:" + alt + b")")
    for m in pat.finditer(raw_log):
        if _collect(m.start()):
            return matched_lines, True
    return matched_lines, False


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    num_q = len(range_queries)
    query_results = [(0, 0, 0, 0, 0)] * num_q
    if not raw_log:
        return {"query_results": query_results, "burst_users": [], "valid_lines": 0}

    # Stage 0: query pre-analysis & grouping
    queries_by_bucket = defaultdict(list)
    need_all = False
    need_svcs = set()
    need_regs = set()
    need_pairs = set()
    for q_idx, (t_start, t_end, q_svc, q_reg) in enumerate(range_queries):
        if t_start > t_end:
            continue
        svc_b = b"svc=" + q_svc.encode("utf-8") if q_svc else b""
        reg_b = b"reg=" + q_reg.encode("utf-8") if q_reg else b""
        key = (svc_b, reg_b)
        queries_by_bucket[key].append((q_idx, t_start, t_end))
        if not svc_b and not reg_b:
            need_all = True
        elif svc_b and not reg_b:
            need_svcs.add(svc_b)
        elif not svc_b and reg_b:
            need_regs.add(reg_b)
        else:
            need_pairs.add(key)

    is_ascii = raw_log.isascii()
    no_bare_cr = (b"\r" not in raw_log) or (
        raw_log.count(b"\r") == raw_log.count(b"\r\n")
    )
    can_fast_bytes = is_ascii and no_bare_cr

    # Path A: NO_QUERY_MODE
    if not queries_by_bucket and can_fast_bytes:
        valid_lines = _fast_valid_lines(raw_log)
        if valid_lines > 0:
            errors_by_uid_raw = _extract_errors_via_regex(raw_log)
            return {
                "query_results": query_results,
                "burst_users": _detect_bursts(
                    errors_by_uid_raw, burst_threshold, burst_window_ms
                ),
                "valid_lines": valid_lines,
            }
        return {
            "query_results": query_results,
            "burst_users": [],
            "valid_lines": 0,
        }

    # Path B: NEEDLE_PUSHDOWN_MODE
    if (
        can_fast_bytes
        and queries_by_bucket
        and not need_all
        and len(queries_by_bucket) <= 32
    ):
        vlines = _fast_valid_lines(raw_log)
        if vlines == 0:
            return {"query_results": query_results, "burst_users": [], "valid_lines": 0}
        raw_len = len(raw_log)
        # Three-point head/mid/tail sampling for selectivity estimation.
        sample_len = 49152
        if raw_len <= sample_len * 4:
            sample = raw_log
        else:
            mid = (raw_len // 2) & ~1
            sample = (
                raw_log[:sample_len]
                + raw_log[mid : mid + sample_len]
                + raw_log[raw_len - sample_len :]
            )
        est_lines = sample.count(b"\nts=") + (
            1 if sample.startswith(b"ts=") else 0
        )
        if est_lines <= 0:
            est_lines = 1
        total_est_hits = 0
        for (svc_b, reg_b) in queries_by_bucket:
            if svc_b and reg_b:
                needle = b"|" + svc_b + b"|" + reg_b + b"|"
            elif svc_b:
                needle = b"|" + svc_b + b"|"
            else:
                needle = b"|" + reg_b + b"|"
            total_est_hits += sample.count(needle)
        if total_est_hits * 5 <= est_lines * 2:
            matched_lines, abort = _path_b_scan(
                raw_log, queries_by_bucket, vlines
            )
            if abort:
                return _path_c(
                    raw_log,
                    queries_by_bucket,
                    need_all,
                    need_svcs,
                    need_regs,
                    need_pairs,
                    query_results,
                    num_q,
                    is_ascii,
                    can_fast_bytes,
                    vlines,
                    burst_threshold,
                    burst_window_ms,
                    _fast_valid_lines,
                )
            _run_path_b_queries(
                matched_lines,
                queries_by_bucket,
                query_results,
                num_q,
                need_svcs,
                need_regs,
                need_pairs,
                need_all,
            )
            errors_by_uid_raw = _extract_errors_via_regex(raw_log)
            burst_users = _detect_bursts(
                errors_by_uid_raw, burst_threshold, burst_window_ms
            )
            return {
                "query_results": query_results,
                "burst_users": burst_users,
                "valid_lines": vlines,
            }

    # Path C: FULL_SCAN_MODE
    return _path_c(
        raw_log,
        queries_by_bucket,
        need_all,
        need_svcs,
        need_regs,
        need_pairs,
        query_results,
        num_q,
        is_ascii,
        can_fast_bytes,
        None,
        burst_threshold,
        burst_window_ms,
        _fast_valid_lines,
    )


def _path_c(
    raw_log,
    queries_by_bucket,
    need_all,
    need_svcs,
    need_regs,
    need_pairs,
    query_results,
    num_q,
    is_ascii,
    can_fast_bytes,
    precomputed_vlines,
    burst_threshold,
    burst_window_ms,
    valid_lines_fn,
):
    # Stage 1: normalize buffer & clean lines
    if not is_ascii:
        text = raw_log.decode("utf-8")
        clean = []
        append_clean = clean.append
        for raw in text.splitlines():
            s = raw.strip()
            if s and not s.startswith("#"):
                append_clean(s.encode("utf-8"))
        if not clean:
            return {"query_results": query_results, "burst_users": [], "valid_lines": 0}
        buf = b"\n".join(clean)
        n_expected = len(clean)
        tokens = buf.replace(b"\n", b"|").split(b"|")
        token_ok = len(tokens) == n_expected * 7
    else:
        buf = raw_log
        cr_pos = buf.find(b"\r")
        if cr_pos >= 0:
            if buf.count(b"\r") == buf.count(b"\r\n"):
                buf = buf.replace(b"\r\n", b"\n")
            else:
                buf = buf.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
        first = buf[:1]
        last = buf[-1:]
        if first in _WS_SINGLE or last in _WS_SINGLE:
            buf = buf.strip(_WHITESPACE)
        if not buf:
            return {"query_results": query_results, "burst_users": [], "valid_lines": 0}

        # Ultra-fast path: the buffer starts (after leading comment/blank lines)
        # with a run of bare 'ts=' data lines spanning the rest of the buffer.
        # A single 1-byte replace + split tokenizes it; we validate line
        # alignment by checking the token count and every 7th token's prefix.
        p = 0 if buf.startswith(b"ts=") else buf.find(b"\nts=")
        if p < 0:
            return {"query_results": query_results, "burst_users": [], "valid_lines": 0}
        if p > 0:
            p += 1
        body = buf[p:]
        if body.endswith(b"\n"):
            body = body[:-1]
        tokens = body.replace(b"\n", b"|").split(b"|")
        n_tok = len(tokens)
        token_ok = False
        if n_tok % 7 == 0 and n_tok > 0:
            n_expected = n_tok // 7
            if all(map(methodcaller("startswith", b"ts="), islice(tokens, 0, None, 7))):
                token_ok = True

        if not token_ok:
            # General clean-line pass: handles indented ts lines, comments,
            # blank lines and whitespace mixed anywhere in the buffer.
            lines = buf.split(b"\n")
            rebuild = []
            append_ln = rebuild.append
            for ln in lines:
                if not ln:
                    continue
                c0 = ln[0]
                if c0 == 116:
                    append_ln(ln)
                elif c0 == 35:
                    continue
                else:
                    s = ln.strip()
                    if s and s[0] != 35:
                        append_ln(s)
            if not rebuild:
                return {"query_results": query_results, "burst_users": [], "valid_lines": 0}
            n_expected = len(rebuild)
            tokens = b"\n".join(rebuild).replace(b"\n", b"|").split(b"|")
            token_ok = len(tokens) == n_expected * 7

    if token_ok:
        try:
            ts_list = list(map(int, map(_SLICE3, islice(tokens, 0, None, 7))))
            lat_list = list(map(int, map(_SLICE4, islice(tokens, 4, None, 7))))
            sz_list = list(map(int, map(_SLICE3, islice(tokens, 6, None, 7))))
            svc_list = tokens[1::7]
            reg_list = tokens[2::7]
            st_list = tokens[5::7]
            try:
                err_list = list(map(_COMMON_ST_ERR.__getitem__, st_list))
            except KeyError:
                st_err_map = {
                    s: (1 if int(s[3:]) >= 500 else 0) for s in set(st_list)
                }
                err_list = list(map(st_err_map.__getitem__, st_list))
            has_any_err = any(err_list)
            if has_any_err:
                errors_by_uid_raw = _group_errors(
                    islice(tokens, 3, None, 7), ts_list, err_list
                )
            else:
                errors_by_uid_raw = {}
            parsed_fast = True
        except ValueError:
            parsed_fast = False
    else:
        parsed_fast = False

    if not parsed_fast:
        if is_ascii:
            clean_lines = []
            append_ln = clean_lines.append
            for ln in raw_log.split(b"\n"):
                if not ln:
                    continue
                c0 = ln[0]
                if c0 == 116:
                    append_ln(ln)
                elif c0 == 35:
                    continue
                else:
                    s = ln.strip()
                    if s and s[0] != 35:
                        append_ln(s)
            fallback_buf = b"\n".join(clean_lines) if clean_lines else b""
        else:
            fallback_buf = buf
        (
            ts_list,
            svc_list,
            reg_list,
            uid_list,
            lat_list,
            st_list,
            sz_list,
        ) = _fallback_parse(fallback_buf)
        valid_lines = len(ts_list)
        if valid_lines == 0:
            return {"query_results": query_results, "burst_users": [], "valid_lines": 0}
        try:
            err_list = list(map(_COMMON_ST_ERR.__getitem__, st_list))
        except KeyError:
            st_err_map = {
                s: (1 if int(s[3:]) >= 500 else 0) for s in set(st_list)
            }
            err_list = list(map(st_err_map.__getitem__, st_list))
        has_any_err = any(err_list)
        if has_any_err:
            errors_by_uid_raw = _group_errors(uid_list, ts_list, err_list)
        else:
            errors_by_uid_raw = {}
        del st_list, uid_list

    valid_lines = len(ts_list)
    if valid_lines == 0:
        return {"query_results": query_results, "burst_users": [], "valid_lines": 0}

    _analyze_rows(
        ts_list,
        svc_list,
        reg_list,
        lat_list,
        sz_list,
        err_list,
        has_any_err,
        queries_by_bucket,
        need_all,
        need_svcs,
        need_regs,
        need_pairs,
        query_results,
        num_q,
        valid_lines,
    )

    burst_users = _detect_bursts(
        errors_by_uid_raw, burst_threshold, burst_window_ms
    )

    return {
        "query_results": query_results,
        "burst_users": burst_users,
        "valid_lines": valid_lines,
    }
