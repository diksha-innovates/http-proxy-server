#include <cstdio>
#include <exception>
#include <string>

#include "proxy/config.hpp"
#include "proxy/server.hpp"

int main(int argc, char** argv) {
  proxy::ServerConfig config;
  try {
    config = proxy::parse_args(argc, argv);
  } catch (const std::invalid_argument& e) {
    if (std::string(e.what()) != "__usage__") {
      std::fprintf(stderr, "error: %s\n", e.what());
    }
    std::fprintf(stderr, "%s", proxy::usage_text().c_str());
    return 3;
  }

  try {
    std::fprintf(stdout, "http-proxy-server listening on %s:%u (threads=%zu, queue=%zu)\n",
                 config.bind_address.c_str(), config.port, config.thread_count,
                 config.max_queue_size);
    std::fflush(stdout);
    proxy::Server server(std::move(config));
    server.run();
    std::fprintf(stdout, "%s", server.metrics().render().c_str());
    std::fprintf(stdout, "shutdown complete\n");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "fatal: %s\n", e.what());
    return 3;
  }

  return 0;
}
