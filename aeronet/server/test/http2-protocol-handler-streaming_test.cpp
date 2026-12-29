// Http2ProtocolHandler: the streaming handlers (HttpResponseWriter) - their bodies, files, trailers, compression,
// failures, and the CORS and middleware of their routes.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/cors-policy.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/temp-file.hpp"
#include "http2-protocol-loopback.hpp"

#ifdef AERONET_POSIX
#include "aeronet/sys-test-support.hpp"
#endif

namespace aeronet::http2 {

TEST(Http2ProtocolHandler, StreamingHandlerSendsDataOverHttp2) {
  Router router;
  router.setPath(http::Method::GET, "/stream",
                 StreamingHandler{[](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("hello from streaming");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/stream"));
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  loop.pumpServerToClient();

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "date"), kCachedDate);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData[0].data.contains("hello from streaming"));
}

// ============== Failures ==============

// Nothing was sent before the exception: the client receives a 500, without the exception message. An exception that
// is not a std::exception is answered the same.
TEST(Http2ProtocolHandler, StreamingHandlerExceptionStillSendsResponse) {
  Router router;
  router.setPath(http::Method::GET, "/stream-boom",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   throw std::runtime_error("streaming crash");
                 }});
  router.setPath(http::Method::GET, "/stream-boom2",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   throw 42;  // NOLINT
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-boom"));
  loop.request(3, MakeGetHeaders("/stream-boom2"));

  EXPECT_EQ(loop.status(1), "500");
  EXPECT_EQ(loop.status(3), "500");
  EXPECT_TRUE(std::ranges::all_of(loop.clientData, [](const DataEvent& ev) { return ev.data.empty(); }));
}

TEST(Http2ProtocolHandler, StreamingHandlerExceptionAfterBodyResetsStream) {
  Router router;
  router.setPath(http::Method::GET, "/stream-partial",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCodeOK);
                   writer.writeBody(std::string(64UL * 1024UL, 'x'));
                   throw std::runtime_error("failure in the middle of the body");
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-partial"));

  // The 200 was sent with part of the body: the stream is reset, so the client knows the response is incomplete.
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_TRUE(std::ranges::none_of(loop.clientData, [](const DataEvent& ev) { return ev.endStream; }));
  EXPECT_EQ(loop.lastStreamReset(), StreamReset(1U, ErrorCode::InternalError));
}

#if defined(AERONET_ENABLE_ZSTD) && AERONET_WANT_MALLOC_OVERRIDES
// A streamed response whose compression fails once its head was sent is incomplete: the stream is reset, as when the
// handler throws after the head. The compression fails at the first compressed write, which allocates the zstd
// workspace (megabytes for the default level): the only allocation of the request to fail.
TEST(Http2ProtocolHandler, StreamingCompressionFailureAfterHeadResetsStream) {
  static constexpr std::size_t kMinZstdWorkspaceSize = 1UL << 20U;
  bool writerFailed = false;
  Router router;
  router.setPath(http::Method::GET, "/stream-zstd",
                 StreamingHandler{[&writerFailed](const HttpRequestView&, HttpResponseWriter& writer) {
                   test::FailReallocsOfAtLeast(kMinZstdWorkspaceSize);
                   const bool written = writer.writeBody(std::string(2048, 'z'));
                   test::ResetToSysRealloc();
                   writerFailed = !written && writer.failed();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-zstd", {{"accept-encoding", "zstd"}}));

  EXPECT_TRUE(writerFailed);
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "content-encoding"), "zstd");
  EXPECT_TRUE(std::ranges::none_of(loop.clientData, [](const DataEvent& ev) { return ev.endStream; }));
  EXPECT_EQ(loop.lastStreamReset(), StreamReset(1U, ErrorCode::InternalError));
}
#endif

#if AERONET_WANT_MALLOC_OVERRIDES
// The handler returns without ending its response, whose end then fails to allocate memory. Whatever the allocation,
// the client gets a whole response or a reset, and the connection goes on. If a frame was interrupted, the connection
// fails instead: the exception reaches the server, which discards its output and closes it.
TEST(Http2ProtocolHandler, StreamingResponseEndThrowingNeverCorruptsTheConnection) {
  static constexpr int kMaxAllocations = 12;
  int nbSuccessfulAllocations = 0;
  bool failReallocs = false;
  Router router;
  router.setPath(http::Method::GET, "/stream",
                 StreamingHandler{[&](const HttpRequestView& req, HttpResponseWriter& writer) {
                   writer.headerAddLine("x-header", std::string(300, 'h'));
                   if (req.hasQueryParam("trailer")) {
                     EXPECT_TRUE(writer.writeBody("body"));
                     writer.trailerAddLine("x-trailer", std::string(5000, 't'));
                   }
                   if (failReallocs) {
                     test::FailNextRealloc(nbSuccessfulAllocations, 1);
                   } else {
                     test::FailNextMalloc(nbSuccessfulAllocations, 1);
                   }
                 }});
  router.setPath(http::Method::GET, "/next", [](const HttpRequestView&) { return HttpResponse("next"); });

  int nbFailedConnections = 0;
  for (const std::string_view path : {"/stream", "/stream?trailer=1"}) {
    for (const bool reallocs : {false, true}) {
      failReallocs = reallocs;
      for (nbSuccessfulAllocations = 0; nbSuccessfulAllocations < kMaxAllocations; ++nbSuccessfulAllocations) {
        SCOPED_TRACE(std::string(path) + (reallocs ? " realloc " : " malloc ") +
                     std::to_string(nbSuccessfulAllocations));
        Http2ProtocolLoopback loop(router);
        loop.connect();
        loop.sendHeaders(1, MakeGetHeaders(path));
        bool connectionFailed = false;
        try {
          loop.pumpClientToServer();
        } catch (const std::exception&) {
          connectionFailed = true;
        }
        test::ResetToSysMalloc();
        test::ResetToSysRealloc();
        if (connectionFailed) {
          ++nbFailedConnections;
          continue;
        }
        loop.pumpServerToClient();
        EXPECT_TRUE(loop.status(1) == "200" || loop.status(1) == "500" || loop.lastStreamReset().first == 1U);
        EXPECT_EQ(loop.client.activeStreamCount(), 0U);
        loop.request(3, MakeGetHeaders("/next"));
        EXPECT_EQ(loop.status(3), "200");
        EXPECT_EQ(loop.receivedData(3), "next");
      }
    }
  }
  EXPECT_GT(nbFailedConnections, 0);
}

#ifdef AERONET_ENABLE_ZSTD
// Same once the head is sent: the response is incomplete, its stream is reset. The end of the zstd stream needs a
// larger buffer than its first bytes.
TEST(Http2ProtocolHandler, StreamingResponseEndThrowingAfterHeadResetsStream) {
  static constexpr std::size_t kMinFailedSize = 64UL << 10U;
  Router router;
  router.setPath(http::Method::GET, "/after-head",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   EXPECT_TRUE(writer.writeBody(std::string(2048, 'z')));
                   test::FailMallocsOfAtLeast(kMinFailedSize);
                   test::FailReallocsOfAtLeast(kMinFailedSize);
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.sendHeaders(1, MakeGetHeaders("/after-head", {{"accept-encoding", "zstd"}}));
  EXPECT_NO_THROW(loop.pumpClientToServer());
  test::ResetToSysMalloc();
  test::ResetToSysRealloc();
  loop.pumpServerToClient();

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_TRUE(std::ranges::none_of(loop.clientData, [](const DataEvent& ev) { return ev.endStream; }));
  EXPECT_EQ(loop.lastStreamReset(), StreamReset(1U, ErrorCode::InternalError));
}
#endif
#endif

TEST(Http2ProtocolHandler, StreamingHandlerRstDuringDeferredSendCleansUp) {
  Router router;
  // A body much larger than the 65535 bytes of the flow-control window, to force deferred sends.
  router.setPath(http::Method::GET, "/stream-deferred-rst",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   const std::string chunk(16384, 'R');
                   for (int idx = 0; idx < 8; ++idx) {
                     writer.writeBody(chunk);
                   }
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/stream-deferred-rst"));
  loop.pumpClientToServer();  // the handler runs, its data is deferred

  // The client resets the stream before all the data is sent: the stream and its deferred data are released.
  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();
  EXPECT_TRUE(loop.streamResets.empty() || loop.streamResets.back().first == 1);

  loop.pumpServerToClient();
  loop.pumpClientToServer();
}

// ============== Routes: CORS, middleware, HTTP/2 disabled ==============

TEST(Http2ProtocolHandler, StreamingHandlerCorsRejectionReturns403) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://trusted.example.com");
  router
      .setPath(http::Method::POST, "/stream-cors",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("should not reach here");
                 writer.end();
               }})
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeRequestHeaders("POST", "/stream-cors", {{"origin", "https://evil.example.com"}}));

  EXPECT_EQ(loop.status(1), "403");
}

// For HTTP/2 streaming handlers, CORS response headers are not applied to the streamed response (a known limitation):
// the allowed origin is not blocked.
TEST(Http2ProtocolHandler, StreamingHandlerWithCorsApplied) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://stream-allowed.example.com");
  router
      .setPath(http::Method::GET, "/stream-cors-ok",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("cors-data");
                 writer.end();
               }})
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-cors-ok", {{"origin", "https://stream-allowed.example.com"}}));

  EXPECT_EQ(loop.status(1), "200");
}

TEST(Http2ProtocolHandler, StreamingHandlerRequestMiddlewareShortCircuit) {
  Router router;
  bool handlerCalled = false;
  router.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(401)); });
  router.setPath(http::Method::GET, "/stream-mw",
                 StreamingHandler{[&handlerCalled](const HttpRequestView&, HttpResponseWriter& writer) {
                   handlerCalled = true;
                   writer.status(http::StatusCode{200});
                   writer.writeBody("ok");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-mw"));

  EXPECT_FALSE(handlerCalled);
  EXPECT_EQ(loop.status(1), "401");
}

// The response of a per-route middleware short-circuiting the handler keeps the CORS headers of its route.
TEST(Http2ProtocolHandler, StreamingHandlerMiddlewareShortCircuitWithCors) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com");
  router
      .setPath(http::Method::POST, "/stream-cors-mw",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("should not reach");
                 writer.end();
               }})
      .cors(std::move(cors))
      .before([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(403, "denied")); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeRequestHeaders("POST", "/stream-cors-mw", {{"origin", "https://allowed.example.com"}}));

  EXPECT_EQ(loop.status(1), "403");
  EXPECT_EQ(loop.responseField(1, "access-control-allow-origin"), "https://allowed.example.com");
}

TEST(Http2ProtocolHandler, StreamingHandlerWithResponseMiddleware) {
  Router router;
  router
      .setPath(http::Method::GET, "/stream-resp-mw",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("stream-resp-data");
                 writer.end();
               }})
      .after([](const HttpRequestView&, HttpResponse& resp) { resp.header("x-stream-mw", "applied"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-resp-mw"));

  EXPECT_EQ(loop.status(1), "200");
}

TEST(Http2ProtocolHandler, StreamingHandlerHttp2DisableReturns404) {
  Router router;
  router
      .setPath(http::Method::GET, "/h1only-stream",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("data");
                 writer.end();
               }})
      .http2Enable(PathEntryConfig::Http2Enable::Disable);

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/h1only-stream"));

  EXPECT_EQ(loop.status(1), "404");
}

TEST(Http2ProtocolHandler, StreamingHandlerRejectsIdentityForbiddenWithNoAlternative) {
  Router router;
  router.setPath(http::Method::GET, "/stream-enc",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("data");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.compression.preferredFormats.clear();
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-enc", {{"accept-encoding", "hypothetical-encoding, identity;q=0"}}));

  EXPECT_EQ(loop.status(1), "406");
}

// ============== Files ==============

// The file of a streamed response is sent with its HEADERS (as for a buffered response), as far as the flow-control
// windows allow: a write of the server output delivers the whole response. The rest of a larger file follows the
// WINDOW_UPDATE frames of the client.
TEST(Http2ProtocolHandler, StreamingHandlerFileIsSentWithItsHeaders) {
  test::ScopedTempDir tmpDir;
  const std::string smallContent(2048, 'D');
  test::ScopedTempFile smallFile(tmpDir, smallContent);
  std::string largeContent(200UL << 10U, 'L');
  largeContent.back() = 'E';
  test::ScopedTempFile largeFile(tmpDir, largeContent);

  Router router;
  const auto smallPath = smallFile.filePath().string();
  const auto largePath = largeFile.filePath().string();
  router.setPath(http::Method::GET, "/small",
                 StreamingHandler{[&smallPath](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.file(File(smallPath), "text/plain");
                   writer.end();
                 }});
  router.setPath(http::Method::GET, "/large",
                 StreamingHandler{[&largePath](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.file(File(largePath), "text/plain");
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/small"));
  loop.pumpClientToServer();
  loop.writeServerOutputOnce();

  ASSERT_EQ(loop.clientHeaders.size(), 1U);
  EXPECT_EQ(loop.status(1), "200");
  // Only the file Content-Type, not the writer placeholder.
  EXPECT_EQ(loop.responseField(1, "content-type"), "text/plain");
  EXPECT_FALSE(loop.clientHeaders[0].endStream);
  EXPECT_EQ(loop.receivedData(1), smallContent);
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);

  loop.sendHeaders(3, MakeGetHeaders("/large"));
  loop.pumpClientToServer();
  loop.writeServerOutputOnce();
  // The stream window of the client (65,535 bytes) is used up with the HEADERS.
  EXPECT_EQ(loop.receivedData(3).size(), kDefaultInitialWindowSize);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);
  for (int round = 0; round < 16 && loop.receivedData(3).size() < largeContent.size(); ++round) {
    loop.roundTrip();
  }
  EXPECT_EQ(loop.receivedData(3), largeContent);
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// A file that shrinks after the size of its response was announced cannot complete it: its stream is reset (a response
// shorter than its content-length is malformed, RFC 9113 §8.1.1), recorded as a 500 with the body bytes sent before,
// and the connection keeps serving.
TEST(Http2ProtocolHandler, StreamingHandlerFileTruncatedAfterItsSizeWasReadResetsTheStream) {
  for (const std::size_t truncatedSize : {std::size_t{0}, std::size_t{1000}}) {
    SCOPED_TRACE(truncatedSize);
    test::ScopedTempDir tmpDir;
    test::ScopedTempFile tmpFile(tmpDir, std::string(4096, 'T'));

    Router router;
    const std::filesystem::path& filePath = tmpFile.filePath();
    router.setPath(http::Method::GET, "/truncated",
                   StreamingHandler{[&filePath, truncatedSize](const HttpRequestView&, HttpResponseWriter& writer) {
                     writer.file(File(filePath.string()), "text/plain");
                     std::filesystem::resize_file(filePath, truncatedSize);
                     writer.end();
                   }});
    router.setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });

    Http2ProtocolLoopback loop(router);
    http::StatusCode recordedStatus{};
    std::size_t recordedBytesOut = 1;
    loop.ctx.callbacks.metrics = [&](const RequestMetrics& metrics) {
      recordedStatus = metrics.status;
      recordedBytesOut = metrics.bytesOut;
    };
    loop.connect();

    loop.request(1, MakeGetHeaders("/truncated"));
    EXPECT_EQ(loop.streamResets, (StreamResets{{1U, ErrorCode::InternalError}}));
    EXPECT_EQ(loop.receivedData(1).size(), truncatedSize);
    EXPECT_EQ(recordedStatus, http::StatusCodeInternalServerError);
    EXPECT_EQ(recordedBytesOut, truncatedSize);

    loop.request(3, MakeGetHeaders("/ping"));
    EXPECT_EQ(loop.receivedData(3), "pong");
    EXPECT_EQ(recordedStatus, http::StatusCodeOK);
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  }
}

// A HEAD request of a file, an empty file and an empty slice of a file have no DATA to carry END_STREAM: the HEADERS
// end the stream. More streams than the concurrency limit are answered, one after the other.
TEST(Http2ProtocolHandler, StreamingHandlerFileWithoutBodyEndsTheStreamOnItsHeaders) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent(2048, 'D');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  test::ScopedTempFile emptyFile(tmpDir, std::string_view{});

  Router router;
  const auto filePath = tmpFile.filePath().string();
  const auto emptyFilePath = emptyFile.filePath().string();
  router.setPath(http::Method::GET, "/file",
                 StreamingHandler{[&filePath](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.file(File(filePath), "text/plain");
                   writer.end();
                 }});
  router.setPath(http::Method::GET, "/empty-file",
                 StreamingHandler{[&emptyFilePath](const HttpRequestView&, HttpResponseWriter& writer) {
                   // Ended by the protocol handler.
                   writer.file(File(emptyFilePath), "text/plain");
                 }});
  router.setPath(http::Method::GET, "/empty-slice",
                 StreamingHandler{[&filePath, &fileContent](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.file(File(filePath), fileContent.size(), 0, "text/plain");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct Case {
    std::string_view method;
    std::string_view path;
    std::string_view contentLength;
  };
  static constexpr Case kCases[]{
      Case{"HEAD", "/file", "2048"},
      Case{"GET", "/empty-file", "0"},
      Case{"HEAD", "/empty-file", "0"},
      Case{"GET", "/empty-slice", "0"},
  };
  const uint32_t nbStreams = loop.serverConfig.http2.maxConcurrentStreams + 10U;
  for (uint32_t idx = 0; idx < nbStreams; ++idx) {
    const Case& testCase = kCases[idx % std::size(kCases)];
    const uint32_t streamId = (2U * idx) + 1U;
    loop.request(streamId, MakeRequestHeaders(testCase.method, testCase.path));

    ASSERT_FALSE(loop.clientHeaders.empty());
    const HeaderEvent& response = loop.clientHeaders.back();
    ASSERT_EQ(response.streamId, streamId) << testCase.method << ' ' << testCase.path;
    EXPECT_EQ(GetHeaderValue(response, ":status"), "200");
    EXPECT_EQ(GetHeaderValue(response, "content-length"), testCase.contentLength);
    EXPECT_TRUE(response.endStream) << testCase.method << ' ' << testCase.path;
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U) << testCase.method << ' ' << testCase.path;
  }
  EXPECT_TRUE(loop.clientData.empty());
  EXPECT_EQ(loop.clientHeaders.size(), nbStreams);
}

// ============== Bodies and trailers ==============

TEST(Http2ProtocolHandler, OutputWrittenFlushesRemainingPendingStreamingSends) {
  Router router;
  // Enough data to require deferred flushing.
  router.setPath(http::Method::GET, "/stream-large",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   const std::string chunk(8192, 'E');
                   for (int idx = 0; idx < 8; ++idx) {
                     writer.writeBody(chunk);
                   }
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/stream-large"));
  loop.pumpClientToServer();
  // The server may have pending output waiting for flow-control credit.
  for (int round = 0; round < 10; ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  EXPECT_EQ(loop.receivedData(1).size(), 8U * 8192U);
}

// The output written while a streaming handler runs (its writes flush it) does not resume the pending sends of the
// other streams: they would close streams, and use the credit and the output limits of the connection, under the
// handler. They resume once it returned.
TEST(Http2ProtocolHandler, OutputWrittenByAStreamingHandlerResumesTheOtherStreamsAfterIt) {
  static constexpr uint32_t kMaxOutboundBufferBytes = 64U << 10U;
  // Larger than what is read ahead of the socket (half of the limit): the end of the file waits for the output.
  const std::string content = MakePatternedBody((kMaxOutboundBufferBytes / 2U) + 1000U);
  const test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  Router router;
  SetFileRoute(router, "/file", file.filePath().string());
  Http2ProtocolLoopback* pLoop = nullptr;
  bool handlerRan = false;
  router.setPath(http::Method::GET, "/stream",
                 StreamingHandler{[&](const HttpRequestView&, HttpResponseWriter& writer) {
                   EXPECT_TRUE(writer.writeBody("first "));
                   pLoop->writeServerOutputOnce();
                   // The end of the file is not sent yet, although nothing else waits for the output.
                   EXPECT_EQ(pLoop->handler.pendingOutputSize(), 0U);
                   EXPECT_LT(pLoop->receivedData(1).size(), content.size());
                   EXPECT_EQ(pLoop->receivedData(3), "first ");
                   EXPECT_TRUE(writer.writeBody("last"));
                   handlerRan = true;
                 }});

  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes, 1U << 20U);
  pLoop = &loop;
  loop.connect();
  loop.client.sendWindowUpdate(0, 1U << 20U);
  loop.sendHeaders(1, MakeGetHeaders("/file"));
  loop.sendHeaders(3, MakeGetHeaders("/stream"));
  loop.roundTrip();

  EXPECT_TRUE(handlerRan);
  EXPECT_EQ(loop.receivedData(1), content);
  EXPECT_EQ(loop.receivedData(3), "first last");
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, StreamingHandlerWithTrailersViaWriter) {
  Router router;
  router.setPath(http::Method::GET, "/stream-trailers",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("streamed-data");
                   writer.trailerAddLine("x-trailer-hash", "deadbeef");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-trailers"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.receivedData(1), "streamed-data");
  ASSERT_GE(loop.clientHeaders.size(), 2U);
  const HeaderEvent& trailerFrame = loop.clientHeaders.back();
  EXPECT_TRUE(trailerFrame.endStream);
  EXPECT_TRUE(HasHeader(trailerFrame, "x-trailer-hash", "deadbeef"));
}

// Data and trailers waiting for flow-control credit are sent once it is granted.
TEST(Http2ProtocolHandler, StreamingHandlerLargeDataWithTrailersDeferred) {
  Router router;
  router.setPath(http::Method::GET, "/stream-large-trailers",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   const std::string chunk(8192, 'G');
                   for (int idx = 0; idx < 10; ++idx) {
                     writer.writeBody(chunk);
                   }
                   writer.trailerAddLine("x-total", "81920");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/stream-large-trailers"));
  loop.pumpClientToServer();
  for (int round = 0; round < 20; ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.receivedData(1).size(), 10U * 8192U);
  ASSERT_GE(loop.clientHeaders.size(), 2U);
  const HeaderEvent& trailerFrame = loop.clientHeaders.back();
  EXPECT_TRUE(trailerFrame.endStream);
  EXPECT_TRUE(HasHeader(trailerFrame, "x-total", "81920"));
}

// A HEAD request reaches the GET handler: its writeBody() sends nothing.
TEST(Http2ProtocolHandler, StreamingHandlerHeadRequestEmitsEndStream) {
  Router router;
  router.setPath(http::Method::GET, "/stream-head",
                 StreamingHandler{[](const HttpRequestView& req, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.contentType("text/plain");
                   writer.writeBody("invisible body data");
                   writer.end();
                   EXPECT_EQ(req.method(), http::Method::HEAD);
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeRequestHeaders("HEAD", "/stream-head"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_TRUE(loop.receivedData(1).empty());
}

TEST(Http2ProtocolHandler, StreamingHandlerHeadRequestSendsNoBody) {
  Router router;
  bool handlerCalled = false;
  router.setPath(http::Method::HEAD, "/stream-head",
                 StreamingHandler{[&handlerCalled](const HttpRequestView&, HttpResponseWriter& writer) {
                   handlerCalled = true;
                   writer.status(http::StatusCode{200});
                   writer.writeBody("should be suppressed for HEAD");
                   writer.end();
                 }});
  router.setPath(http::Method::GET, "/stream-head",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("data");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeRequestHeaders("HEAD", "/stream-head"));

  EXPECT_TRUE(handlerCalled);
  EXPECT_EQ(loop.status(1), "200");
}

// The head of the response is already sent: these calls are ignored.
TEST(Http2ProtocolHandler, StreamingHandlerContentLengthAfterHeadersSentIgnored) {
  Router router;
  router.setPath(http::Method::GET, "/stream-late-cl",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("first");
                   writer.contentLength(999);
                   writer.status(http::StatusCode{201});
                   writer.headerAddLine("x-late", "too-late");
                   writer.header("x-override", "too-late");
                   writer.contentType("text/html");
                   writer.reason("Late reason");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-late-cl"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "x-late"), "");
}

// A second end(), and a writeBody() after end(), are ignored.
TEST(Http2ProtocolHandler, StreamingHandlerDoubleEndIsNoOp) {
  Router router;
  router.setPath(http::Method::GET, "/stream-double-end",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("data");
                   writer.end();
                   writer.end();
                   writer.writeBody("after-end");
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-double-end"));

  EXPECT_EQ(loop.status(1), "200");
  const std::string received = loop.receivedData(1);
  EXPECT_TRUE(received.contains("data"));
  EXPECT_FALSE(received.contains("after-end"));
}

TEST(Http2ProtocolHandler, StreamingHandlerEmptyWriteIsNoOp) {
  Router router;
  router.setPath(http::Method::GET, "/stream-empty-write",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("");
                   writer.writeBody("real data");
                   writer.writeBody("");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-empty-write"));

  EXPECT_EQ(loop.status(1), "200");
}

// ============== Compression ==============

// A body above the minimum size of compression (1024 bytes by default) is compressed.
TEST(Http2ProtocolHandler, StreamingHandlerCompressedAboveThreshold) {
  Router router;
  router.setPath(http::Method::GET, "/stream-compress",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.contentType("text/plain");
                   writer.writeBody(std::string(2048, 'A'));
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-compress", {{"accept-encoding", "gzip"}}));

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(loop.status(1), "200");
  const std::size_t totalReceived = loop.receivedData(1).size();
  EXPECT_GT(totalReceived, 0U);
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_EQ(loop.responseField(1, "content-encoding"), "gzip");
  EXPECT_TRUE(HasHeader(loop.clientHeaders[0], "vary", "accept-encoding"));
  EXPECT_LT(totalReceived, 2048U);
#else
  EXPECT_EQ(loop.responseField(1, "content-encoding"), "");
  EXPECT_FALSE(HasHeader(loop.clientHeaders[0], "vary", "accept-encoding"));
  EXPECT_EQ(totalReceived, 2048U);
#endif
}

// Below the minimum size, compression stays inactive: the buffered body is sent as identity by end().
TEST(Http2ProtocolHandler, StreamingHandlerCompressedBelowThresholdFallsBackToIdentity) {
  Router router;
  router.setPath(http::Method::GET, "/stream-compress-small",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.contentType("text/plain");
                   writer.writeBody("small body data");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-compress-small", {{"accept-encoding", "gzip"}}));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "content-encoding"), "");
  EXPECT_TRUE(loop.receivedData(1).contains("small body data"));
}

// The first writes accumulate up to the minimum size (1024 bytes), whose crossing activates the encoder: the large
// write that follows is compressed inline.
TEST(Http2ProtocolHandler, StreamingHandlerCompressedMultiChunkAboveThreshold) {
  Router router;
  router.setPath(http::Method::GET, "/stream-compress-multi",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.contentType("text/plain");
                   writer.writeBody(std::string(512, 'B'));
                   writer.writeBody(std::string(512, 'C'));
                   writer.writeBody(std::string(32768, 'D'));
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream-compress-multi", {{"accept-encoding", "gzip"}}));

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(loop.status(1), "200");
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_EQ(loop.responseField(1, "content-encoding"), "gzip");
  EXPECT_TRUE(HasHeader(loop.clientHeaders[0], "vary", "accept-encoding"));
#else
  EXPECT_EQ(loop.responseField(1, "content-encoding"), "");
  EXPECT_FALSE(HasHeader(loop.clientHeaders[0], "vary", "accept-encoding"));
#endif
}

}  // namespace aeronet::http2
