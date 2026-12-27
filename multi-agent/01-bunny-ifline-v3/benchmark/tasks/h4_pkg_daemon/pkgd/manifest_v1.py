"""Version 1 package manifest parsing and generation."""

from __future__ import annotations

import json
from pathlib import Path, PurePosixPath
from typing import Any

from .contracts import ManifestEntry, PackageManifest
from .integrity import hash_file, normalize_digest


SCHEMA = "pkgd.manifest/v1"


def _safe_relative(value: str) -> str:
    path = PurePosixPath(value)
    if not value or path.is_absolute() or ".." in path.parts:
        raise ValueError("manifest paths must be relative")
    return path.as_posix()


def parse_manifest(data: bytes | str) -> PackageManifest:
    try:
        payload = json.loads(data)
    except (json.JSONDecodeError, UnicodeDecodeError) as exc:
        raise ValueError("manifest is not valid JSON") from exc
    if not isinstance(payload, dict) or payload.get("schema") != SCHEMA:
        raise ValueError("unsupported manifest schema")
    name = payload.get("name")
    version = payload.get("version")
    if not isinstance(name, str) or not name.strip():
        raise ValueError("manifest name is required")
    if not isinstance(version, str) or not version.strip():
        raise ValueError("manifest version is required")
    raw_files = payload.get("files", [])
    if not isinstance(raw_files, list):
        raise ValueError("manifest files must be a list")
    entries: list[ManifestEntry] = []
    seen: set[str] = set()
    for raw in raw_files:
        if not isinstance(raw, dict):
            raise ValueError("manifest entry must be an object")
        relative = _safe_relative(str(raw.get("path", "")))
        if relative in seen:
            raise ValueError(f"duplicate manifest path: {relative}")
        seen.add(relative)
        size = int(raw.get("size", -1))
        if size < 0:
            raise ValueError("manifest entry size cannot be negative")
        digest = normalize_digest(str(raw.get("sha256", "")))
        if digest is None:
            raise ValueError("manifest entry sha256 is required")
        entries.append(
            ManifestEntry(
                path=relative,
                size=size,
                sha256=digest,
                mode=int(raw.get("mode", 0o644)),
            )
        )
    capabilities = payload.get("capabilities", [])
    if not isinstance(capabilities, list) or not all(
        isinstance(item, str) for item in capabilities
    ):
        raise ValueError("manifest capabilities must be strings")
    return PackageManifest(
        name=name.strip(),
        version=version.strip(),
        files=tuple(entries),
        capabilities=tuple(capabilities),
    )


def serialize_manifest(manifest: PackageManifest) -> str:
    payload = {
        "schema": SCHEMA,
        "name": manifest.name,
        "version": manifest.version,
        "capabilities": list(manifest.capabilities),
        "files": [
            {
                "path": entry.path,
                "size": entry.size,
                "sha256": entry.sha256,
                "mode": entry.mode,
            }
            for entry in manifest.files
        ],
    }
    return json.dumps(payload, ensure_ascii=False, indent=2, sort_keys=True)


def load_manifest(path: Path | str) -> PackageManifest:
    return parse_manifest(Path(path).read_text(encoding="utf-8"))


def manifest_for_directory(
    root: Path | str, *, name: str, version: str, capabilities: tuple[str, ...] = ()
) -> PackageManifest:
    base = Path(root)
    entries: list[ManifestEntry] = []
    for path in sorted(base.rglob("*")):
        if not path.is_file() or path.name == ".running":
            continue
        relative = path.relative_to(base).as_posix()
        entries.append(
            ManifestEntry(
                path=relative,
                size=path.stat().st_size,
                sha256=hash_file(path),
                mode=path.stat().st_mode & 0o777,
            )
        )
    return PackageManifest(
        name=name,
        version=version,
        files=tuple(entries),
        capabilities=capabilities,
    )


def entry_dict(entry: ManifestEntry) -> dict[str, Any]:
    return {
        "path": entry.path,
        "size": entry.size,
        "sha256": entry.sha256,
        "mode": entry.mode,
    }
