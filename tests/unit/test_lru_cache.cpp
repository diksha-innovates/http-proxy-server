#include "proxy/lru_cache.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

using proxy::CachedResponse;
using proxy::LruCache;

namespace {

CachedResponse make_entry(const std::string& body) {
  CachedResponse entry;
  entry.status_code = 200;
  entry.reason_phrase = "OK";
  entry.body = body;
  entry.stored_at = std::chrono::steady_clock::now();
  return entry;
}

}  // namespace

TEST(LruCache, MissOnEmptyCache) {
  LruCache cache(1024, std::chrono::seconds(60));
  EXPECT_FALSE(cache.get("missing").has_value());
}

TEST(LruCache, PutThenGetHits) {
  LruCache cache(1024, std::chrono::seconds(60));
  cache.put("key", make_entry("value"));
  auto result = cache.get("key");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->body, "value");
}

TEST(LruCache, ExpiredEntryIsEvictedOnGet) {
  LruCache cache(1024, std::chrono::seconds(0));
  cache.put("key", make_entry("value"));
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  EXPECT_FALSE(cache.get("key").has_value());
  EXPECT_EQ(cache.size(), 0u);
}

TEST(LruCache, OverwritingKeyReplacesValue) {
  LruCache cache(1024, std::chrono::seconds(60));
  cache.put("key", make_entry("first"));
  cache.put("key", make_entry("second"));
  EXPECT_EQ(cache.size(), 1u);
  auto result = cache.get("key");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->body, "second");
}

TEST(LruCache, EvictsLeastRecentlyUsedWhenOverCapacity) {
  // Each entry's approximate_bytes() is just body.size() here (no
  // headers/reason overhead beyond "OK"), so three 10-byte bodies
  // plus "OK" (2 bytes each) = 12 bytes each; cap at 30 fits two.
  LruCache cache(24, std::chrono::seconds(60));
  cache.put("a", make_entry("0123456789"));
  cache.put("b", make_entry("0123456789"));
  // Touch "a" so "b" becomes the least-recently-used entry.
  EXPECT_TRUE(cache.get("a").has_value());
  cache.put("c", make_entry("0123456789"));
  EXPECT_TRUE(cache.get("a").has_value());
  EXPECT_FALSE(cache.get("b").has_value());
  EXPECT_TRUE(cache.get("c").has_value());
}

TEST(LruCache, EntryLargerThanCapacityIsNotStored) {
  LruCache cache(4, std::chrono::seconds(60));
  cache.put("key", make_entry("this body is way bigger than capacity"));
  EXPECT_FALSE(cache.get("key").has_value());
  EXPECT_EQ(cache.size(), 0u);
}

TEST(LruCache, TotalBytesTracksStoredEntries) {
  LruCache cache(1024, std::chrono::seconds(60));
  EXPECT_EQ(cache.total_bytes(), 0u);
  cache.put("key", make_entry("12345"));
  EXPECT_GT(cache.total_bytes(), 0u);
}
