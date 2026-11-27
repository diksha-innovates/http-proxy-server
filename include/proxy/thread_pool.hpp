#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace proxy {

// Fixed-size worker pool with a bounded task queue. try_submit() never
// blocks: when the queue is already at capacity it returns false
// immediately so the caller (the accept loop) can answer the client
// with 503 Service Unavailable instead of piling up unbounded work.
//
// On shutdown(), the pool stops accepting submissions but lets
// already-queued and in-flight tasks finish before joining -- a
// connection that was already accepted still gets a response.
class ThreadPool {
 public:
  ThreadPool(std::size_t thread_count, std::size_t max_queue_size);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  bool try_submit(std::function<void()> task);

  void shutdown();

  std::size_t queued_count() const;

 private:
  void worker_loop();

  std::size_t max_queue_size_;
  mutable std::mutex mutex_;
  std::condition_variable not_empty_;
  std::deque<std::function<void()>> queue_;
  bool stopping_ = false;
  std::vector<std::thread> workers_;
};

}  // namespace proxy
