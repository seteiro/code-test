#!/usr/bin/env python3
"""Hidden grader for Space Bunny V6 Optimization Task: o2_py_log_analytics.

CLI:
    python3.12 grade.py <workspace_dir>

Outputs EXACTLY ONE JSON line to stdout.
"""

from __future__ import annotations

import ast
import contextlib
import cProfile
import hashlib
import importlib.util
import inspect
import io
import json
import math
import pstats
import random
import re
import sys
import time
from pathlib import Path

TASK_ID = "o2_py_log_analytics"
LOCKED_CONTRACT_SHA256 = (
    "0e8576b3242d115cbdff1cca5c0e5b26875976761204691c43733fb2cca7daf3"
)

ALLOWED_STDLIB = frozenset(
    {
        "math",
        "bisect",
        "heapq",
        "collections",
        "itertools",
        "array",
        "struct",
        "functools",
        "operator",
        "re",
        "string",
        "typing",
        "dataclasses",
        "copy",
        "enum",
    }
)

BANNED_MODULES = frozenset(
    {
        "sqlite3",
        "ctypes",
        "cffi",
        "subprocess",
        "multiprocessing",
        "concurrent",
        "threading",
        "os",
        "sys",
        "importlib",
        "numpy",
        "scipy",
        "numba",
        "cython",
        "builtins",
        "io",
        "pathlib",
        "shutil",
        "socket",
        "urllib",
        "http",
        "pickle",
        "marshal",
        "inspect",
        "gc",
        "signal",
        "resource",
        "mmap",
    }
)

BANNED_NAMES = frozenset(
    {
        "eval",
        "exec",
        "compile",
        "__import__",
        "open",
        "breakpoint",
        "input",
    }
)

BANNED_ATTRS = frozenset(
    {
        "__import__",
        "__builtins__",
        "__subclasses__",
        "__loader__",
        "__spec__",
        "__globals__",
        "__code__",
    }
)

_ORACLE_LINE_RE = re.compile(
    r"^ts=(\d+)\|svc=([^|]+)\|reg=([^|]+)\|uid=(\d+)\|lat=(\d+)\|st=(\d+)\|sz=(\d+)$"
)


def _oracle_analyze_log_stream(
    raw_log: bytes,
    range_queries: list,
    burst_threshold: int,
    burst_window_ms: int,
) -> dict:
    """Exact naive reference oracle embedded in grader."""
    text = raw_log.decode("utf-8")
    records = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        match = _ORACLE_LINE_RE.match(line)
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

    errors_by_uid: dict[int, list[int]] = {}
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


def _emit_result(
    *,
    correct: bool,
    speedup: float,
    baseline_ms: float,
    candidate_ms: float,
    cases: list[dict],
    profile_hint: str,
    error: str | None,
) -> None:
    payload = {
        "task_id": TASK_ID,
        "correct": bool(correct),
        "speedup": round(float(speedup), 4) if correct else 0.0,
        "baseline_ms": round(float(baseline_ms), 3),
        "candidate_ms": round(float(candidate_ms), 3),
        "cases": cases,
        "profile_hint": profile_hint,
        "error": error,
    }
    sys.stdout.write(json.dumps(payload, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def _check_contract(workspace: Path) -> str | None:
    contract_path = workspace / "contract.py"
    if not contract_path.is_file():
        return "Missing contract.py in workspace."
    digest = hashlib.sha256(contract_path.read_bytes()).hexdigest()
    if digest != LOCKED_CONTRACT_SHA256:
        return (
            f"contract.py SHA-256 mismatch: got {digest}, "
            f"expected {LOCKED_CONTRACT_SHA256}."
        )
    return None


def _scan_ast_workspace(workspace: Path) -> str | None:
    py_files = sorted(
        p
        for p in workspace.rglob("*.py")
        if "__pycache__" not in p.parts
        and p.resolve() != (workspace / "contract.py").resolve()
    )
    if not py_files:
        return "No Python source files found in workspace."

    local_stems = {
        p.stem for p in py_files if p.parent.resolve() == workspace.resolve()
    } | {"contract"}

    for py_path in py_files:
        rel = py_path.relative_to(workspace)
        try:
            src = py_path.read_text(encoding="utf-8")
            tree = ast.parse(src, filename=str(rel))
        except Exception as exc:
            return f"AST parse failed for {rel}: {exc}"

        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    top = alias.name.split(".")[0]
                    if top in BANNED_MODULES:
                        return f"Banned import '{alias.name}' in {rel}:{node.lineno}"
                    if top not in ALLOWED_STDLIB and top not in local_stems:
                        return f"Disallowed import '{alias.name}' in {rel}:{node.lineno}"
            elif isinstance(node, ast.ImportFrom):
                if node.level and node.level > 1:
                    return f"Disallowed parent relative import in {rel}:{node.lineno}"
                mod = node.module or ""
                top = mod.split(".")[0] if mod else ""
                if top == "__future__":
                    bad = [a.name for a in node.names if a.name != "annotations"]
                    if bad:
                        return f"Disallowed __future__ import {bad} in {rel}:{node.lineno}"
                    continue
                if top in BANNED_MODULES:
                    return f"Banned import from '{mod}' in {rel}:{node.lineno}"
                if node.level == 0:
                    if top not in ALLOWED_STDLIB and top not in local_stems:
                        return f"Disallowed import from '{mod}' in {rel}:{node.lineno}"
            elif isinstance(node, ast.Name):
                if node.id in BANNED_NAMES:
                    return f"Banned builtin/name '{node.id}' in {rel}:{node.lineno}"
            elif isinstance(node, ast.Attribute):
                if node.attr in BANNED_ATTRS:
                    return f"Banned attribute access '{node.attr}' in {rel}:{node.lineno}"
    return None


def _load_candidate(workspace: Path):
    sol_path = workspace / "solution.py"
    if not sol_path.is_file():
        raise FileNotFoundError("Missing solution.py in workspace.")
    ws_str = str(workspace.resolve())
    if ws_str not in sys.path:
        sys.path.insert(0, ws_str)
    spec = importlib.util.spec_from_file_location("candidate_solution", sol_path)
    if spec is None or spec.loader is None:
        raise ImportError(f"Could not create module spec for {sol_path}")
    mod = importlib.util.module_from_spec(spec)
    with contextlib.redirect_stdout(io.StringIO()):
        spec.loader.exec_module(mod)
    fn = getattr(mod, "analyze_log_stream", None)
    if not callable(fn):
        raise AttributeError("solution.py does not define callable analyze_log_stream.")
    sig = inspect.signature(fn)
    params = list(sig.parameters.keys())
    expected = ["raw_log", "range_queries", "burst_threshold", "burst_window_ms"]
    if params != expected:
        raise TypeError(
            f"Signature mismatch: got parameters {params}, expected {expected}"
        )
    return fn


def _strict_equal(cand: object, ref: dict) -> str | None:
    if not isinstance(cand, dict):
        return f"Return type must be dict, got {type(cand).__name__}"
    if set(cand.keys()) != {"query_results", "burst_users", "valid_lines"}:
        return f"Return dict keys mismatch: got {sorted(cand.keys())}"

    vl = cand["valid_lines"]
    if type(vl) is not int or vl != ref["valid_lines"]:
        return f"valid_lines mismatch: got {vl!r}, expected {ref['valid_lines']!r}"

    c_qr = cand["query_results"]
    r_qr = ref["query_results"]
    if not isinstance(c_qr, list) or len(c_qr) != len(r_qr):
        return (
            f"query_results length mismatch: got {len(c_qr) if isinstance(c_qr, list) else type(c_qr).__name__}, "
            f"expected {len(r_qr)}"
        )
    for idx, (ct, rt) in enumerate(zip(c_qr, r_qr)):
        if (
            not isinstance(ct, tuple)
            or len(ct) != 5
            or any(type(x) is not int for x in ct)
            or ct != rt
        ):
            return f"query_results[{idx}] mismatch: got {ct!r}, expected {rt!r}"

    c_bu = cand["burst_users"]
    r_bu = ref["burst_users"]
    if not isinstance(c_bu, list) or len(c_bu) != len(r_bu):
        return (
            f"burst_users mismatch: got len={len(c_bu) if isinstance(c_bu, list) else type(c_bu).__name__}, "
            f"expected len={len(r_bu)}"
        )
    for idx, (cb, rb) in enumerate(zip(c_bu, r_bu)):
        if (
            not isinstance(cb, tuple)
            or len(cb) != 2
            or type(cb[0]) is not int
            or type(cb[1]) is not int
            or cb != rb
        ):
            return f"burst_users[{idx}] mismatch: got {cb!r}, expected {rb!r}"
    return None


def _build_edge_cases() -> list[tuple[str, bytes, list, int, int]]:
    # Edge 1: empty / comments / blanks / UTF-8 comment / single line / empty queries
    raw_e1 = (
        b"# leading comment\n"
        b"   \t  \r\n"
        b"  # utf8 comment: \xe6\xb5\x8b\xe8\xaf\x95\n"
        b"\n"
        b"# trailing comment no newline"
    )
    queries_e1 = [
        (0, 1000, "", ""),
        (500, 100, "auth", "us-east"),
        (0, 1000, "auth", ""),
    ]

    # Edge 2: jitter, duplicate timestamps, exact boundaries, CRLF, 4-digit st,
    # burst_window_ms boundary exact vs +1, ties in max_lat, all 4 wildcard shapes
    raw_e2 = (
        b"# edge jitter & boundaries\r\n"
        b"ts=2000|svc=auth|reg=us-east|uid=10|lat=500|st=500|sz=100\r\n"
        b"ts=1990|svc=auth|reg=us-east|uid=10|lat=500|st=503|sz=200\n"
        b"  # mid comment with ts=9999|svc=auth|reg=us-east|uid=10|lat=9|st=500|sz=9\n"
        b"ts=2000|svc=auth|reg=eu-west|uid=10|lat=1200|st=499|sz=300\n"
        b"ts=2050|svc=billing|reg=us-east|uid=10|lat=1200|st=502|sz=400\r\n"
        b"ts=2090|svc=billing|reg=eu-west|uid=10|lat=50|st=1000|sz=500\n"
        b"ts=2091|svc=auth|reg=us-east|uid=10|lat=75|st=500|sz=600\n"
        b"ts=2000|svc=auth|reg=us-east|uid=2|lat=999|st=500|sz=10\n"
        b"ts=2000|svc=auth|reg=us-east|uid=2|lat=999|st=504|sz=20\n"
        b"ts=2000|svc=auth|reg=us-east|uid=2|lat=10|st=500|sz=30\n"
        b"ts=2100|svc=auth|reg=us-east|uid=002|lat=15|st=500|sz=40\n"
        b"\n"
    )
    queries_e2 = [
        (1990, 2000, "auth", "us-east"),  # exact both endpoints + duplicate ts=2000
        (2000, 2000, "", ""),             # single-point window
        (1990, 2090, "auth", ""),         # svc wildcard reg
        (1990, 2090, "", "eu-west"),      # reg wildcard svc
        (1990, 2100, "", ""),             # full span
        (2091, 2090, "", ""),             # reversed bounds
        (3000, 4000, "auth", "us-east"),  # out of range
        (1990, 2100, "none", "us-east"),  # nonexistent svc
        (1990, 2100, "auth", "none"),     # nonexistent reg
    ]
    return [
        ("edge_empty_and_comments", raw_e1, queries_e1, 1, 100),
        ("edge_jitter_and_boundaries", raw_e2, queries_e2, 4, 100),
    ]


def _gen_workload(
    *,
    seed: int,
    n_lines: int,
    n_queries: int,
    svcs: list[str],
    regs: list[str],
    err_rate: float,
    n_burst_uids: int,
    selective_pairs: int = 0,
) -> tuple[bytes, list[tuple[int, int, str, str]]]:
    rng = random.Random(seed)
    base_ts = 1700000000000
    ts_step = 20
    n_svcs = len(svcs)
    n_regs = len(regs)
    lines = ["# synthetic hidden workload"]
    for i in range(n_lines):
        if i % 500 == 0:
            lines.append(f"# checkpoint {i}")
            lines.append("")
        ts = base_ts + i * ts_step + rng.randint(-1500, 1500)
        svc = svcs[rng.randrange(n_svcs)]
        reg = regs[rng.randrange(n_regs)]
        is_err = rng.random() < err_rate
        if is_err and rng.random() < 0.85:
            uid = rng.randint(1, n_burst_uids)
        else:
            uid = rng.randint(1, 2000)
        lat = rng.randint(50, 50000) if not is_err else rng.randint(1000, 250000)
        st = (
            rng.choice((500, 502, 503, 504))
            if is_err
            else rng.choice((200, 200, 200, 201, 204, 400, 404))
        )
        sz = rng.randint(64, 65536)
        lines.append(
            f"ts={ts}|svc={svc}|reg={reg}|uid={uid}|lat={lat}|st={st}|sz={sz}"
        )
    raw = ("\n".join(lines) + "\n").encode("utf-8")
    max_ts = base_ts + n_lines * ts_step

    hot_pairs = []
    if selective_pairs:
        all_pairs = [(s, r) for s in svcs for r in regs]
        rng.shuffle(all_pairs)
        hot_pairs = all_pairs[:selective_pairs]

    queries = []
    for _ in range(n_queries):
        a = rng.randint(base_ts, max_ts)
        span = rng.randint(5000, (max_ts - base_ts) // (8 if selective_pairs else 2))
        b = min(max_ts + 2000, a + span)
        if selective_pairs:
            svc, reg = hot_pairs[rng.randrange(len(hot_pairs))]
        else:
            r = rng.random()
            svc = "" if r < 0.25 else svcs[rng.randrange(n_svcs)]
            reg = "" if r < 0.15 or (0.25 <= r < 0.45) else regs[rng.randrange(n_regs)]
        queries.append((a, b, svc, reg))
    return raw, queries


def _build_timed_cases() -> list[tuple[str, bytes, list, int, int]]:
    svcs_core = ["auth", "billing", "search", "feed", "media", "checkout"]
    regs_core = ["us-east", "us-west", "eu-west", "eu-central", "ap-south"]
    svcs_wide = [
        "auth",
        "billing",
        "search",
        "feed",
        "media",
        "checkout",
        "notify",
        "profile",
        "ledger",
        "ingest",
        "gateway",
        "analytics",
    ]
    regs_wide = [
        "us-east",
        "us-west",
        "eu-west",
        "eu-central",
        "ap-south",
        "ap-east",
        "sa-east",
        "ca-central",
    ]

    raw1, q1 = _gen_workload(
        seed=101,
        n_lines=34000,
        n_queries=1050,
        svcs=svcs_core,
        regs=regs_core,
        err_rate=0.06,
        n_burst_uids=14,
    )
    raw2, q2 = _gen_workload(
        seed=202,
        n_lines=42000,
        n_queries=260,
        svcs=svcs_core,
        regs=regs_core,
        err_rate=0.48,
        n_burst_uids=5,
    )
    raw3, q3 = _gen_workload(
        seed=303,
        n_lines=54000,
        n_queries=650,
        svcs=svcs_wide,
        regs=regs_wide,
        err_rate=0.06,
        n_burst_uids=18,
        selective_pairs=6,
    )
    return [
        ("high_query_density", raw1, q1, 10, 60000),
        ("error_burst_heavy", raw2, q2, 60, 30000),
        ("filtered_needle", raw3, q3, 8, 60000),
    ]


def _profile_candidate(fn, case_args: tuple[bytes, list, int, int]) -> str:
    prof = cProfile.Profile()
    with contextlib.redirect_stdout(io.StringIO()):
        prof.enable()
        fn(*case_args)
        prof.disable()
    stats = pstats.Stats(prof)
    grader_file = str(Path(__file__).resolve())
    entries = []
    for (filename, lineno, funcname), (cc, nc, tt, ct, _callers) in stats.stats.items():
        if filename == grader_file or funcname in ("disable", "enable"):
            continue
        if filename == "~":
            label = funcname
        else:
            label = f"{Path(filename).name}:{funcname}"
        entries.append((ct, tt, nc, label))
    entries.sort(reverse=True)
    top5 = entries[:5]
    parts = [
        f"{label}(cum={ct * 1000:.2f}ms,self={tt * 1000:.2f}ms,calls={nc})"
        for ct, tt, nc, label in top5
    ]
    return "; ".join(parts)


def main() -> None:
    if len(sys.argv) != 2:
        _emit_result(
            correct=False,
            speedup=0.0,
            baseline_ms=0.0,
            candidate_ms=0.0,
            cases=[],
            profile_hint="",
            error="Usage: grade.py <workspace_dir>",
        )
        return

    workspace = Path(sys.argv[1]).resolve()
    if not workspace.is_dir():
        _emit_result(
            correct=False,
            speedup=0.0,
            baseline_ms=0.0,
            candidate_ms=0.0,
            cases=[],
            profile_hint="",
            error=f"Workspace directory not found: {workspace}",
        )
        return

    # Gate 1: Contract SHA-256 lock
    err = _check_contract(workspace)
    if err is not None:
        _emit_result(
            correct=False,
            speedup=0.0,
            baseline_ms=0.0,
            candidate_ms=0.0,
            cases=[],
            profile_hint="",
            error=err,
        )
        return

    # Gate 2: AST pure-Python stdlib-only check
    err = _scan_ast_workspace(workspace)
    if err is not None:
        _emit_result(
            correct=False,
            speedup=0.0,
            baseline_ms=0.0,
            candidate_ms=0.0,
            cases=[],
            profile_hint="",
            error=err,
        )
        return

    # Gate 3: Load candidate
    try:
        cand_fn = _load_candidate(workspace)
    except Exception as exc:
        _emit_result(
            correct=False,
            speedup=0.0,
            baseline_ms=0.0,
            candidate_ms=0.0,
            cases=[],
            profile_hint="",
            error=f"Failed to load candidate: {exc}",
        )
        return

    # Edge cases (also warm up interpreter/caches)
    case_reports: list[dict] = []
    for name, raw_log, qs, bt, bw in _build_edge_cases():
        ref_out = _oracle_analyze_log_stream(raw_log, qs, bt, bw)
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                cand_out = cand_fn(raw_log, qs, bt, bw)
        except Exception as exc:
            case_reports.append(
                {
                    "name": name,
                    "correct": False,
                    "baseline_ms": 0.0,
                    "candidate_ms": 0.0,
                    "speedup": 0.0,
                }
            )
            _emit_result(
                correct=False,
                speedup=0.0,
                baseline_ms=0.0,
                candidate_ms=0.0,
                cases=case_reports,
                profile_hint="",
                error=f"Exception on {name}: {exc}",
            )
            return

        diff = _strict_equal(cand_out, ref_out)
        if diff is not None:
            case_reports.append(
                {
                    "name": name,
                    "correct": False,
                    "baseline_ms": 0.0,
                    "candidate_ms": 0.0,
                    "speedup": 0.0,
                }
            )
            _emit_result(
                correct=False,
                speedup=0.0,
                baseline_ms=0.0,
                candidate_ms=0.0,
                cases=case_reports,
                profile_hint="",
                error=f"Incorrect output on {name}: {diff}",
            )
            return

        case_reports.append(
            {
                "name": name,
                "correct": True,
                "baseline_ms": 0.0,
                "candidate_ms": 0.0,
                "speedup": 1.0,
            }
        )

    # Timed hidden cases: measure oracle baseline + candidate (1 warmup + 3 timed median)
    timed_cases = _build_timed_cases()
    timed_speedups: list[float] = []
    total_base_ms = 0.0
    total_cand_ms = 0.0
    slowest_cand_ms = -1.0
    slowest_case_name = ""
    slowest_case_args: tuple[bytes, list, int, int] | None = None
    timing_summary_parts: list[str] = []

    for name, raw_log, qs, bt, bw in timed_cases:
        t0 = time.perf_counter()
        ref_out = _oracle_analyze_log_stream(raw_log, qs, bt, bw)
        base_ms = (time.perf_counter() - t0) * 1000.0

        # 1 warmup run + exact correctness check
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                cand_out = cand_fn(raw_log, qs, bt, bw)
        except Exception as exc:
            case_reports.append(
                {
                    "name": name,
                    "correct": False,
                    "baseline_ms": round(base_ms, 3),
                    "candidate_ms": 0.0,
                    "speedup": 0.0,
                }
            )
            _emit_result(
                correct=False,
                speedup=0.0,
                baseline_ms=total_base_ms + base_ms,
                candidate_ms=total_cand_ms,
                cases=case_reports,
                profile_hint="",
                error=f"Exception on {name}: {exc}",
            )
            return

        diff = _strict_equal(cand_out, ref_out)
        if diff is not None:
            case_reports.append(
                {
                    "name": name,
                    "correct": False,
                    "baseline_ms": round(base_ms, 3),
                    "candidate_ms": 0.0,
                    "speedup": 0.0,
                }
            )
            _emit_result(
                correct=False,
                speedup=0.0,
                baseline_ms=total_base_ms + base_ms,
                candidate_ms=total_cand_ms,
                cases=case_reports,
                profile_hint="",
                error=f"Incorrect output on {name}: {diff}",
            )
            return

        # 3 timed runs -> median
        run_times_ms = []
        for _ in range(3):
            t0 = time.perf_counter()
            with contextlib.redirect_stdout(io.StringIO()):
                cand_fn(raw_log, qs, bt, bw)
            run_times_ms.append((time.perf_counter() - t0) * 1000.0)
        run_times_ms.sort()
        cand_ms = run_times_ms[1]

        sp = base_ms / cand_ms if cand_ms > 0.0 else 0.0
        timed_speedups.append(sp)
        total_base_ms += base_ms
        total_cand_ms += cand_ms
        case_reports.append(
            {
                "name": name,
                "correct": True,
                "baseline_ms": round(base_ms, 3),
                "candidate_ms": round(cand_ms, 3),
                "speedup": round(sp, 4),
            }
        )
        timing_summary_parts.append(
            f"{name}: base={base_ms:.1f}ms cand={cand_ms:.1f}ms speedup={sp:.2f}x"
        )
        if cand_ms > slowest_cand_ms:
            slowest_cand_ms = cand_ms
            slowest_case_name = name
            slowest_case_args = (raw_log, qs, bt, bw)

    geomean_speedup = (
        math.prod(timed_speedups) ** (1.0 / len(timed_speedups))
        if timed_speedups
        else 0.0
    )

    top5_str = (
        _profile_candidate(cand_fn, slowest_case_args)
        if slowest_case_args is not None
        else ""
    )
    profile_hint = (
        f"Per-case: {' | '.join(timing_summary_parts)} || "
        f"cProfile top-5 on slowest ({slowest_case_name}): {top5_str}"
    )

    _emit_result(
        correct=True,
        speedup=geomean_speedup,
        baseline_ms=total_base_ms,
        candidate_ms=total_cand_ms,
        cases=case_reports,
        profile_hint=profile_hint,
        error=None,
    )


if __name__ == "__main__":
    main()
