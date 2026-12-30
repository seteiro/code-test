"""Optimized implementation for o2_py_log_analytics.

Design
------
* Parsing: the payload is flattened with one ``replace(b"\\n", b"|")`` and a
  single ``split(b"|")`` so every field lands on a fixed stride of 7.  Each
  column is then a cheap slice (``flat[k::7]``) and numeric coercion is a
  C-level ``map(int, map(slice, col))`` pipeline.  Lines that are blank or
  comments are detected and skipped; malformed lines raise ``ValueError`` to
  match the reference contract.  Unicode line separators trigger the exact
  ``splitlines()`` fallback.
* Global index: one stable sort by ``ts`` (Timsort on near-monotone input),
  prefix sums for count / error / bytes / lat_sum, and block RMQ for range
  maxima.
* Selectivity: total work over query timestamp spans decides between direct
  slice scans and predicate-grouped indexes.  Group buckets are built with
  ``enumerate`` list comprehensions over the small integer predicate arrays.
* Bursts: per-uid error timestamps are swept with two pointers after sorting.
"""

from bisect import bisect_left, bisect_right
from itertools import accumulate
from itertools import repeat
from operator import itemgetter, le


_SEP_TAB = (
    b"\x0b", b"\x0c", b"\x1c", b"\x1d", b"\x1e",
)

_BLOCK_SHIFT = 5
_BLOCK = 1 << _BLOCK_SHIFT


def _rmq(vals, size):
    if size <= 2 * _BLOCK:
        def small(lo, hi):
            return max(vals[lo:hi])
        return small
    bm = [max(vals[i:i + _BLOCK]) for i in range(0, size, _BLOCK)]
    nb = len(bm)
    sp = [bm]
    step = 1
    pl = nb
    while step * 2 <= nb:
        prev = sp[-1]
        lim = pl - step
        sp.append(list(map(max, prev[:lim], prev[step:])))
        pl = lim
        step <<= 1
    sh = _BLOCK_SHIFT

    def q(lo, hi):
        fb = lo >> sh
        lb = (hi - 1) >> sh
        if fb == lb:
            return max(vals[lo:hi])
        mv = max(vals[lo:(fb + 1) << sh])
        v = max(vals[lb << sh:hi])
        if v > mv:
            mv = v
        if lb > fb + 1:
            l2 = fb + 1
            r2 = lb
            k = (r2 - l2).bit_length() - 1
            st = 1 << k
            row = sp[k]
            a = row[l2]
            if a > mv:
                mv = a
            b = row[r2 - st]
            if b > mv:
                mv = b
        return mv

    return q


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    # ------------------------------------------------- predicate key encoding
    q_svc_map = {}
    q_reg_map = {}
    for q in range_queries:
        s_ = q[2]
        if s_:
            b_ = s_.encode()
            if b_ not in q_svc_map:
                q_svc_map[b_] = len(q_svc_map)
        r_ = q[3]
        if r_:
            b_ = r_.encode()
            if b_ not in q_reg_map:
                q_reg_map[b_] = len(q_reg_map)
    svc_get = q_svc_map.get
    reg_get = q_reg_map.get

    # ---------------------------------------------------------------- parsing
    # bytes.splitlines only splits on \r, \n, \v, \f, \x1c, \x1d, \x1e;
    # splitlines() on str additionally splits on \x85, U+2028, U+2029.  The
    # byte path is identical whenever the payload is ASCII and has none of the
    # byte separators, so only the non-ASCII / exotic separator case is
    # delegated to the decoded fallback.
    exotic = False
    if not raw_log.isascii():
        for s in _SEP_TAB:
            if s in raw_log:
                exotic = True
                break
        if not exotic:
            exotic = (
                b"\xc2\x85" in raw_log or b"\xe2\x80\xa8" in raw_log
                or b"\xe2\x80\xa9" in raw_log
            )
    else:
        # ASCII payloads can still contain the byte-level line separators
        # that ``bytes.splitlines`` honors (\x0b \x0c \x1c \x1d \x1e).
        if (b"\x1c" in raw_log or b"\x1d" in raw_log or b"\x1e" in raw_log
                or b"\x0b" in raw_log or b"\x0c" in raw_log):
            exotic = True
    if exotic:
        lines = raw_log.decode("utf-8").splitlines()
        flat = None
    else:
        lines = None
        flat = None

    ts_list = []
    sid_list = []
    rid_list = []
    lat_list = []
    sz_list = []
    err_list = []
    err_by_uid = {}

    if exotic:
        # Exact reference line splitting for exotic separators.
        int_ = int
        ts_ap = ts_list.append
        sid_ap = sid_list.append
        rid_ap = rid_list.append
        lat_ap = lat_list.append
        sz_ap = sz_list.append
        err_ap = err_list.append
        uget = err_by_uid.get
        for ln in lines:
            line = ln.encode()
            if not line:
                continue
            c0 = line[0]
            if c0 == 35:
                continue
            if c0 == 32 or c0 == 9:
                line = line.strip()
                if not line or line[0] == 35:
                    continue
            parts = line.split(b"|")
            if len(parts) != 7:
                raise ValueError("Malformed log line")
            a, b, c, d, e, f, g = parts
            ts = int_(a[3:])
            ts_ap(ts)
            sid_ap(svc_get(b[4:], -1))
            rid_ap(reg_get(c[4:], -1))
            lat_ap(int_(e[4:]))
            sz_ap(int_(g[3:]))
            if int_(f[3:]) >= 500:
                err_ap(1)
                uid = int_(d[4:])
                lst = uget(uid)
                if lst is None:
                    err_by_uid[uid] = [ts]
                else:
                    lst.append(ts)
            else:
                err_ap(0)
    else:
        # A payload without blank/comment lines and with every line terminated
        # (or not) is flattened at C speed: replace newlines with '|' and split
        # once.  When comments/blanks are mixed in we filter them out first and
        # still use the flattened fast parse; only genuinely malformed data via
        # the per-line path raises the exact ValueError.
        payload = raw_log
        if b"\r" in payload:
            payload = payload.replace(b"\r\n", b"\n").replace(b"\r", b"\n")
        lines_fast = payload.split(b"\n")
        if lines_fast and lines_fast[-1] == b"":
            lines_fast.pop()
        simple = bool(lines_fast) and b"" not in lines_fast
        if simple:
            heads = bytes(map(itemgetter(0), lines_fast))
            bad = len(lines_fast) - heads.count(116)
            if bad:
                simple = False
        body = payload
        if not simple:
            # Mixed blank/comment lines: drop the non-data lines (empty or
            # comment after optional leading whitespace) and re-flatten.
            data_lines = []
            for ln in lines_fast:
                if not ln:
                    continue
                if ln[0] == 35:
                    continue
                if ln[0] == 32 or ln[0] == 9:
                    ln = ln.strip()
                    if not ln or ln[0] == 35:
                        continue
                data_lines.append(ln)
            if data_lines and bytes(map(itemgetter(0), data_lines)).count(116) == len(data_lines):
                body = b"\n".join(data_lines)
                lines_fast = data_lines
                simple = True
        if simple:
            flat = body.replace(b"\n", b"|").split(b"|")
            if body.endswith(b"\n"):
                flat.pop()
            if len(flat) != 7 * len(lines_fast):
                # Some data line has the wrong field count: fall back to the
                # validating per-line path to raise the exact error.
                simple = False
        if simple:
            g3 = itemgetter(slice(3, None))
            g4 = itemgetter(slice(4, None))
            ts_col = flat[0::7]
            if ts_col[0][:3] != b"ts=":
                raise ValueError("Malformed log line")
            ts_list = list(map(int, map(g3, ts_col)))
            lat_list = list(map(int, map(g4, flat[4::7])))
            sz_list = list(map(int, map(g3, flat[6::7])))
            st_col = flat[5::7]
            if st_col[0][:3] != b"st=":
                raise ValueError("Malformed log line")
            err_list = [
                1 if (s >= b"st=500" if len(s) == 6 else int(s[3:]) >= 500)
                else 0
                for s in st_col
            ]
            svc_col = flat[1::7]
            reg_col = flat[2::7]
            svc_map = {b"svc=" + k: v for k, v in q_svc_map.items()}
            reg_map = {b"reg=" + k: v for k, v in q_reg_map.items()}
            sid_list = list(map(svc_map.get, svc_col, repeat(-1)))
            rid_list = list(map(reg_map.get, reg_col, repeat(-1)))
            if any(err_list):
                uid_col = flat[3::7]
                err_by_uid = {}
                uget = err_by_uid.get
                for i, e in enumerate(err_list):
                    if e:
                        uid = int(uid_col[i][4:])
                        lst = uget(uid)
                        if lst is None:
                            err_by_uid[uid] = [ts_list[i]]
                        else:
                            lst.append(ts_list[i])
        else:
            # Slow path: per-line split (validates malformed lines exactly).
            int_ = int
            ts_ap = ts_list.append
            sid_ap = sid_list.append
            rid_ap = rid_list.append
            lat_ap = lat_list.append
            sz_ap = sz_list.append
            err_ap = err_list.append
            uget = err_by_uid.get
            for line in lines_fast:
                if not line:
                    continue
                c0 = line[0]
                if c0 == 35:
                    continue
                if c0 == 32 or c0 == 9:
                    line = line.strip()
                    if not line or line[0] == 35:
                        continue
                parts = line.split(b"|")
                if len(parts) != 7:
                    raise ValueError("Malformed log line")
                a, b, c, d, e, f, g = parts
                ts = int_(a[3:])
                ts_ap(ts)
                sid_ap(svc_get(b[4:], -1))
                rid_ap(reg_get(c[4:], -1))
                lat_ap(int_(e[4:]))
                sz_ap(int_(g[3:]))
                if int_(f[3:]) >= 500:
                    err_ap(1)
                    uid = int_(d[4:])
                    lst = uget(uid)
                    if lst is None:
                        err_by_uid[uid] = [ts]
                    else:
                        lst.append(ts)
                else:
                    err_ap(0)

    n = len(ts_list)
    if n:
        if n > 1:
            order = sorted(range(n), key=ts_list.__getitem__)
            ig = itemgetter(*order)
            ts_s = list(ig(ts_list))
            err_s = list(ig(err_list))
            lat_s = list(ig(lat_list))
            sz_s = list(ig(sz_list))
            sid_s = list(ig(sid_list))
            rid_s = list(ig(rid_list))
        else:
            ts_s = ts_list
            err_s = err_list
            lat_s = lat_list
            sz_s = sz_list
            sid_s = sid_list
            rid_s = rid_list
        pre_err = list(accumulate(err_s, initial=0))
        pre_sz = list(accumulate(sz_s, initial=0))
        pre_lat = list(accumulate(lat_s, initial=0))
    else:
        ts_s = lat_s = sz_s = err_s = sid_s = rid_s = []
        pre_err = pre_sz = pre_lat = [0]

    # -------------------------------------------------------- resolve queries
    nq = len(range_queries)
    out = [(0, 0, 0, 0, 0)] * nq

    if n and nq:
        resolved = []
        total_span = 0
        for qi, (t0, t1, qs_, qr_) in enumerate(range_queries):
            if t0 > t1:
                continue
            lo = bisect_left(ts_s, t0)
            hi = bisect_right(ts_s, t1)
            if lo >= hi:
                continue
            resolved.append((lo, hi, qs_, qr_, qi))
            total_span += hi - lo

        if total_span <= 80000:
            for lo, hi, qs_, qr_, qi in resolved:
                s_key = qs_.encode() if qs_ else None
                r_key = qr_.encode() if qr_ else None
                cnt = 0
                ec = 0
                tb = 0
                ls = 0
                ml = 0
                if s_key is None:
                    if r_key is None:
                        for i in range(lo, hi):
                            cnt += 1
                            if err_s[i]:
                                ec += 1
                            tb += sz_s[i]
                            l2 = lat_s[i]
                            ls += l2
                            if l2 > ml:
                                ml = l2
                    else:
                        r_id = reg_get(r_key)
                        for i in range(lo, hi):
                            if rid_s[i] != r_id:
                                continue
                            cnt += 1
                            if err_s[i]:
                                ec += 1
                            tb += sz_s[i]
                            l2 = lat_s[i]
                            ls += l2
                            if l2 > ml:
                                ml = l2
                elif r_key is None:
                    s_id = svc_get(s_key)
                    for i in range(lo, hi):
                        if sid_s[i] != s_id:
                            continue
                        cnt += 1
                        if err_s[i]:
                            ec += 1
                        tb += sz_s[i]
                        l2 = lat_s[i]
                        ls += l2
                        if l2 > ml:
                            ml = l2
                else:
                    s_id = svc_get(s_key)
                    r_id = reg_get(r_key)
                    for i in range(lo, hi):
                        if sid_s[i] != s_id or rid_s[i] != r_id:
                            continue
                        cnt += 1
                        if err_s[i]:
                            ec += 1
                        tb += sz_s[i]
                        l2 = lat_s[i]
                        ls += l2
                        if l2 > ml:
                            ml = l2
                out[qi] = (cnt, ec, tb, ls, ml)
        else:
            whole = []
            g_svc = {}
            g_reg = {}
            g_sr = {}
            for lo, hi, qs_, qr_, qi in resolved:
                if qs_:
                    s_id = svc_get(qs_.encode())
                    if qr_:
                        r_id = reg_get(qr_.encode())
                        g_sr.setdefault((s_id, r_id), []).append((lo, hi, qi))
                    else:
                        g_svc.setdefault(s_id, []).append((lo, hi, qi))
                elif qr_:
                    g_reg.setdefault(reg_get(qr_.encode()), []).append(
                        (lo, hi, qi)
                    )
                else:
                    whole.append((lo, hi, qi))

            if whole:
                span_w = 0
                for lo, hi, qi in whole:
                    span_w += hi - lo
                if span_w <= 2048:
                    for lo, hi, qi in whole:
                        out[qi] = (
                            hi - lo,
                            pre_err[hi] - pre_err[lo],
                            pre_sz[hi] - pre_sz[lo],
                            pre_lat[hi] - pre_lat[lo],
                            max(lat_s[lo:hi]),
                        )
                else:
                    rq = _rmq(lat_s, n)
                    for lo, hi, qi in whole:
                        out[qi] = (
                            hi - lo,
                            pre_err[hi] - pre_err[lo],
                            pre_sz[hi] - pre_sz[lo],
                            pre_lat[hi] - pre_lat[lo],
                            max(lat_s[lo:hi]) if hi - lo < 96 else rq(lo, hi),
                        )

            # ------------------------------------------------- group indexes
            nsvc = len(g_svc)
            nreg = len(g_reg)
            nsr = len(g_sr)
            if nsvc or nreg or nsr:
                # Build one pass over the global arrays: assign each row to
                # the svc / reg / sr buckets it belongs to, emitting member
                # indices in ascending (already ts-sorted) order.
                svc_want = {}
                for k, qlist in g_svc.items():
                    svc_want[k] = qlist
                reg_want = {}
                for k, qlist in g_reg.items():
                    reg_want[k] = qlist
                sr_want = {}
                for k, qlist in g_sr.items():
                    sr_want[k] = qlist
                # Dense lookup tables indexed by the integer predicate ids.
                # Unwanted ids map to None; the sr table packs (svc, reg)
                # into one integer key to avoid per-row tuple allocation.
                n_svc_ids = len(q_svc_map)
                n_reg_ids = len(q_reg_map)
                sr_stride = n_reg_ids + 1
                # Slot 0 is the sentinel for rows whose value is -1 (unknown).
                svc_b = [None] * (n_svc_ids + 1)
                for k in svc_want:
                    svc_b[k + 1] = []
                reg_b = [None] * (n_reg_ids + 1)
                for k in reg_want:
                    reg_b[k + 1] = []
                sr_b = [None] * ((n_svc_ids + 1) * sr_stride)
                for (s, r) in sr_want:
                    sr_b[(s + 1) * sr_stride + r + 1] = []
                sid_l = sid_s
                rid_l = rid_s
                for i in range(n):
                    s = sid_l[i]
                    b = svc_b[s + 1]
                    if b is not None:
                        b.append(i)
                    r = rid_l[i]
                    b = reg_b[r + 1]
                    if b is not None:
                        b.append(i)
                    b = sr_b[(s + 1) * sr_stride + r + 1]
                    if b is not None:
                        b.append(i)

                def answer_group(idx, qlist):
                    m = len(idx)
                    if not m:
                        return
                    # idx holds global indices in ascending (ts-sorted) order;
                    # a global row range [lo, hi) maps to the slice of idx in
                    # that range via bisect on the index list itself, so no
                    # per-group timestamp list is needed.
                    lat_g = [lat_s[i] for i in idx]
                    pre_e = list(accumulate(map(err_s.__getitem__, idx),
                                            initial=0))
                    pre_szg = list(accumulate(map(sz_s.__getitem__, idx),
                                              initial=0))
                    pre_lg = list(accumulate(lat_g, initial=0))
                    gbounds = []
                    span = 0
                    for lo, hi, qi in qlist:
                        glo = bisect_left(idx, lo)
                        ghi = bisect_left(idx, hi)
                        if glo >= ghi:
                            continue
                        gbounds.append((glo, ghi, qi))
                        span += ghi - glo
                    if not gbounds:
                        return
                    if span <= 2048 or len(gbounds) * 8 < m:
                        for glo, ghi, qi in gbounds:
                            out[qi] = (
                                ghi - glo,
                                pre_e[ghi] - pre_e[glo],
                                pre_szg[ghi] - pre_szg[glo],
                                pre_lg[ghi] - pre_lg[glo],
                                max(lat_g[glo:ghi]),
                            )
                        return
                    rq = _rmq(lat_g, m)
                    for glo, ghi, qi in gbounds:
                        out[qi] = (
                            ghi - glo,
                            pre_e[ghi] - pre_e[glo],
                            pre_szg[ghi] - pre_szg[glo],
                            pre_lg[ghi] - pre_lg[glo],
                            max(lat_g[glo:ghi]) if ghi - glo < 96 else rq(glo, ghi),
                        )

                for s_id, qlist in svc_want.items():
                    idx = svc_b[s_id + 1]
                    if idx:
                        answer_group(idx, qlist)
                for r_id, qlist in reg_want.items():
                    idx = reg_b[r_id + 1]
                    if idx:
                        answer_group(idx, qlist)
                for (s_id, r_id), qlist in sr_want.items():
                    idx = sr_b[(s_id + 1) * sr_stride + r_id + 1]
                    if idx:
                        answer_group(idx, qlist)

    # --------------------------------------------------------------- bursts
    burst_users = []
    for uid, tlist in err_by_uid.items():
        m = len(tlist)
        if m < burst_threshold:
            continue
        tlist.sort()
        best = 0
        j = 0
        for i in range(m):
            limit = tlist[i] + burst_window_ms
            if j < i:
                j = i
            while j < m and tlist[j] <= limit:
                j += 1
            c = j - i
            if c > best:
                best = c
        if best >= burst_threshold:
            burst_users.append((uid, best))
    burst_users.sort()

    return {
        "query_results": out,
        "burst_users": burst_users,
        "valid_lines": n,
    }
