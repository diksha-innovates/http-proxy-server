from __future__ import annotations

import socket
import time


def _send_proxy_request(sock: socket.socket, origin_port: int, path: str) -> None:
    request = (
        f"GET http://127.0.0.1:{origin_port}{path} HTTP/1.1\r\n"
        f"Host: 127.0.0.1:{origin_port}\r\n"
        "Connection: close\r\n\r\n"
    ).encode()
    sock.sendall(request)


def _read_status_line(sock: socket.socket) -> str:
    data = b""
    sock.settimeout(10)
    while b"\r\n" not in data:
        chunk = sock.recv(4096)
        if not chunk:
            break
        data += chunk
    return data.split(b"\r\n", 1)[0].decode()


def test_third_concurrent_request_rejected_with_503(make_proxy, origin):
    # One worker, one queue slot: request 1 occupies the worker, request 2
    # fills the single queue slot, and request 3 must be rejected outright.
    proxy = make_proxy(["--threads", "1", "--max-queue", "1"])

    sock1 = socket.create_connection(("127.0.0.1", proxy.port), timeout=5)
    _send_proxy_request(sock1, origin.port, "/slow?ms=600")
    # Give the single worker thread time to dequeue request 1 and start
    # blocking on the slow origin, so request 2 lands in the now-empty queue.
    time.sleep(0.2)

    sock2 = socket.create_connection(("127.0.0.1", proxy.port), timeout=5)
    _send_proxy_request(sock2, origin.port, "/slow?ms=600")
    time.sleep(0.1)

    sock3 = socket.create_connection(("127.0.0.1", proxy.port), timeout=5)
    _send_proxy_request(sock3, origin.port, "/ok")

    status3 = _read_status_line(sock3)
    assert status3.startswith("HTTP/1.1 503"), status3
    sock3.close()

    status1 = _read_status_line(sock1)
    assert status1.startswith("HTTP/1.1 200"), status1
    sock1.close()

    status2 = _read_status_line(sock2)
    assert status2.startswith("HTTP/1.1 200"), status2
    sock2.close()
