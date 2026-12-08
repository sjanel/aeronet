#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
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

}  // namespace aeronet::internal
