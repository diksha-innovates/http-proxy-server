#pragma once

#include "proxy/config.hpp"
#include "proxy/lru_cache.hpp"
#include "proxy/metrics.hpp"
#include "proxy/socket.hpp"

namespace proxy {

// Serves exactly one HTTP request on `client` end to end (parse,
// route, respond) and always closes the socket before returning --
// this proxy does not support persistent/keep-alive client
// connections (see README "Design decisions").
void handle_connection(Socket client, const ServerConfig& config, LruCache* cache, Metrics* metrics);

}  // namespace proxy
