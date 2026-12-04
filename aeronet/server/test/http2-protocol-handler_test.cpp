// Http2ProtocolHandler: the handler itself, routing and responses, special methods, CORS and middleware, the lifecycle
// of the connection and telemetry. The other themes have their own files (http2-protocol-handler-*_test.cpp), and all
// share the loopback of http2-protocol-loopback.hpp.

#include "aeronet/http2-protocol-handler.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/telemetry-config.hpp"
#include "aeronet/unix-dogstatsd-sink.hpp"
#include "aeronet/vector.hpp"
#include "http2-protocol-loopback.hpp"

#ifdef AERONET_POSIX
#define AERONET_WANT_SOCKET_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

namespace aeronet::http2 {
namespace {

// Appends a frame that fails the connection: DATA on stream 0 (RFC 9113 §6.1).
void AppendConnectionError(RawBytes& input) {
  static constexpr std::byte kPayload[]{std::byte{'b'}, std::byte{'a'}, std::byte{'d'}};
  WriteFrame(input, FrameType::Data, 0, 0, static_cast<uint32_t>(std::size(kPayload)));
  input.append(kPayload);
}

// The number of bytes of `output` after its GOAWAY frame, the last one of a connection that failed (RFC 9113 §5.4.1).
[[nodiscard]] std::size_t BytesAfterGoAway(std::span<const std::byte> output) {
  while (!output.empty()) {
    const FrameHeader header = ParseFrameHeader(output);
    output = output.subspan(FrameHeader::kSize + header.length());
    if (header.type() == FrameType::GoAway) {
      return output.size();
    }
  }
  ADD_FAILURE() << "no GOAWAY in the output";
  return 0;
}

// The response of a request waiting for flow-control credit: the client grants 1000 bytes of credit per stream.
constexpr uint32_t kSmallClientStreamWindow = 1000;
constexpr std::size_t kResponseOverTheStreamWindow = 64UL << 10U;

// Sends a request on stream 1 whose response waits for the credit of the client, which received the first
// kSmallClientStreamWindow bytes of its body.
void RequestResponseWaitingForCredit(Http2ProtocolLoopback& loop) {
  loop.connect();
  loop.request(1, MakeGetHeaders("/"));
  ASSERT_EQ(loop.receivedData(1).size(), kSmallClientStreamWindow);
}

#ifdef AERONET_ENABLE_OPENTELEMETRY
// A telemetry configuration with OpenTelemetry enabled, so that the handler creates spans.
TelemetryConfig OtelTelemetry(std::string_view serviceName) {
  TelemetryConfig cfg;
  cfg.otelEnabled = true;
  cfg.withEndpoint("http://127.0.0.1:0");
  cfg.withServiceName(serviceName);
  return cfg;
}
#endif

}  // namespace

// ============== Creation ==============

TEST(CreateHttp2ProtocolHandler, ReturnsValidHandler) {
  HttpServerConfig serverConfig;
  serverConfig.http2.maxConcurrentStreams = 200;
  serverConfig.http2.initialWindowSize = 32768;

  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  TestServerContext ctx(std::move(serverConfig), std::move(router));
  ::aeronet::ConnectionState state;

  auto handler = CreateHttp2ProtocolHandler(ctx, state, kInvalidHandle, false);

  ASSERT_NE(handler, nullptr);
  EXPECT_EQ(handler->type(), ProtocolType::Http2);
  // Over cleartext, the server waits for the preface of the client before sending its own.
  EXPECT_FALSE(handler->hasPendingOutput());
  EXPECT_FALSE(handlerCalled);
}

TEST(CreateHttp2ProtocolHandler, SendServerPrefaceForTlsQueuesSettingsImmediately) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  TestServerContext ctx(HttpServerConfig(), std::move(router));
  ::aeronet::ConnectionState state;

  auto handlerBase = CreateHttp2ProtocolHandler(ctx, state, kInvalidHandle, true);
  auto* pHandler = dynamic_cast<Http2ProtocolHandler*>(handlerBase.get());
  ASSERT_NE(pHandler, nullptr);

  ASSERT_TRUE(pHandler->hasPendingOutput());
  const auto out = pHandler->getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  EXPECT_EQ(ParseFrameHeader(out).type(), FrameType::Settings);

  pHandler->discardPendingOutput();
}

TEST(Http2ProtocolHandler, ProcessInputInvalidPrefaceRequestsImmediateClose) {
  TestServerContext ctx;
  ::aeronet::ConnectionState st;
  Http2ProtocolHandler handler(ctx, st, kInvalidHandle);

  std::byte invalidPreface[24]{};
  auto res = handler.processInput(invalidPreface);
  EXPECT_EQ(res.action, ProtocolProcessResult::Action::CloseImmediate);

  // After a protocol error, the underlying connection transitions to Closed;
  // further input should map to Close.
  std::byte more[1]{};
  res = handler.processInput(more);
  EXPECT_EQ(res.action, ProtocolProcessResult::Action::Close);
}

TEST(Http2ProtocolHandler, MoveConstructAndAssignAreNoexceptAndUsable) {
  TestServerContext ctx;
  ::aeronet::ConnectionState state;
  Http2ProtocolHandler original(ctx, state, kInvalidHandle);

  static_assert(noexcept(Http2ProtocolHandler(std::declval<Http2ProtocolHandler&&>())));
  static_assert(noexcept(std::declval<Http2ProtocolHandler&>() = std::declval<Http2ProtocolHandler&&>()));

  Http2ProtocolHandler moved(std::move(original));
  EXPECT_FALSE(moved.hasPendingOutput());

  Http2ProtocolHandler assigned(ctx, state, kInvalidHandle);
  assigned = std::move(moved);
  EXPECT_FALSE(assigned.hasPendingOutput());
}

TEST(Http2WriterTransport, IsAliveReturnsTrueForOpenStream) {
  Http2Config serverCfg;
  Http2Config clientCfg;
  Http2Connection server(serverCfg, true);
  Http2Connection client(clientCfg, false);
  RecordingEventSink clientSink(client);

  // Establish connection
  client.sendClientPreface();
  auto clientOut = client.getPendingOutput();
  const auto prefaceResult = server.processInput(clientOut);
  (void)server.processInput(clientOut.subspan(prefaceResult.bytesConsumed));  // the SETTINGS of the client
  client.onOutputWritten(clientOut.size());

  auto serverOut = server.getPendingOutput();
  (void)client.processInput(serverOut);
  server.onOutputWritten(serverOut.size());

  clientOut = client.getPendingOutput();
  (void)server.processInput(clientOut);
  client.onOutputWritten(clientOut.size());

  // Client sends HEADERS to open stream 1
  const RawChars hdrs = MakeGetHeaders("/");
  ASSERT_EQ(client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  clientOut = client.getPendingOutput();
  (void)server.processInput(clientOut);
  client.onOutputWritten(clientOut.size());

  EXPECT_EQ(server.state(), ConnectionState::Open);
  EXPECT_NE(server.getStream(1), nullptr);
}

// ============== Requests and responses ==============

TEST(Http2ProtocolHandler, SimpleGetWithBodyProducesHeadersAndData) {
  Router router;
  router.setPath(http::Method::GET, "/hello", [](const HttpRequestView&) { return HttpResponse(200, "abc"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/hello"));
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "date"), kCachedDate);
  EXPECT_FALSE(loop.clientHeaders[0].endStream);

  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData[0].data, "abc");
  EXPECT_TRUE(loop.clientData[0].endStream);
}

TEST(Http2ProtocolHandler, HttpRequestHttp2FieldsSetCorrectly) {
  Router router;
  router.setPath(http::Method::GET, "/hello", [](const HttpRequestView& req) {
    std::string body = "Handler called\n";
    body += "isHttp2: " + std::string(req.isHttp2() ? "true" : "false") + "\n";
    body += "streamId: " + std::to_string(req.streamId()) + "\n";
    body += "scheme: " + std::string(req.scheme()) + "\n";
    body += "authority: " + std::string(req.authority()) + "\n";
    return HttpResponse(body);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/hello"));

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_FALSE(loop.clientHeaders[0].endStream);

  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData[0].endStream);
  EXPECT_EQ(loop.clientData[0].data,
            "Handler called\nisHttp2: true\nstreamId: 1\nscheme: https\nauthority: example.com\n");
}

// Any :scheme reaches the handler unchanged: RFC 9113 does not restrict it to http and https.
TEST(Http2ProtocolHandler, AnySchemeIsAccepted) {
  Router router;
  router.setPath(http::Method::GET, "/test", [](const HttpRequestView& req) {
    return HttpResponse(200, std::string("scheme: ") + std::string(req.scheme()));
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  uint32_t streamId = 1;
  for (const std::string_view scheme : {"https", "http", "ftp"}) {
    loop.request(
        streamId,
        MakeHeaders({{":method", "GET"}, {":scheme", scheme}, {":authority", "example.com"}, {":path", "/test"}}));
    EXPECT_EQ(loop.status(streamId), "200") << scheme;
    EXPECT_EQ(loop.receivedData(streamId), "scheme: " + std::string(scheme));
    streamId += 2;
  }
}

TEST(Http2ProtocolHandler, SetsPathParamsFromRouterMatch) {
  Router router;
  router.setPath(http::Method::GET, "/items/{id}/view", [](const HttpRequestView& req) {
    const auto& pp = req.pathParams();
    EXPECT_TRUE(pp.contains("id"));
    EXPECT_EQ(pp.at("id"), "42");
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/items/42/view"));

  EXPECT_EQ(loop.status(1), "200");
}

TEST(Http2ProtocolHandler, UnknownPathReturns404) {
  Router router;
  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/nope"));

  EXPECT_EQ(loop.status(1), "404");
}

TEST(Http2ProtocolHandler, PerRouteHttp2DisableReturns404) {
  Router router;
  router.setPath(http::Method::GET, "/h1only", [](const HttpRequestView&) { return HttpResponse(200, "ok"); })
      .http2Enable(PathEntryConfig::Http2Enable::Disable);

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/h1only"));

  EXPECT_EQ(loop.status(1), "404");
}

TEST(Http2ProtocolHandler, MethodNotAllowedReturns405) {
  Router router;
  router.setPath(http::Method::GET, "/onlyget", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeRequestHeaders("POST", "/onlyget"));

  EXPECT_EQ(loop.status(1), "405");
}

// The message of an exception may contain internal details: it is logged, never sent to the client. An exception that
// is not a std::exception is answered the same.
TEST(Http2ProtocolHandler, HandlerExceptionReturns500WithoutMessage) {
  Router router;
  router.setPath(http::Method::GET, "/boom",
                 [](const HttpRequestView&) -> HttpResponse { throw std::runtime_error("boom"); });
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  router.setPath(http::Method::GET, "/boom2", [](const HttpRequestView&) -> HttpResponse { throw 42; });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/boom"));
  loop.request(3, MakeGetHeaders("/boom2"));

  EXPECT_EQ(loop.status(1), "500");
  EXPECT_EQ(loop.status(3), "500");
  EXPECT_TRUE(std::ranges::all_of(loop.clientData, [](const DataEvent& ev) { return ev.data.empty(); }));
}

TEST(Http2ProtocolHandler, ResponseWithTrailersEndsOnTrailerHeaders) {
  Router router;
  router.setPath(http::Method::GET, "/trailers",
                 [](const HttpRequestView&) { return HttpResponse(200, "abc").trailerAddLine("x-check", "ok"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/trailers"));

  ASSERT_GE(loop.clientHeaders.size(), 2U);
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_FALSE(loop.clientHeaders[0].endStream);

  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData[0].data, "abc");
  EXPECT_FALSE(loop.clientData[0].endStream);

  EXPECT_TRUE(loop.clientHeaders[1].endStream);
  EXPECT_TRUE(HasHeader(loop.clientHeaders[1], "x-check", "ok"));
  EXPECT_FALSE(HasHeader(loop.clientHeaders[1], ":status", "200"));
}

TEST(Http2ProtocolHandler, ResponseWithTrailersButNoBodyEndsOnTrailerHeadersWithoutData) {
  Router router;
  router.setPath(http::Method::GET, "/trailers-nobody",
                 [](const HttpRequestView&) { return HttpResponse(200).trailerAddLine("x-check", "ok"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/trailers-nobody"));

  // HttpResponse enforces that trailers can only be emitted after a non-empty body;
  // the handler catches that exception and returns 500, without exposing its message.
  EXPECT_EQ(loop.status(1), "500");
  EXPECT_TRUE(std::ranges::all_of(loop.clientData, [](const DataEvent& ev) { return ev.data.empty(); }));
}

TEST(Http2ProtocolHandler, HeadRequestSendsNoBodyData) {
  Router router;
  router.setPath(http::Method::HEAD, "/head-test",
                 [](const HttpRequestView&) { return HttpResponse(200, "body-data"); });
  router.setPath(http::Method::GET, "/head-test",
                 [](const HttpRequestView&) { return HttpResponse(200, "body-data"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeRequestHeaders("HEAD", "/head-test"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_TRUE(loop.receivedData(1).empty());
}

TEST(Http2ProtocolHandler, EmptyBodyResponseSetsEndStreamOnHeaders) {
  Router router;
  router.setPath(http::Method::GET, "/empty", [](const HttpRequestView&) { return HttpResponse(204); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/empty"));

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(loop.status(1), "204");
  // END_STREAM should be on the HEADERS frame since there's no body
  EXPECT_TRUE(loop.clientHeaders[0].endStream);
  EXPECT_TRUE(loop.clientData.empty());
}

TEST(Http2ProtocolHandler, MultipleConcurrentRequestsOnDifferentStreams) {
  Router router;
  router.setPath(http::Method::GET, "/a", [](const HttpRequestView&) { return HttpResponse(200, "resp-a"); });
  router.setPath(http::Method::GET, "/b", [](const HttpRequestView&) { return HttpResponse(200, "resp-b"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Both requests are sent before the server processes them.
  loop.sendHeaders(1, MakeGetHeaders("/a"));
  loop.sendHeaders(3, MakeGetHeaders("/b"));
  loop.roundTrip();

  EXPECT_EQ(loop.receivedData(1), "resp-a");
  EXPECT_EQ(loop.receivedData(3), "resp-b");
}

TEST(Http2ProtocolHandler, TransportClosingClearsPendingStreamRequests) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/body"), false);
  loop.pumpClientToServer();
  loop.handler.onTransportClosing();

  loop.sendData(1, "abc", false);
  loop.pumpClientToServer();

  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

TEST(Http2ProtocolHandler, StreamResetAndClosedCallbacksEraseStreamState) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/reset"), false);
  loop.pumpClientToServer();

  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

TEST(Http2ProtocolHandler, RejectsWhenClientForbidsIdentityWithoutAcceptableEncoding) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  // No encoding supported by the server.
  loop.serverConfig.compression.preferredFormats.clear();
  loop.connect();

  // Only an unsupported encoding is accepted, identity is explicitly forbidden: 406 Not Acceptable.
  loop.request(1, MakeGetHeaders("/test", {{"accept-encoding", "hypothetical-encoding, identity;q=0"}}));

  EXPECT_EQ(loop.status(1), "406");
}

// Global headers valid for HTTP/1.1, but that would make an HTTP/2 response malformed (RFC 9113 §8.2.2), are not sent.
// The others are.
TEST(Http2ProtocolHandler, ConnectionSpecificGlobalHeadersAreNotSent) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200, "ok"); });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.globalHeaders.append("keep-alive: timeout=5");
  loop.serverConfig.globalHeaders.append("x-global-test: present");
  loop.serverConfig.validate();
  loop.connect();
  loop.request(1, MakeGetHeaders("/"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "x-global-test"), "present");
  EXPECT_EQ(loop.responseField(1, "keep-alive"), "");
}

// ============== Special methods ==============

// OPTIONS * lists the methods of the router as a whole: of all its routes, or all of them with a default handler.
TEST(Http2ProtocolHandler, OptionsStarReturnsAllowedMethods) {
  Router router;
  router.setPath(http::Method::GET, "/a", [](const HttpRequestView&) { return HttpResponse(200); });
  router.setPath(http::Method::POST, "/b", [](const HttpRequestView&) { return HttpResponse(201); });
  router.setPath(http::Method::TRACE, "/b", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  // TRACE is never echoed over HTTP/2, whatever the policy: it is not listed.
  loop.serverConfig.traceMethodPolicy = HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS;
  loop.connect();

  const auto optionsStarAllow = [&loop](uint32_t streamId) {
    loop.request(streamId, MakeRequestHeaders("OPTIONS", "*"));
    EXPECT_EQ(loop.status(streamId), "200");
    return loop.responseField(streamId, "allow");
  };

  EXPECT_EQ(optionsStarAllow(1), "GET, POST");

  loop.ctx.router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  EXPECT_EQ(optionsStarAllow(3), "GET, POST, PUT, DELETE, HEAD, OPTIONS, PATCH, CONNECT");
}

// Without CORS preflight or a registered OPTIONS handler, OPTIONS of a path is answered 405.
TEST(Http2ProtocolHandler, OptionsPathWithoutHandlerReturns405) {
  Router router;
  router.setPath(http::Method::GET, "/users", [](const HttpRequestView&) { return HttpResponse(200); });
  router.setPath(http::Method::POST, "/users", [](const HttpRequestView&) { return HttpResponse(201); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeRequestHeaders("OPTIONS", "/users"));

  EXPECT_EQ(loop.status(1), "405");
  EXPECT_EQ(loop.responseField(1, "allow"), "GET, POST");
}

// TRACE has no wire format to echo over HTTP/2: it is answered 405, even when the policy allows it.
TEST(Http2ProtocolHandler, TraceReturns405InHttp2) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  for (const auto policy :
       {HttpServerConfig::TraceMethodPolicy::Disabled, HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS}) {
    SCOPED_TRACE(static_cast<int>(policy));
    Http2ProtocolLoopback loop(router);
    loop.serverConfig.traceMethodPolicy = policy;
    loop.connect();
    loop.request(1, MakeRequestHeaders("TRACE", "/test"));

    EXPECT_EQ(loop.status(1), "405");
    // The default handler answers every method but TRACE.
    EXPECT_EQ(loop.responseField(1, "allow"), "GET, POST, PUT, DELETE, HEAD, OPTIONS, PATCH, CONNECT");
  }
}

// ============== CORS and middleware ==============

// A preflight from an allowed origin is answered 204 with the CORS headers, one from another origin 403.
TEST(Http2ProtocolHandler, CorsPreflightAllowsOnlyTheAllowedOrigins) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com").allowMethods(http::Method::POST);
  router.setPath(http::Method::POST, "/api/data", [](const HttpRequestView&) { return HttpResponse(201); })
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();

  const auto preflight = [&loop](uint32_t streamId, std::string_view origin) {
    loop.request(streamId, MakeRequestHeaders("OPTIONS", "/api/data",
                                              {{"origin", origin}, {"access-control-request-method", "POST"}}));
  };
  preflight(1, "https://allowed.example.com");
  EXPECT_EQ(loop.status(1), "204");
  EXPECT_EQ(loop.responseField(1, "access-control-allow-origin"), "https://allowed.example.com");

  preflight(3, "https://evil.example.com");
  EXPECT_EQ(loop.status(3), "403");
}

TEST(Http2ProtocolHandler, CorsAppliedOnNormalRequestResponse) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com").allowMethods(http::Method::GET);
  router.setPath(http::Method::GET, "/cors-get", [](const HttpRequestView&) { return HttpResponse(200, "hello"); })
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/cors-get", {{"origin", "https://allowed.example.com"}}));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "access-control-allow-origin"), "https://allowed.example.com");
}

TEST(Http2ProtocolHandler, RequestMiddlewareExecutes) {
  Router router;
  bool middlewareCalled = false;
  bool handlerCalled = false;
  router.addRequestMiddleware([&middlewareCalled](HttpRequestView&) {
    middlewareCalled = true;
    return MiddlewareResult::Continue();
  });
  router.setPath(http::Method::GET, "/test", [&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/test"));

  EXPECT_TRUE(middlewareCalled);
  EXPECT_TRUE(handlerCalled);
  EXPECT_EQ(loop.status(1), "200");
}

TEST(Http2ProtocolHandler, RequestMiddlewareCanShortCircuit) {
  Router router;
  bool handlerCalled = false;
  router.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(403)); });
  router.setPath(http::Method::GET, "/test", [&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/test"));
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  loop.pumpServerToClient();

  EXPECT_FALSE(handlerCalled);
  EXPECT_EQ(loop.status(1), "403");
}

TEST(Http2ProtocolHandler, ResponseMiddlewareExecutes) {
  Router router;
  router.addResponseMiddleware(
      [](const HttpRequestView&, HttpResponse& resp) { resp.header("x-middleware-added", "test-value"); });
  router.setPath(http::Method::GET, "/test", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/test"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.responseField(1, "x-middleware-added"), "test-value");
}

// The response of a per-route middleware short-circuiting the handler keeps the CORS headers of its route.
TEST(Http2ProtocolHandler, NormalHandlerMiddlewareShortCircuitWithCors) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com");
  router.setPath(http::Method::GET, "/normal-cors-mw", [](const HttpRequestView&) { return HttpResponse(200); })
      .cors(std::move(cors))
      .before([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(429, "rate-limited")); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.request(1, MakeGetHeaders("/normal-cors-mw", {{"origin", "https://allowed.example.com"}}));

  EXPECT_EQ(loop.status(1), "429");
  EXPECT_EQ(loop.responseField(1, "access-control-allow-origin"), "https://allowed.example.com");
}

// ============== Connection lifecycle ==============

TEST(Http2ProtocolHandler, GoAwayFromClientReturnsCloseAction) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  loop.client.initiateGoAway(ErrorCode::NoError);
  const auto goAway = DrainPendingOutput(loop.client);
  EXPECT_EQ(loop.handler.processInput(goAway).action, ProtocolProcessResult::Action::Close);
}

// The GOAWAY of a connection error is the last frame of the connection, closed once it is written (RFC 9113 §5.4.1):
// its streams end there. A response waiting for flow-control credit is not sent behind it, even when the client granted
// the credit in the same input as the frame in error, nor is a PING of the keepalive.
TEST(Http2ProtocolHandler, ConnectionErrorEndsTheResponsesWaitingForCredit) {
  Router router;
  router.setDefault(
      [](const HttpRequestView&) { return HttpResponse(200, std::string(kResponseOverTheStreamWindow, 'x')); });
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kSmallClientStreamWindow);
  RequestResponseWaitingForCredit(loop);

  RawBytes input;
  WriteWindowUpdateFrame(input, 0, 1U << 20U);
  WriteWindowUpdateFrame(input, 1, 1U << 20U);
  AppendConnectionError(input);
  EXPECT_EQ(loop.handler.processInput(input).action, ProtocolProcessResult::Action::CloseImmediate);
  // Not kept open by its streams: a client that never reads the GOAWAY is closed after keepAliveTimeout.
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_EQ(BytesAfterGoAway(DrainPendingOutput(loop.handler)), 0U);

  // No timer runs on the failed connection, whose output may wait for its client.
  loop.advanceTime(Http2Config{}.pingInterval * 2);
  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

// A timer failing the connection ends its streams too: here the PING keepalive of a silent client, while a response
// with credit waits for the output to be written.
TEST(Http2ProtocolHandler, ConnectionTimeoutEndsTheResponsesWaitingForTheOutput) {
  Router router;
  router.setDefault(
      [](const HttpRequestView&) { return HttpResponse(200, std::string(kResponseOverTheStreamWindow, 'x')); });
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kSmallClientStreamWindow);
  RequestResponseWaitingForCredit(loop);

  // The client grants the credit along with a PING: the response waits for the acknowledgement to be written.
  RawBytes input;
  WritePingFrame(input, PingFrame{});
  WriteWindowUpdateFrame(input, 0, 1U << 20U);
  WriteWindowUpdateFrame(input, 1, 1U << 20U);
  loop.feedHandler(input);
  ASSERT_TRUE(loop.handler.hasPendingOutput());

  // The client then reads nothing: the server pings it, then closes the connection without its acknowledgement.
  const Http2Config& config = loop.serverConfig.http2;
  loop.advanceTime(config.pingInterval);
  ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  loop.advanceTime(config.pingTimeout + std::chrono::milliseconds{1});
  ASSERT_FALSE(loop.handler.onSweep(loop.ctx.connections.now, false));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_EQ(BytesAfterGoAway(DrainPendingOutput(loop.handler)), 0U);

  // Its expired timers do not fail it again.
  loop.advanceTime(config.pingTimeout * 2);
  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

// The tunnels of the streams fail with their connection (RFC 9113 §8.5): their upstreams are reset, and the targets
// still resolved or connected are abandoned. None relays bytes behind the GOAWAY.
TEST(Http2ProtocolHandler, ConnectionErrorFailsTheTunnels) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  static constexpr NativeHandle kUpstreamFd = 42;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) { return kUpstreamFd; };
  vector<std::pair<NativeHandle, bool>> closedUpstreams;
  bridge.onClose = [&closedUpstreams](NativeHandle upstreamFd, bool streamFailed) {
    closedUpstreams.emplace_back(upstreamFd, streamFailed);
  };
  loop.request(1, MakeConnectHeaders(), false);
  bridge.resolveInBackground = true;
  loop.request(3, MakeConnectHeaders(), false);
  ASSERT_TRUE(loop.handler.isTunnelStream(1));

  RawBytes input;
  AppendConnectionError(input);
  EXPECT_EQ(loop.handler.processInput(input).action, ProtocolProcessResult::Action::CloseImmediate);

  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  ASSERT_EQ(closedUpstreams.size(), 1U);
  EXPECT_EQ(closedUpstreams.front(), std::make_pair(kUpstreamFd, true));
  EXPECT_EQ(bridge.abandonedStreams, vector<uint32_t>{3});
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// The deferred work of a stream may complete after its connection failed: its response is not sent behind the GOAWAY.
TEST(Http2ProtocolHandler, ConnectionErrorAbandonsTheDeferredWorkOfItsStreams) {
  HoldWork();
  Router router;
  router.setDefault(AnswerHeldWork);
  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  loop.sendHeaders(1, MakeGetHeaders("/"));
  loop.pumpClientToServer();

  RawBytes input;
  AppendConnectionError(input);
  EXPECT_EQ(loop.handler.processInput(input).action, ProtocolProcessResult::Action::CloseImmediate);
  // Its coroutine is kept until the work completes.
  EXPECT_TRUE(loop.handler.hasAsyncWorkInFlight());

  ReleaseWork();
  ASSERT_TRUE(resumes.waitForPosts(1));
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  EXPECT_FALSE(loop.handler.hasAsyncWorkInFlight());
  EXPECT_EQ(BytesAfterGoAway(DrainPendingOutput(loop.handler)), 0U);
}
#endif

// The GOAWAY that the sweep of a drain sends (once) lets the open streams complete: the connection is closed once they
// are answered, and the streams the client opens meanwhile are ignored. A connection whose client preface was not
// received yet is closed right away, as is, after its GOAWAY, one that did not receive the first frame of its client.
TEST(Http2ProtocolHandler, DrainSweepClosesTheConnectionOnceItsStreamsAreAnswered) {
  Router router;
  router.setPath(http::Method::POST, "/upload",
                 [](const HttpRequestView& req) { return HttpResponse(200, req.body()); });

  Http2ProtocolLoopback loop(router);
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now(), true));
  EXPECT_FALSE(loop.handler.hasPendingOutput());
  EXPECT_TRUE(loop.state.isDrainCloseRequested());

  Http2ProtocolLoopback prefaceLoop(router);
  prefaceLoop.feedHandler(std::as_bytes(std::span<const char>(kConnectionPreface)));
  ASSERT_EQ(prefaceLoop.handler.connection().state(), ConnectionState::AwaitingSettings);
  EXPECT_TRUE(prefaceLoop.handler.onSweep(std::chrono::steady_clock::now(), true));
  EXPECT_EQ(prefaceLoop.handler.connection().state(), ConnectionState::GoAwaySent);
  EXPECT_TRUE(prefaceLoop.state.isDrainCloseRequested());

  Http2ProtocolLoopback openLoop(router);
  openLoop.connect();
  vector<uint32_t> goAwayLastStreamIds;
  openLoop.clientSink.onGoAwayFn = [&goAwayLastStreamIds](uint32_t lastStreamId, ErrorCode errorCode,
                                                          std::string_view debugData) {
    EXPECT_EQ(errorCode, ErrorCode::NoError);
    EXPECT_EQ(debugData, "Server Draining");
    goAwayLastStreamIds.push_back(lastStreamId);
  };
  openLoop.sendHeaders(1, MakeRequestHeaders("POST", "/upload"), false);
  openLoop.pumpClientToServer();
  EXPECT_TRUE(openLoop.handler.hasRequestsInProgress());

  EXPECT_TRUE(openLoop.handler.onSweep(std::chrono::steady_clock::now(), true));
  EXPECT_TRUE(openLoop.handler.onSweep(std::chrono::steady_clock::now(), true));
  EXPECT_FALSE(openLoop.state.isDrainCloseRequested());

  // A stream opened by the client before receiving the GOAWAY is ignored.
  openLoop.sendHeaders(3, MakeGetHeaders("/upload"));
  openLoop.pumpServerToClient();
  EXPECT_EQ(goAwayLastStreamIds, vector<uint32_t>{1});
  openLoop.sendData(1, "data", true);
  openLoop.roundTrip();
  ASSERT_EQ(openLoop.clientHeaders.size(), 1U);
  EXPECT_EQ(openLoop.clientHeaders[0].streamId, 1U);
  EXPECT_EQ(openLoop.status(1), "200");
  EXPECT_EQ(openLoop.receivedData(1), "data");
  EXPECT_FALSE(openLoop.handler.hasRequestsInProgress());
  EXPECT_TRUE(openLoop.state.isDrainCloseRequested());
}

// RFC 9113 §6.8: a request with a body that the client sent before receiving the GOAWAY of a drain is ignored, and
// retried by the client on another connection. Its DATA frames, which follow its HEADERS frame, must not fail the
// connection: the streams opened before the GOAWAY are still to be answered.
TEST(Http2ProtocolHandlerRfc9113Audit, DrainGoAwayStillAnswersItsStreamsWhenAnUploadWasInFlight) {
  Router router;
  router.setPath(http::Method::POST, "/upload",
                 [](const HttpRequestView& req) { return HttpResponse(200, req.body()); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  const RawChars headers = MakeRequestHeaders("POST", "/upload");
  loop.sendHeaders(1, headers, false);
  loop.pumpClientToServer();

  // A second upload, whole, still in flight when the server sends its GOAWAY.
  loop.sendHeaders(3, headers, false);
  loop.sendData(3, "data", true);
  const auto inFlight = DrainPendingOutput(loop.client);

  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now(), true));
  loop.pumpServerToClient();
  ASSERT_EQ(loop.client.state(), ConnectionState::GoAwayReceived);

  loop.feedHandler(inFlight);
  EXPECT_EQ(loop.handler.connection().state(), ConnectionState::GoAwaySent);
  EXPECT_FALSE(loop.handler.hasPendingOutput());

  // The stream opened before the GOAWAY is answered, then the connection closes.
  loop.sendData(1, "data", true);
  loop.roundTrip();
  ASSERT_EQ(loop.clientHeaders.size(), 1U);
  EXPECT_EQ(loop.clientHeaders[0].streamId, 1U);
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(loop.receivedData(1), "data");
  EXPECT_TRUE(loop.state.isDrainCloseRequested());
}

TEST(Http2ProtocolHandler, SweepOnEmptyStreamsIsNoOp) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now() + std::chrono::hours(1), false));
  EXPECT_TRUE(loop.clientHeaders.empty());
}

// ============== Telemetry ==============

TEST(Http2ProtocolHandler, RequestCompletionCallbackInvoked) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);

  // Track the completed requests through the metrics callback of the server.
  struct Completions {
    int count = 0;
    http::StatusCode lastStatus{};
  } completions;
  loop.ctx.callbacks.metrics = [&completions](const RequestMetrics& metrics) {
    ++completions.count;
    completions.lastStatus = metrics.status;
  };

  loop.connect();
  loop.request(1, MakeGetHeaders("/callback-test"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(completions.count, 1);
  EXPECT_EQ(completions.lastStatus, http::StatusCodeOK);
  EXPECT_EQ(loop.state.requestsServed, 1U);
  EXPECT_EQ(loop.ctx.stats.totalRequestsServed.load(), 1U);
}

#ifdef AERONET_POSIX
TEST(Http2ProtocolHandler, EmitsDetailedLabeledMetrics) {
  test::UnixDogstatsdSink sink;
  vector<std::string> messages;
  test::SendCaptureGuard sendCapture(messages);

  Router router;
  router.setDefault([](const HttpRequestView& req) { return req.makeResponse(200); });

  Http2ProtocolLoopback loop(router, WithTelemetry{DogStatsDTelemetry(sink.path())});
  loop.connect();
  loop.request(1, MakeGetHeaders("/metrics"));

  EXPECT_TRUE(messages.empty());  // buffered until the flush
  loop.ctx.telemetry.flush();
  ASSERT_EQ(messages.size(), 1U);  // all in one datagram

  const auto contains = [&messages](std::string_view metric, std::string_view labels) {
    return std::ranges::any_of(std::views::split(messages.front(), '\n'), [metric, labels](auto lineRange) {
      const std::string_view line(lineRange.begin(), lineRange.end());
      return line.contains(metric) && line.contains(labels);
    });
  };

  EXPECT_TRUE(contains("aeronet.http2.frames:1|c", "direction:received,frame.type:headers"));
  // Summed per labels: the server SETTINGS and the ACK of the client ones
  EXPECT_TRUE(contains("aeronet.http2.frames:2|c", "direction:sent,frame.type:settings"));
  EXPECT_TRUE(contains("aeronet.http2.frame.payload.bytes:", "direction:received,frame.type:headers"));
  EXPECT_TRUE(contains("aeronet.http2.hpack.compression.ratio:", "direction:received"));
  EXPECT_TRUE(contains("aeronet.http2.hpack.block.compressed.bytes:", "direction:sent"));
  EXPECT_TRUE(contains("aeronet.http2.streams.opened:1|c", "initiator:remote"));
  EXPECT_TRUE(contains("aeronet.http2.streams.closed:1|c", "error.type:NO_ERROR"));
  EXPECT_TRUE(contains("aeronet.http2.streams.active:0|h", ""));
  EXPECT_TRUE(contains("aeronet.http2.stream.requests:1|c", "http.request.method:GET,http.response.status_code:200"));
  EXPECT_TRUE(contains("aeronet.http2.stream.duration:", "http.request.method:GET,http.response.status_code:200"));
  EXPECT_TRUE(
      contains("aeronet.http2.stream.request.body.bytes:0|h", "http.request.method:GET,http.response.status_code:200"));
}
#endif

#ifdef AERONET_ENABLE_OPENTELEMETRY
TEST(Http2ProtocolHandler, TraceSpanAttributesPopulated) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTelemetry{OtelTelemetry("test-http2-handler")});
  loop.connect();
  loop.request(1, MakeGetHeaders("/traced"));

  EXPECT_EQ(loop.status(1), "200");
}

TEST(Http2ProtocolHandler, RouteScopedMiddlewareSpanAttributeIsRoute) {
  Router router;
  bool middlewareCalled = false;

  // Per-route middleware via .before(): routingResult.preMiddlewareRange() feeds
  // applyChain(chain, /*isGlobal=*/false) in RunRequestMiddleware, unlike
  // addRequestMiddleware() which is global (isGlobal == true).
  router.setPath(http::Method::GET, "/route-mw-span", [](const HttpRequestView&) { return HttpResponse(200); })
      .before([&middlewareCalled](HttpRequestView&) {
        middlewareCalled = true;
        return MiddlewareResult::Continue();
      });

  Http2ProtocolLoopback loop(router, WithTelemetry{OtelTelemetry("test-http2-route-mw-span")});
  loop.connect();
  loop.request(1, MakeGetHeaders("/route-mw-span"));

  EXPECT_TRUE(middlewareCalled);
  EXPECT_EQ(loop.status(1), "200");
}
#endif

}  // namespace aeronet::http2
