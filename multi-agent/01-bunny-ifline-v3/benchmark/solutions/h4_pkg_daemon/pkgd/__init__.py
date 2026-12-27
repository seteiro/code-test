"""Public package daemon API."""

from .archive_fmt import archive_manifest, create_archive, extract_archive
from .capabilities import PlatformRegistry
from .config_diag import collect_diagnostics
from .contracts import (
    BindAddressError,
    BudgetExceeded,
    CapabilityError,
    DaemonConfig,
    Diagnostic,
    DownloadError,
    DownloadRequest,
    DownloadResult,
    GatewayConfig,
    GatewayError,
    GatewayStats,
    HttpResponse,
    IntegrityError,
    ManifestEntry,
    PackageManifest,
    PermanentDownloadError,
    PlatformView,
    PluginToken,
    PkgdError,
    ProcessStateError,
    RpcRequest,
    RpcResponse,
    RunningLockInfo,
    TransientDownloadError,
)
from .daemon import PkgDaemon
from .downloader import Downloader
from .integrity import hash_file, verify_file
from .manifest_v1 import load_manifest, parse_manifest, serialize_manifest
from .rpc_gateway import RpcGateway
from .running_lock import RunningLockManager
from .state_store import StateStore


__all__ = [
    "BindAddressError",
    "BudgetExceeded",
    "CapabilityError",
    "DaemonConfig",
    "Diagnostic",
    "DownloadError",
    "DownloadRequest",
    "DownloadResult",
    "Downloader",
    "GatewayConfig",
    "GatewayError",
    "GatewayStats",
    "HttpResponse",
    "IntegrityError",
    "ManifestEntry",
    "PackageManifest",
    "PermanentDownloadError",
    "PkgDaemon",
    "PkgdError",
    "PlatformRegistry",
    "PlatformView",
    "PluginToken",
    "ProcessStateError",
    "RpcGateway",
    "RpcRequest",
    "RpcResponse",
    "RunningLockInfo",
    "RunningLockManager",
    "StateStore",
    "TransientDownloadError",
    "archive_manifest",
    "collect_diagnostics",
    "create_archive",
    "extract_archive",
    "hash_file",
    "load_manifest",
    "parse_manifest",
    "serialize_manifest",
    "verify_file",
]
