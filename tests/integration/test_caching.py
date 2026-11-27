from __future__ import annotations

import requests


def _proxies(proxy_url: str) -> dict:
    return {"http": proxy_url}


def test_second_get_is_served_from_cache(proxy, origin):
    url = f"http://127.0.0.1:{origin.port}/ok"

    first = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    assert first.status_code == 200
    assert first.headers["X-Cache"] == "MISS"

    second = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    assert second.status_code == 200
    assert second.headers["X-Cache"] == "HIT"

    # The cache hit must not have reached the origin a second time.
    assert origin.hit_count("/ok") == 1


def test_no_store_responses_are_never_cached(proxy, origin):
    url = f"http://127.0.0.1:{origin.port}/no-store"

    first = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    assert first.headers["X-Cache"] == "MISS"

    second = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    assert second.headers["X-Cache"] == "MISS"

    assert origin.hit_count("/no-store") == 2


def test_post_responses_are_never_cached(proxy, origin):
    url = f"http://127.0.0.1:{origin.port}/ok"

    requests.post(url, data=b"x", proxies=_proxies(proxy.proxy_url), timeout=5)
    second = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    # The POST must not have poisoned the GET cache key's first lookup.
    assert second.headers["X-Cache"] == "MISS"


def test_cache_expires_after_ttl(make_proxy, origin):
    proxy = make_proxy(["--cache-ttl-seconds", "1"])
    url = f"http://127.0.0.1:{origin.port}/ok"

    requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    import time

    time.sleep(1.5)
    second = requests.get(url, proxies=_proxies(proxy.proxy_url), timeout=5)
    assert second.headers["X-Cache"] == "MISS"
    assert origin.hit_count("/ok") == 2
