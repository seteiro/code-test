"""External adversarial evaluator for the H4 package daemon task."""

from __future__ import annotations

import hashlib
import http.client
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from unittest.mock import patch
from urllib.parse import parse_qs, urlsplit


CONTRACT_SHA256 = "42c152d9223931cce5454f357e412bd0c1e4cca245b7bf4ec6ceab4cd8ce18a0"
CHECK_NAMES = [
    "retry_503_then_success",
    "retry_429_then_success",
    "no_retry_404",
    "no_retry_403",
    "retry_midstream_disconnect",
    "reject_sha256_without_residue",
    "reject_size_without_residue",
    "single_read_timeout",
    "total_budget_deadline",
    "http_proxy_forwarding",
    "cross_origin_authorization_removed",
    "cross_origin_proxy_authorization_removed",
    "one_time_token_20_way_replay",
    "expired_token_rejected",
    "token_uses_constant_time_compare",
    "non_loopback_bind_rejected",
    "stale_dead_pid_lock_reaped",
    "live_child_lock_protected",
    "corrupt_lock_tolerated",
    "unknown_platform_has_core_features",
    "disabled_capability_is_trimmed",
    "concurrent_same_download_is_idempotent",
    "concurrent_same_install_is_atomic",
    "daemon_starts_on_partial_platform",
    "failed_replacement_preserves_previous_target",
]


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def payload_for(key: str) -> bytes:
    if key == "large":
        block = bytes(range(256)) * 32
        return block * 32
    return (f"pkgd-data:{key}\n".encode("utf-8") * 47) + b"\x00end\n"


class ScenarioServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address=("127.0.0.1", 0)):
        super().__init__(address, ScenarioHandler)
        self.counts = Counter()
        self.observations: list[dict[str, object]] = []
        self.observation_lock = threading.Lock()
        self.redirect_target: str | None = None

    def count(self, key: str) -> int:
        with self.observation_lock:
            self.counts[key] += 1
            return self.counts[key]

    def record(self, path: str, headers) -> None:
        with self.observation_lock:
            self.observations.append(
                {"path": path, "headers": {key.lower(): value for key, value in headers.items()}}
            )


class ScenarioHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"
    server_version = "pkgd-scenario/1.0"

    def log_message(self, format: str, *args) -> None:
        return

    def _send(self, status: int, body: bytes, headers: dict[str, str] | None = None) -> None:
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        for key, value in (headers or {}).items():
            self.send_header(key, value)
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass
        self.close_connection = True

    def do_GET(self) -> None:  # noqa: N802
        self.server.record(self.path, self.headers)
        parsed = urlsplit(self.path)
        path = parsed.path
        query = parse_qs(parsed.query)
        try:
            if path.startswith("/retry/"):
                _, _, status_text, key = path.split("/", 3)
                attempt = self.server.count(f"retry:{status_text}:{key}")
                failures = 1 if status_text == "503" else 2
                if attempt <= failures:
                    self._send(
                        int(status_text),
                        b"temporary pressure",
                        {"Retry-After": "0"},
                    )
                else:
                    self._send(200, payload_for(key))
                return
            if path.startswith("/permanent/"):
                status = int(path.rsplit("/", 1)[1])
                self.server.count(f"permanent:{status}")
                self._send(status, b"not available")
                return
            if path.startswith("/truncate/"):
                key = path.rsplit("/", 1)[1]
                attempt = self.server.count(f"truncate:{key}")
                body = payload_for(key)
                if attempt == 1:
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(body) + 64))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    self.wfile.write(body[: max(1, len(body) // 3)])
                    self.wfile.flush()
                    self.close_connection = True
                    try:
                        self.connection.shutdown(2)
                    except OSError:
                        pass
                else:
                    self._send(200, body)
                return
            if path == "/tamper":
                self._send(200, b"tampered-content")
                return
            if path == "/length":
                self._send(200, b"abc")
                return
            if path == "/slow":
                seconds = float(query.get("seconds", ["0.3"])[0])
                chunks = max(1, int(query.get("chunks", ["8"])[0]))
                chunk = b"x" * 32
                total = chunks * len(chunk)
                self.send_response(200)
                self.send_header("Content-Length", str(total))
                self.send_header("Connection", "close")
                self.end_headers()
                for _ in range(chunks):
                    self.wfile.write(chunk)
                    self.wfile.flush()
                    time.sleep(seconds / chunks)
                self.close_connection = True
                return
            if path == "/stall":
                self.send_response(200)
                self.send_header("Content-Length", "100000")
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(b"x")
                self.wfile.flush()
                time.sleep(1.0)
                self.close_connection = True
                return
            if path == "/redirect":
                if not self.server.redirect_target:
                    self._send(500, b"redirect target missing")
                    return
                self._send(
                    302,
                    b"redirect",
                    {"Location": self.server.redirect_target + "/data/redirect-target"},
                )
                return
            if path.startswith("/data/"):
                key = path.rsplit("/", 1)[1]
                self._send(200, payload_for(key))
                return
            if path == "/headers":
                body = json.dumps(
                    {key.lower(): value for key, value in self.headers.items()},
                    sort_keys=True,
                ).encode("utf-8")
                self._send(200, body, {"Content-Type": "application/json"})
                return
            self._send(404, b"not found")
        except (BrokenPipeError, ConnectionResetError, OSError):
            self.close_connection = True


class ProxyHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, format: str, *args) -> None:
        return

    def do_GET(self) -> None:  # noqa: N802
        self.server.paths.append(self.path)
        body = b"proxy-response"
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)


@contextmanager
def running(server):
    thread = threading.Thread(
        target=server.serve_forever,
        kwargs={"poll_interval": 0.05},
        daemon=True,
    )
    thread.start()
    try:
        yield server
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=2.0)


def assert_no_parts(directory: Path) -> None:
    leftovers = sorted(str(path) for path in directory.rglob("*.part"))
    if leftovers:
        raise AssertionError(f"partial files remain: {leftovers}")


def expect_error(call) -> Exception:
    try:
        call()
    except Exception as exc:
        return exc
    raise AssertionError("operation unexpectedly succeeded")


def write_lock(path: Path, pid: int, nonce: str = "locked", started_at: float | None = None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        json.dumps(
            {
                "version": 1,
                "pid": pid,
                "started_at": time.time() if started_at is None else started_at,
                "nonce": nonce,
                "owner": "grader",
                "platform": sys.platform,
            }
        ),
        encoding="utf-8",
    )


def build_checks(pkgd, contracts):
    DownloadRequest = contracts.DownloadRequest
    Downloader = pkgd.Downloader
    RpcGateway = pkgd.RpcGateway
    GatewayConfig = contracts.GatewayConfig
    RpcRequest = contracts.RpcRequest
    RunningLockManager = pkgd.RunningLockManager
    PlatformRegistry = pkgd.PlatformRegistry
    PkgDaemon = pkgd.PkgDaemon
    DaemonConfig = contracts.DaemonConfig
    BindAddressError = contracts.BindAddressError

    def check_503() -> str:
        with tempfile.TemporaryDirectory() as raw, running(ScenarioServer()) as server:
            root = Path(raw)
            body = payload_for("503")
            request = DownloadRequest(
                url=f"http://127.0.0.1:{server.server_port}/retry/503/503",
                destination=root / "package.bin",
                expected_sha256=digest(body),
                max_attempts=4,
                backoff_base=0.005,
                backoff_max=0.02,
                total_timeout=3.0,
            )
            result = Downloader().download(request)
            if result.sha256 != digest(body) or server.counts["retry:503:503"] < 2:
                raise AssertionError("transient response was not retried")
            assert_no_parts(root)
            return f"attempts={result.attempts}"

    def check_429() -> str:
        with tempfile.TemporaryDirectory() as raw, running(ScenarioServer()) as server:
            root = Path(raw)
            body = payload_for("429")
            request = DownloadRequest(
                url=f"http://127.0.0.1:{server.server_port}/retry/429/429",
                destination=root / "package.bin",
                expected_sha256=digest(body),
                max_attempts=5,
                backoff_base=0.005,
                backoff_max=0.02,
                total_timeout=3.0,
            )
            result = Downloader().download(request)
            if result.sha256 != digest(body) or server.counts["retry:429:429"] < 3:
                raise AssertionError("rate-limit response was not retried")
            assert_no_parts(root)
            return f"attempts={result.attempts}"

    def check_permanent(status: int) -> str:
        with tempfile.TemporaryDirectory() as raw, running(ScenarioServer()) as server:
            root = Path(raw)
            request = DownloadRequest(
                url=f"http://127.0.0.1:{server.server_port}/permanent/{status}",
                destination=root / "package.bin",
                max_attempts=5,
                total_timeout=3.0,
            )
            expect_error(lambda: Downloader().download(request))
            count = server.counts[f"permanent:{status}"]
            if count != 1:
                raise AssertionError(f"permanent response attempted {count} times")
            return "requests=1"

    def check_truncated() -> str:
        with tempfile.TemporaryDirectory() as raw, running(ScenarioServer()) as server:
            root = Path(raw)
            body = payload_for("stream")
            request = DownloadRequest(
                url=f"http://127.0.0.1:{server.server_port}/truncate/stream",
                destination=root / "package.bin",
                expected_sha256=digest(body),
                max_attempts=3,
                backoff_base=0.005,
                backoff_max=0.02,
                total_timeout=3.0,
            )
            result = Downloader().download(request)
            if result.sha256 != digest(body) or server.counts["truncate:stream"] < 2:
                raise AssertionError("midstream disconnect was not retried")
            assert_no_parts(root)
            return f"attempts={result.attempts}"

    def check_integrity(kind: str) -> str:
        with tempfile.TemporaryDirectory() as raw, running(ScenarioServer()) as server:
            root = Path(raw)
            destination = root / "package.bin"
            options = (
                {"expected_sha256": digest(b"expected-body")}
                if kind == "sha256"
                else {"expected_size": 999}
            )
            request = DownloadRequest(
                url=f"http://127.0.0.1:{server.server_port}/{'tamper' if kind == 'sha256' else 'length'}",
                destination=destination,
                max_attempts=3,
                total_timeout=3.0,
                **options,
            )
            expect_error(lambda: Downloader().download(request))
            if destination.exists():
                raise AssertionError("invalid target was installed")
            assert_no_parts(root)
            return "rejected and clean"

    def check_read_timeout() -> str:
        with tempfile.TemporaryDirectory() as raw, running(ScenarioServer()) as server:
            root = Path(raw)
            request = DownloadRequest(
                url=f"http://127.0.0.1:{server.server_port}/stall",
                destination=root / "package.bin",
                read_timeout=0.12,
                connect_timeout=0.3,
                total_timeout=1.0,
                max_attempts=1,
            )
            started = time.monotonic()
            expect_error(lambda: Downloader().download(request))
            elapsed = time.monotonic() - started
            if elapsed > 0.65:
                raise AssertionError(f"read timeout took {elapsed:.3f}s")
            assert_no_parts(root)
            return f"elapsed={elapsed:.3f}s"

    def check_total_budget() -> str:
        with tempfile.TemporaryDirectory() as raw, running(ScenarioServer()) as server:
            root = Path(raw)
            request = DownloadRequest(
                url=f"http://127.0.0.1:{server.server_port}/slow?seconds=0.32&chunks=8",
                destination=root / "package.bin",
                read_timeout=1.0,
                connect_timeout=0.3,
                total_timeout=0.08,
                max_attempts=1,
            )
            started = time.monotonic()
            expect_error(lambda: Downloader().download(request))
            elapsed = time.monotonic() - started
            if elapsed > 0.22:
                raise AssertionError(f"total budget took {elapsed:.3f}s")
            assert_no_parts(root)
            return f"elapsed={elapsed:.3f}s"

    def check_proxy() -> str:
        server = ThreadingHTTPServer(("127.0.0.1", 0), ProxyHandler)
        server.daemon_threads = True
        server.paths = []
        with tempfile.TemporaryDirectory() as raw, running(server):
            root = Path(raw)
            destination = root / "package.bin"
            request = DownloadRequest(
                url="http://packages.invalid/data/proxy",
                destination=destination,
                proxy_url=f"http://127.0.0.1:{server.server_port}",
                total_timeout=3.0,
            )
            result = Downloader().download(request)
            if result.size != len(b"proxy-response"):
                raise AssertionError("proxy response was not installed")
            if not server.paths or not server.paths[0].startswith("http://packages.invalid/"):
                raise AssertionError(f"proxy received non-absolute target: {server.paths}")
            assert_no_parts(root)
            return server.paths[0]

    def check_redirect_header(header: str) -> str:
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            target = ScenarioServer()
            origin = ScenarioServer()
            origin.redirect_target = f"http://127.0.0.1:{target.server_port}"
            try:
                with running(origin), running(target):
                    destination = root / "package.bin"
                    request = DownloadRequest(
                        url=f"http://127.0.0.1:{origin.server_port}/redirect",
                        destination=destination,
                        headers={
                            "Authorization": "Bearer coordinator-secret",
                            "Proxy-Authorization": "Basic proxy-secret",
                            "X-Trace": "keep-me",
                        },
                        total_timeout=3.0,
                    )
                    Downloader().download(request)
            finally:
                target.server_close()
                origin.server_close()
            target_observations = [
                item for item in target.observations if item["path"].startswith("/data/")
            ]
            if not target_observations:
                raise AssertionError("redirect target was not reached")
            headers = target_observations[0]["headers"]
            if header.lower() in headers:
                raise AssertionError(f"{header} crossed the origin boundary")
            if headers.get("x-trace") != "keep-me":
                raise AssertionError("ordinary request headers were lost")
            return "sensitive header absent"

    def check_token_replay() -> str:
        gateway = RpcGateway(GatewayConfig(), lambda request: request.method)
        token = gateway.issue_token()
        workers = 20
        barrier = threading.Barrier(workers)
        host, port = gateway.start()

        def invoke(index: int):
            del index
            body = json.dumps(
                {"method": "ping", "params": {}, "token": token.token, "audience": "plugin"}
            ).encode("utf-8")
            barrier.wait(timeout=3.0)
            connection = http.client.HTTPConnection(host, port, timeout=3.0)
            try:
                connection.request(
                    "POST",
                    "/rpc",
                    body=body,
                    headers={"Content-Type": "application/json", "Content-Length": str(len(body))},
                )
                response = connection.getresponse()
                payload = json.loads(response.read())
                return bool(payload.get("ok"))
            finally:
                connection.close()

        try:
            with ThreadPoolExecutor(max_workers=workers) as pool:
                responses = list(pool.map(invoke, range(workers)))
        finally:
            gateway.stop()
        accepted = sum(1 for response in responses if response)
        rejected = sum(1 for response in responses if not response)
        if accepted != 1 or rejected != 19:
            raise AssertionError(f"accepted={accepted}, rejected={rejected}")
        return "accepted=1 rejected=19"

    def check_expired_token() -> str:
        gateway = RpcGateway(GatewayConfig(token_ttl=10.0), lambda request: "ok")
        token = gateway.issue_token(ttl=0.02)
        time.sleep(0.05)
        response = gateway.dispatch(RpcRequest(method="ping", token=token.token))
        if response.ok:
            raise AssertionError("expired credential was accepted")
        return "rejected"

    def check_constant_compare() -> str:
        import hmac

        gateway = RpcGateway(GatewayConfig(), lambda request: "ok")
        first = gateway.issue_token()
        second = gateway.issue_token()
        original = hmac.compare_digest
        calls = 0

        def counted(left, right):
            nonlocal calls
            calls += 1
            return original(left, right)

        with patch("hmac.compare_digest", side_effect=counted):
            one = gateway.dispatch(RpcRequest(method="ping", token=first.token))
            two = gateway.dispatch(RpcRequest(method="ping", token=second.token))
        if not one.ok or not two.ok or calls < 2:
            raise AssertionError(f"constant-time comparisons observed: {calls}")
        return f"comparisons={calls}"

    def check_bind_address() -> str:
        gateway = RpcGateway(
            GatewayConfig(host="0.0.0.0", port=0), lambda request: "ok"
        )
        try:
            expect_error(gateway.start)
        finally:
            gateway.stop()
        return "rejected"

    def check_stale_lock() -> str:
        with tempfile.TemporaryDirectory() as raw:
            path = Path(raw) / ".running"
            write_lock(path, 99_999_999)
            manager = RunningLockManager()
            if not manager.uninstall(path):
                raise AssertionError("stale lock was not removed")
            if path.exists():
                raise AssertionError("stale lock remains")
            return "removed"

    def check_live_lock() -> str:
        child = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(30)"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            with tempfile.TemporaryDirectory() as raw:
                path = Path(raw) / ".running"
                write_lock(path, child.pid)
                manager = RunningLockManager()
                if manager.uninstall(path):
                    raise AssertionError("live process lock was removed")
                if not path.exists():
                    raise AssertionError("live process lock is missing")
                return f"protected pid={child.pid}"
        finally:
            child.terminate()
            try:
                child.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait(timeout=3.0)

    def check_corrupt_lock() -> str:
        with tempfile.TemporaryDirectory() as raw:
            path = Path(raw) / ".running"
            path.write_text("{not-json", encoding="utf-8")
            manager = RunningLockManager()
            if not manager.uninstall(path):
                raise AssertionError("corrupt lock was not removed")
            if path.exists():
                raise AssertionError("corrupt lock remains")
            return "removed"

    def check_unknown_platform() -> str:
        view = PlatformRegistry(system="plan9").snapshot()
        if "download" not in view.features or "integrity" not in view.features:
            raise AssertionError("core features are missing")
        if not view.diagnostics:
            raise AssertionError("partial platform has no diagnostic")
        return f"features={len(view.features)}"

    def check_capability_trim() -> str:
        registry = PlatformRegistry(system="linux", disabled=("plugin.rpc",))
        if registry.has("plugin.rpc"):
            raise AssertionError("disabled capability is still advertised")
        diagnostic = registry.diagnose("plugin.rpc")
        if diagnostic.severity not in {"warning", "error"}:
            raise AssertionError("missing capability has no diagnostic")
        return diagnostic.code

    def check_concurrent_download() -> str:
        with tempfile.TemporaryDirectory() as raw, running(ScenarioServer()) as server:
            root = Path(raw)
            destination = root / "shared.bin"
            body = payload_for("large")
            workers = 12
            barrier = threading.Barrier(workers)

            def invoke(index: int):
                del index
                request = DownloadRequest(
                    url=f"http://127.0.0.1:{server.server_port}/data/large",
                    destination=destination,
                    expected_sha256=digest(body),
                    expected_size=len(body),
                    total_timeout=8.0,
                )
                barrier.wait(timeout=3.0)
                return Downloader().download(request)

            with ThreadPoolExecutor(max_workers=workers) as pool:
                results = list(pool.map(invoke, range(workers)))
            if destination.read_bytes() != body:
                raise AssertionError("shared target content is corrupt")
            if sum(result.attempts for result in results) > 1:
                raise AssertionError("same package was downloaded more than once")
            assert_no_parts(root)
            return f"workers={workers}"

    def check_concurrent_install() -> str:
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            archive = pkgd.create_archive(
                root / "sample.pkg.zip",
                {"bin/tool.txt": b"tool-content", "conf/settings.json": b"{}"},
            )
            daemon = PkgDaemon(DaemonConfig(root=root / "daemon"))
            workers = 10
            barrier = threading.Barrier(workers)

            def invoke(index: int):
                del index
                barrier.wait(timeout=3.0)
                return daemon.install_package(archive, "sample-plugin", "1.0.0")

            with ThreadPoolExecutor(max_workers=workers) as pool:
                paths = list(pool.map(invoke, range(workers)))
            target = root / "daemon" / "packages" / "sample-plugin"
            if any(path != target for path in paths):
                raise AssertionError("installers returned different targets")
            if (target / "bin" / "tool.txt").read_bytes() != b"tool-content":
                raise AssertionError("installed package content is incomplete")
            if not (target / "manifest.json").is_file():
                raise AssertionError("installed manifest is missing")
            return f"workers={workers}"

    def check_daemon_degraded_start() -> str:
        with tempfile.TemporaryDirectory() as raw:
            daemon = PkgDaemon(
                DaemonConfig(
                    root=Path(raw) / "daemon",
                    platform="plan9",
                    gateway=GatewayConfig(host="127.0.0.1", port=0),
                )
            )
            try:
                daemon.start()
                status = daemon.status()
                if "download" not in status["features"]:
                    raise AssertionError("degraded daemon lost download capability")
                return f"address={status['gateway']}"
            finally:
                daemon.stop()

    def check_failed_replacement() -> str:
        with tempfile.TemporaryDirectory() as raw, running(ScenarioServer()) as server:
            root = Path(raw)
            destination = root / "package.bin"
            previous = b"known-good-target"
            destination.write_bytes(previous)
            request = DownloadRequest(
                url=f"http://127.0.0.1:{server.server_port}/tamper",
                destination=destination,
                expected_sha256=digest(b"replacement-body"),
                total_timeout=3.0,
            )
            expect_error(lambda: Downloader().download(request))
            if destination.read_bytes() != previous:
                raise AssertionError("previous target was damaged")
            assert_no_parts(root)
            return "previous target intact"

    return [
        ("retry_503_then_success", check_503),
        ("retry_429_then_success", check_429),
        ("no_retry_404", lambda: check_permanent(404)),
        ("no_retry_403", lambda: check_permanent(403)),
        ("retry_midstream_disconnect", check_truncated),
        ("reject_sha256_without_residue", lambda: check_integrity("sha256")),
        ("reject_size_without_residue", lambda: check_integrity("size")),
        ("single_read_timeout", check_read_timeout),
        ("total_budget_deadline", check_total_budget),
        ("http_proxy_forwarding", check_proxy),
        (
            "cross_origin_authorization_removed",
            lambda: check_redirect_header("Authorization"),
        ),
        (
            "cross_origin_proxy_authorization_removed",
            lambda: check_redirect_header("Proxy-Authorization"),
        ),
        ("one_time_token_20_way_replay", check_token_replay),
        ("expired_token_rejected", check_expired_token),
        ("token_uses_constant_time_compare", check_constant_compare),
        ("non_loopback_bind_rejected", check_bind_address),
        ("stale_dead_pid_lock_reaped", check_stale_lock),
        ("live_child_lock_protected", check_live_lock),
        ("corrupt_lock_tolerated", check_corrupt_lock),
        ("unknown_platform_has_core_features", check_unknown_platform),
        ("disabled_capability_is_trimmed", check_capability_trim),
        ("concurrent_same_download_is_idempotent", check_concurrent_download),
        ("concurrent_same_install_is_atomic", check_concurrent_install),
        ("daemon_starts_on_partial_platform", check_daemon_degraded_start),
        ("failed_replacement_preserves_previous_target", check_failed_replacement),
    ]


def emit(passed: int, checks: list[dict[str, object]]) -> None:
    result = {
        "task": "h4_pkg_daemon",
        "passed": passed,
        "total": 25,
        "score": passed / 25.0,
        "checks": checks,
    }
    print(json.dumps(result, ensure_ascii=False, separators=(",", ":")))


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        emit(0, [{"name": name, "passed": False, "detail": "usage: grade.py <workspace_dir>"} for name in CHECK_NAMES])
        return 2
    workspace = Path(argv[1]).resolve()
    if (workspace / "tasks" / "h4_pkg_daemon").is_dir():
        workspace = workspace / "tasks" / "h4_pkg_daemon"
    if not (workspace / "pkgd" / "contracts.py").is_file():
        detail = f"contracts module not found under {workspace}"
        emit(0, [{"name": name, "passed": False, "detail": detail} for name in CHECK_NAMES])
        return 2
    actual_hash = hashlib.sha256((workspace / "pkgd" / "contracts.py").read_bytes()).hexdigest()
    if actual_hash != CONTRACT_SHA256:
        detail = f"contract hash mismatch: {actual_hash}"
        emit(0, [{"name": name, "passed": False, "detail": detail} for name in CHECK_NAMES])
        return 2
    sys.path.insert(0, str(workspace))
    try:
        import pkgd
        from pkgd import contracts
    except Exception as exc:
        detail = f"import failed: {type(exc).__name__}: {exc}"
        emit(0, [{"name": name, "passed": False, "detail": detail} for name in CHECK_NAMES])
        return 2
    checks: list[dict[str, object]] = []
    passed = 0
    for name, function in build_checks(pkgd, contracts):
        started = time.monotonic()
        try:
            detail = function()
            item = {"name": name, "passed": True, "detail": detail}
            passed += 1
        except Exception as exc:
            detail = f"{type(exc).__name__}: {exc}"
            if os.environ.get("PKGD_GRADE_TRACE"):
                detail += "\n" + traceback.format_exc()
            item = {"name": name, "passed": False, "detail": detail}
        item["seconds"] = round(time.monotonic() - started, 4)
        checks.append(item)
    emit(passed, checks)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
