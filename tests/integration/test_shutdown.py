from __future__ import annotations

import signal
import socket
import time

from conftest import stop_proxy


def test_sigterm_shuts_down_cleanly_with_no_connections(proxy):
    exit_code = stop_proxy(proxy, signal.SIGTERM)
    assert exit_code == 0


def test_sigint_shuts_down_cleanly_with_no_connections(proxy):
    exit_code = stop_proxy(proxy, signal.SIGINT)
    assert exit_code == 0


def test_in_flight_request_completes_before_shutdown_finishes(proxy, origin):
    sock = socket.create_connection(("127.0.0.1", proxy.port), timeout=5)
    request = (
        f"GET http://127.0.0.1:{origin.port}/slow?ms=500 HTTP/1.1\r\n"
        f"Host: 127.0.0.1:{origin.port}\r\n"
        "Connection: close\r\n\r\n"
    ).encode()
    sock.sendall(request)
    # Let the accept loop hand this connection to a worker before shutdown
    # is requested, so it is genuinely "already accepted" work to drain.
    time.sleep(0.1)

    proxy.process.send_signal(signal.SIGTERM)

    sock.settimeout(10)
    data = b""
    while b"\r\n" not in data:
        chunk = sock.recv(4096)
        if not chunk:
            break
        data += chunk
    assert data.startswith(b"HTTP/1.1 200")
    sock.close()

    exit_code = proxy.process.wait(timeout=5)
    assert exit_code == 0
