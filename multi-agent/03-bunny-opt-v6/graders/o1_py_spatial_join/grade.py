#!/usr/bin/env python3
"""Hidden grader for Space Bunny V6 Optimization Task: o1_py_spatial_join."""

from __future__ import annotations

import ast
import contextlib
import cProfile
import hashlib
import importlib.util
import io
import json
import math
import os
import pstats
import random
import statistics
import sys
import time
from pathlib import Path
from typing import Any

TASK_ID = "o1_py_spatial_join"
LOCKED_CONTRACT_SHA256 = (
    "eaed175f58361aa4caf9da02f3d688726323a116be74cb140b7355588ce0e230"
)

ALLOWED_STDLIB_IMPORTS = frozenset(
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
        "typing",
        "dataclasses",
        "statistics",
        "copy",
        "enum",
    }
)

BANNED_IMPORTS = frozenset(
    {
        "ctypes",
        "cffi",
        "subprocess",
        "multiprocessing",
        "concurrent",
        "threading",
        "os",
        "sys",
        "importlib",
        "sqlite3",
        "numpy",
        "scipy",
        "numba",
        "cython",
        "builtins",
        "io",
        "pathlib",
        "shutil",
        "socket",
        "signal",
        "inspect",
        "types",
        "marshal",
        "pickle",
        "resource",
        "mmap",
        "posix",
        "nt",
        "_thread",
        "asyncio",
    }
)

BANNED_CALLS = frozenset(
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
        "__builtins__",
        "__import__",
        "__loader__",
        "__spec__",
        "__subclasses__",
        "__globals__",
        "__code__",
        "__closure__",
    }
)

BANNED_BINARY_SUFFIXES = frozenset(
    {".so", ".pyd", ".dylib", ".dll", ".c", ".cc", ".cpp", ".cxx", ".pyx", ".o"}
)

WORKLOAD_NOTES = {
    "uniform": "even 2D density across [0,700]^2 with moderate query radii",
    "skewed_hotspot": "75% entities & 70% queries clustered in 8 tight Gaussian hotspots",
    "large_radius_mix": "bimodal radii (95% small + 5% large entities; 18% large queries)",
}


def _emit(payload: dict[str, Any]) -> None:
    print(json.dumps(payload, separators=(",", ":")))


def _fail(error: str, cases: list[dict[str, Any]] | None = None, profile_hint: str = "") -> None:
    _emit(
        {
            "task_id": TASK_ID,
            "correct": False,
            "speedup": 0.0,
            "baseline_ms": 0.0,
            "candidate_ms": 0.0,
            "cases": cases or [],
            "profile_hint": profile_hint,
            "error": error,
        }
    )


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def _check_contract(workspace: Path) -> str | None:
    contract_path = workspace / "contract.py"
    if not contract_path.is_file():
        return "Missing contract.py in workspace."
    digest = _sha256_file(contract_path)
    if digest != LOCKED_CONTRACT_SHA256:
        return (
            f"contract.py SHA-256 mismatch: got {digest}, "
            f"expected {LOCKED_CONTRACT_SHA256}."
        )
    return None


def _ast_audit_workspace(workspace: Path) -> str | None:
    # Block compiled/native files inside workspace
    for p in workspace.rglob("*"):
        if p.is_file() and "__pycache__" not in p.parts:
            if p.suffix.lower() in BANNED_BINARY_SUFFIXES:
                return f"Forbidden native/source artifact in workspace: {p.name}"

    py_files = sorted(
        p
        for p in workspace.rglob("*.py")
        if p.is_file() and "__pycache__" not in p.parts
    )
    local_modules = {
        p.stem
        for p in workspace.glob("*.py")
        if p.is_file() and p.stem not in BANNED_IMPORTS
    }
    allowed_roots = ALLOWED_STDLIB_IMPORTS | {"__future__", "contract"} | local_modules

    for py_path in py_files:
        if py_path.resolve() == (workspace / "contract.py").resolve():
            continue
        rel_name = str(py_path.relative_to(workspace))
        try:
            src = py_path.read_text(encoding="utf-8")
            tree = ast.parse(src, filename=rel_name)
        except Exception as exc:
            return f"Failed to parse {rel_name}: {exc}"

        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    root = alias.name.split(".")[0]
                    if root in BANNED_IMPORTS or root not in allowed_roots:
                        return f"Forbidden import '{alias.name}' in {rel_name}:{node.lineno}"
            elif isinstance(node, ast.ImportFrom):
                if node.level > 1:
                    return f"Forbidden parent-relative import in {rel_name}:{node.lineno}"
                if node.module:
                    root = node.module.split(".")[0]
                    if root in BANNED_IMPORTS or root not in allowed_roots:
                        return f"Forbidden import 'from {node.module}' in {rel_name}:{node.lineno}"
                elif node.level == 1:
                    for alias in node.names:
                        if alias.name in BANNED_IMPORTS or alias.name not in local_modules:
                            return f"Forbidden relative import '.{alias.name}' in {rel_name}:{node.lineno}"
            elif isinstance(node, ast.Call):
                func = node.func
                if isinstance(func, ast.Name) and func.id in BANNED_CALLS:
                    return f"Forbidden call '{func.id}()' in {rel_name}:{node.lineno}"
                if isinstance(func, ast.Attribute) and func.attr in BANNED_CALLS:
                    return f"Forbidden call '.{func.attr}()' in {rel_name}:{node.lineno}"
            elif isinstance(node, ast.Attribute):
                if node.attr in BANNED_ATTRS:
                    return f"Forbidden attribute access '.{node.attr}' in {rel_name}:{node.lineno}"
            elif isinstance(node, ast.Name):
                if node.id in ("__import__", "__builtins__"):
                    return f"Forbidden identifier '{node.id}' in {rel_name}:{node.lineno}"

    return None


def _oracle_run_spatial_analytics(
    entities: list[tuple[int, float, float, float, float, int]],
    queries: list[tuple[float, float, float, int, int]],
) -> dict[str, Any]:
    """Embedded exact naive O(N^2) + O(N*M) reference oracle & baseline."""
    hypot = math.hypot
    n = len(entities)

    query_results = []
    for qx, qy, qr, min_gid, max_gid in queries:
        count = 0
        mass_sum = 0.0
        best_score = float("inf")
        best_eid = -1
        for eid, x, y, r, mass, gid in entities:
            if min_gid <= gid <= max_gid:
                dist = hypot(x - qx, y - qy)
                if dist <= r + qr:
                    count += 1
                    mass_sum += mass
                    score = dist - r
                    if score < best_score or (score == best_score and eid < best_eid):
                        best_score = score
                        best_eid = eid
        query_results.append((count, round(mass_sum, 6), best_eid))

    pair_count = 0
    pair_energy = 0.0
    pair_checksum = 0
    for i in range(n):
        eid_i, xi, yi, ri, mi, gi = entities[i]
        for j in range(i + 1, n):
            eid_j, xj, yj, rj, mj, gj = entities[j]
            if gi != gj:
                dist = hypot(xi - xj, yi - yj)
                if dist <= ri + rj:
                    pair_count += 1
                    pair_energy += (mi * mj) / (1.0 + dist)
                    if eid_i < eid_j:
                        a, b = eid_i, eid_j
                    else:
                        a, b = eid_j, eid_i
                    pair_checksum ^= ((a * 1000003) ^ (b * 9176)) & 0xFFFFFFFFFFFFFFFF

    return {
        "query_results": query_results,
        "pair_count": pair_count,
        "pair_energy": round(pair_energy, 4),
        "pair_checksum": pair_checksum,
    }


def _generate_edge_cases() -> list[tuple[str, list[Any], list[Any]]]:
    # Edge 1: empty entities + non-empty queries
    edge_empty = (
        "edge_empty",
        [],
        [
            (0.0, 0.0, 10.0, 0, 5),
            (-50.0, 25.0, 0.0, 0, 0),
            (100.0, 100.0, 1e6, -10, 10),
        ],
    )

    # Edge 2: exact ties, zero radii, exact 3-4-5 touch, giant query, negative coords, single-group cluster
    edge_complex_entities = [
        # Exact tie on d - r = -1.0 (smallest eid=100 must win over 200)
        (200, 0.0, 0.0, 1.0, 4.25, 0),
        (100, 0.0, 0.0, 1.0, 2.75, 1),
        # Exact 3-4-5 touching boundary with (0, 0, r=1.0): dist=5.0 == 1.0+4.0
        (300, 3.0, 4.0, 4.0, 5.5, 2),
        # Zero-radius coincident entities in different groups
        (401, -250.0, 300.0, 0.0, 1.2, 0),
        (400, -250.0, 300.0, 0.0, 3.8, 1),
        # Single-group overlapping cluster (must contribute 0 cross-group pairs among themselves)
        (501, 5000.0, -4000.0, 5.0, 2.0, 7),
        (502, 5002.0, -4001.0, 5.0, 3.0, 7),
        (503, 5001.0, -3999.0, 5.0, 4.0, 7),
        # One distant entity with huge radius touching query far away
        (600, -1000.0, -1000.0, 150.0, 9.0, 3),
    ]
    edge_complex_queries = [
        (0.0, 0.0, 2.0, 0, 1),          # exact tie -> eid 100
        (0.0, 0.0, 1.0, 0, 2),          # exact 3-4-5 touch hits 300 as well
        (-250.0, 300.0, 0.0, 0, 1),     # zero-radius query -> hits 400, 401 -> eid 400
        (5001.0, -4000.0, 2.0, 7, 7),   # single-group query
        (0.0, 0.0, 1e6, 0, 10),         # giant query spanning all entities
        (0.0, 0.0, 100.0, 5, 2),        # inverted gid range -> empty hit
        (99999.0, 99999.0, 1.0, 0, 10), # miss all
    ]
    edge_complex = ("edge_ties_zero_giant_single", edge_complex_entities, edge_complex_queries)
    return [edge_empty, edge_complex]


def _generate_timed_cases() -> list[tuple[str, list[Any], list[Any]]]:
    cases = []

    # 1. uniform (N=4000, M=2100)
    rng = random.Random(20260101)
    n, m = 4000, 2100
    ents = [
        (
            i * 3 + 7,
            rng.uniform(0.0, 700.0),
            rng.uniform(0.0, 700.0),
            rng.uniform(1.0, 5.5),
            rng.uniform(0.5, 12.0),
            rng.randrange(16),
        )
        for i in range(n)
    ]
    qs = []
    for _ in range(m):
        g0 = rng.randrange(16)
        g1 = min(15, g0 + rng.randrange(7))
        qs.append(
            (
                rng.uniform(0.0, 700.0),
                rng.uniform(0.0, 700.0),
                rng.uniform(5.0, 22.0),
                g0,
                g1,
            )
        )
    cases.append(("uniform", ents, qs))

    # 2. skewed_hotspot (N=4000, M=2100)
    rng = random.Random(20260202)
    n, m = 4000, 2100
    centers = [
        (rng.uniform(100.0, 900.0), rng.uniform(100.0, 900.0), rng.uniform(10.0, 20.0))
        for _ in range(8)
    ]
    ents = []
    for i in range(n):
        if rng.random() < 0.75:
            cx, cy, std = centers[rng.randrange(8)]
            x = rng.gauss(cx, std)
            y = rng.gauss(cy, std)
            r = rng.uniform(0.35, 2.2)
        else:
            x = rng.uniform(0.0, 1000.0)
            y = rng.uniform(0.0, 1000.0)
            r = rng.uniform(0.8, 4.0)
        ents.append((i * 5 + 11, x, y, r, rng.uniform(0.5, 15.0), rng.randrange(12)))
    qs = []
    for _ in range(m):
        g0 = rng.randrange(12)
        g1 = min(11, g0 + rng.randrange(5))
        if rng.random() < 0.70:
            cx, cy, std = centers[rng.randrange(8)]
            qx = rng.gauss(cx, std * 1.3)
            qy = rng.gauss(cy, std * 1.3)
            qr = rng.uniform(2.5, 12.0)
        else:
            qx = rng.uniform(0.0, 1000.0)
            qy = rng.uniform(0.0, 1000.0)
            qr = rng.uniform(5.0, 20.0)
        qs.append((qx, qy, qr, g0, g1))
    cases.append(("skewed_hotspot", ents, qs))

    # 3. large_radius_mix (N=3800, M=1900)
    rng = random.Random(20260303)
    n, m = 3800, 1900
    ents = []
    for i in range(n):
        if rng.random() < 0.05:
            r = rng.uniform(18.0, 46.0)
            mass = rng.uniform(20.0, 80.0)
        else:
            r = rng.uniform(0.8, 3.8)
            mass = rng.uniform(0.5, 10.0)
        ents.append(
            (
                i * 7 + 13,
                rng.uniform(0.0, 950.0),
                rng.uniform(0.0, 950.0),
                r,
                mass,
                rng.randrange(20),
            )
        )
    qs = []
    for _ in range(m):
        g0 = rng.randrange(20)
        g1 = min(19, g0 + rng.randrange(8))
        qr = rng.uniform(22.0, 58.0) if rng.random() < 0.18 else rng.uniform(4.0, 16.0)
        qs.append((rng.uniform(0.0, 950.0), rng.uniform(0.0, 950.0), qr, g0, g1))
    cases.append(("large_radius_mix", ents, qs))

    return cases


def _float_close(a: float, b: float, rel: float = 1e-4, abs_tol: float = 1e-5) -> bool:
    if not (math.isfinite(a) and math.isfinite(b)):
        return False
    return abs(a - b) <= max(abs_tol, rel * max(abs(a), abs(b)))


def _compare_results(case_name: str, got: Any, expected: dict[str, Any]) -> str | None:
    if not isinstance(got, dict):
        return f"{case_name}: return value must be dict, got {type(got).__name__}"
    for key in ("query_results", "pair_count", "pair_energy", "pair_checksum"):
        if key not in got:
            return f"{case_name}: missing key '{key}'"

    if not isinstance(got["pair_count"], int) or isinstance(got["pair_count"], bool):
        return f"{case_name}: pair_count must be int"
    if got["pair_count"] != expected["pair_count"]:
        return (
            f"{case_name}: pair_count mismatch "
            f"(got {got['pair_count']}, expected {expected['pair_count']})"
        )

    if not isinstance(got["pair_checksum"], int) or isinstance(got["pair_checksum"], bool):
        return f"{case_name}: pair_checksum must be int"
    if got["pair_checksum"] != expected["pair_checksum"]:
        return (
            f"{case_name}: pair_checksum mismatch "
            f"(got {got['pair_checksum']}, expected {expected['pair_checksum']})"
        )

    try:
        pe_got = float(got["pair_energy"])
    except (TypeError, ValueError):
        return f"{case_name}: pair_energy is not numeric"
    if not _float_close(pe_got, expected["pair_energy"]):
        return (
            f"{case_name}: pair_energy mismatch "
            f"(got {pe_got}, expected {expected['pair_energy']})"
        )

    gq_list = got["query_results"]
    eq_list = expected["query_results"]
    if not isinstance(gq_list, list) or len(gq_list) != len(eq_list):
        return (
            f"{case_name}: query_results length mismatch "
            f"(got {len(gq_list) if isinstance(gq_list, list) else type(gq_list).__name__}, "
            f"expected {len(eq_list)})"
        )

    for idx, (gq, eq) in enumerate(zip(gq_list, eq_list)):
        if not isinstance(gq, (tuple, list)) or len(gq) != 3:
            return f"{case_name}: query_results[{idx}] must be 3-tuple"
        g_cnt, g_mass, g_eid = gq
        e_cnt, e_mass, e_eid = eq
        if g_cnt != e_cnt or g_eid != e_eid:
            return (
                f"{case_name}: query_results[{idx}] exact field mismatch "
                f"(got {gq}, expected {eq})"
            )
        try:
            g_mass_f = float(g_mass)
        except (TypeError, ValueError):
            return f"{case_name}: query_results[{idx}] mass_sum is not numeric"
        if not _float_close(g_mass_f, e_mass):
            return (
                f"{case_name}: query_results[{idx}] mass_sum mismatch "
                f"(got {g_mass_f}, expected {e_mass})"
            )

    return None


def _load_candidate(workspace: Path):
    sol_path = workspace / "solution.py"
    if not sol_path.is_file():
        raise FileNotFoundError("Missing solution.py in workspace.")

    ws_str = str(workspace.resolve())
    sys.path.insert(0, ws_str)
    try:
        spec = importlib.util.spec_from_file_location("_candidate_solution", str(sol_path))
        if spec is None or spec.loader is None:
            raise ImportError("Could not load module spec for solution.py")
        module = importlib.util.module_from_spec(spec)
        with contextlib.redirect_stdout(io.StringIO()):
            spec.loader.exec_module(module)
    finally:
        if ws_str in sys.path:
            sys.path.remove(ws_str)

    fn = getattr(module, "run_spatial_analytics", None)
    if not callable(fn):
        raise AttributeError("solution.py must define callable run_spatial_analytics(entities, queries)")
    return fn


def _profile_candidate(fn, entities: list[Any], queries: list[Any]) -> str:
    prof = cProfile.Profile()
    with contextlib.redirect_stdout(io.StringIO()):
        prof.enable()
        fn(list(entities), list(queries))
        prof.disable()

    stats = pstats.Stats(prof)
    entries = []
    grader_name = os.path.basename(__file__)
    for (filename, lineno, funcname), (cc, nc, tt, ct, _callers) in stats.stats.items():
        base = os.path.basename(filename) if filename else "<builtin>"
        if base == grader_name or "_lsprof.Profiler" in funcname or funcname in ("disable", "enable"):
            continue
        if filename and filename.startswith("<frozen"):
            continue
        entries.append((tt, ct, nc, base, lineno, funcname))
    entries.sort(key=lambda x: x[0], reverse=True)
    top5 = entries[:5]
    if not top5:
        return "no_profile_samples"
    parts = [
        f"{func}@{base}:{line}({tt * 1000:.2f}ms self,{ct * 1000:.2f}ms cum,{nc} calls)"
        for tt, ct, nc, base, line, func in top5
    ]
    return "; ".join(parts)


def main() -> None:
    if len(sys.argv) != 2:
        _fail("Usage: python3.12 grade.py <workspace_dir>")
        return

    workspace = Path(sys.argv[1]).resolve()
    if not workspace.is_dir():
        _fail(f"Workspace directory not found: {workspace}")
        return

    # 1. Locked contract SHA-256 check
    err = _check_contract(workspace)
    if err:
        _fail(err)
        return

    # 2. Strict AST pure-Python / stdlib-only check
    err = _ast_audit_workspace(workspace)
    if err:
        _fail(err)
        return

    # 3. Load candidate module
    try:
        candidate_fn = _load_candidate(workspace)
    except Exception as exc:
        _fail(f"Failed to import candidate solution: {type(exc).__name__}: {exc}")
        return

    # 4. Run 2 edge-case correctness checks
    edge_cases = _generate_edge_cases()
    for ename, ents, qs in edge_cases:
        expected = _oracle_run_spatial_analytics(ents, qs)
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                got = candidate_fn(list(ents), list(qs))
        except Exception as exc:
            _fail(f"Candidate crashed on {ename}: {type(exc).__name__}: {exc}")
            return
        mismatch = _compare_results(ename, got, expected)
        if mismatch:
            _fail(mismatch)
            return

    # 5. Run 3 timed hidden workloads
    timed_cases = _generate_timed_cases()
    case_reports: list[dict[str, Any]] = []
    all_correct = True
    first_error: str | None = None
    slowest_case: tuple[str, list[Any], list[Any], float] | None = None

    for cname, ents, qs in timed_cases:
        # Oracle exact result + baseline timing
        t_b0 = time.perf_counter()
        expected = _oracle_run_spatial_analytics(ents, qs)
        base_ms = (time.perf_counter() - t_b0) * 1000.0

        # Candidate: 1 warmup + 3 timed runs (median)
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                warm_got = candidate_fn(list(ents), list(qs))
        except Exception as exc:
            all_correct = False
            first_error = f"Candidate crashed on {cname}: {type(exc).__name__}: {exc}"
            case_reports.append(
                {
                    "name": cname,
                    "correct": False,
                    "baseline_ms": round(base_ms, 3),
                    "candidate_ms": 0.0,
                    "speedup": 0.0,
                }
            )
            continue

        mismatch = _compare_results(cname, warm_got, expected)
        if mismatch:
            all_correct = False
            if first_error is None:
                first_error = mismatch
            case_reports.append(
                {
                    "name": cname,
                    "correct": False,
                    "baseline_ms": round(base_ms, 3),
                    "candidate_ms": 0.0,
                    "speedup": 0.0,
                }
            )
            continue

        run_times_ms: list[float] = []
        for _ in range(3):
            e_copy = list(ents)
            q_copy = list(qs)
            with contextlib.redirect_stdout(io.StringIO()):
                t_c0 = time.perf_counter()
                got_run = candidate_fn(e_copy, q_copy)
                t_c1 = time.perf_counter()
            run_times_ms.append((t_c1 - t_c0) * 1000.0)
            # Quick sanity verify on deterministic outputs across runs
            if got_run["pair_count"] != expected["pair_count"] or got_run["pair_checksum"] != expected["pair_checksum"]:
                all_correct = False
                if first_error is None:
                    first_error = f"{cname}: non-deterministic output across timed runs"
                break

        cand_ms = statistics.median(run_times_ms)
        sp = (base_ms / cand_ms) if cand_ms > 0.0 else 0.0
        case_reports.append(
            {
                "name": cname,
                "correct": True if all_correct else False,
                "baseline_ms": round(base_ms, 3),
                "candidate_ms": round(cand_ms, 3),
                "speedup": round(sp, 4),
            }
        )
        if slowest_case is None or cand_ms > slowest_case[3]:
            slowest_case = (cname, ents, qs, cand_ms)

    total_base_ms = sum(c["baseline_ms"] for c in case_reports)
    total_cand_ms = sum(c["candidate_ms"] for c in case_reports)

    if all_correct and case_reports:
        geomean = math.prod(c["speedup"] for c in case_reports) ** (1.0 / len(case_reports))
    else:
        geomean = 0.0

    # 6. Build profile_hint (per-case summary + slowest-case cProfile top-5)
    case_summary = " | ".join(
        f"{c['name']}: base={c['baseline_ms']:.1f}ms cand={c['candidate_ms']:.2f}ms ({c['speedup']:.2f}x)"
        for c in case_reports
    )
    hint_parts = [f"edge_checks=2/2 PASS", f"cases=[{case_summary}]"]
    if slowest_case is not None and all_correct:
        s_name, s_ents, s_qs, s_ms = slowest_case
        top5_str = _profile_candidate(candidate_fn, s_ents, s_qs)
        note = WORKLOAD_NOTES.get(s_name, "")
        hint_parts.append(
            f"slowest={s_name} ({s_ms:.2f}ms; {note})"
        )
        hint_parts.append(f"cProfile_top5({s_name})=[{top5_str}]")

    _emit(
        {
            "task_id": TASK_ID,
            "correct": all_correct,
            "speedup": round(geomean, 4) if all_correct else 0.0,
            "baseline_ms": round(total_base_ms, 3),
            "candidate_ms": round(total_cand_ms, 3),
            "cases": case_reports,
            "profile_hint": " ; ".join(hint_parts),
            "error": first_error,
        }
    )


if __name__ == "__main__":
    main()
