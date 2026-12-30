"""Optimized pure-Python implementation for o2_py_log_analytics."""

from bisect import bisect_left, bisect_right
from collections import defaultdict
from itertools import accumulate

_ST_500 = b"st=500"
_ZERO = (0, 0, 0, 0, 0)


def _build_rmq(lat_arr: list[int]) -> list[list[int]]:
    """Build block-64 Sparse Table for O(1) long-range maximum queries."""
    block_max = [max(lat_arr[i : i + 64]) for i in range(0, len(lat_arr), 64)]
    st = [block_max]
    prev = block_max
    step = 1
    nb = len(block_max)
    while step < nb:
        prev = [a if a >= b else b for a, b in zip(prev, prev[step:])]
        st.append(prev)
        step <<= 1
    return st


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    _int = int
    _bl = bisect_left
    _br = bisect_right

    # ------------------------------------------------------------------
    # 1. Pre-analyze queries: equivalence-class atoms & frequency table
    # ------------------------------------------------------------------
    prep_queries = []
    q_freq: dict[tuple[bytes | None, bytes | None], int] = {}
    svc_enc_cache: dict[str, bytes | None] = {"": None}
    reg_enc_cache: dict[str, bytes | None] = {"": None}
    queried_svcs: set[bytes] = set()
    queried_regs: set[bytes] = set()

    for t_start, t_end, q_svc, q_reg in range_queries:
        if t_start > t_end:
            prep_queries.append(None)
            continue
        try:
            sk = svc_enc_cache[q_svc]
        except KeyError:
            sk = svc_enc_cache[q_svc] = b"svc=" + q_svc.encode("utf-8")
        try:
            rk = reg_enc_cache[q_reg]
        except KeyError:
            rk = reg_enc_cache[q_reg] = b"reg=" + q_reg.encode("utf-8")
        if sk is not None:
            queried_svcs.add(sk)
        if rk is not None:
            queried_regs.add(rk)
        q_key = (sk, rk)
        prep_queries.append((t_start, t_end, q_key))
        q_freq[q_key] = q_freq.get(q_key, 0) + 1

    has_global = (None, None) in q_freq
    wildcard_svcs = {sk for (sk, rk) in q_freq if sk is not None and rk is None}
    wildcard_regs = {rk for (sk, rk) in q_freq if sk is None and rk is not None}

    # ------------------------------------------------------------------
    # 2. Single-pass byte scan -> equivalence-class atom buckets
    #    Zero per-line tuples: flat columns + packed (ts << bits) | row
    # ------------------------------------------------------------------
    lines = raw_log.splitlines()
    idx_bits = len(lines).bit_length() or 1
    idx_mask = (1 << idx_bits) - 1

    g_lat: list[int] = []
    g_sz: list[int] = []
    g_err: list[int] = []
    add_lat = g_lat.append
    add_sz = g_sz.append
    add_err = g_err.append

    atoms: dict[tuple[bytes | None, bytes | None], list[int]] = {}
    errors_by_uid: dict[bytes, list[int]] = defaultdict(list)

    # Two-level routing cache: route_cache[p1][p2] -> bound atom list.append or None
    route_cache: dict[bytes, dict[bytes, object]] = {}

    valid_lines = 0
    row_idx = 0
    qsvcs = queried_svcs
    qregs = queried_regs
    qfreq = q_freq
    wsvcs = wildcard_svcs
    wregs = wildcard_regs

    if has_global:
        # Full-collection mode: every valid line lands in exactly one atom
        for line in lines:
            if not line or line[0] != 116:
                line = line.strip()
                if not line or line[0] == 35:
                    continue
                if not line.startswith(b"ts="):
                    raise ValueError(f"Malformed log line: {line!r}")
            valid_lines += 1

            p0, p1, p2, p3, p4, p5, p6 = line.split(b"|")

            try:
                atom_append = route_cache[p1][p2]
            except KeyError:
                es = p1 if p1 in qsvcs else None
                er = p2 if p2 in qregs else None
                akey = (es, er)
                atom_list = atoms.get(akey)
                if atom_list is None:
                    atom_list = atoms[akey] = []
                atom_append = atom_list.append
                try:
                    route_cache[p1][p2] = atom_append
                except KeyError:
                    route_cache[p1] = {p2: atom_append}

            ts = _int(p0[3:])
            lat = _int(p4[4:])
            sz = _int(p6[3:])

            if len(p5) == 6:
                is_err = 1 if p5 >= _ST_500 else 0
            else:
                is_err = 1 if _int(p5[3:]) >= 500 else 0

            if is_err:
                errors_by_uid[p3].append(ts)

            add_lat(lat)
            add_sz(sz)
            add_err(is_err)
            atom_append((ts << idx_bits) | row_idx)
            row_idx += 1
    else:
        # Selective mode: skip unrelated lines before splitting the tail
        for line in lines:
            if not line or line[0] != 116:
                line = line.strip()
                if not line or line[0] == 35:
                    continue
                if not line.startswith(b"ts="):
                    raise ValueError(f"Malformed log line: {line!r}")
            valid_lines += 1

            p0, p1, p2, rest = line.split(b"|", 3)

            try:
                atom_append = route_cache[p1][p2]
            except KeyError:
                es = p1 if p1 in qsvcs else None
                er = p2 if p2 in qregs else None
                if (
                    (es is not None and es in wsvcs)
                    or (er is not None and er in wregs)
                    or (es is not None and er is not None and (es, er) in qfreq)
                ):
                    akey = (es, er)
                    atom_list = atoms.get(akey)
                    if atom_list is None:
                        atom_list = atoms[akey] = []
                    atom_append = atom_list.append
                else:
                    atom_append = None
                try:
                    route_cache[p1][p2] = atom_append
                except KeyError:
                    route_cache[p1] = {p2: atom_append}

            if atom_append is None:
                # Unrelated line: only error lines need ts for burst tracking
                i_st = rest.rfind(b"|st=")
                if rest[i_st + 4] < 53 and rest[i_st + 7] == 124:
                    # 3-digit status 000..499 followed by '|' -> not an error
                    continue
                p3, p4, p5, p6 = rest.split(b"|")
                if len(p5) == 6:
                    is_err = 1 if p5 >= _ST_500 else 0
                else:
                    is_err = 1 if _int(p5[3:]) >= 500 else 0
                if is_err:
                    errors_by_uid[p3].append(_int(p0[3:]))
                continue

            p3, p4, p5, p6 = rest.split(b"|")
            ts = _int(p0[3:])
            lat = _int(p4[4:])
            sz = _int(p6[3:])

            if len(p5) == 6:
                is_err = 1 if p5 >= _ST_500 else 0
            else:
                is_err = 1 if _int(p5[3:]) >= 500 else 0

            if is_err:
                errors_by_uid[p3].append(ts)

            add_lat(lat)
            add_sz(sz)
            add_err(is_err)
            atom_append((ts << idx_bits) | row_idx)
            row_idx += 1

    # ------------------------------------------------------------------
    # 3. Answer range queries via cost-driven execution plans
    # ------------------------------------------------------------------
    if valid_lines == 0:
        return {
            "query_results": [_ZERO] * len(range_queries),
            "burst_users": [],
            "valid_lines": 0,
        }

    atom_nonempty = {k: v for k, v in atoms.items() if v}

    # Map every query key to its non-empty contributing atom lists
    q_sources: dict[tuple[bytes | None, bytes | None], list[list[int]]] = {}
    atom_refcount: dict[tuple[bytes | None, bytes | None], int] = defaultdict(int)

    for q_key in q_freq:
        sk, rk = q_key
        if sk is not None and rk is not None:
            akey = (sk, rk)
            src = [atom_nonempty[akey]] if akey in atom_nonempty else []
            src_keys = [akey] if src else []
        elif sk is not None:
            src_keys = [k for k in atom_nonempty if k[0] == sk]
            src = [atom_nonempty[k] for k in src_keys]
        elif rk is not None:
            src_keys = [k for k in atom_nonempty if k[1] == rk]
            src = [atom_nonempty[k] for k in src_keys]
        else:
            src_keys = list(atom_nonempty)
            src = [atom_nonempty[k] for k in src_keys]
        q_sources[q_key] = src
        for k in src_keys:
            atom_refcount[k] += 1

    # Decide plan for each distinct query key
    # plans[q_key] = None | ("SINGLE_SCAN", packed) | ("INDEX", entry)
    #              | ("FANOUT", entries)
    plans: dict[tuple[bytes | None, bytes | None], object] = {}
    indexed_atoms: dict[int, list] = {}  # id(packed) -> index entry

    def _make_index(packed: list[int]) -> list:
        ts_arr = [v >> idx_bits for v in packed]
        idxs = [v & idx_mask for v in packed]
        lat_arr = [g_lat[i] for i in idxs]
        ps_lat = list(accumulate(lat_arr, initial=0))
        ps_sz = list(accumulate([g_sz[i] for i in idxs], initial=0))
        ps_err = list(accumulate([g_err[i] for i in idxs], initial=0))
        return [ts_arr, lat_arr, ps_err, ps_sz, ps_lat, None]

    def _get_index(packed: list[int]) -> list:
        entry = indexed_atoms.get(id(packed))
        if entry is None:
            packed.sort()
            entry = _make_index(packed)
            indexed_atoms[id(packed)] = entry
        return entry

    for q_key, src in q_sources.items():
        m = len(src)
        if m == 0:
            plans[q_key] = None
            continue
        if m == 1:
            packed = src[0]
            akey = None
            sk, rk = q_key
            if sk is not None and rk is not None:
                akey = (sk, rk)
            elif sk is not None:
                for k in atom_nonempty:
                    if k[0] == sk:
                        akey = k
                        break
            elif rk is not None:
                for k in atom_nonempty:
                    if k[1] == rk:
                        akey = k
                        break
            else:
                akey = next(iter(atom_nonempty))
            if q_freq[q_key] == 1 and atom_refcount.get(akey, 0) == 1:
                plans[q_key] = ("SINGLE_SCAN", packed)
            else:
                plans[q_key] = ("INDEX", _get_index(packed))
            continue

        total_rows = 0
        for a in src:
            total_rows += len(a)
        if q_freq[q_key] * (m - 1) * 8 > total_rows:
            merged: list[int] = []
            for a in src:
                if id(a) not in indexed_atoms:
                    a.sort()
                merged.extend(a)
            merged.sort()
            plans[q_key] = ("INDEX", _make_index(merged))
        else:
            plans[q_key] = ("FANOUT", [_get_index(a) for a in src])

    def _max_in_range(entry, lo: int, hi: int) -> int:
        if hi - lo <= 256:
            return max(entry[1][lo:hi])
        rmq_st = entry[5]
        if rmq_st is None:
            rmq_st = _build_rmq(entry[1])
            entry[5] = rmq_st
        b_lo = (lo + 63) >> 6
        b_hi = hi >> 6
        span = b_hi - b_lo
        k = span.bit_length() - 1
        row = rmq_st[k]
        m1 = row[b_lo]
        m2 = row[b_hi - (1 << k)]
        max_lat = m1 if m1 >= m2 else m2
        left_end = b_lo << 6
        if lo < left_end:
            ml = max(entry[1][lo:left_end])
            if ml > max_lat:
                max_lat = ml
        right_start = b_hi << 6
        if right_start < hi:
            mr = max(entry[1][right_start:hi])
            if mr > max_lat:
                max_lat = mr
        return max_lat

    query_results = []
    for pq in prep_queries:
        if pq is None:
            query_results.append(_ZERO)
            continue
        t_start, t_end, q_key = pq
        plan = plans[q_key]
        if plan is None:
            query_results.append(_ZERO)
            continue

        kind = plan[0]
        if kind == "SINGLE_SCAN":
            t_lo = t_start << idx_bits
            t_hi = (t_end + 1) << idx_bits
            total_count = 0
            error_count = 0
            total_bytes = 0
            lat_sum = 0
            max_lat = 0
            for v in plan[1]:
                if t_lo <= v < t_hi:
                    i = v & idx_mask
                    total_count += 1
                    error_count += g_err[i]
                    total_bytes += g_sz[i]
                    lat = g_lat[i]
                    lat_sum += lat
                    if lat > max_lat:
                        max_lat = lat
            if total_count == 0:
                query_results.append(_ZERO)
            else:
                query_results.append(
                    (total_count, error_count, total_bytes, lat_sum, max_lat)
                )
        elif kind == "INDEX":
            entry = plan[1]
            ts_arr = entry[0]
            lo = _bl(ts_arr, t_start)
            hi = _br(ts_arr, t_end, lo)
            if hi <= lo:
                query_results.append(_ZERO)
            else:
                query_results.append(
                    (
                        hi - lo,
                        entry[2][hi] - entry[2][lo],
                        entry[3][hi] - entry[3][lo],
                        entry[4][hi] - entry[4][lo],
                        _max_in_range(entry, lo, hi),
                    )
                )
        else:  # FANOUT
            total_count = 0
            error_count = 0
            total_bytes = 0
            lat_sum = 0
            max_lat = 0
            for entry in plan[1]:
                ts_arr = entry[0]
                lo = _bl(ts_arr, t_start)
                hi = _br(ts_arr, t_end, lo)
                if hi <= lo:
                    continue
                total_count += hi - lo
                error_count += entry[2][hi] - entry[2][lo]
                total_bytes += entry[3][hi] - entry[3][lo]
                lat_sum += entry[4][hi] - entry[4][lo]
                m_lat = _max_in_range(entry, lo, hi)
                if m_lat > max_lat:
                    max_lat = m_lat
            if total_count == 0:
                query_results.append(_ZERO)
            else:
                query_results.append(
                    (total_count, error_count, total_bytes, lat_sum, max_lat)
                )

    # ------------------------------------------------------------------
    # 4. O(E) non-shrinking sliding-window burst detection
    # ------------------------------------------------------------------
    burst_users = []
    if errors_by_uid:
        if any(len(k) > 5 and k[4] == 48 for k in errors_by_uid):
            merged_by_int: dict[int, list[int]] = {}
            for k, ts_list in errors_by_uid.items():
                uid_int = _int(k[4:])
                existing = merged_by_int.get(uid_int)
                if existing is None:
                    merged_by_int[uid_int] = ts_list
                else:
                    existing.extend(ts_list)
            uid_items = list(merged_by_int.items())
            keys_are_int = True
        else:
            uid_items = list(errors_by_uid.items())
            keys_are_int = False

        for raw_uid, ts_list in uid_items:
            n = len(ts_list)
            if n < burst_threshold:
                continue
            if burst_window_ms < 0:
                best = 0
            else:
                ts_list.sort()
                if ts_list[-1] - ts_list[0] <= burst_window_ms:
                    best = n
                else:
                    left = 0
                    limit = ts_list[0] + burst_window_ms
                    for t in ts_list:
                        if t > limit:
                            left += 1
                            limit = ts_list[left] + burst_window_ms
                    best = n - left
            if best >= burst_threshold:
                uid_val = raw_uid if keys_are_int else _int(raw_uid[4:])
                burst_users.append((uid_val, best))

        burst_users.sort()

    return {
        "query_results": query_results,
        "burst_users": burst_users,
        "valid_lines": valid_lines,
    }
