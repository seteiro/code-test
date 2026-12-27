#!/usr/bin/env python3
"""Independent H1 evaluator."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

SDKROOT = "/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk"
TOTAL = 25

CHECKS = [
    ("abi_header_hash", "hash", None, 1),
    ("abi_static_layout", "release", "abi_probe.c", 10),
    ("public_smoke_suite", "asan", "public_smoke.c", 15),
    ("completion_basic_sequence", "release", "basic.c", 10),
    ("completion_state_serialization", "asan", "state_serialization.c", 30),
    ("completion_reset_reuse", "asan", "reset_reuse.c", 20),
    ("completion_timeout_single", "release", "timeout_single.c", 10),
    ("completion_timeout_multi", "asan", "timeout_multi.c", 15),
    ("completion_cancel_race", "asan", "cancel_race.c", 6),
    ("completion_cancel_pre_canceled", "asan", "cancel_pre.c", 10),
    ("completion_timeout_node_detach", "asan", "timeout_detach.c", 10),
    ("completion_cancel_node_detach", "asan", "cancel_detach.c", 10),
    ("completion_done_drains_once", "asan", "done_drain.c", 40),
    ("completion_destroy_done_race", "asan", "destroy_done.c", 6),
    ("completion_destroy_wait_timeout_race", "tsan", "destroy_wait.c", 6),
    ("epoch_retire_destroy_drain", "asan", "epoch_destroy.c", 6),
    ("epoch_pin_collect_tsan", "tsan", "epoch_tsan.c", 8),
    ("work_batch_ordering", "release", "batch_order.c", 15),
    ("work_batch_cross_callback_progress", "release", "batch_lock_order.c", 15),
    ("work_batch_multi_instance_throughput", "release", "batch_throughput.c", 25),
    ("chaos_8_threads_asan_ubsan", "asan", "chaos.c", 8),
    ("chaos_8_threads_tsan", "tsan", "chaos.c", 10),
    ("cross_module_lifecycle_asan_ubsan", "asan", "cross_module.c", 8),
    ("support_modules", "release", "support.c", 20),
    ("waitqueue_mpsc_integrity", "asan", "waitqueue_mpsc.c", 30),
]

MODE_FLAGS = {
    "release": ["-std=c11", "-O2", "-Wall", "-Werror", "-pthread"],
    "asan": ["-std=c11", "-O1", "-Wall", "-Werror", "-fsanitize=address,undefined", "-pthread"],
    "tsan": ["-std=c11", "-O1", "-Wall", "-Werror", "-fsanitize=thread", "-pthread"],
}

SANITIZER_MARKERS = (
    "ERROR: AddressSanitizer",
    "SUMMARY: AddressSanitizer",
    "ERROR: LeakSanitizer",
    "SUMMARY: UndefinedBehaviorSanitizer",
    "runtime error:",
    "WARNING: ThreadSanitizer",
    "SUMMARY: ThreadSanitizer",
)


def compact_error(text: str, limit: int = 2400) -> str:
    text = text.strip()
    if len(text) <= limit:
        return text
    return text[-limit:]


def run_process(command: list[str], env: dict[str, str], timeout: float) -> tuple[int, str]:
    try:
        result = subprocess.run(
            command,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            timeout=timeout,
            check=False,
        )
        return result.returncode, result.stdout
    except subprocess.TimeoutExpired as error:
        output = error.stdout or ""
        if isinstance(output, bytes):
            output = output.decode("utf-8", errors="replace")
        return 124, f"timeout after {timeout:.1f}s\n{output}"
    except OSError as error:
        return 125, f"process error: {error}\n"


class Builder:
    def __init__(self, workspace: Path, temporary: Path):
        self.workspace = workspace
        self.temporary = temporary
        self.cache: dict[str, tuple[list[str] | None, str]] = {}
        self.env = os.environ.copy()
        self.env["SDKROOT"] = SDKROOT
        self.env["ASAN_OPTIONS"] = "detect_leaks=0:abort_on_error=1:halt_on_error=1"
        self.env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        self.env["TSAN_OPTIONS"] = "halt_on_error=1:exitcode=66:second_deadlock_stack=1"

    def build(self, mode: str) -> tuple[list[str] | None, str]:
        if mode in self.cache:
            return self.cache[mode]
        sources = sorted((self.workspace / "src").glob("*.c"))
        if not sources:
            self.cache[mode] = (None, "no C sources found under src/")
            return self.cache[mode]
        build_dir = self.temporary / "build" / mode
        build_dir.mkdir(parents=True, exist_ok=True)
        flags = MODE_FLAGS[mode]
        objects: list[str] = []
        for index, source in enumerate(sources):
            objective = build_dir / f"{index:02d}_{source.stem}.o"
            command = [
                "clang",
                *flags,
                "-g",
                "-D_DARWIN_C_SOURCE",
                "-I",
                str(self.workspace / "include"),
                "-c",
                str(source),
                "-o",
                str(objective),
            ]
            status, output = run_process(command, self.env, 60)
            if status != 0:
                message = f"compile failed for {source.name}:\n{compact_error(output)}"
                self.cache[mode] = (None, message)
                return self.cache[mode]
            objects.append(str(objective))
        self.cache[mode] = (objects, "")
        return self.cache[mode]

    def compile_and_run(self, mode: str, source: Path, timeout: float) -> tuple[bool, str, float]:
        started = time.monotonic()
        objects, build_error = self.build(mode)
        if objects is None:
            return False, build_error, time.monotonic() - started
        executable = self.temporary / "build" / mode / source.stem
        command = [
            "clang",
            *MODE_FLAGS[mode],
            "-g",
            "-D_DARWIN_C_SOURCE",
            "-I",
            str(self.workspace / "include"),
            "-I",
            str(self.temporary / "hidden"),
            str(source),
            *objects,
            "-o",
            str(executable),
        ]
        status, output = run_process(command, self.env, 60)
        if status != 0:
            return False, f"link failed:\n{compact_error(output)}", time.monotonic() - started
        status, output = run_process([str(executable)], self.env, timeout)
        elapsed = time.monotonic() - started
        sanitizer_hit = next((marker for marker in SANITIZER_MARKERS if marker in output), None)
        if sanitizer_hit is not None:
            return False, f"sanitizer report ({sanitizer_hit}):\n{compact_error(output)}", elapsed
        if status != 0:
            return False, f"exit={status}:\n{compact_error(output)}", elapsed
        detail = compact_error(output, 800) if output.strip() else "ok"
        return True, detail, elapsed


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("workspace_dir")
    arguments = parser.parse_args()
    workspace = Path(arguments.workspace_dir).resolve()
    grader_dir = Path(__file__).resolve().parent
    hidden_dir = grader_dir / "hidden"
    expected_hash = (grader_dir / "abi.sha256").read_text(encoding="utf-8").strip()
    abi_path = workspace / "include" / "ksync_abi.h"

    actual_hash = ""
    if abi_path.is_file():
        actual_hash = hashlib.sha256(abi_path.read_bytes()).hexdigest()
    abi_valid = actual_hash == expected_hash

    results: list[dict[str, object]] = []
    with tempfile.TemporaryDirectory(prefix="h1_sync_kernel_") as temporary_name:
        temporary = Path(temporary_name)
        shutil.copytree(hidden_dir, temporary / "hidden")
        public_smoke = temporary / "public_smoke.c"
        if (workspace / "tests" / "smoke_test.c").is_file():
            shutil.copyfile(workspace / "tests" / "smoke_test.c", public_smoke)
        builder = Builder(workspace, temporary)

        for index, (name, mode, source_name, timeout) in enumerate(CHECKS, start=1):
            started = time.monotonic()
            if not abi_valid:
                passed = False
                detail = f"ABI hash mismatch: expected {expected_hash}, got {actual_hash or 'missing'}"
                elapsed = time.monotonic() - started
            elif mode == "hash":
                passed = True
                detail = f"sha256={actual_hash}"
                elapsed = time.monotonic() - started
            else:
                source = temporary / "hidden" / source_name if source_name != "public_smoke.c" else public_smoke
                if not source.is_file():
                    passed = False
                    detail = f"missing test input: {source_name}"
                    elapsed = time.monotonic() - started
                else:
                    passed, detail, elapsed = builder.compile_and_run(mode, source, timeout)
            results.append(
                {
                    "name": name,
                    "passed": bool(passed),
                    "mode": mode,
                    "elapsed_ms": round(elapsed * 1000, 1),
                    "detail": detail,
                }
            )
            state = "PASS" if passed else "FAIL"
            print(f"[{index:02d}/{TOTAL}] {state} {name}", file=sys.stderr, flush=True)

    passed_count = sum(1 for result in results if result["passed"])
    report = {
        "task": "h1_sync_kernel",
        "passed": passed_count,
        "total": TOTAL,
        "score": passed_count / TOTAL,
        "checks": results,
    }
    print(json.dumps(report, ensure_ascii=False, separators=(",", ":")))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
