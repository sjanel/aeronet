// Http2ProtocolHandler: the async handlers (RequestTask) - their completion, their deferred work resumed by the event
// loop, their timeouts, and the slots kept by the work of the streams that they outlive.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-task.hpp"
#include "aeronet/router.hpp"
#include "aeronet/unix-dogstatsd-sink.hpp"
#include "aeronet/vector.hpp"
#include "http2-protocol-loopback.hpp"

#ifdef AERONET_POSIX
#define AERONET_WANT_SOCKET_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

namespace aeronet::http2 {
namespace {

// An async handler answering 200 with the result of its deferred work, which completes at once.
RequestTask<HttpResponse> AnswerDeferredWork(HttpRequestView& req) {
  const int result = co_await req.deferWork([] { return 1; });
  co_return HttpResponse(200, std::to_string(result));
}

// The number of calls of CountedHeldWork().
std::atomic<int> gNbHandlerCalls;

// AnswerHeldWork(), counting its calls in gNbHandlerCalls.
RequestTask<HttpResponse> CountedHeldWork(HttpRequestView& req) {
  gNbHandlerCalls.fetch_add(1, std::memory_order_relaxed);
  const int result = co_await req.deferWork([] {
    WaitUntilWorkReleased();
    return 1;
  });
  co_return HttpResponse(200, std::to_string(result));
}

// Sends the request 'headers' on stream 1, whose async handler defers its work once: waits for the post of the work,
// resumes the handler and delivers its answer to the client.
void RequestAndResumeDeferredWork(Http2ProtocolLoopback& loop, AsyncResumeRecorder& resumes, const RawChars& headers) {
  const int nbPosts = resumes.nbPosts() + 1;
  loop.sendHeaders(1, headers);
  loop.pumpClientToServer();
  ASSERT_TRUE(resumes.waitForPosts(nbPosts));
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  loop.pumpServerToClient();
}

// Whether the stream `streamId` was refused (REFUSED_STREAM).
[[nodiscard]] bool WasRefused(const Http2ProtocolLoopback& loop, uint32_t streamId) {
  return std::ranges::contains(loop.streamResets, StreamReset(streamId, ErrorCode::RefusedStream));
}

}  // namespace

// ============== Completion ==============

TEST(Http2ProtocolHandler, AsyncHandlerRunsToCompletion) {
  Router router;
  router.setPath(http::Method::GET, "/async",
                 [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse("async-ok"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "date"), kCachedDate);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData[0].data, "async-ok");
}

// A handler awaiting the body of a request that has none, or an empty one, is answered.
TEST(Http2ProtocolHandler, AsyncHandlerAwaitsTheBodyOfARequestWithoutBody) {
  Router router;
  router.setPath(http::kAllMethods, "/whole", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_return HttpResponse(200, "[" + std::string(co_await req.bodyAwaitable()) + "]");
  });
  router.setPath(http::kAllMethods, "/chunk", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_return HttpResponse(200, "[" + std::string(co_await req.readBodyAsync()) + "]");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  uint32_t streamId = 1;
  for (const std::string_view path : {"/whole", "/chunk"}) {
    SCOPED_TRACE(path);
    loop.request(streamId, MakeGetHeaders(path));
    EXPECT_EQ(loop.status(streamId), "200");
    streamId += 2;

    loop.sendHeaders(streamId, MakeRequestHeaders("POST", path), false);
    loop.sendData(streamId, "", true);
    loop.roundTrip();
    EXPECT_EQ(loop.status(streamId), "200");
    streamId += 2;
  }
  ASSERT_EQ(loop.clientData.size(), 4U);
  for (const DataEvent& event : loop.clientData) {
    EXPECT_EQ(event.data, "[]");
  }
}

TEST(Http2ProtocolHandler, AsyncHandlerInvalidTaskReturns500) {
  Router router;
  router.setPath(http::Method::GET, "/async-invalid", [](HttpRequestView&) -> RequestTask<HttpResponse> { return {}; });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async-invalid"));

  EXPECT_EQ(loop.status(1), "500");
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData[0].data, "Async handler inactive");
}

// An exception thrown by an async handler, a std::exception or not, is answered 500.
TEST(Http2ProtocolHandler, AsyncHandlerExceptionReturns500) {
  Router router;
  router.setPath(http::Method::GET, "/async-boom",
                 [](HttpRequestView&) -> RequestTask<HttpResponse> { throw std::runtime_error("async boom"); });
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  router.setPath(http::Method::GET, "/async-boom2", [](HttpRequestView&) -> RequestTask<HttpResponse> { throw 42; });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async-boom"));
  loop.request(3, MakeGetHeaders("/async-boom2"));

  EXPECT_EQ(loop.status(1), "500");
  EXPECT_EQ(loop.status(3), "500");
}

TEST(Http2ProtocolHandler, ResumeAsyncTaskByInvalidHandleReturnsFalse) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // No async task pending: the lookup of the handle finds nothing.
  std::coroutine_handle<> fakeHandle = std::coroutine_handle<>::from_address(nullptr);
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(fakeHandle));
}

// The lookup of a handle visits the streams without async task: here one whose streamed body waits for flow-control
// credit.
TEST(Http2ProtocolHandler, ResumeAsyncTaskByHandleWithNonAsyncStreamSkips) {
  Router router;
  bool handlerCalled = false;
  router.setPath(http::Method::GET, "/sync",
                 StreamingHandler{[&handlerCalled](const HttpRequestView&, HttpResponseWriter& writer) {
                   handlerCalled = true;
                   writer.status(http::StatusCode{200});
                   // More than the stream window: the stream stays alive with a pending streaming send.
                   writer.writeBody(std::string(70000, 'X'));
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/sync"));
  loop.pumpClientToServer();

  std::coroutine_handle<> fakeHandle = std::coroutine_handle<>::from_address(reinterpret_cast<void*>(0xDEAD));
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(fakeHandle));
  EXPECT_TRUE(handlerCalled);

  // Drain remaining data
  loop.pumpServerToClient();
  loop.pumpClientToServer();
  loop.pumpServerToClient();
}

// ============== Routes: CORS, middleware, HTTP/2 disabled ==============

TEST(Http2ProtocolHandler, AsyncHandlerCorsApplied) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com").allowMethods(http::Method::GET);
  router
      .setPath(http::Method::GET, "/async-cors",
               [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(200, "async-cors-ok"); })
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async-cors", {{"origin", "https://allowed.example.com"}}));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "access-control-allow-origin"), "https://allowed.example.com");
}

TEST(Http2ProtocolHandler, AsyncHandlerRequestMiddlewareShortCircuit) {
  Router router;
  bool handlerCalled = false;
  router.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(403)); });
  router.setPath(http::Method::GET, "/async-mw", [&handlerCalled](HttpRequestView&) -> RequestTask<HttpResponse> {
    handlerCalled = true;
    co_return HttpResponse(200, "should not reach");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async-mw"));

  EXPECT_FALSE(handlerCalled);
  EXPECT_EQ(loop.status(1), "403");
}

TEST(Http2ProtocolHandler, AsyncHandlerResponseMiddlewareApplied) {
  Router router;
  router.addResponseMiddleware(
      [](const HttpRequestView&, HttpResponse& resp) { resp.header("x-async-mw", "applied"); });
  router.setPath(http::Method::GET, "/async-resp-mw",
                 [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(200, "resp-mw-test"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async-resp-mw"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "x-async-mw"), "applied");
}

// The response of a per-route middleware short-circuiting the handler keeps the CORS headers of its route.
TEST(Http2ProtocolHandler, AsyncHandlerMiddlewareShortCircuitWithCors) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com");
  router
      .setPath(http::Method::GET, "/async-cors-mw",
               [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(200, "should not reach"); })
      .cors(std::move(cors))
      .before([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(401, "auth-required")); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async-cors-mw", {{"origin", "https://allowed.example.com"}}));

  EXPECT_EQ(loop.status(1), "401");
  EXPECT_EQ(loop.responseField(1, "access-control-allow-origin"), "https://allowed.example.com");
}

TEST(Http2ProtocolHandler, AsyncHandlerHttp2DisableReturns404) {
  Router router;
  router
      .setPath(http::Method::GET, "/async-h1",
               [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(200); })
      .http2Enable(PathEntryConfig::Http2Enable::Disable);

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async-h1"));

  EXPECT_EQ(loop.status(1), "404");
}

// ============== Deferred work ==============

TEST(Http2ProtocolHandler, AsyncHandlerDeferWorkSuspendsAndResumes) {
  Router router;
  router.setPath(http::Method::GET, "/async-defer", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int result = co_await req.deferWork([] { return 42; });
    co_return HttpResponse(200, std::to_string(result));
  });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();
  RequestAndResumeDeferredWork(loop, resumes, MakeGetHeaders("/async-defer"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.receivedData(1), "42");
}

// A body received in a single DATA frame is read from the input (see SingleFrameBodyIsReadFromTheInput), which does not
// outlive the suspension of an async handler: it reads a copy, from the position left by the request middleware.
TEST(Http2ProtocolHandler, AsyncHandlerBodyOutlivesTheInput) {
  static constexpr std::size_t kMiddlewareReadSize = 100;
  static constexpr std::size_t kHandlerReadSize = 1000;
  const std::string body = MakePatternedBody(5000);

  Router router;
  router.setPath(http::Method::POST, "/body", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const std::string_view bodyBefore = req.body();
    co_await req.deferWork([] { return 1; });
    co_return HttpResponse(200, std::string(bodyBefore) + std::string(req.body()));
  });
  router
      .setPath(http::Method::POST, "/chunks",
               [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 const std::string_view first = co_await req.readBodyAsync(kHandlerReadSize);
                 co_await req.deferWork([] { return 1; });
                 std::string received(first);
                 while (req.hasMoreBody()) {
                   received += co_await req.readBodyAsync(kHandlerReadSize);
                 }
                 co_return HttpResponse(200, received);
               })
      .before([](HttpRequestView& req) {
        EXPECT_EQ(req.readBody(kMiddlewareReadSize).size(), kMiddlewareReadSize);
        return MiddlewareResult::Continue();
      });

  for (const auto& [path, expected] : {
           std::pair<std::string_view, std::string>{"/body", body + body},
           std::pair<std::string_view, std::string>{"/chunks", body.substr(kMiddlewareReadSize)},
       }) {
    for (const bool singleFrame : {true, false}) {
      Http2ProtocolLoopback loop(router);
      AsyncResumeRecorder resumes(loop);
      loop.connect();
      loop.sendHeaders(1, MakeRequestHeaders("POST", path), false);
      if (!singleFrame) {
        loop.sendData(1, std::string_view(body).substr(0, 10), false);
      }
      loop.sendData(1, std::string_view(body).substr(singleFrame ? 0 : 10), true);
      auto input = DrainPendingOutput(loop.client);
      loop.feedHandler(input);
      std::ranges::fill(input, std::byte{'X'});

      ASSERT_TRUE(resumes.waitForPosts(1));
      ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
      loop.pumpServerToClient();
      EXPECT_EQ(loop.status(1), "200");
      EXPECT_EQ(loop.receivedData(1), expected) << path << ' ' << singleFrame;
    }
  }
}

// CORS and response middleware are applied on async completion.
TEST(Http2ProtocolHandler, AsyncHandlerDeferWorkWithCorsAndMiddleware) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://async-defer.example.com");
  router
      .setPath(http::Method::GET, "/async-defer-cors",
               [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 const int result = co_await req.deferWork([] { return 99; });
                 co_return HttpResponse(200, std::to_string(result));
               })
      .cors(std::move(cors))
      .after([](const HttpRequestView&, HttpResponse& resp) { resp.header("x-after-mw", "done"); });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();
  RequestAndResumeDeferredWork(loop, resumes,
                               MakeGetHeaders("/async-defer-cors", {{"origin", "https://async-defer.example.com"}}));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "access-control-allow-origin"), "https://async-defer.example.com");
  EXPECT_EQ(loop.responseField(1, "x-after-mw"), "done");
}

#ifdef AERONET_WINDOWS
#pragma warning(push)
#pragma warning(disable : 4702)
#endif

// onAsyncTaskCompleted() catches the exception of the resumed coroutine and answers 500.
TEST(Http2ProtocolHandler, AsyncHandlerDeferWorkExceptionInCompletedHandler) {
  Router router;
  router.setPath(http::Method::GET, "/async-defer-throw", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    (void)co_await req.deferWork([] { return 1; });
    throw std::runtime_error("post-defer explosion");
    co_return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();
  RequestAndResumeDeferredWork(loop, resumes, MakeGetHeaders("/async-defer-throw"));

  EXPECT_EQ(loop.status(1), "500");
}

// Same for an exception that is not a std::exception, caught by catch (...).
TEST(Http2ProtocolHandler, AsyncHandlerDeferWorkThrowsNonStdExceptionOnCompletion) {
  Router router;
  router.setPath(http::Method::GET, "/async-defer-throw-int", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    (void)co_await req.deferWork([] { return 1; });
    throw 42;  // NOLINT(bugprone-std-exception-baseclass)
    co_return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();
  RequestAndResumeDeferredWork(loop, resumes, MakeGetHeaders("/async-defer-throw-int"));

  EXPECT_EQ(loop.status(1), "500");
}

#ifdef AERONET_WINDOWS
#pragma warning(pop)
#endif

TEST(Http2ProtocolHandler, AsyncHandlerDoubleDeferWorkSuspendsResumesAndCompletes) {
  Router router;
  router.setPath(http::Method::GET, "/async-double-defer", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int r1 = co_await req.deferWork([] { return 10; });
    const int r2 = co_await req.deferWork([] { return 20; });
    co_return HttpResponse(200, std::to_string(r1 + r2));
  });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/async-double-defer"));
  loop.pumpClientToServer();

  // The first work completes: the coroutine resumes, then suspends again on the second one (the re-suspend path of
  // resumeAsyncTask()).
  ASSERT_TRUE(resumes.waitForPosts(1));
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));

  // The second one completes: the coroutine completes and sends the response.
  ASSERT_TRUE(resumes.waitForPosts(2));
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  loop.pumpServerToClient();

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.receivedData(1), "30");
}

// ============== Timeouts (per-route request timeout) ==============

TEST(Http2ProtocolHandler, SweepAsyncTimeoutSends408) {
  using namespace std::chrono_literals;
  Router router;
  router.setPath(http::Method::GET, "/async-slow", AnswerDeferredWork).timeout(1ms);

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/async-slow"));
  loop.pumpClientToServer();
  ASSERT_TRUE(resumes.waitForPosts(1));

  // Instead of resuming, sweep with a far-future time to trigger the deadline
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now() + 10s, false));
  loop.pumpServerToClient();

  // The 408 ends the stream: no RST_STREAM may follow it on the closed stream (RFC 9113 §5.1).
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(loop.status(1), "408");
  EXPECT_TRUE(loop.clientHeaders.back().endStream);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// The 408 of a timed-out async stream is rejected when the pending output is at its limit (a client that sends PINGs
// and never reads their ACKs): the rejection answers 503 from the request, then owned by the task of the stream.
TEST(Http2ProtocolHandler, SweepAsyncTimeoutAtPendingOutputLimitSends503) {
  using namespace std::chrono_literals;
  Router router;
  router.setPath(http::Method::GET, "/async-slow", AnswerDeferredWork).timeout(1ms);

  static constexpr uint32_t kMaxOutboundBufferBytes = 1024;
  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/async-slow"));
  loop.pumpClientToServer();
  ASSERT_TRUE(resumes.waitForPosts(1));

  // The server queues one PING ACK per PING, and stops reading at the output limit.
  static constexpr int kNbPings = 128;
  for (int pingPos = 0; pingPos < kNbPings; ++pingPos) {
    loop.client.sendPing(PingFrame{});
  }
  const auto pings = DrainPendingOutput(loop.client);
  const auto res = loop.handler.processInput(pings);
  ASSERT_LT(res.bytesConsumed, pings.size());
  ASSERT_GE(loop.handler.pendingOutputSize(), kMaxOutboundBufferBytes);

  // The deadline of stream 1 expires: its 408 does not fit in the pending output.
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now() + 10s, false));
  loop.pumpServerToClient();

  const auto resp = std::ranges::find(loop.clientHeaders, 1U, &HeaderEvent::streamId);
  ASSERT_NE(resp, loop.clientHeaders.end());
  EXPECT_EQ(GetHeaderValue(*resp, ":status"), "503");
  EXPECT_TRUE(resp->endStream);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
}

TEST(Http2ProtocolHandler, SweepKeepsTheTaskOfATimedOutStreamUntilItsWorkCompletes) {
  using namespace std::chrono_literals;
  // The work of the handler runs until released: it is still running when its stream times out.
  HoldWork();

  const std::string body(100000, 'B');
  Router router;
  router.setPath(http::Method::GET, "/body", [&body](const HttpRequestView&) { return HttpResponse(200, body); });
  router.setPath(http::Method::GET, "/async-slow", AnswerHeldWork).timeout(1ms);

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  // A response larger than the stream window exhausts it, the rest of its body waiting for credit.
  loop.sendHeaders(1, MakeGetHeaders("/body"));
  loop.sendHeaders(3, MakeGetHeaders("/async-slow"));
  loop.roundTrip();
  ASSERT_NE(loop.handler.connection().getStream(1), nullptr);
  ASSERT_EQ(loop.handler.connection().getStream(1)->sendWindow(), 0);
  EXPECT_TRUE(loop.handler.hasAsyncWorkInFlight());

  // Stream 3 times out while its work runs: answered 408, without credit.
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now() + 10s, false));
  loop.pumpServerToClient();
  const auto resp = std::ranges::find(loop.clientHeaders, 3U, &HeaderEvent::streamId);
  ASSERT_NE(resp, loop.clientHeaders.end());
  EXPECT_EQ(GetHeaderValue(*resp, ":status"), "408");
  EXPECT_TRUE(resp->endStream);
  EXPECT_TRUE(loop.streamResets.empty());

  // Its task is kept for the work, then destroyed when the work completes.
  EXPECT_TRUE(loop.handler.hasAsyncWorkInFlight());
  ReleaseWork();
  ASSERT_TRUE(resumes.waitForPosts(1));
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  EXPECT_FALSE(loop.handler.hasAsyncWorkInFlight());

  // The body of stream 1 completes once credited.
  loop.client.sendWindowUpdate(1, static_cast<uint32_t>(body.size()));
  loop.roundTrip();
  EXPECT_EQ(loop.receivedData(1), body);
}

TEST(Http2ProtocolHandler, SweepNoExpiryDoesNothing) {
  using namespace std::chrono_literals;
  Router router;
  router.setPath(http::Method::GET, "/async-ok", AnswerDeferredWork).timeout(1h);

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/async-ok"));
  loop.pumpClientToServer();
  ASSERT_TRUE(resumes.waitForPosts(1));

  // The deadline (in 1 hour) is not reached: no 408.
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now(), false));
  loop.pumpServerToClient();
  EXPECT_TRUE(std::ranges::none_of(loop.clientHeaders,
                                   [](const HeaderEvent& ev) { return GetHeaderValue(ev, ":status") == "408"; }));

  // Clean up: resume the coroutine so the stream is properly released
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  loop.pumpServerToClient();
}

// ============== Work outliving its stream ==============

TEST(Http2ProtocolHandler, FailureOfTheConnectionDropsTheResponsesOfTheRunningWork) {
  // They would follow a frame possibly cut by the failure.
  HoldWork();
  Router router;
  router.setPath(http::Method::GET, "/async-slow", AnswerHeldWork);
  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();
  loop.request(1, MakeGetHeaders("/async-slow"));
  EXPECT_TRUE(loop.handler.isAwaitingDeferredWork());

  loop.handler.onInputProcessingException();
  EXPECT_FALSE(loop.handler.isAwaitingDeferredWork());
  EXPECT_TRUE(loop.handler.hasAsyncWorkInFlight());

  ReleaseWork();
  ASSERT_TRUE(resumes.waitForPosts(1));
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  EXPECT_FALSE(loop.handler.hasAsyncWorkInFlight());
  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

TEST(Http2ProtocolHandler, OrphanedAsyncTasksCountAgainstMaxConcurrentStreams) {
  // The work of the handler runs until released: it outlives the resets of its streams.
  HoldWork();
  gNbHandlerCalls.store(0, std::memory_order_relaxed);

  Router router;
  router.setPath(http::Method::GET, "/async-slow", CountedHeldWork);
  router.setPath(http::Method::GET, "/sync", [](const HttpRequestView&) { return HttpResponse(200, "ok"); });

  static constexpr uint32_t kMaxConcurrentStreams = 3;
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kDefaultInitialWindowSize,
                             kMaxConcurrentStreams);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  const RawChars slowHeaders = MakeGetHeaders("/async-slow");
  const RawChars syncHeaders = MakeGetHeaders("/sync");
  const auto resetStream = [&loop](uint32_t streamId) {
    loop.client.sendRstStream(streamId, ErrorCode::Cancel);
    loop.pumpClientToServer();
  };

  // The work of two reset streams still runs, in two of the three slots.
  loop.request(1, slowHeaders);
  loop.request(3, slowHeaders);
  resetStream(1);
  resetStream(3);

  // The last slot is still available...
  loop.request(5, slowHeaders);
  EXPECT_EQ(gNbHandlerCalls.load(std::memory_order_relaxed), 3);
  EXPECT_FALSE(WasRefused(loop, 5));

  // ... but not a fourth one, while the connection only has two open streams.
  loop.request(7, slowHeaders);
  EXPECT_EQ(gNbHandlerCalls.load(std::memory_order_relaxed), 3);
  EXPECT_TRUE(WasRefused(loop, 7));

  // A stream reset while its work runs keeps its slot, and the limit applies to every route.
  resetStream(5);
  loop.request(9, syncHeaders);
  EXPECT_TRUE(WasRefused(loop, 9));

  // The slot of a task comes back when the completion of its work is processed.
  ReleaseWork();
  ASSERT_TRUE(resumes.waitForPosts(3));
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  loop.request(11, syncHeaders);
  EXPECT_EQ(loop.status(11), "200");
  EXPECT_FALSE(WasRefused(loop, 11));
}

#ifdef AERONET_POSIX
TEST(Http2ProtocolHandler, RefusalBecauseOfOrphanedAsyncTasksIsCounted) {
  HoldWork();
  test::UnixDogstatsdSink sink;
  vector<std::string> messages;
  test::SendCaptureGuard sendCapture(messages);

  Router router;
  router.setPath(http::Method::GET, "/async-slow", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_await req.deferWork([] { WaitUntilWorkReleased(); });
    co_return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kDefaultInitialWindowSize, 1U, {},
                             DogStatsDTelemetry(sink.path()));
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  // The work of the reset stream still runs in the only slot: the next stream is refused.
  const RawChars headers = MakeGetHeaders("/async-slow");
  loop.request(1, headers);
  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();
  loop.request(3, headers);

  loop.ctx.telemetry.flush();
  EXPECT_TRUE(std::ranges::any_of(messages, [](const std::string& message) {
    return message.contains("aeronet.http2.streams.rejected_orphaned_async_tasks:1|c");
  }));

  ReleaseWork();
  ASSERT_TRUE(resumes.waitForPosts(1));
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
}
#endif

// "MadeYouReset" (CVE-2025-8671): a stream that the server resets for an error of the client, while the deferred work
// of its async handler runs, keeps its slot until the work completes, like a stream reset by the client (see
// OrphanedAsyncTasksCountAgainstMaxConcurrentStreams).
TEST(Http2ProtocolHandler, StreamsResetForPeerErrorsKeepTheSlotOfTheirRunningAsyncWork) {
  HoldWork();
  gNbHandlerCalls.store(0, std::memory_order_relaxed);

  Router router;
  router.setPath(http::Method::GET, "/async-slow", CountedHeldWork);

  static constexpr uint32_t kMaxConcurrentStreams = 2;
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kDefaultInitialWindowSize,
                             kMaxConcurrentStreams);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  // A WINDOW_UPDATE whose increment is 0 is a stream error (RFC 9113 §6.9): the server resets the stream.
  const auto makeServerResetStream = [&loop](uint32_t streamId) {
    RawBytes windowUpdate;
    WriteWindowUpdateFrame(windowUpdate, streamId, 0);
    loop.feedHandler(windowUpdate);
    loop.pumpServerToClient();
    EXPECT_TRUE(std::ranges::contains(loop.streamResets, StreamReset(streamId, ErrorCode::ProtocolError)));
  };

  // The work of the two streams still runs once the server has reset them: no stream is open, but none can be opened.
  const RawChars slowHeaders = MakeGetHeaders("/async-slow");
  loop.request(1, slowHeaders);
  loop.request(3, slowHeaders);
  makeServerResetStream(1);
  makeServerResetStream(3);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);

  loop.request(5, slowHeaders);
  EXPECT_EQ(gNbHandlerCalls.load(std::memory_order_relaxed), 2);
  EXPECT_TRUE(WasRefused(loop, 5));

  // The work must complete before the handler, which owns its coroutines, is destroyed.
  ReleaseWork();
  ASSERT_TRUE(resumes.waitForPosts(2));
}

// The completion of an async handler is checked against the pending-output limits, here already exceeded by the
// output of a tunnel that the client does not read: it is answered 503.
TEST(Http2ProtocolHandler, AsyncCompletionRejectedWhenTunnelBacklogAlreadyOverLimit) {
  Router router;
  router.setPath(http::Method::GET, "/async-slow2", AnswerDeferredWork);

  static constexpr uint32_t kMaxOutboundBufferBytes = 1024;  // the lowest cap; flow-control windows untouched
  Http2ProtocolLoopback loop(router, WithTunnelBridge{}, kMaxOutboundBufferBytes);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  // A CONNECT tunnel on stream 1, so that injectTunnelData() is usable.
  loop.tunnelBridge->onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return 42; };
  loop.request(1, MakeConnectHeaders(), false);
  ASSERT_TRUE(loop.handler.isTunnelStream(1));

  // The async GET on stream 3 suspends on its deferred work.
  loop.sendHeaders(3, MakeGetHeaders("/async-slow2"));
  loop.pumpClientToServer();
  ASSERT_TRUE(resumes.waitForPosts(1));

  // Inject tunnel data directly - bypassing the per-frame outputHighWaterMark throttle of processInput() - to push
  // pendingOutputSize() well past the tiny cap, undrained.
  const std::string payload(300, 'T');
  for (int i = 0; i < 5; ++i) {
    ASSERT_EQ(loop.handler.injectTunnelData(1, AsBytes(payload)), ErrorCode::NoError);
  }
  ASSERT_GT(loop.handler.pendingOutputSize(), kMaxOutboundBufferBytes);

  // The sendResponse() of onAsyncTaskCompleted() sees the retained output already over the limit, from the unread
  // tunnel bytes alone, before the size of this (tiny) response enters the calculation.
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  loop.pumpServerToClient();

  EXPECT_EQ(loop.status(3), "503");
}

}  // namespace aeronet::http2
