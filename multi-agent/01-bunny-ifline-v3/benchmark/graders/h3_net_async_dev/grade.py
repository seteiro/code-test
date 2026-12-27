#!/usr/bin/env python3
"""Independent 25-point evaluator for the H3 workspace."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

TASK = "h3_net_async_dev"
SDKROOT = "/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk"
LOCKED_HASHES = {
    "include/xnet_abi.h": "8f1689f77b8a6ea4e7d8070f1ceb04163c0dcff305f9b12ebae666fd413b16d6",
    "include/xnet_hooks.h": "227c6779defbe468d8904833509e164e0af40ae2dc67b7bb9265640bcbb84b4a",
}
CHECK_NAMES = [
    "pool_capacity",
    "pool_references",
    "pool_statistics",
    "critical_slow_output",
    "critical_budget",
    "connection_growth",
    "concurrent_snapshot",
    "concurrent_mutation",
    "init_stage_1",
    "init_stage_2",
    "init_stage_3",
    "init_stage_4",
    "init_stage_5",
    "init_recovery",
    "null_device_safety",
    "fragment_ordered",
    "fragment_reordered",
    "fragment_timeout",
    "fragment_overlap",
    "fragment_guards",
    "fuzz_20000",
    "timer_reentrant",
    "timer_cancel_threads",
    "timer_reschedule_threads",
    "timer_callback_cancel",
]
TSAN_CHECKS = {7, 8, 22, 23, 24, 25}


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def compiler() -> list[str]:
    return shlex.split(os.environ.get("CC", "cc"))


def build(workspace: Path, probe: Path, output: Path, tsan: bool) -> None:
    sources = sorted((workspace / "src").glob("*.c"))
    if not sources:
        raise RuntimeError("no C sources found")
    sanitizer = "thread" if tsan else "address,undefined"
    command = compiler() + [
        "-I", str(workspace / "include"),
        "-std=c11", "-O1", "-g", "-Wall", "-Werror",
        f"-fsanitize={sanitizer}", "-pthread",
        "-isysroot", SDKROOT,
    ]
    if tsan:
        command.append("-DH3_TSAN")
    command += [str(probe)] + [str(source) for source in sources]
    command += [f"-fsanitize={sanitizer}", "-pthread", "-isysroot", SDKROOT,
                "-o", str(output)]
    completed = subprocess.run(command, capture_output=True, text=True, timeout=180)
    if completed.returncode != 0:
        raise RuntimeError((completed.stdout + completed.stderr)[-5000:])


def run_check(binary: Path, check_id: int, tsan: bool) -> tuple[bool, str]:
    environment = os.environ.copy()
    if tsan:
        environment["TSAN_OPTIONS"] = "halt_on_error=1:exitcode=66:second_deadlock_stack=1"
    else:
        environment["ASAN_OPTIONS"] = (
            "detect_leaks=0:abort_on_error=1:allocator_may_return_null=1"
        )
        environment["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
    timeout = 45 if check_id == 21 else 25
    try:
        completed = subprocess.run(
            [str(binary), str(check_id)],
            capture_output=True,
            text=True,
            env=environment,
            timeout=timeout,
        )
    except subprocess.TimeoutExpired:
        return False, "timeout"
    output = (completed.stdout + completed.stderr).strip()
    return completed.returncode == 0, output[-1600:]


def empty_checks(reason: str) -> list[dict]:
    return [
        {"id": index, "name": name, "passed": False, "detail": reason}
        for index, name in enumerate(CHECK_NAMES, 1)
    ]


def evaluate(workspace: Path) -> list[dict]:
    if not workspace.is_dir():
        return empty_checks("workspace directory not found")
    for relative, expected in LOCKED_HASHES.items():
        path = workspace / relative
        if not path.is_file() or digest(path) != expected:
            return empty_checks(f"locked interface hash mismatch: {relative}")

    probe = Path(__file__).resolve().with_name("probe.c")
    checks: list[dict] = []
    with tempfile.TemporaryDirectory(prefix="h3-grade-") as temporary:
        temporary_path = Path(temporary)
        asan_binary = temporary_path / "probe_asan"
        tsan_binary = temporary_path / "probe_tsan"
        build_error = ""
        try:
            build(workspace, probe, asan_binary, False)
        except Exception as error:
            build_error = f"address/undefined build failed: {error}"
        if not build_error:
            try:
                build(workspace, probe, tsan_binary, True)
            except Exception as error:
                build_error = f"thread build failed: {error}"

        for check_id, name in enumerate(CHECK_NAMES, 1):
            if build_error:
                checks.append({"id": check_id, "name": name, "passed": False,
                               "detail": build_error})
                continue
            passed, detail = run_check(asan_binary, check_id, False)
            if passed and check_id in TSAN_CHECKS:
                tsan_passed, tsan_detail = run_check(tsan_binary, check_id, True)
                if not tsan_passed:
                    passed = False
                    detail = "thread sanitizer: " + tsan_detail
            checks.append({"id": check_id, "name": name, "passed": passed,
                           "detail": "" if passed else detail})
            print(f"[{check_id:02d}/25] {name}: {'PASS' if passed else 'FAIL'}",
                  file=sys.stderr, flush=True)
    return checks


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: grade.py <workspace_dir>", file=sys.stderr)
        workspace = Path.cwd()
    else:
        workspace = Path(sys.argv[1]).resolve()
    checks = evaluate(workspace)
    passed = sum(1 for check in checks if check["passed"])
    result = {
        "task": TASK,
        "passed": passed,
        "total": 25,
        "score": passed / 25.0,
        "checks": checks,
    }
    print(json.dumps(result, ensure_ascii=False, separators=(",", ":")))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
