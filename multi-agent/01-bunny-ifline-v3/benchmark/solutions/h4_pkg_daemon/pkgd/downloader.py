"""Concurrent package downloader built on the shared HTTP transport."""

from __future__ import annotations

import concurrent.futures
import threading
import time
from pathlib import Path
from typing import Iterable

from .atomic import commit, discard, stage_bytes
from .contracts import (
    BudgetExceeded,
    DownloadError,
    DownloadRequest,
    DownloadResult,
    IntegrityError,
    PermanentDownloadError,
    TransientDownloadError,
)
from .http_client import HttpTransport
from .integrity import verify_file
from .retry import classify_status, pause, retry_delay


_PATH_LOCKS: dict[str, threading.Lock] = {}
_PATH_LOCKS_GUARD = threading.Lock()


def _path_lock(destination: Path) -> threading.Lock:
    key = str(destination.absolute())
    with _PATH_LOCKS_GUARD:
        return _PATH_LOCKS.setdefault(key, threading.Lock())


class Downloader:
    def __init__(self, *, transport: HttpTransport | None = None) -> None:
        self.transport = transport

    def download(self, request: DownloadRequest) -> DownloadResult:
        destination = Path(request.destination)
        destination.parent.mkdir(parents=True, exist_ok=True)
        with _path_lock(destination):
            existing = self._verified_existing(destination, request)
            if existing is not None:
                return existing
            return self._download_locked(request, destination)

    def _download_locked(
        self, request: DownloadRequest, destination: Path
    ) -> DownloadResult:
        deadline = time.monotonic() + request.total_timeout
        last_transient: TransientDownloadError | None = None
        for attempt in range(1, request.max_attempts + 1):
            if time.monotonic() >= deadline:
                raise BudgetExceeded("total download budget exhausted")
            try:
                response = self._transport_for(request).request(
                    "GET",
                    request.url,
                    headers=dict(request.headers),
                    deadline=deadline,
                    max_redirects=request.max_redirects,
                )
                classify_status(response.status, response.header("Retry-After"))
                staged = stage_bytes(destination, response.body)
                try:
                    digest = verify_file(
                        staged,
                        expected_sha256=request.expected_sha256,
                        expected_size=request.expected_size,
                    )
                    commit(staged, destination)
                except BaseException:
                    discard(staged)
                    raise
                return DownloadResult(
                    destination=destination,
                    size=destination.stat().st_size,
                    sha256=digest,
                    attempts=attempt,
                    final_url=response.final_url,
                )
            except (PermanentDownloadError, IntegrityError, BudgetExceeded):
                raise
            except TransientDownloadError as exc:
                last_transient = exc
                if attempt >= request.max_attempts:
                    raise
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise BudgetExceeded("total download budget exhausted") from exc
                delay = retry_delay(
                    attempt,
                    request.backoff_base,
                    request.backoff_max,
                    exc.retry_after,
                )
                if delay >= remaining:
                    raise BudgetExceeded("total download budget exhausted") from exc
                pause(delay)
        if last_transient is not None:
            raise last_transient
        raise DownloadError("download did not run")

    def download_many(
        self, requests: Iterable[DownloadRequest], *, workers: int = 4
    ) -> list[DownloadResult]:
        items = list(requests)
        if workers < 1:
            raise ValueError("workers must be positive")
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
            return list(pool.map(self.download, items))

    def _transport_for(self, request: DownloadRequest) -> HttpTransport:
        if self.transport is not None:
            return self.transport
        return HttpTransport(
            connect_timeout=request.connect_timeout,
            read_timeout=request.read_timeout,
            proxy_url=request.proxy_url,
        )

    @staticmethod
    def _verified_existing(
        destination: Path, request: DownloadRequest
    ) -> DownloadResult | None:
        if not destination.is_file():
            return None
        try:
            digest = verify_file(
                destination,
                expected_sha256=request.expected_sha256,
                expected_size=request.expected_size,
            )
        except (DownloadError, OSError, ValueError):
            return None
        return DownloadResult(
            destination=destination,
            size=destination.stat().st_size,
            sha256=digest,
            attempts=0,
            final_url=request.url,
        )
