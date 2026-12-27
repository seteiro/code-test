"""Streaming SHA256 and size verification for staged package files."""

from __future__ import annotations

import hashlib
import hmac
import os
from pathlib import Path

from .contracts import IntegrityError


CHUNK_SIZE = 128 * 1024


def normalize_digest(value: str | None) -> str | None:
    if value is None:
        return None
    digest = value.strip().lower()
    if len(digest) != 64 or any(ch not in "0123456789abcdef" for ch in digest):
        raise ValueError("sha256 must contain 64 hexadecimal characters")
    return digest


def hash_file(path: Path | str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        while True:
            chunk = stream.read(CHUNK_SIZE)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def hash_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def file_size(path: Path | str) -> int:
    return os.path.getsize(path)


def verify_file(
    path: Path | str,
    *,
    expected_sha256: str | None = None,
    expected_size: int | None = None,
) -> str:
    """Verify a complete file and return its SHA256 digest."""
    target = Path(path)
    expected_digest = normalize_digest(expected_sha256)
    if expected_size is not None and target.stat().st_size != expected_size:
        raise IntegrityError(
            f"size mismatch: expected {expected_size}, got {target.stat().st_size}"
        )
    actual_digest = hash_file(target)
    if expected_digest is not None and not hmac.compare_digest(
        actual_digest, expected_digest
    ):
        raise IntegrityError("sha256 mismatch")
    return actual_digest


def verify_bytes(
    data: bytes,
    *,
    expected_sha256: str | None = None,
    expected_size: int | None = None,
) -> str:
    if expected_size is not None and len(data) != expected_size:
        raise IntegrityError(
            f"size mismatch: expected {expected_size}, got {len(data)}"
        )
    digest = hash_bytes(data)
    expected_digest = normalize_digest(expected_sha256)
    if expected_digest is not None and not hmac.compare_digest(digest, expected_digest):
        raise IntegrityError("sha256 mismatch")
    return digest
