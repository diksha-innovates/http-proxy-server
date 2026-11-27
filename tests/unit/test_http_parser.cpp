#include "proxy/http_parser.hpp"

#include <gtest/gtest.h>

#include <string>

using proxy::HttpParser;
using proxy::ParseMode;
using proxy::ParserLimits;
using proxy::ParseStatus;

namespace {

ParseStatus feed_whole(HttpParser* parser, const std::string& data) {
  return parser->feed(data.data(), data.size());
}

}  // namespace

TEST(HttpParserRequest, SimpleGetNoBody) {
  HttpParser parser(ParseMode::Request);
  ParseStatus status = feed_whole(&parser, "GET /index.html HTTP/1.1\r\nHost: example.com\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().method, "GET");
  EXPECT_EQ(parser.message().target, "/index.html");
  EXPECT_EQ(parser.message().version, "HTTP/1.1");
  ASSERT_NE(parser.message().find_header("Host"), nullptr);
  EXPECT_EQ(*parser.message().find_header("Host"), "example.com");
  EXPECT_EQ(parser.message().body, "");
}

TEST(HttpParserRequest, CaseInsensitiveHeaderLookup) {
  HttpParser parser(ParseMode::Request);
  feed_whole(&parser, "GET / HTTP/1.1\r\nHOST: example.com\r\n\r\n");
  ASSERT_NE(parser.message().find_header("host"), nullptr);
  EXPECT_EQ(*parser.message().find_header("host"), "example.com");
}

TEST(HttpParserRequest, PostWithContentLengthBody) {
  HttpParser parser(ParseMode::Request);
  std::string request =
      "POST /submit HTTP/1.1\r\nHost: example.com\r\nContent-Length: 5\r\n\r\nhello";
  ParseStatus status = feed_whole(&parser, request);
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().body, "hello");
}

TEST(HttpParserRequest, ZeroContentLengthMeansNoBody) {
  HttpParser parser(ParseMode::Request);
  ParseStatus status =
      feed_whole(&parser, "POST /submit HTTP/1.1\r\nContent-Length: 0\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().body, "");
}

TEST(HttpParserRequest, ChunkedBodyIsDecoded) {
  HttpParser parser(ParseMode::Request);
  std::string request =
      "POST /submit HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
      "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
  ParseStatus status = feed_whole(&parser, request);
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().body, "hello world");
}

TEST(HttpParserRequest, ChunkedBodyWithTrailerHeaders) {
  HttpParser parser(ParseMode::Request);
  std::string request =
      "POST /submit HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
      "3\r\nabc\r\n0\r\nX-Trailer: ignored\r\n\r\n";
  ParseStatus status = feed_whole(&parser, request);
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().body, "abc");
}

TEST(HttpParserRequest, ChunkedBodyWithExtension) {
  HttpParser parser(ParseMode::Request);
  std::string request =
      "POST /submit HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
      "3;foo=bar\r\nabc\r\n0\r\n\r\n";
  ParseStatus status = feed_whole(&parser, request);
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().body, "abc");
}

TEST(HttpParserRequest, OneByteAtATimeFeedingStillParses) {
  HttpParser parser(ParseMode::Request);
  std::string request =
      "POST /submit HTTP/1.1\r\nContent-Length: 3\r\n\r\nxyz";
  ParseStatus status = ParseStatus::Incomplete;
  for (char c : request) {
    status = parser.feed(&c, 1);
  }
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().body, "xyz");
}

TEST(HttpParserRequest, IncompleteUntilFullyFed) {
  HttpParser parser(ParseMode::Request);
  ParseStatus status = feed_whole(&parser, "GET / HTTP/1.1\r\nHost: example.com\r\n");
  EXPECT_EQ(status, ParseStatus::Incomplete);
}

TEST(HttpParserRequest, MalformedStartLineFails) {
  HttpParser parser(ParseMode::Request);
  ParseStatus status = feed_whole(&parser, "GET\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 400);
}

TEST(HttpParserRequest, UnsupportedVersionFails) {
  HttpParser parser(ParseMode::Request);
  ParseStatus status = feed_whole(&parser, "GET / HTTP/2.0\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 505);
}

TEST(HttpParserRequest, MalformedHeaderLineFails) {
  HttpParser parser(ParseMode::Request);
  ParseStatus status = feed_whole(&parser, "GET / HTTP/1.1\r\nNotAHeader\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 400);
}

TEST(HttpParserRequest, HeaderLineFoldingRejected) {
  HttpParser parser(ParseMode::Request);
  ParseStatus status =
      feed_whole(&parser, "GET / HTTP/1.1\r\nX-Foo: bar\r\n baz\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 400);
}

TEST(HttpParserRequest, MalformedContentLengthFails) {
  HttpParser parser(ParseMode::Request);
  ParseStatus status = feed_whole(&parser, "GET / HTTP/1.1\r\nContent-Length: abc\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 400);
}

TEST(HttpParserRequest, MalformedChunkSizeFails) {
  HttpParser parser(ParseMode::Request);
  ParseStatus status = feed_whole(
      &parser, "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nnothex\r\nabc\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 400);
}

TEST(HttpParserLimits, StartLineTooLongFails) {
  ParserLimits limits;
  limits.max_start_line = 16;
  HttpParser parser(ParseMode::Request, limits);
  ParseStatus status = feed_whole(&parser, "GET /this-is-a-very-long-path HTTP/1.1\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 414);
}

TEST(HttpParserLimits, TooManyHeadersFails) {
  ParserLimits limits;
  limits.max_header_count = 2;
  HttpParser parser(ParseMode::Request, limits);
  std::string request =
      "GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\nC: 3\r\n\r\n";
  ParseStatus status = feed_whole(&parser, request);
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 431);
}

TEST(HttpParserLimits, ContentLengthOverLimitFails) {
  ParserLimits limits;
  limits.max_body_bytes = 4;
  HttpParser parser(ParseMode::Request, limits);
  ParseStatus status =
      feed_whole(&parser, "POST / HTTP/1.1\r\nContent-Length: 1000\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 413);
}

TEST(HttpParserLimits, ChunkOverLimitFails) {
  ParserLimits limits;
  limits.max_chunk_size = 2;
  HttpParser parser(ParseMode::Request, limits);
  ParseStatus status = feed_whole(
      &parser, "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 413);
}

TEST(HttpParserResponse, StatusLineAndHeaders) {
  HttpParser parser(ParseMode::Response);
  ParseStatus status =
      feed_whole(&parser, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi");
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().status_code, 200);
  EXPECT_EQ(parser.message().reason_phrase, "OK");
  EXPECT_EQ(parser.message().body, "hi");
}

TEST(HttpParserResponse, ReasonPhraseWithSpacesIsKeptWhole) {
  HttpParser parser(ParseMode::Response);
  ParseStatus status =
      feed_whole(&parser, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().status_code, 404);
  EXPECT_EQ(parser.message().reason_phrase, "Not Found");
}

TEST(HttpParserResponse, ReasonPhraseWithManyWordsIsKeptWhole) {
  HttpParser parser(ParseMode::Response);
  ParseStatus status = feed_whole(
      &parser, "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Complete);
  EXPECT_EQ(parser.message().reason_phrase, "Internal Server Error");
}

TEST(HttpParserResponse, MalformedStatusCodeFails) {
  HttpParser parser(ParseMode::Response);
  ParseStatus status = feed_whole(&parser, "HTTP/1.1 OK FINE\r\n\r\n");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 400);
}

TEST(HttpParserResponse, BodyUntilCloseWaitsForNotification) {
  HttpParser parser(ParseMode::Response);
  ParseStatus status = feed_whole(&parser, "HTTP/1.1 200 OK\r\n\r\nsome unterminated body");
  EXPECT_EQ(status, ParseStatus::Incomplete);
  parser.notify_connection_closed();
  EXPECT_EQ(parser.status(), ParseStatus::Complete);
  EXPECT_EQ(parser.message().body, "some unterminated body");
}

TEST(HttpParserResponse, BodyUntilCloseOverLimitFails) {
  ParserLimits limits;
  limits.max_body_bytes = 4;
  HttpParser parser(ParseMode::Response, limits);
  ParseStatus status = feed_whole(&parser, "HTTP/1.1 200 OK\r\n\r\ntoolongbody");
  EXPECT_EQ(status, ParseStatus::Error);
  EXPECT_EQ(parser.error_status_code(), 413);
}

TEST(HttpParserTrailingBytes, BytesAfterCompleteAreCaptured) {
  HttpParser parser(ParseMode::Request);
  std::string request = "GET / HTTP/1.1\r\n\r\nEXTRA";
  feed_whole(&parser, request);
  EXPECT_EQ(parser.status(), ParseStatus::Complete);
  EXPECT_EQ(parser.trailing_bytes(), "EXTRA");
}
