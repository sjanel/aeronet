#pragma once

#include <span>
#include <string_view>

#include "aeronet/cors-policy.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/router.hpp"
#include "aeronet/tracing/tracer.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

namespace aeronet {

class HttpResponseWriter;

/// Configuration for special method processing.
struct SpecialMethodConfig {
  /// Whether the TRACE requests of the connection are echoed, according to the policy and the transport.
  [[nodiscard]] bool traceEnabled() const noexcept {
    return tracePolicy == HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS ||
           (tracePolicy == HttpServerConfig::TraceMethodPolicy::EnabledPlainOnly && !isTls);
  }

  HttpServerConfig::TraceMethodPolicy tracePolicy{HttpServerConfig::TraceMethodPolicy::Disabled};
  bool isTls{false};  // true if request arrived over TLS (for TRACE policy check)
};

/// Process special HTTP methods (OPTIONS, TRACE) in a protocol-agnostic way.
///
/// This function handles:
/// - OPTIONS: answers OPTIONS * with an Allow header listing Router::supportedMethods(), TRACE only when the config
///   echoes it, and handles CORS preflight
/// - TRACE: Echoes traceEcho if the policy allows it and it is not empty, answers 405 otherwise
///
/// Note: CONNECT is NOT handled here as it requires protocol-specific tunnel setup.
/// HTTP/1.1 and HTTP/2 must handle CONNECT differently due to transport semantics.
///
/// @param request The incoming HTTP request
/// @param router Router for method allow-list lookup (non-const: allowedMethods mutates internal buffer)
/// @param config Special method configuration
/// @param pCorsPolicy Optional CORS policy (can be nullptr)
/// @param traceEcho The message echoed by a TRACE request (only available over HTTP/1.1, see CopyTraceEcho())
/// @return Result indicating action taken
[[nodiscard]] HttpResponse ProcessSpecialMethods(const HttpRequestView& request, Router& router,
                                                 SpecialMethodConfig config, const CorsPolicy* pCorsPolicy,
                                                 std::string_view traceEcho = {});

/// The steps of the request pipeline shared by HTTP/1.1 and HTTP/2, so that both protocols answer a request the same
/// way. Once a request is parsed and routed, and its protocol-specific checks and special methods are handled, the
/// protocol:
///  1. runs its request middleware with runRequestMiddleware(),
///  2. unless a middleware answered, answers the request with AnswerWithoutHandler() when IsAnsweredWithoutHandler(),
///     otherwise calls CallRequestHandler(), which answers it unless the protocol has to call the streaming or the
///     async handler of its route,
///  3. runs the response middleware on the response with applyResponseMiddleware(), then applies the CORS policy of
///     the route while finalizing it. The head of a streaming response goes through prepareStreamingHead() instead.
/// It points to objects owned by the server, and is cheap to copy.
class RequestPipeline {
 public:
  RequestPipeline(Router& router, tracing::TelemetryContext& telemetry,
                  const MiddlewareMetricsCallback& middlewareMetrics) noexcept
      : _pRouter(&router), _pTelemetry(&telemetry), _pMiddlewareMetrics(&middlewareMetrics) {}

  /// Install the path and query parameters of a routed request, then run its request middleware: the global chain,
  /// then the chain of its route.
  /// Returns the response of a middleware answering instead of the handler (a short-circuit, or a 500 when one throws).
  [[nodiscard]] HttpResponse runRequestMiddleware(HttpRequestView& request, const Router::RoutingResult& routingResult,
                                                  bool streaming) const;

  /// Answer a request that went through its request middleware without calling its handler: a 403 when the CORS policy
  /// of its route denies its origin (its handler is not called, so that it has no side effect), or, without handler, a
  /// trailing slash redirect, a 405 (with an Allow header listing the methods of the route), a 426 with Upgrade:
  /// websocket for a WebSocket endpoint (HTTP/1.x only) or a 404.
  /// PRECONDITION: IsAnsweredWithoutHandler().
  [[nodiscard]] static HttpResponse AnswerWithoutHandler(const HttpRequestView& request,
                                                         const Router::RoutingResult& routingResult);

  /// Answer a request that went through its request middleware with its request handler (a 500 when it throws).
  /// Returns nothing when the protocol calls the handler of the route: its streaming handler or its async handler. So
  /// does a StaticFileHandler whose file has to be loaded from the disk first, if 'mayLoadFile': the protocol then
  /// calls it as an async handler (see ServerContext::asyncRoute()). PRECONDITION: !IsAnsweredWithoutHandler().
  [[nodiscard]] static HttpResponse CallRequestHandler(HttpRequestView& request,
                                                       const Router::RoutingResult& routingResult, bool mayLoadFile);

  /// Tell whether the CORS policy of the route of a request denies its origin: its handler must then not be called, the
  /// request being answered by MakeOriginDenial().
  [[nodiscard]] static bool IsOriginDenied(const HttpRequestView& request,
                                           const Router::RoutingResult& routingResult) noexcept {
    const CorsPolicy* pCorsPolicy = routingResult.corsPolicy();
    return pCorsPolicy != nullptr && pCorsPolicy->wouldApply(request) == CorsPolicy::ApplyStatus::OriginDenied;
  }

  /// Tell whether a request is answered without calling a handler (see AnswerWithoutHandler()): its route has no
  /// handler for its method (a trailing slash redirect, a 405 or a 404), or denies its origin. Its answer then does not
  /// depend on its body.
  [[nodiscard]] static bool IsAnsweredWithoutHandler(const HttpRequestView& request,
                                                     const Router::RoutingResult& routingResult) noexcept {
    return !routingResult.hasHandler() || IsOriginDenied(request, routingResult);
  }

  /// The 403 answering a request whose origin is denied by the CORS policy of its route (see IsOriginDenied()).
  [[nodiscard]] static HttpResponse MakeOriginDenial(const HttpRequestView& request);

  /// Call the streaming handler of the route of a request, then end its response unless the handler did.
  /// Returns false when one of them throws (logged): the response is then incomplete, or not started, in which case the
  /// protocol answers 500.
  [[nodiscard]] static bool CallStreamingHandler(const HttpRequestView& request,
                                                 const Router::RoutingResult& routingResult,
                                                 HttpResponseWriter& writer);

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  /// Call an async handler, which creates the task of its coroutine (not started yet). Returns an invalid task when the
  /// handler throws (a function returning a RequestTask without being a coroutine) or returns one, logged: the protocol
  /// then answers 500.
  [[nodiscard]] static RequestTask<HttpResponse> CallAsyncHandler(const AsyncRequestHandler& handler,
                                                                  HttpRequestView& request);
#endif

  /// Run the response middleware on a response: the chain of its route, then the global chain.
  void applyResponseMiddleware(const HttpRequestView& request, HttpResponse& response,
                               std::span<const ResponseMiddleware> routeChain, bool streaming) const;

  /// Prepare the head of a streaming response, sent before its body: run the response middleware, then apply the CORS
  /// policy of its route (if any).
  void prepareStreamingHead(const HttpRequestView& request, HttpResponse& head,
                            std::span<const ResponseMiddleware> routeChain, const CorsPolicy* pCorsPolicy) const;

  [[nodiscard]] Router& router() const noexcept { return *_pRouter; }

 private:
  [[nodiscard]] static HttpResponse MakeTrailingSlashRedirect(
      const HttpRequestView& request, Router::RoutingResult::RedirectSlashMode redirectSlashMode);

  Router* _pRouter;
  tracing::TelemetryContext* _pTelemetry;
  const MiddlewareMetricsCallback* _pMiddlewareMetrics;
};

}  // namespace aeronet
