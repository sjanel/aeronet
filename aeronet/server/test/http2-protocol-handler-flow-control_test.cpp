// Http2ProtocolHandler: the output of the responses - the limits of the pending output, the flow-control windows, the
// response bodies sent from their storage and the files read ahead of the socket.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/chunk-buffer-pool.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/vector.hpp"
#include "http2-protocol-loopback.hpp"

#ifdef AERONET_LINUX
#include <sys/socket.h>

#include "aeronet/base-fd.hpp"
#include "aeronet/endian.hpp"
#include "aeronet/file-loader-test-support.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"

#define AERONET_WANT_SENDFILE_PREAD_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

namespace aeronet::http2 {
namespace {

// Number of pending output bytes of the handler read from 'storage' itself (not from a copy of it).
[[nodiscard]] std::size_t PendingBytesReadFrom(const Http2ProtocolHandler& handler, std::string_view storage) {
  StringViewBuffer fragments;
  handler.getPendingOutputFragments(fragments);
  const auto storageBeg = reinterpret_cast<std::uintptr_t>(storage.data());
  const auto storageEnd = storageBeg + storage.size();
  std::size_t nbBytes = 0;
  for (const std::string_view fragment : fragments) {
    const auto fragmentBeg = reinterpret_cast<std::uintptr_t>(fragment.data());
    if (storageBeg <= fragmentBeg && fragmentBeg + fragment.size() <= storageEnd) {
      nbBytes += fragment.size();
    }
  }
  return nbBytes;
}

}  // namespace

// ============== Limits of the pending output ==============

TEST(Http2ProtocolHandler, FixedResponseOverPerStreamPendingLimitReturnsServiceUnavailable) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, std::string(4096, 'x')); });

  Http2ProtocolLoopback loop(router, 64UL * 1024UL, 1024U, 512U);
  loop.connect();
  loop.request(1, MakeGetHeaders("/large"));

  EXPECT_EQ(loop.status(1), "503");
}

TEST(Http2ProtocolHandler, HeaderOnlyResponseOverConnectionLimitReturnsServiceUnavailable) {
  Router router;
  router.setDefault([](const HttpRequestView&) {
    HttpResponse response(http::StatusCodeOK);
    response.headerAddLine("x-large", std::string(2048, 'h'));
    return response;
  });

  Http2ProtocolLoopback loop(router, 1024U);
  loop.connect();
  loop.request(1, MakeGetHeaders("/large-header"));

  EXPECT_EQ(loop.status(1), "503");
}

// The 503 replacing a response over the pending-output limits is the status that the metrics record, and it keeps the
// CORS headers of its route, without which the page that sent the request could not read it.
TEST(Http2ProtocolHandler, ServiceUnavailableAtPendingLimitIsRecordedWithItsCorsHeaders) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com");
  router
      .setPath(http::Method::GET, "/large",
               [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, std::string(4096, 'x')); })
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router, 64UL * 1024UL, 1024U, 512U);
  http::StatusCode recordedStatus{};
  std::size_t recordedBytesOut = 1;
  loop.ctx.callbacks.metrics = [&](const RequestMetrics& metrics) {
    recordedStatus = metrics.status;
    recordedBytesOut = metrics.bytesOut;
  };
  loop.connect();
  loop.request(1, MakeGetHeaders("/large", {{"origin", "https://allowed.example.com"}}));

  EXPECT_EQ(loop.status(1), "503");
  EXPECT_EQ(loop.responseField(1, "access-control-allow-origin"), "https://allowed.example.com");
  EXPECT_EQ(recordedStatus, http::StatusCodeServiceUnavailable);
  EXPECT_EQ(recordedBytesOut, 0U);  // not the size of the response replaced
}

// A response is recorded when its handler returns: the metrics count its whole body, also the part that waits for the
// credit of the client.
TEST(Http2ProtocolHandler, MetricsCountTheBodyBytesWaitingForCredit) {
  static constexpr uint32_t kWindowSize = 1000;
  const std::string body = MakePatternedBody(6000);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile(tmpDir, body);
  const std::string filePath = tmpFile.filePath().string();
  Router router;
  router.setPath(http::Method::GET, "/buffered", [&](const HttpRequestView& req) { return req.makeResponse(body); });
  router.setPath(http::Method::GET, "/file",
                 [&](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK).file(File(filePath)); });
  router.setPath(http::Method::GET, "/streamed",
                 StreamingHandler{[&](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.writeBody(body);
                   writer.end();
                 }});
  router.setPath(http::Method::GET, "/streamed-file",
                 StreamingHandler{[&](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.file(File(filePath));
                   writer.end();
                 }});
  for (const std::string_view target : {"/buffered", "/file", "/streamed", "/streamed-file"}) {
    SCOPED_TRACE(target);
    Http2ProtocolLoopback loop(router, 64U << 10U, Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
    vector<std::size_t> recorded;
    loop.ctx.callbacks.metrics = [&recorded](const RequestMetrics& metrics) { recorded.push_back(metrics.bytesOut); };
    loop.connect();
    loop.request(1, MakeGetHeaders(target));
    EXPECT_EQ(loop.receivedData(1).size(), kWindowSize);
    EXPECT_EQ(recorded, vector<std::size_t>{body.size()});

    for (int round = 0; round < 64 && loop.receivedData(1).size() < body.size(); ++round) {
      loop.roundTrip();
    }
    EXPECT_EQ(loop.receivedData(1), body);
    EXPECT_EQ(recorded.size(), 1U);
  }
}

// Responses to requests received together, which exceed the output limit of the connection only once added up, are all
// sent: each time the output reaches the limit, the requests behind wait until it is written. The one that did not fit
// in what the previous ones left was answered 503, however fast the client reads.
TEST(Http2ProtocolHandler, ResponsesExceedingTheConnectionLimitTogetherAreAllSent) {
  static constexpr uint32_t kConnectionLimit = 4096;
  // Two responses per write of the output: the second one does not fit in what the first one leaves.
  static constexpr std::size_t kBodySize = 3000;
  static constexpr int kNbRequests = 5;
  const std::string body = MakePatternedBody(kBodySize);
  int nbHandlerCalls = 0;
  Router router;
  router.setDefault([&](const HttpRequestView& req) {
    ++nbHandlerCalls;
    return req.makeResponse(body);
  });

  Http2ProtocolLoopback loop(router, kConnectionLimit);
  loop.connect();
  for (int requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    loop.sendHeaders(1U + (2U * static_cast<uint32_t>(requestPos)), MakeGetHeaders("/body"));
  }
  const auto requests = DrainPendingOutput(loop.client);

  std::span<const std::byte> input(requests);
  for (const int nbExpectedCalls : {2, 4, kNbRequests}) {
    std::size_t nbConsumed = 0;
    do {
      nbConsumed = loop.handler.processInput(input).bytesConsumed;
      input = input.subspan(nbConsumed);
    } while (nbConsumed != 0);
    EXPECT_EQ(nbHandlerCalls, nbExpectedCalls);
    EXPECT_LT(loop.handler.pendingOutputSize(), 2U * kConnectionLimit);
    loop.pumpServerToClient();
  }

  EXPECT_TRUE(input.empty());
  EXPECT_TRUE(loop.streamResets.empty());
  for (int requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    const uint32_t streamId = 1U + (2U * static_cast<uint32_t>(requestPos));
    EXPECT_EQ(loop.status(streamId), "200") << streamId;
    EXPECT_EQ(loop.receivedData(streamId), body) << streamId;
  }
}

// The bytes waiting for the credit of the client are not written as it reads, and the input, which brings this credit,
// goes on: a response must fit in what they leave of the output limit.
TEST(Http2ProtocolHandler, ResponseMustFitTheConnectionLimitWhileAnotherOneWaitsForCredit) {
  static constexpr uint32_t kConnectionLimit = 8192;
  static constexpr uint32_t kWindowSize = 1000;
  const std::string body = MakePatternedBody(6000);
  Router router;
  router.setPath(http::Method::GET, "/body", [&](const HttpRequestView& req) { return req.makeResponse(body); });
  router.setPath(http::Method::GET, "/headers", [](const HttpRequestView& req) {
    HttpResponse response = req.makeResponse(http::StatusCodeOK);
    response.headerAddLine("x-large", std::string(4000, 'h'));
    return response;
  });

  Http2ProtocolLoopback loop(router, kConnectionLimit, Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
  loop.connect();
  loop.request(1, MakeGetHeaders("/body"));
  ASSERT_EQ(loop.receivedData(1).size(), kWindowSize);
  ASSERT_FALSE(loop.handler.hasPendingOutput());

  loop.request(3, MakeGetHeaders("/headers"));
  EXPECT_EQ(loop.status(3), "503");

  // Each round trip brings the credit of the bytes received.
  for (int round = 0; round < 64 && loop.receivedData(1).size() < body.size(); ++round) {
    loop.roundTrip();
  }
  EXPECT_EQ(loop.receivedData(1), body);

  loop.request(5, MakeGetHeaders("/headers"));
  EXPECT_EQ(loop.status(5), "200");
}

TEST(Http2ProtocolHandler, StreamingHeadersOverConnectionLimitResetStream) {
  Router router;
  router.setPath(http::Method::GET, "/stream-header-limit",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.headerAddLine("x-large", std::string(2048, 'h'));
                   writer.end();
                 }});

  static constexpr std::size_t kConnectionLimit = 1024;
  Http2ProtocolLoopback loop(router, kConnectionLimit);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/stream-header-limit"));
  loop.pumpClientToServer();
  EXPECT_LE(loop.handler.pendingOutputSize(), kConnectionLimit);

  loop.pumpServerToClient();
  EXPECT_EQ(loop.lastStreamReset(), StreamReset(1U, ErrorCode::EnhanceYourCalm));
}

// The reset response is recorded as a 500, not as the status of its head, with the only body byte sent.
TEST(Http2ProtocolHandler, StreamingResponseStopsRetainingAtPendingLimit) {
  Router router;
  router.setPath(http::Method::GET, "/stream-limit",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCodeNotFound);
                   const std::string chunk(800, 's');
                   EXPECT_TRUE(writer.writeBody(chunk));
                   EXPECT_FALSE(writer.writeBody(chunk));
                 }});

  static constexpr std::size_t kConnectionLimit = 2048;
  Http2ProtocolLoopback loop(router, kConnectionLimit, 1024U, 1U);
  http::StatusCode recordedStatus{};
  std::size_t recordedBytesOut = 0;
  loop.ctx.callbacks.metrics = [&](const RequestMetrics& metrics) {
    recordedStatus = metrics.status;
    recordedBytesOut = metrics.bytesOut;
  };
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/stream-limit"));
  loop.pumpClientToServer();
  EXPECT_LE(loop.handler.pendingOutputSize(), kConnectionLimit);

  loop.pumpServerToClient();
  EXPECT_EQ(loop.lastStreamReset(), StreamReset(1U, ErrorCode::EnhanceYourCalm));
  EXPECT_EQ(recordedStatus, http::StatusCodeInternalServerError);
  EXPECT_EQ(loop.receivedData(1).size(), 1U);
  EXPECT_EQ(recordedBytesOut, 1U);
}

// A write above the credit of the client sends what the credit allows at once: only the rest waits for more, and counts
// toward maxStreamPendingBytes.
TEST(Http2ProtocolHandler, StreamingWriteKeepsOnlyWhatExceedsTheCredit) {
  static constexpr uint32_t kWindowSize = 4096;
  static constexpr uint32_t kMaxStreamPendingBytes = 1024;
  const std::string body = MakePatternedBody(kWindowSize + kMaxStreamPendingBytes);
  Router router;
  router.setPath(http::Method::GET, "/stream",
                 StreamingHandler{[&body](const HttpRequestView&, HttpResponseWriter& writer) {
                   EXPECT_TRUE(writer.writeBody(body));
                   EXPECT_FALSE(writer.failed());
                 }});

  Http2ProtocolLoopback loop(router, 64U << 10U, kMaxStreamPendingBytes, kWindowSize);
  loop.connect();
  loop.request(1, MakeGetHeaders("/stream"));
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.receivedData(1), std::string_view(body).substr(0, kWindowSize));

  loop.roundTrip();  // the WINDOW_UPDATE of the client, then the rest
  EXPECT_EQ(loop.receivedData(1), body);
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, SlowReaderOutputPlateausAndLeavesInputUnconsumed) {
  Router router;
  router.setDefault(
      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, std::string(900, 'p')); });

  static constexpr std::size_t kConnectionLimit = 4096;
  Http2ProtocolLoopback loop(router, kConnectionLimit, kConnectionLimit, 4096U);
  loop.connect();

  const RawChars headers = MakeGetHeaders("/plateau");
  for (uint32_t streamId = 1; streamId < 200; streamId += 2) {
    loop.sendHeaders(streamId, headers);
  }
  const auto requests = DrainPendingOutput(loop.client);
  ASSERT_FALSE(requests.empty());

  const auto first = loop.handler.processInput(requests);
  EXPECT_GT(first.bytesConsumed, 0U);
  EXPECT_LT(first.bytesConsumed, requests.size());
  EXPECT_GE(loop.handler.pendingOutputSize(), kConnectionLimit);
  EXPECT_LE(loop.handler.pendingOutputSize(), kConnectionLimit + 1024U);

  const std::size_t plateauBytes = loop.handler.pendingOutputSize();
  const auto stalled = loop.handler.processInput(std::span<const std::byte>(requests).subspan(first.bytesConsumed));
  EXPECT_EQ(stalled.bytesConsumed, 0U);
  EXPECT_EQ(loop.handler.pendingOutputSize(), plateauBytes);
}

TEST(Http2ProtocolHandler, NewStreamRejectedAtOutboundHighWaterMark) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, std::string(8000, 'x')); });

  static constexpr uint32_t kMaxOutboundBufferBytes = 20000;
  static constexpr uint32_t kMaxStreamPendingBytes = 1U << 20U;
  static constexpr uint32_t kClientWindow = 0;  // never lets DATA be framed - deferred backlog is permanent
  // Streams never close under kClientWindow == 0 (no END_STREAM is ever sent), so each iteration below
  // consumes one concurrent-stream slot permanently. Give ourselves generous headroom above the ~450 or so
  // streams we actually need, so the client's own concurrent-stream bookkeeping never gets in the way of what
  // we're testing: the server-side outbound-byte high-water mark.
  static constexpr uint32_t kServerMaxConcurrentStreams = 5000;

  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, kMaxStreamPendingBytes, kClientWindow,
                             kServerMaxConcurrentStreams);
  loop.connect();

  // Deliberately never drain server->client output during this loop.
  const RawChars hdrs = MakeGetHeaders("/junk");
  for (uint32_t streamId = 1; streamId < 1201; streamId += 2) {
    loop.sendHeaders(streamId, hdrs);
    loop.pumpClientToServer();
  }

  // Drain everything the server produced in one go and see what the client observed.
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back().second, ErrorCode::RefusedStream);
  EXPECT_TRUE(std::ranges::any_of(loop.clientHeaders,
                                  [](const HeaderEvent& ev) { return GetHeaderValue(ev, ":status") == "503"; }));
}

// ============== Flow-control windows and response bodies ==============

// A body larger than the peer's 65535-byte initial window cannot be handed over in one go: the tail stays parked in the
// stream's pending-send slot and resumes as the peer's WINDOW_UPDATEs arrive.
TEST(Http2ProtocolHandler, BodyLargerThanFlowControlWindowResumesOnWindowUpdate) {
  static constexpr std::size_t kBodySize = 200000;
  const std::string body(kBodySize, 'z');

  Router router;
  router.setPath(http::Method::GET, "/big", [&body](const HttpRequestView&) { return HttpResponse(200, body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/big"));
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);
  loop.pumpServerToClient();

  // Only the first window worth of DATA is out; the handler holds the rest.
  EXPECT_FALSE(loop.handler.hasPendingOutput());
  EXPECT_LT(loop.receivedData(1).size(), kBodySize);

  // Each round trip carries the client's automatic WINDOW_UPDATEs and unblocks the next slice.
  for (int round = 0; round < 64 && loop.receivedData(1).size() < kBodySize; ++round) {
    loop.roundTrip();
  }

  EXPECT_EQ(loop.receivedData(1), body);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  EXPECT_TRUE(loop.lastDataEndsStream());
}

// A client lowering its SETTINGS_INITIAL_WINDOW_SIZE while a response is sent makes the window of the stream negative
// (RFC 9113 §6.9.2): the response waits for enough credit instead of failing the connection, then completes.
TEST(Http2ProtocolHandler, InitialWindowSizeDecreaseDuringResponseWaitsForCredit) {
  static constexpr std::size_t kBodySize = 200000;
  const std::string body = MakePatternedBody(kBodySize);

  Router router;
  router.setPath(http::Method::GET, "/big", [&body](const HttpRequestView&) { return HttpResponse(200, body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/big"));
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);

  // The SETTINGS frame reaches the server before the WINDOW_UPDATEs of the client.
  loop.feedHandler(InitialWindowSizeSettings(0));
  ASSERT_TRUE(loop.handler.connection().isOpen());
  ASSERT_NE(loop.handler.connection().getStream(1), nullptr);
  EXPECT_EQ(loop.handler.connection().getStream(1)->sendWindow(), -static_cast<int32_t>(kDefaultInitialWindowSize));

  // The WINDOW_UPDATEs of the client do not bring the window above 0: nothing more is sent.
  for (int round = 0; round < 4; ++round) {
    loop.roundTrip();
  }
  ASSERT_NE(loop.handler.connection().getStream(1), nullptr);
  EXPECT_LT(loop.handler.connection().getStream(1)->sendWindow(), 0);
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  EXPECT_EQ(loop.client.state(), ConnectionState::Open);

  // Restoring the initial window resumes the response, completed by the next WINDOW_UPDATEs.
  loop.feedHandler(InitialWindowSizeSettings(kDefaultInitialWindowSize));
  for (int round = 0; round < 64 && loop.receivedData(1).size() < kBodySize; ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }
  EXPECT_EQ(loop.receivedData(1), body);
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.client.state(), ConnectionState::Open);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// A captured body is sent from its own storage, like HTTP/1 does: its DATA frames gather their payload from it.
TEST(Http2ProtocolHandler, CapturedBodyIsSentWithoutCopy) {
  const std::string body = MakePatternedBody(40000);  // several frames, within the flow-control windows

  Router router;
  router.setPath(http::Method::GET, "/static",
                 [&body](const HttpRequestView&) { return HttpResponse(200).bodyStatic(body); });
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });
  router.setPath(http::Method::GET, "/vector", [&body](const HttpRequestView&) {
    return HttpResponse(200).body(std::vector<char>(body.begin(), body.end()));
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.client.sendWindowUpdate(0, 1U << 20U);  // room for all the bodies
  loop.pumpClientToServer();

  const std::pair<uint32_t, std::string_view> requests[]{{1U, "/static"}, {3U, "/string"}, {5U, "/vector"}};
  for (const auto& [streamId, path] : requests) {
    loop.sendHeaders(streamId, MakeGetHeaders(path));
    loop.pumpClientToServer();
    if (path == "/static") {
      EXPECT_EQ(PendingBytesReadFrom(loop.handler, body), body.size());
    }
    loop.pumpServerToClient();

    EXPECT_EQ(loop.receivedData(streamId), body) << path;
    EXPECT_TRUE(loop.lastDataEndsStream()) << path;
  }
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// The rest of a captured body exceeding the flow-control windows waits for credit in the storage of the response, not
// in a copy of it, and all its DATA frames are sent from there.
TEST(Http2ProtocolHandler, CapturedBodyLargerThanWindowIsSentFromItsStorage) {
  const std::string body = MakePatternedBody(100000);

  Router router;
  router.setPath(http::Method::GET, "/static",
                 [&body](const HttpRequestView&) { return HttpResponse(200).bodyStatic(body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/static"));
  loop.pumpClientToServer();

  EXPECT_EQ(PendingBytesReadFrom(loop.handler, body), kDefaultInitialWindowSize);
  loop.pumpServerToClient();
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);

  loop.client.sendWindowUpdate(0, static_cast<uint32_t>(body.size()));
  loop.client.sendWindowUpdate(1, static_cast<uint32_t>(body.size()));
  loop.pumpClientToServer();
  EXPECT_EQ(PendingBytesReadFrom(loop.handler, body), body.size() - kDefaultInitialWindowSize);
  loop.pumpServerToClient();

  EXPECT_EQ(loop.receivedData(1), body);
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// The trailers of a captured body live in its storage: they are still encoded correctly once it is handed over to the
// output, or kept for later with the rest of a body exceeding the flow-control windows.
TEST(Http2ProtocolHandler, CapturedBodyWithTrailersSentNowOrLater) {
  const std::string smallBody = MakePatternedBody(20000);
  const std::string largeBody = MakePatternedBody(150000);

  Router router;
  router.setPath(http::Method::GET, "/small", [&smallBody](const HttpRequestView&) {
    return HttpResponse(200, std::string(smallBody)).trailerAddLine("x-checksum", "small");
  });
  router.setPath(http::Method::GET, "/large", [&largeBody](const HttpRequestView&) {
    return HttpResponse(200)
        .body(std::vector<char>(largeBody.begin(), largeBody.end()))
        .trailerAddLine("x-checksum", "large");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  const auto trailerValue = [&loop](uint32_t streamId) {
    for (const HeaderEvent& ev : loop.clientHeaders) {
      if (ev.streamId == streamId && ev.endStream) {
        return GetHeaderValue(ev, "x-checksum");
      }
    }
    return std::string{};
  };

  loop.sendHeaders(1, MakeGetHeaders("/small"));
  loop.sendHeaders(3, MakeGetHeaders("/large"));
  loop.pumpClientToServer();
  for (int round = 0; round < 64 && trailerValue(3).empty(); ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  EXPECT_EQ(loop.receivedData(1), smallBody);
  EXPECT_EQ(trailerValue(1), "small");
  EXPECT_EQ(loop.receivedData(3), largeBody);
  EXPECT_EQ(trailerValue(3), "large");
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// A stream reset while the rest of its captured body waits for credit releases the storage of the response.
TEST(Http2ProtocolHandler, CapturedBodyWaitingForCreditReleasedOnStreamReset) {
  const std::string body = MakePatternedBody(100000);

  Router router;
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/string"));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.client.sendWindowUpdate(0, static_cast<uint32_t>(body.size()));
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  EXPECT_FALSE(loop.handler.hasPendingOutput());
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
}

// The DATA frames queued for the start of a body refer to the storage of the response, which waits for credit with the
// rest: when the response is abandoned before they are written, the output takes this storage over.
TEST(Http2ProtocolHandler, FramesOfAnAbandonedResponseOutliveIt) {
  enum class Abandon : uint8_t { PeerReset, IdleTimeout, ConnectionError };

  // Large enough for its memory to be unmapped once released.
  const std::string body = MakePatternedBody(1UL << 20U);
  Router router;
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });
  router.setPath(http::Method::GET, "/writer", [&body](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody(body);
  });

  for (const Abandon abandon : {Abandon::PeerReset, Abandon::IdleTimeout, Abandon::ConnectionError}) {
    for (const std::string_view path : {"/string", "/writer"}) {
      // Few enough bytes to be copied beside their frame header, or several DATA frames.
      for (const uint32_t window : {uint32_t{1000}, uint32_t{65535}}) {
        SCOPED_TRACE(testing::Message() << path << ", window " << window << ", " << static_cast<int>(abandon));
        Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                                   Http2ProtocolLoopback::kDefaultBufferBytes, window);
        loop.connect();
        loop.sendHeaders(1, MakeGetHeaders(path));
        loop.pumpClientToServer();
        if (path == "/writer") {
          // The first bytes were copied while its handler ran. The next ones, deferred, are sent once the client gives
          // its credit back.
          loop.pumpServerToClient();
          loop.pumpClientToServer();
        }
        const std::size_t firstSentPos = path == "/writer" ? window : 0U;

        // Its acknowledgement is sent ahead of a part of the queued frames.
        RawBytes input;
        WritePingFrame(input, PingFrame{});
        loop.feedHandler(input);

        input.clear();
        switch (abandon) {
          case Abandon::PeerReset:
            WriteRstStreamFrame(input, 1, ErrorCode::Cancel);
            loop.feedHandler(input);
            break;
          case Abandon::IdleTimeout:
            EXPECT_TRUE(loop.handler.onSweep(
                loop.ctx.connections.now + loop.serverConfig.http2.streamIdleTimeout + std::chrono::seconds{1}, false));
            break;
          case Abandon::ConnectionError:
            // DATA on the stream 0.
            WriteFrame(input, FrameType::Data, 0, 0, 0);
            EXPECT_EQ(loop.handler.processInput(input).action, ProtocolProcessResult::Action::CloseImmediate);
            break;
        }
        EXPECT_FALSE(loop.handler.hasRequestsInProgress());

        std::string sentBody;
        const auto output = DrainPendingOutput(loop.handler);
        for (std::span<const std::byte> frames(output); !frames.empty();) {
          const FrameHeader header = ParseFrameHeader(frames);
          if (header.type() == FrameType::Data) {
            sentBody.append(reinterpret_cast<const char*>(frames.data()) + FrameHeader::kSize, header.length());
          }
          frames = frames.subspan(FrameHeader::kSize + header.length());
        }
        // The client gives back at least half of its window.
        EXPECT_LE(window / 2U, sentBody.size());
        EXPECT_LE(sentBody.size(), window);
        EXPECT_TRUE(sentBody == std::string_view(body).substr(firstSentPos, sentBody.size()));
        EXPECT_FALSE(loop.handler.hasPendingOutput());
      }
    }
  }
}

// A client that does not read cannot make the server retain the whole bodies of the streams it resets: the output,
// whose limits only count its frames, keeps no body of which it holds less than half.
TEST(Http2ProtocolHandler, ResetStreamsDoNotRetainTheirWholeBodies) {
  static constexpr uint32_t kWindow = 60000;
  std::vector<std::string_view> storages;
  Router router;
  const auto setRoute = [&router, &storages](std::string_view path, std::size_t bodySize) {
    router.setPath(http::Method::GET, path, [&storages, bodySize](const HttpRequestView&) {
      std::string body(bodySize, 'x');
      storages.emplace_back(body);
      return HttpResponse(200, std::move(body));
    });
  };
  setRoute("/large", std::size_t{1} << 20U);
  setRoute("/small", 100000);

  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kWindow);
  loop.connect();
  loop.client.sendWindowUpdate(0, 1U << 20U);
  uint32_t streamId = 1;
  for (const std::string_view path : {"/large", "/small", "/large"}) {
    loop.sendHeaders(streamId, MakeGetHeaders(path));
    loop.pumpClientToServer();
    EXPECT_EQ(PendingBytesReadFrom(loop.handler, storages.back()), kWindow);
    const std::size_t outputSize = loop.handler.pendingOutputSize();

    loop.client.sendRstStream(streamId, ErrorCode::Cancel);
    loop.pumpClientToServer();
    EXPECT_EQ(PendingBytesReadFrom(loop.handler, storages.back()), path == "/large" ? 0U : kWindow);
    EXPECT_EQ(loop.handler.pendingOutputSize(), outputSize);
    streamId += 2U;
  }
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  (void)DrainPendingOutput(loop.handler);
  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

TEST(Http2ProtocolHandler, DeferredSendsOfSeveralStreamsCompleteWhenSomeAreReset) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent(100000, 'F');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string body(100000, 'B');

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());
  router.setPath(http::Method::GET, "/body", [&body](const HttpRequestView&) { return HttpResponse(200, body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Each response is larger than the connection window: they all wait for flow-control credit.
  const std::pair<uint32_t, std::string_view> requests[]{
      {1U, "/body"}, {3U, "/file"}, {5U, "/body"}, {7U, "/file"}, {9U, "/file"}, {11U, "/body"},
  };
  for (const auto& [streamId, path] : requests) {
    loop.sendHeaders(streamId, MakeGetHeaders(path));
  }
  // Requests still receiving their body: streams without pending send, visited by the flushes among the others.
  for (uint32_t streamId = 13; streamId < 53; streamId += 2) {
    loop.sendHeaders(streamId, MakeGetHeaders("/body"), false);
  }
  loop.pumpClientToServer();

  // A deferred in-memory body and a deferred file.
  loop.client.sendRstStream(5, ErrorCode::Cancel);
  loop.client.sendRstStream(9, ErrorCode::Cancel);
  loop.pumpClientToServer();

  const auto isComplete = [&loop](uint32_t streamId) {
    return std::ranges::any_of(loop.clientData,
                               [streamId](const DataEvent& ev) { return ev.streamId == streamId && ev.endStream; });
  };
  for (int round = 0; round < 100 && !(isComplete(1) && isComplete(3) && isComplete(7) && isComplete(11)); ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  for (const auto& [streamId, path] : requests) {
    const std::string received = loop.receivedData(streamId);
    if (streamId == 5 || streamId == 9) {
      EXPECT_FALSE(isComplete(streamId)) << streamId;
      EXPECT_LT(received.size(), body.size()) << streamId;
    } else {
      EXPECT_EQ(received, path == "/body" ? body : fileContent) << streamId;
    }
  }
}

TEST(Http2ProtocolHandler, DeferredBodyResumesOnceTheOutputIsWholeWritten) {
  const std::string body(100000, 'B');
  Router router;
  router.setDefault([&body](const HttpRequestView&) { return HttpResponse(200, body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/body"));
  loop.pumpClientToServer();  // the start of the body, up to the windows, and the rest deferred

  // Credit for the rest of the body, received while the server output is not written yet: kept for later.
  loop.client.sendWindowUpdate(0, static_cast<uint32_t>(body.size()));
  loop.client.sendWindowUpdate(1, static_cast<uint32_t>(body.size()));
  loop.pumpClientToServer();

  // A partial write does not resume the deferred body either.
  const std::size_t pendingBefore = loop.handler.pendingOutputSize();
  StringViewBuffer fragments;
  loop.handler.getPendingOutputFragments(fragments);
  ASSERT_FALSE(fragments.empty());
  vector<std::byte> output{static_cast<std::byte>(fragments.data()[0].front())};
  loop.handler.onOutputWritten(1);
  EXPECT_EQ(loop.handler.pendingOutputSize(), pendingBefore - 1U);

  // Writing the rest of the output resumes it.
  const auto rest = DrainPendingOutput(loop.handler);
  output.insert(output.end(), rest.begin(), rest.end());
  Http2ProtocolLoopback::feedConn(loop.client, output);
  EXPECT_GT(output.size(), pendingBefore);

  EXPECT_EQ(loop.receivedData(1), body);
  EXPECT_TRUE(loop.lastDataEndsStream());
}

// ============== Files ==============

TEST(Http2ProtocolHandler, FilePayloadResponseSendsFileData) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent(1024, 'A');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  SetFileRoute(router, "/download", tmpFile.filePath().string());

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/download"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.receivedData(1), fileContent);
}

TEST(Http2ProtocolHandler, HeadRequestWithFilePayloadSendsNoBody) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile(tmpDir, std::string(256, 'C'));

  Router router;
  SetFileRoute(router, "/download", tmpFile.filePath().string(), http::Method::HEAD);
  SetFileRoute(router, "/download", tmpFile.filePath().string());

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeRequestHeaders("HEAD", "/download"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_TRUE(loop.receivedData(1).empty());
}

// A file larger than the initial window of the stream, or filling it exactly, is sent as the client gives credit.
TEST(Http2ProtocolHandler, LargeFilePayloadFlowControlledSending) {
  test::ScopedTempDir tmpDir;
  for (const std::size_t fileSize : {std::size_t{100000}, std::size_t{kDefaultInitialWindowSize}}) {
    SCOPED_TRACE(fileSize);
    const std::string fileContent(fileSize, 'F');
    test::ScopedTempFile tmpFile(tmpDir, fileContent);

    Router router;
    SetFileRoute(router, "/large-file", tmpFile.filePath().string());

    Http2ProtocolLoopback loop(router);
    loop.connect();

    loop.sendHeaders(1, MakeGetHeaders("/large-file"));
    loop.pumpClientToServer();
    // The server sends data, the client its WINDOW_UPDATE frames.
    for (int round = 0; round < 20; ++round) {
      loop.pumpServerToClient();
      loop.pumpClientToServer();
    }

    EXPECT_EQ(loop.status(1), "200");
    EXPECT_EQ(loop.receivedData(1), fileContent);
  }
}

TEST(Http2ProtocolHandler, LargeFileIsReadInChunksOfSeveralFrames) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedBody(1UL << 20U);
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());

  // Flow-control windows larger than the file: it is sent at once.
  static constexpr uint32_t kWindowSize = 4U << 20U;
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  loop.pumpClientToServer();

  loop.sendHeaders(1, MakeGetHeaders("/file"));
  loop.pumpClientToServer();

  // Each read of the file (256 KiB) is sent as 16 DATA frames of the maximum frame size, their payloads following each
  // other in the buffer of the read. Only the payloads of a same read are checked: the buffers of successive reads may
  // follow each other too (the macOS allocator places large blocks back to back).
  const std::size_t maxFrameSize = loop.handler.connection().peerSettings().maxFrameSize;
  const std::size_t nbPayloadsPerRead = (256UL << 10U) / maxFrameSize;
  StringViewBuffer fragments;
  loop.handler.getPendingOutputFragments(fragments);
  std::size_t nbPayloads = 0;
  const char* pPreviousPayloadEnd = nullptr;
  for (const std::string_view fragment : fragments) {
    if (fragment.size() != maxFrameSize) {
      continue;
    }
    if (nbPayloads % nbPayloadsPerRead != 0) {
      EXPECT_EQ(fragment.data(), pPreviousPayloadEnd) << "payload " << nbPayloads << " is out of its read buffer";
    }
    ++nbPayloads;
    pPreviousPayloadEnd = fragment.data() + fragment.size();
  }
  EXPECT_EQ(nbPayloads, fileContent.size() / maxFrameSize);

  loop.pumpServerToClient();
  EXPECT_EQ(loop.receivedData(1), fileContent);
  EXPECT_TRUE(loop.lastDataEndsStream());
}

TEST(Http2ProtocolHandler, FileReadAheadIsBoundedWhateverTheFlowControlCredit) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(3UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());

  // The client grants credit for more than the whole file, like h2load does (1 GiB).
  static constexpr uint32_t kMaxOutboundBufferBytes = 1U << 20U;
  static constexpr std::size_t kReadAheadLimit = kMaxOutboundBufferBytes / 2U;
  static constexpr uint32_t kWindowSize = 8U << 20U;
  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  loop.pumpClientToServer();

  loop.sendHeaders(1, MakeGetHeaders("/file"));
  loop.pumpClientToServer();

  // Only half of the output limit of the connection is read ahead of the socket, then the next reads wait for the
  // output to be written.
  std::size_t maxPendingOutput = loop.handler.pendingOutputSize();
  EXPECT_LE(maxPendingOutput, kReadAheadLimit + 1024U);
  EXPECT_GE(maxPendingOutput, kReadAheadLimit);
  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    loop.writeServerOutputOnce();
    maxPendingOutput = std::max(maxPendingOutput, loop.handler.pendingOutputSize());
  }
  EXPECT_LE(maxPendingOutput, kReadAheadLimit + 1024U);
  EXPECT_GE(nbWrites, fileContent.size() / kReadAheadLimit);

  EXPECT_EQ(loop.receivedData(1), fileContent);
  EXPECT_TRUE(loop.lastDataEndsStream());
}

TEST(Http2ProtocolHandler, FileSendsShareTheReadAheadRoom) {
  test::ScopedTempDir tmpDir;
  const std::string firstContent = MakePatternedContent(1UL << 20U, 'a');
  const std::string secondContent = MakePatternedContent(1UL << 20U, 'A');
  test::ScopedTempFile firstFile(tmpDir, firstContent);
  test::ScopedTempFile secondFile(tmpDir, secondContent);

  Router router;
  SetFileRoute(router, "/first", firstFile.filePath().string());
  SetFileRoute(router, "/second", secondFile.filePath().string());

  static constexpr uint32_t kMaxOutboundBufferBytes = 1U << 20U;
  static constexpr std::size_t kReadAheadLimit = kMaxOutboundBufferBytes / 2U;
  static constexpr std::size_t kMinFileRead = 16UL << 10U;
  static constexpr uint32_t kWindowSize = 8U << 20U;
  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  loop.pumpClientToServer();

  loop.sendHeaders(1, MakeGetHeaders("/first"));
  loop.sendHeaders(3, MakeGetHeaders("/second"));
  loop.pumpClientToServer();

  // The first file takes the whole read-ahead room: the second one still reads a frame.
  loop.writeServerOutputOnce();
  EXPECT_GT(loop.receivedData(1).size(), kReadAheadLimit - 1024U);
  EXPECT_LE(loop.receivedData(1).size(), kReadAheadLimit);
  EXPECT_EQ(loop.receivedData(3).size(), kMinFileRead);

  // Once the output is written, both resume, sharing the room.
  const std::size_t firstBefore = loop.receivedData(1).size();
  loop.writeServerOutputOnce();
  EXPECT_EQ(loop.receivedData(1).size() - firstBefore, kReadAheadLimit / 2U);
  EXPECT_EQ(loop.receivedData(3).size() - kMinFileRead, kReadAheadLimit / 2U);

  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    EXPECT_LE(loop.handler.pendingOutputSize(), kReadAheadLimit + 1024U);
    loop.writeServerOutputOnce();
  }
  EXPECT_EQ(loop.receivedData(1), firstContent);
  EXPECT_EQ(loop.receivedData(3), secondContent);
}

TEST(Http2ProtocolHandler, FilePayloadRstDuringDeferredSendCleansUp) {
  test::ScopedTempDir tmpDir;
  // File larger than initial window to force deferred file sends.
  test::ScopedTempFile tmpFile(tmpDir, std::string(128UL * 1024UL, 'F'));

  Router router;
  SetFileRoute(router, "/file-deferred-rst", tmpFile.filePath().string());

  Http2ProtocolLoopback loop(router);
  loop.connect();
  // The server starts the file send and defers the rest, the client gets the first part of the file.
  loop.request(1, MakeGetHeaders("/file-deferred-rst"));

  // The client resets the stream before all the file is sent: the pending file send is dropped with its stream.
  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);

  loop.pumpServerToClient();
  loop.pumpClientToServer();
}

TEST(Http2ProtocolHandler, ConnectionWindowAloneStallsFileSendWhileStreamWindowRemains) {
  test::ScopedTempDir tmpDir;
  // Comfortably bigger than any plausible default connection-level window.
  test::ScopedTempFile tmpFile(tmpDir, std::string(4'000'000, 'F'));

  Router router;
  SetFileRoute(router, "/big", tmpFile.filePath().string());

  // Give the client a per-stream initial window far bigger than the (default) connection
  // window, so it's the connection window - not the per-stream one - that runs dry first.
  static constexpr uint32_t kHugeStreamWindow = 16U << 20U;  // 16 MiB
  static constexpr uint32_t kGenerousLimits = 16U << 20U;
  Http2ProtocolLoopback loop(router, kGenerousLimits, kGenerousLimits, kHugeStreamWindow);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/big"));
  // sendPendingFileBody runs synchronously here and stalls mid-file once the connection window is exhausted.
  loop.pumpClientToServer();

  Http2Stream* pStream = loop.handler.connection().getStream(1);
  ASSERT_NE(pStream, nullptr);

  EXPECT_EQ(loop.handler.connection().connectionSendWindow(), 0);
  EXPECT_GT(pStream->sendWindow(), 0);  // streamWin > 0 while connWin == 0.
}

TEST(Http2ProtocolHandler, StreamingDeferredSendStallsOnConnectionWindowAloneWhileStreamWindowRemains) {
  Router router;
  router.setPath(http::Method::GET, "/stream-huge",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   const std::string chunk(65536, 'S');
                   for (int idx = 0; idx < 100; ++idx) {  // ~6.4 MB total
                     writer.writeBody(chunk);
                   }
                   writer.end();
                 }});

  // Per-stream window far larger than any connection-level default, so it's the
  // connection window - not the per-stream one - that runs dry first.
  static constexpr uint32_t kHugeStreamWindow = 16U << 20U;  // 16 MiB
  static constexpr uint32_t kGenerousLimits = 32U << 20U;    // avoid tripping outbound/stream-pending caps
  Http2ProtocolLoopback loop(router, kGenerousLimits, kGenerousLimits, kHugeStreamWindow);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/stream-huge"));

  // Handler runs synchronously here: whatever fits in the (still-default) connection
  // window goes out immediately, the remainder is buffered as a PendingStreamingSend.
  loop.pumpClientToServer();

  // Draining that queued output is what triggers onOutputWritten() -> flushPendingSends().
  // By now connWin is already 0 (from the synchronous burst above) while streamWin is still huge,
  // so the flush's very first window check breaks via the connWin<=0 operand alone.
  loop.pumpServerToClient();

  Http2Stream* pStream = loop.handler.connection().getStream(1);
  ASSERT_NE(pStream, nullptr);

  EXPECT_EQ(loop.handler.connection().connectionSendWindow(), 0);
  EXPECT_GT(pStream->sendWindow(), 0);
}

// The buffers of the reads of large files are reused by the next reads, once written, until a maintenance finds them
// unused.
TEST(Http2ProtocolHandler, BuffersOfLargeFilesAreReused) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedBody(1UL << 20U);
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  test::ScopedTempFile smallFile(tmpDir, fileContent.substr(0, 60000));

  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());
  SetFileRoute(router, "/small", smallFile.filePath().string());

  static constexpr uint32_t kWindowSize = 16U << 20U;
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  loop.pumpClientToServer();
  const ChunkBufferPool& pool = loop.ctx.sharedBuffers.chunkBuffers;

  // Small files use buffers of their size.
  loop.request(1, MakeGetHeaders("/small"));
  EXPECT_EQ(loop.receivedData(1), std::string_view(fileContent).substr(0, 60000));
  EXPECT_EQ(pool.nbSpareBuffers(), 0U);

  loop.request(3, MakeGetHeaders("/file"));
  EXPECT_EQ(loop.receivedData(3), fileContent);
  const uint32_t nbBuffers = pool.nbSpareBuffers();
  EXPECT_GT(nbBuffers, 0U);
  EXPECT_LE(nbBuffers, fileContent.size() / ChunkBufferPool::kBufferCapacity);

  // The data of the next file does not mix with the previous one in the same buffers.
  loop.request(5, MakeGetHeaders("/file"));
  EXPECT_EQ(loop.receivedData(5), fileContent);
  EXPECT_EQ(pool.nbSpareBuffers(), nbBuffers);

  loop.ctx.sharedBuffers.shrink_to_fit();
  EXPECT_EQ(pool.nbSpareBuffers(), nbBuffers);
  loop.ctx.sharedBuffers.shrink_to_fit();
  EXPECT_EQ(pool.nbSpareBuffers(), 0U);
}

// Reads that leave most of a large buffer unused only take a few of them: the output does not retain far more memory
// than the bytes that it counts.
TEST(Http2ProtocolHandler, FewLargeBuffersArePartiallyFilled) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedBody(100000);
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  Router router;
  SetFileRoute(router, "/file", tmpFile.filePath().string());

  static constexpr uint32_t kWindowSize = 16U << 20U;
  static constexpr uint32_t kNbStreams = 12;
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  for (uint32_t idx = 0; idx < kNbStreams; ++idx) {
    loop.sendHeaders(1U + (2U * idx), MakeGetHeaders("/file"));
  }
  loop.pumpClientToServer();
  EXPECT_GT(loop.handler.pendingOutputSize(), kNbStreams * fileContent.size());
  loop.pumpServerToClient();
  for (uint32_t idx = 0; idx < kNbStreams; ++idx) {
    EXPECT_EQ(loop.receivedData(1U + (2U * idx)), fileContent);
  }
  // The reads made while the output held less than 512 KiB.
  EXPECT_EQ(loop.ctx.sharedBuffers.chunkBuffers.nbSpareBuffers(), 6U);
}

// The bytes of a small file, or of the end of a file, are read beside their frame header.
TEST(Http2ProtocolHandler, SmallFilesOfAllSizesAreSentWhole) {
  test::ScopedTempDir tmpDir;
  const std::string content = MakePatternedBody(70000);
  for (const std::size_t fileSize : {
           std::size_t{1},
           std::size_t{1023},
           std::size_t{1024},
           std::size_t{1025},
           std::size_t{65535 + 1},
           std::size_t{65535 + 1024},
           std::size_t{65535 + 1025},
       }) {
    SCOPED_TRACE(fileSize);
    const std::string fileContent = content.substr(0, fileSize);
    test::ScopedTempFile tmpFile(tmpDir, fileContent);

    Router router;
    SetFileRoute(router, "/file", tmpFile.filePath().string());

    Http2ProtocolLoopback loop(router);
    loop.connect();
    loop.request(1, MakeGetHeaders("/file"));
    for (int round = 0; round < 4; ++round) {
      loop.roundTrip();
    }

    EXPECT_EQ(loop.receivedData(1), fileContent);
    EXPECT_TRUE(loop.clientData.back().endStream);
    EXPECT_TRUE(loop.streamResets.empty());
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  }
}

TEST(Http2ProtocolHandler, FilePayloadShortReadReturnsInternalErrorAndResetsStream) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile(tmpDir, std::string(200000, 'Q'));  // > 65535, forces at least 2 send rounds
  const std::string filePath = tmpFile.filePath().string();

  Router router;
  SetFileRoute(router, "/shrinking", filePath);

  Http2ProtocolLoopback loop(router);
  loop.connect();
  // A synchronous first burst, capped by the 65535-byte stream window: the client queues a WINDOW_UPDATE for stream 1.
  loop.request(1, MakeGetHeaders("/shrinking"));

  // Shrink the file below what's already been "promised" by pending.length, so the next
  // readAt() at the current pending.offset lands past the (new) end of file.
  std::filesystem::resize_file(filePath, 100);

  // Delivers the client's WINDOW_UPDATE -> flushPendingSends() -> sendPendingFileBody()
  // resumes at pending.offset (~134 KB in), which is now well past EOF -> readCount == 0.
  loop.roundTrip();

  EXPECT_EQ(loop.lastStreamReset(), StreamReset(1U, ErrorCode::InternalError));
}

// The file shrinks between the size read by file() and the reads of sendResponse(): the HEADERS frame is already sent,
// without END_STREAM, and the announced body will never be complete.
TEST(Http2ProtocolHandler, FilePayloadShortReadDuringFirstSendResetsStream) {
  for (const auto shrunkSize : {0UL, 100UL}) {
    SCOPED_TRACE(shrunkSize);
    test::ScopedTempDir tmpDir;
    test::ScopedTempFile tmpFile(tmpDir, std::string(1000U, 'Q'));

    Router router;
    const auto filePath = tmpFile.filePath().string();
    router.setPath(http::Method::GET, "/shrinking", [&filePath, shrunkSize](const HttpRequestView&) {
      HttpResponse response = HttpResponse(200).file(File(filePath), "application/octet-stream");
      std::filesystem::resize_file(filePath, shrunkSize);
      return response;
    });

    Http2ProtocolLoopback loop(router);
    std::size_t recordedBytesOut = 1;
    loop.ctx.callbacks.metrics = [&](const RequestMetrics& metrics) { recordedBytesOut = metrics.bytesOut; };
    loop.connect();
    loop.request(1, MakeGetHeaders("/shrinking"));

    ASSERT_EQ(loop.clientHeaders.size(), 1U);
    EXPECT_EQ(loop.status(1), "200");
    EXPECT_FALSE(loop.clientHeaders.back().endStream);
    EXPECT_EQ(loop.receivedData(1).size(), shrunkSize);
    EXPECT_EQ(recordedBytesOut, shrunkSize);

    // The client learns that the response is incomplete, instead of waiting for the end of the stream.
    EXPECT_EQ(loop.streamResets, (StreamResets{{1U, ErrorCode::InternalError}}));

    // The stream does not stay active forever, which would prevent a GOAWAY from completing.
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
    loop.handler.connection().initiateGoAway();
    EXPECT_TRUE(loop.handler.connection().goAwayCompleted());
  }
}

#ifdef AERONET_LINUX
namespace {

// The server side of a connection whose client accepts large DATA frames: the frames of files are written with
// sendfile() on a socket. The test writes the output, and gets it in 'output'.
class SendfileLoopback {
 public:
  // The most bytes that sendfile() writes at once, about.
  static constexpr int kSocketBufferSize = 64 << 10;

  SendfileLoopback(Router& router, uint32_t streamCredit) : loop(router) {
    int fds[2];
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0);
    _serverEnd = BaseFd(fds[0]);
    _clientEnd = BaseFd(fds[1]);
    EXPECT_EQ(::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &kSocketBufferSize, sizeof(kSocketBufferSize)), 0);

    loop.serverConfig.maxFileLoadThreads = 1;  // the test resumes the sends
    loop.connect();
    loop.state.transport = Transport(fds[0]);
    RawBytes frames;
    const SettingsEntry settings[]{{SettingsParameter::InitialWindowSize, streamCredit},
                                   {SettingsParameter::MaxFrameSize, 1U << 20U}};
    WriteSettingsFrame(frames, settings);
    WriteWindowUpdateFrame(frames, 0, 1U << 30U);
    loop.feedHandler(std::span<const std::byte>(frames.data(), frames.size()));
    writeAll();
    output.clear();
  }

  void request(uint32_t streamId, std::string_view path) {
    loop.sendHeaders(streamId, MakeGetHeaders(path));
    loop.pumpClientToServer();
  }

  // Writes the output up to the next region of a file, or a part of this region if it is next.
  TransportResult writeOnce() {
    StringViewBuffer fragments;
    TransportResult result;
    if (loop.handler.getPendingOutputFragments(fragments) && fragments.empty()) {
      result = loop.handler.sendFileRegion();
      ++nbFileWrites;
      const std::size_t outputSize = output.size();
      output.resize(outputSize + result.bytesProcessed);
      if (result.bytesProcessed != 0) {
        EXPECT_EQ(::recv(_clientEnd.fd(), output.data() + outputSize, result.bytesProcessed, 0),
                  static_cast<ssize_t>(result.bytesProcessed));
      }
    } else {
      for (const std::string_view fragment : fragments) {
        output += fragment;
        result.bytesProcessed += fragment.size();
      }
    }
    if (result.bytesProcessed != 0) {
      loop.handler.onOutputWritten(result.bytesProcessed);
    }
    return result;
  }

  void writeAll() {
    while (loop.handler.hasPendingOutput()) {
      ASSERT_NE(writeOnce().bytesProcessed, 0U);
    }
  }

  // Writes the output up to the middle of the first file frame.
  void writeUntilInsideAFileFrame() {
    while (nbFileWrites == 0) {
      ASSERT_NE(writeOnce().bytesProcessed, 0U);
    }
    ASSERT_TRUE(loop.handler.hasPendingOutput());
  }

  struct Response {
    std::string body;
    bool ended{false};
    ErrorCode resetCode{ErrorCode::NoError};
  };

  // What the client received on a stream, all its frames being whole.
  [[nodiscard]] Response response(uint32_t streamId) const {
    Response ret;
    for (auto bytes = std::as_bytes(std::span<const char>(output)); !bytes.empty();) {
      const FrameHeader header = ParseFrameHeader(bytes);
      EXPECT_LE(FrameHeader::kSize + header.length(), bytes.size());
      const auto payload = bytes.subspan(FrameHeader::kSize, header.length());
      if (header.streamId() == streamId && header.type() == FrameType::Data) {
        EXPECT_FALSE(ret.ended);
        ret.body.append(reinterpret_cast<const char*>(payload.data()), payload.size());
        ret.ended = header.hasFlag(FrameFlags::DataEndStream);
      } else if (header.streamId() == streamId && header.type() == FrameType::RstStream) {
        ret.resetCode = static_cast<ErrorCode>(ReadBE<uint32_t>(payload.data()));
      }
      bytes = bytes.subspan(FrameHeader::kSize + header.length());
    }
    return ret;
  }

 private:
  BaseFd _serverEnd;
  BaseFd _clientEnd;

 public:
  Http2ProtocolLoopback loop;
  std::string output;
  std::size_t nbFileWrites{0};
};

}  // namespace

// A slice of a longer file, whose frames written with sendfile() alternate with the ones read when the credit of the
// client leaves room for small ones only: all in the same iteration of the event loop, and nothing beyond the slice.
TEST(Http2ProtocolHandler, SliceSentWithSendfileAndReads) {
  static constexpr std::size_t kSliceOffset = 1000;
  static constexpr std::size_t kSliceSize = 700000;
  static constexpr uint32_t kCredit = 300000;
  const std::string content = MakePatternedBody(1UL << 20U);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile(tmpDir, content);
  Router router;
  router.setPath(http::Method::GET, "/slice", [path = tmpFile.filePath().string()](const HttpRequestView&) {
    return HttpResponse(200).file(File(path), kSliceOffset, kSliceSize);
  });
  SendfileLoopback client(router, kCredit);
  client.request(1, "/slice");
  client.writeAll();
  RawBytes credit;
  WriteWindowUpdateFrame(credit, 1, kCredit);
  while (client.loop.handler.connection().activeStreamCount() != 0) {
    // Without feedHandler(), which starts another iteration.
    (void)client.loop.handler.processInput(std::span<const std::byte>(credit.data(), credit.size()));
    ASSERT_TRUE(client.loop.handler.hasPendingOutput());
    client.writeAll();
  }

  const auto response = client.response(1);
  EXPECT_TRUE(response.ended);
  EXPECT_EQ(response.body.size(), kSliceSize);
  EXPECT_TRUE(response.body == std::string_view(content).substr(kSliceOffset, kSliceSize));
  EXPECT_NE(client.nbFileWrites, 0U);
}

// A file truncated in the middle of a frame: zeros complete the frame, and its stream is reset unless the client did
// it.
TEST(Http2ProtocolHandler, FileFrameOfATruncatedFileIsCompletedWithZeros) {
  const std::string content = MakePatternedContent(1UL << 20U, 'a');
  for (const bool cancelled : {false, true}) {
    SCOPED_TRACE(cancelled);
    test::ScopedTempDir tmpDir;
    test::ScopedTempFile shrinking(tmpDir, content);
    test::ScopedTempFile other(tmpDir, content);
    Router router;
    SetFileRoute(router, "/shrinking", shrinking.filePath().string());
    SetFileRoute(router, "/other", other.filePath().string());
    SendfileLoopback client(router, 8U << 20U);
    client.request(1, "/shrinking");
    client.request(3, "/other");
    client.writeUntilInsideAFileFrame();
    std::filesystem::resize_file(shrinking.filePath(), 10);
    if (cancelled) {
      RawBytes reset;
      WriteRstStreamFrame(reset, 1, ErrorCode::Cancel);
      client.loop.feedHandler(std::span<const std::byte>(reset.data(), reset.size()));
    }
    client.writeAll();

    const auto response = client.response(1);
    EXPECT_FALSE(response.ended);
    EXPECT_EQ(response.resetCode, cancelled ? ErrorCode::NoError : ErrorCode::InternalError);
    EXPECT_EQ(response.body.size(), 256UL << 10U);
    const std::size_t nbFileBytes = response.body.find('\0');
    ASSERT_NE(nbFileBytes, std::string::npos);
    EXPECT_NE(nbFileBytes, 0U);
    EXPECT_TRUE(content.starts_with(std::string_view(response.body).substr(0, nbFileBytes)));
    EXPECT_EQ(response.body.find_first_not_of('\0', nbFileBytes), std::string::npos);

    EXPECT_TRUE(client.response(3).ended);
    EXPECT_TRUE(client.response(3).body == content);
    EXPECT_EQ(client.loop.handler.connection().activeStreamCount(), 0U);
  }
}

namespace {

// Downloads a file, whose frame waiting for the socket leaves the page cache. The timers of the connection are checked
// while it is loaded, or only after.
void DownloadEvictedFrame(bool checkedDuringTheLoad) {
  const std::string content = MakePatternedContent(1UL << 20U, 'a');
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file(tmpDir, content);
  Router router;
  SetFileRoute(router, "/file", file.filePath().string());
  SendfileLoopback client(router, 8U << 20U);
  Http2ProtocolLoopback& loop = client.loop;
  client.request(1, "/file");
  client.writeUntilInsideAFileFrame();

  loop.advanceTime(std::chrono::milliseconds{1});
  test::g_preadv2_path_actions.push(file.filePath().string(), {-1, error::kWouldBlock});
  const std::size_t outputSize = client.output.size();
  for (int attempt = 0; attempt < 2; ++attempt) {
    const TransportResult result = client.writeOnce();
    EXPECT_EQ(result.bytesProcessed, 0U);
    EXPECT_EQ(result.want, TransportHint::None);
  }
  EXPECT_EQ(test::g_preadv2_path_actions.size(file.filePath().string()), 0U);

  const std::chrono::milliseconds streamIdleTimeout = loop.serverConfig.http2.streamIdleTimeout;
  if (checkedDuringTheLoad) {
    loop.advanceTime(streamIdleTimeout * 2);
    EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);
  } else {
    loop.advanceTime(streamIdleTimeout - std::chrono::seconds{1});
  }

  const test::FileRequesters requesters = test::TakeLoaded(*loop.ctx.fileLoader, 1);
  ASSERT_EQ(requesters.size(), 1U);
  EXPECT_FALSE(loop.handler.onFileLoaded(1, requesters.front().offset + 1U));
  EXPECT_FALSE(loop.handler.onFileLoaded(3, requesters.front().offset));
  EXPECT_EQ(client.output.size(), outputSize);
  EXPECT_TRUE(loop.handler.onFileLoaded(requesters.front().streamId, requesters.front().offset));
  if (!checkedDuringTheLoad) {
    loop.advanceTime(std::chrono::seconds{2});
    EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);
  }
  client.writeAll();
  EXPECT_TRUE(client.response(1).ended);
  EXPECT_TRUE(client.response(1).body == content);
}

}  // namespace

// Where the file system cannot tell whether the frame is still in the page cache, it is sent without another load.
TEST(Http2ProtocolHandler, FileFrameOfUnknownStateIsLoadedOnce) {
  const std::string content = MakePatternedContent(1UL << 20U, 'a');
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file(tmpDir, content);
  Router router;
  SetFileRoute(router, "/file", file.filePath().string());
  SendfileLoopback client(router, 8U << 20U);
  Http2ProtocolLoopback& loop = client.loop;
  test::g_preadv2_path_actions.setActions(file.filePath().string(), vector<IoAction>(100, {-1, EOPNOTSUPP}));
  client.request(1, "/file");
  const test::FileRequesters requesters = test::TakeLoaded(*loop.ctx.fileLoader, 1);
  ASSERT_EQ(requesters.size(), 1U);
  EXPECT_TRUE(loop.handler.onFileLoaded(1, requesters.front().offset));

  client.writeUntilInsideAFileFrame();
  loop.advanceTime(std::chrono::milliseconds{1});
  EXPECT_GT(client.writeOnce().bytesProcessed, 0U);
  client.writeAll();
  EXPECT_FALSE(loop.handler.isLoadingFile());
  EXPECT_TRUE(client.response(1).ended);
  EXPECT_TRUE(client.response(1).body == content);
}

// The rest of a frame that waited for the socket is checked again: out of the page cache, it is loaded in the
// background, a time which does not count in the idle timeout of the stream.
TEST(Http2ProtocolHandler, FileFrameEvictedFromThePageCacheIsLoaded) {
  for (const bool checkedDuringTheLoad : {true, false}) {
    SCOPED_TRACE(checkedDuringTheLoad);
    DownloadEvictedFrame(checkedDuringTheLoad);
  }
}

// Once a write failed, nothing more is sent, whatever the client still sends: its credit, the end of its request.
TEST(Http2ProtocolHandler, NothingIsSentOnceTheOutputIsDiscarded) {
  const std::string content = MakePatternedContent(1UL << 20U, 'a');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file(tmpDir, content);
  Router router;
  SetFileRoute(router, "/file", file.filePath().string());
  router.setPath(http::Method::GET, "/memory",
                 [&content](const HttpRequestView&) { return HttpResponse(200, content); });
  // Answers a request before its body, which the client may still send.
  router.setPath(http::Method::POST, "/refused", [](const HttpRequestView&) { return HttpResponse(200); })
      .before([&content](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(403, content)); });
  SendfileLoopback client(router, 300000);
  Http2ProtocolLoopback& loop = client.loop;
  client.request(1, "/file");
  client.request(3, "/memory");
  loop.sendHeaders(5, MakeRequestHeaders("POST", "/refused", {{"expect", "100-continue"}}), false);
  loop.pumpClientToServer();
  client.writeUntilInsideAFileFrame();
  loop.handler.discardPendingOutput();
  EXPECT_FALSE(loop.handler.hasPendingOutput());

  RawBytes frames;
  WriteWindowUpdateFrame(frames, 1, 300000);
  WriteWindowUpdateFrame(frames, 3, 300000);
  WriteRstStreamFrame(frames, 3, ErrorCode::Cancel);
  loop.feedHandler(std::span<const std::byte>(frames.data(), frames.size()));
  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("x-checksum", "abc"));
  loop.sendHeaders(5, trailers);
  loop.pumpClientToServer();
  loop.advanceTime(loop.serverConfig.http2.streamIdleTimeout * 2);
  EXPECT_FALSE(loop.handler.hasPendingOutput());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 2U);
}

// The streams waiting for the same file share its load, and do not take the output over its limit once it is loaded:
// they resume once the output of the previous ones is written.
TEST(Http2ProtocolHandler, FilesLoadedTogetherKeepTheOutputBounded) {
  static constexpr uint32_t kNbStreams = 32;
  static constexpr uint32_t kMaxOutboundBufferBytes = 1U << 20U;
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  const std::string content = MakePatternedContent(1UL << 20U, 'A');
  const test::ScopedTempFile tmpFile(tmpDir, content);
  const std::string filePath = tmpFile.filePath().string();
  Router router;
  SetFileRoute(router, "/file", filePath);
  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, kMaxOutboundBufferBytes, 1U << 20U);
  loop.serverConfig.maxFileLoadThreads = 1;
  loop.connect();
  loop.client.sendWindowUpdate(0, 1U << 30U);
  EXPECT_FALSE(loop.handler.isLoadingFile());

  test::g_preadv2_path_actions.push(filePath, {-1, error::kWouldBlock});
  for (uint32_t streamPos = 0; streamPos < kNbStreams; ++streamPos) {
    loop.sendHeaders((2U * streamPos) + 1U, MakeGetHeaders("/file"));
  }
  loop.roundTrip();
  EXPECT_EQ(test::g_preadv2_path_actions.size(filePath), 0U);
  EXPECT_EQ(loop.clientHeaders.size(), kNbStreams);
  EXPECT_TRUE(loop.clientData.empty());
  EXPECT_TRUE(loop.handler.isLoadingFile());

  const test::FileRequesters requesters = test::TakeLoaded(*loop.ctx.fileLoader, kNbStreams);
  ASSERT_EQ(requesters.size(), kNbStreams);
  for (const auto [connectionFd, streamId, offset] : requesters) {
    EXPECT_FALSE(loop.handler.onFileLoaded(streamId, offset + 1));  // not the region being loaded
    EXPECT_FALSE(loop.handler.onFileLoaded(streamId + 1000U, offset));
    EXPECT_TRUE(loop.handler.onFileLoaded(streamId, offset));
    EXPECT_LE(loop.handler.pendingOutputSize(), kMaxOutboundBufferBytes);
  }
  EXPECT_FALSE(loop.handler.isLoadingFile());

  loop.pumpServerToClient(4096);
  for (uint32_t streamPos = 0; streamPos < kNbStreams; ++streamPos) {
    EXPECT_TRUE(loop.receivedData((2U * streamPos) + 1U) == content) << streamPos;
  }
}

namespace {

// The download of a file whose loads from the disk last until the test ends them with onFileLoaded().
class Http2ProtocolHandlerFileLoad : public ::testing::Test {
 protected:
  Http2ProtocolHandlerFileLoad() {
    loop.serverConfig.maxFileLoadThreads = 1;
    loop.connect();
    test::g_preadv2_path_actions.setActions(filePath, {{-1, error::kWouldBlock}, {-1, error::kWouldBlock}});
    loop.request(1, MakeGetHeaders("/file"));
  }

  static Router MakeFileRouter(const std::string& filePath) {
    Router router;
    SetFileRoute(router, "/file", filePath);
    return router;
  }

  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard{test::g_preadv2_path_actions};
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile{tmpDir, std::string(2UL << 20U, 'f')};
  std::string filePath{tmpFile.filePath().string()};
  Router router{MakeFileRouter(filePath)};
  Http2ProtocolLoopback loop{router};
};

}  // namespace

// Once a write failed, the connection closes without waiting for its files, whose loads are ignored.
TEST_F(Http2ProtocolHandlerFileLoad, IgnoredOnceTheOutputIsDiscarded) {
  ASSERT_TRUE(loop.handler.isLoadingFile());
  loop.handler.discardPendingOutput();
  EXPECT_FALSE(loop.handler.isLoadingFile());
  EXPECT_FALSE(loop.handler.onFileLoaded(1, 0));
  EXPECT_FALSE(loop.handler.hasPendingOutput());
  EXPECT_EQ(test::g_preadv2_path_actions.size(filePath), 1U);  // no other load
}

// The time that a stream waits for the disk does not count in its idle timeout. The load of the region following the
// one that it waits to send, for lack of credit, does.
TEST_F(Http2ProtocolHandlerFileLoad, OnlyTheRegionToSendDelaysTheIdleTimeout) {
  const auto expireIdleTimeout = [this] {
    loop.advanceTime(loop.serverConfig.http2.streamIdleTimeout + std::chrono::seconds{1});
    EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    loop.pumpServerToClient();
    loop.pumpClientToServer();  // the acknowledgement of the PING of the sweep
  };
  expireIdleTimeout();
  EXPECT_TRUE(loop.streamResets.empty());

  EXPECT_TRUE(loop.handler.onFileLoaded(1, 0));
  loop.pumpServerToClient();
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  ASSERT_TRUE(loop.handler.isLoadingFile());

  expireIdleTimeout();
  EXPECT_EQ(loop.streamResets, (StreamResets{{1U, ErrorCode::Cancel}}));
}
#endif

TEST(Http2ProtocolHandler, MiddlewareShortCircuitFileSendFailureLogsAndReleasesStream) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile(tmpDir, std::string(1000, 'M'));
  const auto filePath = tmpFile.filePath().string();

  Router router;
  router.addRequestMiddleware([filePath](HttpRequestView&) {
    File fd(filePath);
    // Shrink the file out from under the just-opened fd. HttpResponse::file() captures the
    // length at construction time; the bytes actually available on disk are now smaller, so
    // the synchronous readAt() inside sendResponse() hits EOF (readCount == 0) immediately.
    std::filesystem::resize_file(filePath, 10);
    return MiddlewareResult::ShortCircuit(HttpResponse(200).file(std::move(fd), "application/octet-stream"));
  });

  bool handlerCalled = false;
  router.setPath(http::Method::GET, "/test", [&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // The middleware short-circuits -> sendResponse -> short read -> InternalError: the [[unlikely]] log::error branch
  // of applyRequestMiddleware fires.
  loop.sendHeaders(1, MakeGetHeaders("/test"));
  loop.pumpClientToServer();

  EXPECT_FALSE(handlerCalled);  // short-circuited before reaching the route handler
  loop.pumpServerToClient();    // drain whatever partial output was queued before the failure
}

}  // namespace aeronet::http2
