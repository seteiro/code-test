"""Package daemon composition root and plugin lifecycle façade."""

from __future__ import annotations

import re
import shutil
import time
from pathlib import Path
from typing import Any

from .archive_fmt import extract_archive
from .capabilities import PlatformRegistry
from .config_diag import root_layout, validate_config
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
        self.state.update({"started": True, "platform": view.system})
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
        if target.exists():
            return target
        time.sleep(0.03)
        target.mkdir(parents=True)
        with self.telemetry.measure("install"):
            extract_archive(archive_path, target)
            manifest = manifest_for_directory(target, name=name, version=version)
            (target / "manifest.json").write_text(
                serialize_manifest(manifest), encoding="utf-8"
            )
        self.telemetry.increment("packages.installed")
        return target

    def install_download(
        self, request: DownloadRequest, name: str, version: str = "1.0.0"
    ) -> Path:
        result = self.downloader.download(request)
        self.telemetry.observe("download", 0.0)
        return self.install_package(result.destination, name, version)

    def uninstall(self, name: str) -> bool:
        if not PACKAGE_NAME.fullmatch(name):
            raise ValueError("invalid package name")
        target = self.layout["packages"] / name
        if not target.exists():
            return False
        lock_path = target / ".running"
        if self.locks.uninstall(lock_path):
            pass
        elif lock_path.exists():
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
