"""Atomic JSON state storage shared by daemon components."""

from __future__ import annotations

import json
import os
import tempfile
from pathlib import Path
from threading import RLock
from typing import Any


class StateStore:
    def __init__(self, path: Path | str) -> None:
        self.path = Path(path)
        self._lock = RLock()

    def read(self, default: dict[str, Any] | None = None) -> dict[str, Any]:
        with self._lock:
            if not self.path.exists():
                return dict(default or {})
            try:
                payload = json.loads(self.path.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError):
                return dict(default or {})
            if not isinstance(payload, dict):
                return dict(default or {})
            return payload

    def write(self, payload: dict[str, Any]) -> None:
        if not isinstance(payload, dict):
            raise TypeError("state payload must be an object")
        with self._lock:
            self.path.parent.mkdir(parents=True, exist_ok=True)
            descriptor, name = tempfile.mkstemp(
                prefix=f".{self.path.name}.", suffix=".tmp", dir=str(self.path.parent)
            )
            staged = Path(name)
            try:
                with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
                    json.dump(payload, stream, ensure_ascii=False, sort_keys=True)
                    stream.flush()
                    os.fsync(stream.fileno())
                os.replace(staged, self.path)
            except BaseException:
                staged.unlink(missing_ok=True)
                raise

    def update(self, values: dict[str, Any]) -> dict[str, Any]:
        with self._lock:
            payload = self.read()
            payload.update(values)
            self.write(payload)
            return payload

    def clear(self) -> bool:
        with self._lock:
            try:
                self.path.unlink()
            except FileNotFoundError:
                return False
            return True


def read_json(path: Path | str, default: Any = None) -> Any:
    try:
        return json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return default


def write_json(path: Path | str, payload: Any) -> None:
    StateStore(path).write(payload)
