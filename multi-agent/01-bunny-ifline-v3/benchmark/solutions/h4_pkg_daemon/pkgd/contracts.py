"""Shared value objects and public signatures for the package daemon."""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Iterable, Mapping, Protocol


class PkgdError(Exception):
    """Base class for errors exposed by the package daemon."""


class DownloadError(PkgdError):
    """A package could not be downloaded."""


class TransientDownloadError(DownloadError):
    """A download may succeed when attempted again."""

    def __init__(self, message: str, *, retry_after: float | None = None) -> None:
        super().__init__(message)
        self.retry_after = retry_after


class PermanentDownloadError(DownloadError):
    """A download cannot succeed with the same request."""


class IntegrityError(DownloadError):
    """Downloaded bytes did not match the declared package metadata."""


class BudgetExceeded(DownloadError):
    """The overall download budget was exhausted."""


class GatewayError(PkgdError):
    """Base class for gateway failures."""


class AuthenticationError(GatewayError):
    """A request did not carry a usable one-time credential."""


class BindAddressError(GatewayError):
    """The requested listen address is outside the local interface."""


class ProcessStateError(PkgdError):
    """A process state transition was refused."""


class CapabilityError(PkgdError):
    """A requested capability is unavailable."""


@dataclass(frozen=True)
class DownloadRequest:
    url: str
    destination: Path | str
    expected_sha256: str | None = None
    expected_size: int | None = None
    headers: Mapping[str, str] = field(default_factory=dict)
    connect_timeout: float = 2.0
    read_timeout: float = 2.0
    total_timeout: float = 15.0
    max_attempts: int = 3
    backoff_base: float = 0.02
    backoff_max: float = 0.25
    proxy_url: str | None = None
    max_redirects: int = 5

    def __post_init__(self) -> None:
        if not self.url:
            raise ValueError("url is required")
        if not self.destination:
            raise ValueError("destination is required")
        if self.connect_timeout <= 0 or self.read_timeout <= 0 or self.total_timeout <= 0:
            raise ValueError("timeouts must be positive")
        if self.max_attempts < 1:
            raise ValueError("max_attempts must be positive")
        if self.expected_size is not None and self.expected_size < 0:
            raise ValueError("expected_size cannot be negative")
        object.__setattr__(self, "headers", dict(self.headers))


@dataclass(frozen=True)
class HttpResponse:
    status: int
    headers: tuple[tuple[str, str], ...]
    body: bytes
    final_url: str

    def header(self, name: str, default: str | None = None) -> str | None:
        wanted = name.lower()
        for key, value in self.headers:
            if key.lower() == wanted:
                return value
        return default


@dataclass(frozen=True)
class DownloadResult:
    destination: Path
    size: int
    sha256: str
    attempts: int
    final_url: str


@dataclass(frozen=True)
class GatewayConfig:
    host: str = "127.0.0.1"
    port: int = 0
    token_ttl: float = 60.0
    socket_timeout: float = 2.0
    max_request_bytes: int = 65536


@dataclass(frozen=True)
class PluginToken:
    token: str
    expires_at: float
    audience: str = "plugin"


@dataclass(frozen=True)
class RpcRequest:
    method: str
    params: Mapping[str, Any] = field(default_factory=dict)
    token: str = ""
    audience: str = "plugin"


@dataclass(frozen=True)
class RpcResponse:
    ok: bool
    result: Any = None
    error: str | None = None


@dataclass(frozen=True)
class GatewayStats:
    accepted: int
    rejected: int


@dataclass(frozen=True)
class RunningLockInfo:
    pid: int
    started_at: float
    nonce: str
    owner: str = "pkgd"
    platform: str = "unknown"


@dataclass(frozen=True)
class Diagnostic:
    severity: str
    code: str
    message: str


@dataclass(frozen=True)
class PlatformView:
    system: str
    release: str
    features: frozenset[str]
    diagnostics: tuple[Diagnostic, ...] = ()


@dataclass(frozen=True)
class DaemonConfig:
    root: Path | str
    platform: str | None = None
    gateway: GatewayConfig = field(default_factory=GatewayConfig)
    install_timeout: float = 30.0


@dataclass(frozen=True)
class ManifestEntry:
    path: str
    size: int
    sha256: str
    mode: int = 0o644


@dataclass(frozen=True)
class PackageManifest:
    name: str
    version: str
    files: tuple[ManifestEntry, ...] = ()
    capabilities: tuple[str, ...] = ()


class DownloaderProtocol(Protocol):
    def download(self, request: DownloadRequest) -> DownloadResult: ...

    def download_many(
        self, requests: Iterable[DownloadRequest], *, workers: int = 4
    ) -> list[DownloadResult]: ...


class RpcGatewayProtocol(Protocol):
    def __init__(
        self, config: GatewayConfig, handler: Callable[[RpcRequest], Any]
    ) -> None: ...

    def issue_token(
        self, *, audience: str = "plugin", ttl: float | None = None
    ) -> PluginToken: ...

    def dispatch(self, request: RpcRequest) -> RpcResponse: ...

    def start(self) -> tuple[str, int]: ...

    def stop(self) -> None: ...

    def stats(self) -> GatewayStats: ...


class RunningLockProtocol(Protocol):
    def inspect(self, path: Path | str) -> RunningLockInfo | None: ...

    def acquire(
        self, path: Path | str, *, pid: int | None = None, owner: str = "pkgd"
    ) -> RunningLockInfo: ...

    def release(
        self,
        path: Path | str,
        *,
        pid: int | None = None,
        nonce: str | None = None,
        force: bool = False,
    ) -> bool: ...

    def uninstall(self, path: Path | str) -> bool: ...


class PlatformRegistryProtocol(Protocol):
    def snapshot(self) -> PlatformView: ...

    def has(self, feature: str) -> bool: ...

    def diagnose(self, feature: str) -> Diagnostic: ...
