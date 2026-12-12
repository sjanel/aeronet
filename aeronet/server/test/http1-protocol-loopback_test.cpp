#include "http1-protocol-loopback.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/router.hpp"
#include "test-server-context.hpp"

namespace aeronet::test {
namespace {

// A route echoing the method, the path and the body of its requests.
Router EchoRouter() {
  Router router;
  router.setPath(http::Method::GET | http::Method::POST, "/echo", [](const HttpRequestView& req) {
    std::string body(http::MethodToStr(req.method()));
    body.append(" ").append(req.path()).append(" ").append(req.body());
    return HttpResponse(body);
  });
  return router;
}

// The output of a loopback serving 'input' fed in pieces of 'pieceSize' bytes (all of it at once with 0), the client
// closing its connection after it.
std::string Serve(std::string_view input, std::size_t pieceSize, HttpServerConfig config = HttpServerConfig()) {
  Http1ProtocolLoopback loop(std::move(config), EchoRouter());
  if (pieceSize == 0) {
    pieceSize = input.size();
  }
  for (std::size_t pos = 0; pos < input.size(); pos += pieceSize) {
    loop.feed(input.substr(pos, pieceSize));
  }
  loop.closeClient();
  EXPECT_TRUE(loop.closed());
  return loop.takeOutput();
}

std::string_view::size_type Count(std::string_view str, std::string_view pattern) {
  std::string_view::size_type count = 0;
  for (auto pos = str.find(pattern); pos != std::string_view::npos; pos = str.find(pattern, pos + pattern.size())) {
    ++count;
  }
  return count;
}

}  // namespace

TEST(Http1ProtocolLoopbackTest, ServesARequestAndKeepsTheConnection) {
  Http1ProtocolLoopback loop(HttpServerConfig(), EchoRouter());
  loop.feed("GET /echo HTTP/1.1\r\nHost: h\r\n\r\n");
  const std::string output = loop.takeOutput();
  EXPECT_TRUE(output.starts_with("HTTP/1.1 200 \r\n")) << output;
  EXPECT_TRUE(output.contains(std::string("date: ").append(kCachedDate))) << output;
  EXPECT_TRUE(output.ends_with("\r\n\r\nGET /echo ")) << output;
  EXPECT_FALSE(loop.closed());

  loop.feed("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nabc");
  EXPECT_TRUE(loop.takeOutput().ends_with("\r\n\r\nPOST /echo abc"));
  EXPECT_FALSE(loop.closed());

  loop.closeClient();
  EXPECT_TRUE(loop.closed());
  EXPECT_TRUE(loop.takeOutput().empty());
  loop.feed("GET /echo HTTP/1.1\r\nHost: h\r\n\r\n");  // dropped
  EXPECT_TRUE(loop.takeOutput().empty());
}

TEST(Http1ProtocolLoopbackTest, ReadsDoNotChangeTheResponses) {
  // Pipelined requests, a chunked body with trailers, Connection: close ending the connection before the last request.
  static constexpr std::string_view kInput =
      "GET /echo?a=1 HTTP/1.1\r\nHost: h\r\n\r\n"
      "POST /echo HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n3;ext=1\r\nabc\r\n2\r\nde\r\n0\r\nx-t: "
      "v\r\n\r\n"
      "HEAD /echo HTTP/1.1\r\nHost: h\r\n\r\n"
      "GET /missing HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n"
      "GET /echo HTTP/1.1\r\nHost: h\r\n\r\n";
  const std::string whole = Serve(kInput, 0);
  EXPECT_EQ(Count(whole, "HTTP/1.1 200 \r\n"), 3U) << whole;
  EXPECT_TRUE(whole.contains("POST /echo abcde")) << whole;
  EXPECT_TRUE(whole.contains("HTTP/1.1 404 ")) << whole;
  EXPECT_EQ(Count(whole, "HTTP/1.1 "), 4U) << whole;  // the request after Connection: close is not served
  for (const std::size_t pieceSize : {1U, 2U, 7U, 64U}) {
    EXPECT_EQ(Serve(kInput, pieceSize), whole) << pieceSize;
  }
}

TEST(Http1ProtocolLoopbackTest, ContinueIsSentOnlyToAClientWaitingForIt) {
  static constexpr std::string_view kHead =
      "POST /echo HTTP/1.1\r\nHost: h\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\n";
  Http1ProtocolLoopback loop(HttpServerConfig(), EchoRouter());
  loop.feed(kHead);
  EXPECT_EQ(loop.takeOutput(), "HTTP/1.1 100 Continue\r\n\r\n");
  loop.feed("ok");
  EXPECT_TRUE(loop.takeOutput().ends_with("\r\n\r\nPOST /echo ok"));

  // The body received with the head: the response directly.
  std::string request(kHead);
  request.append("ok");
  const std::string output = Serve(request, 0);
  EXPECT_TRUE(output.starts_with("HTTP/1.1 200 \r\n")) << output;
}

TEST(Http1ProtocolLoopbackTest, HeadTooLargeIsAnsweredThenClosed) {
  HttpServerConfig config;
  config.maxHeaderBytes = 128;
  for (const std::size_t pieceSize : {0U, 1U, 50U}) {
    const std::string request = std::string("GET /echo HTTP/1.1\r\nx-long: ").append(200, 'a').append("\r\n\r\n");
    const std::string output = Serve(request, pieceSize, config);
    EXPECT_TRUE(output.starts_with("HTTP/1.1 431 ")) << pieceSize << ' ' << output;
  }
}

TEST(Http1ProtocolLoopbackTest, RoutesHaveTheConfiguredBodyLimit) {
  HttpServerConfig config;
  config.maxBodyBytes = 2;
  const std::string output = Serve("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nabc", 0, config);
  EXPECT_TRUE(output.starts_with("HTTP/1.1 413 ")) << output;
  EXPECT_TRUE(
      Serve("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 2\r\n\r\nab", 0, config).ends_with("POST /echo ab"));
}

TEST(Http1ProtocolLoopbackTest, InputDeferredByTheFairnessBudgetIsServed) {
  HttpServerConfig config;
  config.maxPerEventReadBytes = 1024;
  config.minReadChunkBytes = 512;
  std::string input;
  for (int idx = 0; idx < 40; ++idx) {
    input.append("GET /echo HTTP/1.1\r\nHost: h\r\n\r\n");
  }
  input.append("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 5000\r\n\r\n").append(5000, 'x');
  for (const std::size_t pieceSize : {0U, 100U}) {
    const std::string output = Serve(input, pieceSize, config);
    EXPECT_EQ(Count(output, "HTTP/1.1 200 \r\n"), 41U) << pieceSize;
    EXPECT_TRUE(output.ends_with(std::string("POST /echo ").append(5000, 'x'))) << pieceSize;
  }
}

TEST(Http1ProtocolLoopbackTest, IncompleteRequestAtCloseIsNotAnswered) {
  EXPECT_TRUE(Serve("POST /echo HTTP/1.1\r\nHost: h\r\nContent-Length: 10\r\n\r\nabc", 0).empty());
  EXPECT_TRUE(Serve("GET /echo HTTP/1.1\r\nHost:", 0).empty());
}

}  // namespace aeronet::test
