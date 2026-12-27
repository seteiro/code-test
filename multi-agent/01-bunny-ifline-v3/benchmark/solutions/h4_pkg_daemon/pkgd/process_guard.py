"""Process liveness probes and child lifecycle bookkeeping."""

from __future__ import annotations

import os
import subprocess
import sys
import time
from pathlib import Path
from threading import Lock
from typing import Iterable


def _windows_process_active(pid: int) -> bool:
    import ctypes
    from ctypes import wintypes

    query_limited = 0x1000
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel32.OpenProcess(query_limited, False, pid)
    if not handle:
        return ctypes.get_last_error() == 5
    try:
        exit_code = wintypes.DWORD()
        if not kernel32.GetExitCodeProcess(handle, ctypes.byref(exit_code)):
            return True
        return exit_code.value == 259
    finally:
        kernel32.CloseHandle(handle)


def _posix_process_state(pid: int) -> str:
    proc_stat = Path(f"/proc/{pid}/stat")
    try:
        text = proc_stat.read_text(encoding="ascii")
        closing = text.rfind(")")
        return text[closing + 2 :].split(" ", 1)[0]
    except (OSError, IndexError):
        pass
    try:
        completed = subprocess.run(
            ["ps", "-o", "stat=", "-p", str(pid)],
            capture_output=True,
            text=True,
            timeout=1.0,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return ""
    if completed.returncode != 0:
        return ""
    return completed.stdout.strip()


def pid_is_alive(pid: int) -> bool:
    """Return false for absent processes and for processes already exited."""
    if pid <= 0:
        return False
    if os.name == "nt":
        return _windows_process_active(pid)
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return False
    state = _posix_process_state(pid)
    return not state.startswith("Z")


class ChildProcessSupervisor:
    def __init__(self) -> None:
        self._children: dict[str, subprocess.Popen] = {}
        self._lock = Lock()

    def spawn(
        self,
        command: Iterable[str],
        *,
        name: str | None = None,
        cwd: Path | str | None = None,
    ) -> subprocess.Popen:
        child_name = name or f"child-{time.time_ns()}"
        process = subprocess.Popen(
            list(command),
            cwd=cwd,
        )
        with self._lock:
            self._children[child_name] = process
        return process

    def children(self) -> tuple[subprocess.Popen, ...]:
        with self._lock:
            return tuple(self._children.values())

    def reap(self) -> list[subprocess.Popen]:
        reaped: list[subprocess.Popen] = []
        with self._lock:
            for name, process in list(self._children.items()):
                if process.poll() is not None:
                    reaped.append(process)
                    del self._children[name]
        return reaped

    def stop_child(self, process: subprocess.Popen, *, timeout: float = 2.0) -> None:
        if process.poll() is not None:
            return
        process.terminate()
        try:
            process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=timeout)

    def stop_all(self, *, timeout: float = 2.0) -> None:
        for process in self.children():
            self.stop_child(process, timeout=timeout)
        self.reap()

    def __enter__(self) -> "ChildProcessSupervisor":
        return self

    def __exit__(self, exc_type, exc, traceback) -> None:
        self.stop_all()


def process_description(pid: int) -> str:
    return f"pid={pid} platform={sys.platform}"
