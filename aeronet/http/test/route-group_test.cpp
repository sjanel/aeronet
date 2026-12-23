#include "aeronet/route-group.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/router.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-endpoint.hpp"
#include "aeronet/websocket-handler.hpp"
#endif

namespace aeronet {

class HttpResponseWriter;

namespace {

RequestHandler MakeHandler() {
  return [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); };
}

StreamingHandler MakeStreamingHandler() {
  return [](const HttpRequestView&, HttpResponseWriter&) {};
}

// Handler or middleware whose copies throw while *pThrowOnCopy is set.
struct ThrowingCopy {
  explicit ThrowingCopy(const bool* pThrow) noexcept : pThrowOnCopy(pThrow) {}
  ThrowingCopy(const ThrowingCopy& other) : pThrowOnCopy(other.pThrowOnCopy) {
    if (*pThrowOnCopy) {
      throw std::runtime_error("copy failed");
    }
  }
  ThrowingCopy(ThrowingCopy&&) noexcept = default;
  ThrowingCopy& operator=(const ThrowingCopy&) = delete;
  ThrowingCopy& operator=(ThrowingCopy&&) = delete;
  ~ThrowingCopy() = default;

  HttpResponse operator()([[maybe_unused]] const HttpRequestView& req) const {
    return HttpResponse(http::StatusCodeOK);
  }
  MiddlewareResult operator()([[maybe_unused]] HttpRequestView& req) const { return MiddlewareResult::Continue(); }

  const bool* pThrowOnCopy;
};

class RouteGroupTest : public ::testing::Test {
 protected:
  // Checks that path has a handler for method, with the options of a group of one middleware and maxBodyBytes.
  void expectProtected(http::Method method, std::string_view path, std::size_t maxBodyBytes) {
    const auto result = router.match(method, path);
    EXPECT_NE(result.requestHandler(), nullptr);
    EXPECT_EQ(result.preMiddlewareRange().size(), 1U);
    EXPECT_EQ(result.pathConfig().maxBodyBytes, maxBodyBytes);
  }

  Router router;
};

}  // namespace

TEST_F(RouteGroupTest, PrefixConcatenation) {
  auto api = router.group("/api/v1");
  api.setPath(http::Method::GET, "/users", MakeHandler());

  auto result = router.match(http::Method::GET, "/api/v1/users");
  EXPECT_NE(result.requestHandler(), nullptr);
}

TEST_F(RouteGroupTest, GroupAppliesSharedCors) {
  auto api = router.group("/api");
  api.withCors(CorsPolicy(CorsPolicy::Active::On).allowAnyOrigin());
  api.setPath(http::Method::GET, "/items", MakeHandler());

  auto result = router.match(http::Method::GET, "/api/items");
  ASSERT_NE(result.corsPolicy(), nullptr);
  EXPECT_TRUE(result.corsPolicy()->active());
}

TEST_F(RouteGroupTest, GroupAppliesSharedMiddleware) {
  auto api = router.group("/mw");
  int preCalled = 0;
  int postCalled = 0;
  api.addRequestMiddleware([&preCalled](HttpRequestView&) {
    ++preCalled;
    return MiddlewareResult::Continue();
  });
  api.addResponseMiddleware([&postCalled](const HttpRequestView&, HttpResponse&) { ++postCalled; });
  api.setPath(http::Method::GET, "/a", MakeHandler());
  api.setPath(http::Method::GET, "/b", MakeHandler());

  auto ra = router.match(http::Method::GET, "/mw/a");
  auto rb = router.match(http::Method::GET, "/mw/b");
  EXPECT_EQ(ra.preMiddlewareRange().size(), 1U);
  EXPECT_EQ(rb.preMiddlewareRange().size(), 1U);
  EXPECT_EQ(ra.postMiddlewareRange().size(), 1U);
  EXPECT_EQ(rb.postMiddlewareRange().size(), 1U);
}

TEST_F(RouteGroupTest, GroupAppliesMaxBodyBytes) {
  auto api = router.group("/upload");
  api.withMaxBodyBytes(1024);
  api.setPath(http::Method::POST, "/file", MakeHandler());

  auto result = router.match(http::Method::POST, "/upload/file");
  EXPECT_EQ(result.pathConfig().maxBodyBytes, 1024U);
}

TEST_F(RouteGroupTest, GroupAppliesTimeout) {
  using namespace std::chrono_literals;
  auto api = router.group("/slow");
  api.withTimeout(5000ms);
  api.setPath(http::Method::GET, "/report", MakeHandler());

  auto result = router.match(http::Method::GET, "/slow/report");
  EXPECT_EQ(result.pathConfig().requestTimeout, 5000ms);
}

TEST_F(RouteGroupTest, GroupAppliesMaxHeaderBytes) {
  auto api = router.group("/strict");
  api.withMaxHeaderBytes(2048);
  api.setPath(http::Method::GET, "/data", MakeHandler());

  auto result = router.match(http::Method::GET, "/strict/data");
  EXPECT_EQ(result.pathConfig().maxHeaderBytes, 2048U);
}

#ifdef AERONET_ENABLE_HTTP2
TEST_F(RouteGroupTest, GroupAppliesHttp2Enable) {
  auto api = router.group("/h2");
  api.withHttp2Enable(PathEntryConfig::Http2Enable::Disable);
  api.setPath(http::Method::GET, "/legacy", MakeHandler());

  auto result = router.match(http::Method::GET, "/h2/legacy");
  EXPECT_EQ(result.pathConfig().http2Enable, PathEntryConfig::Http2Enable::Disable);
}
#endif

TEST_F(RouteGroupTest, PerRouteOverrideWinsOverGroup) {
  auto api = router.group("/override");
  api.withMaxBodyBytes(4096);
  api.setPath(http::Method::POST, "/large", MakeHandler()).maxBodyBytes(65536);

  auto result = router.match(http::Method::POST, "/override/large");
  // Per-route setter applied after group default → overrides the group value
  EXPECT_EQ(result.pathConfig().maxBodyBytes, 65536U);
}

TEST_F(RouteGroupTest, NestedGroupConcatenatesPrefix) {
  auto api = router.group("/api");
  auto v2 = api.group("/v2");
  v2.setPath(http::Method::GET, "/items", MakeHandler());

  auto result = router.match(http::Method::GET, "/api/v2/items");
  EXPECT_NE(result.requestHandler(), nullptr);
}

TEST_F(RouteGroupTest, NestedGroupInheritsConfig) {
  using namespace std::chrono_literals;
  auto api = router.group("/api");
  api.withTimeout(3000ms).withMaxBodyBytes(8192);
  auto v2 = api.group("/v2");
  v2.setPath(http::Method::POST, "/data", MakeHandler());

  auto result = router.match(http::Method::POST, "/api/v2/data");
  EXPECT_EQ(result.pathConfig().requestTimeout, 3000ms);
  EXPECT_EQ(result.pathConfig().maxBodyBytes, 8192U);
}

TEST_F(RouteGroupTest, NestedGroupInheritsMiddleware) {
  auto api = router.group("/api");
  api.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  auto v2 = api.group("/v2");
  v2.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  v2.setPath(http::Method::GET, "/info", MakeHandler());

  auto result = router.match(http::Method::GET, "/api/v2/info");
  // Inherited parent middleware + child middleware
  EXPECT_EQ(result.preMiddlewareRange().size(), 2U);
}

TEST_F(RouteGroupTest, NestedGroupCanOverrideParentConfig) {
  auto api = router.group("/api");
  api.withMaxBodyBytes(4096);
  auto uploads = api.group("/uploads");
  uploads.withMaxBodyBytes(1048576);  // Override for upload sub-group
  uploads.setPath(http::Method::POST, "/photo", MakeHandler());

  auto result = router.match(http::Method::POST, "/api/uploads/photo");
  EXPECT_EQ(result.pathConfig().maxBodyBytes, 1048576U);
}

TEST_F(RouteGroupTest, StreamingHandlerViaBmpGroup) {
  auto api = router.group("/stream");
  api.setPath(http::Method::GET | http::Method::POST, "/data", MakeStreamingHandler());

  auto rGet = router.match(http::Method::GET, "/stream/data");
  EXPECT_NE(rGet.streamingHandler(), nullptr);
  auto rPost = router.match(http::Method::POST, "/stream/data");
  EXPECT_NE(rPost.streamingHandler(), nullptr);
}

TEST_F(RouteGroupTest, MultipleRoutesInSameGroup) {
  auto api = router.group("/multi");
  api.withMaxBodyBytes(2048);
  api.setPath(http::Method::GET, "/a", MakeHandler());
  api.setPath(http::Method::GET, "/b", MakeHandler());
  api.setPath(http::Method::POST, "/c", MakeHandler());

  for (auto path : {"/multi/a", "/multi/b", "/multi/c"}) {
    auto result = router.match(http::Method::GET, path);
    if (result.requestHandler() != nullptr) {
      EXPECT_EQ(result.pathConfig().maxBodyBytes, 2048U) << "Path " << path << " missing maxBodyBytes";
    }
  }
}

TEST_F(RouteGroupTest, ChainableGroupConfiguration) {
  using namespace std::chrono_literals;
  auto api =
      router.group("/chain").withTimeout(2000ms).withMaxBodyBytes(1024).withMaxHeaderBytes(512).withCors(CorsPolicy{});
  api.setPath(http::Method::GET, "/test", MakeHandler());

  auto result = router.match(http::Method::GET, "/chain/test");
  EXPECT_EQ(result.pathConfig().requestTimeout, 2000ms);
  EXPECT_EQ(result.pathConfig().maxBodyBytes, 1024U);
  EXPECT_EQ(result.pathConfig().maxHeaderBytes, 512U);
}

TEST_F(RouteGroupTest, StreamingHandlerSingleMethod) {
  auto api = router.group("/s");
  api.setPath(http::Method::POST, "/upload", MakeStreamingHandler());

  auto result = router.match(http::Method::POST, "/s/upload");
  EXPECT_NE(result.streamingHandler(), nullptr);
  EXPECT_EQ(result.requestHandler(), nullptr);
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST_F(RouteGroupTest, AsyncHandlerViaBmpGroup) {
  auto api = router.group("/async");
  api.withMaxBodyBytes(2048);
  api.setPath(http::Method::GET | http::Method::POST, "/task",
              [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(http::StatusCodeOK); });

  auto rGet = router.match(http::Method::GET, "/async/task");
  EXPECT_NE(rGet.asyncRequestHandler(), nullptr);
  EXPECT_EQ(rGet.pathConfig().maxBodyBytes, 2048U);

  auto rPost = router.match(http::Method::POST, "/async/task");
  EXPECT_NE(rPost.asyncRequestHandler(), nullptr);
  EXPECT_EQ(rPost.pathConfig().maxBodyBytes, 2048U);
}

TEST_F(RouteGroupTest, AsyncHandlerSingleMethod) {
  auto api = router.group("/async2");
  api.setPath(http::Method::PUT, "/item",
              [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(http::StatusCodeOK); });

  auto result = router.match(http::Method::PUT, "/async2/item");
  EXPECT_NE(result.asyncRequestHandler(), nullptr);
}
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
TEST_F(RouteGroupTest, WebSocketHandlerRegistration) {
  auto api = router.group("/ws-api");
  api.withMaxHeaderBytes(512);
  api.setWebSocket("/chat", WebSocketEndpoint::WithCallbacks(websocket::WebSocketCallbacks{}));

  auto result = router.match(http::Method::GET, "/ws-api/chat");
  EXPECT_NE(result.webSocketEndpoint(), nullptr);
  EXPECT_EQ(result.pathConfig().maxHeaderBytes, 512U);
}
#endif

// A failed registration must not leave a handler reachable without the middleware and limits of its group.
TEST_F(RouteGroupTest, HandlerKindConflictRegistersNoMethod) {
  router.setPath(http::Method::POST, "/admin/users", MakeStreamingHandler());
  auto admin = router.group("/admin");
  admin.withMaxBodyBytes(4096).addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });

  EXPECT_THROW(admin.setPath(http::Method::GET | http::Method::POST, "/users", MakeHandler()), std::logic_error);
  EXPECT_EQ(router.allowedMethods("/admin/users"), static_cast<http::MethodBmp>(http::Method::POST));
  EXPECT_EQ(router.supportedMethods(), static_cast<http::MethodBmp>(http::Method::POST));

  // The route already there keeps its own options.
  const auto post = router.match(http::Method::POST, "/admin/users");
  EXPECT_NE(post.streamingHandler(), nullptr);
  EXPECT_TRUE(post.preMiddlewareRange().empty());

  admin.setPath(http::Method::GET, "/users", MakeHandler());
  expectProtected(http::Method::GET, "/admin/users", 4096U);
}

TEST_F(RouteGroupTest, ThrowingHandlerCopyRegistersNoMethod) {
  bool throwOnCopy = false;
  auto admin = router.group("/admin");
  admin.withMaxBodyBytes(4096).addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::Continue(); });
  const RequestHandler handler{ThrowingCopy(&throwOnCopy)};

  for (std::string_view subpath : {"/users", "/users/{id}"}) {
    SCOPED_TRACE(subpath);
    RequestHandler firstCopy(handler);
    throwOnCopy = true;
    EXPECT_THROW(admin.setPath(http::Method::GET | http::Method::POST, subpath, std::move(firstCopy)),
                 std::runtime_error);
    throwOnCopy = false;
  }
  EXPECT_EQ(router.supportedMethods(), 0U);
  EXPECT_EQ(router.allowedMethods("/admin/users"), 0U);
  EXPECT_EQ(router.allowedMethods("/admin/users/42"), 0U);

  admin.setPath(http::Method::GET | http::Method::POST, "/users", handler);
  expectProtected(http::Method::GET, "/admin/users", 4096U);
  expectProtected(http::Method::POST, "/admin/users", 4096U);
}

TEST_F(RouteGroupTest, ThrowingMiddlewareCopyRegistersNoHandler) {
  bool throwOnCopy = false;
  auto admin = router.group("/admin");
  admin.withMaxBodyBytes(4096).addRequestMiddleware(ThrowingCopy(&throwOnCopy));

  throwOnCopy = true;
  EXPECT_THROW(admin.setPath(http::Method::GET, "/users", MakeHandler()), std::runtime_error);
  EXPECT_THROW(admin.setPath(http::Method::GET, "/users/{id}", MakeHandler()), std::runtime_error);
#ifdef AERONET_ENABLE_WEBSOCKET
  EXPECT_THROW(admin.setWebSocket("/ws", WebSocketEndpoint{}), std::runtime_error);
  EXPECT_EQ(router.match(http::Method::GET, "/admin/ws").webSocketEndpoint(), nullptr);
#endif
  EXPECT_EQ(router.supportedMethods(), 0U);
  for (std::string_view path : {"/admin/users", "/admin/users/42"}) {
    SCOPED_TRACE(path);
    const auto result = router.match(http::Method::GET, path);
    EXPECT_EQ(result.requestHandler(), nullptr);
    EXPECT_FALSE(result.methodNotAllowed());
  }

  throwOnCopy = false;
  admin.setPath(http::Method::GET, "/users", MakeHandler());
  admin.setPath(http::Method::GET, "/users/{id}", MakeHandler());
  expectProtected(http::Method::GET, "/admin/users", 4096U);
  expectProtected(http::Method::GET, "/admin/users/42", 4096U);
}

#ifdef AERONET_ENABLE_WEBSOCKET
TEST_F(RouteGroupTest, WebSocketInvalidConfigIsRejected) {
  WebSocketEndpoint endpoint;
  endpoint.config.maxMessageSize = 0;
  EXPECT_THROW(router.group("/ws-api").setWebSocket("/chat", std::move(endpoint)), std::invalid_argument);
  EXPECT_EQ(router.supportedMethods(), 0U);
}
#endif

TEST_F(RouteGroupTest, AnyTimeoutIsAccepted) {
  auto longApi = router.group("/long");
  longApi.withTimeout(std::chrono::hours{24 * 50});
  longApi.setPath(http::Method::GET, "/x", MakeHandler());
  auto maxApi = router.group("/max");
  maxApi.withTimeout(std::chrono::milliseconds::max());
  maxApi.setPath(http::Method::GET, "/x", MakeHandler());
  EXPECT_EQ(router.match(http::Method::GET, "/long/x").pathConfig().requestTimeout, std::chrono::hours{24 * 50});
  EXPECT_EQ(router.match(http::Method::GET, "/max/x").pathConfig().requestTimeout, std::chrono::milliseconds::max());
}

}  // namespace aeronet
