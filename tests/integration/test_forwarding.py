from __future__ import annotations

import json

import requests


def _proxies(proxy_url: str) -> dict:
    return {"http": proxy_url}


def test_forwards_get_request_to_origin(proxy, origin):
    url = f"http://127.0.0.1:{origin.port}/ok"
    response = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    assert response.status_code == 200
    body = json.loads(response.text)
    assert body["path"] == "/ok"


def test_forwards_post_request_with_body(proxy, origin):
    url = f"http://127.0.0.1:{origin.port}/ok"
    response = requests.post(
        url, data=b"request body", proxies=_proxies(proxy.proxy_url), timeout=5
    )
    assert response.status_code == 200
    assert response.headers["X-Echo-Length"] == str(len(b"request body"))


def test_proxies_non_200_status_verbatim(proxy, origin):
    url = f"http://127.0.0.1:{origin.port}/status?code=404"
    response = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    assert response.status_code == 404


def test_connect_method_returns_501(proxy):
    import socket

    with socket.create_connection(("127.0.0.1", proxy.port), timeout=5) as sock:
        sock.sendall(b"CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n")
        response = sock.recv(4096).decode()
    assert response.startswith("HTTP/1.1 501")


def test_malformed_request_returns_400(proxy):
    import socket

    with socket.create_connection(("127.0.0.1", proxy.port), timeout=5) as sock:
        sock.sendall(b"NOT A REQUEST\r\n\r\n")
        response = sock.recv(4096).decode()
    assert response.startswith("HTTP/1.1 400")


def test_origin_form_without_host_header_returns_400(proxy):
    import socket

    with socket.create_connection(("127.0.0.1", proxy.port), timeout=5) as sock:
        sock.sendall(b"GET /path HTTP/1.1\r\n\r\n")
        response = sock.recv(4096).decode()
    assert response.startswith("HTTP/1.1 400")


def test_connect_to_dead_upstream_returns_502(proxy):
    import socket

    # Bind and immediately close: the port is very likely still free for
    # the proxy's connect attempt but nothing is listening on it.
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        dead_port = probe.getsockname()[1]

    url = f"http://127.0.0.1:{dead_port}/anything"
    response = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    assert response.status_code == 502


def test_metrics_endpoint_reports_counters(proxy, origin):
    url = f"http://127.0.0.1:{origin.port}/ok"
    requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)

    # This hits the proxy's own /metrics endpoint directly, not through a
    # tunnel -- it must bypass any OS-level HTTP proxy configured on the
    # test machine (requests otherwise honors it even for 127.0.0.1).
    metrics_response = requests.get(
        f"{proxy.proxy_url}/metrics", proxies={"http": None, "https": None}, timeout=5
    )
    assert metrics_response.status_code == 200
    assert "proxy_total_requests" in metrics_response.text
