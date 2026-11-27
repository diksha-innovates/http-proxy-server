#pragma once

#include "proxy/config.hpp"
#include "proxy/lru_cache.hpp"
#include "proxy/metrics.hpp"
#include "proxy/socket.hpp"
#include "proxy/thread_pool.hpp"

namespace proxy {

// Owns the listening socket, worker pool, cache, and metrics for one
// proxy process. Only one Server should exist per process: SIGINT/
// SIGTERM handling uses a process-wide self-pipe (see server.cpp) so
// the accept loop's poll() wakes immediately on a signal instead of
// relying on EINTR, which a second Server instance would stomp on.
class Server {
 public:
  explicit Server(ServerConfig config);
  ~Server();

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  // Blocks, accepting and dispatching connections, until SIGINT or
  // SIGTERM is received. On return, already-accepted work has been
  // drained and all worker threads joined.
  void run();

  const Metrics& metrics() const { return metrics_; }

 private:
  void install_signal_handlers();
  void restore_signal_handlers();

  ServerConfig config_;
  Socket listen_socket_;
  ThreadPool thread_pool_;
  LruCache cache_;
  Metrics metrics_;
  int shutdown_pipe_read_ = -1;
  int shutdown_pipe_write_ = -1;
};

}  // namespace proxy
