#include "proxy/config.hpp"

#include <cstdlib>
#include <stdexcept>

namespace proxy {

namespace {

long parse_long(const std::string& flag, const std::string& value) {
  try {
    std::size_t consumed = 0;
    long parsed = std::stol(value, &consumed);
    if (consumed != value.size()) throw std::invalid_argument("");
    return parsed;
  } catch (...) {
    throw std::invalid_argument("invalid value for " + flag + ": " + value);
  }
}

}  // namespace

std::string usage_text() {
  return "Usage: proxy_server [options]\n"
         "  --port N                  listen port (default 8888)\n"
         "  --bind ADDR               bind address (default 127.0.0.1)\n"
         "  --threads N               worker thread count (default 8)\n"
         "  --max-queue N             bounded task queue size (default 64)\n"
         "  --client-timeout-ms N     client I/O timeout (default 5000)\n"
         "  --upstream-connect-timeout-ms N  upstream connect timeout (default 3000)\n"
         "  --upstream-timeout-ms N   upstream I/O timeout (default 5000)\n"
         "  --cache-max-bytes N       cache capacity in bytes (default 16777216)\n"
         "  --cache-ttl-seconds N     cache entry TTL (default 30)\n"
         "  --help                    print this message\n";
}

ServerConfig parse_args(int argc, char** argv) {
  ServerConfig config;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    auto next_value = [&](const std::string& flag) -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument("missing value for " + flag);
      return argv[++i];
    };

    if (arg == "--help" || arg == "-h") {
      throw std::invalid_argument("__usage__");
    } else if (arg == "--port") {
      config.port = static_cast<uint16_t>(parse_long(arg, next_value(arg)));
    } else if (arg == "--bind") {
      config.bind_address = next_value(arg);
    } else if (arg == "--threads") {
      config.thread_count = static_cast<std::size_t>(parse_long(arg, next_value(arg)));
    } else if (arg == "--max-queue") {
      config.max_queue_size = static_cast<std::size_t>(parse_long(arg, next_value(arg)));
    } else if (arg == "--client-timeout-ms") {
      config.client_read_timeout_ms = config.client_write_timeout_ms =
          static_cast<int>(parse_long(arg, next_value(arg)));
    } else if (arg == "--upstream-connect-timeout-ms") {
      config.upstream_connect_timeout_ms = static_cast<int>(parse_long(arg, next_value(arg)));
    } else if (arg == "--upstream-timeout-ms") {
      config.upstream_read_timeout_ms = config.upstream_write_timeout_ms =
          static_cast<int>(parse_long(arg, next_value(arg)));
    } else if (arg == "--cache-max-bytes") {
      config.cache_max_bytes = static_cast<std::size_t>(parse_long(arg, next_value(arg)));
    } else if (arg == "--cache-ttl-seconds") {
      config.cache_ttl_seconds = static_cast<int>(parse_long(arg, next_value(arg)));
    } else {
      throw std::invalid_argument("unknown option: " + arg);
    }
  }

  if (config.thread_count == 0) throw std::invalid_argument("--threads must be >= 1");
  return config;
}

}  // namespace proxy
