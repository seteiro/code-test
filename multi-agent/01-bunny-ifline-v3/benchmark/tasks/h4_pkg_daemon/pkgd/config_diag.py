"""Configuration diagnostics that remain usable on partial platforms."""

from __future__ import annotations

from pathlib import Path

from .capabilities import SYSTEM_FEATURES
from .contracts import DaemonConfig, Diagnostic, PlatformView


def collect_diagnostics(
    config: DaemonConfig, view: PlatformView
) -> tuple[Diagnostic, ...]:
    diagnostics: list[Diagnostic] = []
    if view.system not in SYSTEM_FEATURES:
        diagnostics.append(
            Diagnostic(
                "warning",
                "platform.partial",
                f"no platform-specific extensions for {view.system}",
            )
        )
    for feature in sorted(view.features):
        if feature.startswith("running-lock.") and view.system == "unknown":
            diagnostics.append(
                Diagnostic("warning", "lock.portable", f"using portable mode for {feature}")
            )
    if config.gateway.host not in {"127.0.0.1", "localhost", "::1"}:
        diagnostics.append(
            Diagnostic("error", "gateway.bind", "gateway must listen on a loopback address")
        )
    if config.install_timeout <= 0:
        diagnostics.append(
            Diagnostic("error", "install.timeout", "installation timeout must be positive")
        )
    if not str(config.root).strip():
        diagnostics.append(
            Diagnostic("error", "root.path", "daemon root cannot be empty")
        )
    return tuple(diagnostics)


def validate_config(config: DaemonConfig, view: PlatformView) -> None:
    errors = [item for item in collect_diagnostics(config, view) if item.severity == "error"]
    if errors:
        raise ValueError("; ".join(item.message for item in errors))


def root_layout(root: Path | str) -> dict[str, Path]:
    base = Path(root)
    return {
        "packages": base / "packages",
        "staging": base / ".staging",
        "state": base / "state",
        "logs": base / "logs",
    }


def format_diagnostic(item: Diagnostic) -> str:
    return f"{item.severity.upper()} {item.code}: {item.message}"
