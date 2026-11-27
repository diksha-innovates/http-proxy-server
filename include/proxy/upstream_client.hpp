#pragma once

#include <cstdint>
#include <string>

#include "proxy/config.hpp"
#include "proxy/http_parser.hpp"

namespace proxy {

enum class UpstreamOutcome { Ok, ConnectFailed, ConnectTimeout, Timeout, Error };

struct ParsedTarget {
  std::string host;
  uint16_t port = 80;
  std::string path;  // origin-form path to send upstream, e.g. "/a/b?q=1"
};

// Splits a proxy request target into the upstream host/port/path.
// Accepts absolute-form targets ("http://host[:port]/path...", the
// form RFC 7230 5.3.2 requires clients to send to a proxy) and falls
// back to origin-form ("/path...") combined with a Host header, which
// most real-world HTTP libraries still send when pointed at a proxy.
// Returns false if neither yields a usable host.
bool parse_proxy_target(const std::string& target, const HttpMessage& request, ParsedTarget* out);

// Connects to the parsed target, forwards the request, and parses the
// upstream's response into `response`. `request_head` is the already
// line/headers in `request`; `method`/`path` steer what's actually
// sent upstream (origin-form, Connection: close forced).
UpstreamOutcome fetch_from_upstream(const HttpMessage& request, const ParsedTarget& target,
                                    const ServerConfig& config, HttpMessage* response);

}  // namespace proxy
