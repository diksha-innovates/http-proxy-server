from __future__ import annotations

import requests


def _proxies(proxy_url: str) -> dict:
    return {"http": proxy_url}


def test_slow_upstream_returns_504(make_proxy, origin):
    proxy = make_proxy(["--upstream-timeout-ms", "200"])
    url = f"http://127.0.0.1:{origin.port}/slow?ms=2000"
    response = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=10)
    assert response.status_code == 504


def test_fast_upstream_within_timeout_succeeds(make_proxy, origin):
    proxy = make_proxy(["--upstream-timeout-ms", "2000"])
    url = f"http://127.0.0.1:{origin.port}/slow?ms=50"
    response = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=10)
    assert response.status_code == 200
