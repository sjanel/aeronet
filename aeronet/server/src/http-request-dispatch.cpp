#include "aeronet/http-request-dispatch.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string_view>
#include <utility>

#include "aeronet/cors-policy.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/https-redirect.hpp"
#include "aeronet/internal/http-response-access.hpp"
#include "aeronet/log-escape.hpp"
#include "aeronet/log.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/router.hpp"
#include "aeronet/tracing/tracer.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/http-version.hpp"
#include "aeronet/websocket-constants.hpp"
#endif

namespace aeronet {

namespace {

tracing::SpanRAII StartMiddlewareSpan(const HttpRequestView& request, MiddlewareMetrics::Phase phase, uint32_t index,
                                      bool isGlobal, bool streaming, tracing::SpanPtr span) {
  tracing::SpanRAII spanScope(std::move(span));

  if (spanScope.span) {
    spanScope.span->setAttribute("aeronet.middleware.phase",
                                 phase == MiddlewareMetrics::Phase::Pre ? "request" : "response");
    spanScope.span->setAttribute("aeronet.middleware.scope", isGlobal ? "global" : "route");
    spanScope.span->setAttribute("aeronet.middleware.index", static_cast<int64_t>(index));
    spanScope.span->setAttribute("aeronet.middleware.streaming", static_cast<int64_t>(streaming));
    spanScope.span->setAttribute("http.method", http::MethodToStr(request.method()));
    spanScope.span->setAttribute("http.target", request.path());
  }

  return spanScope;
}

void CallMiddlewareMetricsCallback(const HttpRequestView& request, MiddlewareMetrics::Phase phase, bool isGlobal,
                                   uint32_t index, bool shortCircuited, bool threw, bool streaming,
                                   const MiddlewareMetricsCallback& metricsCallback) {
  if (metricsCallback) {
    MiddlewareMetrics metrics;
    metrics.phase = phase;
    metrics.isGlobal = isGlobal;
    metrics.shortCircuited = shortCircuited;
    metrics.threw = threw;
    metrics.streaming = streaming;
    metrics.method = request.method();
    metrics.index = index;
    metrics.requestPath = request.path();
    metricsCallback(metrics);
  }
}

// A response with an Allow header listing the methods of 'allowedMethods' (empty when there are none, RFC 9110
// §10.2.1), with 'bodyCapacity' more bytes for the body set by the caller.
HttpResponse MakeAllowResponse(const HttpRequestView& request, http::StatusCode statusCode,
                               http::MethodBmp allowedMethods, std::size_t bodyCapacity = 0) {
  char allowValue[http::kMethodListMaxLen];
  const std::string_view allow(allowValue, http::AppendMethodList(allowedMethods, allowValue));

  HttpResponse resp =
      request.makeResponse(bodyCapacity + http::HeaderSize(http::Allow.size(), allow.size()), statusCode);
  internal::HttpResponseAccess::HeaderAddLineUnchecked(resp, http::Allow, allow);
  return resp;
}

// The 405 of a target supporting the methods of 'allowedMethods', which its Allow header must list (RFC 9110 §15.5.6).
HttpResponse MakeMethodNotAllowed(const HttpRequestView& request, http::MethodBmp allowedMethods) {
  HttpResponse resp = MakeAllowResponse(request, http::StatusCodeMethodNotAllowed, allowedMethods,
                                        HttpResponse::BodySize(http::ReasonMethodNotAllowed.size()));
  resp.body(http::ReasonMethodNotAllowed);
  return resp;
}

#ifdef AERONET_ENABLE_WEBSOCKET
// The 426 of a WebSocket endpoint requested without upgrade: its Upgrade header names the protocol to switch to (RFC
// 9110 §15.5.22), and is announced in Connection like any sent Upgrade header (§7.8).
HttpResponse MakeUpgradeRequired(const HttpRequestView& request) {
  HttpResponse resp = request.makeResponse(http::HeaderSize(http::Upgrade.size(), websocket::UpgradeValue.size()) +
                                               http::HeaderSize(http::Connection.size(), http::Upgrade.size()),
                                           http::StatusCodeUpgradeRequired);
  internal::HttpResponseAccess::HeaderAddLineUnchecked(resp, http::Upgrade, websocket::UpgradeValue);
  internal::HttpResponseAccess::HeaderAddLineUnchecked(resp, http::Connection, http::Upgrade);
  return resp;
}
#endif

}  // namespace

HttpResponse ProcessSpecialMethods(const HttpRequestView& request, Router& router, SpecialMethodConfig config,
                                   const CorsPolicy* pCorsPolicy, std::string_view traceEcho) {
  HttpResponse result = internal::HttpResponseAccess::MakeUnallocated();

  if (request.method() == http::Method::OPTIONS) {
    if (request.path() == "*") {
      // OPTIONS * applies to the server as a whole (RFC 9110 §9.3.7): its Allow header lists the methods of the router.
      // TRACE is answered here, never by a handler: it is supported only when it is echoed.
      static constexpr auto kTrace = static_cast<unsigned>(http::Method::TRACE);
      const unsigned methods = (router.supportedMethods() & ~kTrace) | (config.traceEnabled() ? kTrace : 0U);
      result = MakeAllowResponse(request, http::StatusCodeOK, static_cast<http::MethodBmp>(methods));
      return result;
    }

    const http::MethodBmp routeMethods = router.allowedMethods(request.path());
    if (pCorsPolicy != nullptr) {
      CorsPolicy::PreflightResult preflight = pCorsPolicy->handlePreflight(request, routeMethods);
      switch (preflight.status) {
        case CorsPolicy::PreflightResult::Status::Allowed:
          result = std::move(preflight.response);
          return result;
        case CorsPolicy::PreflightResult::Status::HeadersDenied:
          [[fallthrough]];
        case CorsPolicy::PreflightResult::Status::OriginDenied:
          result = request.makeResponse(http::StatusCodeForbidden);
          result.body(http::ReasonForbidden);
          return result;
        case CorsPolicy::PreflightResult::Status::MethodDenied:
          result = MakeMethodNotAllowed(request, routeMethods);
          return result;
        default:
          // Not a preflight, fall through to normal processing
          assert(preflight.status == CorsPolicy::PreflightResult::Status::NotPreflight);
          break;
      }
    }
  } else {
    assert(request.method() == http::Method::TRACE);

    // TRACE: echo the received request message as the body with Content-Type: message/http
    // Respect configured TracePolicy. Default: Disabled.
    if (config.traceEnabled() && !traceEcho.empty()) {
      result = request.makeResponse(traceEcho, http::ContentTypeMessageHttp);
      return result;
    }

    // TRACE disabled or no request data -> Method Not Allowed, listing the methods of the route. TRACE is never one of
    // them: a TRACE handler is not called, the request being answered here.
    const http::MethodBmp routeMethods = router.allowedMethods(request.path());
    result = MakeMethodNotAllowed(
        request, static_cast<http::MethodBmp>(routeMethods & ~static_cast<unsigned>(http::Method::TRACE)));
  }
  return result;
}

HttpResponse RequestPipeline::runRequestMiddleware(HttpRequestView& request, const Router::RoutingResult& routingResult,
                                                   bool streaming) const {
  request.finalizeBeforeHandlerCall(routingResult.pathParams());

  HttpResponse result = internal::HttpResponseAccess::MakeUnallocated();

  const auto applyChain = [&, streaming](std::span<const RequestMiddleware> middlewareChain, bool isGlobal) {
    for (uint32_t hookIdx = 0; hookIdx < middlewareChain.size(); ++hookIdx) {
      auto spanScope = StartMiddlewareSpan(request, MiddlewareMetrics::Phase::Pre, hookIdx, isGlobal, streaming,
                                           _pTelemetry->createSpan("aeronet.middleware"));
      bool threwEx = false;
      bool shortCircuited = false;
      try {
        MiddlewareResult decision = middlewareChain[hookIdx](request);
        shortCircuited = decision.shouldShortCircuit();
        if (shortCircuited) {
          result = std::move(decision).takeResponse();
        }
      } catch (const std::exception& ex) {
        threwEx = true;
        log::error("Exception in {} request middleware: {}", isGlobal ? "global" : "route", LogEscaped(ex.what()));
        result = request.makeResponse(http::StatusCodeInternalServerError);
      } catch (...) {
        threwEx = true;
        log::error("Unknown exception in {} request middleware", isGlobal ? "global" : "route");
        result = request.makeResponse(http::StatusCodeInternalServerError);
      }

      if (spanScope.span) {
        spanScope.span->setAttribute("aeronet.middleware.exception", int64_t{threwEx});
        spanScope.span->setAttribute("aeronet.middleware.short_circuit", int64_t{shortCircuited});
      }

      CallMiddlewareMetricsCallback(request, MiddlewareMetrics::Phase::Pre, isGlobal, hookIdx, shortCircuited, threwEx,
                                    streaming, *_pMiddlewareMetrics);

      if (shortCircuited || threwEx) {
        break;
      }
    }
  };

  applyChain(_pRouter->globalRequestMiddleware(), true);
  if (result.empty()) {
    applyChain(routingResult.preMiddlewareRange(), false);
  }

  return result;
}

HttpResponse RequestPipeline::CallRequestHandler(HttpRequestView& request, const Router::RoutingResult& routingResult,
                                                 [[maybe_unused]] bool mayLoadFile) {
  assert(!IsAnsweredWithoutHandler(request, routingResult));
  const RequestHandler* pHandler = routingResult.requestHandler();
  if (pHandler == nullptr) {
    return internal::HttpResponseAccess::MakeUnallocated();
  }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  request._pCalledHandler = mayLoadFile ? pHandler : nullptr;
#endif
  try {
    return (*pHandler)(request);
  } catch (const std::exception& ex) {
    log::error("Exception in path handler: {}", LogEscaped(ex.what()));
  } catch (...) {
    log::error("Unknown exception in path handler");
  }
  return request.makeResponse(http::StatusCodeInternalServerError);
}

HttpResponse RequestPipeline::AnswerWithoutHandler(const HttpRequestView& request,
                                                   const Router::RoutingResult& routingResult) {
  assert(IsAnsweredWithoutHandler(request, routingResult));
  if (routingResult.hasHandler()) {
    return MakeOriginDenial(request);
  }
  if (routingResult.redirectSlashMode() != Router::RoutingResult::RedirectSlashMode::None) {
    return MakeTrailingSlashRedirect(request, routingResult.redirectSlashMode());
  }
  if (routingResult.methodNotAllowed()) {
    return MakeMethodNotAllowed(request, routingResult.allowedMethods());
  }
#ifdef AERONET_ENABLE_WEBSOCKET
  // A GET without upgrade to a WebSocket endpoint (other methods are answered 405 above). Not over HTTP/2, which
  // forbids the Upgrade and Connection headers (RFC 9113 §8.2.2) and has no WebSocket support: there, the resource does
  // not exist.
  if (routingResult.webSocketEndpoint() != nullptr && request.version() != http::HTTP_2_0) {
    return MakeUpgradeRequired(request);
  }
#endif
  return request.makeResponse(http::StatusCodeNotFound);
}

HttpResponse RequestPipeline::MakeOriginDenial(const HttpRequestView& request) {
  return request.makeResponse(http::StatusCodeForbidden, "Forbidden by CORS policy");
}

bool RequestPipeline::CallStreamingHandler(const HttpRequestView& request, const Router::RoutingResult& routingResult,
                                           HttpResponseWriter& writer) {
  try {
    (*routingResult.streamingHandler())(request, writer);
    if (!writer.finished()) {
      writer.end();
    }
    return true;
  } catch (const std::exception& ex) {
    log::error("Exception in streaming handler: {}", LogEscaped(ex.what()));
  } catch (...) {
    log::error("Unknown exception in streaming handler");
  }
  return false;
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
RequestTask<HttpResponse> RequestPipeline::CallAsyncHandler(const AsyncRequestHandler& handler,
                                                            HttpRequestView& request) {
  RequestTask<HttpResponse> task;
  request._asyncHandler = true;
  request._pCalledHandler = nullptr;
  try {
    task = handler(request);
  } catch (const std::exception& ex) {
    log::error("Exception in async path handler for path {}: {}", LogEscaped(request.path()), LogEscaped(ex.what()));
    return task;
  } catch (...) {
    log::error("Unknown exception in async path handler for path {}", LogEscaped(request.path()));
    return task;
  }
  if (!task.valid()) {
    log::error("Async path handler returned an invalid RequestTask for path {}", LogEscaped(request.path()));
  }
  return task;
}
#endif

void RequestPipeline::applyResponseMiddleware(const HttpRequestView& request, HttpResponse& response,
                                              std::span<const ResponseMiddleware> routeChain, bool streaming) const {
  auto runChain = [this, &request, &response, streaming](std::span<const ResponseMiddleware> postMiddleware,
                                                         bool isGlobal) {
    for (uint32_t hookIdx = 0; hookIdx < postMiddleware.size(); ++hookIdx) {
      auto spanScope = StartMiddlewareSpan(request, MiddlewareMetrics::Phase::Post, hookIdx, isGlobal, streaming,
                                           _pTelemetry->createSpan("aeronet.middleware"));
      bool threwEx = false;
      try {
        postMiddleware[hookIdx](request, response);
      } catch (const std::exception& ex) {
        threwEx = true;
        log::error("Exception in {} response middleware: {}", isGlobal ? "global" : "route", LogEscaped(ex.what()));
      } catch (...) {
        threwEx = true;
        log::error("Unknown exception in {} response middleware", isGlobal ? "global" : "route");
      }

      if (spanScope.span) {
        spanScope.span->setAttribute("aeronet.middleware.exception", int64_t{threwEx});
        spanScope.span->setAttribute("aeronet.middleware.short_circuit", int64_t{0});
      }
      CallMiddlewareMetricsCallback(request, MiddlewareMetrics::Phase::Post, isGlobal, hookIdx, false, threwEx,
                                    streaming, *_pMiddlewareMetrics);
    }
  };
  runChain(routeChain, false);
  runChain(_pRouter->globalResponseMiddleware(), true);
}

void RequestPipeline::prepareStreamingHead(const HttpRequestView& request, HttpResponse& head,
                                           std::span<const ResponseMiddleware> routeChain,
                                           const CorsPolicy* pCorsPolicy) const {
  static constexpr bool kStreaming = true;
  applyResponseMiddleware(request, head, routeChain, kStreaming);
  if (pCorsPolicy != nullptr) {
    (void)pCorsPolicy->applyToResponse(request, head);
  }
}

HttpResponse RequestPipeline::MakeTrailingSlashRedirect(const HttpRequestView& request,
                                                        Router::RoutingResult::RedirectSlashMode redirectSlashMode) {
  // The path is percent-decoded: re-encode it so that the Location is a valid URI reference. Decoded control
  // characters (CR, LF...) would otherwise make the header value invalid and throw outside of any handler.
  static constexpr std::string_view kRedirecting = "Redirecting";

  const bool addSlash = redirectSlashMode == Router::RoutingResult::RedirectSlashMode::AddSlash;

  std::string_view reqPath = request.path();
  if (!addSlash) {
    assert(reqPath.ends_with('/'));
    reqPath.remove_suffix(1);
  }

  HttpResponse resp = request.makeResponse(
      HttpResponse::BodySize(kRedirecting.size()) + internal::HttpResponseAccess::LocationHeaderSize(reqPath, addSlash),
      http::StatusCodeMovedPermanently);

  internal::HttpResponseAccess::HeaderAddLocationUnchecked(resp, reqPath, addSlash);

  resp.body(kRedirecting);

  return resp;
}

}  // namespace aeronet
