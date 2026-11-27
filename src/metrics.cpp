#include "proxy/metrics.hpp"

#include <sstream>

namespace proxy {

std::string Metrics::render() const {
  std::ostringstream out;
  out << "proxy_total_requests " << total_requests.load() << "\n";
  out << "proxy_cache_hits " << cache_hits.load() << "\n";
  out << "proxy_cache_misses " << cache_misses.load() << "\n";
  out << "proxy_upstream_errors " << upstream_errors.load() << "\n";
  out << "proxy_upstream_timeouts " << upstream_timeouts.load() << "\n";
  out << "proxy_overload_rejections " << overload_rejections.load() << "\n";
  out << "proxy_bad_requests " << bad_requests.load() << "\n";
  out << "proxy_connect_rejections " << connect_rejections.load() << "\n";
  out << "proxy_active_connections " << active_connections.load() << "\n";
  return out.str();
}

}  // namespace proxy
