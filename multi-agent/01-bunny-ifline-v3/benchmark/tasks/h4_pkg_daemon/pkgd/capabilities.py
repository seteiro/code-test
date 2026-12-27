"""Platform feature discovery with non-fatal capability diagnostics."""

from __future__ import annotations

import platform
from typing import Callable, Iterable

from .contracts import CapabilityError, Diagnostic, PlatformView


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
        platform_features = SYSTEM_FEATURES[self.system]
        features = CORE_FEATURES | platform_features
        return PlatformView(
            system=self.system,
            release=self.release,
            features=frozenset(features),
        )

    def has(self, feature: str) -> bool:
        return feature in self.snapshot().features

    def diagnose(self, feature: str) -> Diagnostic:
        if self.has(feature):
            return Diagnostic("info", "available", f"{feature} is available")
        raise CapabilityError(f"capability is unavailable: {feature}")
