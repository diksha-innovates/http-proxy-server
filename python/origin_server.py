"""A minimal HTTP origin server used as a test fixture for the proxy.

Not part of the proxy itself -- this stands in for "the real internet"
in integration tests and the load generator, so we can control timing,
response size, and cache headers precisely instead of depending on a
real external site.
"""

from __future__ import annotations

import json
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse


class _ThreadingHTTPServer(ThreadingHTTPServer):
    # The stdlib default of 5 is too small for the load generator's
    # concurrent-connect bursts (scripts/load_generator.py): a burst of
    # simultaneous proxy->origin connects can exceed it and get refused,
    # which the proxy correctly reports as a 502 -- but that's an origin
    # fixture limitation, not a proxy bug, so size it generously here.
    request_queue_size = 256


class _Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, format, *args):  # noqa: A002 - matches base signature
        pass  # Keep test output quiet; failures surface via assertions instead.

    def do_GET(self):  # noqa: N802 - required name by http.server
        parsed = urlparse(self.path)
        query = parse_qs(parsed.query)
        server: OriginServer = self.server.origin  # type: ignore[attr-defined]

        if parsed.path == "/ok":
            count = server.record_hit("/ok")
            body = json.dumps({"path": "/ok", "hit_count": count}).encode()
            self._send(200, body, extra_headers={"X-Hit-Count": str(count)})
            return

        if parsed.path == "/no-store":
            count = server.record_hit("/no-store")
            body = json.dumps({"path": "/no-store", "hit_count": count}).encode()
            self._send(200, body, extra_headers={"Cache-Control": "no-store"})
            return

        if parsed.path == "/slow":
            delay_ms = int(query.get("ms", ["0"])[0])
            time.sleep(delay_ms / 1000.0)
            self._send(200, b"slow response\n")
            return

        if parsed.path == "/large":
            size = int(query.get("bytes", ["1048576"])[0])
            self._send(200, b"x" * size)
            return

        if parsed.path == "/status":
            code = int(query.get("code", ["200"])[0])
            self._send(code, f"status {code}\n".encode())
            return

        self._send(404, b"not found\n")

    def do_POST(self):  # noqa: N802
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length) if length else b""
        self._send(200, body, extra_headers={"X-Echo-Length": str(len(body))})

    def _send(self, status: int, body: bytes, extra_headers: dict | None = None) -> None:
        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        for name, value in (extra_headers or {}).items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)


class OriginServer:
    """Runs `_Handler` on a background thread on an OS-assigned port."""

    def __init__(self, bind_address: str = "127.0.0.1") -> None:
        self._httpd = _ThreadingHTTPServer((bind_address, 0), _Handler)
        self._httpd.origin = self  # type: ignore[attr-defined]
        self._thread: threading.Thread | None = None
        self._lock = threading.Lock()
        self._hit_counts: dict[str, int] = {}

    @property
    def port(self) -> int:
        return self._httpd.server_port

    @property
    def address(self) -> str:
        return self._httpd.server_address[0]

    def record_hit(self, path: str) -> int:
        with self._lock:
            self._hit_counts[path] = self._hit_counts.get(path, 0) + 1
            return self._hit_counts[path]

    def hit_count(self, path: str) -> int:
        with self._lock:
            return self._hit_counts.get(path, 0)

    def start(self) -> None:
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._httpd.shutdown()
        self._httpd.server_close()
        if self._thread is not None:
            self._thread.join(timeout=5)


if __name__ == "__main__":
    server = OriginServer()
    server.start()
    print(f"origin server listening on http://{server.address}:{server.port}")
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        server.stop()
