#include "proxy/socket.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <system_error>

namespace proxy {

Socket::~Socket() { close(); }

Socket::Socket(Socket&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }

Socket& Socket::operator=(Socket&& other) noexcept {
  if (this != &other) {
    close();
    fd_ = other.fd_;
    other.fd_ = -1;
  }
  return *this;
}

void Socket::close() noexcept {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Socket Socket::listen_tcp(const std::string& bind_address, uint16_t port, int backlog) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    throw std::system_error(errno, std::generic_category(), "socket() failed");
  }
  Socket sock(fd);

  int reuse = 1;
  if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
    throw std::system_error(errno, std::generic_category(), "setsockopt(SO_REUSEADDR) failed");
  }

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, bind_address.c_str(), &addr.sin_addr) != 1) {
    throw std::invalid_argument("invalid bind address: " + bind_address);
  }

  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    throw std::system_error(errno, std::generic_category(), "bind() failed");
  }
  if (::listen(fd, backlog) < 0) {
    throw std::system_error(errno, std::generic_category(), "listen() failed");
  }
  sock.set_non_blocking(true);
  return sock;
}

Socket Socket::connect_tcp(const std::string& host, uint16_t port, int connect_timeout_ms,
                            bool* timed_out) {
  *timed_out = false;

  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* resolved = nullptr;
  std::string port_str = std::to_string(port);
  if (::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &resolved) != 0 || resolved == nullptr) {
    return Socket();
  }

  int fd = ::socket(resolved->ai_family, resolved->ai_socktype, resolved->ai_protocol);
  if (fd < 0) {
    ::freeaddrinfo(resolved);
    return Socket();
  }
  Socket sock(fd);
  sock.set_non_blocking(true);

  int rc = ::connect(fd, resolved->ai_addr, resolved->ai_addrlen);
  ::freeaddrinfo(resolved);

  if (rc == 0) {
    return sock;
  }
  if (errno != EINPROGRESS) {
    return Socket();
  }

  IoResult wait_result = sock.wait_writable(connect_timeout_ms);
  if (wait_result == IoResult::Timeout) {
    *timed_out = true;
    return Socket();
  }
  if (wait_result != IoResult::Ok) {
    return Socket();
  }

  int so_error = 0;
  socklen_t len = sizeof(so_error);
  if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) < 0 || so_error != 0) {
    return Socket();
  }
  return sock;
}

Socket Socket::accept(std::string* peer_address) const {
  sockaddr_in addr{};
  socklen_t addr_len = sizeof(addr);
  int client_fd = ::accept(fd_, reinterpret_cast<sockaddr*>(&addr), &addr_len);
  if (client_fd < 0) {
    return Socket();
  }
  if (peer_address != nullptr) {
    char buf[INET_ADDRSTRLEN] = {0};
    ::inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf));
    *peer_address = buf;
  }
  Socket client(client_fd);
  client.set_non_blocking(true);
  return client;
}

ssize_t Socket::read(void* buffer, std::size_t len) const { return ::read(fd_, buffer, len); }

ssize_t Socket::write(const void* buffer, std::size_t len) const {
  return ::write(fd_, buffer, len);
}

IoResult Socket::wait_readable(int timeout_ms) const {
  pollfd pfd{fd_, POLLIN, 0};
  int rc = ::poll(&pfd, 1, timeout_ms);
  if (rc == 0) return IoResult::Timeout;
  if (rc < 0) return IoResult::Error;
  if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
    // POLLHUP on a readable wait usually means "readable until EOF";
    // let the caller's read() distinguish EOF from a real error.
    if (pfd.revents & POLLHUP) return IoResult::Ok;
    return IoResult::Error;
  }
  return IoResult::Ok;
}

IoResult Socket::wait_writable(int timeout_ms) const {
  pollfd pfd{fd_, POLLOUT, 0};
  int rc = ::poll(&pfd, 1, timeout_ms);
  if (rc == 0) return IoResult::Timeout;
  if (rc < 0) return IoResult::Error;
  if (pfd.revents & (POLLERR | POLLNVAL)) return IoResult::Error;
  return IoResult::Ok;
}

void Socket::set_non_blocking(bool enabled) const {
  int flags = ::fcntl(fd_, F_GETFL, 0);
  if (flags < 0) {
    throw std::system_error(errno, std::generic_category(), "fcntl(F_GETFL) failed");
  }
  flags = enabled ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
  if (::fcntl(fd_, F_SETFL, flags) < 0) {
    throw std::system_error(errno, std::generic_category(), "fcntl(F_SETFL) failed");
  }
}

bool write_all(const Socket& sock, const char* data, std::size_t len, int timeout_ms) {
  std::size_t sent = 0;
  while (sent < len) {
    IoResult wait = sock.wait_writable(timeout_ms);
    if (wait != IoResult::Ok) return false;
    ssize_t written = sock.write(data + sent, len - sent);
    if (written < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return false;
    }
    sent += static_cast<std::size_t>(written);
  }
  return true;
}

}  // namespace proxy
