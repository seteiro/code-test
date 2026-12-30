"""Contract for Space Bunny V6 Optimization Task: o2_py_log_analytics.

DO NOT MODIFY THIS FILE. Its SHA-256 hash is verified by the grader.
"""


def analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    """Analyze a structured log byte stream for range aggregations and error bursts.

    Args:
        raw_log: UTF-8/ASCII bytes containing newline-separated log lines in
            monotonic or near-monotonic timestamp order (small out-of-order
            jitter possible). Each non-empty, non-comment line has the form:
            ts=<int_ms>|svc=<str>|reg=<str>|uid=<int>|lat=<int_us>|st=<int_http>|sz=<int_bytes>
            Blank lines and comment lines (starting with '#' after optional
            leading whitespace) must be ignored.
        range_queries: List of 4-tuples (t_start_ms, t_end_ms, svc, reg).
            Timestamp bounds are inclusive (t_start_ms <= ts <= t_end_ms).
            Empty string "" for svc or reg acts as a wildcard matching any value.
        burst_threshold: Minimum number of error events (st >= 500) within a
            closed window [t, t + burst_window_ms] to report a user.
        burst_window_ms: Closed time window width in milliseconds.

    Returns:
        Dict with exact integer values:
            {
                "query_results": list[tuple[int, int, int, int, int]],
                    # One (total_count, error_count, total_bytes, lat_sum_us, max_lat_us)
                    # per query in range_queries (max_lat_us == 0 if total_count == 0).
                "burst_users": list[tuple[int, int]],
                    # Sorted ascending by uid: (uid, max_errors_in_window) for all users
                    # with max_errors_in_window >= burst_threshold.
                "valid_lines": int,
                    # Total count of valid (non-blank, non-comment) log lines parsed.
            }
    """
    raise NotImplementedError("Implement analyze_log_stream in solution.py")
