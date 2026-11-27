#include "proxy/lru_cache.hpp"

namespace proxy {

std::size_t CachedResponse::approximate_bytes() const {
  std::size_t total = body.size() + reason_phrase.size();
  for (const auto& h : headers) {
    total += h.name.size() + h.value.size();
  }
  return total;
}

LruCache::LruCache(std::size_t max_total_bytes, std::chrono::seconds ttl)
    : max_total_bytes_(max_total_bytes), ttl_(ttl) {}

std::optional<CachedResponse> LruCache::get(const std::string& key) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = index_.find(key);
  if (it == index_.end()) return std::nullopt;

  auto list_it = it->second;
  auto age = std::chrono::steady_clock::now() - list_it->value.stored_at;
  if (age > ttl_) {
    total_bytes_ -= list_it->value.approximate_bytes();
    entries_.erase(list_it);
    index_.erase(it);
    return std::nullopt;
  }

  CachedResponse value_copy = list_it->value;
  entries_.splice(entries_.begin(), entries_, list_it);
  index_[key] = entries_.begin();
  return value_copy;
}

void LruCache::evict_locked(std::size_t needed_bytes) {
  while (total_bytes_ + needed_bytes > max_total_bytes_ && !entries_.empty()) {
    auto& lru = entries_.back();
    total_bytes_ -= lru.value.approximate_bytes();
    index_.erase(lru.key);
    entries_.pop_back();
  }
}

void LruCache::put(const std::string& key, CachedResponse value) {
  std::size_t entry_bytes = value.approximate_bytes();
  if (entry_bytes > max_total_bytes_) {
    return;  // can never fit; not cacheable at this cache's size budget
  }

  std::lock_guard<std::mutex> lock(mutex_);
  auto existing = index_.find(key);
  if (existing != index_.end()) {
    total_bytes_ -= existing->second->value.approximate_bytes();
    entries_.erase(existing->second);
    index_.erase(existing);
  }

  evict_locked(entry_bytes);

  entries_.push_front(Entry{key, std::move(value)});
  index_[key] = entries_.begin();
  total_bytes_ += entry_bytes;
}

std::size_t LruCache::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.size();
}

std::size_t LruCache::total_bytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return total_bytes_;
}

}  // namespace proxy
