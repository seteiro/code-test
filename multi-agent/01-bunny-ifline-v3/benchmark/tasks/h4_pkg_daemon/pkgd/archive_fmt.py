"""Portable ZIP package creation and constrained extraction."""

from __future__ import annotations

import stat
import zipfile
from pathlib import Path, PurePosixPath

from .integrity import hash_file


ARCHIVE_SUFFIX = ".pkg.zip"


def create_archive(
    destination: Path | str, files: dict[str, bytes], *, compression: int = zipfile.ZIP_DEFLATED
) -> Path:
    target = Path(destination)
    target.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(target, "w", compression=compression) as archive:
        for name, data in sorted(files.items()):
            _validate_member(name)
            info = zipfile.ZipInfo(name)
            info.compress_type = compression
            info.external_attr = (stat.S_IFREG | 0o644) << 16
            archive.writestr(info, data)
    return target


def _validate_member(name: str) -> None:
    path = PurePosixPath(name)
    if not name or path.is_absolute() or ".." in path.parts or "\\" in name:
        raise ValueError("archive member path is not relative")


def extract_archive(archive_path: Path | str, destination: Path | str) -> list[Path]:
    source = Path(archive_path)
    target = Path(destination)
    target.mkdir(parents=True, exist_ok=True)
    written: list[Path] = []
    with zipfile.ZipFile(source, "r") as archive:
        for info in archive.infolist():
            _validate_member(info.filename)
            if info.is_dir():
                (target / info.filename).mkdir(parents=True, exist_ok=True)
                continue
            mode = info.external_attr >> 16
            if stat.S_ISLNK(mode):
                raise ValueError("archive links are not supported")
            output = target.joinpath(*PurePosixPath(info.filename).parts)
            output.parent.mkdir(parents=True, exist_ok=True)
            with archive.open(info, "r") as reader, open(output, "wb") as writer:
                while True:
                    chunk = reader.read(128 * 1024)
                    if not chunk:
                        break
                    writer.write(chunk)
            written.append(output)
    return written


def archive_manifest(archive_path: Path | str) -> dict[str, object]:
    source = Path(archive_path)
    with zipfile.ZipFile(source, "r") as archive:
        names = tuple(archive.namelist())
    return {
        "path": str(source),
        "size": source.stat().st_size,
        "sha256": hash_file(source),
        "members": names,
    }


def is_archive(path: Path | str) -> bool:
    candidate = Path(path)
    if not candidate.is_file():
        return False
    return zipfile.is_zipfile(candidate)
