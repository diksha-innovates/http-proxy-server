#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <sys/types.h>

namespace proxy {

enum class IoResult { Ok, Timeout, Closed, Error };

// RAII wrapper around a POSIX socket file descriptor. Move-only: a
// Socket owns exactly one fd and closes it in the destructor, so a
// connection handler can never leak an fd on an early return or
// exception.
class Socket {
 public:
  Socket() noexcept = default;
  explicit Socket(int fd) noexcept : fd_(fd) {}
  ~Socket();

  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  Socket(Socket&& other) noexcept;
  Socket& operator=(Socket&& other) noexcept;

  // Creates a listening TCP socket bound to bind_address:port with
  // SO_REUSEADDR set. Throws std::system_error on failure.
  static Socket listen_tcp(const std::string& bind_address, uint16_t port, int backlog);

  // Resolves host, connects within connect_timeout_ms. Returns an
  // invalid (fd() < 0) Socket on DNS failure, connection refusal, or
  // timeout -- callers distinguish via `timed_out`.
  static Socket connect_tcp(const std::string& host, uint16_t port, int connect_timeout_ms,
                             bool* timed_out);

  // Accepts one pending connection. Returns an invalid Socket if none
  // is pending (EAGAIN) when the listening socket is non-blocking.
  Socket accept(std::string* peer_address = nullptr) const;

  ssize_t read(void* buffer, std::size_t len) const;
  ssize_t write(const void* buffer, std::size_t len) const;

  // Blocks (via poll()) until the socket is readable/writable or the
  // timeout elapses. timeout_ms < 0 waits indefinitely.
  IoResult wait_readable(int timeout_ms) const;
  IoResult wait_writable(int timeout_ms) const;

  void set_non_blocking(bool enabled) const;
  void close() noexcept;

  int fd() const noexcept { return fd_; }
  bool valid() const noexcept { return fd_ >= 0; }

 private:
  int fd_ = -1;
};

// Writes exactly len bytes, waiting up to timeout_ms between partial
// writes. Returns false on timeout or any I/O error.
bool write_all(const Socket& sock, const char* data, std::size_t len, int timeout_ms);

}  // namespace proxy
