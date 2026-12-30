"""Naive baseline implementation for o2_py_log_analytics."""

import re

_LINE_RE = re.compile(
    r"^ts=(\d+)\|svc=([^|]+)\|reg=([^|]+)\|uid=(\d+)\|lat=(\d+)\|st=(\d+)\|sz=(\d+)$"
)


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    """Straightforward regex decode + full scan per query + O(E^2) burst window."""
    text = raw_log.decode("utf-8")
    records = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        match = _LINE_RE.match(line)
        if not match:
            raise ValueError(f"Malformed log line: {line!r}")
        records.append(
            {
                "ts": int(match.group(1)),
                "svc": match.group(2),
                "reg": match.group(3),
                "uid": int(match.group(4)),
                "lat": int(match.group(5)),
                "st": int(match.group(6)),
                "sz": int(match.group(7)),
            }
        )

    query_results = []
    for t_start, t_end, q_svc, q_reg in range_queries:
        total_count = 0
        error_count = 0
        total_bytes = 0
        lat_sum = 0
        max_lat = 0
        for rec in records:
            ts = rec["ts"]
            if t_start <= ts <= t_end:
                if (not q_svc or rec["svc"] == q_svc) and (
                    not q_reg or rec["reg"] == q_reg
                ):
                    total_count += 1
                    if rec["st"] >= 500:
                        error_count += 1
                    total_bytes += rec["sz"]
                    lat = rec["lat"]
                    lat_sum += lat
                    if lat > max_lat:
                        max_lat = lat
        query_results.append(
            (total_count, error_count, total_bytes, lat_sum, max_lat)
        )

    errors_by_uid = {}
    for rec in records:
        if rec["st"] >= 500:
            errors_by_uid.setdefault(rec["uid"], []).append(rec["ts"])

    burst_users = []
    for uid in sorted(errors_by_uid):
        ts_list = errors_by_uid[uid]
        if len(ts_list) < burst_threshold:
            continue
        best = 0
        for t0 in ts_list:
            t1 = t0 + burst_window_ms
            cnt = 0
            for t in ts_list:
                if t0 <= t <= t1:
                    cnt += 1
            if cnt > best:
                best = cnt
        if best >= burst_threshold:
            burst_users.append((uid, best))

    return {
        "query_results": query_results,
        "burst_users": burst_users,
        "valid_lines": len(records),
    }
