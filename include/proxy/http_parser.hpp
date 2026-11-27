#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace proxy {

// Which grammar HttpParser should expect first: a request-line
// ("GET /x HTTP/1.1") or a status-line ("HTTP/1.1 200 OK"). Everything
// after the first line (headers, body framing) is identical, so one
// state machine serves both.
enum class ParseMode { Request, Response };

enum class ParseStatus { Incomplete, Complete, Error };

// All limits are enforced incrementally, so an attacker cannot force
// unbounded memory growth by trickling bytes slowly.
struct ParserLimits {
  std::size_t max_start_line = 8192;
  std::size_t max_header_line = 8192;
  std::size_t max_header_count = 100;
  std::size_t max_headers_total_bytes = 65536;
  std::size_t max_body_bytes = 10 * 1024 * 1024;
  std::size_t max_chunk_size = 5 * 1024 * 1024;
};

struct HttpHeader {
  std::string name;
  std::string value;
};

struct HttpMessage {
  // Populated when the owning parser was constructed with ParseMode::Request.
  std::string method;
  std::string target;

  // Populated when the owning parser was constructed with ParseMode::Response.
  int status_code = 0;
  std::string reason_phrase;

  std::string version;  // e.g. "HTTP/1.1"
  std::vector<HttpHeader> headers;
  std::string body;

  // Case-insensitive lookup. Returns nullptr if absent. If the header
  // appears more than once, returns the first occurrence.
  const std::string* find_header(const std::string& name) const;
};

// Incremental HTTP/1.x message parser. Deliberately independent of any
// socket or I/O: feed() takes raw bytes from wherever they came from
// (a real socket, a test fixture, one byte at a time), so parsing
// correctness can be unit-tested without a network.
//
// Chunked transfer-encoding is decoded (chunk sizes/CRLFs are removed,
// decoded data lands in message().body); trailer headers after the
// terminating 0-size chunk are parsed but discarded. There is no
// support for HTTP line-folding (obsolete per RFC 7230 3.2.4) or
// pipelined requests sharing one parser instance -- each HttpParser
// parses exactly one message.
class HttpParser {
 public:
  explicit HttpParser(ParseMode mode, ParserLimits limits = ParserLimits{});

  // Feeds additional bytes. May be called repeatedly with arbitrarily
  // small slices (including empty-to-one-byte-at-a-time) as data
  // arrives; returns the parser's status after consuming what the
  // current state allows. Once status() is Complete or Error, further
  // feed() calls are no-ops that just accumulate into trailing_bytes().
  ParseStatus feed(const char* data, std::size_t len);

  // For ParseMode::Response bodies with neither Content-Length nor
  // chunked encoding, RFC 7230 3.3.3 rule 7 says the body runs until
  // the connection closes. The caller must call this once it has
  // observed EOF on the underlying connection so the parser can
  // finalize such a message. A no-op in every other state.
  void notify_connection_closed();

  ParseStatus status() const noexcept { return status_; }
  int error_status_code() const noexcept { return error_status_code_; }
  const char* error_message() const noexcept { return error_message_; }
  const HttpMessage& message() const noexcept { return message_; }

  // Bytes from the most recent feed() call(s) that arrived after the
  // message was already Complete/Error (i.e. not part of this
  // message). Exposed so a caller sharing one connection buffer across
  // messages does not lose data, though this proxy's connection
  // handling only ever parses one message per connection.
  const std::string& trailing_bytes() const noexcept { return trailing_; }

 private:
  enum class State {
    StartLine,
    Headers,
    BodyContentLength,
    BodyChunkSize,
    BodyChunkData,
    BodyChunkDataCrlf,
    BodyChunkTrailer,
    BodyUntilClose,
    Done,
    Failed
  };
  enum class BodyMode { None, ContentLength, Chunked, UntilClose };

  ParseMode mode_;
  ParserLimits limits_;
  State state_ = State::StartLine;
  BodyMode body_mode_ = BodyMode::None;
  ParseStatus status_ = ParseStatus::Incomplete;
  int error_status_code_ = 0;
  const char* error_message_ = "";

  std::string line_buffer_;
  std::string trailing_;
  HttpMessage message_;
  std::size_t content_length_ = 0;
  std::size_t body_received_ = 0;
  std::size_t current_chunk_remaining_ = 0;
  std::size_t headers_total_bytes_ = 0;

  void fail(int status_code, const char* msg);
  void finish();
  void handle_line(const std::string& line);
  void parse_start_line(const std::string& line);
  void parse_header_line(const std::string& line);
  void finalize_headers();
};

}  // namespace proxy
