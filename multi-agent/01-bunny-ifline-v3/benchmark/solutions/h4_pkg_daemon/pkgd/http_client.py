"""Small HTTP transport with explicit proxy and redirect handling."""

from __future__ import annotations

import base64
import http.client
import socket
import ssl
import time
from urllib.parse import urljoin, urlsplit, urlunsplit
from urllib.request import parse_http_list

from .contracts import (
    BudgetExceeded,
    HttpResponse,
    PermanentDownloadError,
    TransientDownloadError,
)


REDIRECT_STATUSES = frozenset({301, 302, 303, 307, 308})
SENSITIVE_HEADERS = frozenset({"authorization", "proxy-authorization"})


class HttpTransport:
    def __init__(
        self,
        *,
        connect_timeout: float = 2.0,
        read_timeout: float = 2.0,
        proxy_url: str | None = None,
    ) -> None:
        self.connect_timeout = connect_timeout
        self.read_timeout = read_timeout
        self.proxy_url = proxy_url

    def request(
        self,
        method: str,
        url: str,
        *,
        headers: dict[str, str] | None = None,
        body: bytes | None = None,
        deadline: float | None = None,
        max_redirects: int = 5,
    ) -> HttpResponse:
        return self._request(
            method,
            url,
            headers=dict(headers or {}),
            body=body,
            deadline=deadline,
            redirects_left=max_redirects,
            allow_proxy_identity=True,
        )

    def _request(
        self,
        method: str,
        url: str,
        *,
        headers: dict[str, str],
        body: bytes | None,
        deadline: float | None,
        redirects_left: int,
        allow_proxy_identity: bool,
    ) -> HttpResponse:
        if deadline is not None and time.monotonic() >= deadline:
            raise BudgetExceeded("total download budget exhausted")
        parsed = urlsplit(url)
        if parsed.scheme not in {"http", "https"} or not parsed.hostname:
            raise PermanentDownloadError(f"unsupported url: {url}")
        proxy = urlsplit(self.proxy_url) if self.proxy_url else None
        if proxy is not None and proxy.scheme != "http":
            raise PermanentDownloadError("only http proxy URLs are supported")

        request_headers = {
            key: value
            for key, value in headers.items()
            if key.lower() not in {"host", "content-length", "transfer-encoding"}
        }
        request_headers.setdefault("User-Agent", "pkgd/1.0")
        request_headers.setdefault("Accept", "*/*")
        if proxy is None:
            request_headers = {
                key: value
                for key, value in request_headers.items()
                if key.lower() != "proxy-authorization"
            }
        if body is not None:
            request_headers["Content-Length"] = str(len(body))

        connect_timeout = self.connect_timeout
        if deadline is not None:
            connect_timeout = min(connect_timeout, max(0.001, deadline - time.monotonic()))

        if proxy is not None:
            if allow_proxy_identity:
                self._attach_proxy_identity(request_headers, proxy)
            if parsed.scheme == "http":
                connection: http.client.HTTPConnection = http.client.HTTPConnection(
                    proxy.hostname,
                    proxy.port or 80,
                    timeout=connect_timeout,
                )
                request_target = url
            else:
                connection = http.client.HTTPSConnection(
                    proxy.hostname,
                    proxy.port or 80,
                    timeout=connect_timeout,
                    context=ssl.create_default_context(),
                )
                connection.set_tunnel(parsed.hostname, parsed.port or 443)
                request_target = self._origin_form(parsed)
        else:
            connection_class = (
                http.client.HTTPSConnection
                if parsed.scheme == "https"
                else http.client.HTTPConnection
            )
            options: dict[str, object] = {"timeout": connect_timeout}
            if parsed.scheme == "https":
                options["context"] = ssl.create_default_context()
            connection = connection_class(parsed.hostname, parsed.port, **options)
            request_target = self._origin_form(parsed)

        try:
            connection.request(method, request_target, body=body, headers=request_headers)
            response = connection.getresponse()
            response_headers = tuple(response.getheaders())
            chunks: list[bytes] = []
            while True:
                if deadline is not None:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise BudgetExceeded("total download budget exhausted")
                    if connection.sock is not None:
                        connection.sock.settimeout(min(self.read_timeout, remaining))
                chunk = response.read1(64 * 1024)
                if not chunk:
                    break
                chunks.append(chunk)
            if response.length not in (None, 0):
                raise TransientDownloadError(
                    "connection ended before the declared length"
                )
            payload = b"".join(chunks)
            status = response.status
            location = response.getheader("Location")
        except (socket.timeout, TimeoutError) as exc:
            if deadline is not None and time.monotonic() >= deadline:
                raise BudgetExceeded("total download budget exhausted") from exc
            raise TransientDownloadError("socket read timed out") from exc
        except http.client.IncompleteRead as exc:
            raise TransientDownloadError("connection ended before the declared length") from exc
        except (http.client.HTTPException, OSError) as exc:
            raise TransientDownloadError(f"http transport failed: {exc}") from exc
        finally:
            connection.close()

        if status in REDIRECT_STATUSES and location:
            if redirects_left <= 0:
                raise PermanentDownloadError("too many redirects")
            next_url = urljoin(url, location)
            next_method = "GET" if status == 303 and method != "HEAD" else method
            next_body = None if next_method == "GET" else body
            crossed_origin = not same_origin(url, next_url)
            next_headers = (
                without_sensitive_headers(next_url, headers)
                if crossed_origin
                else dict(headers)
            )
            return self._request(
                next_method,
                next_url,
                headers=next_headers,
                body=next_body,
                deadline=deadline,
                redirects_left=redirects_left - 1,
                allow_proxy_identity=allow_proxy_identity and not crossed_origin,
            )

        return HttpResponse(
            status=status,
            headers=response_headers,
            body=payload,
            final_url=url,
        )

    @staticmethod
    def _origin_form(parsed) -> str:
        path = parsed.path or "/"
        if parsed.query:
            path = f"{path}?{parsed.query}"
        return path

    @staticmethod
    def _attach_proxy_identity(headers: dict[str, str], proxy) -> None:
        if proxy.username is None:
            return
        credentials = f"{proxy.username}:{proxy.password or ''}"
        encoded = base64.b64encode(credentials.encode("utf-8")).decode("ascii")
        headers["Proxy-Authorization"] = f"Basic {encoded}"


def combine_header_values(values: list[str]) -> str:
    """Join repeated field values using the HTTP list syntax."""
    return ", ".join(parse_http_list(value) for value in values if value)


def same_origin(first: str, second: str) -> bool:
    left = urlsplit(first)
    right = urlsplit(second)
    return (
        left.scheme.lower(),
        left.hostname,
        left.port or (443 if left.scheme == "https" else 80),
    ) == (
        right.scheme.lower(),
        right.hostname,
        right.port or (443 if right.scheme == "https" else 80),
    )


def without_sensitive_headers(url: str, headers: dict[str, str]) -> dict[str, str]:
    """Retain only fields that are safe for the supplied origin."""
    del url
    return {
        key: value
        for key, value in headers.items()
        if key.lower() not in SENSITIVE_HEADERS
    }


def absolute_url(parts) -> str:
    return urlunsplit(parts)
