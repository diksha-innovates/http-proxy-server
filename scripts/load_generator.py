#!/usr/bin/env python3
"""Async load generator for http-proxy-server.

Fires concurrent HTTP GET requests through the proxy at a local origin
fixture for a fixed duration and reports throughput plus latency
percentiles. Each request opens its own connection and sends
`Connection: close`, matching the proxy's documented no-keep-alive
behavior (see README "Design decisions" -- this proxy serves exactly
one request per accepted connection).

Starts its own origin_server.py and proxy_server subprocess so it can
be run standalone (as scripts/build_and_test.sh does) or pointed at an
already-running proxy via --proxy-binary / --skip-origin.

Writes a raw per-request CSV (timestamp_s,latency_ms,status) plus a
one-line summary printed to stdout, so any number quoted in the README
traces back to a specific run's raw data -- never hand-typed.
"""
from __future__ import annotations

import argparse
import asyncio
import csv
import socket as socket_module
import subprocess
import sys
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "python"))
from origin_server import OriginServer  # noqa: E402


def _free_port() -> int:
    with socket_module.socket(socket_module.AF_INET, socket_module.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


async def _one_request(proxy_host: str, proxy_port: int, target_url: str) -> tuple[float, int]:
    start = time.perf_counter()
    reader, writer = await asyncio.open_connection(proxy_host, proxy_port)
    try:
        request = (
            f"GET {target_url} HTTP/1.1\r\n"
            f"Host: {proxy_host}\r\n"
            "Connection: close\r\n\r\n"
        ).encode()
        writer.write(request)
        await writer.drain()

        status_line = await reader.readline()
        if not status_line:
            raise ConnectionError("empty status line")
        status_code = int(status_line.split(b" ", 2)[1])

        content_length = 0
        while True:
            line = await reader.readline()
            if line in (b"\r\n", b""):
                break
            name, _, value = line.decode(errors="replace").partition(":")
            if name.strip().lower() == "content-length":
                content_length = int(value.strip())

        remaining = content_length
        while remaining > 0:
            chunk = await reader.read(min(65536, remaining))
            if not chunk:
                break
            remaining -= len(chunk)
        elapsed_ms = (time.perf_counter() - start) * 1000.0
        return elapsed_ms, status_code
    finally:
        writer.close()


async def _worker(
    proxy_host: str,
    proxy_port: int,
    target_url: str,
    deadline: float,
    results: list[tuple[float, float, int]],
) -> None:
    while time.perf_counter() < deadline:
        wall_time = time.time()
        try:
            elapsed_ms, status = await _one_request(proxy_host, proxy_port, target_url)
            results.append((wall_time, elapsed_ms, status))
        except (OSError, ConnectionError, ValueError):
            results.append((wall_time, -1.0, 0))


async def run_load_test(
    proxy_host: str, proxy_port: int, target_url: str, concurrency: int, duration_s: float
) -> list[tuple[float, float, int]]:
    deadline = time.perf_counter() + duration_s
    results: list[tuple[float, float, int]] = []
    workers = [
        asyncio.create_task(_worker(proxy_host, proxy_port, target_url, deadline, results))
        for _ in range(concurrency)
    ]
    await asyncio.gather(*workers)
    return results


def _percentile(sorted_values: list[float], pct: float) -> float:
    if not sorted_values:
        return 0.0
    k = (len(sorted_values) - 1) * (pct / 100.0)
    lo, hi = int(k), min(int(k) + 1, len(sorted_values) - 1)
    frac = k - lo
    return sorted_values[lo] + (sorted_values[hi] - sorted_values[lo]) * frac


def _wait_for_listening(host: str, port: int, timeout_s: float) -> None:
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        with socket_module.socket(socket_module.AF_INET, socket_module.SOCK_STREAM) as s:
            s.settimeout(0.1)
            try:
                s.connect((host, port))
                return
            except OSError:
                time.sleep(0.05)
    raise RuntimeError(f"nothing listening on {host}:{port} after {timeout_s}s")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--proxy-binary", default=str(REPO_ROOT / "build" / "proxy_server"))
    parser.add_argument("--concurrency", type=int, default=50)
    parser.add_argument("--duration", type=float, default=10.0, help="seconds")
    parser.add_argument("--path", default="/ok", help="origin path requested through the proxy")
    parser.add_argument("--out", default=str(REPO_ROOT / "results" / "load_test.csv"))
    args = parser.parse_args()

    origin = OriginServer()
    origin.start()

    proxy_port = _free_port()
    proxy_threads = max(4, min(args.concurrency, 64))
    proxy_proc = subprocess.Popen(
        [
            args.proxy_binary,
            "--port",
            str(proxy_port),
            "--bind",
            "127.0.0.1",
            "--threads",
            str(proxy_threads),
            "--max-queue",
            str(args.concurrency * 4),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    try:
        _wait_for_listening("127.0.0.1", proxy_port, timeout_s=5)

        target_url = f"http://127.0.0.1:{origin.port}{args.path}"
        print(
            f"Running load test: concurrency={args.concurrency} duration={args.duration}s "
            f"proxy_threads={proxy_threads} target={target_url}"
        )
        start = time.perf_counter()
        results = asyncio.run(
            run_load_test(
                "127.0.0.1", proxy_port, target_url, args.concurrency, args.duration
            )
        )
        wall_elapsed = time.perf_counter() - start
    finally:
        proxy_proc.terminate()
        try:
            proxy_proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proxy_proc.kill()
            proxy_proc.wait(timeout=5)
        origin.stop()

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["timestamp_s", "latency_ms", "status_code"])
        for wall_time, latency_ms, status in results:
            writer.writerow([f"{wall_time:.6f}", f"{latency_ms:.3f}", status])

    successes = [r for r in results if r[2] == 200]
    latencies = sorted(r[1] for r in successes)
    total_requests = len(results)
    req_per_sec = total_requests / wall_elapsed if wall_elapsed > 0 else 0.0

    print(f"requests={total_requests} successes={len(successes)} failures={total_requests - len(successes)}")
    print(f"req/s={req_per_sec:.1f}")
    if latencies:
        print(
            f"latency_ms p50={_percentile(latencies, 50):.2f} "
            f"p95={_percentile(latencies, 95):.2f} "
            f"p99={_percentile(latencies, 99):.2f} "
            f"max={latencies[-1]:.2f}"
        )
    print(f"raw CSV written to {out_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
