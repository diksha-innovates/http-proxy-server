#pragma once

#include <chrono>
#include <cstddef>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "proxy/http_parser.hpp"

namespace proxy {

// A cached upstream response: status, headers, and body as they'll be
// replayed verbatim to future clients, plus when it was stored so
// TTL expiry can be checked on lookup.
struct CachedResponse {
  int status_code = 0;
  std::string reason_phrase;
  std::vector<HttpHeader> headers;
  std::string body;
  std::chrono::steady_clock::time_point stored_at;

  std::size_t approximate_bytes() const;
};

// Thread-safe, size-bounded, TTL-aware LRU cache keyed by the proxy's
// cache key (absolute URL string). One mutex guards everything: cache
// traffic is a small fraction of total proxy work (only GET
// cache-lookups/stores take this lock), so a single lock keeps the
// eviction and LRU-reorder logic simple and provably correct rather
// than chasing fine-grained locking for a resource that isn't the
// bottleneck.
class LruCache {
 public:
  LruCache(std::size_t max_total_bytes, std::chrono::seconds ttl);

  // Returns a copy of the cached entry if present and not expired.
  // Promotes the entry to most-recently-used on a hit.
  std::optional<CachedResponse> get(const std::string& key);

  // Stores (or replaces) an entry. Entries larger than max_total_bytes
  // on their own are silently not cached (there's no way to fit them).
  // Evicts least-recently-used entries until the new entry fits.
  void put(const std::string& key, CachedResponse value);

  std::size_t size() const;
  std::size_t total_bytes() const;

 private:
  struct Entry {
    std::string key;
    CachedResponse value;
  };

  void evict_locked(std::size_t needed_bytes);

  mutable std::mutex mutex_;
  std::size_t max_total_bytes_;
  std::chrono::seconds ttl_;
  std::size_t total_bytes_ = 0;
  std::list<Entry> entries_;  // front = most recently used
  std::unordered_map<std::string, std::list<Entry>::iterator> index_;
};

}  // namespace proxy
