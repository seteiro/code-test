"""Cross-platform .running lock persistence and lifecycle operations."""

from __future__ import annotations

import json
import math
import os
import platform
import secrets
import tempfile
import threading
import time
from pathlib import Path

from .contracts import ProcessStateError, RunningLockInfo
from .process_guard import pid_is_alive


LOCK_VERSION = 1
_PATH_LOCKS: dict[str, threading.Lock] = {}
_PATH_LOCKS_GUARD = threading.Lock()


def _path_lock(path: Path) -> threading.Lock:
    key = str(path.absolute())
    with _PATH_LOCKS_GUARD:
        return _PATH_LOCKS.setdefault(key, threading.Lock())


class RunningLockManager:
    def __init__(
        self,
        *,
        platform_name: str | None = None,
        clock=time.time,
        probe=pid_is_alive,
    ) -> None:
        self.platform_name = platform_name or platform.system()
        self._clock = clock
        self._probe = probe

    def inspect(self, path: Path | str) -> RunningLockInfo | None:
        target = Path(path)
        if not target.exists():
            return None
        try:
            payload = json.loads(target.read_text(encoding="utf-8"))
            if not isinstance(payload, dict):
                return None
            if int(payload.get("version", LOCK_VERSION)) != LOCK_VERSION:
                return None
            pid = int(payload["pid"])
            started_at = float(payload["started_at"])
            nonce = str(payload["nonce"])
            owner = str(payload.get("owner", "pkgd"))
            lock_platform = str(payload.get("platform", self.platform_name))
        except (OSError, ValueError, TypeError, KeyError, json.JSONDecodeError):
            return None
        if (
            pid <= 0
            or not nonce
            or not math.isfinite(started_at)
            or started_at <= 0
        ):
            return None
        return RunningLockInfo(
            pid=pid,
            started_at=started_at,
            nonce=nonce,
            owner=owner,
            platform=lock_platform,
        )

    def acquire(
        self, path: Path | str, *, pid: int | None = None, owner: str = "pkgd"
    ) -> RunningLockInfo:
        target = Path(path)
        with _path_lock(target):
            if target.exists():
                existing = self.inspect(target)
                if existing is not None and self._probe(existing.pid):
                    raise ProcessStateError(f"running lock already exists: {target}")
            target.parent.mkdir(parents=True, exist_ok=True)
            info = RunningLockInfo(
                pid=os.getpid() if pid is None else int(pid),
                started_at=self._clock(),
                nonce=secrets.token_hex(16),
                owner=owner,
                platform=self.platform_name,
            )
            payload = {
                "version": LOCK_VERSION,
                "pid": info.pid,
                "started_at": info.started_at,
                "nonce": info.nonce,
                "owner": info.owner,
                "platform": info.platform,
            }
            self._write_atomic(target, payload)
            return info

    def release(
        self,
        path: Path | str,
        *,
        pid: int | None = None,
        nonce: str | None = None,
        force: bool = False,
    ) -> bool:
        del force
        target = Path(path)
        with _path_lock(target):
            if not target.exists():
                return False
            info = self.inspect(target)
            if info is not None and self._probe(info.pid):
                if (
                    pid is None
                    or nonce is None
                    or info.pid != pid
                    or info.nonce != nonce
                ):
                    return False
            try:
                target.unlink()
            except FileNotFoundError:
                return False
            return True

    def uninstall(self, path: Path | str) -> bool:
        target = Path(path)
        with _path_lock(target):
            if not target.exists():
                return False
            info = self.inspect(target)
            if info is not None and self._probe(info.pid):
                return False
            try:
                target.unlink()
            except FileNotFoundError:
                return False
            return True

    def reap_stale(self, path: Path | str) -> bool:
        return self.uninstall(path)

    @staticmethod
    def _write_atomic(target: Path, payload: dict[str, object]) -> None:
        descriptor, name = tempfile.mkstemp(
            prefix=f".{target.name}.", suffix=".tmp", dir=str(target.parent)
        )
        staged = Path(name)
        try:
            with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
                json.dump(payload, stream, ensure_ascii=False, sort_keys=True)
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(staged, target)
        except BaseException:
            staged.unlink(missing_ok=True)
            raise
