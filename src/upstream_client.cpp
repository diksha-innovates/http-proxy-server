#include "proxy/upstream_client.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <sstream>

#include "proxy/socket.hpp"

namespace proxy {

namespace {

bool iequals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  return std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
    return std::tolower(x) == std::tolower(y);
  });
}

bool split_host_port(const std::string& host_port, std::string* host, uint16_t* port,
                      uint16_t default_port) {
  auto colon = host_port.find(':');
  if (colon == std::string::npos) {
    *host = host_port;
    *port = default_port;
    return !host->empty();
  }
  *host = host_port.substr(0, colon);
  try {
    std::size_t consumed = 0;
    long parsed = std::stol(host_port.substr(colon + 1), &consumed);
    if (consumed != host_port.size() - colon - 1 || parsed < 0 || parsed > 65535) return false;
    *port = static_cast<uint16_t>(parsed);
  } catch (...) {
    return false;
  }
  return !host->empty();
}

}  // namespace

bool parse_proxy_target(const std::string& target, const HttpMessage& request, ParsedTarget* out) {
  const std::string http_scheme = "http://";
  if (target.size() > http_scheme.size() &&
      target.compare(0, http_scheme.size(), http_scheme) == 0) {
    std::string rest = target.substr(http_scheme.size());
    auto slash = rest.find('/');
    std::string host_port = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    out->path = (slash == std::string::npos) ? "/" : rest.substr(slash);
    return split_host_port(host_port, &out->host, &out->port, 80);
  }

  if (!target.empty() && target[0] == '/') {
    const std::string* host_header = request.find_header("Host");
    if (host_header == nullptr) return false;
    out->path = target;
    return split_host_port(*host_header, &out->host, &out->port, 80);
  }

  return false;
}

UpstreamOutcome fetch_from_upstream(const HttpMessage& request, const ParsedTarget& target,
                                    const ServerConfig& config, HttpMessage* response) {
  bool timed_out = false;
  Socket upstream =
      Socket::connect_tcp(target.host, target.port, config.upstream_connect_timeout_ms, &timed_out);
  if (!upstream.valid()) {
    return timed_out ? UpstreamOutcome::ConnectTimeout : UpstreamOutcome::ConnectFailed;
  }

  std::ostringstream request_stream;
  request_stream << request.method << " " << target.path << " HTTP/1.1\r\n";
  bool host_written = false;
  for (const auto& header : request.headers) {
    if (iequals(header.name, "Proxy-Connection") || iequals(header.name, "Connection") ||
        iequals(header.name, "Keep-Alive")) {
      continue;
    }
    if (iequals(header.name, "Host")) host_written = true;
    request_stream << header.name << ": " << header.value << "\r\n";
  }
  if (!host_written) {
    request_stream << "Host: " << target.host;
    if (target.port != 80) request_stream << ":" << target.port;
    request_stream << "\r\n";
  }
  request_stream << "Connection: close\r\n\r\n";
  request_stream << request.body;

  const std::string request_bytes = request_stream.str();
  if (!write_all(upstream, request_bytes.data(), request_bytes.size(),
                  config.upstream_write_timeout_ms)) {
    return UpstreamOutcome::Error;
  }

  HttpParser parser(ParseMode::Response);
  char buffer[8192];
  while (parser.status() == ParseStatus::Incomplete) {
    IoResult wait = upstream.wait_readable(config.upstream_read_timeout_ms);
    if (wait == IoResult::Timeout) return UpstreamOutcome::Timeout;
    if (wait != IoResult::Ok) return UpstreamOutcome::Error;
    ssize_t received = upstream.read(buffer, sizeof(buffer));
    if (received == 0) {
      parser.notify_connection_closed();
      break;
    }
    if (received < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return UpstreamOutcome::Error;
    }
    parser.feed(buffer, static_cast<std::size_t>(received));
  }

  if (parser.status() != ParseStatus::Complete) {
    return UpstreamOutcome::Error;
  }
  *response = parser.message();
  return UpstreamOutcome::Ok;
}

}  // namespace proxy
