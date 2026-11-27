from __future__ import annotations

import os
import socket
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "python"))
from origin_server import OriginServer  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[2]


def _find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def _proxy_binary_path() -> Path:
    override = os.environ.get("PROXY_BINARY")
    if override:
        return Path(override)
    candidates = [
        REPO_ROOT / "build" / "proxy_server",
        REPO_ROOT / "build" / "Debug" / "proxy_server",
    ]
    for candidate in candidates:
        if candidate.exists():
            return candidate
    raise RuntimeError(
        "proxy_server binary not found; build it first (see scripts/build_and_test.sh) "
        "or set PROXY_BINARY=/path/to/proxy_server"
    )


@dataclass
class ProxyProcess:
    process: subprocess.Popen
    port: int

    @property
    def proxy_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"


@pytest.fixture
def origin():
    server = OriginServer()
    server.start()
    yield server
    server.stop()


def start_proxy(extra_args: list[str] | None = None) -> ProxyProcess:
    port = _find_free_port()
    args = [str(_proxy_binary_path()), "--port", str(port), "--bind", "127.0.0.1"]
    args += extra_args or []
    process = subprocess.Popen(
        args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
    )
    deadline = time.time() + 5
    while time.time() < deadline:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.settimeout(0.1)
            try:
                s.connect(("127.0.0.1", port))
                break
            except OSError:
                time.sleep(0.05)
    else:
        process.terminate()
        raise RuntimeError("proxy_server did not start listening in time")
    return ProxyProcess(process=process, port=port)


def stop_proxy(proxy: ProxyProcess, sig=None) -> int:
    import signal

    proxy.process.send_signal(sig or signal.SIGTERM)
    try:
        return proxy.process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proxy.process.kill()
        proxy.process.wait(timeout=5)
        raise


@pytest.fixture
def proxy():
    p = start_proxy()
    yield p
    if p.process.poll() is None:
        stop_proxy(p)


@pytest.fixture
def make_proxy():
    created: list[ProxyProcess] = []

    def _make(extra_args: list[str] | None = None) -> ProxyProcess:
        p = start_proxy(extra_args)
        created.append(p)
        return p

    yield _make
    for p in created:
        if p.process.poll() is None:
            stop_proxy(p)
