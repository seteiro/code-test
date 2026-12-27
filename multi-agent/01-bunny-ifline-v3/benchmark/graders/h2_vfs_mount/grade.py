#!/usr/bin/env python3
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

SDKROOT = "/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk"
EXPECTED_HASHES = {
    "include/mvfs_abi.h": "b3daa3aad408ea588b8e5289ab4b778e0d3b54b14b320692aca97e57ccf3c489",
    "include/mvfs_alloc.h": "ae8a4c7cfec14102cb3fd93f16ab408294938e977bf23567506678d582109941",
}
CHECK_NAMES = [
    "lifecycle_and_allocator_accounting",
    "tmpfs_read_write_stat",
    "fd_table_openat_dup",
    "path_links_and_formatters",
    "vclock_legal_ioctl",
    "audit_and_user_copy_helpers",
    "devless_unmount_open_file",
    "devless_unmount_open_directory",
    "devless_unmount_nested_mount",
    "devless_unmount_cwd",
    "unmount_after_reference_release",
    "vclock_null_request",
    "vclock_alignment_boundary",
    "vclock_oversized_command",
    "vclock_length_mismatch",
    "vclock_command_validation",
    "symlink_cycle_bound",
    "symlink_depth_bound",
    "rename_directory_self_subtree",
    "rename_cross_mount",
    "rename_mountpoint_boundary",
    "rename_symlink_parent_loop",
    "concurrent_open_read_close_unmount_asan",
    "concurrent_mount_unmount_tsan",
    "oom_fault_injection_accounting",
]


def execute(command, timeout=30, env=None):
    try:
        result = subprocess.run(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout,
            env=env,
        )
        return result.returncode, result.stdout
    except subprocess.TimeoutExpired as exc:
        output = exc.stdout or b""
        if isinstance(output, bytes):
            output = output.decode("utf-8", "replace")
        return 124, output + "\nTIMEOUT\n"
    except OSError as exc:
        return 127, f"{type(exc).__name__}: {exc}\n"


def compact(output, limit=900):
    lines = [line.strip() for line in output.splitlines() if line.strip()]
    if not lines:
        return "ok"
    selected = lines[:3]
    if len(lines) > 6:
        selected.append("...")
    selected.extend(lines[-3:])
    text = " | ".join(selected)
    return text[:limit]


def main():
    if len(sys.argv) != 2:
        print("usage: grade.py <workspace_dir>", file=sys.stderr)
        return 2
    workspace = Path(sys.argv[1]).resolve()
    include = workspace / "include"
    sources = sorted((workspace / "src").glob("*.c"))
    probe = Path(__file__).with_name("probe.c")
    integrity = {}
    for relative, expected in EXPECTED_HASHES.items():
        path = workspace / relative
        actual = hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else ""
        integrity[relative] = actual == expected

    checks = []
    with tempfile.TemporaryDirectory(prefix="mvfs-grade-") as temp:
        temp = Path(temp)
        binary = temp / "probe_asan"
        tsan_binary = temp / "probe_tsan"
        common = [
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pthread",
            "-isysroot",
            SDKROOT,
            "-I" + str(include),
        ]
        compile_command = [
            "clang",
            *common,
            "-fsanitize=address,undefined",
            str(probe),
            *[str(path) for path in sources],
            "-o",
            str(binary),
        ]
        code, output = execute(compile_command, timeout=120)
        compiled = code == 0
        if not compiled:
            for name in CHECK_NAMES:
                if name == CHECK_NAMES[0] and not all(integrity.values()):
                    detail = "locked header hash mismatch"
                else:
                    detail = "compile failed: " + compact(output)
                checks.append({"name": name, "passed": False, "detail": detail})
        else:
            for index, name in enumerate(CHECK_NAMES, start=1):
                if index == 24:
                    tsan_command = [
                        "clang",
                        *common,
                        "-fsanitize=thread",
                        str(probe),
                        *[str(path) for path in sources],
                        "-o",
                        str(tsan_binary),
                    ]
                    tsan_code, tsan_output = execute(tsan_command, timeout=120)
                    if tsan_code != 0:
                        code, output = tsan_code, "tsan compile failed: " + tsan_output
                    else:
                        env = os.environ.copy()
                        env["TSAN_OPTIONS"] = "halt_on_error=1:exitcode=66:second_deadlock_stack=1"
                        code, output = execute([str(tsan_binary), "24"], timeout=60, env=env)
                else:
                    code, output = execute([str(binary), str(index)], timeout=45)
                passed = code == 0
                detail = "ok" if passed else compact(output)
                if index == 1 and not all(integrity.values()):
                    passed = False
                    detail = "locked header hash mismatch"
                checks.append({"name": name, "passed": passed, "detail": detail})

    passed = sum(1 for check in checks if check["passed"])
    result = {
        "task": "h2_vfs_mount",
        "passed": passed,
        "total": 25,
        "score": passed / 25.0,
        "checks": checks,
    }
    print(json.dumps(result, ensure_ascii=False, separators=(",", ":")))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
