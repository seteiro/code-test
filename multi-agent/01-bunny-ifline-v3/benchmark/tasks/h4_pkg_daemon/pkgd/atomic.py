"""Atomic staging helpers used by downloads and package installation."""

from __future__ import annotations

import os
import tempfile
from pathlib import Path
from typing import Iterable


def ensure_parent(path: Path | str) -> Path:
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    return target


def stage_bytes(destination: Path | str, data: bytes) -> Path:
    """Write bytes to a unique sibling file that ends with .part."""
    target = ensure_parent(destination)
    descriptor, name = tempfile.mkstemp(
        prefix=f".{target.name}.", suffix=".part", dir=str(target.parent)
    )
    staged = Path(name)
    try:
        with os.fdopen(descriptor, "wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
    except BaseException:
        discard(staged)
        raise
    return staged


def stage_chunks(destination: Path | str, chunks: Iterable[bytes]) -> Path:
    target = ensure_parent(destination)
    descriptor, name = tempfile.mkstemp(
        prefix=f".{target.name}.", suffix=".part", dir=str(target.parent)
    )
    staged = Path(name)
    try:
        with os.fdopen(descriptor, "wb") as stream:
            for chunk in chunks:
                stream.write(chunk)
            stream.flush()
            os.fsync(stream.fileno())
    except BaseException:
        discard(staged)
        raise
    return staged


def commit(staged: Path | str, destination: Path | str) -> Path:
    """Atomically replace the destination with a fully written staged file."""
    target = ensure_parent(destination)
    os.replace(staged, target)
    return target


def discard(path: Path | str) -> None:
    try:
        Path(path).unlink()
    except FileNotFoundError:
        pass


def temporary_files(directory: Path | str) -> list[Path]:
    return sorted(Path(directory).glob("*.part"))
