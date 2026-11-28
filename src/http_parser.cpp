#include "proxy/http_parser.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <string_view>

namespace proxy {

namespace {

bool iequals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  return std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
    return std::tolower(x) == std::tolower(y);
  });
}

std::string trim(const std::string& s) {
  std::size_t begin = 0;
  std::size_t end = s.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(s[begin]))) ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
  return s.substr(begin, end - begin);
}

// Splits a request-line/status-line into exactly 3 tokens, where the third
// token is everything after the second SP. The first two tokens (method
// and target, or version and status code) never contain spaces in a
// well-formed line, but the third (HTTP-version, or the reason-phrase)
// is allowed to contain embedded spaces per RFC 7230 -- "Not Found" and
// "Internal Server Error" are both single reason-phrase tokens, not a
// parse error. Returns an empty vector if fewer than 2 SPs are found.
std::vector<std::string> split_start_line(const std::string& s) {
  std::size_t i = 0;
  std::size_t first_start = i;
  while (i < s.size() && s[i] != ' ') ++i;
  if (i == first_start || i == s.size()) return {};
  std::string first = s.substr(first_start, i - first_start);
  ++i;  // skip the single separating SP
  std::size_t second_start = i;
  while (i < s.size() && s[i] != ' ') ++i;
  if (i == second_start || i == s.size()) return {};
  std::string second = s.substr(second_start, i - second_start);
  ++i;  // skip the single separating SP
  if (i >= s.size()) return {};
  return {first, second, s.substr(i)};
}

// True if `token` has the shape "HTTP/<digits>.<digits>" -- i.e. it is
// *some* HTTP-version token, even an unsupported one. Used to tell
// "version we don't support" (505) apart from "this isn't a version
// token at all" (400, the line is malformed).
bool looks_like_http_version(const std::string& token) {
  static constexpr std::string_view kPrefix = "HTTP/";
  if (token.size() <= kPrefix.size() || token.compare(0, kPrefix.size(), kPrefix) != 0) {
    return false;
  }
  std::size_t i = kPrefix.size();
  std::size_t major_digits = 0;
  while (i < token.size() && std::isdigit(static_cast<unsigned char>(token[i]))) {
    ++i;
    ++major_digits;
  }
  if (major_digits == 0 || i >= token.size() || token[i] != '.') return false;
  ++i;
  std::size_t minor_digits = 0;
  while (i < token.size() && std::isdigit(static_cast<unsigned char>(token[i]))) {
    ++i;
    ++minor_digits;
  }
  return minor_digits > 0 && i == token.size();
}

bool parse_hex_size(const std::string& token, std::size_t* out) {
  if (token.empty()) return false;
  std::size_t value = 0;
  for (char c : token) {
    int digit;
    if (c >= '0' && c <= '9') {
      digit = c - '0';
    } else if (c >= 'a' && c <= 'f') {
      digit = 10 + (c - 'a');
    } else if (c >= 'A' && c <= 'F') {
      digit = 10 + (c - 'A');
    } else {
      return false;
    }
    // Overflow guard: a chunk size this large will exceed max_chunk_size
    // long before std::size_t could wrap, but check defensively anyway.
    if (value > (std::numeric_limits<std::size_t>::max() - static_cast<std::size_t>(digit)) / 16) {
      return false;
    }
    value = value * 16 + static_cast<std::size_t>(digit);
  }
  *out = value;
  return true;
}

}  // namespace

const std::string* HttpMessage::find_header(const std::string& name) const {
  for (const auto& h : headers) {
    if (iequals(h.name, name)) return &h.value;
  }
  return nullptr;
}

HttpParser::HttpParser(ParseMode mode, ParserLimits limits) : mode_(mode), limits_(limits) {}

void HttpParser::fail(int status_code, const char* msg) {
  status_ = ParseStatus::Error;
  error_status_code_ = status_code;
  error_message_ = msg;
  state_ = State::Failed;
}

void HttpParser::finish() {
  status_ = ParseStatus::Complete;
  state_ = State::Done;
}

void HttpParser::notify_connection_closed() {
  if (status_ == ParseStatus::Incomplete && state_ == State::BodyUntilClose) {
    finish();
  }
}

void HttpParser::parse_start_line(const std::string& line) {
  auto parts = split_start_line(line);
  if (parts.size() != 3) {
    fail(400, "malformed start line");
    return;
  }
  const std::string& version = (mode_ == ParseMode::Request) ? parts[2] : parts[0];
  if (!looks_like_http_version(version)) {
    fail(400, "malformed start line");
    return;
  }
  if (version != "HTTP/1.0" && version != "HTTP/1.1") {
    fail(505, "unsupported HTTP version");
    return;
  }
  message_.version = version;

  if (mode_ == ParseMode::Request) {
    message_.method = parts[0];
    message_.target = parts[1];
    if (message_.method.empty() || message_.target.empty()) {
      fail(400, "malformed request line");
      return;
    }
  } else {
    if (parts[1].size() != 3 || !std::isdigit(static_cast<unsigned char>(parts[1][0])) ||
        !std::isdigit(static_cast<unsigned char>(parts[1][1])) ||
        !std::isdigit(static_cast<unsigned char>(parts[1][2]))) {
      fail(400, "malformed status code");
      return;
    }
    message_.status_code = std::atoi(parts[1].c_str());
    message_.reason_phrase = parts[2];
  }
  state_ = State::Headers;
}

void HttpParser::parse_header_line(const std::string& line) {
  if (!line.empty() && (line[0] == ' ' || line[0] == '\t')) {
    fail(400, "obsolete header line folding is not supported");
    return;
  }
  auto colon = line.find(':');
  if (colon == std::string::npos || colon == 0) {
    fail(400, "malformed header line");
    return;
  }
  HttpHeader header;
  header.name = line.substr(0, colon);
  header.value = trim(line.substr(colon + 1));
  if (header.name.find_first_of(" \t") != std::string::npos) {
    fail(400, "malformed header name");
    return;
  }
  if (message_.headers.size() >= limits_.max_header_count) {
    fail(431, "too many headers");
    return;
  }
  message_.headers.push_back(std::move(header));
}

void HttpParser::finalize_headers() {
  const std::string* transfer_encoding = message_.find_header("Transfer-Encoding");
  const std::string* content_length_hdr = message_.find_header("Content-Length");

  if (transfer_encoding != nullptr && iequals(trim(*transfer_encoding), "chunked")) {
    body_mode_ = BodyMode::Chunked;
    state_ = State::BodyChunkSize;
    return;
  }

  if (content_length_hdr != nullptr) {
    std::size_t value = 0;
    for (char c : *content_length_hdr) {
      if (!std::isdigit(static_cast<unsigned char>(c))) {
        fail(400, "malformed Content-Length");
        return;
      }
      std::size_t digit = static_cast<std::size_t>(c - '0');
      // Overflow guard: without this, a huge digit string could wrap
      // size_t and sneak a tiny `value` past the max_body_bytes check
      // below, defeating the body-size limit entirely.
      if (value > (std::numeric_limits<std::size_t>::max() - digit) / 10) {
        fail(400, "Content-Length value is too large");
        return;
      }
      value = value * 10 + digit;
    }
    if (value > limits_.max_body_bytes) {
      fail(413, "request body too large");
      return;
    }
    if (value == 0) {
      finish();
      return;
    }
    content_length_ = value;
    body_mode_ = BodyMode::ContentLength;
    state_ = State::BodyContentLength;
    return;
  }

  if (mode_ == ParseMode::Response) {
    body_mode_ = BodyMode::UntilClose;
    state_ = State::BodyUntilClose;
    return;
  }

  // Requests with no Content-Length and no chunked encoding have no body.
  finish();
}

void HttpParser::handle_line(const std::string& line) {
  switch (state_) {
    case State::StartLine:
      if (line.empty()) {
        // Tolerate a leading blank line before the request/status line,
        // as RFC 7230 3.5 recommends for robustness.
        return;
      }
      parse_start_line(line);
      return;
    case State::Headers:
      if (line.empty()) {
        finalize_headers();
        return;
      }
      headers_total_bytes_ += line.size();
      if (headers_total_bytes_ > limits_.max_headers_total_bytes) {
        fail(431, "headers too large");
        return;
      }
      parse_header_line(line);
      return;
    case State::BodyChunkSize: {
      std::string size_token = line;
      auto semi = size_token.find(';');
      if (semi != std::string::npos) size_token = size_token.substr(0, semi);
      std::size_t chunk_size = 0;
      if (!parse_hex_size(size_token, &chunk_size)) {
        fail(400, "malformed chunk size");
        return;
      }
      if (chunk_size == 0) {
        state_ = State::BodyChunkTrailer;
        return;
      }
      if (chunk_size > limits_.max_chunk_size || body_received_ + chunk_size > limits_.max_body_bytes) {
        fail(413, "chunk exceeds body size limit");
        return;
      }
      current_chunk_remaining_ = chunk_size;
      state_ = State::BodyChunkData;
      return;
    }
    case State::BodyChunkDataCrlf:
      if (!line.empty()) {
        fail(400, "malformed chunk terminator");
        return;
      }
      state_ = State::BodyChunkSize;
      return;
    case State::BodyChunkTrailer:
      if (line.empty()) {
        finish();
      }
      // Non-empty lines here are trailer headers; parsed-but-discarded.
      return;
    default:
      return;
  }
}

ParseStatus HttpParser::feed(const char* data, std::size_t len) {
  std::size_t offset = 0;
  while (offset < len) {
    if (status_ != ParseStatus::Incomplete) {
      trailing_.append(data + offset, len - offset);
      return status_;
    }
    switch (state_) {
      case State::StartLine:
      case State::Headers:
      case State::BodyChunkSize:
      case State::BodyChunkDataCrlf:
      case State::BodyChunkTrailer: {
        std::size_t line_limit =
            (state_ == State::StartLine) ? limits_.max_start_line : limits_.max_header_line;
        bool line_completed = false;
        while (offset < len) {
          char c = data[offset++];
          line_buffer_.push_back(c);
          if (line_buffer_.size() > line_limit) {
            fail(state_ == State::StartLine ? 414 : 431, "line too long");
            break;
          }
          if (line_buffer_.size() >= 2 && line_buffer_[line_buffer_.size() - 2] == '\r' &&
              line_buffer_[line_buffer_.size() - 1] == '\n') {
            std::string line = line_buffer_.substr(0, line_buffer_.size() - 2);
            line_buffer_.clear();
            handle_line(line);
            line_completed = true;
            break;
          }
        }
        if (!line_completed && status_ == ParseStatus::Incomplete) {
          return status_;  // consumed everything available, still need more
        }
        break;
      }
      case State::BodyContentLength: {
        std::size_t remaining_needed = content_length_ - body_received_;
        std::size_t available = len - offset;
        std::size_t take = std::min(remaining_needed, available);
        message_.body.append(data + offset, take);
        offset += take;
        body_received_ += take;
        if (body_received_ == content_length_) {
          finish();
        } else {
          return status_;
        }
        break;
      }
      case State::BodyChunkData: {
        std::size_t available = len - offset;
        std::size_t take = std::min(current_chunk_remaining_, available);
        message_.body.append(data + offset, take);
        offset += take;
        current_chunk_remaining_ -= take;
        body_received_ += take;
        if (current_chunk_remaining_ == 0) {
          state_ = State::BodyChunkDataCrlf;
        } else {
          return status_;
        }
        break;
      }
      case State::BodyUntilClose: {
        std::size_t available = len - offset;
        if (body_received_ + available > limits_.max_body_bytes) {
          fail(413, "response body too large");
          break;
        }
        message_.body.append(data + offset, available);
        body_received_ += available;
        offset = len;
        return status_;
      }
      case State::Done:
      case State::Failed:
        trailing_.append(data + offset, len - offset);
        return status_;
    }
  }
  return status_;
}

}  // namespace proxy
