// The request pipeline scenarios run over HTTP/1.1 and over cleartext HTTP/2 (prior knowledge), through the aeronet
// HttpClient: both protocols must answer them the same way.
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/client-protocol.hpp"
#include "aeronet/clock-test-support.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/file.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/log-capture.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/static-file-config.hpp"
#include "aeronet/static-file-handler.hpp"
#include "aeronet/supported-accept-encoding.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/timestring.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-endpoint.hpp"
#include "aeronet/websocket-handler.hpp"
#endif

namespace aeronet {
namespace {

constexpr std::string_view kAllowedOrigin = "https://app.example";
constexpr std::string_view kDeniedOrigin = "https://evil.example";

HttpServerConfig MakeServerConfig() {
  HttpServerConfig cfg;
  cfg.withPollInterval(std::chrono::milliseconds{5});
  return cfg;
}

CorsPolicy MakeCorsPolicy() {
  CorsPolicy policy(CorsPolicy::Active::On);
  policy.allowOrigin(kAllowedOrigin).allowMethods(http::Method::GET | http::Method::POST);
  return policy;
}

// The response middleware tagging every response, to check that a response went through it.
void TagResponse(const HttpRequestView& /*request*/, HttpResponse& response) { response.headerAddLine("x-post", "1"); }

class ProtocolParity : public ::testing::TestWithParam<HttpVersionMode> {
 protected:
  explicit ProtocolParity(HttpServerConfig cfg = MakeServerConfig(), RouterConfig routerCfg = {})
      : ts(std::move(cfg), std::move(routerCfg)) {}

  [[nodiscard]] static HttpClient MakeClient() {
    HttpClientConfig cfg;
    cfg.withHttpVersion(GetParam());
    cfg.followRedirects = false;
    return HttpClient(std::move(cfg));
  }

  [[nodiscard]] std::string url(std::string_view target) const {
    return Format("http://127.0.0.1:{}{}", ts.port(), target);
  }

  // Sends the request built by 'build' from a client request to 'target' and returns the response.
  template <class Build>
  [[nodiscard]] HttpResponse send(http::Method method, std::string_view target, Build&& build) {
    HttpClient client = MakeClient();
    auto request = client.makeRequest(method, url(target));
    std::forward<Build>(build)(request);
    auto result = client.request(std::move(request));
    if (!result) {
      throw std::runtime_error(Format("request to {} failed", target));
    }
    return std::move(result).value();
  }

  [[nodiscard]] HttpResponse send(http::Method method, std::string_view target) {
    return send(method, target, [](auto&) {});
  }

  test::TestServer ts;
};

TEST_P(ProtocolParity, NotFound) {
  ts.router().addResponseMiddleware(TagResponse);
  const auto resp = send(http::Method::GET, "/missing");
  EXPECT_EQ(resp.status(), http::StatusCodeNotFound);
  EXPECT_EQ(resp.headerValueOrEmpty("x-post"), "1");
}

#ifdef AERONET_ENABLE_WEBSOCKET
// A GET without upgrade to a WebSocket endpoint: 426 with Upgrade over HTTP/1.1 (RFC 9110 §15.5.22), 404 over HTTP/2,
// which forbids the Upgrade header (RFC 9113 §8.2.2) and does not support WebSocket. Both go through the response
// middleware.
TEST_P(ProtocolParity, WebSocketEndpointWithoutUpgrade) {
  ts.postRouterUpdate([](Router& router) {
    router.addResponseMiddleware(TagResponse);
    router.setWebSocket("/ws", WebSocketEndpoint::WithCallbacks(websocket::WebSocketCallbacks{}));
  });
  const auto resp = send(http::Method::GET, "/ws");
  if (GetParam() == HttpVersionMode::Http2) {
    EXPECT_EQ(resp.status(), http::StatusCodeNotFound);
  } else {
    EXPECT_EQ(resp.status(), http::StatusCodeUpgradeRequired);
    EXPECT_EQ(resp.headerValueOrEmpty(http::Upgrade), "websocket");
  }
  EXPECT_EQ(resp.headerValueOrEmpty("x-post"), "1");
}
#endif

TEST_P(ProtocolParity, MethodNotAllowed) {
  ts.router().addResponseMiddleware(TagResponse);
  ts.router().setPath(http::Method::GET, "/get-only", [](const HttpRequestView&) { return HttpResponse("ok"); });
  const auto resp = send(http::Method::POST, "/get-only", [](auto& req) { req.body("data"); });
  EXPECT_EQ(resp.status(), http::StatusCodeMethodNotAllowed);
  EXPECT_EQ(resp.bodyInMemory(), http::ReasonMethodNotAllowed);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Allow), "GET");
  EXPECT_EQ(resp.headerValueOrEmpty("x-post"), "1");
}

// The Allow header of a 405 lists the methods of the route, whatever the kind of their handler (RFC 9110 §15.5.6).
TEST_P(ProtocolParity, MethodNotAllowedListsTheMethodsOfTheRoute) {
  ts.router().setPath(http::Method::GET | http::Method::PATCH, "/items/{id}",
                      [](const HttpRequestView&) { return HttpResponse("ok"); });
  ts.router().setPath(http::Method::PUT, "/items/{id}", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody("ok");
    writer.end();
  });
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  ts.router().setPath(http::Method::DELETE, "/items/{id}",
                      [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse("ok"); });
  static constexpr std::string_view kAllow = "GET, PUT, DELETE, PATCH";
#else
  static constexpr std::string_view kAllow = "GET, PUT, PATCH";
#endif
  const auto resp = send(http::Method::POST, "/items/42", [](auto& req) { req.body("data"); });
  EXPECT_EQ(resp.status(), http::StatusCodeMethodNotAllowed);
  EXPECT_EQ(resp.bodyInMemory(), http::ReasonMethodNotAllowed);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Allow), kAllow);
}

// TRACE, disabled by default, is answered 405 with the methods of its route, without TRACE: a TRACE handler is not
// called.
TEST_P(ProtocolParity, DisabledTraceListsTheMethodsOfTheRoute) {
  std::atomic<int> traceCalls{0};
  ts.router().setPath(http::Method::GET | http::Method::POST, "/res",
                      [](const HttpRequestView&) { return HttpResponse("ok"); });
  ts.router().setPath(http::Method::TRACE, "/res", [&traceCalls](const HttpRequestView&) {
    ++traceCalls;
    return HttpResponse("trace");
  });
  const auto resp = send(http::Method::TRACE, "/res");
  EXPECT_EQ(resp.status(), http::StatusCodeMethodNotAllowed);
  EXPECT_EQ(resp.bodyInMemory(), http::ReasonMethodNotAllowed);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Allow), "GET, POST");
  EXPECT_EQ(traceCalls.load(), 0);

  // A target without route supports no method: its Allow header is empty (RFC 9110 §10.2.1).
  const auto missing = send(http::Method::TRACE, "/missing");
  EXPECT_EQ(missing.status(), http::StatusCodeMethodNotAllowed);
  EXPECT_EQ(missing.headerValue(http::Allow), std::optional<std::string_view>(""));
}

TEST_P(ProtocolParity, HandlerExceptionAnswers500ThroughResponseMiddleware) {
  ts.router().addResponseMiddleware(TagResponse);
  ts.router().setPath(http::Method::GET, "/throw",
                      [](const HttpRequestView&) -> HttpResponse { throw std::runtime_error("boom"); });
  const auto resp = send(http::Method::GET, "/throw");
  EXPECT_EQ(resp.status(), http::StatusCodeInternalServerError);
  EXPECT_EQ(resp.headerValueOrEmpty("x-post"), "1");
}

TEST_P(ProtocolParity, RequestMiddlewareSeesPathAndQueryParameters) {
  std::mutex mutex;
  std::string seen;
  ts.router().addRequestMiddleware([&](HttpRequestView& req) {
    std::scoped_lock lock(mutex);
    seen = Format("{}|{}", req.pathParamValueOrEmpty("id"), req.queryParamValueOrEmpty("q"));
    return MiddlewareResult::Continue();
  });
  ts.router().setPath(http::Method::GET, "/items/{id}", [](const HttpRequestView& req) {
    return HttpResponse(Format("{}|{}", req.pathParamValueOrEmpty("id"), req.queryParamValueOrEmpty("q")));
  });
  const auto resp = send(http::Method::GET, "/items/42?q=abc");
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.bodyInMemory(), "42|abc");
  std::scoped_lock lock(mutex);
  EXPECT_EQ(seen, "42|abc");
}

// The cookies of a request reach the handler as one value, their cookie-pairs separated by "; " as in a single cookie
// field (RFC 6265 §4.2.1): repeated cookie fields are joined that way (RFC 9113 §8.2.3), including the fields in which
// the HTTP/2 client sends the cookies of its jar one by one, where the HTTP/1.1 client sends them in one line.
TEST_P(ProtocolParity, CookiesAreJoinedWithSemicolonAndSpace) {
  ts.router().setPath(http::Method::GET, "/cookies", [](const HttpRequestView& req) {
    return HttpResponse(std::string(req.headerValueOrEmpty(http::Cookie)));
  });
  const auto resp = send(http::Method::GET, "/cookies", [](auto& request) {
    request.headerAddLine(http::Cookie, "a=1").headerAddLine(http::Cookie, "b=2");
  });
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.bodyInMemory(), "a=1; b=2");

  HttpClientConfig cfg;
  cfg.withHttpVersion(GetParam()).withCookies();
  HttpClient client(std::move(cfg));
  ASSERT_TRUE(client.cookieJar().setCookie(url("/"), "c=3"));
  ASSERT_TRUE(client.cookieJar().setCookie(url("/"), "d=4"));
  const auto jarResp = client.get(url("/cookies"));
  ASSERT_TRUE(jarResp);
  EXPECT_EQ(jarResp->bodyInMemory(), "c=3; d=4");
}

TEST_P(ProtocolParity, ShortCircuitGoesThroughResponseMiddleware) {
  std::atomic<int> handlerCalls{0};
  ts.router().addRequestMiddleware([](HttpRequestView&) {
    return MiddlewareResult::ShortCircuit(HttpResponse(http::StatusCodeUnauthorized).body("authentication required"));
  });
  ts.router().addResponseMiddleware(TagResponse);
  ts.router().setPath(http::Method::GET, "/secret", [&handlerCalls](const HttpRequestView&) {
    ++handlerCalls;
    return HttpResponse("secret");
  });
  const auto resp = send(http::Method::GET, "/secret");
  EXPECT_EQ(resp.status(), http::StatusCodeUnauthorized);
  EXPECT_EQ(resp.bodyInMemory(), "authentication required");
  EXPECT_EQ(resp.headerValueOrEmpty("x-post"), "1");
  EXPECT_EQ(handlerCalls.load(), 0);
}

// A request with 'Expect: 100-continue' runs its request middleware once, before its body is sent, and its handler gets
// the body. One answered by the middleware does not need its body.
TEST_P(ProtocolParity, ExpectContinueRunsTheRequestMiddlewareOnceBeforeTheBody) {
  std::atomic<int> middlewareCalls{0};
  std::atomic<int> handlerCalls{0};
  ts.router().addRequestMiddleware([&middlewareCalls](HttpRequestView& req) {
    ++middlewareCalls;
    if (req.headerValueOrEmpty(http::Authorization).empty()) {
      return MiddlewareResult::ShortCircuit(HttpResponse(http::StatusCodeUnauthorized));
    }
    return MiddlewareResult::Continue();
  });
  ts.router().setPath(http::Method::POST, "/items/{id}", [&handlerCalls](const HttpRequestView& req) {
    ++handlerCalls;
    return HttpResponse(Format("{}|{}", req.pathParamValueOrEmpty("id"), req.body()));
  });

  const auto refused = send(http::Method::POST, "/items/42", [](auto& req) {
    req.headerAddLine(http::Expect, http::h100_continue);
    req.body("data");
  });
  EXPECT_EQ(refused.status(), http::StatusCodeUnauthorized);
  EXPECT_EQ(middlewareCalls.load(), 1);
  EXPECT_EQ(handlerCalls.load(), 0);

  const auto accepted = send(http::Method::POST, "/items/42", [](auto& req) {
    req.headerAddLine(http::Expect, http::h100_continue);
    req.headerAddLine(http::Authorization, "Bearer token");
    req.body("data");
  });
  EXPECT_EQ(accepted.status(), http::StatusCodeOK);
  EXPECT_EQ(accepted.bodyInMemory(), "42|data");
  EXPECT_EQ(middlewareCalls.load(), 2);
  EXPECT_EQ(handlerCalls.load(), 1);
}

TEST_P(ProtocolParity, MiddlewareMetricsCallbackFires) {
  std::atomic<int> nbPre{0};
  std::atomic<int> nbPost{0};
  ts.server.setMiddlewareMetricsCallback(
      [&](const MiddlewareMetrics& metrics) { ++(metrics.phase == MiddlewareMetrics::Phase::Pre ? nbPre : nbPost); });
  ts.router().addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  ts.router().addResponseMiddleware(TagResponse);
  ts.router()
      .setPath(http::Method::GET, "/metrics", [](const HttpRequestView&) { return HttpResponse("ok"); })
      .before([](HttpRequestView&) { return MiddlewareResult::Continue(); })
      .after(TagResponse);
  const auto resp = send(http::Method::GET, "/metrics");
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  // The callback runs before the response is sent.
  EXPECT_EQ(nbPre.load(), 2);
  EXPECT_EQ(nbPost.load(), 2);
}

// A middleware that answers the request is reported as such, and is the last request middleware called.
TEST_P(ProtocolParity, MiddlewareMetricsMarkShortCircuits) {
  std::mutex mutex;
  std::string recorded;  // a line per middleware call
  ts.server.setMiddlewareMetricsCallback([&mutex, &recorded](const MiddlewareMetrics& metrics) {
    const std::scoped_lock lock(mutex);
    recorded.append(Format("{} {} {} {}{}{}\n", metrics.requestPath,
                           metrics.phase == MiddlewareMetrics::Phase::Pre ? "pre" : "post",
                           metrics.isGlobal ? "global" : "route", metrics.index, metrics.streaming ? " streaming" : "",
                           metrics.shortCircuited ? " short-circuit" : ""));
  });
  const auto accept = [](HttpRequestView&) { return MiddlewareResult::Continue(); };
  const auto refuse = [](HttpRequestView&) {
    return MiddlewareResult::ShortCircuit(HttpResponse(http::StatusCodeForbidden));
  };
  ts.router().addRequestMiddleware(accept);
  ts.router().addRequestMiddleware([refuse](HttpRequestView& req) {
    return req.hasHeader("x-refuse") ? refuse(req) : MiddlewareResult::Continue();
  });
  ts.router().addResponseMiddleware(TagResponse);
  ts.router()
      .setPath(http::Method::GET, "/buffered", [](const HttpRequestView&) { return HttpResponse("not called"); })
      .before(accept)
      .before(refuse)
      .before(accept);
  ts.router()
      .setPath(http::Method::GET, "/streamed",
               [](const HttpRequestView&, HttpResponseWriter& writer) { writer.writeBody("not called"); })
      .before(refuse);

  const auto recordedBy = [&](std::string_view target, bool refusedGlobally) {
    const auto resp = send(http::Method::GET, target, [refusedGlobally](auto& req) {
      if (refusedGlobally) {
        req.headerAddLine("x-refuse", "1");
      }
    });
    EXPECT_EQ(resp.status(), http::StatusCodeForbidden);
    // The callback runs before the response is sent.
    const std::scoped_lock lock(mutex);
    return std::exchange(recorded, {});
  };
  EXPECT_EQ(recordedBy("/buffered", false),
            "/buffered pre global 0\n/buffered pre global 1\n"
            "/buffered pre route 0\n/buffered pre route 1 short-circuit\n"
            "/buffered post global 0\n");
  EXPECT_EQ(recordedBy("/streamed", false),
            "/streamed pre global 0 streaming\n/streamed pre global 1 streaming\n"
            "/streamed pre route 0 streaming short-circuit\n"
            "/streamed post global 0 streaming\n");
  EXPECT_EQ(recordedBy("/buffered", true),
            "/buffered pre global 0\n/buffered pre global 1 short-circuit\n/buffered post global 0\n");
}

// An exception ends the request middleware, the response being a 500, but not the response middleware.
TEST_P(ProtocolParity, MiddlewareMetricsMarkExceptions) {
  std::mutex mutex;
  std::string recorded;  // a line per middleware call
  ts.server.setMiddlewareMetricsCallback([&mutex, &recorded](const MiddlewareMetrics& metrics) {
    const std::scoped_lock lock(mutex);
    recorded.append(Format("{} {} {}{}{}\n", metrics.phase == MiddlewareMetrics::Phase::Pre ? "pre" : "post",
                           metrics.isGlobal ? "global" : "route", metrics.index, metrics.threw ? " threw" : "",
                           metrics.shortCircuited ? " short-circuit" : ""));
  });
  const auto accept = [](HttpRequestView&) { return MiddlewareResult::Continue(); };
  const auto serve = [](const HttpRequestView&) { return HttpResponse("served"); };
  ts.router().addRequestMiddleware([](HttpRequestView& req) {
    if (req.hasHeader("x-fail")) {
      throw 42;  // NOLINT(bugprone-std-exception-baseclass)
    }
    return MiddlewareResult::Continue();
  });
  ts.router().addRequestMiddleware(accept);
  ts.router().addResponseMiddleware(TagResponse);
  ts.router()
      .setPath(http::Method::GET, "/before", serve)
      .before([](HttpRequestView&) -> MiddlewareResult { throw std::runtime_error("boom"); })
      .before(accept);
  ts.router()
      .setPath(http::Method::GET, "/after", serve)
      .after([](const HttpRequestView&, HttpResponse&) { throw std::runtime_error("boom"); })
      .after([](const HttpRequestView&, HttpResponse&) { throw 42; });  // NOLINT(bugprone-std-exception-baseclass)

  const auto recordedBy = [&](std::string_view target, bool failsGlobally, http::StatusCode expectedStatus) {
    const auto resp = send(http::Method::GET, target, [failsGlobally](auto& req) {
      if (failsGlobally) {
        req.headerAddLine("x-fail", "1");
      }
    });
    EXPECT_EQ(resp.status(), expectedStatus);
    EXPECT_EQ(resp.bodyInMemory(), expectedStatus == http::StatusCodeOK ? "served" : "");
    EXPECT_EQ(resp.headerValueOrEmpty("x-post"), "1");
    // The callback runs before the response is sent.
    const std::scoped_lock lock(mutex);
    return std::exchange(recorded, {});
  };
  EXPECT_EQ(recordedBy("/before", false, http::StatusCodeInternalServerError),
            "pre global 0\npre global 1\npre route 0 threw\npost global 0\n");
  EXPECT_EQ(recordedBy("/before", true, http::StatusCodeInternalServerError), "pre global 0 threw\npost global 0\n");
  EXPECT_EQ(recordedBy("/after", false, http::StatusCodeOK),
            "pre global 0\npre global 1\npost route 0 threw\npost route 1 threw\npost global 0\n");
}

// The logs of a request escape the text that its client controls: a percent-encoded line break cannot forge a line.
TEST_P(ProtocolParity, LogsEscapeTheInputOfTheClient) {
  if (!test::LogCapture::kCapturesLogs) {
    GTEST_SKIP() << "the logs are not captured on this platform";
  }
  static constexpr std::string_view kEncoded = "a%0D%0Aforged%22";
  static constexpr std::string_view kEscaped = R"(a\r\nforged\")";

  // An exception quoting the path, as applications do.
  const auto fail = [](const HttpRequestView& req) { throw std::runtime_error(Format("cannot serve {}", req.path())); };
  const auto serve = [](const HttpRequestView&) { return HttpResponse("ok"); };
  ts.router().setPath(http::Method::GET, "/handler/{name}", [fail](const HttpRequestView& req) {
    fail(req);
    return HttpResponse("not reached");
  });
  ts.router().setPath(http::Method::GET, "/streaming/{name}",
                      [fail](const HttpRequestView& req, HttpResponseWriter&) { fail(req); });
  ts.router().setPath(http::Method::GET, "/before/{name}", serve).before([fail](HttpRequestView& req) {
    fail(req);
    return MiddlewareResult::Continue();
  });
  ts.router()
      .setPath(http::Method::GET, "/after/{name}", serve)
      .after([fail](const HttpRequestView& req, HttpResponse&) { fail(req); });
  ts.router().setPath(http::Method::GET, "/file/{name}", [](const HttpRequestView& req) {
    const File file(req.path());
    return HttpResponse(file ? "found" : "missing");
  });
  std::vector<std::string_view> routes{"handler", "streaming", "before", "after", "file"};
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Handlers failing before they return their task, then in their coroutine.
  ts.router().setPath(http::Method::GET, "/task/{name}", [fail](HttpRequestView& req) -> RequestTask<HttpResponse> {
    fail(req);
    return {};
  });
  ts.router().setPath(http::Method::GET, "/task-unknown/{name}", [](HttpRequestView&) -> RequestTask<HttpResponse> {
    throw 42;  // NOLINT(bugprone-std-exception-baseclass)
  });
  ts.router().setPath(http::Method::GET, "/task-invalid/{name}",
                      [](HttpRequestView&) -> RequestTask<HttpResponse> { return {}; });
  ts.router().setPath(http::Method::GET, "/coroutine/{name}",
                      [fail](HttpRequestView& req) -> RequestTask<HttpResponse> {
                        fail(req);
                        co_return HttpResponse("not reached");
                      });
  ts.router().setPath(http::Method::GET, "/coroutine-unknown/{name}",
                      [](HttpRequestView&) -> RequestTask<HttpResponse> {
                        throw 42;  // NOLINT(bugprone-std-exception-baseclass)
                        co_return HttpResponse("not reached");
                      });
  routes.insert(routes.end(), {"task", "task-unknown", "task-invalid", "coroutine", "coroutine-unknown"});
#endif

  test::LogCapture capture;
  for (std::string_view route : routes) {
    SCOPED_TRACE(route);
    HttpClient client = MakeClient();
    // The connection of a failed streaming response closes: only the logs are checked.
    [[maybe_unused]] const auto result = client.get(url(Format("/{}/{}", route, kEncoded)));
    const std::string logs = capture.take();
    EXPECT_TRUE(logs.contains(Format("/{}/{}", route, kEscaped))) << logs;
    EXPECT_FALSE(logs.contains("\nforged")) << logs;
  }
}

TEST_P(ProtocolParity, CorsDeniedOriginDoesNotRunHandler) {
  std::atomic<int> handlerCalls{0};
  ts.router().addResponseMiddleware(TagResponse);
  ts.router()
      .setPath(http::Method::POST, "/cors",
               [&handlerCalls](const HttpRequestView&) {
                 ++handlerCalls;
                 return HttpResponse("side effect");
               })
      .cors(MakeCorsPolicy());
  const auto denied = send(http::Method::POST, "/cors", [](auto& req) {
    req.headerAddLine(http::Origin, kDeniedOrigin);
    req.body("data");
  });
  EXPECT_EQ(denied.status(), http::StatusCodeForbidden);
  EXPECT_EQ(denied.headerValueOrEmpty("x-post"), "1");
  EXPECT_EQ(handlerCalls.load(), 0);

  const auto allowed = send(http::Method::POST, "/cors", [](auto& req) {
    req.headerAddLine(http::Origin, kAllowedOrigin);
    req.body("data");
  });
  EXPECT_EQ(allowed.status(), http::StatusCodeOK);
  EXPECT_EQ(allowed.headerValueOrEmpty(http::AccessControlAllowOrigin), kAllowedOrigin);
  EXPECT_EQ(handlerCalls.load(), 1);
}

TEST_P(ProtocolParity, CorsDeniedOriginDoesNotRunStreamingHandler) {
  std::atomic<int> handlerCalls{0};
  ts.router()
      .setPath(http::Method::POST, "/cors-stream",
               [&handlerCalls](const HttpRequestView&, HttpResponseWriter& writer) {
                 ++handlerCalls;
                 writer.writeBody("side effect");
                 writer.end();
               })
      .cors(MakeCorsPolicy());
  const auto resp = send(http::Method::POST, "/cors-stream", [](auto& req) {
    req.headerAddLine(http::Origin, kDeniedOrigin);
    req.body("data");
  });
  EXPECT_EQ(resp.status(), http::StatusCodeForbidden);
  EXPECT_EQ(handlerCalls.load(), 0);
}

TEST_P(ProtocolParity, StreamingResponseGoesThroughResponseMiddlewareAndCors) {
  ts.router().addResponseMiddleware(TagResponse);
  ts.router()
      .setPath(http::Method::GET, "/stream",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.writeBody("alpha-");
                 writer.writeBody("beta");
                 writer.end();
               })
      .cors(MakeCorsPolicy());
  const auto resp =
      send(http::Method::GET, "/stream", [](auto& req) { req.headerAddLine(http::Origin, kAllowedOrigin); });
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.bodyInMemory(), "alpha-beta");
  EXPECT_EQ(resp.headerValueOrEmpty("x-post"), "1");
  EXPECT_EQ(resp.headerValueOrEmpty(http::AccessControlAllowOrigin), kAllowedOrigin);
}

// The response to a request without Origin varies on Origin when the CORS headers depend on it (Fetch, "CORS protocol
// and HTTP caches"), buffered or streamed; a denied origin too.
TEST_P(ProtocolParity, CorsResponseToRequestWithoutOriginVariesOnOrigin) {
  ts.router()
      .setPath(http::Method::GET, "/cors-vary", [](const HttpRequestView&) { return HttpResponse("buffered"); })
      .cors(MakeCorsPolicy());
  ts.router()
      .setPath(http::Method::GET, "/cors-vary-stream",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.writeBody("streamed");
                 writer.end();
               })
      .cors(MakeCorsPolicy());
  for (std::string_view target : {"/cors-vary", "/cors-vary-stream"}) {
    SCOPED_TRACE(target);
    const auto resp = send(http::Method::GET, target);
    EXPECT_EQ(resp.status(), http::StatusCodeOK);
    EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), http::Origin);
    EXPECT_FALSE(resp.headerValue(http::AccessControlAllowOrigin).has_value());

    const auto denied =
        send(http::Method::GET, target, [](auto& req) { req.headerAddLine(http::Origin, kDeniedOrigin); });
    EXPECT_EQ(denied.status(), http::StatusCodeForbidden);
    EXPECT_EQ(denied.headerValueOrEmpty(http::Vary), http::Origin);
  }
}

// A 205 has no content (RFC 9110 §15.3.6), whatever the handler set: no body, no trailers, no Content-Type, and a
// Content-Length of 0 if any.
TEST_P(ProtocolParity, ResetContentDropsTheBody) {
  ts.router().setPath(http::Method::GET, "/buffered205", [](const HttpRequestView&) {
    HttpResponse resp(http::StatusCodeResetContent, "BODY-OF-RESPONSE");
    resp.trailerAddLine("x-trailer", "t").headerAddLine("x-custom", "kept");
    return resp;
  });
  ts.router().setPath(http::Method::GET, "/streamed205", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeResetContent);
    writer.headerAddLine("x-custom", "kept");
    writer.writeBody("STREAMED-BODY-OF-RESPONSE");
    writer.trailerAddLine("x-trailer", "t");
    writer.end();
  });
  for (std::string_view target : {"/buffered205", "/streamed205"}) {
    SCOPED_TRACE(target);
    const auto resp = send(http::Method::GET, target);
    EXPECT_EQ(resp.status(), http::StatusCodeResetContent);
    EXPECT_TRUE(resp.bodyInMemory().empty());
    EXPECT_EQ(resp.trailersSize(), 0U);
    EXPECT_EQ(resp.headerValueOrEmpty("x-custom"), "kept");
    EXPECT_EQ(resp.headerValue(http::ContentLength).value_or("0"), "0");
    EXPECT_FALSE(resp.headerValue(http::TransferEncoding).has_value());
    EXPECT_FALSE(resp.headerValue(http::ContentType).has_value());
  }
}

// The response middleware may change the status of a streamed response: the writer decides from the status it leaves
// whether the response has content. A 304 made from a 200 has none (over HTTP/1.1 its chunks were read as the next
// response, over HTTP/2 its DATA frames made it malformed), a 200 made from a 204 has the body written by the handler.
TEST_P(ProtocolParity, StatusSetByResponseMiddlewareDecidesTheStreamedContent) {
  ts.router()
      .setPath(http::Method::GET, "/to304",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.headerAddLine("x-custom", "kept");
                 writer.writeBody("streamed-body");
                 writer.trailerAddLine("x-trailer", "t");
                 writer.end();
               })
      .after([](const HttpRequestView&, HttpResponse& resp) { resp.status(http::StatusCodeNotModified); });
  ts.router()
      .setPath(http::Method::GET, "/to200",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCodeNoContent);
                 writer.writeBody("streamed-body");
                 writer.end();
               })
      .after([](const HttpRequestView&, HttpResponse& resp) { resp.status(http::StatusCodeOK); });

  const auto notModified = send(http::Method::GET, "/to304");
  EXPECT_EQ(notModified.status(), http::StatusCodeNotModified);
  EXPECT_TRUE(notModified.bodyInMemory().empty());
  EXPECT_EQ(notModified.trailersSize(), 0U);
  EXPECT_EQ(notModified.headerValueOrEmpty("x-custom"), "kept");
  EXPECT_FALSE(notModified.headerValue(http::ContentType).has_value());

  const auto ok = send(http::Method::GET, "/to200");
  EXPECT_EQ(ok.status(), http::StatusCodeOK);
  EXPECT_EQ(ok.bodyInMemory(), "streamed-body");
}

// keep-alive and proxy-connection are not reserved: a handler may set them for HTTP/1.1, whereas they would make an
// HTTP/2 response malformed (RFC 9113 §8.2.2), which HttpClient rejects.
TEST_P(ProtocolParity, ConnectionSpecificResponseFieldsAreOnlySentOverHttp1) {
  ts.router().setPath(http::Method::GET, "/normal", [](const HttpRequestView& req) {
    return req.makeResponse(200)
        .headerAddLine("keep-alive", "timeout=5")
        .headerAddLine("proxy-connection", "keep-alive")
        .headerAddLine("x-kept", "1");
  });
  ts.router().setPath(http::Method::GET, "/streaming", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.headerAddLine("keep-alive", "timeout=5");
    writer.headerAddLine("proxy-connection", "keep-alive");
    writer.headerAddLine("x-kept", "1");
    writer.writeBody("body");
    writer.end();
  });

  const bool overHttp1 = GetParam() == HttpVersionMode::Http1_1;
  for (const std::string_view target : {"/normal", "/streaming"}) {
    const auto resp = send(http::Method::GET, target);
    EXPECT_EQ(resp.status(), http::StatusCodeOK) << target;
    EXPECT_EQ(resp.headerValueOrEmpty("x-kept"), "1") << target;
    EXPECT_EQ(resp.headerValueOrEmpty("keep-alive"), overHttp1 ? "timeout=5" : "") << target;
    EXPECT_EQ(resp.headerValueOrEmpty("proxy-connection"), overHttp1 ? "keep-alive" : "") << target;
  }
}

// A streamed body that does not match its declared Content-Length (RFC 9110 §8.6) fails its writer. A shorter body is
// never taken for a complete response: the HTTP/1.1 connection closes before the declared length, the HTTP/2 stream is
// reset. Beyond the declared length, only the declared bytes are sent: complete over HTTP/1.1 (the connection then
// closes), reset over HTTP/2.
TEST_P(ProtocolParity, StreamedBodyNotMatchingItsDeclaredLengthFails) {
  ts.router().setPath(http::Method::GET, "/short", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(5);
    writer.writeBody("hel");
    writer.end();
  });
  ts.router().setPath(http::Method::GET, "/beyond", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(5);
    writer.writeBody("hello world");
    writer.end();
  });
  ts.router().setPath(http::Method::GET, "/exact", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(5);
    writer.writeBody("hel");
    writer.writeBody("lo");
    writer.end();
  });
  // 0 is a declared length (an empty body), not the absence of one.
  ts.router().setPath(http::Method::GET, "/empty", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(0);
    writer.end();
  });
  ts.router().setPath(http::Method::GET, "/empty-beyond", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(0);
    writer.writeBody("x");
    writer.end();
  });

  // A client per request: the HTTP/1.1 connection closes without being announced (the head was already sent), and its
  // close may come after the check of a pooled connection that a next request would make.
  EXPECT_FALSE(MakeClient().get(url("/short")));

  const auto beyond = MakeClient().get(url("/beyond"));
  if (GetParam() == HttpVersionMode::Http1_1) {
    ASSERT_TRUE(beyond);
    EXPECT_EQ(beyond->bodyInMemory(), "hello");
  } else {
    EXPECT_FALSE(beyond);
  }

  const auto exact = MakeClient().get(url("/exact"));
  ASSERT_TRUE(exact);
  EXPECT_EQ(exact->bodyInMemory(), "hello");

  const auto emptyBeyond = MakeClient().get(url("/empty-beyond"));
  if (GetParam() == HttpVersionMode::Http1_1) {
    ASSERT_TRUE(emptyBeyond);
    EXPECT_TRUE(emptyBeyond->bodyInMemory().empty()) << emptyBeyond->bodyInMemory();
  } else {
    EXPECT_FALSE(emptyBeyond);
  }

  const auto empty = MakeClient().get(url("/empty"));
  ASSERT_TRUE(empty);
  EXPECT_EQ(empty->status(), http::StatusCodeOK);
  EXPECT_TRUE(empty->bodyInMemory().empty()) << empty->bodyInMemory();
}

// The metrics of a streamed response record the status sent: set by the handler, or changed by the response
// middleware. A response that the server could not send whole (a body shorter than its declared length, a handler
// throwing after the head) is recorded as a 500, whatever its head.
TEST_P(ProtocolParity, StreamedResponseMetricsRecordTheStatusSent) {
  std::mutex mutex;
  std::string recorded;  // a line per completed request: its path and status
  ts.server.setMetricsCallback([&mutex, &recorded](const SingleHttpServer::RequestMetrics& metrics) {
    const std::scoped_lock lock(mutex);
    recorded.append(Format("{} {}\n", metrics.path, metrics.status));
  });
  // The metrics are emitted once the response is queued: the client may read it before.
  const auto takeRecorded = [&mutex, &recorded](std::string_view expected) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (true) {
      {
        const std::scoped_lock lock(mutex);
        if (recorded.contains(expected) || std::chrono::steady_clock::now() >= deadline) {
          return std::exchange(recorded, {});
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  };

  ts.router().setPath(http::Method::GET, "/not-found", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeNotFound);
    writer.writeBody("missing");
    writer.end();
  });
  ts.router()
      .setPath(http::Method::GET, "/gone",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCodeNotFound);
                 writer.writeBody("removed");
                 writer.end();
               })
      .after([](const HttpRequestView&, HttpResponse& response) { response.status(http::StatusCodeGone); });
  ts.router().setPath(http::Method::GET, "/short", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeNotFound);
    writer.contentLength(5);
    writer.writeBody("hel");
    writer.end();
  });
  ts.router().setPath(http::Method::GET, "/throws", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeNotFound);
    // Large enough to send the head, whatever the compression decision.
    writer.writeBody(std::string(64UL * 1024UL, 'x'));
    throw std::runtime_error("handler failure after the head");
  });

  const auto notFound = MakeClient().get(url("/not-found"));
  ASSERT_TRUE(notFound);
  EXPECT_EQ(notFound->status(), http::StatusCodeNotFound);
  EXPECT_EQ(takeRecorded("/not-found 404\n"), "/not-found 404\n");

  const auto gone = MakeClient().get(url("/gone"));
  ASSERT_TRUE(gone);
  EXPECT_EQ(gone->status(), http::StatusCodeGone);
  EXPECT_EQ(takeRecorded("/gone 410\n"), "/gone 410\n");

  // A client per failed request, as in StreamedBodyNotMatchingItsDeclaredLengthFails.
  EXPECT_FALSE(MakeClient().get(url("/short")));
  EXPECT_EQ(takeRecorded("/short 500\n"), "/short 500\n");

  EXPECT_FALSE(MakeClient().get(url("/throws")));
  EXPECT_EQ(takeRecorded("/throws 500\n"), "/throws 500\n");
  ts.server.setMetricsCallback({});
}

// The duration of the request metrics covers the handler, also when it runs in the event loop iteration that received
// its request.
TEST_P(ProtocolParity, MetricsDurationCoversTheHandler) {
  // Both only used by the event loop thread until it stops.
  std::chrono::nanoseconds handlerTime{0};
  std::string recorded;  // a line per completed request: its path, and whether its duration covers its handler
  ts.server.setMetricsCallback([&handlerTime, &recorded](const RequestMetrics& metrics) {
    recorded.append(Format("{} {}\n", metrics.path, metrics.duration >= handlerTime ? "covered" : "too short"));
  });
  const auto work = [&handlerTime](std::chrono::steady_clock::time_point handlerStart) {
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    handlerTime = std::chrono::steady_clock::now() - handlerStart;
  };

  std::string expected = "/buffered covered\n/streamed covered\n";
  ts.router().setPath(http::Method::GET, "/buffered", [work](const HttpRequestView&) {
    work(std::chrono::steady_clock::now());
    return HttpResponse("done");
  });
  ts.router().setPath(http::Method::GET, "/streamed", [work](const HttpRequestView&, HttpResponseWriter& writer) {
    const auto handlerStart = std::chrono::steady_clock::now();
    writer.writeBody("done");
    work(handlerStart);
    writer.end();
  });
  EXPECT_EQ(send(http::Method::GET, "/buffered").bodyInMemory(), "done");
  EXPECT_EQ(send(http::Method::GET, "/streamed").bodyInMemory(), "done");
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  expected += "/async covered\n/resumed covered\n";
  ts.router().setPath(http::Method::GET, "/async", [work](HttpRequestView&) -> RequestTask<HttpResponse> {
    work(std::chrono::steady_clock::now());
    co_return HttpResponse("done");
  });
  ts.router().setPath(http::Method::GET, "/resumed", [work](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const auto handlerStart = std::chrono::steady_clock::now();
    co_await req.deferWork([] {});
    work(handlerStart);
    co_return HttpResponse("done");
  });
  EXPECT_EQ(send(http::Method::GET, "/async").bodyInMemory(), "done");
  EXPECT_EQ(send(http::Method::GET, "/resumed").bodyInMemory(), "done");
#endif

  // The metrics are emitted once the response is queued: the client may read it before.
  ts.stop();
  EXPECT_EQ(recorded, expected);
}

// The bytesOut of the request metrics is the size of the body that the client receives, whatever the kind of the
// response: without its head, its framing (chunks, DATA frames) nor its trailers.
TEST_P(ProtocolParity, MetricsCountTheBodyBytesSent) {
  static constexpr auto kGetHead = http::Method::GET | http::Method::HEAD;
  static constexpr std::string_view kSmall = "small body";
  // Written in several times, and sent with sendfile() over HTTP/1.1.
  const std::string large(300UL << 10U, 'x');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile smallFile(tmpDir, kSmall);
  test::ScopedTempFile largeFile(tmpDir, large);

  ts.router().setPath(kGetHead, "/small", [](const HttpRequestView&) { return HttpResponse(kSmall); });
  ts.router().setPath(kGetHead, "/large", [large](const HttpRequestView&) { return HttpResponse(large); });
  ts.router().setPath(kGetHead, "/trailers", [](const HttpRequestView&) {
    HttpResponse resp(kSmall);
    resp.trailerAddLine("x-trailer", "value");
    return resp;
  });
  ts.router().setPath(kGetHead, "/empty", [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });
  ts.router().setPath(kGetHead, "/no-content",
                      [](const HttpRequestView&) { return HttpResponse(http::StatusCodeNoContent, kSmall); });
  ts.router().setPath(kGetHead, "/small-file", [path = smallFile.filePath().string()](const HttpRequestView&) {
    return HttpResponse(http::StatusCodeOK).file(File(path));
  });
  ts.router().setPath(kGetHead, "/large-file", [path = largeFile.filePath().string()](const HttpRequestView&) {
    return HttpResponse(http::StatusCodeOK).file(File(path));
  });
  ts.router().setPath(kGetHead, "/file-slice", [path = largeFile.filePath().string()](const HttpRequestView&) {
    return HttpResponse(http::StatusCodeOK).file(File(path), 1000, 2000);
  });

  ts.router().setPath(kGetHead, "/streamed", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody(kSmall);
    writer.writeBody(kSmall);
    writer.trailerAddLine("x-trailer", "value");
    writer.end();
  });
  ts.router().setPath(kGetHead, "/streamed-large", [large](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody(large);
    writer.writeBody(large);
    writer.end();
  });
  ts.router().setPath(kGetHead, "/streamed-declared", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(kSmall.size());
    writer.writeBody(kSmall);
    writer.end();
  });
  ts.router().setPath(kGetHead, "/streamed-not-modified", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeNotModified);
    writer.writeBody(kSmall);
    writer.end();
  });
  ts.router().setPath(kGetHead, "/streamed-file",
                      [path = largeFile.filePath().string()](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.file(File(path));
                        writer.end();
                      });
  // Cut responses: only what precedes the failure is sent.
  ts.router().setPath(http::Method::GET, "/streamed-short", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(kSmall.size() + 1U);
    writer.writeBody(kSmall);
    writer.end();
  });
  ts.router().setPath(http::Method::GET, "/streamed-throws", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody(kSmall);
    throw std::runtime_error("handler failure after the head");
  });

  struct Case {
    std::string_view target;
    std::size_t bodySize;
  };
  std::vector<Case> cases{
      Case{"/small", kSmall.size()},
      Case{"/large", large.size()},
      Case{"/trailers", kSmall.size()},
      Case{"/empty", 0},
      Case{"/no-content", 0},
      Case{"/small-file", kSmall.size()},
      Case{"/large-file", large.size()},
      Case{"/file-slice", 2000},
      Case{"/streamed", 2U * kSmall.size()},
      Case{"/streamed-large", 2U * large.size()},
      Case{"/streamed-declared", kSmall.size()},
      Case{"/streamed-not-modified", 0},
      Case{"/streamed-file", large.size()},
  };
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  ts.router().setPath(kGetHead, "/async",
                      [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(kSmall); });
  ts.router().setPath(kGetHead, "/async-resumed", [large](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_await req.deferWork([] {});
    co_return HttpResponse(large);
  });
  cases.emplace_back("/async", kSmall.size());
  cases.emplace_back("/async-resumed", large.size());
#endif

  std::string recorded;  // a line per completed request, only used by the event loop thread until it stops
  ts.server.setMetricsCallback([&recorded](const RequestMetrics& metrics) {
    recorded.append(Format("{} {} {}\n", http::MethodToStr(metrics.method), metrics.path, metrics.bytesOut));
  });

  // The bodies are sent as they are: the client accepts no coding.
  HttpClientConfig cfg;
  cfg.withHttpVersion(GetParam()).withDecompression(false);
  std::string expected;
  {
    HttpClient client(cfg);
    for (const auto& [target, bodySize] : cases) {
      SCOPED_TRACE(target);
      const auto get = client.request(client.makeRequest(http::Method::GET, url(target)));
      const auto head = client.request(client.makeRequest(http::Method::HEAD, url(target)));
      ASSERT_TRUE(get.has_value() && head.has_value());
      EXPECT_EQ(get->bodyInMemory().size(), bodySize);
      expected += Format("GET {} {}\nHEAD {} 0\n", target, bodySize, target);
    }
    // Answered by the server.
    const auto notAllowed = client.request(client.makeRequest(http::Method::POST, url("/small")));
    ASSERT_TRUE(notAllowed.has_value());
    EXPECT_EQ(notAllowed->bodyInMemory(), http::ReasonMethodNotAllowed);
    expected += Format("POST /small {}\n", http::ReasonMethodNotAllowed.size());
  }
  // A client per failed request, as in StreamedBodyNotMatchingItsDeclaredLengthFails.
  for (std::string_view target : {"/streamed-short", "/streamed-throws"}) {
    EXPECT_FALSE(HttpClient(cfg).get(url(target))) << target;
    expected += Format("GET {} {}\n", target, kSmall.size());
  }

  // The metrics are emitted once the response is queued: the client may read it before.
  ts.stop();
  EXPECT_EQ(recorded, expected);
}

// RFC 9110 §6.6.1: the Date of a response is the second of its generation, also after a slow handler, for a buffered
// response and for the headers of a streamed one.
TEST_P(ProtocolParity, DateIsTheSecondOfTheGenerationOfTheResponse) {
  const test::TimeSkip timeSkip;
  ts.router().setPath(http::Method::GET, "/slow",
                      [](const HttpRequestView&) { return HttpResponse(test::TimeSkip::AdvanceIntoNextSecond()); });
  ts.router().setPath(http::Method::GET, "/slow-stream", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody(test::TimeSkip::AdvanceIntoNextSecond());
    writer.end();
  });

  for (std::string_view target : {"/slow", "/slow-stream"}) {
    SCOPED_TRACE(target);
    const auto resp = send(http::Method::GET, target);
    const SysTimePoint received = SysClock::now();
    ASSERT_EQ(resp.status(), http::StatusCodeOK);
    const SysTimePoint generated = TryParseTimeRFC7231(resp.bodyInMemory());
    ASSERT_NE(generated, kInvalidTimePoint) << resp.bodyInMemory();
    const std::string_view dateValue = resp.headerValueOrEmpty(http::Date);
    const SysTimePoint date = TryParseTimeRFC7231(dateValue);
    EXPECT_GE(date, generated) << dateValue << " generated " << resp.bodyInMemory();
    EXPECT_LE(date, received) << dateValue;
  }
}

#ifdef AERONET_ENABLE_ZLIB
// A HEAD response carries the headers of the GET one (RFC 9110 §9.3.2), compression included. The client keeps no
// Content-Type nor Content-Length without a body: their values are checked on the wire by the tests of each protocol.
TEST_P(ProtocolParity, HeadCarriesTheHeadersOfTheCompressedGet) {
  static constexpr auto kGetHead = http::Method::GET | http::Method::HEAD;
  const std::string payload(4000, 'a');
  ts.router().setPath(kGetHead, "/head/plain", [payload](const HttpRequestView&) { return HttpResponse(payload); });
  ts.router().setPath(kGetHead, "/head/direct", [payload](const HttpRequestView& req) {
    auto resp = req.makeResponse();
    resp.body(std::string_view(payload));  // direct compression
    return resp;
  });
  ts.router().setPath(kGetHead, "/head/streamed", [payload](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody(payload);
    writer.end();
  });

  // Without automatic decompression, the client keeps the headers and the body as received.
  HttpClientConfig cfg;
  cfg.withHttpVersion(GetParam());
  cfg.withDecompression(false).withDefaultAcceptEncoding("gzip");
  HttpClient client(std::move(cfg));
  for (std::string_view target : {"/head/plain", "/head/direct", "/head/streamed"}) {
    SCOPED_TRACE(target);
    auto get = client.request(client.makeRequest(http::Method::GET, url(target)));
    auto head = client.request(client.makeRequest(http::Method::HEAD, url(target)));
    ASSERT_TRUE(get.has_value() && head.has_value());
    EXPECT_EQ(get->status(), http::StatusCodeOK);
    EXPECT_EQ(head->status(), http::StatusCodeOK);
    EXPECT_EQ(get->headerValueOrEmpty(http::ContentEncoding), "gzip");
    EXPECT_LT(get->bodyInMemory().size(), payload.size());
    EXPECT_EQ(head->headerValueOrEmpty(http::ContentEncoding), "gzip");
    EXPECT_EQ(head->headerValueOrEmpty(http::Vary), get->headerValueOrEmpty(http::Vary));
    EXPECT_TRUE(head->bodyInMemory().empty());
  }
}
#endif

#ifdef AERONET_ENABLE_ZLIB
// The content of a 206 is never compressed (RFC 9110 §14.4), and a strong ETag of a compressed response becomes weak
// (RFC 9110 §8.8.3.3), buffered, directly compressed or streamed.
TEST_P(ProtocolParity, CompressionKeeps206AndWeakensStrongETags) {
  const std::string payload(4000, 'a');
  ts.router().setPath(http::Method::GET, "/partial", [payload](const HttpRequestView&) {
    HttpResponse resp(http::StatusCodePartialContent);
    resp.headerAddLine("content-range", "bytes 0-3999/8000").body(std::string_view(payload));
    return resp;
  });
  ts.router().setPath(http::Method::GET, "/partial-stream",
                      [payload](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodePartialContent);
                        writer.headerAddLine("content-range", "bytes 0-3999/8000");
                        writer.writeBody(payload);
                        writer.end();
                      });
  ts.router().setPath(http::Method::GET, "/etag", [payload](const HttpRequestView&) {
    HttpResponse resp(payload);
    resp.headerAddLine(http::ETag, "\"v1\"");
    return resp;
  });
  ts.router().setPath(http::Method::GET, "/etag-direct", [payload](const HttpRequestView& req) {
    auto resp = req.makeResponse();
    resp.body(std::string_view(payload));  // direct compression
    resp.headerAddLine(http::ETag, "\"v1\"");
    return resp;
  });
  ts.router().setPath(http::Method::GET, "/etag-stream", [payload](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.headerAddLine(http::ETag, "\"v1\"");
    writer.writeBody(payload);
    writer.end();
  });

  // Without automatic decompression, the client keeps the headers and the body as received.
  HttpClientConfig cfg;
  cfg.withHttpVersion(GetParam());
  cfg.withDecompression(false).withDefaultAcceptEncoding("gzip");
  HttpClient client(std::move(cfg));
  for (std::string_view target : {"/partial", "/partial-stream"}) {
    SCOPED_TRACE(target);
    const auto resp = client.request(client.makeRequest(http::Method::GET, url(target)));
    ASSERT_TRUE(resp.has_value());
    EXPECT_EQ(resp->status(), http::StatusCodePartialContent);
    EXPECT_EQ(resp->headerValueOrEmpty(http::ContentEncoding), "");
    EXPECT_EQ(resp->bodyInMemory(), payload);
  }
  for (std::string_view target : {"/etag", "/etag-direct", "/etag-stream"}) {
    SCOPED_TRACE(target);
    const auto resp = client.request(client.makeRequest(http::Method::GET, url(target)));
    ASSERT_TRUE(resp.has_value());
    EXPECT_EQ(resp->headerValueOrEmpty(http::ContentEncoding), "gzip");
    EXPECT_EQ(resp->headerValueOrEmpty(http::ETag), "W/\"v1\"");
  }
}

// RFC 9110 §12.5.5: with addVaryAcceptEncodingToUncompressed, the uncompressed response of a resource compressed for
// the clients accepting a coding varies on Accept-Encoding too, buffered, made with makeResponse(), with its body set
// later, or streamed.
TEST_P(ProtocolParity, IdentityVariantVariesOnAcceptEncoding) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.compression.addVaryAcceptEncodingToUncompressed = true; });
  const std::string payload(4000, 'a');
  auto router = ts.router();
  router.setPath(http::Method::GET, "/identity", [payload](const HttpRequestView&) { return HttpResponse(payload); });
  router.setPath(http::Method::GET, "/identity-made",
                 [payload](const HttpRequestView& req) { return req.makeResponse(std::string_view(payload)); });
  router.setPath(http::Method::GET, "/identity-body", [payload](const HttpRequestView& req) {
    auto resp = req.makeResponse();
    resp.body(std::string_view(payload));
    return resp;
  });
  router.setPath(http::Method::GET, "/identity-stream", [payload](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody(payload);
    writer.end();
  });

  HttpClientConfig cfg;
  cfg.withHttpVersion(GetParam());
  cfg.withDecompression(false).withDefaultAcceptEncoding("identity");
  HttpClient client(std::move(cfg));
  for (std::string_view target : {"/identity", "/identity-made", "/identity-body", "/identity-stream"}) {
    SCOPED_TRACE(target);
    const auto resp = client.request(client.makeRequest(http::Method::GET, url(target)));
    ASSERT_TRUE(resp.has_value());
    EXPECT_EQ(resp->status(), http::StatusCodeOK);
    EXPECT_EQ(resp->headerValueOrEmpty(http::ContentEncoding), "");
    EXPECT_EQ(resp->headerValueOrEmpty(http::Vary), http::AcceptEncoding);
    EXPECT_EQ(resp->bodyInMemory(), payload);
  }
}
#endif

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
// The bytesOut of the request metrics is the size of a compressed body as sent, once its encoder ended.
TEST_P(ProtocolParity, MetricsCountTheCompressedBodyBytesSent) {
  static constexpr auto kGetHead = http::Method::GET | http::Method::HEAD;
  const std::string payload(100000, 'a');
  std::vector<std::string_view> targets{"/plain", "/direct", "/direct-trailers", "/streamed"};
  ts.router().setPath(kGetHead, "/plain", [payload](const HttpRequestView&) { return HttpResponse(payload); });
  ts.router().setPath(kGetHead, "/direct", [payload](const HttpRequestView& req) { return req.makeResponse(payload); });
  ts.router().setPath(kGetHead, "/direct-trailers", [payload](const HttpRequestView& req) {
    HttpResponse resp = req.makeResponse(payload);
    resp.trailerAddLine("x-trailer", "value");
    return resp;
  });
  ts.router().setPath(kGetHead, "/streamed", [payload](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody(payload);
    writer.writeBody(payload);
    writer.end();
  });
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  ts.router().setPath(kGetHead, "/async", [payload](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_return req.makeResponse(payload);
  });
  targets.push_back("/async");
#endif

  std::string recorded;  // a line per completed request, only used by the event loop thread until it stops
  ts.server.setMetricsCallback([&recorded](const RequestMetrics& metrics) {
    recorded.append(Format("{} {} {}\n", http::MethodToStr(metrics.method), metrics.path, metrics.bytesOut));
  });

  // Without automatic decompression, the client keeps the body as received.
  HttpClientConfig cfg;
  cfg.withHttpVersion(GetParam()).withDecompression(false).withDefaultAcceptEncoding("gzip");
  HttpClient client(std::move(cfg));
  std::string expected;
  for (std::string_view target : targets) {
    SCOPED_TRACE(target);
    const auto get = client.request(client.makeRequest(http::Method::GET, url(target)));
    const auto head = client.request(client.makeRequest(http::Method::HEAD, url(target)));
    ASSERT_TRUE(get.has_value() && head.has_value());
    EXPECT_EQ(get->headerValueOrEmpty(http::ContentEncoding), "gzip");
    EXPECT_GT(get->bodyInMemory().size(), 0U);
    EXPECT_LT(get->bodyInMemory().size(), payload.size());
    expected += Format("GET {} {}\nHEAD {} 0\n", target, get->bodyInMemory().size(), target);
  }

  // The metrics are emitted once the response is queued: the client may read it before.
  ts.stop();
  EXPECT_EQ(recorded, expected);
}

// brotli and zstd write their output in bursts larger than the room given for one write of the handler: brotli (from
// quality 4) once per metablock, spanning many input blocks, zstd once per block. A streaming or directly compressed
// body of a few MiB of incompressible data used to fail: brotli stopped reading its input after about 1.5 MiB of 64 KiB
// writes, zstd after a block of a 1 MiB write.
TEST_P(ProtocolParity, LargeIncompressibleBodiesAreCompressedWhole) {
  static constexpr std::size_t kPieceSize = 64UL << 10U;
  static constexpr std::size_t kNbPieces = 32;
  static constexpr std::size_t kLargeSize = 1UL << 20U;
  const RawChars payload = test::MakeRandomPayload((kPieceSize * kNbPieces) + kLargeSize);
  // kNbPieces pieces of kPieceSize bytes, then one of kLargeSize bytes.
  const auto forEachPiece = [](std::string_view body, auto&& func) {
    for (std::size_t pos = 0; pos < kPieceSize * kNbPieces; pos += kPieceSize) {
      func(body.substr(pos, kPieceSize));
    }
    func(body.substr(kPieceSize * kNbPieces));
  };

  ts.router().setPath(http::Method::GET, "/streamed",
                      [payload, forEachPiece](const HttpRequestView&, HttpResponseWriter& writer) {
                        forEachPiece(payload, [&writer](std::string_view piece) { writer.writeBody(piece); });
                        writer.end();
                      });
  ts.router().setPath(http::Method::GET, "/appended", [payload, forEachPiece](const HttpRequestView& req) {
    auto resp = req.makeResponse();
    forEachPiece(payload, [&resp](std::string_view piece) { resp.bodyAppend(piece); });  // the first sets the body
    return resp;
  });
  ts.router().setPath(http::Method::GET, "/inline-appended", [payload, forEachPiece](const HttpRequestView& req) {
    auto resp = req.makeResponse();
    bool first = true;
    forEachPiece(payload, [&resp, &first](std::string_view piece) {
      if (first) {
        resp.body(piece);  // starts the direct compression, that bodyInlineAppend() continues
        first = false;
      } else {
        resp.bodyInlineAppend(piece.size(), [piece](char* out) {
          std::memcpy(out, piece.data(), piece.size());
          return piece.size();
        });
      }
    });
    return resp;
  });

  for (const Encoding encoding : test::SupportedEncodings()) {
    // Without automatic decompression, the client keeps the body as received.
    HttpClientConfig cfg;
    cfg.withHttpVersion(GetParam());
    cfg.withDecompression(false).withDefaultAcceptEncoding(GetEncodingStr(encoding));
    HttpClient client(std::move(cfg));
    for (std::string_view target : {"/streamed", "/appended", "/inline-appended"}) {
      SCOPED_TRACE(Format("{} {}", GetEncodingStr(encoding), target));
      const auto resp = client.request(client.makeRequest(http::Method::GET, url(target)));
      ASSERT_TRUE(resp.has_value());
      EXPECT_EQ(resp->status(), http::StatusCodeOK);
      EXPECT_EQ(resp->headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(encoding));
      EXPECT_EQ(std::string_view(test::Decompress(encoding, resp->bodyInMemory())), std::string_view(payload));
    }
  }
}
#endif

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
// RFC 9110 §12.5.3: a body refused for its content coding is answered 415 with an Accept-Encoding listing the codings
// that the server decodes. A body failing to decode is not refused for its coding.
// The body limit of a route applies to the body as received, not to its decompressed bytes.
TEST_P(ProtocolParity, RouteBodyLimitAppliesToTheReceivedBody) {
  const std::string payload(5000, 'z');
  const Encoding encoding = test::SupportedEncodings().front();
  const RawChars compressed = test::Compress(encoding, payload);
  ASSERT_LT(compressed.size(), payload.size());
  const auto handler = [](const HttpRequestView& req) { return HttpResponse(std::to_string(req.body().size())); };
  ts.router().setPath(http::Method::POST, "/fits", handler).maxBodyBytes(compressed.size());
  ts.router().setPath(http::Method::POST, "/too-large", handler).maxBodyBytes(compressed.size() - 1U);
  const auto setBody = [encoding, &compressed](auto& req) {
    req.contentEncoding(GetEncodingStr(encoding));
    req.body(std::string_view(compressed));
  };
  EXPECT_EQ(send(http::Method::POST, "/fits", setBody).bodyInMemory(), std::to_string(payload.size()));
  EXPECT_EQ(send(http::Method::POST, "/too-large", setBody).status(), http::StatusCodePayloadTooLarge);
}

TEST_P(ProtocolParity, UnsupportedContentCodingAnswerListsTheDecodedOnes) {
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  auto resp = send(http::Method::POST, "/coding", [](auto& req) {
    req.contentEncoding("snappy");
    req.body(std::string_view("abc"));
  });
  EXPECT_EQ(resp.status(), http::StatusCodeUnsupportedMediaType);
  EXPECT_EQ(resp.headerValueOrEmpty(http::AcceptEncoding), internal::kSupportedAcceptEncoding);

  const Encoding encoding = test::SupportedEncodings().front();
  const RawChars compressed = test::Compress(encoding, "abc");
  resp = send(http::Method::POST, "/coding", [encoding, &compressed](auto& req) {
    req.contentEncoding(GetEncodingStr(encoding));
    req.body(std::string_view(compressed).substr(0, compressed.size() / 2));
  });
  EXPECT_EQ(resp.status(), http::StatusCodeBadRequest);
  EXPECT_FALSE(resp.hasHeader(http::AcceptEncoding));
}
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// 1xx, 204 and 304 responses carry no content, whatever the handler set: no body, no Content-Length, no Content-Type.
TEST_P(ProtocolParity, StatusesWithoutContentDropTheBody) {
  for (http::StatusCode status : {http::StatusCodeNoContent, http::StatusCodeNotModified}) {
    ts.router().setPath(http::Method::GET, Format("/buffered{}", status), [status](const HttpRequestView&) {
      HttpResponse resp(status, "BODY-OF-RESPONSE");
      resp.trailerAddLine("x-trailer", "t").headerAddLine("x-custom", "kept");
      return resp;
    });
    ts.router().setPath(http::Method::GET, Format("/streamed{}", status),
                        [status](const HttpRequestView&, HttpResponseWriter& writer) {
                          writer.status(status);
                          writer.headerAddLine("x-custom", "kept");
                          writer.writeBody("STREAMED-BODY-OF-RESPONSE");
                          writer.trailerAddLine("x-trailer", "t");
                          writer.end();
                        });
    for (std::string_view kind : {"/buffered", "/streamed"}) {
      SCOPED_TRACE(Format("{}{}", kind, status));
      const auto resp = send(http::Method::GET, Format("{}{}", kind, status));
      EXPECT_EQ(resp.status(), status);
      EXPECT_TRUE(resp.bodyInMemory().empty());
      EXPECT_EQ(resp.trailersSize(), 0U);
      EXPECT_EQ(resp.headerValueOrEmpty("x-custom"), "kept");
      EXPECT_FALSE(resp.headerValue(http::ContentLength).has_value());
      EXPECT_FALSE(resp.headerValue(http::TransferEncoding).has_value());
      EXPECT_FALSE(resp.headerValue(http::ContentType).has_value());
    }
  }
}

TEST_P(ProtocolParity, CorsDeniedOriginDoesNotRunAsyncHandler) {
  std::atomic<int> handlerCalls{0};
  ts.router()
      .setPath(http::Method::POST, "/cors-async",
               [&handlerCalls](HttpRequestView&) -> RequestTask<HttpResponse> {
                 ++handlerCalls;
                 co_return HttpResponse("side effect");
               })
      .cors(MakeCorsPolicy());
  const auto resp = send(http::Method::POST, "/cors-async", [](auto& req) {
    req.headerAddLine(http::Origin, kDeniedOrigin);
    req.body("data");
  });
  EXPECT_EQ(resp.status(), http::StatusCodeForbidden);
  EXPECT_EQ(handlerCalls.load(), 0);
}

TEST_P(ProtocolParity, AsyncHandlerExceptionAnswers500ThroughResponseMiddleware) {
  ts.router().addResponseMiddleware(TagResponse);
  // A coroutine throwing from its body.
  ts.router().setPath(http::Method::GET, "/async-throw", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    if (!req.path().empty()) {
      throw std::runtime_error("boom");
    }
    co_return HttpResponse("unreachable");
  });
  // A function returning a RequestTask without being a coroutine, throwing when called.
  ts.router().setPath(http::Method::GET, "/async-throw-on-call",
                      [](HttpRequestView&) -> RequestTask<HttpResponse> { throw std::runtime_error("boom"); });
  for (const std::string_view target : {"/async-throw", "/async-throw-on-call"}) {
    const auto resp = send(http::Method::GET, target);
    EXPECT_EQ(resp.status(), http::StatusCodeInternalServerError) << target;
    EXPECT_EQ(resp.headerValueOrEmpty("x-post"), "1") << target;
  }
  // The server still serves requests.
  EXPECT_EQ(send(http::Method::GET, "/missing").status(), http::StatusCodeNotFound);
}

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
// The responses of an event loop share its encoders: those built at the same time by suspended async handlers each keep
// their own compressed body, set before the coroutine starts or in it, then appended to or not.
TEST_P(ProtocolParity, SuspendedAsyncHandlersKeepTheirOwnCompressedBody) {
  static constexpr int kNbClients = 2;
  std::atomic<int> nbBodiesSet{0};
  const std::string digits = test::MakeDigitsPayload(20000);
  const auto bodyOf = [&digits](std::string_view client) { return std::string(client) + digits; };
  // Resumes once each client has its body set, so that they are built at the same time.
  const auto waitForAll = [&nbBodiesSet] {
    for (int nbWaits = 0; nbBodiesSet.load() % kNbClients != 0 && nbWaits < 5000; ++nbWaits) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return 0;
  };
  const auto finish = [&nbBodiesSet, waitForAll](HttpRequestView& req, HttpResponse resp,
                                                 std::string_view more) -> RequestTask<HttpResponse> {
    ++nbBodiesSet;
    co_await req.deferWork(waitForAll);
    resp.bodyAppend(more);
    co_return resp;
  };
  ts.router().setPath(http::Method::GET, "/coroutine/{client}",
                      [&nbBodiesSet, bodyOf, waitForAll](HttpRequestView& req) -> RequestTask<HttpResponse> {
                        HttpResponse resp = req.makeResponse();
                        resp.body(std::string_view(bodyOf(req.pathParams().find("client")->second)));
                        ++nbBodiesSet;
                        co_await req.deferWork(waitForAll);
                        co_return resp;
                      });
  // Not a coroutine itself: the body is set as the handler is called.
  ts.router().setPath(http::Method::GET, "/function/{client}", [bodyOf, finish](HttpRequestView& req) {
    HttpResponse resp = req.makeResponse();
    resp.body(std::string_view(bodyOf(req.pathParams().find("client")->second)));
    return finish(req, std::move(resp), {});
  });
  ts.router().setPath(http::Method::GET, "/appended/{client}", [bodyOf, finish](HttpRequestView& req) {
    HttpResponse resp = req.makeResponse();
    resp.body(std::string_view(bodyOf(req.pathParams().find("client")->second)));
    return finish(req, std::move(resp), " and more");
  });

  for (const Encoding encoding : test::SupportedEncodings()) {
    for (const std::string_view path : {"/coroutine", "/function", "/appended"}) {
      SCOPED_TRACE(Format("{} {}", GetEncodingStr(encoding), path));
      std::vector<std::jthread> clients;
      clients.reserve(kNbClients);
      for (int idx = 0; idx < kNbClients; ++idx) {
        clients.emplace_back([this, idx, path, encoding, &bodyOf] {
          HttpClientConfig cfg;
          cfg.withHttpVersion(GetParam());
          cfg.withDecompression(false).withDefaultAcceptEncoding(GetEncodingStr(encoding));
          HttpClient client(std::move(cfg));
          const std::string name(1, static_cast<char>('a' + idx));
          const auto resp = client.get(url(Format("{}/{}", path, name)));
          ASSERT_TRUE(resp) << ErrcToStr(resp.error());
          EXPECT_EQ(resp->headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(encoding));
          EXPECT_EQ(std::string_view(test::Decompress(encoding, resp->bodyInMemory())),
                    bodyOf(name) + (path == "/appended" ? " and more" : ""));
        });
      }
    }
  }
}
#endif

#ifdef AERONET_ENABLE_ZLIB
// The body of a request that has none is an empty one, ready to be read.
TEST_P(ProtocolParity, HandlersReadTheBodyOfARequestWithoutBody) {
  ts.router().setPath(http::Method::GET, "/await", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_return HttpResponse("[" + std::string(co_await req.bodyAwaitable()) + "]");
  });
  ts.router().setPath(http::Method::GET, "/await-chunk", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_return HttpResponse("[" + std::string(co_await req.readBodyAsync()) + "]");
  });
  ts.router()
      .setPath(http::Method::GET, "/read", [](const HttpRequestView&) { return HttpResponse("[]"); })
      .before([](HttpRequestView& req) {
        return req.readBody().empty() ? MiddlewareResult::Continue()
                                      : MiddlewareResult::ShortCircuit(HttpResponse(400));
      });
  for (const std::string_view target : {"/await", "/await-chunk", "/read"}) {
    const HttpResponse resp = send(http::Method::GET, target);
    EXPECT_EQ(resp.status(), http::StatusCodeOK) << target;
    EXPECT_EQ(resp.bodyInMemory(), "[]") << target;
  }
}

TEST_P(ProtocolParity, AsyncHandlerReadsACompressedBodyInChunks) {
  ts.router().setPath(http::Method::POST, "/chunks", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    std::string received;
    while (req.hasMoreBody()) {
      const std::string_view chunk = co_await req.readBodyAsync(64);
      received.append(chunk);
    }
    co_return HttpResponse(std::move(received));
  });

  const std::string payload(300, 'z');
  const RawChars compressed = test::Compress(Encoding::gzip, payload);
  const auto resp = send(http::Method::POST, "/chunks", [&compressed](auto& req) {
    req.contentEncoding("gzip");
    req.body(std::string_view(compressed));
  });
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.bodyInMemory(), payload);
}
#endif
#endif

TEST_P(ProtocolParity, CorsPreflight) {
  ts.router()
      .setPath(http::Method::POST, "/cors", [](const HttpRequestView&) { return HttpResponse("ok"); })
      .cors(MakeCorsPolicy());
  const auto resp = send(http::Method::OPTIONS, "/cors", [](auto& req) {
    req.headerAddLine(http::Origin, kAllowedOrigin);
    req.headerAddLine(http::AccessControlRequestMethod, "POST");
  });
  EXPECT_EQ(resp.status(), http::StatusCodeNoContent);
  EXPECT_EQ(resp.headerValueOrEmpty(http::AccessControlAllowOrigin), kAllowedOrigin);
}

TEST_P(ProtocolParity, CorsPreflightOfAMethodOfNoHandlerIsAnswered405WithAllow) {
  ts.router()
      .setPath(http::Method::GET | http::Method::POST, "/cors",
               [](const HttpRequestView&) { return HttpResponse("ok"); })
      .cors(MakeCorsPolicy());
  const auto resp = send(http::Method::OPTIONS, "/cors", [](auto& req) {
    req.headerAddLine(http::Origin, kAllowedOrigin);
    req.headerAddLine(http::AccessControlRequestMethod, "PUT");
  });
  EXPECT_EQ(resp.status(), http::StatusCodeMethodNotAllowed);
  EXPECT_EQ(resp.bodyInMemory(), http::ReasonMethodNotAllowed);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Allow), "GET, POST");
}

class ProtocolParityTrailingSlashRedirect : public ProtocolParity {
 protected:
  ProtocolParityTrailingSlashRedirect()
      : ProtocolParity(MakeServerConfig(),
                       RouterConfig{}.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect)) {}
};

TEST_P(ProtocolParityTrailingSlashRedirect, RedirectsToCanonicalPath) {
  ts.router().addResponseMiddleware(TagResponse);
  ts.router().setPath(http::Method::GET, "/foo", [](const HttpRequestView&) { return HttpResponse("foo"); });
  ts.router().setPath(http::Method::GET, "/bar/", [](const HttpRequestView&) { return HttpResponse("bar"); });

  const auto removeSlash = send(http::Method::GET, "/foo/");
  EXPECT_EQ(removeSlash.status(), http::StatusCodeMovedPermanently);
  EXPECT_EQ(removeSlash.headerValueOrEmpty(http::Location), "/foo");
  EXPECT_EQ(removeSlash.headerValueOrEmpty("x-post"), "1");

  const auto addSlash = send(http::Method::GET, "/bar");
  EXPECT_EQ(addSlash.status(), http::StatusCodeMovedPermanently);
  EXPECT_EQ(addSlash.headerValueOrEmpty(http::Location), "/bar/");

  EXPECT_EQ(send(http::Method::GET, "/foo").bodyInMemory(), "foo");
}

// A request redirected to the other variant of its path is not routed: the body limit of the server applies to it.
TEST_P(ProtocolParityTrailingSlashRedirect, BodyLimitAppliesToRedirectedRequests) {
  static constexpr std::size_t kMaxBodyBytes = 100;
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(kMaxBodyBytes); });
  ts.router().setPath(http::Method::POST, "/foo", [](const HttpRequestView&) { return HttpResponse("foo"); });

  const auto post = [this](std::size_t bodySize) {
    return send(http::Method::POST, "/foo/", [bodySize](auto& req) { req.body(std::string(bodySize, 'x')); }).status();
  };
  EXPECT_EQ(post(kMaxBodyBytes), http::StatusCodeMovedPermanently);
  EXPECT_EQ(post(kMaxBodyBytes + 1U), http::StatusCodePayloadTooLarge);
}

constexpr uint16_t kHttpsPort = 8443;

class ProtocolParityHttpsRedirect : public ProtocolParity {
 protected:
  ProtocolParityHttpsRedirect() : ProtocolParity(MakeServerConfig().withHttpsRedirect(kHttpsPort)) {}
};

TEST_P(ProtocolParityHttpsRedirect, PlaintextRequestsAreRedirected) {
  std::atomic<int> handlerCalls{0};
  ts.router().setPath(http::Method::GET | http::Method::POST, "/page", [&handlerCalls](const HttpRequestView&) {
    ++handlerCalls;
    return HttpResponse("served in cleartext");
  });

  const auto resp = send(http::Method::GET, "/page?a=1&b=two%20words");
  EXPECT_EQ(resp.status(), http::StatusCodeMovedPermanently);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Location), Format("https://127.0.0.1:{}/page?a=1&b=two%20words", kHttpsPort));

  // The body of the request is not read.
  const auto post = send(http::Method::POST, "/page", [](auto& req) { req.body(std::string(256UL * 1024UL, 'b')); });
  EXPECT_EQ(post.status(), http::StatusCodeMovedPermanently);
  EXPECT_EQ(handlerCalls.load(), 0);
}

// A multipart/byteranges body is assembled in memory, up to maxMultipartBodySize (1 MiB by default): under it, a
// multi-range request is answered 206 over both protocols; over it, with the whole file (200), sent from the file.
// Before, a body over the HTTP/2 stream limit (maxStreamPendingBytes) was answered 503.
TEST_P(ProtocolParity, MultiRangeOfLargeFile) {
  static constexpr std::size_t kFileSize = 8UL << 20U;
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(kFileSize, 'r'));
  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  auto resp = send(http::Method::GET, "/" + tmp.filename(),
                   [](auto& req) { req.headerAddLine(http::Range, "bytes=0-299999,4000000-4299999"); });
  EXPECT_EQ(resp.status(), http::StatusCodePartialContent);
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentType).starts_with("multipart/byteranges"));

  resp = send(http::Method::GET, "/" + tmp.filename(),
              [](auto& req) { req.headerAddLine(http::Range, "bytes=0-2999999,4000000-6999999"); });
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.bodyInMemory().size(), kFileSize);
}

// A streamed file without bytes to send (HEAD request, empty file or slice) completes its response: over HTTP/2 its
// HEADERS end the stream, which is closed. One connection answers more requests than the HTTP/2 concurrency limit (100
// streams by default). The HTTP/2 framing: StreamingHandlerFileWithoutBodyEndsTheStreamOnItsHeaders in
// http2-protocol-handler-streaming_test.cpp.
TEST_P(ProtocolParity, StreamedFileWithoutBytesCompletesTheResponse) {
  static constexpr std::string_view kContent = "file-content";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file(tmpDir, kContent);
  test::ScopedTempFile emptyFile(tmpDir, std::string_view{});
  const std::string filePath = file.filePath().string();
  const std::string emptyFilePath = emptyFile.filePath().string();
  static constexpr auto kGetHead = http::Method::GET | http::Method::HEAD;
  ts.router().setPath(kGetHead, "/file", [filePath](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.file(File(filePath), "text/plain");
    writer.end();
  });
  ts.router().setPath(kGetHead, "/empty-file", [emptyFilePath](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.file(File(emptyFilePath), "text/plain");
    writer.end();
  });
  ts.router().setPath(http::Method::GET, "/empty-slice",
                      [filePath](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.file(File(filePath), kContent.size(), 0, "text/plain");
                        writer.end();
                      });

  struct Case {
    http::Method method;
    std::string_view target;
  };
  static constexpr Case kCases[]{
      Case{http::Method::HEAD, "/file"},
      Case{http::Method::GET, "/empty-file"},
      Case{http::Method::HEAD, "/empty-file"},
      Case{http::Method::GET, "/empty-slice"},
  };
  HttpClientConfig cfg;
  cfg.withHttpVersion(GetParam());
  // A response that never ends fails the test in a few seconds.
  cfg.requestTimeout = std::chrono::seconds{5};
  HttpClient client(std::move(cfg));
  for (int round = 0; round < 30; ++round) {
    for (const Case& testCase : kCases) {
      SCOPED_TRACE(Format("{} {} round {}", http::MethodToStr(testCase.method), testCase.target, round));
      auto resp = client.request(client.makeRequest(testCase.method, url(testCase.target)));
      ASSERT_TRUE(resp.has_value());
      EXPECT_EQ(resp->status(), http::StatusCodeOK);
      EXPECT_TRUE(resp->bodyInMemory().empty());
    }
  }
  // The file with bytes, on the same connection.
  auto resp = client.request(client.makeRequest(http::Method::GET, url("/file")));
  ASSERT_TRUE(resp.has_value());
  EXPECT_EQ(resp->bodyInMemory(), kContent);
}

// A file that shrinks after the size of its response was announced cannot complete it. Over HTTP/2 its stream is reset
// (a response shorter than its content-length is malformed, RFC 9113 §8.1.1) and the connection keeps serving.
// HTTP/1.1: HttpRangeStatic.FileTruncatedAfterItsSizeWasReadClosesTheConnection in http-core_test.cpp.
TEST_P(ProtocolParity, TruncatedFileResetsTheHttp2Stream) {
  if (GetParam() != HttpVersionMode::Http2) {
    GTEST_SKIP();
  }
  static constexpr std::size_t kFileSize = 1UL << 20U;
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(kFileSize, 'f'));
  const std::filesystem::path& filePath = tmp.filePath();
  StaticFileConfig staticConfig;
  staticConfig.contentTypeResolver = [filePath](std::string_view) {
    std::filesystem::resize_file(filePath, 0);
    return std::string_view{};
  };
  ts.router().setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });
  ts.router().setDefault(StaticFileHandler(tmp.dirPath(), std::move(staticConfig)));

  HttpClient client = MakeClient();
  auto truncated = client.request(client.makeRequest(http::Method::GET, url("/" + tmp.filename())));
  EXPECT_FALSE(truncated.has_value());
  auto ping = client.request(client.makeRequest(http::Method::GET, url("/ping")));
  ASSERT_TRUE(ping.has_value());
  EXPECT_EQ(ping->bodyInMemory(), "pong");
}

std::string ProtocolName([[maybe_unused]] const ::testing::TestParamInfo<HttpVersionMode>& info) {
#ifdef AERONET_ENABLE_HTTP2
  return {info.param == HttpVersionMode::Http2 ? "Http2" : "Http1"};
#else
  return {"Http1"};
#endif
}

INSTANTIATE_TEST_SUITE_P(Protocols, ProtocolParity, ::testing::Values(HttpVersionMode::Http1_1, HttpVersionMode::Http2),
                         ProtocolName);
INSTANTIATE_TEST_SUITE_P(Protocols, ProtocolParityTrailingSlashRedirect,
                         ::testing::Values(HttpVersionMode::Http1_1, HttpVersionMode::Http2), ProtocolName);
INSTANTIATE_TEST_SUITE_P(Protocols, ProtocolParityHttpsRedirect,
                         ::testing::Values(HttpVersionMode::Http1_1, HttpVersionMode::Http2), ProtocolName);

}  // namespace
}  // namespace aeronet
