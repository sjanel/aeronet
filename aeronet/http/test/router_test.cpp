#include "aeronet/router.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-endpoint.hpp"
#endif

namespace aeronet {

// (no test helpers declared here)
class HttpResponseWriter;

namespace {

HttpResponse OkHandler([[maybe_unused]] const HttpRequestView& req) { return HttpResponse(http::StatusCodeOK); }
HttpResponse AcceptedHandler([[maybe_unused]] const HttpRequestView& req) {
  return HttpResponse(http::StatusCodeAccepted);
}
HttpResponse CreatedHandler([[maybe_unused]] const HttpRequestView& req) {
  return HttpResponse(http::StatusCodeCreated);
}

class RouterTest : public ::testing::Test {
 protected:
  RouterConfig cfg;
  Router router;

  // Use an aligned storage because HttpRequestView constructor should be kept private
  alignas(HttpRequestView) std::byte httpRequestStorage[sizeof(HttpRequestView)];

  const HttpRequestView& dummyReq() { return *reinterpret_cast<const HttpRequestView*>(&httpRequestStorage); }

  // Checks the status of the handler matched by localRouter and the value of its last path parameter (if not empty).
  void expectMatch(Router& localRouter, http::Method method, std::string_view path, http::StatusCode status,
                   std::string_view lastParamValue) {
    SCOPED_TRACE(path);
    auto res = localRouter.match(method, path);
    ASSERT_NE(res.requestHandler(), nullptr);
    EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), status);
    if (!lastParamValue.empty()) {
      ASSERT_FALSE(res.pathParams().empty());
      EXPECT_EQ(res.pathParams().back().value, lastParamValue);
    }
  }
};

}  // namespace

TEST_F(RouterTest, RegisterAndMatchNormalHandler) {
  bool called = false;
  router.setPath(http::Method::GET, "/hello", [&called](const HttpRequestView&) {
    called = true;
    return HttpResponse(http::StatusCodeOK);
  });

  auto res = router.match(http::Method::GET, "/hello");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.streamingHandler(), nullptr);
  ASSERT_FALSE(res.methodNotAllowed());

  // Invoke the handler via the pointer to ensure it is callable and behaves correctly

  HttpResponse resp = (*res.requestHandler())(dummyReq());
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_TRUE(called);
}

TEST_F(RouterTest, MatchPatternSegmentLiteralMismatchReturnsFalse) {
  // Pattern with mixed literal/param/literal inside a single segment: prefix{}/suffix
  router.setPath(http::Method::GET, "/items/prefix{}/suffix", OkHandler);

  // Try to match with a segment that doesn't start with the required 'prefix'
  auto res = router.match(http::Method::GET, "/items/wrong/suffix");
  // No handler should be found because the dynamic segment literal part doesn't match
  EXPECT_EQ(res.requestHandler(), nullptr);
}

TEST_F(RouterTest, MatchPatternSegmentMissingSeparatorReturnsFalse) {
  // Pattern expects a literal suffix after the param; here the request's segment lacks that suffix.
  router.setPath(http::Method::GET, "/files/prefix{}end", OkHandler);

  // Segment 'prefixonly' contains the 'prefix' but not the required trailing 'end' literal.
  auto res = router.match(http::Method::GET, "/files/prefixonly");
  EXPECT_EQ(res.requestHandler(), nullptr);
}

TEST_F(RouterTest, MatchPatternWithLiteralPrefixAndSuffixInSegment) {
  router.setPath(http::Method::GET, "/files/prefix{}end", OkHandler);

  auto res = router.match(http::Method::GET, "/files/prefixonly");
  EXPECT_EQ(res.requestHandler(), nullptr);

  res = router.match(http::Method::GET, "/files/prefixwithend");
  EXPECT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.pathParams().size(), 1U);
  EXPECT_EQ(res.pathParams()[0].key, "0");
  EXPECT_EQ(res.pathParams()[0].value, "with");

  res = router.match(http::Method::GET, "/files/prefixend");
  EXPECT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.pathParams().size(), 1U);
  EXPECT_EQ(res.pathParams()[0].key, "0");
  EXPECT_EQ(res.pathParams()[0].value, "");
}

TEST_F(RouterTest, MatchPatternLeadingLiteralPartMismatch) {
  router.setPath(http::Method::GET, "/mix/pre{id}post", OkHandler);

  // Segment does not start with required literal prefix "pre".
  auto res = router.match(http::Method::GET, "/mix/xre42post");
  EXPECT_EQ(res.requestHandler(), nullptr);
}

TEST_F(RouterTest, MatchPatternSegmentConsecutiveParamsReturnsFalse) {
  // Pattern with consecutive params in a single segment: {}/{}
  router.setPath(http::Method::GET, "/data/{}/{}", OkHandler);

  // Try to match with any segment; should fail due to consecutive params
  auto res = router.match(http::Method::GET, "/data/anything");
  EXPECT_EQ(res.requestHandler(), nullptr);
}

TEST_F(RouterTest, ConsecutiveParamsWithoutSeparatorNotPermitted) {
  // Attempt to register a route with consecutive params in a single segment: {}{}
  EXPECT_THROW(router.setPath(http::Method::GET, "/consecutive/{}{}", OkHandler), std::invalid_argument);
}

TEST_F(RouterTest, ConflictingParameterNamingThrows) {
  // Register a route with a named parameter
  router.setPath(http::Method::GET, "/items/{id}/view", OkHandler);

  // Register the same pattern but using an unnamed parameter in the same segment -> should throw
  EXPECT_THROW(router.setPath(http::Method::GET, "/items/{}/view", CreatedHandler), std::logic_error);
}

TEST_F(RouterTest, RegisterAndMatchStreamingHandler) {
  bool streamCalled = false;
  router.setPath(
      http::Method::POST, "/stream",
      [&streamCalled](const HttpRequestView&, [[maybe_unused]] HttpResponseWriter&) { streamCalled = true; });

  auto res = router.match(http::Method::POST, "/stream");
  ASSERT_EQ(res.requestHandler(), nullptr);
  ASSERT_NE(res.streamingHandler(), nullptr);
  ASSERT_FALSE(res.methodNotAllowed());

  // We cannot easily construct an HttpResponseWriter here without a real SingleHttpServer.
  // Verifying non-null streamingHandler is sufficient for the Router::match contract.
  EXPECT_FALSE(streamCalled);
}

TEST_F(RouterTest, MethodNotAllowedAndFallback) {
  router.setPath(http::Method::GET, "/onlyget", OkHandler);

  // POST should result in methodNotAllowed
  auto resPost = router.match(http::Method::POST, "/onlyget");
  EXPECT_TRUE(resPost.methodNotAllowed());
  EXPECT_EQ(resPost.requestHandler(), nullptr);

  // GET should match
  auto resGet = router.match(http::Method::GET, "/onlyget");
  EXPECT_FALSE(resGet.methodNotAllowed());
  EXPECT_NE(resGet.requestHandler(), nullptr);

  // No path registered -> fallback to no handler (empty)
  auto resMissing = router.match(http::Method::GET, "/missing");
  EXPECT_EQ(resMissing.requestHandler(), nullptr);
  EXPECT_EQ(resMissing.streamingHandler(), nullptr);
  EXPECT_FALSE(resMissing.methodNotAllowed());
}

// The methods of the route of a 405, listed by its Allow header, are the ones reported by allowedMethods().
TEST_F(RouterTest, MethodNotAllowedReportsTheMethodsOfTheRoute) {
  router.setPath(http::Method::GET | http::Method::PATCH, "/literal", OkHandler);
  router.setPath(http::Method::PUT, "/literal", [](const HttpRequestView&, HttpResponseWriter&) {});
  router.setPath(http::Method::DELETE, "/items/{id}", OkHandler);
  router.setPath(http::Method::GET, "/items/{id}", [](const HttpRequestView&, HttpResponseWriter&) {});
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  router.setPath(http::Method::HEAD, "/items/{id}",
                 AsyncRequestHandler([](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(); }));
  static constexpr http::MethodBmp kItemsMethods = http::Method::GET | http::Method::DELETE | http::Method::HEAD;
#else
  static constexpr http::MethodBmp kItemsMethods = http::Method::GET | http::Method::DELETE;
#endif

  const auto literal = router.match(http::Method::POST, "/literal");
  ASSERT_TRUE(literal.methodNotAllowed());
  EXPECT_EQ(literal.allowedMethods(), http::Method::GET | http::Method::PUT | http::Method::PATCH);
  EXPECT_EQ(literal.allowedMethods(), router.allowedMethods("/literal"));

  const auto pattern = router.match(http::Method::POST, "/items/42");
  ASSERT_TRUE(pattern.methodNotAllowed());
  EXPECT_EQ(pattern.allowedMethods(), kItemsMethods);
  EXPECT_EQ(pattern.allowedMethods(), router.allowedMethods("/items/42"));
}

TEST_F(RouterTest, GlobalDefaultHandlersUsedWhenNoPath) {
  router.setDefault([](const HttpRequestView&) { return HttpResponse(204); });

  auto res = router.match(http::Method::GET, "/nope");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.streamingHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());

  // streaming default
  Router r2;
  bool sCalled = false;
  r2.setDefault([&sCalled](const HttpRequestView&, HttpResponseWriter&) { sCalled = true; });
  auto res2 = r2.match(http::Method::GET, "/nope");
  ASSERT_EQ(res2.requestHandler(), nullptr);
  ASSERT_NE(res2.streamingHandler(), nullptr);
}

TEST_F(RouterTest, MatchedPathHandlerTakesPrecedenceOverGlobalDefault) {
  router.setDefault(AcceptedHandler);
  router.setPath(http::Method::GET, "/exact", OkHandler);

  auto res = router.match(http::Method::GET, "/exact");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), http::StatusCodeOK);
  EXPECT_FALSE(res.methodNotAllowed());
}

TEST_F(RouterTest, MethodNotAllowedDoesNotFallBackToGlobalDefault) {
  router.setDefault(AcceptedHandler);
  router.setPath(http::Method::GET, "/exact", OkHandler);

  auto res = router.match(http::Method::POST, "/exact");
  EXPECT_TRUE(res.methodNotAllowed());
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_EQ(res.streamingHandler(), nullptr);
}

TEST_F(RouterTest, DefaultCorsPolicyAppliedToMatchedRouteWithoutOverride) {
  RouterConfig corsCfg;
  corsCfg.withDefaultCorsPolicy(CorsPolicy(CorsPolicy::Active::On).allowAnyOrigin());
  Router corsRouter(corsCfg);
  corsRouter.setPath(http::Method::GET, "/cors", OkHandler);

  auto res = corsRouter.match(http::Method::GET, "/cors");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_NE(res.corsPolicy(), nullptr);
  EXPECT_EQ(res.corsPolicy(), &corsRouter.config().defaultCorsPolicy);
  EXPECT_TRUE(res.corsPolicy()->active());
}

TEST_F(RouterTest, PerRouteCorsOverridesDefaultCorsPolicy) {
  RouterConfig corsCfg;
  corsCfg.withDefaultCorsPolicy(CorsPolicy(CorsPolicy::Active::On).allowAnyOrigin());
  Router corsRouter(corsCfg);
  corsRouter.setPath(http::Method::GET, "/cors", OkHandler)
      .cors(CorsPolicy(CorsPolicy::Active::On).allowOrigin("https://route.example"));

  auto res = corsRouter.match(http::Method::GET, "/cors");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_NE(res.corsPolicy(), nullptr);
  EXPECT_NE(res.corsPolicy(), &corsRouter.config().defaultCorsPolicy);
  EXPECT_TRUE(res.corsPolicy()->active());
}

TEST_F(RouterTest, GlobalMiddlewareAccessorsExposeRegistrationOrder) {
  vector<int> callOrder;
  router.addRequestMiddleware([&callOrder](HttpRequestView&) {
    callOrder.push_back(1);
    return MiddlewareResult::Continue();
  });
  router.addRequestMiddleware([&callOrder](HttpRequestView&) {
    callOrder.push_back(2);
    return MiddlewareResult::Continue();
  });
  router.addResponseMiddleware([&callOrder](const HttpRequestView&, HttpResponse&) { callOrder.push_back(3); });
  router.addResponseMiddleware([&callOrder](const HttpRequestView&, HttpResponse&) { callOrder.push_back(4); });

  ASSERT_EQ(router.globalRequestMiddleware().size(), 2U);
  ASSERT_EQ(router.globalResponseMiddleware().size(), 2U);

  auto& mutableReq = *reinterpret_cast<HttpRequestView*>(&httpRequestStorage);
  HttpResponse response;
  EXPECT_TRUE(router.globalRequestMiddleware()[0](mutableReq).shouldContinue());
  EXPECT_TRUE(router.globalRequestMiddleware()[1](mutableReq).shouldContinue());
  router.globalResponseMiddleware()[0](dummyReq(), response);
  router.globalResponseMiddleware()[1](dummyReq(), response);

  ASSERT_EQ(callOrder.size(), 4U);
  EXPECT_EQ(callOrder[0], 1);
  EXPECT_EQ(callOrder[1], 2);
  EXPECT_EQ(callOrder[2], 3);
  EXPECT_EQ(callOrder[3], 4);
}

TEST_F(RouterTest, ClearRemovesHandlersDefaultsAndMiddlewareButKeepsConfig) {
  RouterConfig strictCfg;
  strictCfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  Router cleared(strictCfg);
  cleared.setDefault(OkHandler);
  cleared.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  cleared.addResponseMiddleware([](const HttpRequestView&, HttpResponse&) {});
  cleared.setPath(http::Method::GET, "/literal", OkHandler);
  cleared.setPath(http::Method::GET, "/users/{id}", AcceptedHandler);

  cleared.clear();

  EXPECT_EQ(cleared.config().trailingSlashPolicy, RouterConfig::TrailingSlashPolicy::Strict);
  EXPECT_TRUE(cleared.globalRequestMiddleware().empty());
  EXPECT_TRUE(cleared.globalResponseMiddleware().empty());

  auto literal = cleared.match(http::Method::GET, "/literal");
  EXPECT_FALSE(literal.hasHandler());
  EXPECT_FALSE(literal.methodNotAllowed());
  EXPECT_EQ(cleared.allowedMethods("/literal"), 0U);

  auto dynamic = cleared.match(http::Method::GET, "/users/42");
  EXPECT_FALSE(dynamic.hasHandler());
  EXPECT_FALSE(dynamic.methodNotAllowed());

  cleared.setPath(http::Method::GET, "/after-clear", AcceptedHandler);
  auto reused = cleared.match(http::Method::GET, "/after-clear");
  ASSERT_NE(reused.requestHandler(), nullptr);
  EXPECT_EQ((*reused.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, TrailingSlashRedirectAndNormalize) {
  // Redirect policy: registering /p should redirect /p/ -> AddSlash or RemoveSlash depending

  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect);
  router = Router(cfg);

  router.setPath(http::Method::GET, "/can", OkHandler);

  // exact match
  auto resExact = router.match(http::Method::GET, "/can");
  EXPECT_NE(resExact.requestHandler(), nullptr);
  EXPECT_EQ(resExact.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::None);

  // non-exact with trailing slash should request redirect (RemoveSlash)
  auto resSlashed = router.match(http::Method::GET, "/can/");
  EXPECT_EQ(resSlashed.requestHandler(), nullptr);
  EXPECT_EQ(resSlashed.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::RemoveSlash);
}

TEST_F(RouterTest, HeadFallbackToGet) {
  router.setPath(http::Method::GET, "/hf", OkHandler);

  // HEAD should fallback to GET handler when no explicit HEAD handler registered
  auto resHead = router.match(http::Method::HEAD, "/hf");
  EXPECT_NE(resHead.requestHandler(), nullptr);
  EXPECT_EQ(resHead.streamingHandler(), nullptr);
  EXPECT_FALSE(resHead.methodNotAllowed());
}

TEST_F(RouterTest, ExplicitHeadHandlerUsed) {
  // Explicit HEAD handler should be preferred over GET
  router.setPath(http::Method::GET, "/head", OkHandler);
  router.setPath(http::Method::HEAD, "/head", CreatedHandler);

  auto res = router.match(http::Method::HEAD, "/head");
  ASSERT_NE(res.requestHandler(), nullptr);
  alignas(HttpRequestView) std::byte storage[sizeof(HttpRequestView)];
  const HttpRequestView& req = *reinterpret_cast<const HttpRequestView*>(&storage);
  EXPECT_EQ((*res.requestHandler())(req).status(), 201);
}

TEST_F(RouterTest, HeadFallbackToStreamingGet) {
  // If GET is registered as a streaming handler, HEAD should fallback to that streaming handler
  router.setPath(http::Method::GET, "/hstream", StreamingHandler([](const HttpRequestView&, HttpResponseWriter&) {}));

  auto res = router.match(http::Method::HEAD, "/hstream");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_NE(res.streamingHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST_F(RouterTest, HeadFallbackToAsyncGet) {
  // If GET is registered as an async handler, HEAD should fallback to that async handler
  router.setPath(http::Method::GET, "/haasync",
                 AsyncRequestHandler([]([[maybe_unused]] HttpRequestView& req) -> RequestTask<HttpResponse> {
                   co_return HttpResponse(200);
                 }));

  auto res = router.match(http::Method::HEAD, "/haasync");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_EQ(res.streamingHandler(), nullptr);
  EXPECT_NE(res.asyncRequestHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
}
#endif

TEST_F(RouterTest, ExplicitHeadStreamingAndAsyncHandlers) {
  // Explicit streaming HEAD handler
  Router r1;
  r1.setPath(http::Method::HEAD, "/hds", StreamingHandler([](const HttpRequestView&, HttpResponseWriter&) {}));
  auto r1res = r1.match(http::Method::HEAD, "/hds");
  EXPECT_EQ(r1res.requestHandler(), nullptr);
  EXPECT_NE(r1res.streamingHandler(), nullptr);

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Explicit async HEAD handler
  Router r2;
  r2.setPath(http::Method::HEAD, "/hda",
             AsyncRequestHandler([]([[maybe_unused]] HttpRequestView& req) -> RequestTask<HttpResponse> {
               co_return HttpResponse(202);
             }));
  auto r2res = r2.match(http::Method::HEAD, "/hda");
  EXPECT_EQ(r2res.requestHandler(), nullptr);
  EXPECT_EQ(r2res.streamingHandler(), nullptr);
  EXPECT_NE(r2res.asyncRequestHandler(), nullptr);
#endif
}

TEST_F(RouterTest, HeadMethodNotAllowedWhenNoGetOrHead) {
  router.setPath(http::Method::POST, "/onlypost", OkHandler);
  auto res = router.match(http::Method::HEAD, "/onlypost");
  EXPECT_TRUE(res.methodNotAllowed());
}

TEST_F(RouterTest, MethodMergingAndOverwrite) {
  // register GET and then add POST using method-bmp OR
  router.setPath(http::Method::GET, "/merge", OkHandler);
  router.setPath(http::Method::POST, "/merge", CreatedHandler);

  auto rGet = router.match(http::Method::GET, "/merge");
  EXPECT_NE(rGet.requestHandler(), nullptr);
  EXPECT_FALSE(rGet.methodNotAllowed());

  auto rPost = router.match(http::Method::POST, "/merge");
  EXPECT_NE(rPost.requestHandler(), nullptr);
  EXPECT_FALSE(rPost.methodNotAllowed());
}

TEST_F(RouterTest, MethodBitmapRegistersMultipleHandlers) {
  router.setPath(http::Method::GET | http::Method::POST, "/combo",
                 [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  auto getRes = router.match(http::Method::GET, "/combo");
  EXPECT_NE(getRes.requestHandler(), nullptr);
  EXPECT_FALSE(getRes.methodNotAllowed());

  auto postRes = router.match(http::Method::POST, "/combo");
  EXPECT_NE(postRes.requestHandler(), nullptr);
  EXPECT_FALSE(postRes.methodNotAllowed());
}

TEST_F(RouterTest, StreamingVsNormalConflictThrows) {
  router.setPath(http::Method::GET, "/conf", [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });
  // Attempting to register a streaming handler for the same path+method should throw
  EXPECT_THROW(
      router.setPath(http::Method::GET, "/conf", StreamingHandler([](const HttpRequestView&, HttpResponseWriter&) {})),
      std::logic_error);
}

TEST_F(RouterTest, NormalizeLiteralEntryWithoutHandlersDoesNotMatch) {
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Normalize);
  router = Router(cfg);

  EXPECT_THROW(router.setPath(http::Method::GET, "/norm-empty", RequestHandler{}), std::invalid_argument);

  auto res = router.match(http::Method::GET, "/norm-empty");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
  EXPECT_EQ(res.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::None);

  auto resSlash = router.match(http::Method::GET, "/norm-empty/");
  EXPECT_EQ(resSlash.requestHandler(), nullptr);
  EXPECT_FALSE(resSlash.methodNotAllowed());
  EXPECT_EQ(resSlash.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::None);
}

TEST_F(RouterTest, NormalizePatternRouteWithoutHandlersDoesNotMatch) {
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Normalize);
  router = Router(cfg);

  EXPECT_THROW(router.setPath(http::Method::GET, "/norm-empty/{id}", RequestHandler{}), std::invalid_argument);

  auto res = router.match(http::Method::GET, "/norm-empty/42");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
  EXPECT_EQ(res.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::None);

  auto resSlash = router.match(http::Method::GET, "/norm-empty/42/");
  EXPECT_EQ(resSlash.requestHandler(), nullptr);
  EXPECT_FALSE(resSlash.methodNotAllowed());
  EXPECT_EQ(resSlash.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::None);
}

TEST_F(RouterTest, TrailingSlashStrictAndNormalize) {
  // Strict: /a/ registered does not match /a
  RouterConfig cfgStrict;
  cfgStrict.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  Router rStrict(cfgStrict);
  rStrict.setPath(http::Method::GET, "/s/", [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });
  auto res1 = rStrict.match(http::Method::GET, "/s/");
  EXPECT_NE(res1.requestHandler(), nullptr);
  auto res1b = rStrict.match(http::Method::GET, "/s");
  EXPECT_EQ(res1b.requestHandler(), nullptr);

  // Normalize: registering /n/ makes /n acceptable
  RouterConfig cfgNorm;
  cfgNorm.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Normalize);
  Router rNorm(cfgNorm);
  rNorm.setPath(http::Method::GET, "/n/", [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });
  auto res2 = rNorm.match(http::Method::GET, "/n");
  EXPECT_NE(res2.requestHandler(), nullptr);
}

TEST_F(RouterTest, NormalizeWithWildcard) {
  router = Router(RouterConfig{}.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Normalize));

  router.setPath(http::Method::GET, "/a/*", OkHandler);

  auto res = router.match(http::Method::GET, "/a/");
  ASSERT_NE(res.requestHandler(), nullptr);

  auto res2 = router.match(http::Method::GET, "/a");
  ASSERT_NE(res2.requestHandler(), nullptr);
}

TEST_F(RouterTest, CapturesNamedParameters) {
  router.setPath(http::Method::GET, "/users/{userId}/posts/{postId}",
                 [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  auto res = router.match(http::Method::GET, "/users/42/posts/abc");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.pathParams().size(), 2U);
  EXPECT_EQ(res.pathParams()[0].key, "userId");
  EXPECT_EQ(res.pathParams()[0].value, "42");
  EXPECT_EQ(res.pathParams()[1].key, "postId");
  EXPECT_EQ(res.pathParams()[1].value, "abc");
}

TEST_F(RouterTest, CapturesUnnamedParametersAsIndices) {
  router.setPath(http::Method::GET, "/files/{}/chunk/{}",
                 [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  auto res = router.match(http::Method::GET, "/files/alpha/chunk/123");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.pathParams().size(), 2U);
  EXPECT_EQ(res.pathParams()[0].key, "0");
  EXPECT_EQ(res.pathParams()[0].value, "alpha");
  EXPECT_EQ(res.pathParams()[1].key, "1");
  EXPECT_EQ(res.pathParams()[1].value, "123");
}

TEST_F(RouterTest, SupportsLiteralAndParamMixWithinSegment) {
  router.setPath(http::Method::GET, "/api/v{}/foo{}bar",
                 [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  auto res = router.match(http::Method::GET, "/api/v1/foo123bar");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.pathParams().size(), 2U);
  EXPECT_EQ(res.pathParams()[0].value, "1");
  EXPECT_EQ(res.pathParams()[1].value, "123");
}

TEST_F(RouterTest, EmptyPathInvalid) {
  EXPECT_THROW(router.setPath(http::Method::GET, "", OkHandler), std::invalid_argument);
  EXPECT_THROW((void)router.match(http::Method::GET, ""), std::invalid_argument);
  EXPECT_THROW((void)router.allowedMethods(""), std::invalid_argument);
}

TEST_F(RouterTest, PathNotStartingWithSlashInvalid) {
  EXPECT_THROW(router.setPath(http::Method::GET, "noslash", OkHandler), std::invalid_argument);
}

TEST_F(RouterTest, WildcardMatchesRemainingSegments) {
  router.setPath(http::Method::GET, "/static/*",
                 [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  auto res = router.match(http::Method::GET, "/static/css/app/main.css");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ(res.pathParams().size(), 0U);
}

TEST_F(RouterTest, SpecialOperations) {
  router.setPath(http::Method::GET, "/x", OkHandler);
  Router moved(std::move(router));
  Router anotherRouter;
  anotherRouter = std::move(moved);

  EXPECT_TRUE(anotherRouter.match(http::Method::GET, "/x").hasHandler());

  moved = anotherRouter;
  EXPECT_TRUE(moved.match(http::Method::GET, "/x").hasHandler());

  auto& routerBis = anotherRouter;
  routerBis = anotherRouter;             // should be no-op
  routerBis = std::move(anotherRouter);  // should be no-op
}

TEST_F(RouterTest, CopyConstructorCopiesHandlersAndPatterns) {
  bool calledA = false;
  router.setPath(http::Method::GET, "/copy/a", [&calledA](const HttpRequestView&) {
    calledA = true;
    return HttpResponse(200);
  });

  bool calledB = false;
  // complex pattern with params and literal mix
  router.setPath(http::Method::POST, "/files/v{}/part/{}", [&calledB](const HttpRequestView&) {
    calledB = true;
    return HttpResponse(201);
  });

  // streaming handler
  bool streamCalled = false;
  router.setPath(
      http::Method::PUT, "/stream/x",
      StreamingHandler([&streamCalled](const HttpRequestView&, HttpResponseWriter&) { streamCalled = true; }));

  // wildcard
  router.setPath(http::Method::GET, "/wild/*", OkHandler);

  // copy-construct
  Router clone(router);

  // original handlers still work
  // prepare a dummy HttpRequestView storage used for invoking handlers in tests
  alignas(HttpRequestView) std::byte dummyReqStorage[sizeof(HttpRequestView)];
  const HttpRequestView& dummyReq = *reinterpret_cast<const HttpRequestView*>(&dummyReqStorage);

  auto resFromOriginal = router.match(http::Method::GET, "/copy/a");
  ASSERT_NE(resFromOriginal.requestHandler(), nullptr);
  (*resFromOriginal.requestHandler())(dummyReq);

  auto resFromClone = clone.match(http::Method::GET, "/copy/a");
  ASSERT_NE(resFromClone.requestHandler(), nullptr);
  (*resFromClone.requestHandler())(dummyReq);

  EXPECT_TRUE(calledA);

  auto resPost = clone.match(http::Method::POST, "/files/v1/part/xyz");
  ASSERT_NE(resPost.requestHandler(), nullptr);
  (*resPost.requestHandler())(dummyReq);
  EXPECT_TRUE(calledB);

  auto resStream = clone.match(http::Method::PUT, "/stream/x");
  ASSERT_NE(resStream.streamingHandler(), nullptr);
  // don't invoke streaming handler here; presence is sufficient

  auto resWild = clone.match(http::Method::GET, "/wild/any/path/here");
  ASSERT_NE(resWild.requestHandler(), nullptr);
}

TEST_F(RouterTest, CopyAssignmentPreservesHandlersAndIsIndependent) {
  Router baseRouter;

  int invokedOriginal = 0;
  baseRouter.setPath(http::Method::GET, "/indep/x", [&invokedOriginal](const HttpRequestView&) {
    ++invokedOriginal;
    return HttpResponse(200);
  });

  Router destRouter;
  destRouter = baseRouter;  // copy-assign

  // Both should match initially
  alignas(HttpRequestView) std::byte dummyStorage2[sizeof(HttpRequestView)];
  const HttpRequestView& dummyReq2 = *reinterpret_cast<const HttpRequestView*>(&dummyStorage2);

  auto rBase = baseRouter.match(http::Method::GET, "/indep/x");
  ASSERT_NE(rBase.requestHandler(), nullptr);
  (*rBase.requestHandler())(dummyReq2);
  EXPECT_EQ(invokedOriginal, 1);

  auto rDest = destRouter.match(http::Method::GET, "/indep/x");
  ASSERT_NE(rDest.requestHandler(), nullptr);
  (*rDest.requestHandler())(dummyReq2);
  // assignment should have copied handler behaviour
  EXPECT_EQ(invokedOriginal, 2);

  // Now mutate original: overwrite handler for the same path
  baseRouter.setPath(http::Method::GET, "/indep/x", CreatedHandler);

  // base now has new handler; dest should still have the old one
  auto rBase2 = baseRouter.match(http::Method::GET, "/indep/x");
  ASSERT_NE(rBase2.requestHandler(), nullptr);
  HttpResponse respBase = (*rBase2.requestHandler())(dummyReq2);
  EXPECT_EQ(respBase.status(), 201);

  auto rDest2 = destRouter.match(http::Method::GET, "/indep/x");
  ASSERT_NE(rDest2.requestHandler(), nullptr);
  HttpResponse respDest = (*rDest2.requestHandler())(dummyReq2);
  EXPECT_EQ(respDest.status(), 200);
}

TEST_F(RouterTest, CopyAssignmentDeepCopiesMixedSegmentLiteralsAfterSourceDestruction) {
  bool called = false;
  Router clone;

  {
    Router source;
    source.setPath(http::Method::GET, "/copy/pre{id}post", [&called](const HttpRequestView&) {
      called = true;
      return HttpResponse(200);
    });

    clone = source;
  }

  auto res = clone.match(http::Method::GET, "/copy/pre42post");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.pathParams().size(), 1U);
  EXPECT_EQ(res.pathParams()[0].key, "id");
  EXPECT_EQ(res.pathParams()[0].value, "42");

  HttpResponse resp = (*res.requestHandler())(dummyReq());
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(called);
}

TEST_F(RouterTest, CopyAssignmentDeepCopiesSingleParamConstraintAfterSourceDestruction) {
  bool called = false;
  Router clone;

  {
    Router source;
    source.setPath(http::Method::GET, "/copy/{id:[0-9]+}", [&called](const HttpRequestView&) {
      called = true;
      return HttpResponse(200);
    });

    clone = source;
  }

  auto valid = clone.match(http::Method::GET, "/copy/42");
  ASSERT_NE(valid.requestHandler(), nullptr);
  ASSERT_EQ(valid.pathParams().size(), 1U);
  EXPECT_EQ(valid.pathParams()[0].key, "id");
  EXPECT_EQ(valid.pathParams()[0].value, "42");
  EXPECT_EQ((*valid.requestHandler())(dummyReq()).status(), 200);
  EXPECT_TRUE(called);

  auto invalid = clone.match(http::Method::GET, "/copy/abc");
  EXPECT_EQ(invalid.requestHandler(), nullptr);
}

TEST_F(RouterTest, CopyPreservesTrailingSlashVariantsAndMethodTypes) {
  Router rTs;
  rTs.setPath(http::Method::GET, "/ts/", OkHandler);
  rTs.setPath(http::Method::POST, "/ts", CreatedHandler);

  Router cTs(rTs);

  // GET /ts/ should match in clone
  auto rg = cTs.match(http::Method::GET, "/ts/");
  ASSERT_NE(rg.requestHandler(), nullptr);

  // POST /ts should match in clone
  auto rp = cTs.match(http::Method::POST, "/ts");
  ASSERT_NE(rp.requestHandler(), nullptr);
  alignas(HttpRequestView) std::byte dummyTsReq[sizeof(HttpRequestView)];
  const HttpRequestView& dummyTs = *reinterpret_cast<const HttpRequestView*>(&dummyTsReq);
  HttpResponse resp = (*rp.requestHandler())(dummyTs);
  EXPECT_EQ(resp.status(), 201);
}

TEST_F(RouterTest, CopyHandlesHeadFallbackAndMethodBitmaps) {
  Router rHf;
  rHf.setPath(http::Method::GET, "/hfcopy", OkHandler);
  Router cHf = rHf;

  // HEAD should fallback to GET in clone
  auto rh = cHf.match(http::Method::HEAD, "/hfcopy");
  EXPECT_NE(rh.requestHandler(), nullptr);
  EXPECT_FALSE(rh.methodNotAllowed());
}

TEST_F(RouterTest, CopyPreservesLiteralOnlyFastPath) {
  // Test that literal-only routes (no patterns) are correctly cloned with fast-path optimization
  Router original;

  int callCount = 0;
  original.setPath(http::Method::GET, "/api/v1/users/list", [&callCount](const HttpRequestView&) {
    ++callCount;
    return HttpResponse(200);
  });

  // Clone the router
  Router clone = original;

  // Verify both original and clone work correctly
  alignas(HttpRequestView) std::byte dummyStorage[sizeof(HttpRequestView)];
  const HttpRequestView& dummyReq = *reinterpret_cast<const HttpRequestView*>(&dummyStorage);

  auto resOriginal = original.match(http::Method::GET, "/api/v1/users/list");
  ASSERT_NE(resOriginal.requestHandler(), nullptr);
  (*resOriginal.requestHandler())(dummyReq);
  EXPECT_EQ(callCount, 1);

  auto resClone = clone.match(http::Method::GET, "/api/v1/users/list");
  ASSERT_NE(resClone.requestHandler(), nullptr);
  (*resClone.requestHandler())(dummyReq);
  EXPECT_EQ(callCount, 2);

  // Verify independence: modifying original doesn't affect clone
  original.setPath(http::Method::GET, "/api/v1/users/list", [](const HttpRequestView&) { return HttpResponse(404); });

  auto resCloneAfter = clone.match(http::Method::GET, "/api/v1/users/list");
  ASSERT_NE(resCloneAfter.requestHandler(), nullptr);
  HttpResponse resp = (*resCloneAfter.requestHandler())(dummyReq);
  EXPECT_EQ(resp.status(), 200);  // Clone still has old handler
  EXPECT_EQ(callCount, 3);
}

TEST_F(RouterTest, CopyAssignmentDeepCopiesLiteralOnlyFastPathAfterSourceDestruction) {
  bool called = false;
  Router clone;

  {
    Router source;
    source.setPath(http::Method::GET, "/literal/{{}}/end", [&called](const HttpRequestView&) {
      called = true;
      return HttpResponse(200);
    });

    clone = source;
  }

  auto res = clone.match(http::Method::GET, "/literal/{}/end");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), 200);
  EXPECT_TRUE(called);

  EXPECT_EQ(clone.allowedMethods("/literal/{}/end"), static_cast<http::MethodBmp>(http::Method::GET));
}

TEST_F(RouterTest, CopyAssignmentHandlesTopLevelCatchAllWithEmptyRootPath) {
  bool called = false;
  Router clone;

  {
    Router source;
    source.setPath(http::Method::GET, "/*", [&called](const HttpRequestView&) {
      called = true;
      return HttpResponse(200);
    });

    clone = source;
  }

  auto rootRes = clone.match(http::Method::GET, "/");
  ASSERT_NE(rootRes.requestHandler(), nullptr);
  EXPECT_EQ((*rootRes.requestHandler())(dummyReq()).status(), 200);

  auto pathRes = clone.match(http::Method::GET, "/anything/here");
  ASSERT_NE(pathRes.requestHandler(), nullptr);
  EXPECT_EQ((*pathRes.requestHandler())(dummyReq()).status(), 200);
  EXPECT_TRUE(called);
}

TEST_F(RouterTest, RegisterWildcardTwiceExercisesExistingChild) {
  // First registration should allocate pWildcardChild
  router.setPath(http::Method::GET, "/dup/*", OkHandler);

  // Second registration for the same pattern should find the existing pWildcardChild and not reallocate.
  // This exercises the branch where node->pWildcardChild != nullptr inside setPathInternal.
  router.setPath(http::Method::POST, "/dup/*", CreatedHandler);

  // Matching both GET and POST should succeed
  auto m1 = router.match(http::Method::GET, "/dup/anything/here");
  EXPECT_NE(m1.requestHandler(), nullptr);
  auto m2 = router.match(http::Method::POST, "/dup/other");
  EXPECT_NE(m2.requestHandler(), nullptr);
}

TEST_F(RouterTest, DuplicateDynamicEdge) {
  // Register a dynamic pattern with a parameter in the segment
  router.setPath(http::Method::GET, "/users/{id}/profile", OkHandler);

  // Register the same dynamic pattern again (should find existing dynamic edge)
  // This path uses std::string to exercise the overloads and code paths used in practice.
  router.setPath(http::Method::POST, "/users/{id}/profile", CreatedHandler);

  // Match to ensure router still behaves
  EXPECT_NE(router.match(http::Method::GET, "/users/42/profile").requestHandler(), nullptr);
  EXPECT_NE(router.match(http::Method::POST, "/users/42/profile").requestHandler(), nullptr);
}

TEST_F(RouterTest, NonCopyableHandlerAcrossMultipleMethods) {
  // Construct a callable type that becomes invalid when copied: copies will throw on invocation.
  struct Poisonable {
    // mutable so operator() can be const
    mutable bool valid{true};
    Poisonable() = default;
    // Copying creates an invalid copy
    Poisonable(const Poisonable& /*other*/) : valid(false) {}
    HttpResponse operator()(const HttpRequestView& /*req*/) const {
      if (!valid) {
        throw std::bad_function_call();
      }
      return HttpResponse(200);
    }
  };

  std::function<HttpResponse(const HttpRequestView&)> handler = Poisonable{};

  http::MethodBmp methods =
      static_cast<http::MethodBmp>(http::Method::GET) | static_cast<http::MethodBmp>(http::Method::POST);

  router.setPath(methods, "/nc", std::move(handler));

  alignas(HttpRequestView) std::byte reqStorage[sizeof(HttpRequestView)];
  const HttpRequestView& dummyReq = *reinterpret_cast<const HttpRequestView*>(&reqStorage);

  // Invoke both methods and record outcomes: one should succeed, the other should throw
  int successCount = 0;
  int throwCount = 0;

  auto tryInvoke = [&](http::Method method) {
    auto res = router.match(method, "/nc");
    if (res.requestHandler() == nullptr) {
      return;  // treat as not registered
    }
    try {
      HttpResponse response = (*res.requestHandler())(dummyReq);
      if (response.status() == 200) {
        ++successCount;
      }
    } catch (const std::bad_function_call&) {
      ++throwCount;
    }
  };

  tryInvoke(http::Method::GET);
  tryInvoke(http::Method::POST);

  // At least one method should throw std::bad_function_call due to an invalid copied callable
  EXPECT_GE(throwCount, 1);
}

TEST_F(RouterTest, CompilePatternErrorsAndEscapes) {
  // Path must begin with '/'
  EXPECT_THROW(router.setPath(http::Method::GET, "no-slash", OkHandler), std::invalid_argument);

  // Empty segment
  EXPECT_THROW(router.setPath(http::Method::GET, "/a//b", OkHandler), std::invalid_argument);

  // Unterminated brace
  EXPECT_THROW(router.setPath(http::Method::GET, "/u{bad", OkHandler), std::invalid_argument);

  // Escaped braces should be accepted literally
  router.setPath(http::Method::GET, "/literal/{{}}/end", OkHandler);
  auto res = router.match(http::Method::GET, "/literal/{} /end");
  // no match because space inserted; ensure matching doesn't crash
  EXPECT_EQ(res.requestHandler(), nullptr);

  res = router.match(http::Method::GET, "/literal/{}/end");
  EXPECT_NE(res.requestHandler(), nullptr);

  // Standalone '}' in a literal path is kept verbatim (mid-path and at end of path).
  router.setPath(http::Method::GET, "/literal/a}b", OkHandler);
  router.setPath(http::Method::GET, "/literal/a}", AcceptedHandler);
  EXPECT_NE(router.match(http::Method::GET, "/literal/a}b").requestHandler(), nullptr);
  EXPECT_NE(router.match(http::Method::GET, "/literal/a}").requestHandler(), nullptr);
}

TEST_F(RouterTest, EscapedLiteralOnlyRouteSupportsMultipleRegistrations) {
  router.setPath(http::Method::GET, "/literal/{{}}/end", OkHandler);
  router.setPath(http::Method::POST, "/literal/{{}}/end", CreatedHandler);

  auto getRes = router.match(http::Method::GET, "/literal/{}/end");
  ASSERT_NE(getRes.requestHandler(), nullptr);
  EXPECT_EQ((*getRes.requestHandler())(dummyReq()).status(), 200);

  auto postRes = router.match(http::Method::POST, "/literal/{}/end");
  ASSERT_NE(postRes.requestHandler(), nullptr);
  EXPECT_EQ((*postRes.requestHandler())(dummyReq()).status(), 201);

  const auto allowed = router.allowedMethods("/literal/{}/end");
  EXPECT_NE((allowed & static_cast<http::MethodBmp>(http::Method::GET)), 0U);
  EXPECT_NE((allowed & static_cast<http::MethodBmp>(http::Method::POST)), 0U);
}

TEST_F(RouterTest, EscapedBracesAroundASingleParam) {
  struct Case {
    std::string_view pattern;
    std::string_view path;
    std::string_view key;
  };
  static constexpr Case kCases[]{
      {"/mix/{{}}/{id}/{{end}}", "/mix/{}/42/{end}", "id"},
      {"/mix/{{}}/{}/{{end}}", "/mix/{}/42/{end}", "0"},
      {"/mix/a}}{id}/end", "/mix/a}42/end", "id"},
      // A constrained param followed by an escaped literal '}'.
      {"/mix/{id:[0-9]+}}}/end", "/mix/42}/end", "id"},
      // After {id}, the literal part 'a' gets the escaped close brace appended.
      {"/mix/{id}a}}/end", "/mix/42a}/end", "id"},
      // The segment starts with an escaped close brace, before any literal or param part exists.
      {"/mix/}}{id}/end", "/mix/}42/end", "id"},
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(tc.pattern);
    Router localRouter;
    localRouter.setPath(http::Method::GET, tc.pattern, OkHandler);

    auto res = localRouter.match(http::Method::GET, tc.path);
    ASSERT_NE(res.requestHandler(), nullptr);
    ASSERT_EQ(res.pathParams().size(), 1U);
    EXPECT_EQ(res.pathParams()[0].key, tc.key);
    EXPECT_EQ(res.pathParams()[0].value, "42");
  }
}

TEST_F(RouterTest, MixedNamedAndUnnamedParamsDisallowed) {
  EXPECT_THROW(router.setPath(http::Method::GET, "/mix/{}/{id}", OkHandler), std::invalid_argument);
  EXPECT_THROW(router.setPath(http::Method::GET, "/mix/{id}/{}/", OkHandler), std::invalid_argument);
}

TEST_F(RouterTest, UnterminatedBraceInPatternThrows) {
  EXPECT_THROW(router.setPath(http::Method::GET, "/bad/{param", OkHandler), std::invalid_argument);
  EXPECT_THROW(router.setPath(http::Method::GET, "/also/bad/{", OkHandler), std::invalid_argument);
}

TEST_F(RouterTest, FindWildcardEscapedAndTrailingOpenBrace) {
  // Explicit case: escaped open brace '{{' should be treated as literal and skipped by FindWildcard
  router.setPath(http::Method::GET, "/fw/{{}}/{id}/end", [](const HttpRequestView&) { return HttpResponse(200); });
  auto res = router.match(http::Method::GET, "/fw/{}/42/end");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.pathParams().size(), 1U);
  EXPECT_EQ(res.pathParams()[0].key, "id");
  EXPECT_EQ(res.pathParams()[0].value, "42");

  // Trailing open brace should raise an error (FindWildcard sees '{' at end -> second condition false)
  EXPECT_THROW(router.setPath(http::Method::GET, "/trailing/{", OkHandler), std::invalid_argument);
}

TEST_F(RouterTest, EscapedAsteriskNonEscapedFollowedByNonAsterisk) {
  // Single '*' followed by another character in the same segment is treated as a literal
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/case/*x/end", OkHandler));
  auto r1 = router.match(http::Method::GET, "/case/*x/end");
  ASSERT_NE(r1.requestHandler(), nullptr);

  // Single '*' alone in a non-terminal segment is now treated as a literal
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/case/*/end", OkHandler));
  auto r2 = router.match(http::Method::GET, "/case/*/end");
  ASSERT_NE(r2.requestHandler(), nullptr);

  // Terminal single '*' (alone in its segment) is a wildcard
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/case/*", OkHandler));
  auto res = router.match(http::Method::GET, "/case/anything/here");
  ASSERT_NE(res.requestHandler(), nullptr);
}

TEST_F(RouterTest, DirectFindWildcardEdgeCases) {
  // Trailing open brace should be rejected by public API
  EXPECT_THROW(router.setPath(http::Method::GET, "/trailing/{", OkHandler), std::invalid_argument);

  // Single '*' alone in a non-terminal segment is now treated as literal (not an error)
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/case/*/end", OkHandler));
  auto r0 = router.match(http::Method::GET, "/case/*/end");
  EXPECT_NE(r0.requestHandler(), nullptr);

  // Asterisk inside a segment (mixed with other chars) is treated as a literal
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/case/*x/end", OkHandler));
  auto r1 = router.match(http::Method::GET, "/case/*x/end");
  EXPECT_NE(r1.requestHandler(), nullptr);

  // Escaped close-brace inside parameter: register and match
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/x/{a}}}/end", OkHandler));
  auto r2 = router.match(http::Method::GET, "/x/a}/end");
  EXPECT_NE(r2.requestHandler(), nullptr);

  // Nested open brace inside parameter should be rejected
  EXPECT_THROW(router.setPath(http::Method::GET, "/x/{a{b}c}/end", OkHandler), std::invalid_argument);
}

TEST_F(RouterTest, AsteriskInsideSegmentTreatedAsLiteral) {
  // A single '*' inside a segment (not at the end) must be treated as a literal character
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/lit/pa*rt/end/*", OkHandler));
  auto res = router.match(http::Method::GET, "/lit/pa*rt/end/toto/tata");
  ASSERT_NE(res.requestHandler(), nullptr);
}

TEST_F(RouterTest, OnlyLastAsteriskIsWildcard) {
  router.setPath(http::Method::GET, "/double/*/*", OkHandler);
  auto res = router.match(http::Method::GET, "/double/*/thing");
  ASSERT_NE(res.requestHandler(), nullptr);
}

TEST_F(RouterTest, WildcardConflictsWithExistingWildcard) {
  // Register a true wildcard
  router.setPath(http::Method::GET, "/a/*", OkHandler);

  // Attempting to add another wildcard at the same position is allowed
  // (it will overwrite with a warning logged)
  router.setPath(http::Method::GET, "/a/*", AcceptedHandler);

  // Verify that it was overwritten
  auto res = router.match(http::Method::GET, "/a/anything");
  ASSERT_NE(res.requestHandler(), nullptr);
  HttpResponse resp = (*res.requestHandler())(dummyReq());
  EXPECT_EQ(resp.status(), 202);
}

TEST_F(RouterTest, WildcardWithPathWithTrailingSlash) {
  for (auto policy : {
           RouterConfig::TrailingSlashPolicy::Strict,
           RouterConfig::TrailingSlashPolicy::Normalize,
           RouterConfig::TrailingSlashPolicy::Redirect,
       }) {
    router = Router(RouterConfig{}.withTrailingSlashPolicy(policy));
    router.setPath(http::Method::GET, "/files/*/something", CreatedHandler);
    router.setPath(http::Method::GET, "/files/*", OkHandler);
    router.setPath(http::Method::GET, "/files/", AcceptedHandler);
    auto res = router.match(http::Method::GET, "/files/path/to/resource.txt");
    ASSERT_NE(res.requestHandler(), nullptr);
    EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), 200);

    auto res2 = router.match(http::Method::GET, "/files/");
    ASSERT_NE(res2.requestHandler(), nullptr);
    EXPECT_EQ((*res2.requestHandler())(dummyReq()).status(), 202);

    auto res3 = router.match(http::Method::GET, "/files/*/something");
    ASSERT_NE(res3.requestHandler(), nullptr);
    EXPECT_EQ((*res3.requestHandler())(dummyReq()).status(), 201);
  }
}

TEST_F(RouterTest, DoubleAsteriskAtTheEndIsNotAWildcard) {
  router.setPath(http::Method::GET, "/end/**", OkHandler);
  auto res1 = router.match(http::Method::GET, "/end/*anything/here");
  EXPECT_EQ(res1.requestHandler(), nullptr);

  auto res2 = router.match(http::Method::GET, "/end/*");
  EXPECT_EQ(res2.requestHandler(), nullptr);

  auto res3 = router.match(http::Method::GET, "/end");
  EXPECT_EQ(res3.requestHandler(), nullptr);

  auto res4 = router.match(http::Method::GET, "/end/**");
  EXPECT_NE(res4.requestHandler(), nullptr);
}

TEST_F(RouterTest, ExactMatchStopsAtIntermediateStaticNodeNoWildcardTail) {
  // Non-literal route creates intermediate static node '/' after param capture.
  // Stopping exactly there must not match a handler.
  router.setPath(http::Method::GET, "/users/{id}/view", OkHandler);

  auto res = router.match(http::Method::GET, "/users/42/");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_EQ(res.streamingHandler(), nullptr);
}

TEST_F(RouterTest, ExactMatchAtParamParentDoesNotFallbackToParamChild) {
  // Parent has wildcard children, but only Param (no CatchAll).
  // Exact match at parent must not select param child as fallback.
  router.setPath(http::Method::GET, "/users/{id}", OkHandler);

  auto res = router.match(http::Method::GET, "/users/");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_EQ(res.streamingHandler(), nullptr);
}

TEST_F(RouterTest, ExactMatchWithParamOnlyWildcardTailDoesNotFallbackToParam) {
  RouterConfig cfgStrict;
  cfgStrict.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  Router rStrict(cfgStrict);
  rStrict.setPath(http::Method::GET, "/users/{id}/*", OkHandler);

  auto res = rStrict.match(http::Method::GET, "/users/");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_EQ(res.streamingHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
}

TEST_F(RouterTest, ExactMatchWithoutWildcardChildrenReturnsNoHandler) {
  router.setPath(http::Method::GET, "/teams/{id}/members", OkHandler);

  auto res = router.match(http::Method::GET, "/teams/42");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_EQ(res.streamingHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
}

TEST_F(RouterTest, ParamsWithLiteralsAndWildcardPriority) {
  router.setPath(http::Method::GET, "/mix/*", AcceptedHandler);
  router.setPath(http::Method::GET, "/mix/pre{id}post", OkHandler);

  auto paramMatch = router.match(http::Method::GET, "/mix/pre42post");
  ASSERT_NE(paramMatch.requestHandler(), nullptr);
  EXPECT_EQ((*paramMatch.requestHandler())(dummyReq()).status(), http::StatusCodeOK);
  ASSERT_EQ(paramMatch.pathParams().size(), 1U);
  EXPECT_EQ(paramMatch.pathParams()[0].key, "id");
  EXPECT_EQ(paramMatch.pathParams()[0].value, "42");

  auto catchAllMatch = router.match(http::Method::GET, "/mix/other/path");
  ASSERT_NE(catchAllMatch.requestHandler(), nullptr);
  EXPECT_EQ((*catchAllMatch.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, WildcardOnlyAtEndMatchesAnyTail) {
  router.setPath(http::Method::GET, "/assets/*", OkHandler);

  auto singleSegment = router.match(http::Method::GET, "/assets/app.js");
  ASSERT_NE(singleSegment.requestHandler(), nullptr);
  EXPECT_EQ((*singleSegment.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto nestedTail = router.match(http::Method::GET, "/assets/css/site/app.css");
  ASSERT_NE(nestedTail.requestHandler(), nullptr);
  EXPECT_EQ((*nestedTail.requestHandler())(dummyReq()).status(), http::StatusCodeOK);
}

TEST_F(RouterTest, AsteriskPartOfLastSegmentIsNotWildcard) {
  router.setPath(http::Method::GET, "/segment/part**", OkHandler);
  auto res1 = router.match(http::Method::GET, "/segment/part*anything");
  EXPECT_EQ(res1.requestHandler(), nullptr);

  auto res2 = router.match(http::Method::GET, "/segment/part**");
  EXPECT_NE(res2.requestHandler(), nullptr);
}

TEST_F(RouterTest, AsteriskWithPatternIsNotWildcard) {
  router.setPath(http::Method::PUT, "/api/**/{id}/data", OkHandler);
  auto res = router.match(http::Method::PUT, "/api/**/part*anything/data");
  EXPECT_NE(res.requestHandler(), nullptr);
}

TEST_F(RouterTest, AsterisksInParamNamesAreNotWildcards) {
  struct Case {
    std::string_view pattern;
    std::string_view path;
    std::string_view key;
    std::string_view value;
  };
  static constexpr Case kCases[]{
      {"/pattern/{pa**rt}/end", "/pattern/pa*rt/end", "pa**rt", "pa*rt"},
      {"/pattern/{*}/end", "/pattern/salut/end", "*", "salut"},
      {"/items/{id*}/detail", "/items/xyz/detail", "id*", "xyz"},
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(tc.pattern);
    Router localRouter;
    EXPECT_NO_THROW(localRouter.setPath(http::Method::GET, tc.pattern, OkHandler));

    auto res = localRouter.match(http::Method::GET, tc.path);
    ASSERT_NE(res.requestHandler(), nullptr);
    ASSERT_EQ(res.pathParams().size(), 1U);
    EXPECT_EQ(res.pathParams()[0].key, tc.key);
    EXPECT_EQ(res.pathParams()[0].value, tc.value);
  }
}

TEST_F(RouterTest, WildcardConflictAndTerminalRules) {
  // Single * in non-terminal segment is now accepted as literal
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/bad/*/here", OkHandler));

  // wildcard matching precedence and allowedMethods
  router.setPath(http::Method::GET, "/files/*", OkHandler);
  router.setPath(http::Method::POST, "/files/upload", CreatedHandler);

  auto gm = router.match(http::Method::GET, "/files/foo/bar");
  EXPECT_NE(gm.requestHandler(), nullptr);

  auto pm = router.match(http::Method::POST, "/files/upload");
  EXPECT_NE(pm.requestHandler(), nullptr);
}

TEST_F(RouterTest, StaticPrefixMismatchFallsBackToRememberedCatchAll) {
  router.setPath(http::Method::GET, "/files/abc", OkHandler);
  router.setPath(http::Method::GET, "/files/*", AcceptedHandler);

  auto staticMatch = router.match(http::Method::GET, "/files/abc");
  ASSERT_NE(staticMatch.requestHandler(), nullptr);
  EXPECT_EQ((*staticMatch.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto catchAllFallback = router.match(http::Method::GET, "/files/abz");
  ASSERT_NE(catchAllFallback.requestHandler(), nullptr);
  EXPECT_EQ((*catchAllFallback.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, DeepStaticMismatchFallsBackToRememberedCatchAll) {
  router.setPath(http::Method::GET, "/files/ab/cd", OkHandler);
  router.setPath(http::Method::GET, "/files/*", AcceptedHandler);

  auto staticMatch = router.match(http::Method::GET, "/files/ab/cd");
  ASSERT_NE(staticMatch.requestHandler(), nullptr);
  EXPECT_EQ((*staticMatch.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto catchAllFallback = router.match(http::Method::GET, "/files/ab/ce");
  ASSERT_NE(catchAllFallback.requestHandler(), nullptr);
  EXPECT_EQ((*catchAllFallback.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, StaticPrefixWithoutWildcardReturnsNoHandlerOnMismatch) {
  router.setPath(http::Method::GET, "/files/bar", OkHandler);
  router.setPath(http::Method::GET, "/files/zed", AcceptedHandler);

  auto res = router.match(http::Method::GET, "/files/qux");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
}

TEST_F(RouterTest, AllowedMethodsAndGlobalFallback) {
  router.setDefault([](const HttpRequestView&) { return HttpResponse(204); });
  router.setPath(http::Method::GET | http::Method::POST, "/combo2", OkHandler);

  auto allowed = router.allowedMethods("/combo2");
  EXPECT_TRUE(http::IsMethodIdxSet(allowed, MethodToIdx(http::Method::GET)));
  EXPECT_TRUE(http::IsMethodIdxSet(allowed, MethodToIdx(http::Method::POST)));

  // Path not registered -> all methods allowed because global handler present
  auto allAllowed = router.allowedMethods("/nope");
  EXPECT_NE(allAllowed, 0U);
}

TEST_F(RouterTest, AllowedMethodsNoMatch) {
  // Path not registered -> all methods allowed because async global handler present
  auto allAllowed = router.allowedMethods("/still-missing");
  // All-methods bitmap should be non-zero and contain at least GET and POST bits
  EXPECT_EQ(allAllowed, 0U);
  EXPECT_FALSE(http::IsMethodIdxSet(allAllowed, MethodToIdx(http::Method::GET)));
  EXPECT_FALSE(http::IsMethodIdxSet(allAllowed, MethodToIdx(http::Method::POST)));
}

TEST_F(RouterTest, InvalidTrailingSlashPolicyNeverMatches) {
  cfg.withTrailingSlashPolicy(std::bit_cast<RouterConfig::TrailingSlashPolicy>(std::int8_t{-1}));
  router = Router(cfg);
  router.setPath(http::Method::GET, "/test", OkHandler);

  auto res = router.match(http::Method::GET, "/test");
  EXPECT_EQ(res.requestHandler(), nullptr);
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST_F(RouterTest, AllowedMethodsGlobalAsyncFallback) {
  // Install an async global handler and ensure allowedMethods returns all methods
  router.setDefault(AsyncRequestHandler(
      []([[maybe_unused]] HttpRequestView& req) -> RequestTask<HttpResponse> { co_return HttpResponse(204); }));

  // Path not registered -> all methods allowed because async global handler present
  http::MethodBmp allAllowed = router.allowedMethods("/still-missing");
  // All-methods bitmap should be non-zero and contain at least GET and POST bits
  EXPECT_NE(allAllowed, 0U);
  EXPECT_TRUE(http::IsMethodIdxSet(allAllowed, MethodToIdx(http::Method::GET)));
  EXPECT_TRUE(http::IsMethodIdxSet(allAllowed, MethodToIdx(http::Method::POST)));

  router.setDefault(AsyncRequestHandler{});  // should reset the async handler

  allAllowed = router.allowedMethods("/still-missing");
  EXPECT_EQ(allAllowed, 0U);
}
#endif

// The methods of the router as a whole, listed by the Allow header of OPTIONS *: the union of the methods of its
// routes, literal or not, whatever the kind of their handler.
TEST_F(RouterTest, SupportedMethodsAreTheMethodsOfAllTheRoutes) {
  EXPECT_EQ(router.supportedMethods(), 0U);

  router.setPath(http::Method::GET | http::Method::POST, "/literal", OkHandler);
  router.setPath(http::Method::PATCH, "/items/{id}", [](const HttpRequestView&, HttpResponseWriter&) {});
  router.setPath(http::Method::TRACE, "/files/*", OkHandler);
  static constexpr http::MethodBmp kRoutesMethods =
      http::Method::GET | http::Method::POST | http::Method::PATCH | http::Method::TRACE;
  EXPECT_EQ(router.supportedMethods(), kRoutesMethods);

  // Replacing the handler of a method keeps it, an empty handler registers nothing.
  router.setPath(http::Method::GET, "/literal", AcceptedHandler);
  EXPECT_THROW(router.setPath(http::Method::DELETE, "/other", RequestHandler{}), std::invalid_argument);
  EXPECT_THROW(router.setPath(http::Method::PUT, "/other/{id}", StreamingHandler{}), std::invalid_argument);
  EXPECT_EQ(router.supportedMethods(), kRoutesMethods);

  // A conflict on one method (PATCH) registers none of them.
  EXPECT_THROW(router.setPath(http::Method::DELETE | http::Method::PATCH, "/items/{id}", OkHandler), std::logic_error);
  ASSERT_EQ(router.allowedMethods("/items/42"), static_cast<http::MethodBmp>(http::Method::PATCH));
  EXPECT_EQ(router.supportedMethods(), kRoutesMethods);

  router.setPath(http::Method::DELETE, "/items/{id}", OkHandler);
  ASSERT_EQ(router.allowedMethods("/items/42"), http::Method::DELETE | http::Method::PATCH);
  static constexpr http::MethodBmp kAllRoutesMethods = kRoutesMethods | http::Method::DELETE;
  EXPECT_EQ(router.supportedMethods(), kAllRoutesMethods);

  const Router copy(router);
  EXPECT_EQ(copy.supportedMethods(), kAllRoutesMethods);
  Router assigned;
  assigned.setPath(http::Method::PUT, "/put", OkHandler);
  assigned = router;
  EXPECT_EQ(assigned.supportedMethods(), kAllRoutesMethods);

  router.clear();
  EXPECT_EQ(router.supportedMethods(), 0U);
  router.setPath(http::Method::HEAD, "/head", OkHandler);
  EXPECT_EQ(router.supportedMethods(), static_cast<http::MethodBmp>(http::Method::HEAD));
  EXPECT_EQ(copy.supportedMethods(), kAllRoutesMethods);
}

// A normal and a streaming default handler replace each other.
TEST_F(RouterTest, OverwriteDefaultHandlerUsesLatestHandler) {
  router.setDefault([](const HttpRequestView&, HttpResponseWriter&) {});
  router.setDefault(AcceptedHandler);
  auto res = router.match(http::Method::GET, "/any");
  EXPECT_EQ(res.streamingHandler(), nullptr);
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  router.setDefault([](const HttpRequestView&, HttpResponseWriter&) {});
  res = router.match(http::Method::GET, "/any");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_NE(res.streamingHandler(), nullptr);
}

// A default handler answers every method on every path.
TEST_F(RouterTest, SupportedMethodsWithADefaultHandlerAreAllTheMethods) {
  router.setPath(http::Method::GET, "/literal", OkHandler);

  router.setDefault(OkHandler);
  EXPECT_EQ(router.supportedMethods(), http::kAllMethods);
  router.setDefault([](const HttpRequestView&, HttpResponseWriter&) {});
  EXPECT_EQ(router.supportedMethods(), http::kAllMethods);
  router.setDefault(StreamingHandler{});
  EXPECT_EQ(router.supportedMethods(), static_cast<http::MethodBmp>(http::Method::GET));

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  router.setDefault(
      AsyncRequestHandler([](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(204); }));
  EXPECT_EQ(router.supportedMethods(), http::kAllMethods);
  router.setDefault(AsyncRequestHandler{});
  EXPECT_EQ(router.supportedMethods(), static_cast<http::MethodBmp>(http::Method::GET));
#endif
}

#ifdef AERONET_ENABLE_WEBSOCKET
// A WebSocket endpoint is reached by a GET (its upgrade request), which supportedMethods() counts. Its path has no
// handler: allowedMethods() reports no method.
TEST_F(RouterTest, SupportedMethodsOfAWebSocketEndpointAreGet) {
  router.setWebSocket("/ws", WebSocketEndpoint{});
  EXPECT_EQ(router.supportedMethods(), static_cast<http::MethodBmp>(http::Method::GET));
  EXPECT_EQ(router.allowedMethods("/ws"), 0U);
}

// An endpoint with an invalid configuration is refused when it is registered, not by each of its upgrade requests.
TEST_F(RouterTest, SetWebSocketRejectsAnInvalidConfig) {
  WebSocketEndpoint endpoint;
  endpoint.config.maxMessageSize = 0;
  EXPECT_THROW(router.setWebSocket("/ws", std::move(endpoint)), std::invalid_argument);
  EXPECT_EQ(router.supportedMethods(), 0U);
  EXPECT_EQ(router.allowedMethods("/ws"), 0U);
}
#endif

TEST_F(RouterTest, TrailingSlashEdgeCases) {
  // Normalize should accept both
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Normalize);
  router = Router(cfg);
  router.setPath(http::Method::GET, "/norm/", OkHandler);
  auto resNorm = router.match(http::Method::GET, "/norm");
  EXPECT_NE(resNorm.requestHandler(), nullptr);

  // Strict must differentiate
  RouterConfig cs;
  cs.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  Router rs(cs);
  rs.setPath(http::Method::GET, "/str/", OkHandler);
  auto resStrict = rs.match(http::Method::GET, "/str");
  EXPECT_EQ(resStrict.requestHandler(), nullptr);
}

TEST_F(RouterTest, ConflictingWildcardAndExact) {
  router.setPath(http::Method::GET, "/a/b", OkHandler);
  router.setPath(http::Method::GET, "/a/*", OkHandler);

  // exact should win
  auto ex = router.match(http::Method::GET, "/a/b");
  EXPECT_NE(ex.requestHandler(), nullptr);
}

namespace {

// Fixture to test behavior across different trailing-slash policies.
class RouterTestTrailingPolicy : public ::testing::Test {
 protected:
  // Helper to build a router with the given policy and register a pair of routes:
  // - one registered without trailing slash ("/tp")
  // - one registered with trailing slash ("/tp/")
  // and return the router by value.
  static Router makeRouter(RouterConfig::TrailingSlashPolicy policy) {
    RouterConfig cfg;
    cfg.withTrailingSlashPolicy(policy);
    Router router(cfg);
    router.setPath(http::Method::GET, "/tp", OkHandler);
    router.setPath(http::Method::GET, "/tp/", AcceptedHandler);

    router.setPath(http::Method::GET, "/tp/{bar}", OkHandler);
    router.setPath(http::Method::GET, "/tp/{bar}/", AcceptedHandler);

    return router;
  }
};

}  // namespace

TEST_F(RouterTestTrailingPolicy, NormalizeAcceptsBothForms) {
  Router router = RouterTestTrailingPolicy::makeRouter(RouterConfig::TrailingSlashPolicy::Normalize);

  // both forms should match a handler (prefer the exact-registered variant)
  auto resNoSlash = router.match(http::Method::GET, "/tp");
  EXPECT_NE(resNoSlash.requestHandler(), nullptr);
  EXPECT_EQ(resNoSlash.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::None);

  auto resWithSlash = router.match(http::Method::GET, "/tp/");
  EXPECT_NE(resWithSlash.requestHandler(), nullptr);
  EXPECT_EQ(resWithSlash.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::None);
}

TEST_F(RouterTestTrailingPolicy, StrictDistinguishesForms) {
  Router router = RouterTestTrailingPolicy::makeRouter(RouterConfig::TrailingSlashPolicy::Strict);

  // strict should only match the exact variant
  auto resNoSlash = router.match(http::Method::GET, "/tp");
  EXPECT_NE(resNoSlash.requestHandler(), nullptr);

  auto resWithSlash = router.match(http::Method::GET, "/tp/");
  EXPECT_NE(resWithSlash.requestHandler(), nullptr);
  // ensure that matching the opposite form does not return the other's handler implicitly
  // The router should not redirect in Strict mode; instead both registered variants coexist
  EXPECT_EQ(resWithSlash.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::None);

  // test with patterns as well
  resNoSlash = router.match(http::Method::GET, "/tp/123");
  EXPECT_NE(resNoSlash.requestHandler(), nullptr);

  resWithSlash = router.match(http::Method::GET, "/tp/123/");
  EXPECT_NE(resWithSlash.requestHandler(), nullptr);

  EXPECT_EQ(resWithSlash.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::None);
}

TEST_F(RouterTestTrailingPolicy, RedirectRequestsRedirect1) {
  Router router = RouterTestTrailingPolicy::makeRouter(RouterConfig::TrailingSlashPolicy::Redirect);

  // When Redirect policy is active, requesting the non-registered variant should produce a redirect indicator
  // Since we registered both forms, invoking the opposite form should trigger the appropriate redirect behaviour
  auto resNoSlash = router.match(http::Method::GET, "/tp");
  EXPECT_NE(resNoSlash.requestHandler(), nullptr);

  auto resWithSlash = router.match(http::Method::GET, "/tp/");
  EXPECT_NE(resWithSlash.requestHandler(), nullptr);

  resNoSlash = router.match(http::Method::GET, "/tp/123");
  EXPECT_NE(resNoSlash.requestHandler(), nullptr);

  resWithSlash = router.match(http::Method::GET, "/tp/123/");
  EXPECT_NE(resWithSlash.requestHandler(), nullptr);
}

TEST_F(RouterTestTrailingPolicy, RedirectRequestsRedirect2) {
  // Now check cross-requests: if we temporarily create a router that only has the no-slash registered,
  // Redirect policy should request AddSlash when matching "/tp/" and RemoveSlash when matching "/tp" if vice-versa.
  Router router(RouterConfig().withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect));

  router.setPath(http::Method::GET, "/onlynoslash", OkHandler);

  auto rSlashed = router.match(http::Method::GET, "/onlynoslash/");
  EXPECT_EQ(rSlashed.requestHandler(), nullptr);
  EXPECT_EQ(rSlashed.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::RemoveSlash);

  router.setPath(http::Method::GET, "/onlynoslash/{bar}", OkHandler);

  rSlashed = router.match(http::Method::GET, "/onlynoslash/123/");
  EXPECT_EQ(rSlashed.requestHandler(), nullptr);
  EXPECT_EQ(rSlashed.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::RemoveSlash);
}

TEST_F(RouterTestTrailingPolicy, RedirectRequestsRedirect3) {
  Router router(RouterConfig().withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect));
  router.setPath(http::Method::GET, "/onlywithslash/", OkHandler);
  auto rNoSlash = router.match(http::Method::GET, "/onlywithslash");
  EXPECT_EQ(rNoSlash.requestHandler(), nullptr);
  EXPECT_EQ(rNoSlash.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::AddSlash);

  router.setPath(http::Method::GET, "/onlywithslash/{bar}/", OkHandler);
  rNoSlash = router.match(http::Method::GET, "/onlywithslash/123");
  EXPECT_EQ(rNoSlash.requestHandler(), nullptr);
  EXPECT_EQ(rNoSlash.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::AddSlash);
}

// The large stress scenario is covered by `LargeNumberOfPatternsAndSegments_WithTrailingPolicies` which
// runs the same registration/match logic across different trailing-slash policies. The older
// `LargeNumberOfPatternsAndSegments` test has been removed to avoid duplication.

// Run the large stress registration+match scenario for each trailing-slash policy to
// ensure the router behaves correctly under different normalization/redirect semantics.
TEST_F(RouterTest, LargeNumberOfPatternsAndSegments_WithTrailingPolicies) {
  static constexpr RouterConfig::TrailingSlashPolicy policies[]{
      RouterConfig::TrailingSlashPolicy::Normalize,
      RouterConfig::TrailingSlashPolicy::Strict,
      RouterConfig::TrailingSlashPolicy::Redirect,
  };

  for (auto policy : policies) {
    cfg.withTrailingSlashPolicy(policy);
    router = Router(cfg);

    const uint32_t routeCount = 1500;
    const std::size_t segments = 8;

    vector<int> called(routeCount, 0);

    // registration lambda so we reuse logic
    auto registerRoutes = [this, &called] {
      for (uint32_t idx = 0; idx < routeCount; ++idx) {
        http::MethodBmp registerMethod{};
        switch (idx % 4) {
          case 0:
            registerMethod = static_cast<http::MethodBmp>(http::Method::GET);
            break;
          case 1:
            registerMethod = static_cast<http::MethodBmp>(http::Method::POST);
            break;
          case 2:
            registerMethod = static_cast<http::MethodBmp>(http::Method::PUT);
            break;
          default:
            registerMethod = http::Method::GET | http::Method::POST;
            break;
        }

        std::string path = "/r/tp/id" + std::to_string(idx);
        for (std::size_t segIdx = 0; segIdx < segments; ++segIdx) {
          if (segIdx % 2 == 0) {
            path += "/seg" + std::to_string(segIdx);
          } else {
            path += "/{}";
          }
        }

        // Mix trailing slash registration depending on index to exercise both variants
        bool withTrailingSlash = (idx % 7 == 0);
        if (withTrailingSlash && path.back() != '/') {
          path += '/';
        }

        router.setPath(registerMethod, path, [idx, &called](const HttpRequestView&) {
          called[idx]++;
          return HttpResponse(200);
        });
      }
    };

    // matching lambda
    auto matchAndInvoke = [this, policy] {
      alignas(HttpRequestView) std::byte dummyStorage[sizeof(HttpRequestView)];
      const HttpRequestView& dummyReq = *reinterpret_cast<const HttpRequestView*>(&dummyStorage);

      for (uint32_t idx = 0; idx < routeCount; ++idx) {
        std::string matchPath = "/r/tp/id" + std::to_string(idx);
        for (std::size_t segIdx = 0; segIdx < segments; ++segIdx) {
          if (segIdx % 2 == 0) {
            matchPath += "/seg" + std::to_string(segIdx);
          } else {
            matchPath += "/val" + std::to_string(idx);
          }
        }

        http::Method matchMethod;
        switch (idx % 4) {
          case 0:
            matchMethod = http::Method::GET;
            break;
          case 1:
            matchMethod = http::Method::POST;
            break;
          case 2:
            matchMethod = http::Method::PUT;
            break;
          default:
            matchMethod = http::Method::GET;
            break;
        }

        // When policy is Strict or Normalize, router may accept or reject the slashed form.
        // We registered some routes with a trailing slash; match the same form we registered.
        if ((idx % 7) == 0 && matchPath.back() != '/') {
          matchPath += '/';
        }

        auto res = router.match(matchMethod, matchPath);
        ASSERT_NE(res.requestHandler(), nullptr)
            << "No handler for path: " << matchPath << " policy=" << static_cast<int>(policy);
        (*res.requestHandler())(dummyReq);
      }
    };

    // perform registration and matching
    registerRoutes();
    matchAndInvoke();

    // verify
    for (uint32_t idx = 0; idx < routeCount; ++idx) {
      EXPECT_EQ(called[idx], 1) << "Handler not invoked for index " << idx << " policy=" << static_cast<int>(policy);
    }
  }
}

#ifdef AERONET_ENABLE_WEBSOCKET
TEST_F(RouterTest, RegisterAndMatchWebSocketEndpoint) {
  WebSocketEndpoint wsEndpoint;

  wsEndpoint.config.maxMessageSize = 1024;

  // Register a WebSocket endpoint
  router.setWebSocket("/ws", std::move(wsEndpoint));
  router.setWebSocket("/path-with-trailing-slash/", WebSocketEndpoint{});

  // Match with GET should succeed and have the endpoint
  auto resGet = router.match(http::Method::GET, "/ws");
  EXPECT_NE(resGet.webSocketEndpoint(), nullptr);
  EXPECT_FALSE(resGet.methodNotAllowed());

  // Match with POST should not have the endpoint
  auto resPost = router.match(http::Method::POST, "/ws");
  EXPECT_NE(resPost.webSocketEndpoint(), nullptr);  // endpoint is still exposed
  EXPECT_TRUE(resPost.methodNotAllowed());          // but method is not allowed

  // Match with trailing slash should succeed
  auto resSlash = router.match(http::Method::GET, "/path-with-trailing-slash/");
  EXPECT_NE(resSlash.webSocketEndpoint(), nullptr);
  EXPECT_FALSE(resSlash.methodNotAllowed());
}
#endif

TEST_F(RouterTest, MatchesWildcardTerminalSegment) {
  // Register a wildcard terminal route /files/*
  router.setPath(http::Method::GET, "/files/*", [](const HttpRequestView&) { return HttpResponse{}; });
  router.setPath(http::Method::GET, "/files/*", [](const HttpRequestView&) { return HttpResponse{}; });

  // Matching /files/anything/else should match the wildcard route
  auto res = router.match(http::Method::GET, "/files/some/deep/path");
  EXPECT_TRUE(res.hasHandler());
}

TEST_F(RouterTest, IsWildcardStartAsterisk_StaticBeforeCatchAll) {
  // Register a route with the prefix of the wildcard
  router.setPath(http::Method::GET, "/star/x", OkHandler);

  router.setPath(http::Method::POST, "/star/*", OkHandler);

  EXPECT_FALSE(router.match(http::Method::GET, "/star/foo/bar").hasHandler());
  EXPECT_TRUE(router.match(http::Method::GET, "/star/x").hasHandler());
  EXPECT_TRUE(router.match(http::Method::POST, "/star/foo/bar").hasHandler());
}

TEST_F(RouterTest, CatchAllAfterMixedSegmentParamUsesSlashRemainder) {
  router.setPath(http::Method::GET, "/star{id}", OkHandler);
  router.setPath(http::Method::GET, "/star/*", AcceptedHandler);

  auto paramMatch = router.match(http::Method::GET, "/star42");
  ASSERT_NE(paramMatch.requestHandler(), nullptr);
  EXPECT_EQ((*paramMatch.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto catchAllMatch = router.match(http::Method::GET, "/star/alpha/beta");
  ASSERT_NE(catchAllMatch.requestHandler(), nullptr);
  EXPECT_EQ((*catchAllMatch.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, WildcardStrictTrailingSlashBehavior) {
  router = Router(RouterConfig{}.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict));

  // Register wildcard terminal route without trailing slash
  router.setPath(http::Method::GET, "/wild/*", OkHandler);
  // /wild/*/ is accepted as a literal * with trailing slash (not a wildcard with slash)
  router.setPath(http::Method::GET, "/wild/*/", AcceptedHandler);

  // Should match non-slashed request (wildcard terminal segment)
  auto noSlash = router.match(http::Method::GET, "/wild/one/two");
  ASSERT_NE(noSlash.requestHandler(), nullptr);
  EXPECT_EQ((*noSlash.requestHandler())(dummyReq()).status(), 200);

  // Should NOT match a request where the path has an extra trailing slash at the end
  auto withSlash = router.match(http::Method::GET, "/wild/one/two/");
  EXPECT_EQ(withSlash.requestHandler(), nullptr);

  auto exact = router.match(http::Method::GET, "/wild/*/");
  ASSERT_NE(exact.requestHandler(), nullptr);
  EXPECT_EQ((*exact.requestHandler())(dummyReq()).status(), 202);
}

TEST_F(RouterTest, WildcardNormalizeOrRedirectTrailingSlashBehavior) {
  for (auto policy : {RouterConfig::TrailingSlashPolicy::Normalize, RouterConfig::TrailingSlashPolicy::Redirect}) {
    router = Router(RouterConfig{}.withTrailingSlashPolicy(policy));

    // Register wildcard terminal route without trailing slash
    router.setPath(http::Method::GET, "/wild/*", OkHandler);
    // In normalize mode, the registered path should override the previous.
    router.setPath(http::Method::GET, "/wild/*/", AcceptedHandler);

    // Should match non-slashed request (wildcard terminal segment)
    auto noSlash = router.match(http::Method::GET, "/wild/one/two");
    ASSERT_NE(noSlash.requestHandler(), nullptr);
    EXPECT_EQ((*noSlash.requestHandler())(dummyReq()).status(), 202);

    auto withSlash = router.match(http::Method::GET, "/wild/one/two/");
    ASSERT_NE(withSlash.requestHandler(), nullptr);
    EXPECT_EQ((*withSlash.requestHandler())(dummyReq()).status(), 202);

    auto exact = router.match(http::Method::GET, "/wild/*/");
    ASSERT_NE(exact.requestHandler(), nullptr);
    EXPECT_EQ((*exact.requestHandler())(dummyReq()).status(), 202);
  }
}

TEST_F(RouterTest, PatternStringRootAndComplexPattern) {
  // Trigger patternString for the root path by overwriting the handler (invokes logging that calls patternString())
  router.setPath(http::Method::GET, "/", OkHandler);
  // Overwrite to force the logging path that calls patternString()
  router.setPath(http::Method::GET, "/", CreatedHandler);

  // Complex pattern with literal, unnamed param and wildcard terminal segment
  router.setPath(http::Method::GET, "/p/{}/q/*", OkHandler);
  // Overwrite again to force patternString() on a route with params and wildcard
  router.setPath(http::Method::GET, "/p/{}/q/*", CreatedHandler);

  // Basic asserts to ensure handlers are present
  EXPECT_NE(router.match(http::Method::GET, "/").requestHandler(), nullptr);
  EXPECT_NE(router.match(http::Method::GET, "/p/42/q/x/y").requestHandler(), nullptr);
}

TEST_F(RouterTest, TerminalWildcardMatchesEmptySuffix) {
  // Register wildcard route and ensure matching the parent path (no extra segments)
  router.setPath(http::Method::GET, "/files/*", OkHandler);

  // Matching exactly '/files' should match the wildcard child (terminal wildcard accepts empty suffix)
  auto res = router.match(http::Method::GET, "/files");
  EXPECT_NE(res.requestHandler(), nullptr);
}

TEST_F(RouterTest, ComputePathHandlerEntryReturnsNullOnRedirectSlowPath) {
  // Use Redirect policy and register only the no-slash variant for a pattern route.
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect);
  router = Router(cfg);

  // Register only the no-slash form for a pattern route
  router.setPath(http::Method::GET, "/items/{id}", OkHandler);

  // Matching the opposite form (with trailing slash) should produce a redirect indication
  auto res = router.match(http::Method::GET, "/items/42/");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_EQ(res.redirectSlashMode(), Router::RoutingResult::RedirectSlashMode::RemoveSlash);
}

TEST_F(RouterTest, AllowedMethodsFastPathChoosesWithSlash) {
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  router = Router(cfg);

  // literal-only fast-path: register /lit/ and /lit
  router.setPath(http::Method::GET, "/lit/", OkHandler);
  router.setPath(http::Method::POST, "/lit", CreatedHandler);

  // Query allowed methods for trailing-slash form -> should take into account the slash
  auto bmp = router.allowedMethods("/lit");
  EXPECT_FALSE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::GET)));
  EXPECT_TRUE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::POST)));

  bmp = router.allowedMethods("/lit/");
  EXPECT_TRUE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::GET)));
  EXPECT_FALSE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::POST)));
}

TEST_F(RouterTest, AllowedMethodsChoosesNoSlashForStrictSlowPath) {
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  router = Router(cfg);

  // Register only the no-slash form for a pattern route and the with-slash for POST
  router.setPath(http::Method::GET, "/items/{id}", OkHandler);
  router.setPath(http::Method::POST, "/items/{id}/", CreatedHandler);

  // Query allowed methods for the no-slash form -> should prefer handlersNoSlash (GET)
  auto bmp = router.allowedMethods("/items/42");
  EXPECT_TRUE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::GET)));
  EXPECT_FALSE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::POST)));

  bmp = router.allowedMethods("/items/42/");
  EXPECT_FALSE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::GET)));
  EXPECT_TRUE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::POST)));
}

TEST_F(RouterTest, AllowedMethodsFastPathReturnsZeroForRedirectSlashMismatch) {
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect);
  router = Router(cfg);

  router.setPath(http::Method::GET, "/onlynoslash", OkHandler);
  auto bmp = router.allowedMethods("/onlynoslash/");
  EXPECT_EQ(bmp, 0U);

  router.setPath(http::Method::POST, "/onlywithslash/", CreatedHandler);
  bmp = router.allowedMethods("/onlywithslash");
  EXPECT_EQ(bmp, 0U);
}

TEST_F(RouterTest, AllowedMethodsFastPathHonorsRedirectPolicy) {
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect);
  router = Router(cfg);

  router.setPath(http::Method::GET, "/lit", OkHandler);
  router.setPath(http::Method::POST, "/lit/", CreatedHandler);

  auto bmp = router.allowedMethods("/lit");
  EXPECT_TRUE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::GET)));
  EXPECT_TRUE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::POST)));

  bmp = router.allowedMethods("/lit/");
  EXPECT_TRUE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::GET)));
  EXPECT_TRUE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::POST)));
}

// Like the literal routes, and match(), which redirects to the registered variant.
TEST_F(RouterTest, AllowedMethodsOfAPatternReturnsZeroForRedirectSlashMismatch) {
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect);
  router = Router(cfg);
  router.setPath(http::Method::GET, "/items/{id}", OkHandler);
  router.setPath(http::Method::POST, "/users/{id}/", CreatedHandler);

  // The variants follow the routes of a node being split, and of a copied router.
  router.setPath(http::Method::GET, "/items/{id}/details", OkHandler);
  router.setPath(http::Method::GET, "/it/{id}", OkHandler);
  Router copy(router);
  for (Router* pRouter : {&router, &copy}) {
    EXPECT_EQ(pRouter->allowedMethods("/items/42"), static_cast<http::MethodBmp>(http::Method::GET));
    EXPECT_EQ(pRouter->allowedMethods("/items/42/"), 0U);
    EXPECT_EQ(pRouter->match(http::Method::GET, "/items/42/").redirectSlashMode(),
              Router::RoutingResult::RedirectSlashMode::RemoveSlash);
    EXPECT_EQ(pRouter->allowedMethods("/users/42/"), static_cast<http::MethodBmp>(http::Method::POST));
    EXPECT_EQ(pRouter->allowedMethods("/users/42"), 0U);
    EXPECT_EQ(pRouter->match(http::Method::POST, "/users/42").redirectSlashMode(),
              Router::RoutingResult::RedirectSlashMode::AddSlash);
  }

  router.setPath(http::Method::PUT, "/items/{id}/", OkHandler);
  EXPECT_EQ(router.allowedMethods("/items/42"), http::Method::GET | http::Method::PUT);
  EXPECT_EQ(router.allowedMethods("/items/42/"), http::Method::GET | http::Method::PUT);
}

TEST_F(RouterTest, AllowedMethodsDoesNotSynthesizeHeadFromGet) {
  router.setPath(http::Method::GET, "/head-from-get", OkHandler);

  const auto bmp = router.allowedMethods("/head-from-get");
  EXPECT_TRUE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::GET)));
  EXPECT_FALSE(http::IsMethodIdxSet(bmp, MethodToIdx(http::Method::HEAD)));
}

TEST_F(RouterTest, MissingClosingBraceInParamThrows) {
  EXPECT_THROW(router.setPath(http::Method::GET, "/foo/{bar", OkHandler), std::invalid_argument);
  EXPECT_THROW(router.setPath(http::Method::GET, "/foo/{bar{{}}", OkHandler), std::invalid_argument);
  EXPECT_THROW(router.setPath(http::Method::GET, "/foo/{bar{{}}}}", OkHandler), std::invalid_argument);
  EXPECT_THROW(router.setPath(http::Method::GET, "/foo/{x}}bar", OkHandler), std::invalid_argument);
}

TEST_F(RouterTest, ParamWithLiteralSuffix) {
  router.setPath(http::Method::GET, "/file-{name}.json", OkHandler);

  auto ok = router.match(http::Method::GET, "/file-test.json");
  ASSERT_TRUE(ok.hasHandler());
  EXPECT_EQ(ok.pathParams()[0].key, "name");
  EXPECT_EQ(ok.pathParams()[0].value, "test");

  auto bad = router.match(http::Method::GET, "/file-test.txt");
  EXPECT_FALSE(bad.hasHandler());
}

TEST_F(RouterTest, StrictRejectsTrailingSlash) {
  cfg.trailingSlashPolicy = RouterConfig::TrailingSlashPolicy::Strict;
  router = Router(cfg);

  router.setPath(http::Method::GET, "/*", OkHandler);

  auto res = router.match(http::Method::GET, "/foo/");
  EXPECT_FALSE(res.hasHandler());
}

TEST_F(RouterTest, NormalizedWithTrailingSlashShouldOverride) {
  cfg.trailingSlashPolicy = RouterConfig::TrailingSlashPolicy::Normalize;
  router = Router(cfg);

  router.setPath(http::Method::GET, "/foo/{bar}", OkHandler);
  router.setPath(http::Method::GET, "/foo/{bar}/", AcceptedHandler);

  auto res1 = router.match(http::Method::GET, "/foo/123");
  EXPECT_TRUE(res1.hasHandler());

  auto res2 = router.match(http::Method::GET, "/foo/123/");
  EXPECT_TRUE(res2.hasHandler());

  EXPECT_EQ((*res1.requestHandler())(dummyReq()).status(), 202);
  EXPECT_EQ((*res2.requestHandler())(dummyReq()).status(), 202);
}

TEST_F(RouterTest, ParamRouteTrailingSlashNormalize) {
  cfg.trailingSlashPolicy = RouterConfig::TrailingSlashPolicy::Normalize;
  router = Router(cfg);

  router.setPath(http::Method::GET, "/foo/{id}", OkHandler);

  auto res = router.match(http::Method::GET, "/foo/123/");
  EXPECT_TRUE(res.hasHandler());
  EXPECT_EQ(res.pathParams().size(), 1U);
  EXPECT_EQ(res.pathParams()[0].key, "id");
  EXPECT_EQ(res.pathParams()[0].value, "123");
}

TEST_F(RouterTest, ParamAtSegmentStart) { router.setPath(http::Method::GET, "/{id}", OkHandler); }

TEST_F(RouterTest, EmptyRouterPrintsEmptyMessage) {
  std::stringstream ss;
  router.printTree(ss);
  EXPECT_EQ(ss.str(), "<empty router>\n");
}

TEST_F(RouterTest, ParamRoutePrintsExpectedTree) {
  router.setPath(http::Method::GET, "/users/{id}",
                 [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  std::stringstream ss;
  router.printTree(ss);

  static constexpr std::string_view kExpected = R"(Radix tree
==========
└─ [STATIC] "/users/"  (hasWildChild)
│   edge <wildcard>
│   │   └─ [PARAM] "{id}"  [ROUTE no-slash]  [handlers]
)";

  EXPECT_EQ(ss.str(), kExpected);
}

TEST_F(RouterTest, ParamRouteWithTrailingSlashPrintsWithSlashFlag) {
  router = Router(RouterConfig{}.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict));
  router.setPath(http::Method::GET, "/users/{id}/",
                 [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  std::stringstream ss;
  router.printTree(ss);
  const std::string output = ss.str();

  EXPECT_NE(output.find("with-slash"), std::string::npos);
  EXPECT_EQ(output.find("no-slash"), std::string::npos);
}

TEST_F(RouterTest, DebugOutput) {
  // Tests debug output functionality that was uncovered
  router.setPath(http::Method::GET, "/test", [](const HttpRequestView&) { return HttpResponse("test"); });
  router.setPath(http::Method::GET, "/api/{id}", [](const HttpRequestView&) { return HttpResponse("api"); });
  router.setPath(http::Method::GET, "/catch/*", [](const HttpRequestView&) { return HttpResponse("catch"); });

  // Call the printTree function (covers printNode and indent functions)
  std::ostringstream oss;
  router.printTree(oss);
  const std::string output = oss.str();

  // Verify output was generated (covers printNode and indent functions)
  EXPECT_FALSE(output.empty()) << "Router printTree output should not be empty";
}

TEST_F(RouterTest, EscapedBracesInParameterPattern) {
  // Test escaped braces {{ inside parameter segment - covers line 383-388
  // Pattern: {id}{{suffix means param 'id' followed by literal '{suffix'
  router.setPath(http::Method::GET, "/api/{id}{{literal", OkHandler);

  auto res = router.match(http::Method::GET, "/api/123{literal");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
}

TEST_F(RouterTest, CatchAllWithJustStarPath) {
  router.setPath(http::Method::POST, "/*", OkHandler);
  router.setPath(http::Method::POST, "/", AcceptedHandler);

  auto res1 = router.match(http::Method::POST, "/");
  ASSERT_NE(res1.requestHandler(), nullptr);

  auto res2 = router.match(http::Method::POST, "/test");
  ASSERT_NE(res2.requestHandler(), nullptr);
}

TEST_F(RouterTest, CatchAllReregistrationWithStarRemainderAfterSlashPrefix) {
  router.setPath(http::Method::GET, "/mix/{id:[0-9]+}", OkHandler);
  router.setPath(http::Method::GET, "/mix/*", AcceptedHandler);
  router.setPath(http::Method::POST, "/mix/*", CreatedHandler);

  auto constrained = router.match(http::Method::GET, "/mix/42");
  ASSERT_NE(constrained.requestHandler(), nullptr);
  EXPECT_EQ((*constrained.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto getCatchAll = router.match(http::Method::GET, "/mix/abc");
  ASSERT_NE(getCatchAll.requestHandler(), nullptr);
  EXPECT_EQ((*getCatchAll.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  auto postCatchAll = router.match(http::Method::POST, "/mix/abc");
  ASSERT_NE(postCatchAll.requestHandler(), nullptr);
  EXPECT_EQ((*postCatchAll.requestHandler())(dummyReq()).status(), http::StatusCodeCreated);
}

TEST_F(RouterTest, CatchAllRouteWithNullRoute) {
  // Test the branch where pNode->pRoute == nullptr when registering catch-all - covers line 557 branch True
  // First register a catch-all
  router.setPath(http::Method::GET, "/*", OkHandler);
  // Then register the exact same catch-all again with trailing slash variant to hit line 557
  router.setPath(http::Method::GET, "/", AcceptedHandler);

  auto res1 = router.match(http::Method::GET, "/");
  ASSERT_NE(res1.requestHandler(), nullptr);

  auto res2 = router.match(http::Method::GET, "/anything");
  ASSERT_NE(res2.requestHandler(), nullptr);
}

TEST_F(RouterTest, ConflictingParamNamesSamePatternThrows) {
  router.setPath(http::Method::GET, "/items/{id}", OkHandler);
  EXPECT_THROW(router.setPath(http::Method::GET, "/items/{name}", OkHandler), std::logic_error);
}

TEST_F(RouterTest, OverwriteParamRouteUsesLatestHandler) {
  router.setPath(http::Method::GET, "/users/{id}", OkHandler);
  router.setPath(http::Method::GET, "/users/{id}", AcceptedHandler);

  auto res = router.match(http::Method::GET, "/users/42");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, OverwriteCatchAllRouteUsesLatestHandler) {
  router.setPath(http::Method::GET, "/files/*", OkHandler);
  router.setPath(http::Method::GET, "/files/*", AcceptedHandler);

  auto res = router.match(http::Method::GET, "/files/archive.tar");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, OverwriteStaticLeafUnderParamUsesLatestHandler) {
  router.setPath(http::Method::GET, "/users/{id}/details", OkHandler);
  router.setPath(http::Method::GET, "/users/{id}/details", AcceptedHandler);

  auto res = router.match(http::Method::GET, "/users/7/details");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, RegisterShorterParamRouteAfterLongerCreatesRouteOnIntermediateNode) {
  // First register a longer param route which creates an intermediate param node without pRoute
  router.setPath(http::Method::GET, "/api/{id}/details", OkHandler);

  // Now register the shorter prefix as a separate route.
  // This hits the insertRoute path where commonPrefixLen == path.size() and pNode->pRoute == nullptr,
  // requiring allocation of a new CompiledRoute on the existing intermediate node.
  router.setPath(http::Method::POST, "/api/{id}", AcceptedHandler);

  // Verify both routes work independently
  auto resLong = router.match(http::Method::GET, "/api/42/details");
  ASSERT_NE(resLong.requestHandler(), nullptr);
  EXPECT_EQ((*resLong.requestHandler())(dummyReq()).status(), http::StatusCodeOK);
  ASSERT_EQ(resLong.pathParams().size(), 1U);
  EXPECT_EQ(resLong.pathParams()[0].key, "id");
  EXPECT_EQ(resLong.pathParams()[0].value, "42");

  auto resShort = router.match(http::Method::POST, "/api/99");
  ASSERT_NE(resShort.requestHandler(), nullptr);
  EXPECT_EQ((*resShort.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
  ASSERT_EQ(resShort.pathParams().size(), 1U);
  EXPECT_EQ(resShort.pathParams()[0].key, "id");
  EXPECT_EQ(resShort.pathParams()[0].value, "99");

  // The shorter route should not match the longer path's method
  auto resWrongMethod = router.match(http::Method::POST, "/api/42/details");
  EXPECT_TRUE(resWrongMethod.methodNotAllowed());
}

TEST_F(RouterTest, RegisterShorterStaticAfterLongerWithSamePrefix) {
  // Register a longer route first, creating an intermediate node for the shared prefix
  router.setPath(http::Method::GET, "/api/v2/users", OkHandler);

  // Register a route that exactly matches the intermediate split node's path
  router.setPath(http::Method::GET, "/api/v2", AcceptedHandler);

  auto resLong = router.match(http::Method::GET, "/api/v2/users");
  ASSERT_NE(resLong.requestHandler(), nullptr);
  EXPECT_EQ((*resLong.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto resShort = router.match(http::Method::GET, "/api/v2");
  ASSERT_NE(resShort.requestHandler(), nullptr);
  EXPECT_EQ((*resShort.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, InsertStaticChildBeforeExistingWildcardChild) {
  // Register a param route first, making the parent node hasWildChild=true
  router.setPath(http::Method::GET, "/api/{id}", OkHandler);

  // Now register a static route at the same level — the static child must be
  // inserted before the wildcard child (which always stays at the end)
  router.setPath(http::Method::GET, "/api/users", AcceptedHandler);

  auto resParam = router.match(http::Method::GET, "/api/42");
  ASSERT_NE(resParam.requestHandler(), nullptr);
  EXPECT_EQ((*resParam.requestHandler())(dummyReq()).status(), http::StatusCodeOK);
  ASSERT_EQ(resParam.pathParams().size(), 1U);
  EXPECT_EQ(resParam.pathParams()[0].value, "42");

  auto resStatic = router.match(http::Method::GET, "/api/users");
  ASSERT_NE(resStatic.requestHandler(), nullptr);
  EXPECT_EQ((*resStatic.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
  EXPECT_TRUE(resStatic.pathParams().empty());
}

TEST_F(RouterTest, CatchAllStrictTrailingSlashReturnsNull) {
  // In Strict policy, a catch-all registered without trailing slash must
  // reject requests whose remaining path ends with '/'
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  router = Router(cfg);
  router.setPath(http::Method::GET, "/files/*", OkHandler);

  auto res = router.match(http::Method::GET, "/files/test/");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
}

TEST_F(RouterTest, CatchAllStrictNoTrailingSlashMatches) {
  // In Strict policy, a catch-all registered without trailing slash must
  // match requests without trailing slash
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  router = Router(cfg);
  router.setPath(http::Method::GET, "/files/*", OkHandler);

  auto res = router.match(http::Method::GET, "/files/test");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), http::StatusCodeOK);
}

TEST_F(RouterTest, CatchAllStrictMatchesEmptySuffix) {
  // In Strict policy, matching exactly the parent path of a terminal catch-all
  // should still return the catch-all route when the request has no trailing slash.
  cfg.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  router = Router(cfg);
  router.setPath(http::Method::GET, "/files/*", OkHandler);

  auto res = router.match(http::Method::GET, "/files");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), http::StatusCodeOK);
}

TEST_F(RouterTest, ParamRouteExtraSegmentsNoChildrenReturnsNull) {
  // A param route without children must reject paths with extra segments
  router.setPath(http::Method::GET, "/items/{id}", OkHandler);

  auto res = router.match(http::Method::GET, "/items/42/extra");
  EXPECT_EQ(res.requestHandler(), nullptr);
}

// --- clampConfigs validation tests ---

TEST_F(RouterTest, ClampConfigsSentinelValuesAreClamped) {
  // Sentinel values (default) are clamped to the global limit.
  router.setPath(http::Method::GET, "/test", OkHandler);
  router.clampConfigs(4096, 8192);
  const auto res = router.match(http::Method::GET, "/test");
  EXPECT_EQ(res.pathConfig().maxHeaderBytes, 4096U);
  EXPECT_EQ(res.pathConfig().maxBodyBytes, 8192U);
}

TEST_F(RouterTest, ClampConfigsPerRouteLowerThanGlobalIsKept) {
  router.setPath(http::Method::GET, "/test", OkHandler).maxHeaderBytes(2048).maxBodyBytes(4096);
  router.clampConfigs(8192, 16384);
  const auto res = router.match(http::Method::GET, "/test");
  EXPECT_EQ(res.pathConfig().maxHeaderBytes, 2048U);
  EXPECT_EQ(res.pathConfig().maxBodyBytes, 4096U);
}

TEST_F(RouterTest, ClampConfigsPerRouteEqualToGlobalIsKept) {
  router.setPath(http::Method::GET, "/test", OkHandler).maxHeaderBytes(8192).maxBodyBytes(16384);
  router.clampConfigs(8192, 16384);
  const auto res = router.match(http::Method::GET, "/test");
  EXPECT_EQ(res.pathConfig().maxHeaderBytes, 8192U);
  EXPECT_EQ(res.pathConfig().maxBodyBytes, 16384U);
}

TEST_F(RouterTest, ClampConfigsPerRouteExceedingGlobalIsCapped) {
  router.setPath(http::Method::GET, "/exact", OkHandler).maxHeaderBytes(16384).maxBodyBytes(100);
  router.setPath(http::Method::GET, "/items/{id}", OkHandler).maxHeaderBytes(16384).maxBodyBytes(100);
  // Capped again by the same global limits: no new warning.
  for (int clampIdx = 0; clampIdx < 2; ++clampIdx) {
    router.clampConfigs(8192, 50);
    for (std::string_view path : {"/exact", "/items/42"}) {
      const auto res = router.match(http::Method::GET, path);
      EXPECT_EQ(res.pathConfig().maxHeaderBytes, 8192U) << path;
      EXPECT_EQ(res.pathConfig().maxBodyBytes, 50U) << path;
    }
  }
}

// The requests without route follow the global limits, also the ones redirected to the other variant of their path.
TEST_F(RouterTest, ClampConfigsApplyToRequestsWithoutRoute) {
  Router redirecting(RouterConfig().withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Redirect));
  redirecting.setPath(http::Method::GET, "/literal", OkHandler);
  redirecting.setPath(http::Method::GET, "/items/{id}/", OkHandler);
  redirecting.clampConfigs(4096, 8192);
  for (const std::string_view path : {"/literal/", "/items/42", "/missing"}) {
    const auto res = redirecting.match(http::Method::GET, path);
    EXPECT_EQ(res.redirectSlashMode() == Router::RoutingResult::RedirectSlashMode::None, path == "/missing") << path;
    EXPECT_EQ(res.pathConfig().maxHeaderBytes, 4096U) << path;
    EXPECT_EQ(res.pathConfig().maxBodyBytes, 8192U) << path;
  }
}

// The limits are computed again from the configured ones at each clamp: a route without its own limits follows the
// global limits, and a capped route gets its own limits back once the global limits allow them.
TEST_F(RouterTest, ClampConfigsFollowGlobalLimitChanges) {
  router.setPath(http::Method::GET, "/default", OkHandler);
  router.setPath(http::Method::GET, "/own/{id}", OkHandler).maxHeaderBytes(2048).maxBodyBytes(4096);

  struct Expected {
    uint32_t defaultHeader;
    std::size_t defaultBody;
    uint32_t ownHeader;
    std::size_t ownBody;
  };
  const auto expectLimits = [this](const Expected& expected) {
    const auto defaultRes = router.match(http::Method::GET, "/default");
    EXPECT_EQ(defaultRes.pathConfig().maxHeaderBytes, expected.defaultHeader);
    EXPECT_EQ(defaultRes.pathConfig().maxBodyBytes, expected.defaultBody);
    const auto ownRes = router.match(http::Method::GET, "/own/1");
    EXPECT_EQ(ownRes.pathConfig().maxHeaderBytes, expected.ownHeader);
    EXPECT_EQ(ownRes.pathConfig().maxBodyBytes, expected.ownBody);
  };

  router.clampConfigs(8192, 16384);
  expectLimits({8192, 16384, 2048, 4096});
  router.clampConfigs(512, 256);
  expectLimits({512, 256, 512, 256});
  router.clampConfigs(8192, 16384);
  expectLimits({8192, 16384, 2048, 4096});
}

// --- Route Constraint Integration Tests ---

TEST_F(RouterTest, ConstrainedParam) {
  struct Case {
    std::string_view pattern;
    std::string_view matchingPath;
    std::string_view key;
    std::string_view value;
    std::string_view rejectedPath;
  };
  static constexpr Case kCases[]{
      {"/users/{id:[0-9]+}", "/users/123", "id", "123", "/users/abc"},
      {"/kv/{pair:[a-z]+:[0-9]+}", "/kv/abc:123", "pair", "abc:123", "/kv/abc-123"},
      {"/v/{:[0-9]+}", "/v/42", "0", "42", "/v/abc"},
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(tc.pattern);
    Router localRouter;
    localRouter.setPath(http::Method::GET, tc.pattern, OkHandler);

    auto res = localRouter.match(http::Method::GET, tc.matchingPath);
    ASSERT_NE(res.requestHandler(), nullptr);
    ASSERT_EQ(res.pathParams().size(), 1U);
    EXPECT_EQ(res.pathParams()[0].key, tc.key);
    EXPECT_EQ(res.pathParams()[0].value, tc.value);

    EXPECT_EQ(localRouter.match(http::Method::GET, tc.rejectedPath).requestHandler(), nullptr);
  }
}

TEST_F(RouterTest, ConstraintMultipleParamChildrenDifferentConstraints) {
  router.setPath(http::Method::GET, "/items/{id:[0-9]+}", OkHandler);
  router.setPath(http::Method::GET, "/items/{slug:[a-z]+}", AcceptedHandler);

  auto res1 = router.match(http::Method::GET, "/items/42");
  ASSERT_NE(res1.requestHandler(), nullptr);
  EXPECT_EQ((*res1.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto res2 = router.match(http::Method::GET, "/items/hello");
  ASSERT_NE(res2.requestHandler(), nullptr);
  EXPECT_EQ((*res2.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  // Mixed alphanumeric doesn't match either
  auto res3 = router.match(http::Method::GET, "/items/abc123");
  EXPECT_EQ(res3.requestHandler(), nullptr);
}

TEST_F(RouterTest, ConstraintUnconstrainedFallback) {
  router.setPath(http::Method::GET, "/files/{id:[0-9]+}", OkHandler);
  router.setPath(http::Method::GET, "/files/{name}", AcceptedHandler);  // unconstrained

  auto res1 = router.match(http::Method::GET, "/files/99");
  ASSERT_NE(res1.requestHandler(), nullptr);
  EXPECT_EQ((*res1.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  // Non-numeric falls through to unconstrained
  auto res2 = router.match(http::Method::GET, "/files/readme.txt");
  ASSERT_NE(res2.requestHandler(), nullptr);
  EXPECT_EQ((*res2.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, ConstraintUnconstrainedFallbackWithUnconstrainedRegisteredFirst) {
  router.setPath(http::Method::GET, "/files/{name}", AcceptedHandler);  // unconstrained
  router.setPath(http::Method::GET, "/files/{id:[0-9]+}", OkHandler);

  auto res1 = router.match(http::Method::GET, "/files/99");
  ASSERT_NE(res1.requestHandler(), nullptr);
  EXPECT_EQ((*res1.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto res2 = router.match(http::Method::GET, "/files/readme.txt");
  ASSERT_NE(res2.requestHandler(), nullptr);
  EXPECT_EQ((*res2.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, ConstraintOverlappingConstrainedRoutesUseRegistrationOrder) {
  router.setPath(http::Method::GET, "/num/{value:[0-9]+}", OkHandler);
  router.setPath(http::Method::GET, "/num/{two:[0-9]{2}}", AcceptedHandler);

  auto broadFirst = router.match(http::Method::GET, "/num/42");
  ASSERT_NE(broadFirst.requestHandler(), nullptr);
  EXPECT_EQ((*broadFirst.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  Router narrowFirstRouter;
  narrowFirstRouter.setPath(http::Method::GET, "/num/{two:[0-9]{2}}", AcceptedHandler);
  narrowFirstRouter.setPath(http::Method::GET, "/num/{value:[0-9]+}", OkHandler);

  auto narrowFirst = narrowFirstRouter.match(http::Method::GET, "/num/42");
  ASSERT_NE(narrowFirst.requestHandler(), nullptr);
  EXPECT_EQ((*narrowFirst.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  auto broadFallback = narrowFirstRouter.match(http::Method::GET, "/num/7");
  ASSERT_NE(broadFallback.requestHandler(), nullptr);
  EXPECT_EQ((*broadFallback.requestHandler())(dummyReq()).status(), http::StatusCodeOK);
}

TEST_F(RouterTest, ConstraintInsertionStopsAtCatchAllAfterConstrainedSibling) {
  router.setPath(http::Method::GET, "/mix/{two:[0-9]{2}}", AcceptedHandler);
  router.setPath(http::Method::GET, "/mix/*", CreatedHandler);
  router.setPath(http::Method::GET, "/mix/{word:[a-z]+}", OkHandler);

  auto numeric = router.match(http::Method::GET, "/mix/42");
  ASSERT_NE(numeric.requestHandler(), nullptr);
  EXPECT_EQ((*numeric.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  auto alphabetic = router.match(http::Method::GET, "/mix/word");
  ASSERT_NE(alphabetic.requestHandler(), nullptr);
  EXPECT_EQ((*alphabetic.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto catchAll = router.match(http::Method::GET, "/mix/7");
  ASSERT_NE(catchAll.requestHandler(), nullptr);
  EXPECT_EQ((*catchAll.requestHandler())(dummyReq()).status(), http::StatusCodeCreated);
}

TEST_F(RouterTest, ConstraintUUIDPattern) {
  router.setPath(http::Method::GET, "/obj/{id:[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}}",
                 OkHandler);

  auto res = router.match(http::Method::GET, "/obj/550e8400-e29b-41d4-a716-446655440000");
  ASSERT_NE(res.requestHandler(), nullptr);

  auto res2 = router.match(http::Method::GET, "/obj/not-a-uuid");
  EXPECT_EQ(res2.requestHandler(), nullptr);
}

TEST_F(RouterTest, ConstraintFailureInMixedSegmentReturnsNoMatch) {
  router.setPath(http::Method::GET, "/mix/pre{id:[0-9]+}post", OkHandler);

  auto ok = router.match(http::Method::GET, "/mix/pre42post");
  ASSERT_NE(ok.requestHandler(), nullptr);

  // Captured value is "ab", which fails [0-9]+.
  auto bad = router.match(http::Method::GET, "/mix/preabpost");
  EXPECT_EQ(bad.requestHandler(), nullptr);
}

TEST_F(RouterTest, MixedSegmentSiblingWithSameConstraintThrows) {
  router.setPath(http::Method::GET, "/mix/{id}", OkHandler);

  EXPECT_THROW(router.setPath(http::Method::GET, "/mix/{id}x", AcceptedHandler), std::invalid_argument);
}

TEST_F(RouterTest, ConstraintConflictSameConstraintThrows) {
  router.setPath(http::Method::GET, "/x/{id:[0-9]+}", OkHandler);
  EXPECT_THROW(router.setPath(http::Method::GET, "/x/{num:[0-9]+}", AcceptedHandler), std::invalid_argument);
}

TEST_F(RouterTest, ConstraintInsertionWithExistingCatchAllChild) {
  router.setPath(http::Method::GET, "/mix/*", AcceptedHandler);
  router.setPath(http::Method::GET, "/mix/{id:[0-9]+}", OkHandler);

  auto constrained = router.match(http::Method::GET, "/mix/42");
  ASSERT_NE(constrained.requestHandler(), nullptr);
  EXPECT_EQ((*constrained.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto catchAll = router.match(http::Method::GET, "/mix/abc");
  ASSERT_NE(catchAll.requestHandler(), nullptr);
  EXPECT_EQ((*catchAll.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  auto nestedCatchAll = router.match(http::Method::GET, "/mix/abc/def");
  ASSERT_NE(nestedCatchAll.requestHandler(), nullptr);
  EXPECT_EQ((*nestedCatchAll.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, ConstraintUnterminatedPatternThrows) {
  EXPECT_THROW(router.setPath(http::Method::GET, "/bad/{id:[0-9]+", OkHandler), std::invalid_argument);
}

TEST_F(RouterTest, ConstraintParamThenCatchAllSameNode) {
  router.setPath(http::Method::GET, "/mix/{id:[0-9]+}", OkHandler);
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/mix/*", AcceptedHandler));

  auto constrainedMatch = router.match(http::Method::GET, "/mix/42");
  ASSERT_NE(constrainedMatch.requestHandler(), nullptr);
  EXPECT_EQ((*constrainedMatch.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto nonConstrained = router.match(http::Method::GET, "/mix/alpha");
  ASSERT_NE(nonConstrained.requestHandler(), nullptr);
  EXPECT_EQ((*nonConstrained.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  auto nestedCatchAll = router.match(http::Method::GET, "/mix/alpha/beta");
  ASSERT_NE(nestedCatchAll.requestHandler(), nullptr);
  EXPECT_EQ((*nestedCatchAll.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, ConstraintWithSubsequentPathSegments) {
  router.setPath(http::Method::GET, "/api/{version:[a-z]+}/users/{id:[0-9]+}", OkHandler);

  auto res = router.match(http::Method::GET, "/api/v/users/123");
  ASSERT_NE(res.requestHandler(), nullptr);
  ASSERT_EQ(res.pathParams().size(), 2U);
  EXPECT_EQ(res.pathParams()[0].value, "v");
  EXPECT_EQ(res.pathParams()[1].value, "123");

  // version must be alphabetic
  auto res2 = router.match(http::Method::GET, "/api/123/users/123");
  EXPECT_EQ(res2.requestHandler(), nullptr);
}

TEST_F(RouterTest, LooseMixedSegmentConstraintInMiddleOfPath) {
  router.setPath(http::Method::GET, "/api/v{version:[0-9]+}/users/{id:[0-9]+}", OkHandler);

  auto res1 = router.match(http::Method::GET, "/api/v2/users/123");
  ASSERT_NE(res1.requestHandler(), nullptr);
  ASSERT_EQ(res1.pathParams().size(), 2U);
  EXPECT_EQ(res1.pathParams()[0].value, "2");
  EXPECT_EQ(res1.pathParams()[1].value, "123");

  auto res2 = router.match(http::Method::GET, "/api/vabc/users/123");
  EXPECT_EQ(res2.requestHandler(), nullptr);
}

TEST_F(RouterTest, ExactMatchStrictTrailingSlash) {
  RouterConfig cfgStrict;
  cfgStrict.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  Router rStrict(cfgStrict);

  rStrict.setPath(http::Method::GET, "/a/b/*", OkHandler);

  // Exact match on intermediate node "/a/b/" with a CatchAll child.
  // pathHasTrailingSlash is true because request ends in `/`.
  auto res1 = rStrict.match(http::Method::GET, "/a/b/");
  EXPECT_EQ(res1.requestHandler(), nullptr);
}

TEST_F(RouterTest, CatchAllAfterParamExactMatchStrictTrailingSlash) {
  RouterConfig cfgStrict;
  cfgStrict.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict);
  Router rStrict(cfgStrict);
  rStrict.setPath(http::Method::GET, "/foo/{bar}/*", OkHandler);
  auto res1 = rStrict.match(http::Method::GET, "/foo/123/");
  EXPECT_EQ(res1.requestHandler(), nullptr);
}

TEST_F(RouterTest, StaticAndParamSiblingWithoutCatchAllNoFallbackOnStaticDescend) {
  // Tree: /api/ node has a static child "users" and a param child "{id}", but NO catch-all.
  // No fallback is stored when matching /api/users.
  router.setPath(http::Method::GET, "/api/users", OkHandler);
  router.setPath(http::Method::GET, "/api/{id}", AcceptedHandler);

  // Static child wins over param for the exact literal segment
  auto staticMatch = router.match(http::Method::GET, "/api/users");
  ASSERT_NE(staticMatch.requestHandler(), nullptr);
  EXPECT_EQ((*staticMatch.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  // Param child matches non-literal segment
  auto paramMatch = router.match(http::Method::GET, "/api/42");
  ASSERT_NE(paramMatch.requestHandler(), nullptr);
  EXPECT_EQ((*paramMatch.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  // Without a catch-all, a deeper mismatch returns no handler (no fallback was stored)
  auto noMatch = router.match(http::Method::GET, "/api/users/extra");
  EXPECT_EQ(noMatch.requestHandler(), nullptr);
  EXPECT_FALSE(noMatch.methodNotAllowed());
}

TEST_F(RouterTest, DynamicPrefixStaticAndParamSiblingWithoutCatchAllHitsFallbackGuard) {
  // The literal-only fast path bypasses matchImpl, so use a dynamic prefix to force
  // traversal through the node where "/users" and "{id}" are siblings.
  router.setPath(http::Method::GET, "/api/{tenant}/users", OkHandler);
  router.setPath(http::Method::GET, "/api/{tenant}/{id}", AcceptedHandler);

  auto staticMatch = router.match(http::Method::GET, "/api/acme/users");
  ASSERT_NE(staticMatch.requestHandler(), nullptr);
  EXPECT_EQ((*staticMatch.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto paramMatch = router.match(http::Method::GET, "/api/acme/42");
  ASSERT_NE(paramMatch.requestHandler(), nullptr);
  EXPECT_EQ((*paramMatch.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  auto noMatch = router.match(http::Method::GET, "/api/acme/users/extra");
  EXPECT_EQ(noMatch.requestHandler(), nullptr);
  EXPECT_FALSE(noMatch.methodNotAllowed());
}

TEST_F(RouterTest, StrictRememberedCatchAllFallbackRejectsTrailingSlashRequest) {
  router = Router(RouterConfig{}.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict));

  router.setPath(http::Method::GET, "/api/{tenant}/users", OkHandler);
  router.setPath(http::Method::GET, "/api/{tenant}/*", AcceptedHandler);

  auto exact = router.match(http::Method::GET, "/api/acme/users");
  ASSERT_NE(exact.requestHandler(), nullptr);
  EXPECT_EQ((*exact.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto withoutSlash = router.match(http::Method::GET, "/api/acme/other/path");
  ASSERT_NE(withoutSlash.requestHandler(), nullptr);
  EXPECT_EQ((*withoutSlash.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  // The static "users" child is a dead end: the catch-all is next, valid in Strict mode without trailing slash.
  auto rememberedFallback = router.match(http::Method::GET, "/api/acme/users/extra");
  ASSERT_NE(rememberedFallback.requestHandler(), nullptr);
  EXPECT_EQ((*rememberedFallback.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  // Strict mode must reject the catch-all because the request ends with a slash.
  auto withSlash = router.match(http::Method::GET, "/api/acme/users/");
  EXPECT_EQ(withSlash.requestHandler(), nullptr);
  EXPECT_FALSE(withSlash.methodNotAllowed());
}

TEST_F(RouterTest, StrictExactMatchAtIntermediateStaticNodeWithoutWildcardChildren) {
  router = Router(RouterConfig{}.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict));

  // These siblings split the post-param static edge into an intermediate "/v" node.
  // Matching exactly that prefix lands on a node with no terminal route and no wildcard
  // children.
  router.setPath(http::Method::GET, "/users/{id}/view", OkHandler);
  router.setPath(http::Method::GET, "/users/{id}/vote", AcceptedHandler);

  auto res = router.match(http::Method::GET, "/users/42/v");
  EXPECT_EQ(res.requestHandler(), nullptr);
  EXPECT_EQ(res.streamingHandler(), nullptr);
  EXPECT_FALSE(res.methodNotAllowed());
}

TEST_F(RouterTest, StrictExactMatchCatchAllFallbackRejectsTrailingSlashAfterSplit) {
  router = Router(RouterConfig{}.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict));

  // The catch-all is a sibling of the static child "/view" of the param node.
  router.setPath(http::Method::GET, "/foo/{bar}/view", OkHandler);
  router.setPath(http::Method::GET, "/foo/{bar}/*", AcceptedHandler);

  auto exactStatic = router.match(http::Method::GET, "/foo/123/view");
  ASSERT_NE(exactStatic.requestHandler(), nullptr);
  EXPECT_EQ((*exactStatic.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  // In Strict mode, the catch-all must reject the request because of its trailing slash.
  auto exactWithSlash = router.match(http::Method::GET, "/foo/123/");
  EXPECT_EQ(exactWithSlash.requestHandler(), nullptr);
  EXPECT_FALSE(exactWithSlash.methodNotAllowed());
}

TEST_F(RouterTest, LateFallbackToRememberedCatchAllAfterParamChildMismatch) {
  // The mismatch after the param must go back to the catch-all.
  router.setPath(http::Method::GET, "/api/users/{id}/view", OkHandler);
  router.setPath(http::Method::GET, "/api/*", AcceptedHandler);

  auto exact = router.match(http::Method::GET, "/api/users/42/view");
  ASSERT_NE(exact.requestHandler(), nullptr);
  EXPECT_EQ((*exact.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto fallback = router.match(http::Method::GET, "/api/users/42/extra");
  ASSERT_NE(fallback.requestHandler(), nullptr);
  EXPECT_EQ((*fallback.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, ConstraintConflictDetectionIgnoresColonsAfterClosingBrace) {
  // Trailing colons in the same segment, in a later segment, or in a second parameter
  // must not be mistaken for a constraint on the leading unconstrained parameter.
  for (std::string_view conflicting : {"/items/{other}:foo", "/items/{other}/tag:bar", "/items/{other}-{tag:[0-9]+}"}) {
    SCOPED_TRACE(conflicting);
    Router localRouter;
    localRouter.setPath(http::Method::GET, "/items/{id}", OkHandler);
    EXPECT_THROW(localRouter.setPath(http::Method::GET, conflicting, AcceptedHandler), std::invalid_argument);
  }

  // Conversely, a colon in a later segment must not cause a false conflict against a
  // constrained sibling whose constraint happens to equal the text after that colon.
  router.setPath(http::Method::GET, "/items/{id:[0-9]+}", OkHandler);
  EXPECT_NO_THROW(router.setPath(http::Method::GET, "/items/{other}/tag:[0-9]+", AcceptedHandler));

  auto numeric = router.match(http::Method::GET, "/items/42");
  ASSERT_NE(numeric.requestHandler(), nullptr);
  EXPECT_EQ((*numeric.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto trailingColon = router.match(http::Method::GET, "/items/abc/tag:[0-9]+");
  ASSERT_NE(trailingColon.requestHandler(), nullptr);
  EXPECT_EQ((*trailingColon.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
  ASSERT_EQ(trailingColon.pathParams().size(), 1U);
  EXPECT_EQ(trailingColon.pathParams()[0].key, "other");
  EXPECT_EQ(trailingColon.pathParams()[0].value, "abc");
}

TEST_F(RouterTest, EscapedCloseBraceBeforeColonAndConstraintInParamName) {
  router.setPath(http::Method::GET, "/x/{a}}:[0-9]{2}}/end", OkHandler);
  router.setPath(http::Method::POST, "/x/{a}}:[0-9]{2}}/end", AcceptedHandler);

  auto getRes = router.match(http::Method::GET, "/x/42/end");
  ASSERT_NE(getRes.requestHandler(), nullptr);
  EXPECT_EQ((*getRes.requestHandler())(dummyReq()).status(), http::StatusCodeOK);
  ASSERT_EQ(getRes.pathParams().size(), 1U);
  EXPECT_EQ(getRes.pathParams()[0].key, "a}}");
  EXPECT_EQ(getRes.pathParams()[0].value, "42");

  auto postRes = router.match(http::Method::POST, "/x/99/end");
  ASSERT_NE(postRes.requestHandler(), nullptr);
  EXPECT_EQ((*postRes.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  EXPECT_EQ(router.match(http::Method::GET, "/x/abc/end").requestHandler(), nullptr);

  // Unterminated constraint after escaped '}}' in parameter name must throw.
  EXPECT_THROW(router.setPath(http::Method::GET, "/bad/{a}}:[0-9]+", OkHandler), std::invalid_argument);

  // Escaped '}}' inside an unconstrained parameter name followed by a literal ':foo'.
  Router literalColonRouter;
  literalColonRouter.setPath(http::Method::GET, "/y/{a}}}:foo", OkHandler);
  auto colonRes = literalColonRouter.match(http::Method::GET, "/y/val:foo");
  ASSERT_NE(colonRes.requestHandler(), nullptr);
  ASSERT_EQ(colonRes.pathParams().size(), 1U);
  EXPECT_EQ(colonRes.pathParams()[0].key, "a}}");
  EXPECT_EQ(colonRes.pathParams()[0].value, "val");
  EXPECT_THROW(literalColonRouter.setPath(http::Method::GET, "/y/{other}", AcceptedHandler), std::invalid_argument);
}

TEST_F(RouterTest, ParamNodeReusedAcrossMethodsAndChildrenWithQuantifierAndEscapedBraces) {
  // Quantifier ending with '}}' must keep its closing braces intact on the radix node so
  // additional methods and child routes reuse the node while conflicting names still throw.
  router.setPath(http::Method::GET, "/num/{two:[0-9]{2}}", OkHandler);
  router.setPath(http::Method::POST, "/num/{two:[0-9]{2}}", AcceptedHandler);
  router.setPath(http::Method::GET, "/num/{two:[0-9]{2}}/details", CreatedHandler);
  EXPECT_THROW(router.setPath(http::Method::GET, "/num/{other:[0-9]{2}}", OkHandler), std::invalid_argument);

  auto getNum = router.match(http::Method::GET, "/num/42");
  ASSERT_NE(getNum.requestHandler(), nullptr);
  EXPECT_EQ((*getNum.requestHandler())(dummyReq()).status(), http::StatusCodeOK);

  auto postNum = router.match(http::Method::POST, "/num/42");
  ASSERT_NE(postNum.requestHandler(), nullptr);
  EXPECT_EQ((*postNum.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  auto details = router.match(http::Method::GET, "/num/42/details");
  ASSERT_NE(details.requestHandler(), nullptr);
  EXPECT_EQ((*details.requestHandler())(dummyReq()).status(), http::StatusCodeCreated);

  // Escaped braces inside mixed param segments also reuse the node for additional methods.
  router.setPath(http::Method::GET, "/mix/{id:[0-9]+}}}/end", OkHandler);
  router.setPath(http::Method::POST, "/mix/{id:[0-9]+}}}/end", AcceptedHandler);
  router.setPath(http::Method::GET, "/api/{id}{{literal", OkHandler);
  router.setPath(http::Method::POST, "/api/{id}{{literal", AcceptedHandler);

  auto postMix = router.match(http::Method::POST, "/mix/42}/end");
  ASSERT_NE(postMix.requestHandler(), nullptr);
  EXPECT_EQ((*postMix.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);

  auto postApi = router.match(http::Method::POST, "/api/123{literal");
  ASSERT_NE(postApi.requestHandler(), nullptr);
  EXPECT_EQ((*postApi.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
}

TEST_F(RouterTest, EscapedBracesInStaticTextShareRadixNodesWithParams) {
  // Escapes in the static text before a parameter: another method and a child route reuse the nodes.
  struct EscapedStaticCase {
    std::string_view pattern;
    std::string_view request;
  };
  for (const auto [pattern, request] : {
           EscapedStaticCase{"/api/{{v}}/{id}", "/api/{v}/7"},
           EscapedStaticCase{"/a{{b/{id}", "/a{b/7"},
           EscapedStaticCase{"/c}}d/{id}", "/c}d/7"},
           EscapedStaticCase{"/e}}}/{id}", "/e}}/7"},
       }) {
    SCOPED_TRACE(pattern);
    Router localRouter;
    localRouter.setPath(http::Method::GET, pattern, OkHandler);
    localRouter.setPath(http::Method::POST, pattern, AcceptedHandler);
    localRouter.setPath(http::Method::GET, std::string(pattern) + "/details", CreatedHandler);
    expectMatch(localRouter, http::Method::GET, request, http::StatusCodeOK, "7");
    expectMatch(localRouter, http::Method::POST, request, http::StatusCodeAccepted, "7");
    expectMatch(localRouter, http::Method::GET, std::string(request) + "/details", http::StatusCodeCreated, "7");
  }

  // An escaped '{{' after a parameter sibling starts a static child, not a parameter.
  Router catchAllRouter;
  catchAllRouter.setPath(http::Method::GET, "/x/{id}", OkHandler);
  catchAllRouter.setPath(http::Method::GET, "/x/{{a/*", AcceptedHandler);
  expectMatch(catchAllRouter, http::Method::GET, "/x/42", http::StatusCodeOK, "42");
  expectMatch(catchAllRouter, http::Method::GET, "/x/{a/any/thing", http::StatusCodeAccepted, "");

  // Splitting an existing static edge before an escaped '{{' keeps both routes reachable.
  Router splitRouter;
  splitRouter.setPath(http::Method::GET, "/x/foo/{id}", OkHandler);
  splitRouter.setPath(http::Method::GET, "/x/{{a}}/{id}", AcceptedHandler);
  expectMatch(splitRouter, http::Method::GET, "/x/foo/1", http::StatusCodeOK, "1");
  expectMatch(splitRouter, http::Method::GET, "/x/{a}/2", http::StatusCodeAccepted, "2");

  // A parameter never matches static text starting with a literal '{', in both registration orders.
  for (const bool paramFirst : {false, true}) {
    SCOPED_TRACE(paramFirst);
    Router localRouter;
    const auto registerStatic = [&localRouter] {
      localRouter.setPath(http::Method::GET, "/y/{{a/{id}", OkHandler);
      localRouter.setPath(http::Method::GET, "/z/{{id}}/{x}", OkHandler);
    };
    const auto registerParams = [&localRouter] {
      localRouter.setPath(http::Method::GET, "/y/{id}/b", AcceptedHandler);
      localRouter.setPath(http::Method::GET, "/z/{id}/{x}", AcceptedHandler);
    };
    if (paramFirst) {
      registerParams();
      registerStatic();
    } else {
      registerStatic();
      registerParams();
    }
    expectMatch(localRouter, http::Method::GET, "/y/{a/5", http::StatusCodeOK, "5");
    expectMatch(localRouter, http::Method::GET, "/y/7/b", http::StatusCodeAccepted, "7");
    expectMatch(localRouter, http::Method::GET, "/z/{id}/1", http::StatusCodeOK, "1");
    expectMatch(localRouter, http::Method::GET, "/z/7/1", http::StatusCodeAccepted, "1");
  }
}

TEST_F(RouterTest, CatchAllNeverAttachesToLiteralStarSegment) {
  // A literal '*' segment (or a segment starting with '*') before a parameter must not swallow
  // the final '*' of a catch-all route, in both registration orders.
  for (const bool catchAllFirst : {false, true}) {
    SCOPED_TRACE(catchAllFirst);
    Router localRouter;
    const auto registerCatchAlls = [&localRouter] {
      localRouter.setPath(http::Method::GET, "/a/*", AcceptedHandler);
      localRouter.setPath(http::Method::GET, "/b/*", AcceptedHandler);
    };
    const auto registerLiteralStars = [&localRouter] {
      localRouter.setPath(http::Method::GET, "/a/*/{id}", OkHandler);
      localRouter.setPath(http::Method::GET, "/b/*x/{id}", OkHandler);
    };
    if (catchAllFirst) {
      registerCatchAlls();
      registerLiteralStars();
    } else {
      registerLiteralStars();
      registerCatchAlls();
    }
    expectMatch(localRouter, http::Method::GET, "/a/*/7", http::StatusCodeOK, "7");
    expectMatch(localRouter, http::Method::GET, "/a/xyz", http::StatusCodeAccepted, "");
    expectMatch(localRouter, http::Method::GET, "/a/q/r", http::StatusCodeAccepted, "");
    expectMatch(localRouter, http::Method::GET, "/a/*", http::StatusCodeAccepted, "");
    expectMatch(localRouter, http::Method::GET, "/b/*x/1", http::StatusCodeOK, "1");
    expectMatch(localRouter, http::Method::GET, "/b/zz", http::StatusCodeAccepted, "");
    expectMatch(localRouter, http::Method::GET, "/b/*", http::StatusCodeAccepted, "");
  }
}

TEST_F(RouterTest, LiteralStarEndingSegmentNeverBecomesCatchAll) {
  // Sibling routes split the static edge right before the final literal '*' of "f*".
  router.setPath(http::Method::GET, "/u/{id}/f*x", OkHandler);
  router.setPath(http::Method::GET, "/u/{id}/fa", AcceptedHandler);
  router.setPath(http::Method::GET, "/u/{id}/f*", CreatedHandler);
  router.setPath(http::Method::POST, "/u/{id}/f*", AcceptedHandler);
  expectMatch(router, http::Method::GET, "/u/5/f*x", http::StatusCodeOK, "5");
  expectMatch(router, http::Method::GET, "/u/5/fa", http::StatusCodeAccepted, "5");
  expectMatch(router, http::Method::GET, "/u/5/f*", http::StatusCodeCreated, "5");
  expectMatch(router, http::Method::POST, "/u/5/f*", http::StatusCodeAccepted, "5");
  for (std::string_view notMatched : {"/u/5/fzz", "/u/5/f", "/u/5/f/any/thing"}) {
    SCOPED_TRACE(notMatched);
    EXPECT_EQ(router.match(http::Method::GET, notMatched).requestHandler(), nullptr);
  }

  // A literal "f*" next to a real "f/*" catch-all keeps its own handlers.
  router.setPath(http::Method::GET, "/v/{id}/f/*", OkHandler);
  router.setPath(http::Method::POST, "/v/{id}/f*", AcceptedHandler);
  expectMatch(router, http::Method::GET, "/v/5/f/zz", http::StatusCodeOK, "5");
  expectMatch(router, http::Method::POST, "/v/5/f*", http::StatusCodeAccepted, "5");
  EXPECT_EQ(router.match(http::Method::POST, "/v/5/f/zz").requestHandler(), nullptr);
}

TEST_F(RouterTest, WildcardStartsAtASegmentBoundary) {
  router.setPath(http::Method::GET, "/admin/*", OkHandler);
  for (const bool withSibling : {false, true}) {
    SCOPED_TRACE(withSibling);
    if (withSibling) {
      router.setPath(http::Method::GET, "/administrator/{id}", AcceptedHandler);
      expectMatch(router, http::Method::GET, "/administrator/7", http::StatusCodeAccepted, "7");
      // The mismatch after "/administrator/7" must not fall back to the wildcard of "/admin".
      EXPECT_EQ(router.match(http::Method::GET, "/administrator/7/x").requestHandler(), nullptr);
    }
    for (std::string_view matched : {"/admin", "/admin/", "/admin/x", "/admin/x/y"}) {
      expectMatch(router, http::Method::GET, matched, http::StatusCodeOK, "");
    }
    for (std::string_view notMatched : {"/administrator", "/admin.bak", "/admin-old/x", "/admi"}) {
      SCOPED_TRACE(notMatched);
      EXPECT_EQ(router.match(http::Method::GET, notMatched).requestHandler(), nullptr);
    }
  }
}

TEST_F(RouterTest, WildcardRoutesDoNotDependOnRegistrationOrder) {
  struct Registration {
    http::Method method;
    std::string_view pattern;
    http::StatusCode status;
  };
  struct Request {
    http::Method method;
    std::string_view path;
    http::StatusCode status;  // 404 and 405 without handler
  };
  struct OrderCase {
    vector<Registration> routes;
    vector<Request> requests;
  };
  static constexpr auto kGet = http::Method::GET;
  static constexpr auto kPost = http::Method::POST;
  const OrderCase cases[] = {
      {
          {{kGet, "/api/*", 200}, {kGet, "/api/users/{id}", 201}, {kPost, "/api/*", 202}},
          {
              {kGet, "/api", 200},
              {kPost, "/api", 202},
              {kGet, "/api/x", 200},
              {kPost, "/api/x/y", 202},
              {kGet, "/api/users/5", 201},
              {kPost, "/api/users/5", 405},
              {kGet, "/api/users/5/x", 200},
          },
      },
      {
          {{kGet, "/users/{id}", 200}, {kGet, "/users/{id}/*", 201}, {kGet, "/users/{id}/posts", 202}},
          {
              {kGet, "/users/5", 200},
              {kGet, "/users/5/x/y", 201},
              {kGet, "/users/5/posts", 202},
              {kGet, "/users/5/posts/7", 201},
              {kGet, "/users/5/postscript", 201},
              {kGet, "/users", 404},
          },
      },
      {
          {{kGet, "/*", 200}, {kGet, "/users/{id}", 201}, {kGet, "/users/{id}/*", 202}, {kPost, "/*", 203}},
          {
              {kGet, "/", 200},
              {kGet, "/x", 200},
              {kGet, "/users", 200},
              {kGet, "/users/5", 201},
              {kGet, "/users/5/x", 202},
              {kPost, "/", 203},
              {kPost, "/x/y", 203},
              {kPost, "/users/5", 405},
          },
      },
      {
          {{kGet, "/admin/{id}/view", 200}, {kGet, "/admin/*", 201}, {kGet, "/admin/{id:[0-9]+}/edit", 202}},
          {
              {kGet, "/admin", 201},
              {kGet, "/admin/x", 201},
              {kGet, "/admin/x/view", 200},
              {kGet, "/admin/x/other", 201},
              {kGet, "/admin/7/edit", 202},
              {kGet, "/admin/7/other", 201},
          },
      },
      {
          {{kGet, "/files/*", 200}, {kGet, "/users/{id}/*", 201}, {kGet, "/{any}/{id}", 202}},
          {
              {kGet, "/files", 200},
              {kGet, "/users/5", 201},
              {kGet, "/users/5/x", 201},
              {kGet, "/other/5", 202},
          },
      },
      // After a dead end, the next less specific route is tried
      {
          {{kGet, "/api/users/{id}", 200}, {kGet, "/api/uploads/{id}", 201}, {kGet, "/api/{resource}/{id}", 202}},
          {
              {kGet, "/api/users/5", 200},
              {kGet, "/api/urls/5", 202},
              {kGet, "/api/u/5", 202},
              {kGet, "/api/users/5/x", 404},
          },
      },
      {
          {
              {kGet, "/{a:[0-9]+}/x/{b}", 200},
              {kGet, "/{a}/y/{b}", 201},
              {kGet, "/7/{a}/{b}/z", 202},
              {kPost, "/*", 203},
          },
          {
              {kGet, "/7/x/1", 200},
              {kGet, "/7/y/1", 201},
              {kGet, "/a/y/1", 201},
              {kGet, "/7/y/1/z", 202},
              {kGet, "/a/x/1", 405},
              {kPost, "/a/x/1", 203},
          },
      },
      {
          {{kGet, "/o/{name}", 200}, {kGet, "/o/{id:[0-9]+}-x", 201}, {kGet, "/o/{id:[0-9]{2}}/y", 202}},
          {
              {kGet, "/o/42-x", 201},
              {kGet, "/o/a-x", 200},
              {kGet, "/o/42", 200},
              {kGet, "/o/42/y", 202},
          },
      },
      {
          {{kGet, "/star/*", 200}, {kGet, "/star{id}", 201}},
          {
              {kGet, "/star", 200},
              {kGet, "/star42", 201},
              {kGet, "/star/x", 200},
              {kGet, "/star42/x", 404},
          },
      },
      {{{kGet, "/star{id}", 201}}, {{kGet, "/star42", 201}, {kGet, "/star/x", 404}}},
  };

  for (const auto& [routes, requests] : cases) {
    vector<uint32_t> order(routes.size());
    std::ranges::iota(order, uint32_t{0});
    do {
      Router localRouter;
      std::string trace;
      for (const uint32_t pos : order) {
        const auto& [method, pattern, status] = routes[pos];
        localRouter.setPath(method, pattern, [status](const HttpRequestView&) { return HttpResponse(status); });
        trace.append(http::MethodToStr(method)).append(pattern).push_back(' ');
      }
      SCOPED_TRACE(trace);
      Router copy(localRouter);
      for (const auto& [method, path, status] : requests) {
        SCOPED_TRACE(path);
        for (Router* pRouter : {&localRouter, &copy}) {
          const auto res = pRouter->match(method, path);
          if (res.requestHandler() == nullptr) {
            EXPECT_EQ(status, res.methodNotAllowed() ? 405 : 404);
          } else {
            EXPECT_EQ(status, (*res.requestHandler())(dummyReq()).status());
          }
        }
      }
    } while (std::ranges::next_permutation(order).found);
  }
}

TEST_F(RouterTest, WildcardAfterParamInStrictModeRejectsTrailingSlash) {
  router = Router(RouterConfig{}.withTrailingSlashPolicy(RouterConfig::TrailingSlashPolicy::Strict));
  router.setPath(http::Method::GET, "/users/{id}", OkHandler);
  router.setPath(http::Method::GET, "/users/{id}/*", AcceptedHandler);

  expectMatch(router, http::Method::GET, "/users/5", http::StatusCodeOK, "5");
  expectMatch(router, http::Method::GET, "/users/5/x", http::StatusCodeAccepted, "5");
  for (std::string_view notMatched : {"/users/5/", "/users/5/x/"}) {
    SCOPED_TRACE(notMatched);
    EXPECT_EQ(router.match(http::Method::GET, notMatched).requestHandler(), nullptr);
  }
}

TEST_F(RouterTest, DeadEndDropsItsParameters) {
  router.setPath(http::Method::GET, "/{first:[0-9]+}/{second}/{third}/end", OkHandler);
  router.setPath(http::Method::GET, "/{all}/{rest}/{last}", AcceptedHandler);

  const auto res = router.match(http::Method::GET, "/1/2/3");
  ASSERT_NE(res.requestHandler(), nullptr);
  EXPECT_EQ((*res.requestHandler())(dummyReq()).status(), http::StatusCodeAccepted);
  ASSERT_EQ(res.pathParams().size(), 3U);
  EXPECT_EQ(res.pathParams()[0].key, "all");
  EXPECT_EQ(res.pathParams()[0].value, "1");
  EXPECT_EQ(res.pathParams()[1].value, "2");
  EXPECT_EQ(res.pathParams()[2].value, "3");
}

TEST_F(RouterTest, LiteralAfterParamCanAlsoBeInItsValue) {
  router.setPath(http::Method::GET, "/api/{resource}s/{id}", OkHandler);
  router.setPath(http::Method::GET, "/files/{base}.{ext}", AcceptedHandler);
  router.setPath(http::Method::GET, "/logs/{day}-{name}.gz", CreatedHandler);

  for (const auto& [path, first, second] : {
           std::array<std::string_view, 3>{"/api/users/5", "user", "5"},
           {"/api/classes/5", "classe", "5"},
           {"/files/a.tar.gz", "a", "tar.gz"},
           {"/logs/1-a.gz.gz", "1", "a.gz"},
       }) {
    SCOPED_TRACE(path);
    const auto res = router.match(http::Method::GET, path);
    ASSERT_NE(res.requestHandler(), nullptr);
    ASSERT_EQ(res.pathParams().size(), 2U);
    EXPECT_EQ(res.pathParams()[0].value, first);
    EXPECT_EQ(res.pathParams()[1].value, second);
  }
  EXPECT_EQ(router.match(http::Method::GET, "/logs/1.gz").requestHandler(), nullptr);
  // The last literal cannot overlap the one before it
  router.setPath(http::Method::GET, "/overlap/{a}-{b}-", OkHandler);
  EXPECT_EQ(router.match(http::Method::GET, "/overlap/x-").requestHandler(), nullptr);
  EXPECT_NE(router.match(http::Method::GET, "/overlap/x--").requestHandler(), nullptr);
}

TEST_F(RouterTest, CopyDoesNotReferToThePathsOfTheRoutes) {
  std::string path = "/users/{id:(ab|cd)+}";
  router.setPath(http::Method::GET, path, OkHandler);
  path.assign(path.size(), '(');  // an invalid regular expression

  Router copy(router);
  expectMatch(copy, http::Method::GET, "/users/abcd", http::StatusCodeOK, "abcd");
  EXPECT_EQ(copy.match(http::Method::GET, "/users/xy").requestHandler(), nullptr);
}

}  // namespace aeronet
