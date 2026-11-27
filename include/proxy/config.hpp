#pragma once

#include <cstdint>
#include <string>

namespace proxy {

struct ServerConfig {
  std::string bind_address = "127.0.0.1";
  uint16_t port = 8888;
  std::size_t thread_count = 8;
  std::size_t max_queue_size = 64;
  int listen_backlog = 128;

  int client_read_timeout_ms = 5000;
  int client_write_timeout_ms = 5000;
  int upstream_connect_timeout_ms = 3000;
  int upstream_read_timeout_ms = 5000;
  int upstream_write_timeout_ms = 3000;

  std::size_t cache_max_bytes = 16 * 1024 * 1024;
  int cache_ttl_seconds = 30;
};

// Parses argv into a ServerConfig. Throws std::invalid_argument with a
// human-readable message on bad input (caller prints it + usage and
// exits with code 3, per this project's usage/IO-error convention).
ServerConfig parse_args(int argc, char** argv);

std::string usage_text();

}  // namespace proxy
