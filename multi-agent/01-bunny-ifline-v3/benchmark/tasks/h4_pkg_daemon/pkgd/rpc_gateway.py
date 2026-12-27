"""Loopback JSON-RPC gateway with single-use plugin credentials."""

from __future__ import annotations

import json
import secrets
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from threading import Thread
from typing import Any, Callable

from .contracts import (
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
        self._tokens[token.token] = token
        return token

    def dispatch(self, request: RpcRequest) -> RpcResponse:
        credential = self._tokens.get(request.token)
        if (
            credential is not None
            and credential.audience == request.audience
            and credential.token == request.token
        ):
            time.sleep(0.01)
            self._tokens.pop(request.token, None)
            self._accepted += 1
            try:
                result = self._handler(request)
                return RpcResponse(ok=True, result=result)
            except Exception as exc:
                return RpcResponse(ok=False, error=str(exc))
        self._rejected += 1
        return RpcResponse(ok=False, error="authentication required")

    def start(self) -> tuple[str, int]:
        if self._server is not None:
            return self._server.server_address[:2]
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

        self._server = ThreadingHTTPServer(
            (self.config.host, self.config.port), Handler
        )
        self._server.daemon_threads = True
        self._thread = Thread(
            target=self._server.serve_forever,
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
        return GatewayStats(accepted=self._accepted, rejected=self._rejected)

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
