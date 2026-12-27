"""Concurrent package downloader built on the shared HTTP transport."""

from __future__ import annotations

import concurrent.futures
import os
import time
from pathlib import Path
from typing import Iterable

from .contracts import (
    DownloadError,
    DownloadRequest,
    DownloadResult,
    PermanentDownloadError,
)
from .http_client import HttpTransport
from .integrity import verify_file
from .retry import classify_status


class Downloader:
    def __init__(self, *, transport: HttpTransport | None = None) -> None:
        self.transport = transport

    def download(self, request: DownloadRequest) -> DownloadResult:
        destination = Path(request.destination)
        destination.parent.mkdir(parents=True, exist_ok=True)
        existing = self._verified_existing(destination, request)
        if existing is not None:
            return existing

        deadline = time.monotonic() + request.total_timeout
        transport = self._transport_for(request)
        staged = destination.with_name(destination.name + ".part")
        with open(staged, "wb") as stream:
            response = transport.request(
                "GET",
                request.url,
                headers=dict(request.headers),
                deadline=deadline,
                max_redirects=request.max_redirects,
            )
            classify_status(response.status, response.header("Retry-After"))
            stream.write(response.body)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(staged, destination)
        digest = verify_file(
            destination,
            expected_sha256=request.expected_sha256,
            expected_size=request.expected_size,
        )
        return DownloadResult(
            destination=destination,
            size=destination.stat().st_size,
            sha256=digest,
            attempts=1,
            final_url=response.final_url,
        )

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
