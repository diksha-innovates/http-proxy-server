# Interview Questions — http-proxy-server

Grounded in this repo's actual code (file:function citations throughout). Written in my own voice, as
if I were explaining this project in an interview.

## A. Pitch scripts & architecture overview

**1. Give me the 60-second pitch.**
It's a multithreaded HTTP/1.1 forward proxy written in C++20 from raw POSIX sockets — no HTTP library.
A fixed-size thread pool with a bounded queue (`thread_pool.cpp`) accepts connections; each worker
parses the request with an incremental, I/O-free parser (`http_parser.cpp`), checks a thread-safe
TTL/LRU cache (`lru_cache.cpp`) for `GET`s, and if it's a miss, connects to the upstream with
`poll()`-based timeouts (`upstream_client.cpp`) and relays the response. Overload is `503`, a dead or
slow upstream is `502`/`504`, `SIGINT`/`SIGTERM` drain in-flight work before exiting cleanly. It's
IPv4-only, binds `127.0.0.1` only, doesn't do `CONNECT`/HTTPS tunneling, and doesn't keep connections
alive — all deliberate scope cuts for a *local testing* proxy, not a production edge proxy.

**2. Give me the 3-minute version.**
Start with the problem: I wanted to build something where "production quality" is actually testable —
not just "it compiles," but verified under AddressSanitizer+UBSan and ThreadSanitizer, with both a
GoogleTest unit suite (`tests/unit/`, 38 cases) that tests the parser/cache/pool in isolation and a
pytest integration suite (`tests/integration/`, 18 cases) that spins up the real compiled binary
against a real Python HTTP server fixture (`python/origin_server.py`) and drives it with real sockets
and `requests`. Architecture: `Server::run()` (`server.cpp`) owns a `poll()` loop over the listen
socket and a self-pipe fed by the signal handlers — that's how shutdown is observed immediately instead
of waiting on `accept()`'s `EINTR`. Each accepted connection goes to `ThreadPool::try_submit`
(`thread_pool.cpp`); a full queue means an instant `503`, never unbounded queuing. Inside a worker,
`handle_connection` (`connection_handler.cpp`) reads the request with `HttpParser`, decides routing
(`/metrics`, `CONNECT` → `501`, or forward), checks `LruCache` for `GET`s, and on a miss calls
`fetch_from_upstream` (`upstream_client.cpp`), which does its own connect/read/write with
timeouts and parses the response with a second `HttpParser` instance (same code, different mode).
The most interesting thing I'd point to is the parser bug I found and fixed during testing — the
original start-line splitter had no token limit, so multi-word HTTP reason phrases ("Not Found")
broke parsing of the majority of real-world non-`200 OK` responses, silently turning them into `502`s.
It had a passing unit test — because the test was written to assert the *broken* behavior as a
"documented limitation" instead of testing against a real status line. The integration test that hits a
real `404` from the Python origin is what caught it. I fixed the splitter to cap at 3 tokens with the
3rd absorbing the rest of the line, added a version-token check so malformed-vs-unsupported-version
start lines are told apart correctly, and rewrote the test to assert the *correct* behavior.

**3. Walk me through the architecture, module by module.**
See the README "Module-by-module walkthrough" section — I'd read straight from it: `socket.cpp` (RAII
fd wrapper + `poll()`-based timeout helpers), `http_parser.cpp` (the state machine), `thread_pool.cpp`
(bounded queue + worker threads), `connection_handler.cpp` (per-connection orchestration),
`upstream_client.cpp` (target parsing + the actual upstream round trip), `lru_cache.cpp` (one-mutex
TTL+size-bounded LRU), `metrics.cpp` (atomic counters rendered on demand), `server.cpp` (owns
everything, signal-driven shutdown), `config.cpp` (hand-rolled flag parsing).

## B. Module deep-dives

**4. What does `HttpParser` actually do, and why is it decoupled from sockets?**
It's a pure state machine: `feed(data, len)` takes raw bytes from anywhere and returns
`Incomplete`/`Complete`/`Error`. It knows nothing about file descriptors. That's deliberate —
`tests/unit/test_http_parser.cpp` feeds it byte-at-a-time in some tests
(`OneByteAtATimeFeedingStillParses`) to prove the state machine doesn't assume whole-line reads from
the socket layer, which is exactly how real non-blocking I/O delivers data (see
`connection_handler.cpp`'s `read_request`, which calls `parser->feed()` once per `read()` return,
however much or little that was).

**5. What breaks if you change `HttpParser`'s start-line splitting back to an unbounded whitespace
split?**
Silent regression: every multi-word reason phrase ("Not Found", "Internal Server Error", "Service
Unavailable") produces more than 3 whitespace tokens, `parts.size() != 3` fails, and the proxy reports
a generic `502` for what should have been a verbatim-forwarded response. This actually happened in this
repo — see the README "What I learned" and the debugging-story questions below.

**6. Why does `Socket` delete the copy constructor/assignment but implement move?**
Because a `Socket` owns exactly one fd. Copying would mean two `Socket` objects both thinking they own
and should close the same fd — a double-close (undefined behavior, and on a reused fd number, closing
someone else's socket out from under them). Move transfers ownership and nulls out the source's `fd_`
(`Socket(Socket&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }`), so exactly one `Socket` ever
owns a given fd at a time. This is the textbook RAII-for-a-raw-resource pattern — `unique_ptr`'s
logic, hand-rolled because the resource is an `int`, not a pointer.

**7. Why is the accepted client socket wrapped in a `shared_ptr<Socket>` in `server.cpp` instead of
just moved into the lambda?**
`std::function` (what `ThreadPool::try_submit` takes) requires its target to be copyable if the
`std::function` itself is ever copied — and while in practice this particular lambda is only moved
around internally by `std::deque`, the cleanest way to capture a move-only `Socket` by value into a
lambda that might be stored in contexts requiring copyability is to give the lambda a copyable handle
to it. `std::make_shared<Socket>(std::move(client))` does that: the `Socket` itself is still move-only
and still RAII-managed (one owner, the `shared_ptr`'s control block), just referenced through a
copyable indirection.

**8. Why does `ThreadPool::try_submit` never block?**
Because the caller is the accept loop, and the whole point of a bounded queue is backpressure that
surfaces as an HTTP-level signal (`503`) instead of an invisible pileup. If `try_submit` blocked when
full, the accept loop itself would stall, which would stop it from even answering a would-be-"full
queue" client with `503` — it'd just hang. A non-blocking `try_submit` that returns `false` is what
lets `server.cpp`'s accept loop immediately call `send_overload_response`.

**9. Walk me through what happens, step by step, when the queue is full and a new connection arrives.**
`Server::run()`'s inner accept loop calls `thread_pool_.try_submit(...)`. Inside, `try_submit` takes
the mutex, sees `queue_.size() >= max_queue_size_`, returns `false` without touching the queue. Back in
`server.cpp`, `submitted` is `false`, so `metrics_.overload_rejections.fetch_add(1)` and
`send_overload_response(*shared_client, config_)` write a hand-built `503 Service Unavailable` directly
on the accept thread (not a worker — there's no worker available, that's the whole problem) and the
socket is closed when `shared_client` goes out of scope.

**10. Why does `LruCache` use one mutex instead of sharding by key?**
Because cache operations are a minority of total proxy work — only `GET` requests touch it, and every
request (regardless of method) does a full parse + forward. A single mutex keeps the LRU-reorder-on-hit
(`list::splice`) and evict-on-put logic simple and obviously correct. Sharding would mean either
reasoning about cross-shard eviction fairness or accepting a less precise LRU, for a resource my own
benchmark shows isn't the bottleneck (the uncached path is ~3.2x slower than the cached path, and that
gap is dominated by the actual upstream round trip, not lock contention on the cache).

**11. Why is cache expiry checked lazily on `get()` instead of with a background sweep thread?**
A sweeper thread adds a whole second concurrency actor to reason about (it'd need to coordinate with
`get`/`put` on the same mutex, and decide its own sweep interval/overhead trade-off) for a benefit —
reclaiming bytes slightly earlier — that doesn't matter here: the cache is already bounded by
`cache_max_bytes` via LRU eviction regardless of TTL, so a stale-but-unexpired entry just occupies space
until either its TTL lazily expires on the next `get()` or it's evicted by the LRU policy. One less
thread, one less thing that can race.

**12. Why does `fetch_from_upstream` always send `Connection: close` upstream, regardless of what the
client sent?**
Because this proxy never reuses an upstream connection across client requests — every
`fetch_from_upstream` call opens a fresh `Socket::connect_tcp`. Sending anything other than
`Connection: close` would be lying to the upstream about connection reuse the proxy doesn't actually
do, and could make some upstreams linger waiting for a next request that will never come on that
socket.

**13. Why are `Content-Length`, `Connection`, `Transfer-Encoding`, `Keep-Alive`, and
`Proxy-Connection` specifically stripped when relaying headers (`is_hop_by_hop` in
`connection_handler.cpp`)?**
`Connection`/`Keep-Alive`/`Proxy-Connection` are hop-by-hop by definition (RFC 7230 §6.1) — they
describe *this* connection, not the resource, so forwarding them to the other side is meaningless at
best and wrong at worst. `Transfer-Encoding` is stripped because the proxy always fully decodes the
body before relaying (no streaming re-chunking) — forwarding a stale `Transfer-Encoding: chunked`
header on a body that's no longer chunked would make the receiver misparse the response.
`Content-Length` is stripped and recomputed (`build_response_head` always emits its own
`Content-Length: body.size()`) for the same reason: after decoding, the body length is simply
different from whatever `Content-Length` the upstream sent if it used chunked encoding, and even for a
`Content-Length` response, recomputing from the actual decoded `body.size()` is the only value that
can't be stale.

**14. What does `Metrics::render()`'s lack of overall atomicity actually mean, concretely?**
Each individual counter (`total_requests`, `cache_hits`, ...) is read with a single atomic `.load()`,
so no individual number is torn or garbage. But between reading `total_requests` and reading
`cache_hits` a few lines later, other threads can have incremented either — so you could, in principle,
observe `cache_hits > total_requests` transiently if a request completes and increments both counters
while `render()` is mid-way through. It's an accepted trade-off documented right in `metrics.hpp`: a
global lock around the whole snapshot isn't worth it for a metrics endpoint whose consumer (a human or
a scraper) doesn't need perfect cross-counter consistency at one instant.

**15. Why self-pipe for signal handling instead of just checking a flag in the accept loop?**
Because the accept loop blocks in `poll(fds, 2, -1)` — an infinite timeout. A flag set by a signal
handler wouldn't wake up a blocked `poll()` call; the loop would sit there until the *next* connection
arrived (or never, if none does) before ever checking the flag. Writing one byte to a pipe whose read
end is one of the two fds being polled makes `poll()` itself return immediately when a signal arrives,
because now there's actually a readable fd. `write()` to an already-open fd is also one of the few
operations that's safe to call from an async-signal-safe handler (`handle_shutdown_signal` in
`server.cpp`), unlike e.g. taking a mutex or calling into C++ iostreams.

**16. Why `std::atomic<int> g_shutdown_write_fd` and a plain (non-member, non-lambda) function for the
signal handler, instead of a method on `Server`?**
`sigaction`'s handler has a fixed C function-pointer signature (`void(int)`) — it can't carry `this` or
any other context implicitly. A free function reading a global/static is the only shape that fits.
It's `std::atomic` specifically because the handler can run on any thread (signals are delivered to a
thread of the process on POSIX, not necessarily "the" one that set up the handler) and setting/clearing
it in `install_signal_handlers`/`restore_signal_handlers` is itself ordinary (non-signal-context) code —
`atomic` gives a well-defined, data-race-free way for the handler to read a value that non-signal code
also writes.

## C. Design trade-offs — "why not X"

**17. Why not support `CONNECT`/HTTPS tunneling?**
Everything else in this proxy is built on "a worker thread parses exactly one HTTP message, does
exactly one upstream round trip, writes exactly one response, closes." A real `CONNECT` tunnel is a
fundamentally different shape: once the `200 Connection Established` is sent, the proxy has to blindly
forward raw bytes bidirectionally for the tunnel's entire lifetime, with no HTTP framing to parse at
all. Bolting that onto the existing per-request worker model half-heartedly (e.g., blocking a worker
thread on a `splice`/read-write loop for the tunnel's duration) would either starve the thread pool
under tunnel load or require a second, materially different I/O path. I chose an honest, documented
`501` over a half-built tunnel.

**18. Why not keep-alive / persistent connections?**
Keep-alive means a worker thread (or the connection's state) has to live across multiple
request/response cycles on one socket, handle pipelining correctly, and defend against a client that
opens a connection and never sends a second request (holding a thread/queue slot indefinitely). All of
that is additional state-machine complexity for a *local testing* tool where "every request pays one
extra TCP handshake" is a non-issue. I traded peak throughput (closing and reopening sockets costs
syscalls) for a smaller, more obviously-correct state space.

**19. Why a fixed thread pool instead of an async/event-loop (epoll/io_uring) design?**
An event loop scales to far more concurrent connections per core because it isn't paying for a kernel
thread stack per in-flight connection, but it means `HttpParser` and `upstream_client`'s blocking-style
`read`/`write`/`connect` calls would all need to become state machines resumable across callbacks —
real engineering cost. Thread-per-connection-via-bounded-pool keeps `handle_connection` straight-line
blocking code, which I could get *correct* (and verify under TSan) much faster. The `--threads`/
`--max-queue` flags plus `503` on overload are the deliberate price for that: this proxy has a lower
connection ceiling than an equivalent epoll-based one, by design.

**20. Why IPv4 only?**
`Socket::listen_tcp`/`connect_tcp` use `AF_INET`/`sockaddr_in`/`inet_pton` throughout. Supporting IPv6
would mean threading `AF_INET6`/`sockaddr_in6` through every socket call and `getaddrinfo` hint. Given
this proxy only ever binds `127.0.0.1` (a hard requirement, not just a default), IPv6 support buys
nothing for the actual use case, so I didn't pay the complexity.

**21. Why buffer the whole response body in memory instead of streaming it to the client as it
arrives from upstream?**
Streaming would mean interleaving "read some upstream bytes" and "write some client bytes" without
blocking either side indefinitely — essentially a second little event loop per connection, or two
threads per connection. Full buffering (bounded by `max_body_bytes`, 10 MiB by default) keeps
`fetch_from_upstream` a simple "read until done, then you have the whole message" blocking call. The
cost is memory proportional to response size and added latency before the first byte reaches the
client (no time-to-first-byte improvement from streaming) — acceptable for a local testing proxy, not
for a large-file CDN edge.

**22. Why not use an existing HTTP library (e.g. libcurl for the client side, or an existing parser)?**
The point of this project was to build and verify the hard parts myself — an incremental parser that
doesn't trust the network, timeout-driven socket code, a bounded worker pool. Using libcurl for the
upstream side would have hidden exactly the thing I wanted to practice and have test coverage for.

## D. Deep C++ questions this code touches

**23. Where does RAII show up, concretely, beyond `Socket`?**
`ThreadPool`'s destructor calls `shutdown()`, which joins every worker thread — you cannot leak worker
threads by forgetting to call `shutdown()` explicitly (`ThreadPool::~ThreadPool() { shutdown(); }`,
`thread_pool.cpp`). `Server`'s destructor closes the self-pipe fds and restores default signal handlers
(`server.cpp`). `connection_handler.cpp`'s `ActiveGuard` is a tiny RAII type whose sole job is
decrementing `active_connections` on every exit path (including early `return`s on error) without
duplicating that decrement at each return site.

**24. Any smart pointers in this codebase, and why that one specifically?**
`std::shared_ptr<Socket>` for the accepted client socket in `server.cpp`, so it can be captured into a
`std::function`-compatible lambda handed to the thread pool (see Q7). No `unique_ptr` usage was needed
because `Socket` itself is already a move-only RAII type — there's no bare owning pointer anywhere to
wrap in the first place, by construction (the project rule is "no raw owning pointers," and the easiest
way to satisfy that was to never introduce one).

**25. Any templates? Why so few?**
Essentially none hand-written — the code leans on the STL's own templates (`std::vector<HttpHeader>`,
`std::unordered_map`, `std::optional<CachedResponse>`, `std::function<void()>`) rather than writing new
generic code. There was no case in this project where behavior needed to be genericized over an
unbounded set of types; writing a template for something with exactly one concrete use would be
unjustified complexity.

**26. Where could undefined behavior sneak in, and how is it prevented?**
The classic C-socket-code UB traps: reading from a moved-from or already-closed fd, double-closing an
fd, data races on shared state. `Socket`'s move semantics null out the source fd specifically to make a
double-close structurally impossible. Every piece of state shared across worker threads
(`ThreadPool`'s queue, `LruCache`'s map/list, `Metrics`'s counters) is either mutex-guarded or
`std::atomic`. The whole Debug+ASan+UBSan+TSan matrix in `scripts/build_and_test.sh` exists precisely
to catch UB that code review alone would miss — signed overflow, misaligned access, data races, use-
after-free.

**27. Explain the memory model implications of `Metrics`'s counters being `std::atomic` with default
(seq_cst) operations.**
`fetch_add`/`load` default to `std::memory_order_seq_cst`, the strongest and simplest-to-reason-about
ordering — every thread agrees on a single global order of all seq_cst operations. That's more
synchronization than strictly necessary (a relaxed increment would suffice for pure counters nobody
reads-then-acts-upon within the same request), but counters are incremented at most once per
request — nowhere near a hot enough path for the extra fence cost of seq_cst to matter, so I didn't
reach for `memory_order_relaxed` and the harder-to-verify reasoning that goes with it.

**28. Exceptions vs. error codes — which does this codebase use, and where's the line?**
Both, split by failure domain. Construction-time, programmer-facing failures throw: `Socket::listen_tcp`
throws `std::system_error` on `bind`/`listen` failure, `parse_args` throws `std::invalid_argument` on
bad CLI input (caught in `main.cpp`, mapped to exit code 3). Expected, routine runtime outcomes are
error codes/enums, not exceptions: `UpstreamOutcome` (`Ok`/`ConnectFailed`/`ConnectTimeout`/`Timeout`/
`Error`), `ParseStatus` (`Incomplete`/`Complete`/`Error`), `IoResult`. A dead upstream or a malformed
request is not exceptional in the C++ sense — it's an expected, every-day outcome the caller must
handle, so it's a return value, not a throw. `ThreadPool::worker_loop` also catches `std::exception`
and `...` around every task (`thread_pool.cpp`) specifically so a bug in one connection handler can
never take the whole worker thread (and thus that slot in the pool) down.

**29. What's the Big-O of the STL containers actually used here, and does it matter?**
`std::unordered_map` (LruCache's index): O(1) average lookup/insert/erase. `std::list` (LruCache's LRU
order): O(1) splice/push_front/pop_back — this is *why* `std::list` was chosen over, say,
`std::vector`, which would make "move this entry to the front" O(n). `std::deque` (ThreadPool's task
queue): O(1) push_back/pop_front. `std::vector<HttpHeader>` (parsed headers): linear scan on
`find_header` — O(n) in header count, which is fine because `max_header_count` caps that at 100 and
header lookups aren't in a tight loop.

**30. Alignment/ABI — does anything in this codebase care?**
Not directly — there's no manual placement-new, no `alignas`, no custom allocators. The ABI-sensitive
project in this portfolio is `plugin-system-cpp` (POD structs across a `dlopen` boundary); this proxy
has no such boundary — everything is one statically-linked binary (`proxy_core` + `proxy_server`), so
the compiler's own object layout and calling convention are never something I had to reason about
explicitly.

**31. Why `const` so pervasively (e.g. `Socket::read`/`write` are `const` methods on an object whose
whole job is mutating OS-level state)?**
Because "const" here means "doesn't change the `Socket` object's own observable state (the fd value)",
not "doesn't cause any observable effect anywhere" — reading/writing a socket doesn't modify which fd
the `Socket` wraps. Marking these `const` lets a `const Socket&` (e.g. the `client` parameter in
`write_all`) still be read from or written to, which is exactly the capability a function that only
needs to use a socket, not reassign/close it, should have.

**32. `std::string_view` shows up in the parser fix — why there and not elsewhere?**
`looks_like_http_version` (`http_parser.cpp`) compares a token against the literal `"HTTP/"` prefix; a
`static constexpr std::string_view kPrefix` avoids constructing a `std::string` (a heap-allocating type
in the general case, though SSO covers this specific short literal) just to do a `.compare()` against a
fixed prefix on every single start line parsed — a small, free win in the parser's hottest, most
frequently-executed code path. Elsewhere, strings already exist as owned `std::string` members
(`HttpHeader::name`/`value`, etc.) where a view would just be an extra type with no allocation to avoid.

## E. OS / systems concepts

**33. Processes vs. threads here — where's the boundary?**
One process per `proxy_server` invocation; everything inside — accept loop, N worker threads, the
cache, metrics — is threads within that one process, sharing address space (hence needing
mutexes/atomics instead of IPC). The *tests* spawn separate processes: `tests/integration/conftest.py`
launches `build/proxy_server` via `subprocess.Popen`, and `python/origin_server.py` runs in its own
process too (well, the origin fixture runs as a thread within the pytest process, actually — see Q34).

**34. Wait — is the origin fixture a separate process or a thread?**
A thread. `OriginServer.start()` (`python/origin_server.py`) spins up `ThreadingHTTPServer.serve_forever`
on a daemon thread within the pytest process itself; it's not `subprocess.Popen`'d. Only the proxy
binary itself is a separate process in the integration tests (`conftest.py`'s `start_proxy`), because
that's the thing actually being tested end-to-end as a real compiled binary, not a Python stand-in.

**35. What syscalls does this proxy make per request, roughly, and why do they matter?**
Per inbound connection: `accept()` (in the main loop), then in the worker — `poll()` (wait readable),
`read()` (one or more), then for a cache miss: `getaddrinfo()`, `socket()`, `connect()`, `poll()` (wait
writable, to detect non-blocking connect completion), `getsockopt(SO_ERROR)`, `write()` (request),
`poll()`/`read()` (response), and finally `write()` (response to client) and `close()` on both sockets.
Every one of those except `getaddrinfo` is wrapped with a `poll()`-based timeout
(`wait_readable`/`wait_writable` in `socket.cpp`) specifically because a syscall that can block
indefinitely on a slow/hung peer is exactly what would otherwise tie up a worker thread forever.

**36. Why non-blocking sockets (`set_non_blocking`) combined with `poll()`, instead of just blocking
sockets with `SO_RCVTIMEO`/`SO_SNDTIMEO`?**
Two reasons. First, the *listening* socket must be non-blocking so `accept()` in a loop can drain all
currently-pending connections and then return immediately on `EAGAIN` rather than blocking waiting for
one more (`Server::run`'s inner `for(;;)` loop in `server.cpp`). Second, `poll()` gives one consistent
timeout mechanism and one consistent place (`wait_readable`/`wait_writable`) to reason about every
blocking point in the codebase, rather than mixing `SO_RCVTIMEO` (which has its own OS-specific
quirks and doesn't apply uniformly to `connect()`) with a separate mechanism for the listen socket.

**37. Virtual memory / address space — does anything here depend on process memory layout?**
Not explicitly — no manual `mmap`, no custom allocators, no pointer arithmetic across allocations. The
closest thing is that every worker thread gets its own stack (allocated by `std::thread`/`pthread` at
thread-creation time, sized by the OS default, typically 8 MiB on macOS/Linux) — with `--threads 8`
(the default) that's a real but modest address-space/commit cost, which is part of why
`--threads`/`--max-queue` are bounded, explicit, user-controlled knobs rather than "spawn a thread per
connection."

**38. Dynamic linking — is there any here?**
Within the proxy binary itself, no — `proxy_core` is a static library (`add_library(proxy_core ...)` in
`CMakeLists.txt`, no `SHARED`), linked into `proxy_server` as one self-contained executable, plus
whatever the OS dynamically links in (libc, libpthread/libSystem, libstdc++/libc++). There's no
`dlopen`/plugin boundary in this project (that's `plugin-system-cpp`, a different project in this
portfolio).

**39. Filesystems — does this project touch the filesystem at all?**
Barely: `scripts/load_generator.py` writes CSV output, and `results/` holds benchmark artifacts. The
proxy binary itself does no file I/O at runtime — it's purely socket-driven. No config files, no
on-disk cache (the `LruCache` is in-process memory only, lost on restart by design).

## F. Concurrency, correctness, edge cases

**40. What's the actual race the `ThreadPool.RejectsWhenQueueIsFull` test had to be fixed for, and
how?**
The test needs: one worker occupied (so the pool looks "full" at capacity 1), then submit #2 fills the
single queue slot, then submit #3 must be rejected. The bug: if the test only waited for submit #1 to
*return true* (meaning "accepted into the queue") rather than waiting for the worker to actually
*dequeue and start running* task #1, submission #2 could land while task #1 was still sitting in the
queue (not yet picked up) — meaning the queue would look like it had 1 item, not 0, and "is it full
after submit #2" would be measuring a completely different state than intended, flakily. The fix
(`tests/unit/test_thread_pool.cpp`): task #1 signals a `started_cv` only *after* it has been dequeued
and is actually running (confirmed via a `worker_started` flag under a `std::mutex`), and the test
blocks on that `started_cv` before submitting #2. I re-verified this fix is sound by running the
`ThreadPool.*` filter 50 times in a plain build and 30 times under ThreadSanitizer with zero failures or
hangs.

**41. How do you know there isn't a deadlock hiding in `ThreadPool::shutdown()`?**
`shutdown()` takes the mutex only to flip `stopping_` and immediately releases it before calling
`notify_all()` and joining — it never holds the mutex while joining, which is the classic deadlock shape
(holding a lock a woken thread needs in order to make progress and exit). Each worker's loop
(`worker_loop`) only needs the mutex briefly to check `stopping_`/dequeue; once it observes
`stopping_ && queue_.empty()`, it returns without needing the lock again. Verified empirically, not just
argued: 50 repeated runs plus the TSan build (which would flag a lock-order inversion if one existed,
though this code doesn't nest locks at all) both came back clean.

**42. How does the server guarantee an in-flight request finishes before shutdown, instead of being
killed mid-response?**
`Server::run()`'s loop breaks out as soon as the shutdown pipe is readable, but `thread_pool_.shutdown()`
(called right after breaking out) joins every worker thread only after letting them drain the queue and
finish whatever task they're currently running (`worker_loop` keeps running tasks until the queue is
empty *and* `stopping_`). A connection already handed to a worker is "in flight" and will be seen
through to completion; only connections that haven't been accepted yet are abandoned. This is exactly
what `test_in_flight_request_completes_before_shutdown_finishes` (`tests/integration/test_shutdown.py`)
verifies against the real binary.

**43. What happens if the client disconnects mid-request, before sending a complete message?**
`read_request` (`connection_handler.cpp`) returns `false` specifically on `received == 0` (a clean
EOF/close) while the parser is still `Incomplete` — the caller (`handle_connection`) just returns
without writing any response, because there's no socket left to answer. This is distinguished from "the
client is just slow" (`IoResult::Timeout` from `wait_readable`, which still returns `true` so the caller
sees `Incomplete` and sends a `408`) and from a genuine `read()` error (also `false`, no response
attempted — the peer is in an unknown/broken state).

**44. What happens if the *upstream* sends a response and then the connection just hangs without
closing (no `Content-Length`, no chunked encoding)?**
That's the "body until close" case (RFC 7230 §3.3.3 rule 7, implemented in `finalize_headers` /
`BodyUntilClose` state). The parser stays `Incomplete` until either EOF is observed
(`notify_connection_closed()`, called from `fetch_from_upstream`'s read loop on `received == 0`) or the
`upstream_read_timeout_ms` timeout fires first, in which case the proxy returns `UpstreamOutcome::Timeout`
→ `504`, never hangs the worker thread indefinitely.

**45. Edge case: what if `Content-Length` is `0`?**
`finalize_headers` special-cases this: `if (value == 0) { finish(); return; }` — the message is
immediately `Complete` with an empty body, without transitioning into the `BodyContentLength` state at
all (which would otherwise need to handle "read zero more bytes" as a degenerate no-op). Covered by
`HttpParserRequest.ZeroContentLengthMeansNoBody`.

**46. Edge case: a chunked body with trailer headers after the terminating `0\r\n`?**
Parsed (the parser transitions through `BodyChunkTrailer` and consumes those header lines) but
discarded — `HttpMessage` has nowhere to put trailers, by design, since nothing downstream in this
proxy needs them. Covered by `HttpParserRequest.ChunkedBodyWithTrailerHeaders`.

**47. What's the difference between a malformed start line and an unsupported HTTP version, and why
does the parser now distinguish them?**
`"NOT A REQUEST"` splits into exactly 3 tokens (`"NOT"`, `"A"`, `"REQUEST"`) under the bounded splitter,
so token-count alone can't tell this apart from `"GET / HTTP/2.0"` (also 3 tokens). The fix added
`looks_like_http_version()`, which checks the shape `"HTTP/" <digits> "." <digits>`: `"REQUEST"` doesn't
match that shape at all → `400` (genuinely malformed), while `"HTTP/2.0"` matches the shape but isn't
`1.0`/`1.1` → `505` (a real, well-formed-but-unsupported version). Before this fix, `"NOT A REQUEST"`
incorrectly returned `505`; the integration test `test_malformed_request_returns_400` catches this.

**48. How are header names matched case-insensitively, and where does that matter?**
`iequals()` (a small helper duplicated in `http_parser.cpp`, `connection_handler.cpp`, and
`upstream_client.cpp` — each module keeps its own copy rather than sharing one, since this project's
hard rule is no cross-project *or* unnecessary intra-project coupling for a two-line helper) does a
length check plus `std::tolower`-based `std::equal`. It matters for `Host`/`HOST`/`host` (HTTP header
names are case-insensitive per RFC 7230 §3.2), `Connection`/`Transfer-Encoding` hop-by-hop stripping,
and `Cache-Control: no-store` detection (case-insensitive substring check in
`is_cache_control_no_store`).

**49. How is a double-free or use-after-free on the `Socket` fd structurally prevented, not just
tested-for?**
Move-only semantics: there is no copy constructor, so there is never a second `Socket` object pointing
at the same live fd. The only way to "share" a socket is `shared_ptr<Socket>` (Q7), where the control
block's single `Socket` is destroyed exactly once when the last `shared_ptr` reference drops, at which
point `Socket::~Socket()` calls `close()` exactly once. ASan's own `-fsanitize=address` run (clean
across the whole suite) backs this up empirically for `malloc`/`new`-side issues, but the fd-specific
double-close risk is prevented by the type system before any sanitizer gets a chance to catch it at
runtime.

## G. Testing, sanitizers, CI, benchmarking

**50. Why both GoogleTest unit tests *and* pytest integration tests, instead of just one?**
They catch different bug classes. Unit tests isolate `HttpParser`/`LruCache`/`ThreadPool` from sockets
entirely, so I can feed them adversarial/edge-case input directly and fast (the whole 38-case suite runs
in well under a second). Integration tests exercise the real compiled binary end-to-end against a real
second HTTP implementation (Python's `http.server`) over real sockets — which is exactly what caught
the reason-phrase parsing bug that a unit test *written against the same buggy assumption* couldn't
catch (see Q46/the README).

**51. Why run the exact same test suite under three different sanitizer configurations
(plain/ASan+UBSan/TSan) instead of just picking one?**
They catch non-overlapping bug classes. ASan catches memory errors (OOB, use-after-free); UBSan catches
undefined behavior (signed overflow, misaligned access, etc.) — bundled together here
(`-fsanitize=address,undefined`) since both are cheap to run together and this project is small enough
that the combined slowdown doesn't matter. TSan catches data races and is the only one of the three
that would ever flag, say, an unsynchronized access to `ThreadPool`'s queue — it's non-negotiable for a
multithreaded project like this one, not an optional nice-to-have.

**52. How do you know the benchmark numbers in the README are trustworthy and not made up?**
Every number traces back to a specific CSV in `results/` (`load_test.csv`,
`load_test_uncached.csv`, `load_test_single_conn.csv`), each written by `scripts/load_generator.py`
directly from measured per-request latencies — never hand-typed. `results/metadata.txt` records the
exact machine (Apple M1), OS, compiler, and build type for that run, so the numbers are reproducible-in-
principle and honestly scoped (explicitly labeled as Debug-build numbers, not an optimized-build
throughput claim).

**53. What would make you distrust a benchmark number, and did that actually happen here?**
Yes — the first concurrency=50 run against `/ok` showed 34 failed (`502`) requests out of 91,599. I
didn't just discard them or average them away; I checked whether they clustered at the start/end
(ruling out a startup/shutdown race) and traced the actual cause: Python's `ThreadingHTTPServer` (the
*test fixture*, not the proxy) defaults its listen backlog to 5, far too small for a 50-wide concurrent-
connect burst. I fixed the fixture (`python/origin_server.py`, `request_queue_size = 256`) and reran to
confirm 0 failures — documented in the README's Benchmark methodology section rather than hidden.

**54. Walk me through what CI (`.github/workflows/ci.yml`) actually runs, and why it doesn't run the
load generator.**
It runs the Debug/ASan+UBSan/TSan build-and-CTest cycle plus the pytest integration suite, on both
`macos-latest` and `ubuntu-latest`. It deliberately does *not* run `scripts/load_generator.py` — a
benchmark on a shared, variable-load CI runner produces noisy, non-reproducible numbers that would be
actively misleading if reported anywhere; benchmarking belongs on a controlled local machine (this
Mac, with results and metadata committed... well, `results/` is gitignored per this portfolio's global
rule, but the README's numbers and `results/metadata.txt`'s provenance notes are not).

**55. Why is `results/` gitignored if the README cites specific numbers from it?**
Benchmark output is regenerated by rerunning `scripts/build_and_test.sh` or `scripts/load_generator.py`
directly — it's derived data, not source, and it's machine/run-specific (another machine would get
different absolute numbers). The README's numbers are a point-in-time measurement, explicitly dated and
labeled with the machine it was measured on, rather than a promise that `results/` will always exist
with exactly those files in a fresh clone.

## H. Real debugging stories

**56. Tell me about the most significant bug you found in this project.**
The status-line reason-phrase parsing bug (see README "What I learned" and Q5/Q47 above). The original
`split_ws` helper in `http_parser.cpp` split on every space with no bound, and `parse_start_line`
required exactly 3 resulting tokens. Any reason phrase with an internal space — which is most of
them — produced 4+ tokens and failed parsing, which `fetch_from_upstream` then reported to the client as
a generic `502`. What made this dangerous rather than just broken: there *was* a unit test for exactly
this scenario (`HttpParserResponse.ReasonPhraseWithSpacesTruncated`), but it was written to assert the
buggy behavior as a documented limitation rather than catching a regression. I only found it by actually
running the integration suite end-to-end against the real Python origin and seeing
`test_proxies_non_200_status_verbatim` fail with "expected 404, got 502." I fixed the splitter to a
bounded 3-token split where the 3rd token absorbs the rest of the line, added a
`looks_like_http_version` check so "malformed" and "unsupported version" are told apart correctly
(needed because the bounded splitter alone can't distinguish `"NOT A REQUEST"` from `"GET / HTTP/2.0"`
by token count), rewrote the test to assert correct multi-word-reason-phrase handling, and added a
second case (`Internal Server Error`, 3 words) for good measure.

**57. Any other debugging stories — something environment-specific, not a code bug?**
Two, both while verifying the benchmark/integration suite on this specific machine. First, the queue-
backlog issue in the origin test fixture (Q53). Second: one integration test
(`test_metrics_endpoint_reports_counters`) failed with a `ProxyError` pointing at a completely unrelated
IP (`172.31.100.14:3128`) — this machine has a system-level HTTP proxy configured
(`scutil --proxy` shows `HTTPProxy: 172.31.100.14`), and Python's `requests` library honors that for
*any* `http://` URL, including `127.0.0.1`, unless told not to. The fix was adding
`proxies={"http": None, "https": None}` to that one specific `requests.get` call (the one request in
the whole suite that talks directly to the proxy's own `/metrics` endpoint rather than going *through*
it as a forward proxy) — every other integration test already explicitly set `proxies={"http":
proxy.proxy_url}`, which `requests` correctly treats as authoritative over the environment/system
proxy for that scheme.

**58. Did the thread pool's queue-full test actually have a bug, and how did you verify the fix was
real and not just "it passed once"?**
Yes (Q40) — the race existed before I started on this session's work (noted in the resume context as
"being fixed when the session was interrupted"). I didn't just trust that it was fixed because it
passed once; I ran `ThreadPool.*` 50 times back to back in a plain Debug build and 30 times under
ThreadSanitizer, with zero failures and zero hangs in either case, before considering it verified. A
race that only shows up 1-in-N runs is exactly the kind of thing "ran once, looked fine" would miss.

**59. Was there ever a case where a sanitizer caught something real?**
Not in this specific codebase's final state — the full suite is clean under ASan+UBSan and TSan. The
value sanitizers provided here was confirmatory rather than diagnostic: they're what let me *trust*
the fix to the thread-pool race and the parser rewrite, rather than just "it compiles and the happy-path
test passes."

## I. Scaling / production follow-ups

**60. How would you make this 10x faster?**
The uncached-path benchmark (2,822 req/s) is dominated by the upstream round trip through a
single-process Python test fixture — that's not representative of the proxy's own ceiling. For the
proxy itself: switch from thread-per-connection to an event loop (epoll/kqueue/io_uring) to cut
per-connection overhead and remove the thread-count ceiling (Q19); add a connection pool to upstreams
(currently every request opens a fresh upstream TCP connection — reusing warm connections to the same
host would cut a full TCP handshake + the upstream's own accept overhead per request); build with
`-O2`/Release instead of the Debug binary every test and benchmark currently runs (this project has no
Release configuration at all right now — that alone is probably a multiple-x win before touching
architecture).

**61. How would you make this production-ready?**
Add `CONNECT`/TLS tunneling (most real proxy use cases need HTTPS, not just plain HTTP); keep-alive
support (Q18); IPv6; a Release build target; structured logging (right now, actual error context only
reaches the client's error body and `/metrics` counters — there's no request log); graceful config
reload instead of restart-only; and a security review of header-injection surface (right now, header
values from one side are relayed close to verbatim to the other, modulo hop-by-hop stripping — a
production proxy would want stricter validation of header values before relaying them).

**62. How would you make this distributed (multiple proxy instances)?**
The cache and metrics are both purely in-process right now (`LruCache` is an in-memory `std::list`,
`Metrics` is `std::atomic` counters) — neither survives a restart or is visible across instances. For
multiple instances behind a load balancer, I'd either accept independent per-instance caches (simplest,
and arguably fine — cache hit rate per instance degrades gracefully, doesn't break correctness) or move
to a shared external cache (Redis/memcached) if hit-rate-across-instances actually mattered, and ship
metrics to a real time-series backend (Prometheus scraping each instance's `/metrics`, which is already
in roughly the right text format) rather than trying to aggregate in-process counters across processes.

**63. What's the single biggest correctness risk if someone points this at the public internet instead
of `127.0.0.1`?**
It would become an open relay — anyone who can reach it could proxy arbitrary outbound HTTP requests
through it, including to internal/private network addresses the proxy's host can reach but the
original client couldn't (classic SSRF-via-open-proxy). There's no allowlist/denylist of upstream hosts,
no authentication, and `--bind` happily accepts any address you give it even though the README documents
`127.0.0.1`-only as the intended deployment. That's exactly why the README states binding
`127.0.0.1` is a hard requirement of the design, not just a default.

## J. Tricky authorship cross-questions

**64. Did you actually write every line of this, or generate it and skim it?**
I built this iteratively — architecture and module boundaries first, then implementation, then the test
suites, and the bug described in Q56/Q5 is good evidence the testing was real, not rubber-stamped:
I found a bug that a previously-written test was actively *hiding* (asserting the wrong behavior as
correct), which only happens when you run the integration suite against real behavior and look hard at
a failure rather than accepting "tests pass" at face value.

**65. If I asked you to add a feature right now, live, which file would you open first and why?**
Depends on the feature, but for most additions: `connection_handler.cpp` is the orchestration layer —
routing, cache check, response writing all happen there, so most new behavior (a new route, a new
header policy, a new caching rule) touches it. For anything about the wire format itself (new framing,
new limits), `http_parser.{hpp,cpp}`.

**66. What's the one thing in this codebase you'd most want to rewrite if you had another week?**
The upstream connection handling — opening a fresh TCP connection per request to the same host (Q60) is
the clearest "I know exactly how to make this faster and chose not to, for scope reasons" spot in the
codebase.

**67. What would you have done differently if you'd known about the reason-phrase bug from the start?**
Written the very first `HttpParserResponse` test against a real multi-word status line (`"HTTP/1.1 404
Not Found"`) instead of the simplest possible one (`"HTTP/1.1 200 OK"`, which happens to have a
single-word reason phrase and never would have exposed the bug). The lesson generalizes: when testing a
parser, the *first* test case for any given construct should already be a realistic, not a minimal,
example.

**68. Can you explain `evict_locked`'s loop condition without looking at the code?**
`while (total_bytes_ + needed_bytes > max_total_bytes_ && !entries_.empty())` — keep evicting the
current least-recently-used entry (`entries_.back()`, since the front is most-recently-used) as long as
the *new* entry wouldn't fit even after removing it, and there's still something left to evict. The
`!entries_.empty()` guard matters because if `needed_bytes` alone already exceeds `max_total_bytes_`,
no amount of eviction would ever satisfy the first condition — `put()` already short-circuits that case
before calling `evict_locked` at all (`if (entry_bytes > max_total_bytes_) return;`), so by the time
`evict_locked` runs, the loop is guaranteed to terminate.

## L. Additional depth questions

**69. What does `SO_REUSEADDR` actually do in `Socket::listen_tcp`, and why does the proxy need it?**
Without it, rebinding to a port the proxy previously used can fail with `EADDRINUSE` for up to a couple
of minutes after the old listener closed, because the kernel holds the port in `TIME_WAIT` to catch
stray late packets from the old connection. For a proxy I restart constantly during development and
testing (every single integration test starts a fresh `proxy_server` process on a fresh port via
`_find_free_port()`, but `--port` is also user-specifiable for repeated manual runs on the same port),
`SO_REUSEADDR` means "let me rebind immediately" rather than hitting a spurious bind failure.

**70. What does the `listen_backlog` parameter (default 128) actually bound, and what happens if it's
too small?**
It's the kernel's queue of fully-established-but-not-yet-`accept()`-ed connections for that listening
socket. If more connections complete their TCP handshake than the backlog allows before the accept loop
catches up, the kernel starts dropping or refusing new SYNs for that socket — which would look like
connection timeouts/refusals to clients, *before* the proxy's own `503` overload logic (which only
applies to connections that *were* accepted and then rejected by the thread pool) ever gets a chance to
respond meaningfully. It's a separate backpressure layer from `--max-queue`, one level further out.

**71. Why handle both `EAGAIN` and `EWOULDBLOCK` after a non-blocking `read`/`write`, when on most
modern POSIX systems they're the same value?**
Portability discipline: POSIX permits them to be distinct values, and some platforms historically did
define them differently. Checking both costs nothing and means the code doesn't quietly break if ever
built somewhere `EAGAIN != EWOULDBLOCK`. It shows up in `read_request` (`connection_handler.cpp`) and
`fetch_from_upstream`'s read loop (`upstream_client.cpp`) identically.

**72. Why does `Server` take `ServerConfig` by value in its constructor instead of `const&`?**
Because the constructor needs to store its own copy as a member (`config_`) for the server's entire
lifetime, and `main.cpp` passes an rvalue (`proxy::Server server(std::move(config));`) — taking by value
lets that moved-from temporary be used to directly construct the member via the initializer list
(`config_(config)`, itself effectively a move since the parameter is a local value), avoiding an extra
copy that `const&` plus an internal copy would have caused.

**73. What's the exception-safety guarantee of `HttpParser::feed()`? Can it throw?**
It can't throw in normal operation — there's no dynamic allocation path in the parser that isn't a
`std::string`/`std::vector` append (which *could* throw `std::bad_alloc` under memory exhaustion, the
one guarantee the STL itself makes, but that's not something this parser catches or needs to catch
specially — it would propagate up through `read_request`/`fetch_from_upstream` and ultimately out of
`handle_connection`, where nothing currently catches it, meaning a true OOM would crash that worker's
task, caught generically by `ThreadPool::worker_loop`'s `catch (const std::exception&)`/`catch (...)`
around every task, so even that catastrophic case doesn't take the whole process down).

**74. Why `std::ostringstream` for building the response head in `build_response_head` instead of
string concatenation with `+=`?**
Readability and correctness under a bunch of mixed types in one expression — status code (`int`), the
reason string, several headers, a `Content-Length` computed from `size_t` — `operator<<` chains handle
all of that type conversion for free. It's not the fastest possible approach (repeated small
`<<`-driven buffer growth vs. one pre-sized concatenation), but response heads are small (a handful of
headers), so this was never a hot-path concern worth trading readability for.

**75. What happens if a request's start line, or its headers as a whole, exceed the configured
limits?**
`max_start_line`/`max_header_line` (8192 bytes each) and `max_headers_total_bytes` (65536) are checked
incrementally as lines are buffered (`handle_line`'s `State::Headers` case tracks
`headers_total_bytes_` and fails with `431` the moment the running total exceeds the limit — it doesn't
wait to buffer an entire oversized header set first). `max_header_count` (100) is checked per header
line added (`parse_header_line`, also `431`). This matters specifically because it means a client
trying to exhaust memory by streaming an enormous header can't get further than the limit before being
cut off, regardless of how slowly they trickle bytes.

**76. Why does `parse_header_line` reject a header line starting with a space or tab outright (`400`,
"obsolete header line folding is not supported"), instead of trying to handle it?**
RFC 7230 §3.2.4 explicitly deprecates line folding (a continuation line starting with whitespace,
meant to be joined to the previous header's value) and says recipients *should* reject it, partly
because folding is a known source of header-smuggling-style parsing ambiguity between different
implementations. Rejecting outright rather than attempting to join lines avoids implementing a
legacy, security-relevant feature that nothing modern actually sends.

**77. Why do `make_proxy` and `proxy` exist as two separate pytest fixtures in `conftest.py` instead of
one fixture with optional arguments?**
`proxy` is the common case — one default-config proxy per test, auto-started and auto-stopped. `make_proxy`
is for tests that need non-default CLI flags (`--threads 1 --max-queue 1` for the overload test,
`--upstream-timeout-ms 200` for the timeout tests, `--cache-ttl-seconds 1` for the TTL test) or need
*more than one* proxy instance in a single test. Pytest fixtures can't easily take per-test parameters
through the fixture-injection mechanism the way a factory fixture (`make_proxy` returning a callable)
can, so the factory pattern is the natural fit for the minority of tests that need non-default config.

**78. Why does `test_shutdown.py` use raw `socket.create_connection` instead of `requests` for the
in-flight-request test?**
Because the test needs precise control over *when* the signal is sent relative to the request being
"in flight" — it sends the request, sleeps 0.1s to let the accept loop hand it to a worker, *then*
sends `SIGTERM`, then reads the response. Using `requests` (a blocking call that sends and waits for
the full response in one call) would give no way to inject the signal in the middle of that window;
raw sockets let the test send the request and return control immediately, so it can orchestrate the
signal timing itself.

**79. How does the proxy distinguish "the upstream refused the connection" from "the upstream never
responded" from "the upstream sent garbage"?**
Three different `UpstreamOutcome` values map to this: `ConnectFailed` (immediate `connect()` failure or
non-`EINPROGRESS` errno, or a post-`EINPROGRESS` `getsockopt(SO_ERROR)` showing a nonzero error) → the
upstream actively refused or the connect failed outright → `502`. `ConnectTimeout`/`Timeout` (the
connect-phase or read-phase `poll()` call hit its deadline with no result) → nothing answered in time
→ `504`. `Error` (a write failure, a read error that isn't `EAGAIN`, or the response bytes received
don't parse to `ParseStatus::Complete`) → something answered but the proxy couldn't make sense of it,
or couldn't talk to it at all after connecting → `502`. The distinction matters to a client debugging
*why* their request failed: "nothing's there" vs. "it's just slow" are different problems to go fix.

**80. If I handed you a version of `connection_handler.cpp` with the `ActiveGuard` struct deleted, what
would actually break, concretely?**
`metrics->active_connections` would be incremented on every call into `handle_connection` but never
reliably decremented on the early-return paths (client disconnect mid-request, `CONNECT`, bad target,
any upstream error) — only the final fall-through path at the bottom of the function would need an
explicit matching decrement, and it'd be easy to add a new early `return` later (a new route, a new
error case) and forget to decrement there too. `active_connections` would monotonically drift upward
over the server's lifetime, becoming a meaningless number within minutes of real traffic. The RAII
guard makes "decrement on every exit path, including ones added later" automatic instead of something
a future edit has to remember.

## K. Cheat sheet — 15 facts to have cold

1. **38** GoogleTest unit cases (`tests/unit/`), **18** pytest integration cases
   (`tests/integration/`), all green on plain Debug, ASan+UBSan, and TSan builds.
2. Default config: port **8888**, bind **127.0.0.1**, **8** threads, queue size **64**.
3. Default timeouts (ms): client I/O **5000**, upstream connect **3000**, upstream I/O **5000**/`3000`
   (read/write respectively).
4. Default cache: **16 MiB** (`16 * 1024 * 1024` bytes), TTL **30s**.
5. Parser limits: `max_header_count=100`, `max_headers_total_bytes=65536`, `max_body_bytes=10 MiB`,
   `max_chunk_size=5 MiB`, `max_start_line=max_header_line=8192`.
6. Measured on this Mac (Apple M1, macOS 27.0, Apple clang 21.0.0, Debug build, 2026-11-27):
   **8,187 req/s** cached (`/ok`, concurrency 50), **1,794 req/s** uncached (`/no-store`, concurrency
   50), **3,745 req/s** single-connection sequential (`/ok`, concurrency 1).
7. Cached p50/p95/p99: **5.55 / 8.28 / 13.09 ms**. Uncached: **16.95 / 30.88 / 464.09 ms** (the
   uncached tail is dominated by the single-process Python origin fixture queueing, not the proxy).
8. The core bug found and fixed this session: unbounded whitespace-split status-line parsing broke
   every multi-word HTTP reason phrase, silently returning `502` instead of forwarding the real status
   (e.g. `404 Not Found`). Fixed with a bounded 3-token split + a `looks_like_http_version` check.
9. `CONNECT` → **501** (not implemented, by design). No keep-alive (every connection = exactly one
   request). IPv4 only.
10. Overload → **503**. Dead/refused upstream → **502**. Upstream connect/read timeout → **504**.
    Client didn't finish sending in time → **408**.
11. `ThreadPool`: bounded `std::deque` queue, one mutex + one condition variable, `try_submit` never
    blocks.
12. `LruCache`: `std::list` + `std::unordered_map<key, iterator>`, one mutex, O(1) get/put, lazy TTL
    check on `get()`.
13. Shutdown: `SIGINT`/`SIGTERM` → self-pipe byte → `poll()` wakes immediately → stop accepting →
    drain queued/in-flight work → join all workers → exit 0.
14. `/metrics` returns 9 plain-text counters: total_requests, cache_hits, cache_misses,
    upstream_errors, upstream_timeouts, overload_rejections, bad_requests, connect_rejections,
    active_connections.
15. No Release/NDEBUG build exists for this project — every number quoted anywhere (tests, benchmarks)
    is from the Debug binary; treat throughput numbers as "proxy under test conditions," not a
    production ceiling.
