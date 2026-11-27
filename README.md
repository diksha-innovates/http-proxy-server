# http-proxy-server

A multithreaded HTTP/1.1 forward proxy for local testing, written in C++20 from raw POSIX sockets up.

## Problem

I wanted a from-scratch forward proxy that behaves correctly under concurrent load, misbehaving
upstreams, and malformed input, without leaning on an existing HTTP library to do the hard parts.
That means: an incremental parser that doesn't trust the network, a worker pool that degrades to
`503` instead of falling over under overload, `poll()`-driven timeouts that turn a hung upstream into
a clean `502`/`504` instead of a stuck thread, a thread-safe cache, and a graceful shutdown path that
doesn't drop in-flight work. It only forwards plain HTTP (`CONNECT` is explicitly out of scope, see
below) and only binds to `127.0.0.1` — this is a local testing tool, not something meant to sit on a
public interface.

## Features

- **Forwarding**: `GET`/`POST`/etc. over absolute-form (`GET http://host/path HTTP/1.1`, what RFC 7230
  §5.3.2 requires clients to send a proxy) or origin-form + `Host:` (what most real HTTP libraries
  actually send when pointed at a proxy).
- **Incremental, I/O-free HTTP/1.x parser**: request and response grammars share one state machine;
  handles `Content-Length`, chunked transfer-encoding (with trailers), and response-body-until-close.
  Byte-at-a-time feeding is unit-tested directly.
- **Bounded thread pool**: fixed worker count, bounded queue. A full queue is an immediate `503`, never
  unbounded memory growth.
- **Upstream timeouts**: `poll()`-based connect/read/write timeouts turn a hung or dead upstream into
  `502` (connect/protocol failure) or `504` (timeout), never a stuck worker thread.
- **GET cache**: thread-safe, TTL + byte-budget-bounded LRU, keyed by the normalized absolute URL.
  Honors `Cache-Control: no-store`. Reports `X-Cache: HIT|MISS|BYPASS`.
- **Metrics**: `GET /metrics` on the proxy itself returns plain-text counters (Prometheus-style, but not
  claiming the exposition format).
- **Graceful shutdown**: `SIGINT`/`SIGTERM` stop accepting new connections and let already-accepted
  work finish before the process exits.
- **`CONNECT` → `501`**: HTTPS tunneling is explicitly unsupported (see Design decisions).

## Architecture

```mermaid
flowchart TB
    subgraph Client
        C[HTTP client]
    end
    subgraph Proxy["proxy_server process"]
        direction TB
        SRV["Server::run()\naccept loop, poll() on listen socket + shutdown pipe"]
        TP["ThreadPool\nfixed workers, bounded queue"]
        CH["handle_connection()\nparse -> route -> fetch -> respond"]
        PARSE[HttpParser]
        CACHE["LruCache\nTTL + byte budget"]
        UP["upstream_client\nconnect, send, parse response"]
        MET[Metrics counters]
        SRV -->|try_submit| TP
        TP --> CH
        CH --> PARSE
        CH --> CACHE
        CH --> UP
        CH --> MET
    end
    subgraph Origin
        O[Upstream HTTP server]
    end
    C -- TCP --> SRV
    UP -- TCP --> O
```

## Module-by-module walkthrough

- **`http_parser.{hpp,cpp}`** — The core correctness-critical piece. An incremental state machine
  (`StartLine -> Headers -> Body* -> Done`) that takes raw bytes via `feed()` from anywhere (a real
  socket, a test, one byte at a time) and never blocks or does I/O itself — that's what makes it
  unit-testable without a network (`tests/unit/test_http_parser.cpp`, 26 cases). All limits
  (`max_header_count`, `max_body_bytes`, `max_chunk_size`, etc.) are enforced incrementally, so a
  slow-trickling attacker can't force unbounded buffering. **What breaks if changed**: the start-line
  splitter (`split_start_line`) deliberately caps at 3 tokens where the 3rd absorbs the rest of the
  line — collapsing that back to an unbounded whitespace split (as an earlier version of this file
  did) silently breaks parsing of every multi-word HTTP reason phrase ("Not Found", "Internal Server
  Error", ...), which is most of them. There's a dedicated regression test for this
  (`HttpParserResponse.ReasonPhraseWithManyWordsIsKeptWhole`).
- **`socket.{hpp,cpp}`** — RAII wrapper (`Socket`) around one fd: move-only, closes in the destructor,
  so no code path can leak an fd on an exception or early return. `listen_tcp`/`connect_tcp` are the
  only places that touch `getaddrinfo`/`bind`/`listen`/`connect`; `wait_readable`/`wait_writable` wrap
  `poll()` for the timeout logic everything else depends on.
- **`thread_pool.{hpp,cpp}`** — Fixed worker count, `std::deque`-backed bounded queue guarded by one
  mutex + condition variable. `try_submit()` never blocks: a full queue returns `false` immediately so
  the accept loop can answer `503` instead of queuing indefinitely. `shutdown()` stops new submissions
  but lets queued/in-flight work finish before joining.
- **`connection_handler.{hpp,cpp}`** — Owns one request end-to-end: read until a full request or
  timeout, route (`/metrics`, `CONNECT`, or forward), check the cache, call the upstream client, cache
  the response if eligible, write the response. Strips hop-by-hop headers (`Connection`,
  `Transfer-Encoding`, `Keep-Alive`, `Proxy-Connection`, `Content-Length` — the last because the proxy
  recomputes it from the decoded body) before relaying headers either direction.
- **`upstream_client.{hpp,cpp}`** — `parse_proxy_target()` turns a request target into host/port/path
  (absolute-form or origin-form+Host). `fetch_from_upstream()` connects, writes a re-framed
  `Connection: close` request, and parses the response with the same `HttpParser` used for requests.
- **`lru_cache.{hpp,cpp}`** — `std::list` + `std::unordered_map<key, list::iterator>`, one mutex. O(1)
  get/put/evict. TTL is checked lazily on `get()`, not with a background sweeper — simpler, and cache
  traffic is a small fraction of total proxy work, so lazy expiry costs nothing that matters.
- **`metrics.{hpp,cpp}`** — Plain `std::atomic<uint64_t>` counters, rendered as text on demand. The
  snapshot isn't atomic as a *whole* (see the comment in `metrics.hpp`) — an accepted trade-off; exact
  cross-counter consistency isn't worth a global lock on the hot path for a metrics endpoint.
- **`server.{hpp,cpp}`** — Owns the listen socket, thread pool, cache, and metrics for one process.
  `SIGINT`/`SIGTERM` write one byte to a self-pipe from an async-signal-safe handler; the accept loop
  `poll()`s the listen socket *and* that pipe's read end together, so shutdown is observed immediately
  instead of waiting on `accept()`'s `EINTR`.
- **`config.{hpp,cpp}`** — Minimal hand-rolled flag parser (`--port`, `--threads`, `--cache-ttl-seconds`,
  ...). No library — the surface is ~10 flags, not worth a dependency.

## Data flow (one request)

1. `Server::run()`'s `poll()` wakes on the listen socket; `accept()` in a loop until `EAGAIN`.
2. Each accepted connection is handed to `ThreadPool::try_submit`. Full queue → immediate `503`.
3. A worker runs `handle_connection()`: reads from the client into an `HttpParser(Request)` until
   `Complete`/`Error`/timeout.
4. Route: `/metrics` and `CONNECT` are handled locally; everything else goes through
   `parse_proxy_target()`.
5. `GET`s check the cache first (`X-Cache: HIT` short-circuits straight to the client).
6. On a miss, `fetch_from_upstream()` connects (bounded by `--upstream-connect-timeout-ms`), sends a
   re-framed request, and parses the response with a second `HttpParser(Response)` instance.
7. Cacheable 200s are stored; the response (cache hit, forwarded, or an error page) is written back to
   the client with `Connection: close`, and the connection is closed. **No keep-alive** — see Design
   decisions.

## Design decisions and trade-offs

- **No persistent/keep-alive client connections.** Every connection serves exactly one request. This
  sidesteps an entire class of bugs (pipelining, pathological keep-alive clients holding a worker
  thread forever) at the cost of one extra TCP handshake per request vs. a browser's or curl's native
  keep-alive. For a *local testing* proxy, correctness and a smaller state space won by a wide margin
  over matching browser-grade throughput.
- **`CONNECT` → `501`, not a tunnel.** Implementing a real `CONNECT` tunnel means blind-forwarding raw
  TLS bytes bidirectionally for the connection's lifetime, which doesn't fit the "one worker thread
  parses one HTTP message then returns" model the rest of the proxy is built on without a second,
  different I/O loop just for tunnels. Rejecting with a documented `501` was the honest choice over a
  half-built tunnel.
- **One mutex for the whole LRU cache**, not per-bucket locking. Cache gets/puts are a minority of
  total proxy work (every request parses/forwards; only `GET`s touch the cache). A single lock keeps
  LRU-reorder-on-hit and evict-on-put provably correct; sharding it would add real complexity for a
  resource that isn't the bottleneck (see Benchmark methodology — cache hits are ~3x faster than
  uncached fetches *before* any lock contention argument even comes up).
- **Thread-per-request via a bounded pool, not an event loop (epoll/io_uring).** An event loop driving
  one or a few threads would scale further, but means every I/O operation in the parser and upstream
  client becomes a state machine resumed across callbacks. The bounded-pool model keeps
  `handle_connection()` straight-line, blocking code, which is far easier to get *correct* first. The
  `--threads`/`--max-queue` knobs plus `503` on overload are the deliberate trade for that simplicity —
  this proxy trades some throughput ceiling for code that's easy to reason about and verify under
  TSan.
- **Response reason-phrase handling.** The parser caps the start-line split at 3 tokens so a multi-word
  reason phrase ("Internal Server Error") is captured whole as the 3rd token, rather than
  whitespace-splitting unboundedly. An earlier version of this parser did the latter and silently
  returned `502` for the majority of real-world non-2xx/non-OK responses — caught by the integration
  test `test_proxies_non_200_status_verbatim` (see "Debugging stories" in INTERVIEW_QUESTIONS.md).
- **No chunked *request* bodies toward the client's perspective being re-chunked** — the proxy always
  decodes the upstream body fully (whether `Content-Length` or chunked) and re-sends it to the client
  with a freshly computed `Content-Length`. Simpler than streaming/re-chunking, at the cost of
  buffering the whole body in memory (bounded by `max_body_bytes`, 10 MiB by default).
- **IPv4 only (`AF_INET`).** `inet_pton`/`sockaddr_in` throughout. Kept the socket code simpler for a
  local-testing tool; IPv6 support would mean `AF_INET6`/`sockaddr_in6` plumbing through `Socket`,
  `listen_tcp`, and `connect_tcp` with no behavioral payoff for a proxy that only binds `127.0.0.1`.

## Complexity analysis

- **`HttpParser::feed`**: amortized O(bytes fed) total per message — each byte is examined a constant
  number of times across line buffering/body copying; no re-scanning of already-consumed input.
- **`LruCache::get`/`put`**: O(1) — `unordered_map` lookup + `list` splice/push/pop are all O(1).
  `evict_locked` is O(k) in the number of entries evicted to make room, not O(n) in cache size.
- **`ThreadPool::try_submit`/worker dequeue**: O(1) — `std::deque::push_back`/`pop_front` under one
  lock.
- **Per-request proxy overhead**: O(request size + response size) — one parse pass each direction, no
  re-parsing.

## Build & run

### macOS
```sh
brew install cmake   # if not already installed
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/proxy_server --port 8888
```

### Linux
```sh
sudo apt-get install -y cmake g++
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/proxy_server --port 8888
```

### Everything at once (clean clone)
```sh
./scripts/build_and_test.sh
```
This configures/builds/tests the Debug, ASan+UBSan, and TSan variants, sets up a project-local
`.venv`, runs the full `pytest` integration suite against the Debug binary, and runs the load
generator (writing `results/load_test.csv`). It's exactly what CI runs (plus the integration/benchmark
steps, which CI leaves to the unit test matrix for speed — see `.github/workflows/ci.yml`).

### CLI flags
```
Usage: proxy_server [options]
  --port N                  listen port (default 8888)
  --bind ADDR               bind address (default 127.0.0.1)
  --threads N               worker thread count (default 8)
  --max-queue N             bounded task queue size (default 64)
  --client-timeout-ms N     client I/O timeout (default 5000)
  --upstream-connect-timeout-ms N  upstream connect timeout (default 3000)
  --upstream-timeout-ms N   upstream I/O timeout (default 5000)
  --cache-max-bytes N       cache capacity in bytes (default 16777216)
  --cache-ttl-seconds N     cache entry TTL (default 30)
  --help                    print this message
```

## Demo walkthrough (real output, captured on this Mac)

Started the proxy on `127.0.0.1:9091` against the Python origin fixture, then drove it with `curl`:

```
$ ./build/proxy_server --port 9091
http-proxy-server listening on 127.0.0.1:9091 (threads=8, queue=64)
```

First `GET` — a cache miss, forwarded to the origin:
```
$ curl -s -D - -o /dev/null -x http://127.0.0.1:9091 http://127.0.0.1:<origin-port>/ok
HTTP/1.1 200 OK
Content-Type: text/plain
X-Hit-Count: 1
Content-Length: 31
Connection: close
X-Cache: MISS
```

Same URL again — served from the cache, origin never touched a second time:
```
HTTP/1.1 200 OK
Content-Type: text/plain
X-Hit-Count: 1
Content-Length: 31
Connection: close
X-Cache: HIT
```

A non-2xx upstream response, forwarded verbatim with its multi-word reason phrase intact (this is the
behavior the start-line parsing fix above exists for):
```
$ curl -s -D - -o /dev/null -x http://127.0.0.1:9091 http://127.0.0.1:<origin-port>/status?code=404
HTTP/1.1 404 Not Found
Content-Type: text/plain
Content-Length: 11
Connection: close
X-Cache: MISS
```

`CONNECT`, explicitly unsupported:
```
$ curl -s -D - -o /dev/null -x http://127.0.0.1:9091 -X CONNECT example.com:443
HTTP/1.1 501 Not Implemented
Content-Type: text/plain
Content-Length: 57
Connection: close
```

Metrics after the above:
```
$ curl -s http://127.0.0.1:9091/metrics
proxy_total_requests 5
proxy_cache_hits 1
proxy_cache_misses 2
proxy_upstream_errors 0
proxy_upstream_timeouts 0
proxy_overload_rejections 0
proxy_bad_requests 0
proxy_connect_rejections 1
proxy_active_connections 1
```

Graceful shutdown (`SIGTERM`) prints the final metrics snapshot and exits 0:
```
proxy_total_requests 5
...
shutdown complete
```

## Benchmark methodology

`scripts/load_generator.py` starts the origin fixture and a `proxy_server` subprocess, then runs N
concurrent `asyncio` workers for a fixed wall-clock duration. Each worker opens a brand-new connection
per request (matching the proxy's own no-keep-alive behavior), sends `GET <absolute-url> HTTP/1.1` with
`Connection: close`, reads the status line + headers + exactly `Content-Length` body bytes, and records
latency. Raw per-request rows (`timestamp_s,latency_ms,status_code`) are written to CSV — the numbers
below are computed from that CSV, never hand-typed. Every run uses the **Debug** build (`build/proxy_server`,
the same binary the test suite exercises) — there is no separate Release/NDEBUG build for this project,
so these numbers include an unoptimized build's overhead and should be read as "this proxy under test
conditions," not a production throughput claim.

Measured 2026-11-27 on this machine (Apple M1, macOS 27.0, Apple clang 21.0.0, `-O0`/Debug, no
sanitizers):

| Run | Concurrency | Duration | Path | Requests | req/s | p50 | p95 | p99 | max |
|---|---|---|---|---|---|---|---|---|---|
| `results/load_test.csv` | 50 | 10s | `/ok` (cache-hit-dominated after request 1) | 81,906 | 8,187 | 5.55 ms | 8.28 ms | 13.09 ms | 44.7 ms |
| `results/load_test_uncached.csv` | 50 | 10s | `/no-store` (every request is a real upstream round trip) | 18,701 | 1,794 | 16.95 ms | 30.88 ms | 464.09 ms | 500.3 ms |
| `results/load_test_single_conn.csv` | 1 | 5s | `/ok` (sequential, no queueing) | 18,730 | 3,745 | 0.23 ms | 0.26 ms | 0.35 ms | 231.0 ms |

Machine/compiler metadata for each run is in `results/metadata.txt`. (Re-running
`scripts/load_generator.py` on a shared dev machine gives numbers that vary run to run by a factor of
~2 at the tail percentiles — these are the actual numbers from the run checked into this README's
history, not cherry-picked; see "Reading these numbers" below for why the tail is noisy.)

**Reading these numbers**: the `/ok` run is served from cache for all but its first request, so it's
mostly measuring "accept + parse request + cache lookup + write response" — no upstream round trip.
`/no-store` is never cached, so every request pays a full upstream connect + forward + parse round trip
through the (single-process, `ThreadingHTTPServer`-based) Python origin fixture, which is itself a
real bottleneck here — the ~4.6x req/s gap vs. the cached run is a lower bound on what caching buys, not
an upper bound on this proxy's own ceiling. The uncached run's p99/max are especially noisy (464 ms /
500 ms, vs. a 17 ms p50) because 50 concurrent workers hammering a single-process, non-cached Python
origin server produces real queueing on *that* fixture's side, not inside the proxy — this is a known
limitation of the test fixture, documented here rather than smoothed over. The single-connection run
shows there's no queueing delay at `concurrency=1`: sub-millisecond p50/p95/p99, with an occasional
multi-ms outlier (Python/OS scheduling jitter on a shared dev machine, not the proxy).

One thing I had to fix to get a *trustworthy* benchmark: an early `/ok` run at concurrency=50 showed
34/91,599 requests failing with `502`. I initially suspected a proxy concurrency bug, but the raw CSV
showed the 502s weren't clustered at the end (ruling out a shutdown race) and `Socket::connect_tcp`
only returns `ConnectFailed` on an actual OS-level connect failure. The real cause: Python's
`socketserver.TCPServer.request_queue_size` (used by the origin fixture, `ThreadingHTTPServer`) defaults
to **5** — far smaller than a 50-wide concurrent-connect burst. I bumped it to 256 in
`python/origin_server.py` (see the comment there) and reran: 0 failures across every run since. This
was a test-fixture limitation, not a proxy bug, but it's exactly the kind of thing a sloppy benchmark
run would have mis-attributed.

## Testing strategy

- **Unit tests** (`tests/unit/`, GoogleTest, 38 cases): `HttpParser` (request/response grammars,
  chunked decoding, every documented limit, malformed input, one-byte-at-a-time feeding),
  `LruCache` (hit/miss/expiry/eviction/overwrite/size accounting), `ThreadPool` (submission, queue-full
  rejection, shutdown draining, post-shutdown rejection).
- **Integration tests** (`tests/integration/`, pytest, 18 cases, against the real compiled binary):
  forwarding (GET/POST, non-200 passthrough, malformed requests, missing `Host`, dead upstream),
  caching (hit/miss, `no-store`, POST never cached, TTL expiry), timeouts (`504` on a slow upstream),
  overload (`503` on a full queue), graceful shutdown (`SIGINT`/`SIGTERM`, in-flight request survives).
- **Sanitizers**: the full unit suite passes clean under ASan+UBSan and under ThreadSanitizer (this
  project is multithreaded by construction — the accept loop, N workers, and the cache/metrics they all
  share). `scripts/build_and_test.sh` runs all three configurations every time, not just Debug.
- **Flakiness check**: `ThreadPool.RejectsWhenQueueIsFull` synchronizes on the worker actually starting
  (not just being submitted) via a dedicated condition variable, specifically to avoid a race where
  submission #2 could land before the queue looked "full" yet. Verified stable across 50 consecutive
  runs under plain Debug and 30 under TSan with no failures or hangs.

## Limitations

- **No `CONNECT`/HTTPS tunneling** (`501` by design — see Design decisions).
- **No persistent/keep-alive connections** — one request per TCP connection, by design.
- **IPv4 only.**
- **Bodies are fully buffered** (bounded by `max_body_bytes`, default 10 MiB) — no streaming forward
  of large bodies.
- **Cache key is the exact absolute URL string** — no normalization (e.g. query parameter ordering,
  default-port elision beyond what `make_cache_key` already does) beyond that.
- **The origin fixture used for local testing/benchmarking is single-process Python**
  (`python/origin_server.py`) — it is deliberately not meant to be fast; it's there to make test timing
  and responses controllable, not to measure this proxy's absolute ceiling (see Benchmark methodology).
- **This sandbox's macOS has a system-level HTTP proxy configured** (`scutil --proxy`), which meant one
  integration test (`test_metrics_endpoint_reports_counters`) needed an explicit
  `proxies={"http": None, "https": None}` to stop `requests` from routing a `127.0.0.1` request through
  it. Harmless on a machine without a system proxy, but worth knowing why that line is there.

## Future work

- A real `CONNECT` tunnel (would need a second I/O path: blind bidirectional byte forwarding for the
  tunnel's lifetime, separate from the "parse one HTTP message" model everything else uses).
- IPv6 (`AF_INET6` plumbing through `Socket`).
- Streaming request/response bodies instead of fully buffering, for large payloads.
- An `epoll`/event-loop variant to compare against the bounded-thread-pool model's throughput ceiling.

## What I learned

The most valuable bug in this project wasn't a crash or a sanitizer finding — it was a parser that
*looked* correct, had a passing unit test, and was wrong for almost every real response. The original
status-line parser split on every space with no limit, so any reason phrase with a space in it
("Not Found", "Internal Server Error", "Moved Permanently" — i.e., most HTTP status codes that aren't
`200 OK`) produced more than 3 tokens and failed to parse, which the proxy then reported to the client
as a generic `502`. The existing unit test didn't catch this because it was written to assert the
*broken* behavior ("reason phrase truncated, this is a documented limitation") rather than testing
against a real multi-word status line. The integration test that forwards an actual `404` from a real
HTTP server is what caught it — a good reminder that a unit test asserting your current behavior is
only as good as whether that behavior is actually correct, and that testing against a real second
implementation (Python's `http.server`) catches classes of bugs that hand-written fixtures won't.

## Attribution / provenance

Built solo end-to-end: architecture, sockets/parser/thread-pool/cache implementation, the test suites
(unit + integration), the benchmark tooling, and this documentation.
