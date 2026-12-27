"""Loopback JSON-RPC gateway with single-use plugin credentials."""

from __future__ import annotations

import hmac
import ipaddress
import json
import secrets
import socket
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from threading import Lock, Thread
from typing import Any, Callable

from .contracts import (
    BindAddressError,
    GatewayConfig,
    GatewayStats,
    PluginToken,
    RpcRequest,
    RpcResponse,
)


class RpcGateway:
    def __init__(
        self, config: GatewayConfig, handler: Callable[[RpcRequest], Any]
    ) -> None:
        self.config = config
        self._handler = handler
        self._tokens: dict[str, PluginToken] = {}
        self._lock = Lock()
        self._accepted = 0
        self._rejected = 0
        self._server: ThreadingHTTPServer | None = None
        self._thread: Thread | None = None

    def issue_token(
        self, *, audience: str = "plugin", ttl: float | None = None
    ) -> PluginToken:
        lifetime = self.config.token_ttl if ttl is None else ttl
        token = PluginToken(
            token=secrets.token_urlsafe(32),
            expires_at=time.time() + lifetime,
            audience=audience,
        )
        with self._lock:
            self._tokens[token.token] = token
            now = time.time()
            expired = [
                key for key, value in self._tokens.items() if value.expires_at <= now
            ]
            for key in expired:
                self._tokens.pop(key, None)
        return token

    def dispatch(self, request: RpcRequest) -> RpcResponse:
        with self._lock:
            credential = self._tokens.get(request.token)
            valid = (
                credential is not None
                and credential.expires_at > time.time()
                and credential.audience == request.audience
                and hmac.compare_digest(credential.token, request.token)
            )
            if not valid:
                self._rejected += 1
                return RpcResponse(ok=False, error="authentication required")
            self._tokens.pop(request.token, None)
            self._accepted += 1
        try:
            result = self._handler(request)
            return RpcResponse(ok=True, result=result)
        except Exception as exc:
            return RpcResponse(ok=False, error=str(exc))

    def start(self) -> tuple[str, int]:
        if self._server is not None:
            return self._server.server_address[:2]
        self._validate_loopback(self.config.host)
        gateway = self

        class Handler(BaseHTTPRequestHandler):
            server_version = "pkgd-gateway/1.0"

            def do_POST(self) -> None:  # noqa: N802
                if self.path != "/rpc":
                    self.send_error(404)
                    return
                try:
                    length = int(self.headers.get("Content-Length", "0"))
                except ValueError:
                    self.send_error(400)
                    return
                if length <= 0 or length > gateway.config.max_request_bytes:
                    self.send_error(413)
                    return
                try:
                    payload = json.loads(self.rfile.read(length))
                    request = RpcRequest(
                        method=str(payload.get("method", "")),
                        params=payload.get("params", {}),
                        token=str(payload.get("token", "")),
                        audience=str(payload.get("audience", "plugin")),
                    )
                    response = gateway.dispatch(request)
                except (ValueError, TypeError, AttributeError) as exc:
                    response = RpcResponse(ok=False, error=str(exc))
                encoded = json.dumps(
                    {"ok": response.ok, "result": response.result, "error": response.error},
                    ensure_ascii=False,
                    default=str,
                ).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(encoded)))
                self.end_headers()
                self.wfile.write(encoded)

            def log_message(self, format: str, *args: Any) -> None:
                return

        server_class = ThreadingHTTPServer
        if ":" in self.config.host:
            class Ipv6Server(ThreadingHTTPServer):
                address_family = socket.AF_INET6

            server_class = Ipv6Server
        self._server = server_class((self.config.host, self.config.port), Handler)
        self._server.daemon_threads = True
        self._thread = Thread(
            target=self._server.serve_forever,
            kwargs={"poll_interval": 0.05},
            name="pkgd-rpc",
            daemon=True,
        )
        self._thread.start()
        return self._server.server_address[:2]

    def stop(self) -> None:
        server = self._server
        if server is None:
            return
        server.shutdown()
        server.server_close()
        if self._thread is not None:
            self._thread.join(timeout=2.0)
        self._server = None
        self._thread = None

    def stats(self) -> GatewayStats:
        with self._lock:
            return GatewayStats(accepted=self._accepted, rejected=self._rejected)

    @staticmethod
    def _validate_loopback(host: str) -> None:
        candidate = host.strip()
        if not candidate:
            raise BindAddressError("gateway host cannot be empty")
        try:
            address = ipaddress.ip_address(candidate)
        except ValueError:
            try:
                resolved = socket.getaddrinfo(candidate, None)
            except socket.gaierror as exc:
                raise BindAddressError(f"cannot resolve gateway host: {host}") from exc
            addresses = {item[4][0] for item in resolved}
            if not addresses or any(
                not ipaddress.ip_address(item).is_loopback for item in addresses
            ):
                raise BindAddressError("gateway host must resolve only to loopback addresses")
        else:
            if not address.is_loopback:
                raise BindAddressError("gateway host must be a loopback address")

    @property
    def address(self) -> tuple[str, int] | None:
        if self._server is None:
            return None
        return self._server.server_address[:2]

    def __enter__(self) -> "RpcGateway":
        self.start()
        return self

    def __exit__(self, exc_type, exc, traceback) -> None:
        self.stop()
