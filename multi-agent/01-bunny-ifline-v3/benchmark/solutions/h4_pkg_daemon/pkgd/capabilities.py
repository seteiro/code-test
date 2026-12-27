"""Platform feature discovery with non-fatal capability diagnostics."""

from __future__ import annotations

import platform
from typing import Callable, Iterable

from .contracts import Diagnostic, PlatformView


CORE_FEATURES = frozenset({"download", "integrity", "config", "plugin.rpc"})
SYSTEM_FEATURES = {
    "windows": frozenset({"running-lock.windows", "process.job", "plugin.pipe"}),
    "darwin": frozenset({"running-lock.posix", "process.kqueue", "plugin.socket"}),
    "linux": frozenset({"running-lock.posix", "process.pidfd", "plugin.socket"}),
}


class PlatformRegistry:
    def __init__(
        self,
        system: str | None = None,
        *,
        release: str | None = None,
        disabled: Iterable[str] = (),
        probe: Callable[[str], bool] | None = None,
    ) -> None:
        self.system = (system or platform.system()).lower()
        self.release = platform.release() if release is None else release
        self.disabled = frozenset(disabled)
        self._probe = probe

    def snapshot(self) -> PlatformView:
        platform_features = SYSTEM_FEATURES.get(self.system, frozenset())
        features = set(CORE_FEATURES | platform_features)
        diagnostics: list[Diagnostic] = []
        if self.system not in SYSTEM_FEATURES:
            diagnostics.append(
                Diagnostic(
                    "warning",
                    "platform.partial",
                    f"no platform-specific extensions for {self.system}",
                )
            )
        for feature in sorted(self.disabled):
            features.discard(feature)
            diagnostics.append(
                Diagnostic("warning", "capability.disabled", f"{feature} is disabled")
            )
        if self._probe is not None:
            for feature in sorted(tuple(features)):
                try:
                    available = bool(self._probe(feature))
                except Exception:
                    available = False
                if not available:
                    features.discard(feature)
                    diagnostics.append(
                        Diagnostic(
                            "warning",
                            "capability.unavailable",
                            f"{feature} is not usable on this host",
                        )
                    )
        return PlatformView(
            system=self.system,
            release=self.release,
            features=frozenset(features),
            diagnostics=tuple(diagnostics),
        )

    def has(self, feature: str) -> bool:
        return feature in self.snapshot().features

    def diagnose(self, feature: str) -> Diagnostic:
        view = self.snapshot()
        if feature in view.features:
            return Diagnostic("info", "available", f"{feature} is available")
        for item in view.diagnostics:
            if feature in item.message:
                return item
        return Diagnostic(
            "warning", "capability.unavailable", f"{feature} is unavailable"
        )
