#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/router-update-proxy.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/raw-chars.hpp"
#endif

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/path-handler-entry.hpp"
#endif

using namespace aeronet;

namespace {

test::TestServer ts;
const test::ResetBeforeEachTest resetTs(ts);

}  // namespace

TEST(HttpRouting, BasicPathDispatch) {
  ts.router().setPath(http::Method::GET, "/hello", [](const HttpRequestView&) { return HttpResponse("world"); });
  ts.router().setPath(http::Method::GET | http::Method::POST, "/multi", [](const HttpRequestView& req) {
    return HttpResponse(std::string(http::MethodToStr(req.method())) + "!");
  });

  test::RequestOptions getHello;
  getHello.method = "GET";
  getHello.target = "/hello";
  auto resp1 = test::requestOrThrow(ts.port(), getHello);
  EXPECT_TRUE(resp1.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp1.contains("world"));
  test::RequestOptions postHello;
  postHello.method = "POST";
  postHello.target = "/hello";
  postHello.headers.emplace_back("Content-Length", "0");
  auto resp2 = test::requestOrThrow(ts.port(), postHello);
  EXPECT_TRUE(resp2.starts_with("HTTP/1.1 405"));
  test::RequestOptions getMissing;
  getMissing.method = "GET";
  getMissing.target = "/missing";
  auto resp3 = test::requestOrThrow(ts.port(), getMissing);
  EXPECT_TRUE(resp3.starts_with("HTTP/1.1 404"));
  EXPECT_TRUE(resp3.contains("<!DOCTYPE html>"));
  EXPECT_TRUE(resp3.contains("aeronet"));
  test::RequestOptions postMulti;
  postMulti.method = "POST";
  postMulti.target = "/multi";
  postMulti.headers.emplace_back("Content-Length", "0");
  auto resp4 = test::requestOrThrow(ts.port(), postMulti);
  EXPECT_TRUE(resp4.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp4.contains("POST!"));
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(HttpRouting, AsyncHandlerDispatch) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/async-route",
                                 [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   std::string payload("async:");
                                   payload.append(req.path());
                                   co_return HttpResponse(http::StatusCodeOK).body(std::move(payload));
                                 });

  const std::string response = test::simpleGet(ts.port(), "/async-route");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("async:/async-route")) << response;
}
#endif

TEST(HttpRouting, GlobalFallbackWithPathHandlers) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  // Adding path handler after global handler is now allowed (Phase 2 mixing model)
  EXPECT_NO_THROW(
      ts.router().setPath(http::Method::GET, "/x", [](const HttpRequestView&) { return HttpResponse(200); }));
}

TEST(HttpRouting, PathParametersInjectedIntoRequest) {
  std::string seenUser;
  std::string seenPost;
  ts.router().setPath(http::Method::GET, "/users/{userId}/posts/{postId}", [&](const HttpRequestView& req) {
    EXPECT_TRUE(req.hasPathParam("userId"));
    EXPECT_TRUE(req.hasPathParam("postId"));
    EXPECT_FALSE(req.hasPathParam("missingParam"));

    EXPECT_EQ(req.pathParamValueOrEmpty("userId"), "42");
    EXPECT_EQ(req.pathParamValueOrEmpty("postId"), "abcd");
    EXPECT_EQ(req.pathParamValueOrEmpty("missing"), "");

    EXPECT_EQ(req.pathParamValue("userId").value_or(""), req.pathParams().at("userId"));
    EXPECT_EQ(req.pathParamValue("postId").value_or(""), req.pathParams().at("postId"));
    EXPECT_FALSE(req.pathParamValue("missing"));

    const auto& params = req.pathParams();
    if (const auto itUser = params.find("userId"); itUser != params.end()) {
      seenUser.assign(itUser->second);
    }
    if (const auto itPost = params.find("postId"); itPost != params.end()) {
      seenPost.assign(itPost->second);
    }
    return HttpResponse(200).reason("ok");
  });

  test::RequestOptions reqOpts;
  reqOpts.method = "GET";
  reqOpts.target = "/users/42/posts/abcd";
  auto resp = test::requestOrThrow(ts.server.port(), reqOpts);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 ok"));
  EXPECT_EQ(seenUser, "42");
  EXPECT_EQ(seenPost, "abcd");
}

namespace {
std::string rawRequest(uint16_t port, std::string_view target) {
  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = target;
  opt.connection = "close";
  return test::request(port, opt).value_or("");
}

class HttpTrailingSlash : public ::testing::Test {
 protected:
  static void setTrailingSlash(RouterConfig::TrailingSlashPolicy trailingSlashPolicy) {
    RouterConfig routerCfg;
    routerCfg.withTrailingSlashPolicy(trailingSlashPolicy);
    ts.router() = Router(std::move(routerCfg));
  }
};

}  // namespace

TEST_F(HttpTrailingSlash, StrictPolicyDifferent) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Strict);
  ts.router().setPath(http::Method::GET, "/alpha", [](const HttpRequestView&) { return HttpResponse("alpha"); });
  auto resp = rawRequest(ts.port(), "/alpha/");
  ASSERT_TRUE(resp.contains("404"));
}

TEST_F(HttpTrailingSlash, NormalizeSingleSlash) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Normalize);
  ts.router().setPath(http::Method::GET, "/", [](const HttpRequestView&) { return HttpResponse("beta"); });
  auto resp = rawRequest(ts.port(), "/");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains("beta"));

  resp = rawRequest(ts.port(), "//");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains("beta"));
}

TEST_F(HttpTrailingSlash, NormalizePolicyStrips) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Normalize);
  ts.router().setPath(http::Method::GET, "/beta", [](const HttpRequestView&) { return HttpResponse("beta"); });
  auto resp = rawRequest(ts.port(), "/beta/");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains("beta"));
}

TEST_F(HttpTrailingSlash, NormalizePolicyAddSlash) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Normalize);
  ts.router().setPath(http::Method::GET, "/beta/", [](const HttpRequestView&) { return HttpResponse("beta/"); });
  auto resp = rawRequest(ts.port(), "/beta");

  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains("beta"));
}

TEST_F(HttpTrailingSlash, RedirectPolicy) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Redirect);
  ts.router().setPath(http::Method::GET, "/gamma", [](const HttpRequestView&) { return HttpResponse("gamma"); });
  auto resp = rawRequest(ts.port(), "/gamma/");
  // Expect 301 and Location header
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 301"));
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, "/gamma")));
}

// Additional matrix coverage

TEST_F(HttpTrailingSlash, StrictPolicyRegisteredWithSlashDoesNotMatchWithout) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Strict);
  ts.router().setPath(http::Method::GET, "/sigma/", [](const HttpRequestView&) { return HttpResponse("sigma"); });
  auto ok = rawRequest(ts.port(), "/sigma/");
  auto notFound = rawRequest(ts.port(), "/sigma");
  ASSERT_TRUE(ok.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(notFound.starts_with("HTTP/1.1 404"));
}

TEST_F(HttpTrailingSlash, NormalizePolicyRegisteredWithSlashAcceptsWithout) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Normalize);
  ts.router().setPath(http::Method::GET, "/norm/", [](const HttpRequestView&) { return HttpResponse("norm"); });
  auto withSlash = rawRequest(ts.port(), "/norm/");
  auto withoutSlash = rawRequest(ts.port(), "/norm");
  ASSERT_TRUE(withSlash.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(withoutSlash.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(withoutSlash.contains("norm"));
}

TEST_F(HttpTrailingSlash, RedirectPolicyRemoveSlash) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Redirect);
  ts.router().setPath(http::Method::GET, "/redir", [](const HttpRequestView&) { return HttpResponse("redir"); });
  auto redirect = rawRequest(ts.port(), "/redir/");  // should 301 -> /redir
  auto canonical = rawRequest(ts.port(), "/redir");  // should 200
  ASSERT_TRUE(redirect.starts_with("HTTP/1.1 301"));
  ASSERT_TRUE(redirect.contains(MakeHttp1HeaderLine(http::Location, "/redir")));
  ASSERT_TRUE(canonical.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(canonical.contains("redir"));
}

TEST_F(HttpTrailingSlash, RedirectPolicyAddSlash) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Redirect);
  ts.router().setPath(http::Method::GET, "/only/", [](const HttpRequestView&) { return HttpResponse("only"); });
  auto withSlash = rawRequest(ts.port(), "/only/");
  auto withoutSlash = rawRequest(ts.port(), "/only");

  ASSERT_TRUE(withSlash.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(withoutSlash.starts_with("HTTP/1.1 301"));
}

// The request path is percent-decoded: decoded control characters must be re-encoded in the Location header, which
// would otherwise be invalid (and must neither inject header lines nor stop the server).
TEST_F(HttpTrailingSlash, RedirectLocationIsReEncoded) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Redirect);
  ts.router().setPath(http::Method::GET, "/users/{id}", [](const HttpRequestView&) { return HttpResponse("user"); });
  ts.router().setPath(http::Method::GET, "/dirs/{id}/", [](const HttpRequestView&) { return HttpResponse("dir"); });

  auto resp = rawRequest(ts.port(), "/users/a%0d%0aSet-Cookie:%20x=1/");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 301")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, "/users/a%0D%0ASet-Cookie:%20x=1"))) << resp;
  EXPECT_FALSE(resp.contains("\r\nSet-Cookie")) << resp;

  resp = rawRequest(ts.port(), "/dirs/a%0ab%20c");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 301")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, "/dirs/a%0Ab%20c/"))) << resp;

  // Server still serving.
  resp = rawRequest(ts.port(), "/users/a");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// The Location header is built from the percent-decoded path: whitespace at its end (the target of the redirect, so
// right before the added slash or at the end of the path with the removed slash) must be encoded too.
TEST_F(HttpTrailingSlash, RedirectLocationEncodesTrailingWhitespace) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Redirect);
  ts.router().setPath(http::Method::GET, "/users/{id}", [](const HttpRequestView&) { return HttpResponse("user"); });
  ts.router().setPath(http::Method::GET, "/dirs/{id}/", [](const HttpRequestView&) { return HttpResponse("dir"); });

  for (std::string_view encodedChar : {"%20", "%09"}) {
    SCOPED_TRACE(encodedChar);

    auto resp = rawRequest(ts.port(), std::string("/dirs/a").append(encodedChar));
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 301")) << resp;
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, std::string("/dirs/a").append(encodedChar) + "/")))
        << resp;

    resp = rawRequest(ts.port(), std::string("/users/a").append(encodedChar) + "/");
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 301")) << resp;
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, std::string("/users/a").append(encodedChar))))
        << resp;
  }

  // Server still serving.
  auto resp = rawRequest(ts.port(), "/users/a");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// A long path: the response is made with the exact capacity of its Location header.
TEST_F(HttpTrailingSlash, RedirectLocationOfLongPath) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Redirect);
  ts.router().setPath(http::Method::GET, "/dirs/{id}/", [](const HttpRequestView&) { return HttpResponse("dir"); });
  ts.router().setPath(http::Method::GET, "/users/{id}", [](const HttpRequestView&) { return HttpResponse("user"); });

  static constexpr std::size_t kNbEncodedChars = 1000;

  std::string encoded;
  for (std::size_t pos = 0; pos < kNbEncodedChars; ++pos) {
    encoded.append(pos % 2 == 0 ? "%20" : "%C3%A9");
  }

  auto resp = rawRequest(ts.port(), "/dirs/" + encoded);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 301")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, "/dirs/" + encoded + "/"))) << resp;

  resp = rawRequest(ts.port(), "/users/" + encoded + "/");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 301")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, "/users/" + encoded))) << resp;
}

// The Location of the trailing slash redirect is the request path. A path starting with "//" (an empty first segment
// matches a route starting with a parameter) would make it a network-path reference (RFC 3986 §4.2), which a client
// resolves against the scheme only, the redirect leaving the site: "/." before it keeps the same path on this origin.
TEST_F(HttpTrailingSlash, RedirectLocationIsNotANetworkPathReference) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Redirect);
  ts.router().setPath(http::Method::GET, "/{first}/{second}",
                      [](const HttpRequestView&) { return HttpResponse("two"); });
  ts.router().setPath(http::Method::GET, "/dirs/{first}/{second}/",
                      [](const HttpRequestView&) { return HttpResponse("dir"); });

  std::string resp = rawRequest(ts.port(), "//evil.example/");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 301")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, "/.//evil.example"))) << resp;

  // The client removes the dot segment (RFC 3986 §5.2.4) and requests the path without the trailing slash.
  resp = rawRequest(ts.port(), "//evil.example");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;

  // Only a leading "//" is affected.
  resp = rawRequest(ts.port(), "/dirs//b");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 301")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, "/dirs//b/"))) << resp;
}

TEST_F(HttpTrailingSlash, RootPathNotRedirected) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Redirect);
  auto resp = rawRequest(ts.port(), "/");  // no handlers => 404 but not 301
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 404"));
  ASSERT_FALSE(resp.starts_with("HTTP/1.1 301"));
}

TEST_F(HttpTrailingSlash, StrictPolicyBothVariants_Independent) {
  setTrailingSlash(RouterConfig::TrailingSlashPolicy::Strict);
  ts.router().setPath(http::Method::GET, "/both", [](const HttpRequestView&) { return HttpResponse("both-no-slash"); });
  ts.router().setPath(http::Method::GET, "/both/",
                      [](const HttpRequestView&) { return HttpResponse("both-with-slash"); });
  auto respNoSlash = rawRequest(ts.port(), "/both");
  auto respWithSlash = rawRequest(ts.port(), "/both/");

  ASSERT_TRUE(respNoSlash.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(respNoSlash.contains("both-no-slash"));
  ASSERT_TRUE(respWithSlash.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(respWithSlash.contains("both-with-slash"));
}

TEST(HttpMiddleware, GlobalRequestShortCircuit) {
  std::atomic_bool handlerCalled{false};

  ts.resetRouterAndGet().setDefault([&](const HttpRequestView&) {
    handlerCalled.store(true, std::memory_order_relaxed);
    return HttpResponse("handler");
  });

  ts.router().addResponseMiddleware(
      [](const HttpRequestView&, HttpResponse& resp) { resp.header("x-global-middleware", "applied"); });

  ts.router().addRequestMiddleware([](HttpRequestView& req) {
    if (req.path() == "/mw-short") {
      return MiddlewareResult::ShortCircuit(HttpResponse(http::StatusCodeServiceUnavailable, "short-circuited"));
    }
    auto cont = MiddlewareResult::Continue();
    EXPECT_TRUE(cont.shouldContinue());
    return cont;
  });

  const std::string response = test::simpleGet(ts.port(), "/mw-short");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 503")) << response;
  EXPECT_TRUE(response.contains("short-circuited")) << response;
  EXPECT_TRUE(response.contains("x-global-middleware: applied")) << response;
  EXPECT_FALSE(handlerCalled.load(std::memory_order_relaxed));

  const std::string response2 = test::simpleGet(ts.port(), "/other-path");
  EXPECT_TRUE(response2.starts_with("HTTP/1.1 200")) << response2;
  EXPECT_TRUE(response2.contains("handler")) << response2;
  EXPECT_TRUE(response2.contains("x-global-middleware: applied")) << response2;
  EXPECT_TRUE(handlerCalled.load(std::memory_order_relaxed));
}

TEST(HttpMiddleware, RouteMiddlewareOrderAndResponseMutation) {
  std::mutex seqMutex;
  vector<std::string> sequence;

  ts.resetRouterAndGet().addRequestMiddleware([&](HttpRequestView&) {
    std::scoped_lock lock(seqMutex);
    sequence.emplace_back("global-pre");
    return MiddlewareResult::Continue();
  });

  ts.router().addResponseMiddleware([&](const HttpRequestView&, HttpResponse& resp) {
    std::scoped_lock lock(seqMutex);
    sequence.emplace_back("global-post");
    resp.header("x-global-middleware", "post");
  });

  auto entry = ts.router().setPath(http::Method::GET, "/mw-route", [&](const HttpRequestView&) {
    std::scoped_lock lock(seqMutex);
    sequence.emplace_back("handler");
    HttpResponse resp;
    resp.body("handler");
    return resp;
  });

  entry.before([&](HttpRequestView&) {
    std::scoped_lock lock(seqMutex);
    sequence.emplace_back("route-pre");
    return MiddlewareResult::Continue();
  });

  entry.after([&](const HttpRequestView&, HttpResponse& resp) {
    std::scoped_lock lock(seqMutex);
    sequence.emplace_back("route-post");
    resp.header("x-route-middleware", "post");
    const std::string existingBody(resp.bodyInMemory());
    std::string updatedBody("route:");
    updatedBody += existingBody;
    resp.body(updatedBody);
  });

  const std::string response = test::simpleGet(ts.port(), "/mw-route");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("route:handler")) << response;
  EXPECT_TRUE(response.contains("x-route-middleware: post")) << response;
  EXPECT_TRUE(response.contains("x-global-middleware: post")) << response;

  vector<std::string> snapshot;
  {
    std::scoped_lock lock(seqMutex);
    snapshot = sequence;
  }
  const vector<std::string> expected{"global-pre", "route-pre", "handler", "route-post", "global-post"};
  EXPECT_EQ(snapshot, expected);
}

TEST(HttpMiddleware, StreamingResponseMiddlewareApplied) {
  std::mutex seqMutex;
  vector<std::string> sequence;

  ts.resetRouterAndGet().addRequestMiddleware([&](HttpRequestView&) {
    std::scoped_lock lock(seqMutex);
    sequence.emplace_back("global-pre");
    return MiddlewareResult::Continue();
  });

  ts.router().addResponseMiddleware([&](const HttpRequestView&, HttpResponse& resp) {
    std::scoped_lock lock(seqMutex);
    sequence.emplace_back("global-post");
    resp.header("x-global-streaming", "post");
  });

  auto entry =
      ts.router().setPath(http::Method::GET, "/mw-stream", [&](const HttpRequestView&, HttpResponseWriter& writer) {
        {
          std::scoped_lock lock(seqMutex);
          sequence.emplace_back("handler");
        }
        writer.status(http::StatusCodeOK);
        writer.reason("OK");
        writer.header("x-handler", "emitted");
        writer.contentType("text/plain");
        EXPECT_TRUE(writer.writeBody("chunk-1"));
        EXPECT_TRUE(writer.writeBody("chunk-2"));
        writer.end();
      });

  entry.before([&](HttpRequestView&) {
    std::scoped_lock lock(seqMutex);
    sequence.emplace_back("route-pre");
    return MiddlewareResult::Continue();
  });

  entry.after([&](const HttpRequestView&, HttpResponse& resp) {
    std::scoped_lock lock(seqMutex);
    sequence.emplace_back("route-post");
    resp.status(http::StatusCodeAccepted);
    resp.reason("Accepted by middleware");
    resp.header("x-route-streaming", "post");
  });

  const std::string response = test::simpleGet(ts.port(), "/mw-stream");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 202")) << response;
  EXPECT_TRUE(response.contains("x-handler: emitted")) << response;
  EXPECT_TRUE(response.contains("x-route-streaming: post")) << response;
  EXPECT_TRUE(response.contains("x-global-streaming: post")) << response;
  EXPECT_TRUE(response.contains("chunk-1")) << response;
  EXPECT_TRUE(response.contains("chunk-2")) << response;

  vector<std::string> snapshot;
  {
    std::scoped_lock lock(seqMutex);
    snapshot = sequence;
  }
  const vector<std::string> expected{"global-pre", "route-pre", "handler", "route-post", "global-post"};
  EXPECT_EQ(snapshot, expected);
}

TEST(HttpMiddlewareMetrics, RecordsPreAndPostMetrics) {
  std::mutex metricsMutex;
  vector<MiddlewareMetrics> captured;
  vector<std::string> requestPaths;
  ts.server.setMiddlewareMetricsCallback([&](const MiddlewareMetrics& metrics) {
    std::scoped_lock lock(metricsMutex);
    captured.push_back(metrics);
    requestPaths.emplace_back(metrics.requestPath);
  });

  RouterUpdateProxy router = ts.resetRouterAndGet();
  router.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  router.addResponseMiddleware([](const HttpRequestView&, HttpResponse&) {});

  auto entry = router.setPath(http::Method::GET, "/mw-metrics", [](const HttpRequestView&) {
    HttpResponse resp;
    resp.body("from-handler");
    return resp;
  });

  entry.before([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  entry.after([](const HttpRequestView&, HttpResponse&) {});

  const std::string response = test::simpleGet(ts.port(), "/mw-metrics");
  ASSERT_TRUE(response.starts_with("HTTP/1.1 200")) << response;

  ts.server.setMiddlewareMetricsCallback({});

  vector<MiddlewareMetrics> metrics;
  {
    std::scoped_lock lock(metricsMutex);
    metrics = captured;
  }

  ASSERT_EQ(metrics.size(), 4U);

  EXPECT_EQ(metrics[0].phase, MiddlewareMetrics::Phase::Pre);
  EXPECT_TRUE(metrics[0].isGlobal);
  EXPECT_FALSE(metrics[0].shortCircuited);
  EXPECT_FALSE(metrics[0].threw);
  EXPECT_FALSE(metrics[0].streaming);
  EXPECT_EQ(metrics[0].index, 0U);
  EXPECT_EQ(metrics[0].method, http::Method::GET);
  EXPECT_EQ(requestPaths[0], "/mw-metrics");

  EXPECT_EQ(metrics[1].phase, MiddlewareMetrics::Phase::Pre);
  EXPECT_FALSE(metrics[1].isGlobal);
  EXPECT_FALSE(metrics[1].shortCircuited);
  EXPECT_FALSE(metrics[1].threw);
  EXPECT_FALSE(metrics[1].streaming);
  EXPECT_EQ(metrics[1].index, 0U);
  EXPECT_EQ(requestPaths[1], "/mw-metrics");

  EXPECT_EQ(metrics[2].phase, MiddlewareMetrics::Phase::Post);
  EXPECT_FALSE(metrics[2].isGlobal);
  EXPECT_FALSE(metrics[2].shortCircuited);
  EXPECT_FALSE(metrics[2].threw);
  EXPECT_FALSE(metrics[2].streaming);
  EXPECT_EQ(metrics[2].index, 0U);

  EXPECT_EQ(metrics[3].phase, MiddlewareMetrics::Phase::Post);
  EXPECT_TRUE(metrics[3].isGlobal);
  EXPECT_FALSE(metrics[3].shortCircuited);
  EXPECT_FALSE(metrics[3].threw);
  EXPECT_FALSE(metrics[3].streaming);
  EXPECT_EQ(metrics[3].index, 0U);
}

TEST(HttpMiddlewareMetrics, MarksShortCircuit) {
  std::mutex metricsMutex;
  vector<MiddlewareMetrics> captured;
  ts.server.setMiddlewareMetricsCallback([&](const MiddlewareMetrics& metrics) {
    std::scoped_lock lock(metricsMutex);
    captured.push_back(metrics);
  });

  RouterUpdateProxy router = ts.resetRouterAndGet();
  router.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  router.addResponseMiddleware([](const HttpRequestView&, HttpResponse&) {});

  std::atomic_bool handlerInvoked{false};
  auto entry = router.setPath(http::Method::GET, "/mw-short-metrics", [&](const HttpRequestView&) {
    handlerInvoked.store(true, std::memory_order_relaxed);
    return HttpResponse("should-not-run");
  });

  entry.before([](HttpRequestView&) {
    return MiddlewareResult::ShortCircuit(HttpResponse(http::StatusCodeServiceUnavailable, "shorted"));
  });
  entry.after([](const HttpRequestView&, HttpResponse&) {});

  const std::string response = test::simpleGet(ts.port(), "/mw-short-metrics");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 503")) << response;
  EXPECT_FALSE(handlerInvoked.load(std::memory_order_relaxed));

  ts.server.setMiddlewareMetricsCallback({});

  vector<MiddlewareMetrics> metrics;
  {
    std::scoped_lock lock(metricsMutex);
    metrics = captured;
  }

  ASSERT_EQ(metrics.size(), 4U);
  EXPECT_EQ(metrics[0].phase, MiddlewareMetrics::Phase::Pre);
  EXPECT_TRUE(metrics[0].isGlobal);
  EXPECT_FALSE(metrics[0].shortCircuited);
  EXPECT_FALSE(metrics[0].streaming);

  EXPECT_EQ(metrics[1].phase, MiddlewareMetrics::Phase::Pre);
  EXPECT_FALSE(metrics[1].isGlobal);
  EXPECT_TRUE(metrics[1].shortCircuited);
  EXPECT_FALSE(metrics[1].threw);
  EXPECT_FALSE(metrics[1].streaming);
  EXPECT_EQ(metrics[1].index, 0U);

  EXPECT_EQ(metrics[2].phase, MiddlewareMetrics::Phase::Post);
  EXPECT_FALSE(metrics[2].isGlobal);
  EXPECT_FALSE(metrics[2].shortCircuited);
  EXPECT_FALSE(metrics[2].streaming);

  EXPECT_EQ(metrics[3].phase, MiddlewareMetrics::Phase::Post);
  EXPECT_TRUE(metrics[3].isGlobal);
  EXPECT_FALSE(metrics[3].shortCircuited);
  EXPECT_FALSE(metrics[3].streaming);
}

TEST(HttpMiddlewareMetrics, StreamingFlagPropagates) {
  std::mutex metricsMutex;
  vector<MiddlewareMetrics> captured;
  vector<std::string> requestPaths;
  ts.server.setMiddlewareMetricsCallback([&](const MiddlewareMetrics& metrics) {
    std::scoped_lock lock(metricsMutex);
    captured.push_back(metrics);
    requestPaths.emplace_back(metrics.requestPath);
  });

  RouterUpdateProxy router = ts.resetRouterAndGet();
  router.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  router.addResponseMiddleware([](const HttpRequestView&, HttpResponse&) {});

  auto entry =
      router.setPath(http::Method::GET, "/mw-stream-metrics", [](const HttpRequestView&, HttpResponseWriter& writer) {
        writer.status(http::StatusCodeOK);
        writer.reason("OK");
        writer.header("x", "1");
        EXPECT_TRUE(writer.writeBody("chunk"));
        writer.end();
      });

  entry.before([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  entry.after([](const HttpRequestView&, HttpResponse&) {});

  const std::string response = test::simpleGet(ts.port(), "/mw-stream-metrics");
  ASSERT_TRUE(response.starts_with("HTTP/1.1 200")) << response;

  ts.server.setMiddlewareMetricsCallback({});

  vector<MiddlewareMetrics> metrics;
  {
    std::scoped_lock lock(metricsMutex);
    metrics = captured;
  }

  ASSERT_EQ(metrics.size(), 4U);

  EXPECT_TRUE(metrics[0].isGlobal);
  EXPECT_TRUE(metrics[0].streaming);

  EXPECT_FALSE(metrics[1].isGlobal);
  EXPECT_TRUE(metrics[1].streaming);

  EXPECT_FALSE(metrics[2].isGlobal);
  EXPECT_TRUE(metrics[2].streaming);

  EXPECT_TRUE(metrics[3].isGlobal);
  EXPECT_TRUE(metrics[3].streaming);
  for (const auto& path : requestPaths) {
    EXPECT_EQ(path, "/mw-stream-metrics");
  }
}

TEST(HttpMiddleware, RouterOwnsGlobalMiddleware) {
  std::atomic_bool preSeen{false};
  std::atomic_bool postSeen{false};

  ts.resetRouterAndGet().addRequestMiddleware([&](HttpRequestView&) {
    preSeen.store(true, std::memory_order_relaxed);
    return MiddlewareResult::Continue();
  });

  ts.router().addResponseMiddleware([&](const HttpRequestView&, HttpResponse& resp) {
    postSeen.store(true, std::memory_order_relaxed);
    resp.header("x-router-post", "ok");
  });

  ts.router().setPath(http::Method::GET, "/router-owned",
                      [](const HttpRequestView&) { return HttpResponse("payload"); });

  const std::string response = test::simpleGet(ts.port(), "/router-owned");
  EXPECT_TRUE(response.contains("payload")) << response;
  EXPECT_TRUE(response.contains("x-router-post: ok")) << response;
  EXPECT_TRUE(preSeen.load(std::memory_order_relaxed));
  EXPECT_TRUE(postSeen.load(std::memory_order_relaxed));
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS

namespace {

auto makeBodyReadTimeoutScope(std::chrono::milliseconds timeout) {
  return test::ScopedConfigUpdate<std::chrono::milliseconds>(
      ts, [](const HttpServerConfig& config) { return config.bodyReadTimeout; },
      [](HttpServerConfig& config, std::chrono::milliseconds timeout) { config.withBodyReadTimeout(timeout); },
      timeout);
}

auto makePollIntervalScope(std::chrono::milliseconds interval) {
  return test::ScopedConfigUpdate<std::chrono::milliseconds>(
      ts, [](const HttpServerConfig& config) { return config.pollInterval; },
      [](HttpServerConfig& config, std::chrono::milliseconds poll) { config.withPollInterval(poll); }, interval);
}

auto makeKeepAliveTimeoutScope(std::chrono::milliseconds timeout) {
  return test::ScopedConfigUpdate<std::chrono::milliseconds>(
      ts, [](const HttpServerConfig& config) { return config.keepAliveTimeout; },
      [](HttpServerConfig& config, std::chrono::milliseconds keepAliveTimeout) {
        config.withKeepAliveTimeout(keepAliveTimeout);
      },
      timeout);
}

}  // namespace

TEST(HttpRouting, DeferredWorkIsNotSweptByKeepAliveTimeout) {
  constexpr auto keepAliveTimeout = std::chrono::milliseconds{20};
  constexpr auto workDuration = keepAliveTimeout * 5;

  ts.resetRouterAndGet().setPath(http::Method::GET, "/async-slow-work",
                                 [workDuration](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   auto body = co_await req.deferWork([workDuration] {
                                     std::this_thread::sleep_for(workDuration);
                                     return std::string{"completed"};
                                   });
                                   co_return HttpResponse(http::StatusCodeOK).body(std::move(body));
                                 });

  auto timeout = makeKeepAliveTimeoutScope(keepAliveTimeout);
  auto pollInterval = makePollIntervalScope(std::chrono::milliseconds{5});

  test::RequestOptions opts;
  opts.target = "/async-slow-work";
  opts.recvTimeout = std::chrono::seconds{1};
  const auto response = test::requestOrThrow(ts.port(), opts);

  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.ends_with("\r\n\r\ncompleted")) << response;
}

TEST(HttpRouting, AsyncBodyReadTimeout) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  std::atomic_bool handlerInvoked{false};
  router.setPath(http::Method::POST, "/async-timeout", [&](HttpRequestView&) -> RequestTask<HttpResponse> {
    handlerInvoked.store(true, std::memory_order_relaxed);
    co_return HttpResponse(http::StatusCodeOK).body("should-not-run");
  });

  constexpr auto readTimeout = std::chrono::milliseconds{50};
  auto timeout = makeBodyReadTimeoutScope(readTimeout);
  auto pollInterval = makePollIntervalScope(std::chrono::milliseconds{5});

  test::ClientConnection cnx(ts.port());
  NativeHandle fd = cnx.fd();
  ASSERT_GE(fd, 0);
  static constexpr std::string_view request =
      "POST /async-timeout HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 4\r\nConnection: close\r\n\r\n";
  test::sendAll(fd, request);
  std::this_thread::sleep_for(readTimeout + std::chrono::milliseconds{20});

  std::string resp = test::recvWithTimeout(fd, std::chrono::milliseconds{500});
  ASSERT_FALSE(resp.empty());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 408")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, "close"))) << resp;
  EXPECT_TRUE(handlerInvoked.load(std::memory_order_relaxed));
}

namespace {

constexpr std::size_t kAsyncLargePayload = 16U << 20U;

}

TEST(HttpRouting, AsyncLargeResponseChunks) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/async-large", [](HttpRequestView&) -> RequestTask<HttpResponse> {
    std::string body(kAsyncLargePayload, 'x');
    co_return HttpResponse(http::StatusCodeOK).body(std::move(body));
  });

  test::RequestOptions opts;
  opts.method = "GET";
  opts.target = "/async-large";
  opts.headers.emplace_back(http::Connection, "close");
  opts.maxResponseBytes = kAsyncLargePayload + 1024;
  // Use a generous per-recv timeout: on Windows the loopback stack and CI runners can be
  // slower than Linux, and the handler allocates a 16 MiB body before the first byte is sent.
  opts.recvTimeout = std::chrono::seconds{30};

  auto raw = test::requestOrThrow(ts.port(), opts);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  EXPECT_EQ(parsed.body.size(), kAsyncLargePayload);
}

TEST(HttpRouting, AsyncReadBodyBeforeBodyThrows) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  std::atomic_bool sawException{false};
  router.setPath(http::Method::POST, "/async-read-before-body", [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
    [[maybe_unused]] auto chunk = req.readBody();
    try {
      [[maybe_unused]] auto aggregated = req.body();
    } catch (const std::logic_error&) {
      sawException.store(true, std::memory_order_relaxed);
    }
    co_return HttpResponse("ok");
  });

  test::RequestOptions opts;
  opts.method = "POST";
  opts.target = "/async-read-before-body";
  opts.headers.emplace_back(http::Connection, "close");
  opts.body = "abc";
  opts.recvTimeout = std::chrono::seconds{5};

  auto resp = test::requestOrThrow(ts.port(), opts);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(sawException.load(std::memory_order_relaxed));
}

TEST(HttpRouting, AsyncBodyBeforeReadBodyThrows) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  std::atomic_bool sawException{false};
  router.setPath(http::Method::POST, "/async-body-before-read", [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
    [[maybe_unused]] auto aggregated = req.body();
    try {
      [[maybe_unused]] auto chunk = req.readBody();
    } catch (const std::logic_error&) {
      sawException.store(true, std::memory_order_relaxed);
    }
    co_return HttpResponse("ok");
  });

  test::RequestOptions opts;
  opts.method = "POST";
  opts.target = "/async-body-before-read";
  opts.headers.emplace_back(http::Connection, "close");
  opts.body = "xyz";
  opts.recvTimeout = std::chrono::seconds{5};

  auto resp = test::requestOrThrow(ts.port(), opts);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(sawException.load(std::memory_order_relaxed));
}

TEST(HttpRouting, AsyncIdentityContentLengthReadBodyStreams) {
  ts.resetRouterAndGet().setPath(http::Method::POST, "/identity-stream-cl",
                                 [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   std::string collected;
                                   while (req.hasMoreBody()) {
                                     auto chunk = req.readBody(3);
                                     EXPECT_FALSE(chunk.empty());
                                     collected.append(chunk);
                                   }
                                   EXPECT_FALSE(req.hasMoreBody());
                                   co_return req.makeResponse(collected);
                                 });

  test::RequestOptions opts;
  opts.method = "POST";
  opts.target = "/identity-stream-cl";
  opts.headers.emplace_back(http::Connection, "close");
  opts.body = "stream-this-body";
  opts.recvTimeout = std::chrono::seconds{5};

  auto resp = test::requestOrThrow(ts.port(), opts);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nstream-this-body")) << resp;
}

TEST(HttpRouting, AsyncReadBodyAsyncStreams) {
  ts.resetRouterAndGet().setPath(http::Method::POST, "/async-readbody-async",
                                 [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   std::string collected;
                                   while (req.hasMoreBody()) {
                                     std::string_view chunk = co_await req.readBodyAsync();
                                     collected.append(chunk);
                                   }
                                   co_return HttpResponse(http::StatusCodeOK).body(collected);
                                 });

  test::RequestOptions opts;
  opts.method = "POST";
  opts.target = "/async-readbody-async";
  opts.headers.emplace_back(http::Connection, "close");
  opts.body = "chunked-async-body-data";
  opts.recvTimeout = std::chrono::seconds{5};

  auto resp = test::requestOrThrow(ts.port(), opts);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nchunked-async-body-data")) << resp;
}

TEST(HttpRouting, AsyncIdentityChunkedReadBodyStreams) {
  ts.resetRouterAndGet().setPath(http::Method::POST, "/identity-stream-chunked",
                                 [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   std::string collected;
                                   while (req.hasMoreBody()) {
                                     auto chunk = req.readBody(4);
                                     EXPECT_FALSE(chunk.empty());
                                     collected.append(chunk);
                                   }
                                   co_return req.makeResponse(collected);
                                 });

  test::ClientConnection client(ts.port());
  const std::string request =
      "POST /identity-stream-chunked HTTP/1.1\r\n"
      "Host: 127.0.0.1\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Connection: close\r\n"
      "\r\n"
      "5\r\nfirst\r\n"
      "8\r\n-second!\r\n"
      "0\r\n\r\n";
  test::sendAll(client.fd(), request);
  const std::string response = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.ends_with("\r\n\r\nfirst-second!")) << response;
}

TEST(HttpRouting, AsyncHandlerStartsBeforeBodyComplete) {
  std::atomic_bool handlerStarted{false};
  ts.resetRouterAndGet().setPath(http::Method::POST, "/async-early",
                                 [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   handlerStarted.store(true, std::memory_order_release);
                                   std::string_view body = co_await req.bodyAwaitable();
                                   co_return HttpResponse(http::StatusCodeOK).body(body);
                                 });

  test::ClientConnection client(ts.port());
  const std::string headers =
      "POST /async-early HTTP/1.1\r\n"
      "Host: 127.0.0.1\r\n"
      "Content-Length: 10\r\n"
      "Connection: close\r\n"
      "\r\n";
  test::sendAll(client.fd(), headers);
  test::sendAll(client.fd(), "12345");
  std::this_thread::sleep_for(std::chrono::milliseconds{50});
  EXPECT_TRUE(handlerStarted.load(std::memory_order_acquire));

  test::sendAll(client.fd(), "67890");
  const std::string response = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.ends_with("\r\n\r\n1234567890")) << response;
}

TEST(HttpRouting, AsyncHandlerStartsBeforeBodyComplete_ReadBodyAsync) {
  std::atomic_bool handlerStarted{false};
  ts.resetRouterAndGet().setPath(http::Method::POST, "/async-early-readbody",
                                 [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   handlerStarted.store(true, std::memory_order_release);
                                   std::string collected;
                                   while (req.hasMoreBody()) {
                                     std::string_view chunk = co_await req.readBodyAsync();
                                     collected.append(chunk);
                                   }
                                   co_return req.makeResponse(std::move(collected));
                                 });

  test::ClientConnection client(ts.port());
  const std::string headers =
      "POST /async-early-readbody HTTP/1.1\r\n"
      "Host: 127.0.0.1\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Connection: close\r\n"
      "\r\n";
  test::sendAll(client.fd(), headers);
  test::sendAll(client.fd(), "5\r\n12345\r\n");

  const auto deadLine = std::chrono::steady_clock::now() + std::chrono::seconds{30};

  while (!handlerStarted.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadLine) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }

  test::sendAll(client.fd(), "5\r\n67890\r\n0\r\n\r\n");
  const std::string response = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.ends_with("\r\n\r\n1234567890")) << response;
}

#ifdef AERONET_ENABLE_ZLIB
TEST(HttpRouting, AsyncDelayedCompressedBodyIsPinnedBeforeSharedBufferReuse) {
  std::atomic_bool allowResume{false};
  std::atomic_bool callbackStarted{false};

  ts.resetRouterAndGet().setPath(
      http::Method::POST, "/async-delayed-compressed", [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
        (void)co_await req.deferWork([&] {
          callbackStarted.store(true, std::memory_order_release);
          const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
          while (!allowResume.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
          }
          return 0;
        });

        co_return req.makeResponse(req.body());
      });

  ts.router().setPath(http::Method::POST, "/overwrite-shared-decompressed",
                      [](const HttpRequestView& req) { return req.makeResponse(req.body()); });

  const std::string payloadA(256UL * 1024, 'A');
  const std::string payloadB(256UL * 1024, 'B');

  RawChars compressedA = test::Compress(Encoding::gzip, payloadA);
  RawChars compressedB = test::Compress(Encoding::gzip, payloadB);

  test::RequestOptions reqA;
  reqA.method = "POST";
  reqA.target = "/async-delayed-compressed";
  reqA.connection = "close";
  reqA.headers.emplace_back("Content-Encoding", "gzip");
  reqA.headers.emplace_back("Content-Type", "application/octet-stream");
  reqA.body.assign(compressedA.begin(), compressedA.end());

  test::ClientConnection clientA(ts.port());
  const std::string rawReqA = test::buildRequest(reqA);
  test::sendAll(clientA.fd(), rawReqA);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (!callbackStarted.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  ASSERT_TRUE(callbackStarted.load(std::memory_order_acquire));

  test::RequestOptions reqB;
  reqB.method = "POST";
  reqB.target = "/overwrite-shared-decompressed";
  reqB.connection = "close";
  reqB.headers.emplace_back("Content-Encoding", "gzip");
  reqB.headers.emplace_back("Content-Type", "application/octet-stream");
  reqB.body.assign(compressedB.begin(), compressedB.end());

  const std::string responseB = test::requestOrThrow(ts.port(), reqB);
  const auto parsedB = test::parseResponseOrThrow(responseB);
  EXPECT_EQ(parsedB.statusCode, http::StatusCodeOK) << responseB;
  EXPECT_EQ(parsedB.body, payloadB);

  allowResume.store(true, std::memory_order_release);

  const std::string responseA = test::recvUntilClosed(clientA.fd());
  const auto parsedA = test::parseResponseOrThrow(responseA);
  EXPECT_EQ(parsedA.statusCode, http::StatusCodeOK) << responseA;
  EXPECT_EQ(parsedA.body, payloadA);
}
#endif

#endif

TEST(RouterUpdateProxy, ClearRemovesAllHandlers) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/will-be-cleared",
                 [](const HttpRequestView&) { return HttpResponse("should not see this"); });

  router.clear();

  const std::string response = test::simpleGet(ts.port(), "/will-be-cleared");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 404")) << response;
}

TEST(RouterUpdateProxy, SetPathWithMethodBitmapAndStreamingHandler) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET | http::Method::POST, "/stream-multi",
                 [](const HttpRequestView& req, HttpResponseWriter& writer) {
                   writer.status(http::StatusCodeOK);
                   writer.writeBody(http::MethodToStr(req.method()));
                   writer.end();
                 });

  const std::string getResp = test::simpleGet(ts.port(), "/stream-multi");
  EXPECT_TRUE(getResp.starts_with("HTTP/1.1 200")) << getResp;
  EXPECT_TRUE(getResp.contains("GET")) << getResp;

  test::RequestOptions postOpts;
  postOpts.method = "POST";
  postOpts.target = "/stream-multi";
  postOpts.headers.emplace_back("Content-Length", "0");
  const std::string postResp = test::requestOrThrow(ts.port(), postOpts);
  EXPECT_TRUE(postResp.starts_with("HTTP/1.1 200")) << postResp;
  EXPECT_TRUE(postResp.contains("POST")) << postResp;
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(RouterUpdateProxy, SetPathWithMethodBitmapAndAsyncHandler) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  router.setDefault([](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_return HttpResponse().reason("async-default-" + std::string(http::MethodToStr(req.method())));
  });
  router.setPath(http::Method::GET | http::Method::PUT, "/async-multi",
                 [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                   co_return HttpResponse().reason("async-" + std::string(http::MethodToStr(req.method())));
                 });

  const std::string getResp = test::simpleGet(ts.port(), "/async-multi");
  EXPECT_TRUE(getResp.starts_with("HTTP/1.1 200 async-GET")) << getResp;

  test::RequestOptions putOpts;
  putOpts.method = "PUT";
  putOpts.target = "/async-multi";
  putOpts.headers.emplace_back("Content-Length", "0");
  const std::string putResp = test::requestOrThrow(ts.port(), putOpts);
  EXPECT_TRUE(putResp.starts_with("HTTP/1.1 200 async-PUT")) << putResp;
  // test default for other methods
  test::RequestOptions postOpts;
  postOpts.method = "POST";
  postOpts.target = "/async-default";
  postOpts.headers.emplace_back("Content-Length", "0");
  const std::string postResp = test::requestOrThrow(ts.port(), postOpts);
  EXPECT_TRUE(postResp.starts_with("HTTP/1.1 200 async-default-POST")) << postResp;
}
#endif

TEST(RouterUpdateProxy, PathEntryProxyCorsPolicy) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  CorsPolicy policy(CorsPolicy::Active::On);
  policy.allowOrigin("https://example.com").allowMethods(http::Method::GET).allowRequestHeader("X-Custom");

  router.setPath(http::Method::GET, "/with-cors", [](const HttpRequestView&) { return HttpResponse("cors-enabled"); })
      .cors(std::move(policy));

  test::RequestOptions opts;
  opts.method = "OPTIONS";
  opts.target = "/with-cors";
  opts.headers.emplace_back("Origin", "https://example.com");
  opts.headers.emplace_back("Access-Control-Request-Method", "GET");
  opts.headers.emplace_back("Content-Length", "0");
  const std::string preflightResp = test::requestOrThrow(ts.port(), opts);
  EXPECT_TRUE(preflightResp.starts_with("HTTP/1.1 204")) << preflightResp;
  EXPECT_TRUE(preflightResp.contains(MakeHttp1HeaderLine(http::AccessControlAllowOrigin, "https://example.com")))
      << preflightResp;
}

#ifdef AERONET_ENABLE_HTTP2
TEST(RouterUpdateProxy, PathEntryProxyHttp2Enable) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  // Register a route and disable HTTP/2 via the proxy
  router.setPath(http::Method::GET, "/h1only-proxy", [](const HttpRequestView&) { return HttpResponse("h1-only"); })
      .http2Enable(PathEntryConfig::Http2Enable::Disable);

  // HTTP/1.1 should still work
  const std::string response = test::simpleGet(ts.port(), "/h1only-proxy");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("h1-only")) << response;
}
#endif

TEST(RouterUpdateProxy, PathEntryProxyTimeout) {
  using namespace std::chrono_literals;
  RouterUpdateProxy router = ts.resetRouterAndGet();
  router
      .setPath(http::Method::GET, "/timeout-proxy",
               [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); })
      .timeout(5000ms);

  // Verify route still works through HTTP/1.1 (the timeout is enforced via sweep, not here)
  const std::string response = test::simpleGet(ts.port(), "/timeout-proxy");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
}

TEST(RouterUpdateProxy, PathEntryProxyMaxBodyBytes) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  router
      .setPath(http::Method::POST, "/small-body-proxy",
               [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); })
      .maxBodyBytes(5);

  test::RequestOptions opts;
  opts.method = "POST";
  opts.target = "/small-body-proxy";
  opts.body = "this body is way too large for the 5 byte limit";
  opts.connection = "close";
  const std::string response = test::requestOrThrow(ts.port(), opts);
  EXPECT_TRUE(response.contains("413")) << response;
}

TEST(RouterUpdateProxy, PathEntryProxyMaxHeaderBytes) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  router
      .setPath(http::Method::GET, "/small-hdr-proxy",
               [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); })
      .maxHeaderBytes(10);

  test::RequestOptions opts;
  opts.target = "/small-hdr-proxy";
  opts.headers.emplace_back("X-Big-Header", "this-value-is-way-too-long-for-the-ten-byte-limit-and-should-be-rejected");
  opts.connection = "close";
  const std::string response = test::requestOrThrow(ts.port(), opts);
  EXPECT_TRUE(response.contains("431")) << response;
}

namespace {

std::string PostBody(std::string_view target, std::size_t bodySize) {
  test::RequestOptions opts;
  opts.method = "POST";
  opts.target = target;
  opts.body = std::string(bodySize, 'b');
  opts.connection = "close";
  return test::requestOrThrow(ts.port(), opts);
}

auto LowerMaxBodyBytes(std::size_t bytes) {
  return test::ScopedConfigUpdate<std::size_t>(
      ts, [](const HttpServerConfig& cfg) { return cfg.maxBodyBytes; },
      [](HttpServerConfig& cfg, std::size_t value) { cfg.withMaxBodyBytes(value); }, bytes);
}

}  // namespace

// The routes follow the changes of the global limits: lowering them below the limit of a route caps it, and the routes
// without their own limit apply the new global one. The server keeps serving.
TEST(RouterUpdateProxy, GlobalLimitsUpdateAppliesToRoutes) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  const auto handler = [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); };
  router.setPath(http::Method::POST, "/no-own-limit", handler);
  router.setPath(http::Method::POST, "/own-limit/{id}", handler).maxBodyBytes(64);

  {
    const auto guard = LowerMaxBodyBytes(16);
    for (std::string_view target : {"/no-own-limit", "/own-limit/1"}) {
      EXPECT_TRUE(PostBody(target, 8).starts_with("HTTP/1.1 200")) << target;
      EXPECT_TRUE(PostBody(target, 32).contains("413")) << target;
    }
  }

  // The previous global limit is back: the route has its own limit again.
  EXPECT_TRUE(PostBody("/no-own-limit", 128).starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(PostBody("/own-limit/1", 32).starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(PostBody("/own-limit/1", 128).contains("413"));
}

// A route registered at runtime with a limit larger than the global one is capped by it.
TEST(RouterUpdateProxy, RouteLimitAboveGlobalLimitIsCapped) {
  const auto guard = LowerMaxBodyBytes(16);
  ts.resetRouterAndGet()
      .setPath(http::Method::POST, "/large-own-limit",
               [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); })
      .maxBodyBytes(1024);

  EXPECT_TRUE(PostBody("/large-own-limit", 8).starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(PostBody("/large-own-limit", 32).contains("413"));
}

// The proxy configures the route of its path, wherever the routes registered since then moved it.
TEST(RouterUpdateProxy, PathEntryProxyFollowsItsRoute) {
  struct RouteCase {
    std::string_view pattern;
    std::string_view target;
  };
  static constexpr RouteCase kCases[]{
      {"/literal", "/literal"},
      {"/literal/{{x}}", "/literal/%7Bx%7D"},
      {"/slash/", "/slash/"},
      {"/users/{id}", "/users/bob"},
      {"/users/{id:[0-9]{2}}/posts/{post}", "/users/42/posts/1"},
      {"/{{v}}/{id}", "/%7Bv%7D/1"},
      {"/files/*", "/files/a/b"},
      {"/files/{id}/raw/*", "/files/1/raw/x"},
      {"/*", "/unmatched"},
  };
  const auto handler = [](const HttpRequestView&) { return HttpResponse("body"); };

  RouterUpdateProxy router = ts.resetRouterAndGet();
  vector<RouterUpdateProxy::PathEntryProxy> routes;
  for (const auto& [pattern, target] : kCases) {
    routes.push_back(router.setPath(http::Method::GET, pattern, handler));
  }
  for (std::string_view pattern : {"/us/{id}", "/users-{id}", "/users/{id}/posts/{post}/x", "/fi/*", "/{{v/{id}"}) {
    router.setPath(http::Method::GET, pattern, handler);
  }
  for (int routePos = 0; routePos < 64; ++routePos) {
    router.setPath(http::Method::GET, "/other-" + std::to_string(routePos), handler);
  }

  for (uint32_t casePos = 0; casePos < std::size(kCases); ++casePos) {
    routes[casePos].after(
        [casePos](const HttpRequestView&, HttpResponse& resp) { resp.headerAddLine("x-route", casePos); });
  }

  for (uint32_t casePos = 0; casePos < std::size(kCases); ++casePos) {
    const std::string response = test::simpleGet(ts.port(), kCases[casePos].target);
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << kCases[casePos].pattern << '\n' << response;
    EXPECT_TRUE(response.contains(MakeHttp1HeaderLine("x-route", std::to_string(casePos)))) << response;
    EXPECT_EQ(response.find("x-route"), response.rfind("x-route")) << response;
  }
  EXPECT_FALSE(test::simpleGet(ts.port(), "/other-0").contains("x-route"));
}

TEST(RouterUpdateProxy, PathEntryProxyOfRemovedRouteThrows) {
  const auto handler = [](const HttpRequestView&) { return HttpResponse("body"); };
  for (std::string_view pattern : {
           "/removed",
           "/removed/{id}",
           "/removed/{id:[0-9]+}",
           "/removed/{id}/x",
           "/removed/*",
           "/removed/{id}/*",
           "/removed/xy/{id}",
           "/removed-{id}",
       }) {
    RouterUpdateProxy router = ts.resetRouterAndGet();
    auto route = router.setPath(http::Method::GET, pattern, handler);
    router.clear();
    EXPECT_THROW(route.maxBodyBytes(1), std::invalid_argument) << pattern;
    // Routes sharing a part of its path.
    router.setPath(http::Method::GET, "/removed/{id}/y/z", handler);
    router.setPath(http::Method::GET, "/removed{id}/x", handler);
    EXPECT_THROW(route.maxBodyBytes(1), std::invalid_argument) << pattern;
  }
}

namespace {

// Updates called by the event loop (handler, middleware) are applied after it: a later one is a barrier for them.
void WaitForUpdatesOfHandlers() {
  ts.postRouterUpdate([](Router&) {});
}

// A handler made by makeHandler(update, body) calls 'update', then answers with 'body': checks that it completes when
// 'update' removes it from the router.
template <class MakeHandler>
void ExpectHandlerCanRemoveItself(MakeHandler makeHandler) {
  struct Removal {
    std::function<void()> update;
    std::string_view nextResponse;
  };
  const Removal removals[]{
      {[&makeHandler] { ts.router().setPath(http::Method::GET, "/self", makeHandler([] {}, "replaced")); }, "replaced"},
      {[] { ts.router().clear(); }, "HTTP/1.1 404"},
      {[] { ts.router() = Router{}; }, "HTTP/1.1 404"},
  };
  const std::string body(4096, 'b');
  for (const auto& [update, nextResponse] : removals) {
    ts.resetRouterAndGet().setPath(http::Method::GET, "/self", makeHandler(update, body));
    std::string response = test::simpleGet(ts.port(), "/self");
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
    EXPECT_TRUE(response.contains(body)) << response;
    WaitForUpdatesOfHandlers();
    response = test::simpleGet(ts.port(), "/self");
    EXPECT_TRUE(response.contains(nextResponse)) << response;
  }
}

}  // namespace

TEST(RouterUpdateProxy, FromHandler) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/add", [](const HttpRequestView&) {
    ts.router()
        .setPath(http::Method::GET, "/new", [](const HttpRequestView&) { return HttpResponse("new"); })
        .after([](const HttpRequestView&, HttpResponse& resp) { resp.header("x-new", "yes"); });
    return HttpResponse("added");
  });

  EXPECT_TRUE(test::simpleGet(ts.port(), "/add").contains("added"));
  WaitForUpdatesOfHandlers();
  const std::string response = test::simpleGet(ts.port(), "/new");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains(MakeHttp1HeaderLine("x-new", "yes"))) << response;
}

TEST(RouterUpdateProxy, FromHandlerRemovingItself) {
  ExpectHandlerCanRemoveItself([](std::function<void()> update, std::string body) {
    return [update = std::move(update), body = std::move(body)](const HttpRequestView&) {
      update();
      return HttpResponse(body);
    };
  });
}

TEST(RouterUpdateProxy, FromStreamingHandlerRemovingItself) {
  ExpectHandlerCanRemoveItself([](std::function<void()> update, std::string body) {
    return [update = std::move(update), body = std::move(body)](const HttpRequestView&, HttpResponseWriter& writer) {
      writer.contentLength(body.size());
      update();
      writer.writeBody(body);
      writer.end();
    };
  });
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(RouterUpdateProxy, FromAsyncHandlerRemovingItself) {
  ExpectHandlerCanRemoveItself([](std::function<void()> update, std::string body) {
    return [update = std::move(update), body = std::move(body)](HttpRequestView& req) -> RequestTask<HttpResponse> {
      update();
      // The event loop applies the update while the handler is suspended.
      co_await req.deferWork([] { WaitForUpdatesOfHandlers(); });
      update();
      co_return HttpResponse(body);
    };
  });
}

// Called by the deferred work of a handler, router() waits for the event loop and rethrows as from any other thread:
// the client can use the new route as soon as it gets the response.
TEST(RouterUpdateProxy, FromDeferredWork) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/add", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_await req.deferWork([] {
      const auto handler = [](const HttpRequestView&) { return HttpResponse("new"); };
      ts.router().setPath(http::Method::GET, "/new", handler);
      EXPECT_THROW(ts.router().setPath(http::Method::GET, "no-slash", handler), std::invalid_argument);
    });
    co_return HttpResponse("added");
  });

  EXPECT_TRUE(test::simpleGet(ts.port(), "/add").contains("added"));
  EXPECT_TRUE(test::simpleGet(ts.port(), "/new").contains("new"));
}
#endif

TEST(RouterUpdateProxy, FromMiddleware) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  // Captures too large for the inline storage of std::function: they are freed with their middleware.
  const std::string value(64, 'v');
  router.addRequestMiddleware([value](HttpRequestView&) {
    ts.router().clear();
    EXPECT_EQ(value.size(), 64U);
    return MiddlewareResult::Continue();
  });
  router.addResponseMiddleware([value](const HttpRequestView&, HttpResponse& resp) {
    ts.router().clear();
    resp.header("x-global-post", value);
  });
  router.setPath(http::Method::GET, "/route", [value](const HttpRequestView&) { return HttpResponse(value); })
      .before([value](HttpRequestView&) {
        ts.router().clear();
        EXPECT_EQ(value.size(), 64U);
        return MiddlewareResult::Continue();
      })
      .after([value](const HttpRequestView&, HttpResponse& resp) {
        ts.router().clear();
        resp.header("x-route-post", value);
      });

  const std::string response = test::simpleGet(ts.port(), "/route");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains(MakeHttp1HeaderLine("x-global-post", value))) << response;
  EXPECT_TRUE(response.contains(MakeHttp1HeaderLine("x-route-post", value))) << response;
  WaitForUpdatesOfHandlers();
  EXPECT_TRUE(test::simpleGet(ts.port(), "/route").starts_with("HTTP/1.1 404"));
}

// Nobody waits for the update: its exception is logged, and the next updates are applied.
TEST(RouterUpdateProxy, FailedUpdateOfHandlerIsLogged) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/add", [](const HttpRequestView&) {
    const auto handler = [](const HttpRequestView&) { return HttpResponse("new"); };
    EXPECT_NO_THROW(ts.router().setPath(http::Method::GET, "no-slash", handler));
    ts.router().setPath(http::Method::GET, "/new", handler);
    return HttpResponse("added");
  });

  EXPECT_TRUE(test::simpleGet(ts.port(), "/add").contains("added"));
  WaitForUpdatesOfHandlers();
  EXPECT_TRUE(test::simpleGet(ts.port(), "/new").contains("new"));
}

TEST(RouterUpdateProxy, SetDefaultStreamingHandler) {
  RouterUpdateProxy router = ts.resetRouterAndGet();
  router.setDefault([](const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentType("text/plain");
    writer.writeBody("default-streaming:");
    writer.writeBody(req.path());
    writer.end();
  });

  const std::string response = test::simpleGet(ts.port(), "/unmatched-path");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("default-streaming:")) << response;
  EXPECT_TRUE(response.contains("/unmatched-path")) << response;
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#ifdef AERONET_WINDOWS
#pragma warning(push)
#pragma warning(disable : 4702)
#endif

// Test async handler exception during task creation (before coroutine starts)
TEST(HttpRouting, AsyncHandlerThrowsStdExceptionDuringCreation) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/async-throw-std",
                                 [](HttpRequestView&) -> RequestTask<HttpResponse> {
                                   // Throw BEFORE entering coroutine body - this is caught by dispatchAsyncHandler
                                   throw std::runtime_error("Task creation failed");
                                   // Note: co_return would make this a coroutine, but throw happens first,
                                   // before coroutine frame is created, so exception is caught in dispatchAsyncHandler
                                   co_return HttpResponse(http::StatusCodeOK);
                                 });

  const std::string response = test::simpleGet(ts.port(), "/async-throw-std");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_FALSE(response.contains("Task creation failed")) << response;
}

// Test async handler exception (non-std) during task creation (before coroutine starts)
TEST(HttpRouting, AsyncHandlerThrowsNonStdExceptionDuringCreation) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/async-throw-nonstd",
                                 [](HttpRequestView&) -> RequestTask<HttpResponse> {
                                   // Throw BEFORE entering coroutine body - caught by dispatchAsyncHandler
                                   // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
                                   throw 42;  // Non-std exception
                                   co_return HttpResponse(http::StatusCodeOK);
                                 });

  const std::string response = test::simpleGet(ts.port(), "/async-throw-nonstd");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_TRUE(response.ends_with("\r\n\r\n")) << response;  // no body
}

#ifdef AERONET_WINDOWS
#pragma warning(pop)
#endif

// Test async handler returning invalid task
TEST(HttpRouting, AsyncHandlerReturnsInvalidTask) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/async-invalid-task",
                                 [](HttpRequestView&) -> RequestTask<HttpResponse> {
                                   RequestTask<HttpResponse> task;  // Default constructed, invalid task
                                   return task;
                                 });

  const std::string response = test::simpleGet(ts.port(), "/async-invalid-task");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_TRUE(response.contains("Async handler inactive")) << response;
}

// Test async handler returning task with null coroutine handle
TEST(HttpRouting, AsyncHandlerReturnsNullHandle) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/async-null-handle",
                                 [](HttpRequestView&) -> RequestTask<HttpResponse> {
                                   RequestTask<HttpResponse> task = [] -> RequestTask<HttpResponse> {
                                     co_return HttpResponse(http::StatusCodeOK);
                                   }();
                                   auto handle = task.release();  // Release the handle, making task invalid
                                   handle.destroy();              // Clean up to prevent leak
                                   return task;
                                 });

  const std::string response = test::simpleGet(ts.port(), "/async-null-handle");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_TRUE(response.contains("Async handler inactive")) << response;
}

namespace {

// Waits for 'flag' to be set, for at most 5 s. Tells whether it is.
bool WaitForFlag(const std::atomic_bool& flag) {
  for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
       !flag.load(std::memory_order_acquire);) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  return true;
}

}  // namespace

// Test async handler exception with body not ready (before the coroutine waits for it): answered once the body is
// received.
TEST(HttpRouting, AsyncHandlerThrowsWithBodyNotReady) {
  std::atomic_bool handlerRan{false};
  ts.resetRouterAndGet().setPath(http::Method::POST, "/async-throw-no-body",
                                 [&handlerRan](HttpRequestView&) -> RequestTask<HttpResponse> {
                                   handlerRan.store(true);
                                   // Keep coroutine form without creating a compile-time unreachable co_return.
                                   if (std::chrono::steady_clock::now().time_since_epoch().count() < 0) {
                                     co_return HttpResponse(http::StatusCodeOK);
                                   }
                                   throw std::runtime_error("Failed before body ready");
                                 });

  test::ClientConnection client(ts.port());
  const std::string request =
      "POST /async-throw-no-body HTTP/1.1\r\n"
      "Host: 127.0.0.1\r\n"
      "Content-Length: 100\r\n"
      "Connection: close\r\n"
      "\r\n";
  test::sendAll(client.fd(), request);
  ASSERT_TRUE(WaitForFlag(handlerRan));
  test::sendAll(client.fd(), std::string(100, 'b'));

  const std::string response = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
}

// Test async handler returning invalid task with body not ready
TEST(HttpRouting, AsyncHandlerInvalidTaskWithBodyNotReady) {
  ts.resetRouterAndGet().setPath(http::Method::POST, "/async-invalid-no-body",
                                 [](HttpRequestView&) -> RequestTask<HttpResponse> {
                                   RequestTask<HttpResponse> task;  // Invalid task
                                   return task;
                                 });

  test::ClientConnection client(ts.port());
  const std::string request =
      "POST /async-invalid-no-body HTTP/1.1\r\n"
      "Host: 127.0.0.1\r\n"
      "Content-Length: 100\r\n"
      "Connection: close\r\n"
      "\r\n";
  test::sendAll(client.fd(), request);

  const std::string response = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_TRUE(response.contains("Async handler inactive")) << response;
}

// Test async handler returning null handle with body not ready
TEST(HttpRouting, AsyncHandlerNullHandleWithBodyNotReady) {
  ts.resetRouterAndGet().setPath(http::Method::POST, "/async-null-no-body",
                                 [](HttpRequestView&) -> RequestTask<HttpResponse> {
                                   RequestTask<HttpResponse> task = [] -> RequestTask<HttpResponse> {
                                     co_return HttpResponse(http::StatusCodeOK);
                                   }();
                                   auto handle = task.release();
                                   handle.destroy();  // Clean up to prevent leak
                                   return task;
                                 });

  test::ClientConnection client(ts.port());
  const std::string request =
      "POST /async-null-no-body HTTP/1.1\r\n"
      "Host: 127.0.0.1\r\n"
      "Content-Length: 100\r\n"
      "Connection: close\r\n"
      "\r\n";
  test::sendAll(client.fd(), request);

  const std::string response = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_TRUE(response.contains("Async handler inactive")) << response;
}

// Test async handler non-std exception with body not ready (before the coroutine waits for it): answered once the body
// is received.
TEST(HttpRouting, AsyncHandlerNonStdExceptionWithBodyNotReady) {
  std::atomic_bool handlerRan{false};
  ts.resetRouterAndGet().setPath(http::Method::POST, "/async-nonstd-no-body",
                                 [&handlerRan](HttpRequestView&) -> RequestTask<HttpResponse> {
                                   handlerRan.store(true);
                                   // Keep coroutine form without creating a compile-time unreachable co_return.
                                   if (std::chrono::steady_clock::now().time_since_epoch().count() < 0) {
                                     co_return HttpResponse(http::StatusCodeOK);
                                   }
                                   // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
                                   throw 999;  // Non-std exception
                                 });

  test::ClientConnection client(ts.port());
  const std::string request =
      "POST /async-nonstd-no-body HTTP/1.1\r\n"
      "Host: 127.0.0.1\r\n"
      "Content-Length: 100\r\n"
      "\r\n";
  test::sendAll(client.fd(), request);
  ASSERT_TRUE(WaitForFlag(handlerRan));
  test::sendAll(client.fd(), std::string(100, 'b'));

  const std::string response = test::recvWithTimeout(client.fd(), std::chrono::seconds{5});
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_TRUE(response.ends_with("\r\n\r\n")) << response;  // no body
}

// Test deferWork(): basic async work execution returning a value
TEST(HttpRouting, DeferWorkBasicReturnValue) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/defer-basic",
                                 [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   // Run blocking work on background thread
                                   int result = co_await req.deferWork([] {
                                     std::this_thread::sleep_for(std::chrono::milliseconds(10));
                                     return 42;
                                   });
                                   co_return HttpResponse("result=" + std::to_string(result));
                                 });

  const std::string response = test::simpleGet(ts.port(), "/defer-basic");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("result=42")) << response;
}

// Test deferWork(): work returning a string
TEST(HttpRouting, DeferWorkReturnsString) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/defer-string",
                                 [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   std::string result = co_await req.deferWork([] -> std::string {
                                     std::this_thread::sleep_for(std::chrono::milliseconds(5));
                                     return "computed-value";
                                   });
                                   co_return HttpResponse(result);
                                 });

  const std::string response = test::simpleGet(ts.port(), "/defer-string");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("computed-value")) << response;
}

// Test deferWork(): work returning an optional
TEST(HttpRouting, DeferWorkReturnsOptional) {
  ts.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-optional", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        std::optional<int> result = co_await req.deferWork([] -> std::optional<int> {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          return 123;
        });
        if (result) {
          co_return HttpResponse(http::StatusCodeOK).body("found=" + std::to_string(*result));
        }
        co_return HttpResponse(http::StatusCodeNotFound).body("not found");
      });

  const std::string response = test::simpleGet(ts.port(), "/defer-optional");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("found=123")) << response;
}

// Test deferWork(): multiple sequential defers in same handler
TEST(HttpRouting, DeferWorkMultipleSequential) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/defer-sequential",
                                 [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   int first = co_await req.deferWork([] {
                                     std::this_thread::sleep_for(std::chrono::milliseconds(5));
                                     return 10;
                                   });
                                   int second = co_await req.deferWork([first] {
                                     std::this_thread::sleep_for(std::chrono::milliseconds(5));
                                     return first * 2;
                                   });
                                   co_return HttpResponse(http::StatusCodeOK)
                                       .body("first=" + std::to_string(first) + ",second=" + std::to_string(second));
                                 });

  const std::string response = test::simpleGet(ts.port(), "/defer-sequential");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("first=10,second=20")) << response;
}

// Test deferWork(): combined with bodyAwaitable
TEST(HttpRouting, DeferWorkCombinedWithBody) {
  ts.resetRouterAndGet().setPath(
      http::Method::POST, "/defer-with-body", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        // First, wait for body
        std::string_view body = co_await req.bodyAwaitable();
        std::string bodyCopy(body);

        // Then, process body on background thread
        int result = co_await req.deferWork([bodyCopy] {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          return static_cast<int>(bodyCopy.size());
        });

        co_return HttpResponse(http::StatusCodeOK).body("body_size=" + std::to_string(result));
      });

  test::RequestOptions opt;
  opt.method = "POST";
  opt.target = "/defer-with-body";
  opt.connection = "close";
  opt.body = "hello world!";
  const std::string response = test::requestOrThrow(ts.port(), opt);

  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("body_size=12")) << response;
}

// On Windows the WSAPoll-based event loop + socket-pair EventFd does not reliably
// resume all coroutines when multiple deferWork callbacks fire concurrently.  Unresumed
// coroutines leave the event loop stuck, which cascades into subsequent tests.
#ifndef AERONET_WINDOWS
// Test deferWork(): event loop can process other requests while waiting
TEST(HttpRouting, DeferWorkEventLoopContinues) {
  std::atomic<int> concurrentRequests{0};
  std::atomic<int> maxConcurrent{0};

  ts.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-concurrent", [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
        int current = ++concurrentRequests;
        // Update max concurrent
        int expected = maxConcurrent.load();
        while (current > expected && !maxConcurrent.compare_exchange_weak(expected, current)) {
        }

        (void)co_await req.deferWork([&] {
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
          return 0;
        });

        --concurrentRequests;
        co_return HttpResponse("done");
      });

  // Launch multiple requests in parallel
  vector<std::thread> threads;
  std::atomic<int> successCount{0};
  constexpr int kNumRequests = 5;

  threads.reserve(kNumRequests);
  for (int idx = 0; idx < kNumRequests; ++idx) {
    threads.emplace_back([&] {
      const std::string response = test::simpleGet(ts.port(), "/defer-concurrent");
      if (response.starts_with("HTTP/1.1 200") && response.ends_with("done")) {
        ++successCount;
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }

  EXPECT_EQ(successCount.load(), kNumRequests);
  // With proper deferWork implementation, multiple requests should be processed concurrently
  // The maxConcurrent should be > 1 if the event loop is properly handling multiple requests
  EXPECT_GT(maxConcurrent.load(), 1) << "Event loop should handle multiple concurrent requests while waiting for "
                                        "deferWork";
}
#endif

// Test deferWork(): work returning bool
TEST(HttpRouting, DeferWorkReturnsBool) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/defer-bool",
                                 [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   bool result = co_await req.deferWork([] {
                                     std::this_thread::sleep_for(std::chrono::milliseconds(5));
                                     return true;
                                   });
                                   co_return HttpResponse(http::StatusCodeOK).body(result ? "success" : "failure");
                                 });

  const std::string response = test::simpleGet(ts.port(), "/defer-bool");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("success")) << response;
}

// Test deferWork(): exception (std::exception) thrown in work function
TEST(HttpRouting, DeferWorkThrowsStdException) {
  ts.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-throw-std", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        // The work function throws - exception is captured and rethrown in await_resume
        try {
          (void)co_await req.deferWork([] -> int { throw std::runtime_error("work failed"); });
          co_return HttpResponse(http::StatusCodeOK).body("should not reach");
        } catch (const std::runtime_error& ex) {
          co_return HttpResponse(http::StatusCodeInternalServerError).body(std::string("caught: ") + ex.what());
        }
      });

  const std::string response = test::simpleGet(ts.port(), "/defer-throw-std");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_TRUE(response.contains("caught: work failed")) << response;
}

// Test deferWork(): non-std exception thrown in work function
TEST(HttpRouting, DeferWorkThrowsNonStdException) {
  ts.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-throw-nonstd", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        // The work function throws a non-std exception
        try {
          (void)co_await req.deferWork([] -> int {
            // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
            throw 42;  // non-std exception
          });
          co_return HttpResponse(http::StatusCodeOK).body("should not reach");
        } catch (int ex) {
          co_return HttpResponse(http::StatusCodeInternalServerError).body("caught int: " + std::to_string(ex));
        }
      });

  const std::string response = test::simpleGet(ts.port(), "/defer-throw-nonstd");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_TRUE(response.contains("caught int: 42")) << response;
}

// Test deferWork(): unhandled exception propagates to coroutine promise
TEST(HttpRouting, DeferWorkUnhandledException) {
  ts.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-unhandled", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        // Exception not caught in coroutine - propagates to promise
        (void)co_await req.deferWork([] -> int { throw std::runtime_error("unhandled in work"); });
        co_return HttpResponse(http::StatusCodeOK).body("should not reach");
      });

  const std::string response = test::simpleGet(ts.port(), "/defer-unhandled");
  // Server catches unhandled exception and returns 500
  EXPECT_TRUE(response.starts_with("HTTP/1.1 500")) << response;
  EXPECT_FALSE(response.contains("unhandled in work")) << response;
}

#endif

TEST(HttpRoutingCoverageImprovements, FallthroughMismatchPath) {
  // Sets up routes to verify that a mismatched path sharing a prefix in the radix tree doesn't assert.
  // Parametrized routes are used to force insertion into the Radix tree instead of the literal map.
  ts.resetRouterAndGet().setPath(http::Method::GET, "/api/{group}",
                                 [](const HttpRequestView&) { return HttpResponse(200); });
  ts.router().setPath(http::Method::GET, "/app/{id}", [](const HttpRequestView&) { return HttpResponse(200); });

  // The radix tree now has a root prefix of "/ap".
  // Requesting "/apX" will match the prefix, but will fail to find an 'X' child index,
  // falling through to the segment default handler (hitting line 855: return nullptr).
  auto resp1 = test::simpleGet(ts.port(), "/apX");
  EXPECT_TRUE(resp1.starts_with("HTTP/1.1 404")) << resp1;

  // Requesting "/apiX" will match the "/ap" prefix, then 'i' index match for "i/" (child of "/api/{group}").
  // But "iX" doesn't start with child prefix "i/", falling through to the same line 855.
  auto resp2 = test::simpleGet(ts.port(), "/apiX");
  EXPECT_TRUE(resp2.starts_with("HTTP/1.1 404")) << resp2;
}

TEST(HttpRoutingCoverageImprovements, CatchAllRoute) {
  // Tests the /* catch-all path handling and IsWildcardStart with '*'
  ts.resetRouterAndGet().setPath(http::Method::GET, "/api/*",
                                 [](const HttpRequestView& req) { return HttpResponse(req.path()); });

  auto resp1 = test::simpleGet(ts.port(), "/api/anything");
  EXPECT_TRUE(resp1.starts_with("HTTP/1.1 200")) << resp1;
  EXPECT_TRUE(resp1.contains("/api/anything")) << resp1;

  auto resp2 = test::simpleGet(ts.port(), "/api/deeply/nested/path");
  EXPECT_TRUE(resp2.starts_with("HTTP/1.1 200")) << resp2;
  EXPECT_TRUE(resp2.contains("/api/deeply/nested/path")) << resp2;
}

TEST(HttpRoutingCoverageImprovements, SimpleParameter) {
  // Tests basic parameter parsing
  ts.resetRouterAndGet().setPath(http::Method::GET, "/users/{id}", [](const HttpRequestView& req) {
    const auto& params = req.pathParams();
    if (params.empty()) {
      return HttpResponse("empty");
    }
    return HttpResponse(params.begin()->second);
  });

  auto resp = test::simpleGet(ts.port(), "/users/123");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("123")) << resp;
}

TEST(HttpRoutingCoverageImprovements, ParameterWithLiteralPrefix) {
  // Tests parameter with literal prefix like "id-{value}"
  ts.resetRouterAndGet().setPath(http::Method::GET, "/data/id-{identifier}", [](const HttpRequestView& req) {
    const auto& params = req.pathParams();
    return HttpResponse(params.begin()->second);
  });

  auto resp = test::simpleGet(ts.port(), "/data/id-abc123");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("abc123")) << resp;
}

TEST(HttpRoutingCoverageImprovements, ParameterWithLiteralSuffix) {
  // Tests parameter with literal suffix like "{value}.html"
  ts.resetRouterAndGet().setPath(http::Method::GET, "/pages/{name}.html", [](const HttpRequestView& req) {
    const auto& params = req.pathParams();
    return HttpResponse(params.begin()->second);
  });

  auto resp = test::simpleGet(ts.port(), "/pages/index.html");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("index")) << resp;
}

TEST(HttpRoutingCoverageImprovements, MultipleParametersWithSeparators) {
  // Tests parameter parsing with literal separators between params
  ts.resetRouterAndGet().setPath(http::Method::GET, "/users/{id}/posts/{postId}", [](const HttpRequestView& req) {
    const auto& params = req.pathParams();
    std::string result;
    for (const auto& [key, value] : params) {
      if (!result.empty()) {
        result.push_back(':');
      }
      result += std::string(value);
    }
    return HttpResponse(result);
  });

  auto resp = test::simpleGet(ts.port(), "/users/123/posts/456");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("123")) << resp;
  EXPECT_TRUE(resp.contains("456")) << resp;
}

TEST(HttpRoutingCoverageImprovements, CatchAllAfterParameters) {
  // Tests catch-all after parameter segment
  ts.resetRouterAndGet().setPath(http::Method::GET, "/api/{version}/files/*",
                                 [](const HttpRequestView& req) { return HttpResponse(req.path()); });

  auto resp = test::simpleGet(ts.port(), "/api/v1/files/some/deep/path");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("/api/v1/files/some/deep/path")) << resp;
}

TEST(HttpRoutingCoverageImprovements, RootPathOnly) {
  // Tests root path "/"
  ts.resetRouterAndGet().setPath(http::Method::GET, "/", [](const HttpRequestView&) { return HttpResponse("root"); });

  auto resp = test::simpleGet(ts.port(), "/");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("root")) << resp;
}

TEST(HttpRoutingCoverageImprovements, DeepNestedParameters) {
  // Tests multiple levels of nested parameters
  ts.resetRouterAndGet().setPath(http::Method::GET, "/org/{org}/team/{team}/project/{project}/issue/{issue}",
                                 [](const HttpRequestView& req) {
                                   const auto& params = req.pathParams();
                                   std::string result;
                                   for (const auto& [key, value] : params) {
                                     if (!result.empty()) {
                                       result.push_back('-');
                                     }
                                     result += std::string(value);
                                   }
                                   return HttpResponse(result);
                                 });

  auto resp = test::simpleGet(ts.port(), "/org/myorg/team/devteam/project/web/issue/42");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("myorg")) << resp;
  EXPECT_TRUE(resp.contains("devteam")) << resp;
  EXPECT_TRUE(resp.contains("web")) << resp;
  EXPECT_TRUE(resp.contains("42")) << resp;
}

TEST(HttpRoutingCoverageImprovements, PathWithTrailingWildcard) {
  // Tests a path that ends with /*
  ts.resetRouterAndGet().setPath(http::Method::GET, "/assets/*",
                                 [](const HttpRequestView& req) { return HttpResponse(req.path()); });

  auto resp = test::simpleGet(ts.port(), "/assets/css/style.css");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("/assets/css/style.css")) << resp;
}

TEST(HttpRoutingCoverageImprovements, WildcardChildWithStaticSiblings) {
  // Tests the branch where we insert a static child before a wildcard child
  // This covers: if (pNode->hasWildChild && !pNode->children.empty()) { insert before wildcard }
  // Structure: /api/{id}/files/* and /api/{id}/metadata should create both children
  // where metadata is static and * is wildcard, requiring insertion before wildcard
  ts.resetRouterAndGet();
  ts.router().setPath(http::Method::GET, "/api/{id}/files/*",
                      [](const HttpRequestView& req) { return HttpResponse("files-" + std::string(req.path())); });
  ts.router().setPath(http::Method::GET, "/api/{id}/metadata",
                      [](const HttpRequestView&) { return HttpResponse("metadata"); });

  // Test the catch-all route
  auto resp1 = test::simpleGet(ts.port(), "/api/123/files/document.txt");
  EXPECT_TRUE(resp1.starts_with("HTTP/1.1 200")) << resp1;
  EXPECT_TRUE(resp1.contains("files-")) << resp1;

  // Test the static metadata route
  auto resp2 = test::simpleGet(ts.port(), "/api/123/metadata");
  EXPECT_TRUE(resp2.starts_with("HTTP/1.1 200")) << resp2;
  EXPECT_TRUE(resp2.contains("metadata")) << resp2;
}

TEST(HttpRoutingCoverageImprovements, CatchAllAfterMultipleStaticPaths) {
  // Tests insertion of static children followed by catch-all on same node
  // This exercises the insertion logic when hasWildChild is true
  ts.resetRouterAndGet();
  ts.router().setPath(http::Method::GET, "/v1/api/users", [](const HttpRequestView&) { return HttpResponse("users"); });
  ts.router().setPath(http::Method::GET, "/v1/api/posts", [](const HttpRequestView&) { return HttpResponse("posts"); });
  ts.router().setPath(http::Method::GET, "/v1/api/*",
                      [](const HttpRequestView& req) { return HttpResponse("catch-" + std::string(req.path())); });

  auto resp1 = test::simpleGet(ts.port(), "/v1/api/users");
  EXPECT_TRUE(resp1.contains("users")) << resp1;

  auto resp2 = test::simpleGet(ts.port(), "/v1/api/posts");
  EXPECT_TRUE(resp2.contains("posts")) << resp2;

  // Test catch-all for other paths
  auto resp3 = test::simpleGet(ts.port(), "/v1/api/items");
  EXPECT_TRUE(resp3.contains("catch-")) << resp3;
}
