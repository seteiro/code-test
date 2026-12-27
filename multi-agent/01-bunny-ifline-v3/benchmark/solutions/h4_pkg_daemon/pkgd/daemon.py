"""Package daemon composition root and plugin lifecycle façade."""

from __future__ import annotations

import os
import re
import shutil
import tempfile
import threading
from dataclasses import asdict
from pathlib import Path
from typing import Any

from .archive_fmt import extract_archive
from .capabilities import PlatformRegistry
from .config_diag import collect_diagnostics, root_layout, validate_config
from .contracts import (
    DaemonConfig,
    DownloadRequest,
    ProcessStateError,
    RpcRequest,
)
from .downloader import Downloader
from .manifest_v1 import manifest_for_directory, serialize_manifest
from .rpc_gateway import RpcGateway
from .running_lock import RunningLockManager
from .state_store import StateStore
from .telemetry import Telemetry


PACKAGE_NAME = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
_INSTALL_LOCKS: dict[str, threading.Lock] = {}
_INSTALL_LOCKS_GUARD = threading.Lock()


def _install_lock(root: Path, name: str) -> threading.Lock:
    key = str((root / "packages" / name).absolute())
    with _INSTALL_LOCKS_GUARD:
        return _INSTALL_LOCKS.setdefault(key, threading.Lock())


class PkgDaemon:
    def __init__(self, config: DaemonConfig, *, downloader: Downloader | None = None) -> None:
        self.config = config
        self.root = Path(config.root)
        self.layout = root_layout(self.root)
        self.registry = PlatformRegistry(config.platform)
        self.downloader = downloader or Downloader()
        self.locks = RunningLockManager(platform_name=config.platform)
        self.gateway = RpcGateway(config.gateway, self._dispatch)
        self.state = StateStore(self.layout["state"] / "daemon.json")
        self.telemetry = Telemetry()
        self._started = False

    def start(self) -> "PkgDaemon":
        view = self.registry.snapshot()
        validate_config(self.config, view)
        for path in self.layout.values():
            path.mkdir(parents=True, exist_ok=True)
        diagnostics = collect_diagnostics(self.config, view)
        self.state.update(
            {
                "started": True,
                "platform": view.system,
                "diagnostics": [asdict(item) for item in diagnostics],
            }
        )
        self.gateway.start()
        self._started = True
        return self

    def stop(self) -> None:
        self.gateway.stop()
        if self._started:
            self.state.update({"started": False})
        self._started = False

    def install_package(
        self, archive_path: Path | str, name: str, version: str = "1.0.0"
    ) -> Path:
        if not PACKAGE_NAME.fullmatch(name):
            raise ValueError("invalid package name")
        target = self.layout["packages"] / name
        with _install_lock(self.root, name):
            if target.exists():
                return target
            self.layout["staging"].mkdir(parents=True, exist_ok=True)
            target.parent.mkdir(parents=True, exist_ok=True)
            staging = Path(
                tempfile.mkdtemp(prefix=f".{name}.", dir=str(self.layout["staging"]))
            )
            try:
                with self.telemetry.measure("install"):
                    extract_archive(archive_path, staging)
                    manifest = manifest_for_directory(staging, name=name, version=version)
                    (staging / "manifest.json").write_text(
                        serialize_manifest(manifest), encoding="utf-8"
                    )
                    os.replace(staging, target)
                self.telemetry.increment("packages.installed")
                return target
            finally:
                shutil.rmtree(staging, ignore_errors=True)

    def install_download(
        self, request: DownloadRequest, name: str, version: str = "1.0.0"
    ) -> Path:
        with self.telemetry.measure("download"):
            result = self.downloader.download(request)
        return self.install_package(result.destination, name, version)

    def uninstall(self, name: str) -> bool:
        if not PACKAGE_NAME.fullmatch(name):
            raise ValueError("invalid package name")
        target = self.layout["packages"] / name
        if not target.exists():
            return False
        lock_path = target / ".running"
        if not self.locks.uninstall(lock_path) and lock_path.exists():
            raise ProcessStateError(f"package process is still running: {name}")
        shutil.rmtree(target)
        self.telemetry.increment("packages.removed")
        return True

    def status(self) -> dict[str, Any]:
        view = self.registry.snapshot()
        return {
            "started": self._started,
            "root": str(self.root),
            "platform": view.system,
            "features": sorted(view.features),
            "diagnostics": [asdict(item) for item in view.diagnostics],
            "packages": sorted(path.name for path in self.layout["packages"].glob("*")),
            "gateway": self.gateway.address,
            "telemetry": self.telemetry.snapshot(),
        }

    def _dispatch(self, request: RpcRequest) -> Any:
        if request.method == "ping":
            return {"pong": True}
        if request.method == "capabilities":
            return sorted(self.registry.snapshot().features)
        if request.method == "status":
            return self.status()
        raise ValueError(f"unknown method: {request.method}")

    def __enter__(self) -> "PkgDaemon":
        return self.start()

    def __exit__(self, exc_type, exc, traceback) -> None:
        self.stop()
