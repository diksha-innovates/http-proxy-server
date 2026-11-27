#include "proxy/server.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <memory>
#include <sstream>
#include <system_error>

#include "proxy/connection_handler.hpp"

namespace proxy {

namespace {

// A plain function (not a lambda/method) so it is a valid sigaction
// handler, and async-signal-safe: write() to an already-open fd is
// the one thing it is safe to do here.
std::atomic<int> g_shutdown_write_fd{-1};

void handle_shutdown_signal(int /*signum*/) {
  int fd = g_shutdown_write_fd.load();
  if (fd >= 0) {
    char byte = 1;
    ssize_t ignored = ::write(fd, &byte, 1);
    (void)ignored;
  }
}

void send_overload_response(const Socket& client, const ServerConfig& config) {
  static const char kBody[] = "proxy worker queue is full; try again shortly\n";
  std::ostringstream head;
  head << "HTTP/1.1 503 Service Unavailable\r\n"
       << "Content-Type: text/plain\r\n"
       << "Content-Length: " << (sizeof(kBody) - 1) << "\r\n"
       << "Connection: close\r\n\r\n";
  std::string head_str = head.str();
  if (write_all(client, head_str.data(), head_str.size(), config.client_write_timeout_ms)) {
    write_all(client, kBody, sizeof(kBody) - 1, config.client_write_timeout_ms);
  }
}

}  // namespace

Server::Server(ServerConfig config)
    : config_(config),
      listen_socket_(Socket::listen_tcp(config.bind_address, config.port, config.listen_backlog)),
      thread_pool_(config.thread_count, config.max_queue_size),
      cache_(config.cache_max_bytes, std::chrono::seconds(config.cache_ttl_seconds)) {
  ::signal(SIGPIPE, SIG_IGN);

  int pipe_fds[2] = {-1, -1};
  if (::pipe(pipe_fds) < 0) {
    throw std::system_error(errno, std::generic_category(), "pipe() failed");
  }
  shutdown_pipe_read_ = pipe_fds[0];
  shutdown_pipe_write_ = pipe_fds[1];
  ::fcntl(shutdown_pipe_read_, F_SETFL, O_NONBLOCK);
  ::fcntl(shutdown_pipe_write_, F_SETFL, O_NONBLOCK);

  install_signal_handlers();
}

Server::~Server() {
  restore_signal_handlers();
  if (shutdown_pipe_read_ >= 0) ::close(shutdown_pipe_read_);
  if (shutdown_pipe_write_ >= 0) ::close(shutdown_pipe_write_);
}

void Server::install_signal_handlers() {
  g_shutdown_write_fd.store(shutdown_pipe_write_);
  struct sigaction action{};
  action.sa_handler = handle_shutdown_signal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;
  ::sigaction(SIGINT, &action, nullptr);
  ::sigaction(SIGTERM, &action, nullptr);
}

void Server::restore_signal_handlers() {
  g_shutdown_write_fd.store(-1);
  struct sigaction action{};
  action.sa_handler = SIG_DFL;
  sigemptyset(&action.sa_mask);
  ::sigaction(SIGINT, &action, nullptr);
  ::sigaction(SIGTERM, &action, nullptr);
}

void Server::run() {
  pollfd fds[2];
  fds[0].fd = listen_socket_.fd();
  fds[0].events = POLLIN;
  fds[1].fd = shutdown_pipe_read_;
  fds[1].events = POLLIN;

  for (;;) {
    fds[0].revents = 0;
    fds[1].revents = 0;
    int rc = ::poll(fds, 2, -1);
    if (rc < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (fds[1].revents & POLLIN) {
      break;  // shutdown requested
    }
    if (fds[0].revents & POLLIN) {
      for (;;) {
        Socket client = listen_socket_.accept(nullptr);
        if (!client.valid()) break;  // EAGAIN: no more pending connections right now

        auto shared_client = std::make_shared<Socket>(std::move(client));
        bool submitted = thread_pool_.try_submit([this, shared_client]() mutable {
          handle_connection(std::move(*shared_client), config_, &cache_, &metrics_);
        });
        if (!submitted) {
          metrics_.overload_rejections.fetch_add(1);
          send_overload_response(*shared_client, config_);
        }
      }
    }
  }

  thread_pool_.shutdown();
}

}  // namespace proxy
