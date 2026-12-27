"""Cross-platform .running lock persistence and lifecycle operations."""

from __future__ import annotations

import json
import os
import platform
import secrets
import time
from pathlib import Path

from .contracts import ProcessStateError, RunningLockInfo
from .process_guard import pid_is_alive


LOCK_VERSION = 1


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
            pid = int(payload["pid"])
            started_at = float(payload["started_at"])
            nonce = str(payload["nonce"])
            owner = str(payload.get("owner", "pkgd"))
            lock_platform = str(payload.get("platform", self.platform_name))
        except (OSError, ValueError, TypeError, KeyError, json.JSONDecodeError):
            return None
        if pid <= 0 or not nonce or started_at <= 0:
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
        if target.exists():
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
        target.write_text(json.dumps(payload, sort_keys=True), encoding="utf-8")
        return info

    def release(
        self,
        path: Path | str,
        *,
        pid: int | None = None,
        nonce: str | None = None,
        force: bool = False,
    ) -> bool:
        del pid, nonce, force
        target = Path(path)
        if not target.exists():
            return False
        return False

    def uninstall(self, path: Path | str) -> bool:
        target = Path(path)
        if not target.exists():
            return False
        return False

    def reap_stale(self, path: Path | str) -> bool:
        return self.uninstall(path)
