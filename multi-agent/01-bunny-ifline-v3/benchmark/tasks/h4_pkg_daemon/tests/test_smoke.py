"""Five public normal-path checks for the package daemon skeleton."""

from __future__ import annotations

import hashlib
import tempfile
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread

from pkgd import (
    DownloadRequest,
    Downloader,
    GatewayConfig,
    ManifestEntry,
    PackageManifest,
    PlatformRegistry,
    RpcGateway,
    RpcRequest,
    RunningLockManager,
    parse_manifest,
    serialize_manifest,
)


class SmokeServer(ThreadingHTTPServer):
    daemon_threads = True


class SmokeHandler(BaseHTTPRequestHandler):
    def do_GET(self) -> None:  # noqa: N802
        if self.path != "/data/package.bin":
            self.send_error(404)
            return
        payload = b"pkgd-public-smoke-payload\n" * 8
        self.send_response(200)
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def log_message(self, format: str, *args) -> None:
        return


class PublicSmokeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.server = SmokeServer(("127.0.0.1", 0), SmokeHandler)
        cls.thread = Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()
        cls.base_url = f"http://127.0.0.1:{cls.server.server_port}"

    @classmethod
    def tearDownClass(cls) -> None:
        cls.server.shutdown()
        cls.server.server_close()
        cls.thread.join(timeout=2.0)

    def test_download_verifies_checksum(self) -> None:
        payload = b"pkgd-public-smoke-payload\n" * 8
        with tempfile.TemporaryDirectory() as directory:
            destination = Path(directory) / "package.bin"
            request = DownloadRequest(
                url=f"{self.base_url}/data/package.bin",
                destination=destination,
                expected_sha256=hashlib.sha256(payload).hexdigest(),
                expected_size=len(payload),
            )
            result = Downloader().download(request)
            self.assertEqual(result.size, len(payload))
            self.assertEqual(destination.read_bytes(), payload)
            self.assertEqual(list(Path(directory).glob("*.part")), [])

    def test_manifest_round_trip(self) -> None:
        digest = hashlib.sha256(b"abc").hexdigest()
        manifest = PackageManifest(
            name="sample-plugin",
            version="1.2.3",
            files=(ManifestEntry("bin/run", 3, digest, 0o755),),
            capabilities=("plugin.rpc",),
        )
        restored = parse_manifest(serialize_manifest(manifest))
        self.assertEqual(restored, manifest)

    def test_platform_reports_core_features(self) -> None:
        view = PlatformRegistry().snapshot()
        self.assertIn("download", view.features)
        self.assertIn("integrity", view.features)
        self.assertTrue(view.system)

    def test_gateway_accepts_one_token(self) -> None:
        gateway = RpcGateway(GatewayConfig(), lambda request: {"method": request.method})
        token = gateway.issue_token()
        response = gateway.dispatch(RpcRequest(method="ping", token=token.token))
        self.assertTrue(response.ok)
        self.assertEqual(response.result, {"method": "ping"})
        rejected = gateway.dispatch(RpcRequest(method="ping", token=token.token))
        self.assertFalse(rejected.ok)

    def test_running_lock_owner_release(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / ".running"
            manager = RunningLockManager()
            info = manager.acquire(path, owner="smoke")
            self.assertTrue(
                manager.release(path, pid=info.pid, nonce=info.nonce)
            )
            self.assertFalse(path.exists())


if __name__ == "__main__":
    unittest.main()
