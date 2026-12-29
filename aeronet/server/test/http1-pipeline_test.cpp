#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <new>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "aeronet/char-hexadecimal-converter.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/fault-policy.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/test-transport.hpp"
#include "aeronet/test_util.hpp"
#include "connection-loopback.hpp"

// HTTP/1.1 requests served in memory (test::ConnectionLoopback): the same request received in any reads.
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
  test::ConnectionLoopback loop(config, EchoBodyRouter());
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
  test::ConnectionLoopback loop(config, EchoBodyRouter());
  for (const char ch : input) {
    loop.feed(std::string_view(&ch, 1));
  }
  loop.closeClient();
  EXPECT_EQ(loop.takeOutput(), whole) << "byte by byte";
  return whole;
}

// Records the metrics of the requests of the connection, a line each.
void RecordMetrics(test::ConnectionLoopback& loop, std::string& recorded) {
  loop.ctx.callbacks.metrics = [&recorded](const RequestMetrics& metrics) {
    recorded.append(Format("{} {} {} agent={} in={} reused={}\n", http::MethodToStr(metrics.method), metrics.path,
                           metrics.status, metrics.userAgent, metrics.bytesIn, metrics.reusedConnection ? 1 : 0));
  };
}

// Limits the writes of the server on the connection from now on: each accepts at most 'maxBytesPerWrite' bytes, and one
// in 'eagainAfterEveryNWrites' would block (0 for no limit).
void LimitWrites(test::ConnectionLoopback& loop, std::size_t maxBytesPerWrite, uint32_t eagainAfterEveryNWrites) {
  test::FaultPolicy& policy = loop.state().transport.get<test::TestTransport>()->faultPolicy();
  policy.maxBytesPerWrite = maxBytesPerWrite;
  policy.eagainAfterEveryNWrites = eagainAfterEveryNWrites;
}

// Flushes the output of the connection until it is written, as on the writable events of its socket.
void FlushAll(test::ConnectionLoopback& loop) {
  ConnectionStorage& connections = loop.ctx.connections;
  for (auto it = connections.begin(); it != connections.end(); ++it) {
    while (*it && connections.connectionState(it).hasPendingOutput()) {
      loop.ctx.io.flushOutbound(it);
    }
  }
}

// The data written by StreamRouter(): with their framing, chunks of a few bytes, of 4096 and 4097 bytes, and more.
constexpr std::size_t kStreamedSizes[]{1U, 5U, 4089U, 4090U, 10000U};

// "/chunked" (with a trailer) and "/fixed" stream kStreamedSizes, "/plain" answers a small response.
Router StreamRouter() {
  Router router;
  router.setPath(http::Method::GET, "/plain", [](const HttpRequestView& req) { return req.makeResponse("plain"); });
  const auto writeAll = [](HttpResponseWriter& writer) {
    char ch = 'a';
    for (const std::size_t size : kStreamedSizes) {
      EXPECT_TRUE(writer.writeBody(std::string(size, ch)));
      ++ch;
    }
  };
  router.setPath(http::Method::GET, "/chunked", [writeAll](const HttpRequestView&, HttpResponseWriter& writer) {
    writeAll(writer);
    writer.trailerAddLine("x-trailer", "value");
    writer.end();
  });
  router.setPath(http::Method::GET, "/fixed", [writeAll](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(std::accumulate(std::begin(kStreamedSizes), std::end(kStreamedSizes), std::size_t{0}));
    writeAll(writer);
    writer.end();
  });
  return router;
}

std::string StreamedBody(bool chunked) {
  std::string body;
  char ch = 'a';
  for (const std::size_t size : kStreamedSizes) {
    if (chunked) {
      char sizeLine[16];
      body.append(sizeLine, ToLowerHex(size, sizeLine)).append("\r\n");
    }
    body.append(size, ch).append(chunked ? "\r\n" : "");
    ++ch;
  }
  return body.append(chunked ? "0\r\nx-trailer: value\r\n\r\n" : "");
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
    test::ConnectionLoopback loop(HttpServerConfig{}.withMaxBodyBytes(16), EchoBodyRouter());
    std::string recorded;
    RecordMetrics(loop, recorded);
    loop.feed(Format("GET /first HTTP/1.1\r\nHost: x\r\n\r\nPOST /error HTTP/1.1\r\nHost: x\r\nUser-Agent: ua\r\n{}",
                     request));
    EXPECT_EQ(recorded, Format("GET /first 200 agent= in=0 reused=0\nPOST /error {} agent=ua in=0 reused=1\n", status));
  }
}

// The body bytes of an error, none for HEAD, and of the responses to an HTTP/1.0 client: a streamed body delimited by
// the close of the connection, and one whose trailers are dropped.
TEST(Http1PipelineTest, MetricsCountTheBodyBytesOfErrorsAndHttp10Responses) {
  static constexpr struct {
    std::string_view request;
    std::string_view body;
  } kCases[]{
      {"GET /error HTTP/1.1\r\nHost: x\r\nContent-Length: 1x\r\n\r\n", "Invalid Content-Length"},
      {"HEAD /error HTTP/1.1\r\nHost: x\r\nContent-Length: 1x\r\n\r\n", ""},
      {"GET /streamed HTTP/1.0\r\n\r\n", "streamed"},
      {"GET /trailers HTTP/1.0\r\n\r\n", "with trailers"},
  };
  for (const auto& [request, body] : kCases) {
    SCOPED_TRACE(request);
    Router router;
    router.setPath(http::Method::GET, "/streamed", [](const HttpRequestView&, HttpResponseWriter& writer) {
      writer.writeBody("stream");
      writer.writeBody("ed");
      writer.end();
    });
    router.setPath(http::Method::GET, "/trailers", [](const HttpRequestView&) {
      HttpResponse resp("with trailers");
      resp.trailerAddLine("x-trailer", "value");
      return resp;
    });
    test::ConnectionLoopback loop(HttpServerConfig{}, std::move(router));
    std::vector<std::size_t> recorded;
    loop.ctx.callbacks.metrics = [&recorded](const RequestMetrics& metrics) { recorded.push_back(metrics.bytesOut); };
    loop.feed(request);
    EXPECT_TRUE(loop.takeOutput().ends_with(Format("\r\n\r\n{}", body)));
    EXPECT_EQ(recorded, std::vector<std::size_t>{body.size()});
  }
}

// The request view then holds the previous request.
TEST(Http1PipelineTest, RejectedHeadsAreNotRecordedInTheRequestMetrics) {
  for (const std::string_view head : {"GET  HTTP/1.1\r\nHost: x\r\n\r\n", "GET / HTTP/1.1\r\n\r\n", "GET\n"}) {
    SCOPED_TRACE(head);
    test::ConnectionLoopback loop(HttpServerConfig{}, EchoBodyRouter());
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
  test::ConnectionLoopback loop(
      HttpServerConfig{}.withBodyReadTimeout(std::chrono::seconds{1}).withKeepAliveTimeout(std::chrono::hours{2}),
      EchoBodyRouter());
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

// Counted from the read of the request: with the wait for the requests pipelined before it.
TEST(Http1PipelineTest, MetricsDurationOfAPipelinedRequestCoversTheHandlersBeforeIt) {
  std::chrono::nanoseconds slowTime{0};
  Router router;
  router.setPath(http::Method::GET, "/slow", [&slowTime](const HttpRequestView&) {
    const auto handlerStart = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    slowTime = std::chrono::steady_clock::now() - handlerStart;
    return HttpResponse("slow");
  });
  router.setPath(http::Method::GET, "/next", [](const HttpRequestView&) { return HttpResponse("next"); });
  test::ConnectionLoopback loop(HttpServerConfig{}, std::move(router));
  std::string recorded;
  loop.ctx.callbacks.metrics = [&slowTime, &recorded](const RequestMetrics& metrics) {
    recorded.append(Format("{} {}\n", metrics.path, metrics.duration >= slowTime ? "covered" : "too short"));
  };
  loop.feed("GET /slow HTTP/1.1\r\nHost: x\r\n\r\nGET /next HTTP/1.1\r\nHost: x\r\n\r\n");
  EXPECT_EQ(recorded, "/slow covered\n/next covered\n");
}

// The written data are borrowed: only the bytes that the socket does not take at once are copied.
TEST(Http1PipelineTest, StreamedResponseIsTheSameWhateverTheWrites) {
  static constexpr struct {
    std::string_view input;
    bool chunked;
  } kCases[]{
      {"GET /chunked HTTP/1.1\r\nHost: x\r\n\r\n", true},
      {"GET /fixed HTTP/1.1\r\nHost: x\r\n\r\n", false},
      // Delimited by the close of the connection.
      {"GET /chunked HTTP/1.0\r\n\r\n", false},
      // Behind the response of the previous request, not written yet.
      {"GET /plain HTTP/1.1\r\nHost: x\r\n\r\nGET /chunked HTTP/1.1\r\nHost: x\r\n\r\n", true},
  };
  for (const auto& [input, chunked] : kCases) {
    SCOPED_TRACE(input);
    test::ConnectionLoopback reference(HttpServerConfig{}, StreamRouter());
    reference.feed(input);
    const std::string expected = reference.takeOutput();
    EXPECT_TRUE(expected.ends_with("\r\n\r\n" + StreamedBody(chunked)));

    for (const std::size_t maxBytesPerWrite : {1U, 7U, 4095U, 5000U, 0U}) {
      for (const uint32_t eagainAfterEveryNWrites : {0U, 2U, 3U, 7U}) {
        test::ConnectionLoopback loop(HttpServerConfig{}, StreamRouter());
        LimitWrites(loop, maxBytesPerWrite, eagainAfterEveryNWrites);
        loop.feed(input);
        FlushAll(loop);
        EXPECT_TRUE(loop.takeOutput() == expected) << maxBytesPerWrite << ", " << eagainAfterEveryNWrites;
      }
    }
  }
}

// The rest of a write that fills the socket is only tried once more, after the writable event is awaited.
TEST(Http1PipelineTest, StreamedWriteFillingTheSocketIsRetriedOnce) {
  static constexpr std::size_t kMaxBytesPerWrite = 100;
  const std::string body(5000, 'b');
  test::ConnectionLoopback* pLoop = nullptr;
  bool served = false;
  Router router;
  router.setDefault([&](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(1U + body.size());
    EXPECT_TRUE(writer.writeBody("a"));

    const test::TestTransport& transport = *pLoop->state().transport.get<test::TestTransport>();
    const auto& stats = pLoop->ctx.stats;
    const uint32_t nbWrites = transport.writeCallCount();
    const uint64_t bytesQueued = stats.totalBytesQueued.load();
    const uint64_t bytesWritten = stats.totalBytesWrittenImmediate.load();
    // The next write is partial, the one after it would block.
    LimitWrites(*pLoop, kMaxBytesPerWrite, nbWrites + 2U);
    EXPECT_TRUE(writer.writeBody(body));
    EXPECT_EQ(transport.writeCallCount(), nbWrites + 2U);
    EXPECT_TRUE(pLoop->state().waitingWritable);
    EXPECT_EQ(pLoop->state().bufferedOutputBytes(), body.size() - kMaxBytesPerWrite);
    EXPECT_EQ(stats.totalBytesQueued.load() - bytesQueued, body.size());
    EXPECT_EQ(stats.totalBytesWrittenImmediate.load() - bytesWritten, kMaxBytesPerWrite);
    EXPECT_EQ(stats.maxConnectionOutboundBuffer.load(), body.size() - kMaxBytesPerWrite);

    LimitWrites(*pLoop, 0, 0);
    writer.end();
    served = true;
  });
  test::ConnectionLoopback loop(HttpServerConfig{}, std::move(router));
  pLoop = &loop;
  loop.feed("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
  EXPECT_TRUE(served);
  FlushAll(loop);
  EXPECT_TRUE(loop.takeOutput().ends_with("\r\n\r\na" + body));
  EXPECT_FALSE(loop.state().waitingWritable);
}

TEST(Http1PipelineTest, StreamedResponseFailsOnceItsConnectionIsReset) {
  test::ConnectionLoopback* pLoop = nullptr;
  bool served = false;
  Router router;
  router.setDefault([&](const HttpRequestView&, HttpResponseWriter& writer) {
    EXPECT_TRUE(writer.writeBody("first"));
    pLoop->state().transport.get<test::TestTransport>()->faultPolicy().resetOnNextWrite = true;
    EXPECT_FALSE(writer.writeBody("second"));
    EXPECT_TRUE(writer.failed());
    served = true;
  });
  test::ConnectionLoopback loop(HttpServerConfig{}, std::move(router));
  pLoop = &loop;
  loop.feed("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
  EXPECT_TRUE(served);
  EXPECT_TRUE(loop.takeOutput().ends_with("\r\n\r\n5\r\nfirst\r\n"));
  EXPECT_TRUE(loop.closed());
}

#if AERONET_WANT_MALLOC_OVERRIDES
// The rest of a chunk written in part cannot be kept: what the handler writes next would be read as this rest.
TEST(Http1PipelineTest, StreamedResponseFailsIfTheRestOfAChunkCannotBeCopied) {
  for (const std::string_view version : {"HTTP/1.1", "HTTP/1.0"}) {
    SCOPED_TRACE(version);
    test::ConnectionLoopback* pLoop = nullptr;
    bool served = false;
    Router router;
    router.setDefault([&](const HttpRequestView&, HttpResponseWriter& writer) {
      EXPECT_TRUE(writer.writeBody("first"));
      const std::string second(5000, 's');
      LimitWrites(*pLoop, 100, 0);
      test::FailMallocsOfAtLeast(second.size() / 2U);
      EXPECT_THROW(writer.writeBody(second), std::bad_alloc);
      test::ResetToSysMalloc();
      LimitWrites(*pLoop, 0, 0);
      EXPECT_TRUE(writer.failed());
      EXPECT_FALSE(writer.writeBody("third"));
      served = true;
    });
    test::ConnectionLoopback loop(HttpServerConfig{}, std::move(router));
    pLoop = &loop;
    loop.feed(Format("GET / {}\r\nHost: x\r\n\r\n", version));
    EXPECT_TRUE(served);
    EXPECT_TRUE(loop.takeOutput().ends_with(std::string(90, 's')));
    EXPECT_TRUE(loop.closed());
  }
}

// The handler returns without ending its response, whose end then throws: handled as an exception of the handler.
TEST(Http1PipelineTest, StreamedResponseFailsIfItsEndThrows) {
  test::ConnectionLoopback* pLoop = nullptr;
  Router router;
  router.setDefault([&](const HttpRequestView&, HttpResponseWriter& writer) {
    const std::string trailer(5000, 't');
    EXPECT_TRUE(writer.writeBody("first"));
    writer.trailerAddLine("x-trailer", trailer);
    LimitWrites(*pLoop, 100, 0);
    test::FailMallocsOfAtLeast(trailer.size() / 2U);
  });
  test::ConnectionLoopback loop(HttpServerConfig{}, std::move(router));
  pLoop = &loop;
  std::string recorded;
  RecordMetrics(loop, recorded);
  EXPECT_NO_THROW(loop.feed("GET / HTTP/1.1\r\nHost: x\r\n\r\n"));
  test::ResetToSysMalloc();
  EXPECT_TRUE(loop.takeOutput().ends_with("tttt"));
  EXPECT_TRUE(loop.closed());
  EXPECT_EQ(recorded, "GET / 500 agent= in=0 reused=0\n");
}

// Whatever the allocation failing at the end of the response, and although each write only takes a part of its head, no
// second response follows a part of the first one: the connection closes.
TEST(Http1PipelineTest, StreamedResponseWhoseEndThrowsIsFollowedByNoOther) {
  static constexpr int kMaxAllocations = 12;
  test::ConnectionLoopback* pLoop = nullptr;
  int nbSuccessfulAllocations = 0;
  Router router;
  router.setDefault([&](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.headerAddLine("x-header", std::string(300, 'h'));
    LimitWrites(*pLoop, 50, 2);
    test::FailNextMalloc(nbSuccessfulAllocations, 1);
  });
  int nbClosed = 0;
  for (; nbSuccessfulAllocations < kMaxAllocations; ++nbSuccessfulAllocations) {
    SCOPED_TRACE(nbSuccessfulAllocations);
    test::ConnectionLoopback loop(HttpServerConfig{}, router);
    pLoop = &loop;
    loop.feed("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    test::ResetToSysMalloc();
    const bool closes = loop.closed() || loop.state().isAnyCloseRequested();
    if (!loop.closed()) {
      LimitWrites(loop, 0, 0);
      FlushAll(loop);
    }
    const std::string output = loop.takeOutput();
    EXPECT_EQ(output.find("HTTP/1.1 ", 1), std::string::npos) << output;
    if (closes) {
      ++nbClosed;
    } else {
      EXPECT_TRUE(output.ends_with("\r\n\r\n0\r\n\r\n") || output.starts_with("HTTP/1.1 500")) << output;
    }
  }
  EXPECT_GT(nbClosed, 0);
}
#endif

// The complete responses are sent, and the requests behind the one that failed are not served.
TEST(Http1PipelineTest, ExceptionOutsideAHandlerClosesTheConnection) {
  for (const bool stdException : {true, false}) {
    test::ConnectionLoopback loop(HttpServerConfig{}, StreamRouter());
    int nbRequests = 0;
    loop.ctx.callbacks.metrics = [&](const RequestMetrics&) {
      if (++nbRequests == 2) {
        if (stdException) {
          throw std::runtime_error("metrics failure");
        }
        throw 42;  // NOLINT(bugprone-std-exception-baseclass,hicpp-exception-baseclass)
      }
    };
    static constexpr std::string_view kRequest = "GET /plain HTTP/1.1\r\nHost: x\r\n\r\n";
    loop.feed(std::string(kRequest).append(kRequest).append(kRequest));
    EXPECT_EQ(loop.nbExceptions(), 1);
    EXPECT_TRUE(loop.closed() || loop.state().isLingering());
    EXPECT_EQ(nbRequests, 2);
    const std::string output = loop.takeOutput();
    EXPECT_EQ(test::countOccurrences(output, "HTTP/1.1 200"), 2) << output;
    EXPECT_TRUE(output.ends_with("\r\n\r\nplain")) << output;
  }
}

// The Connection header of a response made with makeResponse() has its room from the start.
TEST(Http1PipelineTest, ConnectionHeaderOfAMadeResponse) {
  static constexpr struct {
    std::string_view version;
    std::string_view requestHeader;
    bool enableKeepAlive;
    uint32_t maxRequestsPerConnection;
    std::string_view connection;  // of the response, empty if none
  } kCases[]{
      {"HTTP/1.1", "", true, 100, ""},
      {"HTTP/1.1", "Connection: keep-alive\r\n", true, 100, ""},
      {"HTTP/1.1", "Connection: close\r\n", true, 100, "close"},
      {"HTTP/1.1", "", false, 100, "close"},
      {"HTTP/1.1", "", true, 1, "close"},
      {"HTTP/1.0", "", true, 100, "close"},
      {"HTTP/1.0", "Connection: keep-alive\r\n", true, 100, "keep-alive"},
      {"HTTP/1.0", "Connection: keep-alive\r\n", true, 1, "close"},
  };
  for (const auto& [version, requestHeader, enableKeepAlive, maxRequests, connection] : kCases) {
    SCOPED_TRACE(Format("{} {} {} {}", version, requestHeader, enableKeepAlive, maxRequests));
    HttpServerConfig config;
    config.withKeepAliveMode(enableKeepAlive).withMaxRequestsPerConnection(maxRequests);
    Router router;
    router.setDefault([](const HttpRequestView& req) { return req.makeResponse("body"); });
    test::ConnectionLoopback loop(std::move(config), std::move(router));
    loop.feed(Format("GET / {}\r\nHost: x\r\n{}\r\n", version, requestHeader));
    const std::string output = loop.takeOutput();
    const std::string expectedStart = connection.empty()
                                          ? "HTTP/1.1 200 \r\ndate: "
                                          : Format("HTTP/1.1 200 \r\nconnection: {}\r\ndate: ", connection);
    EXPECT_TRUE(output.starts_with(expectedStart)) << output;
    EXPECT_EQ(test::countOccurrences(output, "connection: "), connection.empty() ? 0 : 1) << output;
    EXPECT_TRUE(output.ends_with("content-length: 4\r\n\r\nbody")) << output;
    EXPECT_EQ(loop.closed(), connection == "close");
  }
}

// The persistence of the connection changes after the response was made: its Connection header tells the final one.
TEST(Http1PipelineTest, ConnectionHeaderChangedSinceTheResponseWasMade) {
  test::ConnectionLoopback* pLoop = nullptr;
  HttpResponse kept;
  Router router;
  // A response made for another request.
  router.setPath(http::Method::GET, "/keep", [&kept](const HttpRequestView& req) {
    kept = req.makeResponse("body");
    return kept;
  });
  router.setPath(http::Method::GET, "/keep-head", [&kept](const HttpRequestView& req) {
    kept = req.makeResponse();
    return req.makeResponse("body");
  });
  router.setPath(http::Method::GET, "/kept", [&kept](const HttpRequestView&) { return kept; });
  // A drain begins.
  router.setPath(http::Method::GET, "/drain", [&pLoop](const HttpRequestView& req) {
    HttpResponse resp = req.makeResponse("body");
    pLoop->ctx.lifecycle.enterDraining();
    return resp;
  });
  // The head of a streamed response replaced by its middleware, its body being delimited by the close.
  router
      .setPath(http::Method::GET, "/stream",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.writeBody("body");
                 writer.end();
               })
      .after([](const HttpRequestView& req, HttpResponse& resp) { resp = req.makeResponse(); });
  router
      .setPath(http::Method::GET, "/stream-kept",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.contentLength(4);
                 writer.writeBody("body");
                 writer.end();
               })
      .after([&kept](const HttpRequestView&, HttpResponse& resp) { resp = kept; });
  const auto serve = [&](test::ConnectionLoopback& loop, std::string_view request, std::string_view connection) {
    pLoop = &loop;
    loop.feed(request);
    const std::string output = loop.takeOutput();
    EXPECT_TRUE(output.starts_with(Format("HTTP/1.1 200 \r\nconnection: {}\r\ndate: ", connection))) << output;
    EXPECT_EQ(test::countOccurrences(output, "connection: "), 1) << output;
    EXPECT_TRUE(output.ends_with("\r\n\r\nbody")) << output;
    EXPECT_EQ(loop.closed(), connection == "close");
  };
  const auto persistentGet = [](std::string_view path) {
    return Format("GET {} HTTP/1.0\r\nHost: x\r\nConnection: keep-alive\r\n\r\n", path);
  };

  test::ConnectionLoopback loop(HttpServerConfig{}, router);
  serve(loop, persistentGet("/keep"), "keep-alive");
  serve(loop, "GET /kept HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", "close");

  test::ConnectionLoopback closedLoop(HttpServerConfig{}, router);
  serve(closedLoop, "GET /keep HTTP/1.0\r\n\r\n", "close");
  test::ConnectionLoopback persistentLoop(HttpServerConfig{}, router);
  serve(persistentLoop, "GET /kept HTTP/1.1\r\nHost: x\r\n\r\n", "keep-alive");

  test::ConnectionLoopback drainedLoop(HttpServerConfig{}, router);
  serve(drainedLoop, persistentGet("/drain"), "close");
  test::ConnectionLoopback streamLoop(HttpServerConfig{}, router);
  serve(streamLoop, persistentGet("/stream"), "close");
  test::ConnectionLoopback closedHeadLoop(HttpServerConfig{}, router);
  serve(closedHeadLoop, "GET /keep-head HTTP/1.0\r\n\r\n", "close");
  test::ConnectionLoopback keptHeadLoop(HttpServerConfig{}, router);
  serve(keptHeadLoop, "GET /stream-kept HTTP/1.1\r\nHost: x\r\n\r\n", "keep-alive");
}

TEST(Http1PipelineTest, ResponseBuffersAreRecycled) {
  test::ConnectionLoopback* pLoop = nullptr;
  Router router;
  router.setDefault([&pLoop](const HttpRequestView& req) {
    const std::string body(req.queryParamInt<std::size_t>("size").value(), 'b');
    HttpResponse resp = req.makeResponse(std::string_view(body));
    if (pLoop->ctx.sharedBuffers.response.capacity() != 0) {
      resp.header("x-new-buffer", "1");
    }
    return resp;
  });
  test::ConnectionLoopback loop(HttpServerConfig{}, std::move(router));
  pLoop = &loop;
  const auto serve = [&loop](std::initializer_list<std::size_t> sizes) {
    std::string input;
    for (const std::size_t size : sizes) {
      input.append(Format("GET /?size={} HTTP/1.1\r\nHost: x\r\n\r\n", size));
    }
    loop.feed(input);
    FlushAll(loop);
    const std::string output = loop.takeOutput();
    std::size_t pos = 0;
    for (const std::size_t size : sizes) {
      pos = output.find("\r\n\r\n" + std::string(size, 'b'), pos);
      EXPECT_NE(pos, std::string::npos) << size;
      pos += pos == std::string::npos ? 0U : 4U + size;
    }
    EXPECT_EQ(pos, output.size());
    return output;
  };
  const RawChars& recycled = loop.ctx.sharedBuffers.response;

  serve({1000});
  const std::size_t capacity = recycled.capacity();
  EXPECT_GE(capacity, 1000U);
  EXPECT_TRUE(recycled.empty());
  // Taken by the next responses, then given back.
  const char* pBuffer = recycled.data();
  EXPECT_FALSE(serve({10}).contains("x-new-buffer"));
  EXPECT_FALSE(serve({900}).contains("x-new-buffer"));
  EXPECT_EQ(recycled.data(), pBuffer);
  EXPECT_EQ(recycled.capacity(), capacity);
  // Too small for this one, which gives a larger one.
  EXPECT_TRUE(serve({2000}).contains("x-new-buffer"));
  EXPECT_GE(recycled.capacity(), 2000U);
  // Pipelined: copied in the output of the first one, or queued on their own.
  serve({10, 20, 30, 40});
  EXPECT_GT(recycled.capacity(), 0U);
  serve({5000, 10, 5000, 10});
  // The buffer of a large response is not kept.
  serve({2000});
  serve({2 * ConnectionState::kMaxIdleBufferCapacity});
  EXPECT_LE(recycled.capacity(), ConnectionState::kMaxIdleBufferCapacity);
  // Queued: its buffer is not free.
  LimitWrites(loop, 100, 2);
  serve({3000});
  serve({10, 3000, 10});

  // Halved by the maintenance, as the other buffers of the event loop.
  LimitWrites(loop, 0, 0);
  serve({3000});
  const std::size_t largeCapacity = recycled.capacity();
  EXPECT_GE(largeCapacity, 3000U);
  loop.ctx.sharedBuffers.shrink_to_fit();
  EXPECT_EQ(recycled.capacity(), largeCapacity / 2U);
}

// maxBodyBytes bounds the body of every request, whatever its route: redirected to the path with or without its
// trailing slash, or not found.
TEST(Http1Pipeline, BodyLimitAppliesToRequestsWithoutRoute) {
  HttpServerConfig config;
  config.maxBodyBytes = 100;
  for (const std::string_view path : {"/literal", "/literal/", "/items/1", "/missing"}) {
    for (const std::string_view framing : {"content-length: 101\r\n\r\n", "transfer-encoding: chunked\r\n\r\n65\r\n"}) {
      Router router(RouterConfig().withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect));
      const auto handler = [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); };
      router.setPath(http::Method::POST, "/literal", handler);
      router.setPath(http::Method::POST, "/items/{id}/", handler);
      test::ConnectionLoopback loop(config, std::move(router));
      loop.feed(Format("POST {} HTTP/1.1\r\nhost: h\r\n{}", path, framing));
      EXPECT_TRUE(loop.takeOutput().starts_with("HTTP/1.1 413")) << path << ' ' << framing;
    }
  }
}

}  // namespace aeronet::internal
