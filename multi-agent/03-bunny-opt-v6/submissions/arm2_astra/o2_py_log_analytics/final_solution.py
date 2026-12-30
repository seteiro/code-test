"""Round 3: query-driven selective parsing, shared event objects, adaptive scatter.

Architecture:
  * One global sort of shared event tuples (ts, err_list, size, lat, targets).
  * Per-group columnar buffers filled once from the sorted events (no repeated
    per-column Python writes beyond the single materialization pass).
  * Endpoint compression + sparse-table RMQ for heavy aggregation workloads.
  * Adaptive query distribution for wildcard groups: when a wildcard group has
    few queries relative to the number of exact buckets, its queries are
    scattered over the exact buckets instead of materializing a dense index.
  * UID cache so repeated UID strings are converted to ints once.
"""

from bisect import bisect_left
from collections import defaultdict
from operator import itemgetter

ZERO = (0, 0, 0, 0, 0)


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    results = [ZERO] * len(range_queries)
    groups = {}
    has_wildcard = False

    for qi, (start, end, svc, reg) in enumerate(range_queries):
        if start > end:
            continue
        svc_token = ("svc=" + svc) if svc else ""
        reg_token = ("reg=" + reg) if reg else ""
        if not svc_token or not reg_token:
            has_wildcard = True
        key = (svc_token, reg_token)
        g = groups.get(key)
        if g is None:
            # [min_start, max_end, times, flags, sizes, lats, jobs, n_ev]
            groups[key] = [start, end, [], [], [], [], [(qi, start, end)], 0]
        else:
            if start < g[0]:
                g[0] = start
            if end > g[1]:
                g[1] = end
            g[6].append((qi, start, end))

    exact_routes = {}
    if not has_wildcard:
        for key, g in groups.items():
            exact_routes[key] = (g[0], g[1], (g,))

    routes = {}
    errors = defaultdict(list)
    events = []
    valid_lines = 0
    append_event = events.append
    exact_get = exact_routes.get
    routes_get = routes.get
    groups_get = groups.get
    uid_cache = {}
    uid_cache_get = uid_cache.get

    for raw_line in raw_log.decode("utf-8").splitlines():
        line = raw_line.strip()
        if not line or line[0] == "#":
            continue

        tf, s, r, uf, lf, sf, zf = line.split("|")
        valid_lines += 1

        if has_wildcard:
            key = (s, r)
            route = routes_get(key)
            if route is None:
                targets = []
                min_start = None
                max_end = None
                for gkey in ((s, r), (s, ""), ("", r), ("", "")):
                    g = groups_get(gkey)
                    if g is not None:
                        targets.append(g)
                        if min_start is None or g[0] < min_start:
                            min_start = g[0]
                        if max_end is None or g[1] > max_end:
                            max_end = g[1]
                if targets:
                    route = (min_start, max_end, tuple(targets))
                else:
                    route = (0, 0, ())
                routes[key] = route
        else:
            route = exact_get((s, r))

        if len(sf) == 6 and sf.isascii():
            is_error = sf >= "st=500"
        else:
            is_error = int(sf[3:]) >= 500

        if route is None or not route[2]:
            if not is_error:
                continue
            ts = int(tf[3:])
            err_list = uid_cache_get(uf)
            if err_list is None:
                err_list = errors[int(uf[4:])]
                uid_cache[uf] = err_list
            append_event((ts, err_list, 0, 0, ()))
            continue

        min_start, max_end, targets = route
        ts = int(tf[3:])
        err_list = None
        if is_error:
            err_list = uid_cache_get(uf)
            if err_list is None:
                err_list = errors[int(uf[4:])]
                uid_cache[uf] = err_list

        if min_start <= ts <= max_end:
            append_event((ts, err_list, int(zf[3:]), int(lf[4:]), targets))
        elif is_error:
            append_event((ts, err_list, 0, 0, ()))

    events.sort(key=itemgetter(0))

    # Single materialization pass from sorted shared events into per-group columns.
    for ts, err_list, size, lat, targets in events:
        flag = 1 if err_list is not None else 0
        if flag:
            err_list.append(ts)
        for g in targets:
            g[2].append(ts)
            g[3].append(flag)
            g[4].append(size)
            g[5].append(lat)

    del events

    # ---- Adaptive distribution for wildcard groups ----
    exact_gkeys = [k for k in groups if k[0] and k[1]]
    wild_gkeys = [k for k in groups if not (k[0] and k[1])]
    scatter = set()
    if has_wildcard and exact_gkeys:
        for k in wild_gkeys:
            g = groups[k]
            s_tok, r_tok = k
            q = len(g[6])
            n_ev = len(g[2])
            if s_tok and not r_tok:
                kk = len({ek[1] for ek in exact_gkeys})
                keys = [ek for ek in exact_gkeys if ek[0] == s_tok]
            elif not s_tok and r_tok:
                kk = len({ek[0] for ek in exact_gkeys})
                keys = [ek for ek in exact_gkeys if ek[1] == r_tok]
            else:
                kk = len(exact_gkeys)
                keys = exact_gkeys
            if kk >= 1 and 64 * q * (kk - 1) <= n_ev:
                # Only scatter when exact buckets cover every matched event.
                covered = 0
                for ek in keys:
                    covered += len(groups[ek][2])
                if covered == n_ev:
                    scatter.add(k)

    # Aggregation for materialized groups (skip distributed wildcard groups).
    for gk, g in groups.items():
        if gk in scatter:
            continue
        times, flags, sizes, lats, jobs = g[2], g[3], g[4], g[5], g[6]
        if not times:
            continue

        hits = []
        work = 0
        for qi, start, end in jobs:
            left = bisect_left(times, start)
            right = bisect_left(times, end + 1, left)
            if left < right:
                hits.append((qi, left, right))
                work += right - left

        if not hits:
            continue

        if work <= 2 * len(times) + 64 * len(hits):
            for qi, l, r in hits:
                v = lats[l:r]
                results[qi] = (
                    r - l,
                    sum(flags[l:r]),
                    sum(sizes[l:r]),
                    sum(v),
                    max(v),
                )
            continue

        cuts = sorted({x for _, l, r in hits for x in (l, r)})
        position = {x: i for i, x in enumerate(cuts)}

        pe = [0]
        pz = [0]
        pl = [0]
        mx = []
        for a, b in zip(cuts, cuts[1:]):
            v = lats[a:b]
            pe.append(pe[-1] + sum(flags[a:b]))
            pz.append(pz[-1] + sum(sizes[a:b]))
            pl.append(pl[-1] + sum(v))
            mx.append(max(v))

        levels = [mx]
        step = 1
        while 2 * step <= len(mx):
            prev = levels[-1]
            levels.append(list(map(max, prev, prev[step:])))
            step <<= 1

        for qi, l, r in hits:
            a = position[l]
            b = position[r]
            k = (b - a).bit_length() - 1
            level = levels[k]
            results[qi] = (
                r - l,
                pe[b] - pe[a],
                pz[b] - pz[a],
                pl[b] - pl[a],
                max(level[a], level[b - (1 << k)]),
            )

    # Scatter aggregate for distributed wildcard groups.
    if scatter:
        for k in scatter:
            g = groups[k]
            s_tok, r_tok = k
            if s_tok and not r_tok:
                keys = [ek for ek in exact_gkeys if ek[0] == s_tok]
            elif not s_tok and r_tok:
                keys = [ek for ek in exact_gkeys if ek[1] == r_tok]
            else:
                keys = exact_gkeys
            acts = [groups[ek] for ek in keys]
            for qi, start, end in g[6]:
                cnt = errc = bsum = lsum = lmax = 0
                for ag in acts:
                    times, flags, sizes, lats = ag[2], ag[3], ag[4], ag[5]
                    if not times:
                        continue
                    left = bisect_left(times, start)
                    right = bisect_left(times, end + 1, left)
                    if left >= right:
                        continue
                    cnt += right - left
                    errc += sum(flags[left:right])
                    bsum += sum(sizes[left:right])
                    v = lats[left:right]
                    lsum += sum(v)
                    m = max(v)
                    if m > lmax:
                        lmax = m
                results[qi] = (cnt, errc, bsum, lsum, lmax)

    # Burst detection: one comparison per error event.
    burst_users = []
    for uid, times in errors.items():
        n = len(times)
        if n < burst_threshold:
            continue
        if times[-1] - times[0] <= burst_window_ms:
            best = n
        else:
            best = 0
            for j, t in enumerate(times):
                if t - times[j - best] <= burst_window_ms:
                    best += 1
        if best >= burst_threshold:
            burst_users.append((uid, best))
    burst_users.sort()

    return {
        "query_results": results,
        "burst_users": burst_users,
        "valid_lines": valid_lines,
    }
