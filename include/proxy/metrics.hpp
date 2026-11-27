#pragma once

#include <atomic>
#include <string>

namespace proxy {

// Plain-text counters exposed at GET /metrics on the proxy itself.
// All fields are std::atomic because they're incremented concurrently
// from every worker thread; the render() snapshot is not atomic as a
// whole (a request can observe counters from slightly different
// instants), which is an accepted, documented trade-off for a
// metrics endpoint -- exactness here is not worth a global lock on
// the hot path.
struct Metrics {
  std::atomic<std::uint64_t> total_requests{0};
  std::atomic<std::uint64_t> cache_hits{0};
  std::atomic<std::uint64_t> cache_misses{0};
  std::atomic<std::uint64_t> upstream_errors{0};
  std::atomic<std::uint64_t> upstream_timeouts{0};
  std::atomic<std::uint64_t> overload_rejections{0};
  std::atomic<std::uint64_t> bad_requests{0};
  std::atomic<std::uint64_t> connect_rejections{0};
  std::atomic<std::uint64_t> active_connections{0};

  std::string render() const;
};

}  // namespace proxy
