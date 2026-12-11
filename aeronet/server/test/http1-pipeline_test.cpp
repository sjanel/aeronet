#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "http1-protocol-loopback.hpp"

// HTTP/1.1 requests served in memory (test::Http1ProtocolLoopback): the same request received in any reads.
namespace aeronet::internal {
namespace {

Router EchoBodyRouter() {
  Router router;
  router.setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  return router;
}

// The output of the server for 'input' received in two reads, the second one starting at 'splitPos' (one read with 0),
// its client then closing the connection.
std::string ServeSplit(std::string_view input, std::size_t splitPos, const HttpServerConfig& config) {
  test::Http1ProtocolLoopback loop(config, EchoBodyRouter());
  if (splitPos != 0) {
    loop.feed(input.substr(0, splitPos));
  }
  loop.feed(input.substr(splitPos));
  loop.closeClient();
  return loop.takeOutput();
}

// The output of the server for 'input', checked to be the same whatever the position of a split of the input in two
// reads, and when it is received byte by byte.
std::string ServeAnyReads(std::string_view input, const HttpServerConfig& config = HttpServerConfig()) {
  const std::string whole = ServeSplit(input, 0, config);
  for (std::size_t splitPos = 1; splitPos < input.size(); ++splitPos) {
    EXPECT_EQ(ServeSplit(input, splitPos, config), whole) << "split at " << splitPos;
  }
  test::Http1ProtocolLoopback loop(config, EchoBodyRouter());
  for (const char ch : input) {
    loop.feed(std::string_view(&ch, 1));
  }
  loop.closeClient();
  EXPECT_EQ(loop.takeOutput(), whole) << "byte by byte";
  return whole;
}

// Records the metrics of the requests of the connection, a line each.
void RecordMetrics(test::Http1ProtocolLoopback& loop, std::string& recorded) {
  loop.ctx.callbacks.metrics = [&recorded](const RequestMetrics& metrics) {
    recorded.append(Format("{} {} {} agent={} in={} reused={}\n", http::MethodToStr(metrics.method), metrics.path,
                           metrics.status, metrics.userAgent, metrics.bytesIn, metrics.reusedConnection ? 1 : 0));
  };
}

constexpr std::string_view kChunkedHead = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";

}  // namespace

TEST(Http1PipelineTest, ChunkedBodyIsServedTheSameWayWhateverTheReads) {
  const std::string resp =
      ServeAnyReads(std::string(kChunkedHead).append("3;e=1\r\nabc\r\n2\r\nde\r\n0\r\nx-t: v\r\n\r\n"));
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nabcde")) << resp;
}

TEST(Http1PipelineTest, BareLfInTrailersIsRejectedTheSameWayWhateverTheReads) {
  for (const std::string_view chunks : {
           "0\r\n\n",                       // right after the last-chunk
           "3\r\nabc\r\n0\r\n\n\r\n",       // ... followed by a CRLF
           "0\r\nx-a: 1\nb\r\n\r\n",        // in a trailer line
           "0\r\nx-a: 1\r\nx b\nc: 2\r\n",  // in a second trailer line with an invalid name
       }) {
    const std::string resp = ServeAnyReads(std::string(kChunkedHead).append(chunks));
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << chunks << '\n' << resp;
    EXPECT_TRUE(resp.ends_with("\r\n\r\nMalformed trailer line")) << chunks << '\n' << resp;
  }
}

TEST(Http1PipelineTest, TrailersOverTheLimitAreRejectedTheSameWayWhateverTheReads) {
  HttpServerConfig config;
  config.maxHeaderBytes = 128;
  const auto trailerLine = [](std::size_t valueSize, std::string_view end) {
    return std::string("0\r\nx-big: ").append(valueSize, 'v').append(end);
  };
  // The trailer lines count with their CRLF: 128 bytes are accepted, not 129.
  EXPECT_TRUE(ServeAnyReads(std::string(kChunkedHead).append(trailerLine(128U - 9U, "\r\n\r\n")), config)
                  .starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(ServeAnyReads(std::string(kChunkedHead).append(trailerLine(128U - 8U, "\r\n\r\n")), config)
                  .starts_with("HTTP/1.1 431"));
  // A bare LF in the first 129 bytes of the trailers makes them malformed, a later one too large.
  for (const std::size_t valueSize : {100U, 128U - 7U, 128U - 6U, 200U}) {
    const std::string resp =
        ServeAnyReads(std::string(kChunkedHead).append(trailerLine(valueSize, "\nx\r\n\r\n")), config);
    const bool malformed = std::string_view("x-big: ").size() + valueSize < 129U;
    EXPECT_TRUE(resp.starts_with(malformed ? "HTTP/1.1 400" : "HTTP/1.1 431")) << valueSize << '\n' << resp;
  }
  // So is an invalid trailer line too long, whether its end is received or not.
  EXPECT_TRUE(ServeAnyReads(std::string(kChunkedHead).append("0\r\nx b: ").append(200, 'v').append("\r\n\r\n"), config)
                  .starts_with("HTTP/1.1 431"));
}

// A request answered by an error is recorded once its head is parsed.
TEST(Http1PipelineTest, ErrorsAreRecordedInTheRequestMetrics) {
  static constexpr struct {
    std::string_view request;  // after its Host and User-Agent headers
    http::StatusCode status;
  } kCases[]{
      {"Content-Length: 17\r\n\r\n", http::StatusCodePayloadTooLarge},
      {"Content-Length: 1x\r\n\r\n", http::StatusCodeBadRequest},
      {"Expect: something\r\n\r\n", http::StatusCodeExpectationFailed},
      {"Transfer-Encoding: gzip, chunked\r\n\r\n", http::StatusCodeNotImplemented},
      {"Transfer-Encoding: chunked\r\n\r\nzz\r\n", http::StatusCodeBadRequest},
      {"Transfer-Encoding: chunked\r\n\r\n11\r\n", http::StatusCodePayloadTooLarge},
  };
  for (const auto& [request, status] : kCases) {
    SCOPED_TRACE(request);
    test::Http1ProtocolLoopback loop(HttpServerConfig{}.withMaxBodyBytes(16), EchoBodyRouter());
    std::string recorded;
    RecordMetrics(loop, recorded);
    loop.feed(Format("GET /first HTTP/1.1\r\nHost: x\r\n\r\nPOST /error HTTP/1.1\r\nHost: x\r\nUser-Agent: ua\r\n{}",
                     request));
    EXPECT_EQ(recorded, Format("GET /first 200 agent= in=0 reused=0\nPOST /error {} agent=ua in=0 reused=1\n", status));
  }
}

// The request view then holds the previous request.
TEST(Http1PipelineTest, RejectedHeadsAreNotRecordedInTheRequestMetrics) {
  for (const std::string_view head : {"GET  HTTP/1.1\r\nHost: x\r\n\r\n", "GET / HTTP/1.1\r\n\r\n", "GET\n"}) {
    SCOPED_TRACE(head);
    test::Http1ProtocolLoopback loop(HttpServerConfig{}, EchoBodyRouter());
    std::string recorded;
    RecordMetrics(loop, recorded);
    loop.feed("GET /first HTTP/1.1\r\nHost: x\r\n\r\n");
    loop.feed(head);
    EXPECT_TRUE(loop.takeOutput().contains("HTTP/1.1 400"));
    EXPECT_EQ(recorded, "GET /first 200 agent= in=0 reused=0\n");
  }
}

// The head moved since it was parsed: the request served before it was erased from the input buffer.
TEST(Http1PipelineTest, BodyReadTimeoutIsRecordedWithItsRequest) {
  test::Http1ProtocolLoopback loop(
      HttpServerConfig{}.withBodyReadTimeout(std::chrono::seconds{1}).withKeepAliveTimeout(std::chrono::hours{2}),
      EchoBodyRouter());
  loop.ctx.connections.now = std::chrono::steady_clock::now();
  std::string recorded;
  RecordMetrics(loop, recorded);
  loop.feed(
      "GET /first HTTP/1.1\r\nHost: x\r\n\r\n"
      "POST /stalled HTTP/1.1\r\nHost: x\r\nUser-Agent: ua\r\nContent-Length: 10\r\n\r\nabc");
  loop.ctx.connections.now += std::chrono::hours{1};
  loop.ctx.maintenance.sweepIdleConnections();
  EXPECT_TRUE(loop.takeOutput().contains("HTTP/1.1 408"));
  EXPECT_EQ(recorded, "GET /first 200 agent= in=0 reused=0\nPOST /stalled 408 agent=ua in=0 reused=1\n");
}

}  // namespace aeronet::internal
