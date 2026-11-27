#include "proxy/connection_handler.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <sstream>

#include "proxy/http_parser.hpp"
#include "proxy/upstream_client.hpp"

namespace proxy {

namespace {

bool iequals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  return std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
    return std::tolower(x) == std::tolower(y);
  });
}

bool is_hop_by_hop(const std::string& name) {
  return iequals(name, "Connection") || iequals(name, "Transfer-Encoding") ||
         iequals(name, "Keep-Alive") || iequals(name, "Content-Length") ||
         iequals(name, "Proxy-Connection");
}

std::string build_response_head(int status_code, const std::string& reason,
                                 const std::vector<HttpHeader>& headers_to_copy,
                                 std::size_t body_length, const std::string& cache_label) {
  std::ostringstream out;
  out << "HTTP/1.1 " << status_code << " " << reason << "\r\n";
  for (const auto& header : headers_to_copy) {
    if (is_hop_by_hop(header.name)) continue;
    out << header.name << ": " << header.value << "\r\n";
  }
  out << "Content-Length: " << body_length << "\r\n";
  out << "Connection: close\r\n";
  if (!cache_label.empty()) out << "X-Cache: " << cache_label << "\r\n";
  out << "\r\n";
  return out.str();
}

bool send_simple_response(const Socket& client, const ServerConfig& config, int status_code,
                          const std::string& reason, const std::string& body) {
  std::vector<HttpHeader> headers = {{"Content-Type", "text/plain"}};
  std::string head = build_response_head(status_code, reason, headers, body.size(), "");
  if (!write_all(client, head.data(), head.size(), config.client_write_timeout_ms)) return false;
  if (body.empty()) return true;
  return write_all(client, body.data(), body.size(), config.client_write_timeout_ms);
}

bool send_full_response(const Socket& client, const ServerConfig& config, int status_code,
                        const std::string& reason, const std::vector<HttpHeader>& headers,
                        const std::string& body, const std::string& cache_label) {
  std::string head = build_response_head(status_code, reason, headers, body.size(), cache_label);
  if (!write_all(client, head.data(), head.size(), config.client_write_timeout_ms)) return false;
  if (body.empty()) return true;
  return write_all(client, body.data(), body.size(), config.client_write_timeout_ms);
}

std::string reason_for(int status_code) {
  switch (status_code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 408: return "Request Timeout";
    case 413: return "Payload Too Large";
    case 414: return "URI Too Long";
    case 431: return "Request Header Fields Too Large";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    case 505: return "HTTP Version Not Supported";
    default: return "Error";
  }
}

bool is_cache_control_no_store(const HttpMessage& response) {
  const std::string* cache_control = response.find_header("Cache-Control");
  if (cache_control == nullptr) return false;
  std::string lowered = *cache_control;
  std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return lowered.find("no-store") != std::string::npos;
}

std::string make_cache_key(const ParsedTarget& target) {
  std::ostringstream key;
  key << "http://" << target.host;
  if (target.port != 80) key << ":" << target.port;
  key << target.path;
  return key.str();
}

// Reads from `client` into `parser` until it reaches Complete/Error,
// the client disconnects, or `timeout_ms` elapses between reads.
// Returns false (with the client socket left for the caller to close
// without a response) only when the client disconnected before
// sending a complete message -- there is nobody left to answer.
bool read_request(const Socket& client, HttpParser* parser, int timeout_ms) {
  char buffer[8192];
  while (parser->status() == ParseStatus::Incomplete) {
    IoResult wait = client.wait_readable(timeout_ms);
    if (wait == IoResult::Timeout) return true;  // caller sees Incomplete -> 408
    if (wait != IoResult::Ok) return false;
    ssize_t received = client.read(buffer, sizeof(buffer));
    if (received == 0) return false;  // client closed before completing the request
    if (received < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return false;
    }
    parser->feed(buffer, static_cast<std::size_t>(received));
  }
  return true;
}

}  // namespace

void handle_connection(Socket client, const ServerConfig& config, LruCache* cache,
                       Metrics* metrics) {
  metrics->active_connections.fetch_add(1);
  struct ActiveGuard {
    Metrics* m;
    ~ActiveGuard() { m->active_connections.fetch_sub(1); }
  } guard{metrics};

  HttpParser parser(ParseMode::Request);
  if (!read_request(client, &parser, config.client_read_timeout_ms)) {
    return;  // client vanished; nobody to respond to
  }

  if (parser.status() == ParseStatus::Incomplete) {
    send_simple_response(client, config, 408, reason_for(408), "client did not finish sending the request in time\n");
    return;
  }
  if (parser.status() == ParseStatus::Error) {
    metrics->bad_requests.fetch_add(1);
    send_simple_response(client, config, parser.error_status_code(),
                         reason_for(parser.error_status_code()),
                         std::string(parser.error_message()) + "\n");
    return;
  }

  metrics->total_requests.fetch_add(1);
  const HttpMessage& request = parser.message();

  if (iequals(request.method, "CONNECT")) {
    metrics->connect_rejections.fetch_add(1);
    send_simple_response(client, config, 501, reason_for(501),
                         "CONNECT (HTTPS tunneling) is not supported by this proxy\n");
    return;
  }

  if (iequals(request.method, "GET") && request.target == "/metrics") {
    send_simple_response(client, config, 200, reason_for(200), metrics->render());
    return;
  }

  ParsedTarget target;
  if (!parse_proxy_target(request.target, request, &target)) {
    metrics->bad_requests.fetch_add(1);
    send_simple_response(client, config, 400, reason_for(400),
                         "proxy requires an absolute-form request target (http://host/path) "
                         "or a Host header with an origin-form target\n");
    return;
  }

  const bool is_cacheable_method = iequals(request.method, "GET");
  const std::string cache_key = make_cache_key(target);

  if (is_cacheable_method) {
    auto cached = cache->get(cache_key);
    if (cached.has_value()) {
      metrics->cache_hits.fetch_add(1);
      send_full_response(client, config, cached->status_code, cached->reason_phrase,
                         cached->headers, cached->body, "HIT");
      return;
    }
    metrics->cache_misses.fetch_add(1);
  }

  HttpMessage response;
  UpstreamOutcome outcome = fetch_from_upstream(request, target, config, &response);

  switch (outcome) {
    case UpstreamOutcome::ConnectFailed:
      metrics->upstream_errors.fetch_add(1);
      send_simple_response(client, config, 502, reason_for(502),
                           "could not connect to upstream host " + target.host + "\n");
      return;
    case UpstreamOutcome::ConnectTimeout:
      metrics->upstream_timeouts.fetch_add(1);
      send_simple_response(client, config, 504, reason_for(504),
                           "timed out connecting to upstream host " + target.host + "\n");
      return;
    case UpstreamOutcome::Timeout:
      metrics->upstream_timeouts.fetch_add(1);
      send_simple_response(client, config, 504, reason_for(504),
                           "upstream did not respond in time\n");
      return;
    case UpstreamOutcome::Error:
      metrics->upstream_errors.fetch_add(1);
      send_simple_response(client, config, 502, reason_for(502),
                           "upstream connection failed or returned a malformed response\n");
      return;
    case UpstreamOutcome::Ok:
      break;
  }

  if (is_cacheable_method && response.status_code == 200 && !is_cache_control_no_store(response)) {
    CachedResponse entry;
    entry.status_code = response.status_code;
    entry.reason_phrase = response.reason_phrase;
    entry.headers = response.headers;
    entry.body = response.body;
    entry.stored_at = std::chrono::steady_clock::now();
    cache->put(cache_key, std::move(entry));
  }

  send_full_response(client, config, response.status_code, response.reason_phrase, response.headers,
                     response.body, is_cacheable_method ? "MISS" : "BYPASS");
}

}  // namespace proxy
