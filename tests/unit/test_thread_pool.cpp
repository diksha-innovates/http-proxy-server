#include "proxy/thread_pool.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>

using proxy::ThreadPool;

TEST(ThreadPool, RunsSubmittedTask) {
  ThreadPool pool(2, 8);
  std::promise<void> done;
  auto future = done.get_future();
  ASSERT_TRUE(pool.try_submit([&done] { done.set_value(); }));
  ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
}

TEST(ThreadPool, RunsManyTasksAcrossWorkers) {
  ThreadPool pool(4, 256);
  constexpr int kTasks = 200;
  std::atomic<int> completed{0};
  for (int i = 0; i < kTasks; ++i) {
    ASSERT_TRUE(pool.try_submit([&completed] { completed.fetch_add(1); }));
  }
  pool.shutdown();
  EXPECT_EQ(completed.load(), kTasks);
}

TEST(ThreadPool, RejectsWhenQueueIsFull) {
  std::mutex mutex;
  std::condition_variable started_cv;
  std::condition_variable release_cv;
  bool worker_started = false;
  bool allowed_to_finish = false;

  ThreadPool pool(1, 1);
  // Occupy the single worker so the queue backs up behind it. The task
  // signals worker_started only after it has actually been dequeued and
  // started running, so the test can wait for that instead of racing the
  // worker thread's wakeup -- otherwise submit #2 below could land before
  // the worker dequeues #1, see the queue already "full", and fail
  // ASSERT_TRUE, which would return early and leave the worker (and thus
  // the pool's destructor) blocked on release_cv forever.
  ASSERT_TRUE(pool.try_submit([&] {
    {
      std::lock_guard<std::mutex> lock(mutex);
      worker_started = true;
    }
    started_cv.notify_all();
    std::unique_lock<std::mutex> lock(mutex);
    release_cv.wait(lock, [&] { return allowed_to_finish; });
  }));

  {
    std::unique_lock<std::mutex> lock(mutex);
    started_cv.wait(lock, [&] { return worker_started; });
  }

  ASSERT_TRUE(pool.try_submit([] {}));  // fills the one queue slot
  EXPECT_FALSE(pool.try_submit([] {}));  // queue is now full

  {
    std::lock_guard<std::mutex> lock(mutex);
    allowed_to_finish = true;
  }
  release_cv.notify_all();
  pool.shutdown();
}

TEST(ThreadPool, RejectsSubmissionsAfterShutdown) {
  ThreadPool pool(2, 8);
  pool.shutdown();
  EXPECT_FALSE(pool.try_submit([] {}));
}

TEST(ThreadPool, DestructorDrainsQueuedTasks) {
  std::atomic<int> completed{0};
  {
    ThreadPool pool(2, 32);
    for (int i = 0; i < 20; ++i) {
      ASSERT_TRUE(pool.try_submit([&completed] { completed.fetch_add(1); }));
    }
  }  // destructor calls shutdown(), which joins after draining.
  EXPECT_EQ(completed.load(), 20);
}
