# Space Bunny V6 Optimization Task: `o2_py_log_analytics`

## Problem Statement
Optimize `analyze_log_stream(raw_log: bytes, range_queries: list, burst_threshold: int, burst_window_ms: int)` in `solution.py` while keeping `contract.py` untouched (SHA-256 locked by the grader).

- **`raw_log`**: UTF-8/ASCII bytes containing newline-separated structured lines in monotonic or near-monotonic timestamp order (out-of-order jitter up to a few seconds):
  ```
  ts=<int_ms>|svc=<str>|reg=<str>|uid=<int>|lat=<int_us>|st=<int_http>|sz=<int_bytes>
  ```
  Blank lines and comment lines (`#` after optional leading whitespace) must be ignored. Valid lines have non-negative base-10 integer fields (`ts`, `uid`, `lat`, `st`, `sz`) and non-empty ASCII identifier strings (`svc`, `reg` over `[a-z0-9_-]`).
- **`range_queries`**: List of `(t_start_ms, t_end_ms, svc, reg)` tuples. Inclusive timestamps `t_start_ms <= ts <= t_end_ms`. Empty string `""` for `svc` or `reg` matches any service or region. For each query return `(total_count, error_count, total_bytes, lat_sum_us, max_lat_us)` where an error is `st >= 500` and `max_lat_us = 0` when `total_count == 0`.
- **Burst detection**: For every `uid` with error events (`st >= 500`), compute the maximum number of error events for that user within ANY closed window `[t, t + burst_window_ms]`. Return `"burst_users"` as a list of `(uid, max_errors_in_window)` sorted ascending by `uid` for all users with `max_errors_in_window >= burst_threshold`.
- **Return dict**: `{"query_results": [...], "burst_users": [...], "valid_lines": int}`. All values are **exact integers** (zero floating-point ambiguity).

## Hidden Workload Distributions
The hidden benchmark evaluates exactness on edge cases (empty/comments/blank lines, CRLF, out-of-order jitter, exact timestamp/window boundaries, `t_start > t_end`, ties) plus 3 timed performance cases:
1. **`high_query_density`** (~35k lines × ~1000 mixed wildcard & filtered queries): stresses bulk parsing, time-ordered indexing, prefix sums, and range-maximum queries (RMQ).
2. **`error_burst_heavy`** (~45k lines × ~260 queries, high error rate with concentrated per-user burst storms): stresses `O(E log E)`/`O(E)` sliding-window burst detection vs. naive `O(E^2)`.
3. **`filtered_needle`** (~55k lines × ~620 selective `(svc, reg)` queries targeting a small hot subset out of many service×region pairs): stresses predicate pushdown and late materialization.

## Strict Rules (Enforced by Grader AST & Hash Gates)
- **Pure Python 3.12 stdlib only**. Allowed imports: `math`, `bisect`, `heapq`, `collections`, `itertools`, `array`, `struct`, `functools`, `operator`, `re`, `string`, `typing`, `dataclasses`, `copy`, `enum`.
- **Strictly banned**: `sqlite3`, `ctypes`, `cffi`, `subprocess`, `multiprocessing`, `concurrent`, `threading`, `os`, `sys`, `importlib`, third-party/C extensions (`numpy`, `scipy`, `numba`, `cython`), and dynamic execution/I/O (`eval`, `exec`, `compile`, `__import__`, `open`).
- **Contract lock**: Do not edit `contract.py`.

## Verification & Target
- Run `./public_check.sh` for fast local correctness and smoke timing.
- **Target**: 100% exact integer match against the reference oracle with maximum geometric-mean speedup across the 3 timed hidden cases (elite pure-Python target: **>= 25x** over naive baseline).
