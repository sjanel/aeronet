#include "aeronet/internal/http1-pipeline.hpp"

#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-dispatch.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/https-redirect.hpp"
#include "aeronet/internal/connection-maintenance.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/router.hpp"
#include "aeronet/search-crlf.hpp"
#include "aeronet/server-callbacks.hpp"
#include "aeronet/simple-charconv.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/string-view-size-only-sentinel.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/transfer-coding.hpp"
#include "http-error-build.hpp"
#include "http1-writer-transport.hpp"
#include "trace-echo.hpp"
#include "tunnel-manager.hpp"

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/protocol-handler.hpp"
#include "aeronet/upgrade-handler.hpp"
#endif

namespace aeronet::internal {

namespace {

// The input consumed by the requests served by Http1Pipeline::serveRequests(), erased from the input buffer at once
// when it returns: erasing each request once served would move the requests pipelined behind it each time, in a time
// quadratic in their number.
struct ConsumedInputRAII {
  explicit ConsumedInputRAII(RawChars& inBuffer) noexcept : inBuffer(inBuffer) {}

  ConsumedInputRAII(const ConsumedInputRAII&) = delete;
  ConsumedInputRAII(ConsumedInputRAII&&) noexcept = delete;
  ConsumedInputRAII& operator=(const ConsumedInputRAII&) = delete;
  ConsumedInputRAII& operator=(ConsumedInputRAII&&) noexcept = delete;

  ~ConsumedInputRAII() { inBuffer.erase_front(nbBytes); }

  // The input not consumed yet, starting with the current request.
  [[nodiscard]] std::span<char> remaining() const noexcept {
    return {inBuffer.data() + nbBytes, inBuffer.size() - nbBytes};
  }

  RawChars& inBuffer;
  std::size_t nbBytes{0};
};

// Consumes the bytes of the request once it is served.
struct RequestFinalizationRAII {
  RequestFinalizationRAII(ConsumedInputRAII& consumedInput, std::size_t consumedBytes) noexcept
      : consumedInput(consumedInput), consumedBytes(consumedBytes) {}

  RequestFinalizationRAII(const RequestFinalizationRAII&) = delete;
  RequestFinalizationRAII(RequestFinalizationRAII&&) noexcept = delete;
  RequestFinalizationRAII& operator=(const RequestFinalizationRAII&) = delete;
  RequestFinalizationRAII& operator=(RequestFinalizationRAII&&) noexcept = delete;

  ~RequestFinalizationRAII() { consumedInput.nbBytes += consumedBytes; }

  ConsumedInputRAII& consumedInput;
  std::size_t consumedBytes;
};

constexpr std::size_t kWaitForRequestLine = static_cast<std::size_t>(-1);
constexpr http::MethodBmp kSpecialMethods = http::Method::OPTIONS | http::Method::CONNECT | http::Method::TRACE;

// RFC 9112 §2.2: a server SHOULD ignore at least one empty line (CRLF) received before a request line - some clients
// send one after the body of a POST request. Returns the size of the empty lines starting the input, once followed by a
// byte that cannot start another one, or kWaitForRequestLine. Until then, they stay in the input buffer like the start
// of a request head, bounded by maxHeaderBytes: a client sending only empty lines cannot keep its connection forever.
std::size_t LeadingEmptyLinesSize(std::string_view input) noexcept {
  std::string_view rest = input;
  while (rest.starts_with(http::CRLF)) {
    rest.remove_prefix(http::CRLF.size());
  }
  // A CR alone may start another empty line.
  if (rest.empty() || rest == "\r") {
    return kWaitForRequestLine;
  }
  return input.size() - rest.size();
}

// Consumes leading empty lines before a request line (RFC 9112 §2.2), advancing 'consumedBytes' and 'input'.
// Returns true when bytes that may start a request line remain in 'input', or false when only empty lines (possibly
// ending with a bare CR) are present so the caller should wait for more input.
// Out of line: rare, keeps the trimming loop and branches out of the hot request loop.
AERONET_NOINLINE bool TrimLeadingEmptyLines(std::span<char>& input, std::size_t& consumedBytes) noexcept {
  const std::size_t emptyLinesSize = LeadingEmptyLinesSize(std::string_view(input.data(), input.size()));
  if (emptyLinesSize == kWaitForRequestLine) {
    if (consumedBytes != 0) {
      // They follow a request answered by this call (some clients send one after the body of a POST request): the
      // complete ones are consumed with it, so that an idle keep-alive connection does not keep its input buffer.
      // Only a CR may be left, the start of another one. Received alone, they wait in the input buffer (see
      // LeadingEmptyLinesSize()).
      consumedBytes += input.size() - (input.size() % http::CRLF.size());
    }
    return false;
  }
  consumedBytes += emptyLinesSize;
  input = input.subspan(emptyLinesSize);
  assert(!input.empty());
  return true;
}

// A response sent before the whole body was received cannot consume the request: the rest of its body would then be
// parsed as the next request (and the same request answered again and again). The connection closes after it, as the
// response announces (RFC 9110 §10.1.1).
constexpr bool CloseIfBodyPending(bool bodyReady) noexcept { return !bodyReady; }

#ifndef NDEBUG
// Tells whether nothing of the current request is pending but the parsing of its head, as when the previous one ended.
[[maybe_unused]] bool OnlyHeadParsingPending(ConnectionState::PendingHttp1Request pending) noexcept {
  pending.headParseState = ConnectionState::HeadParseState::None;
  return pending == ConnectionState::PendingHttp1Request{};
}
#endif

// Whether the request upgrades its connection to the WebSocket endpoint of its route. The Upgrade header of an HTTP/1.0
// request is ignored (RFC 9110 §7.8): it is served like any GET.
AERONET_ALWAYS_INLINE bool IsWebSocketUpgrade([[maybe_unused]] const HttpRequestView& request,
                                              [[maybe_unused]] const Router::RoutingResult& routingResult) {
#ifdef AERONET_ENABLE_WEBSOCKET
  return routingResult.webSocketEndpoint() != nullptr && request.method() == http::Method::GET &&
         request.version() == http::HTTP_1_1 &&
         upgrade::DetectUpgradeTarget(request.headerValueOrEmpty(http::Upgrade)) == ProtocolType::WebSocket;
#else
  return false;
#endif
}

}  // namespace

bool Http1Pipeline::processRequests(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  const NativeHandle fd = cnxIt->fd();
  const bool stopReading = serveRequests(cnxIt);
  ctx.io.batchOutputOf(nullptr);

  // Serving the requests may have inserted connections (CONNECT).
  cnxIt = ctx.connections.iterator(fd);
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  // Write the responses batched while serving the requests (the HTTP/1 output that does not wait for the socket).
  if (state.hasPendingOutput() && !state.waitingWritable) {
    ctx.io.flushOutbound(cnxIt);
  }
  // Output waiting for the socket stops the reading (always true then): the response that stopped serving the
  // requests, or the batched ones that did not fit in the socket. Reading on would start the header read timer of the
  // requests left unparsed behind it, and take them for an oversized head once they exceed maxHeaderBytes, or read the
  // end of the input before the responses are written. The request received in part behind it does not time out
  // meanwhile.
  if (state.hasPendingOutputOrFile()) [[unlikely]] {
    ctx.maintenance.suspendReadTimers(state);
    return state.stopReadingIfOutputBlocked();
  }
  return stopReading;
}

bool Http1Pipeline::serveRequests(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  if (state.isAnyCloseRequested() || state.tunnelPending) [[unlikely]] {
    // The bytes still buffered (a request answered by an error, its unread body, the CONNECT request waiting for its
    // tunnel and the tunnel bytes behind it...) must not be served.
    return true;
  }
  const NativeHandle cnxFd = cnxIt->fd();
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  if (auto* pAsyncHandlerState = state.pAsyncHandlerState();
      pAsyncHandlerState != nullptr && pAsyncHandlerState->active) [[unlikely]] {
    handleAsyncBodyProgress(cnxIt);
    if (pAsyncHandlerState->active || state.isAnyCloseRequested()) {
      return state.isAnyCloseRequested() || PauseReadingDuringAsyncHandler(state);
    }
    // The handler completed: serve the requests pipelined behind it.
  }
#endif
  HttpRequestView& request = state.request;
  // A small request can have a large response: once the responses written by this call reach the fairness budget, the
  // next pipelined requests are served after the other ready connections. The read budget alone would let a client
  // pipelining such requests keep the event loop on its connection until it sent a whole budget of requests.
  const uint64_t bytesWrittenAtStart = ctx.totalBytesWritten();
  // The current request starts at consumedInput.nbBytes in the input buffer: the requests served before it are erased
  // when this call returns (a request waiting for more of its bytes then starts the input buffer again).
  ConsumedInputRAII consumedInput(state.inBuffer);
  // The responses are batched until the last request of the input (see ConnectionIo::batchOutputOf()).
  ctx.io.batchOutputOf(&state);
  bool startedReadTimer = false;
  do {
    std::span<char> input = consumedInput.remaining();
    // Do not parse the next pipelined request while a file is being sent, or while output waits for the socket: the
    // previous response hasn't been fully written yet, and the responses to the requests pipelined behind it would only
    // accumulate in the connection (the output batched by this call, not written yet, does not wait for the socket).
    // The reading stops too, recording the input left behind (see processRequests()).
    if (state.isSendingFile() || (state.waitingWritable && state.hasPendingOutput())) [[unlikely]] {
      return true;
    }
    // All of the input was served.
    if (input.empty()) {
      break;
    }
    if (input.front() == '\r') [[unlikely]] {
      // A head received in part, or waiting for its body, starts with its method: these are empty lines before a
      // request line, consumed like a request served before it.
      assert(state.pendingRequest.headParseState == HttpRequestView::HeadParseState::None);
      if (!TrimLeadingEmptyLines(input, consumedInput.nbBytes)) {
        break;
      }
    }
    // The batched responses count as written: they will be. Checked before the header read timer of the next request
    // starts: deferred, it is served after the other ready connections, its client not being responsible for that time.
    if (ctx.config.fairnessBudgetExhausted(static_cast<std::size_t>(ctx.totalBytesWritten() - bytesWrittenAtStart) +
                                           state.bufferedOutputBytes())) [[unlikely]] {
      ctx.io.deferInput(cnxFd, state);
      return true;
    }
    // A request pipelined behind the one answered (received in the same read) starts its header read timer now: its
    // start is also the reference of its relative timestamps (body reception, route deadline). Not while output waits
    // for the socket (above): its client is not responsible for that time.
    if (state.headerStartTp.time_since_epoch().count() == 0) {
      ctx.maintenance.startHeaderReadTimer(state);
      startedReadTimer = true;
    }
    // If we don't have enough bytes for the minimum request line, wait for more data, unless they can no longer start
    // one (a bare CR or LF): answered right away, like the start of a longer head, not once a timeout expires.
    if (input.size() < http::kHttpReqLineMinLen) [[unlikely]] {
      handleShortInput(cnxIt, state, input);
      break;
    }

    bool isChunked = false;
    const LoopAction headAction = readHead(cnxIt, state, input, isChunked);
    if (headAction == LoopAction::Break) [[unlikely]] {
      break;
    }
    if (headAction == LoopAction::Continue) [[unlikely]] {
      // Answered from its head alone: its head is consumed, and the requests behind it are served (unless it announces
      // a body, the connection then closing).
      consumedInput.nbBytes += request.headSpanSize();
      continue;
    }

    // Route matching
    const Router::RoutingResult routingResult = ctx.router.match(request.method(), request.path());
    if (!applyRouteLimits(cnxIt, state, routingResult)) [[unlikely]] {
      break;
    }

    const CorsPolicy* pCorsPolicy = routingResult.corsPolicy();

    // Handle Expect header tokens beyond the built-in 100-continue.
    // RFC: if any expectation token is not understood and not handled, respond 417.
    // A request whose body is received in several reads is served again for each of them: its expectations are only
    // answered (interim responses, 100 Continue) the first time.
    bool found100Continue = false;
    if (!state.pendingRequest.expectationAnswered) {
      if (const auto optExpect = request.framingFieldValue(FramingField::Expect);
          optExpect && handleExpectHeader(cnxIt, *optExpect, pCorsPolicy, found100Continue)) [[unlikely]] {
        // Answered without its body (an error or a final response closes the connection if it announces one): its head
        // is consumed, and the requests behind it are served.
        consumedInput.nbBytes += request.headSpanSize();
        continue;
      }
      state.pendingRequest.expectationAnswered = true;
    }
    std::size_t consumedBytes = 0;
    const BodyDecodeStatus decodeStatus =
        decodeBodyIfReady(cnxIt, input, isChunked, routingResult.pathConfig().maxBodyBytes, consumedBytes);
    if (decodeStatus == BodyDecodeStatus::Error) [[unlikely]] {
      break;
    }
    const bool bodyReady = decodeStatus == BodyDecodeStatus::Ready;

    ctx.maintenance.trackBodyReception(state, bodyReady);
    if (bodyReady) [[likely]] {
      // Async handlers included: the connection takes the shared buffer over if the handler suspends.
      static constexpr bool kUsePerConnectionBodyStorage = false;
      if (!request._body.empty() && request.mayHaveFramingField(FramingField::ContentEncoding) &&
          !maybeDecompressRequestBody(cnxIt, kUsePerConnectionBodyStorage)) [[unlikely]] {
        break;
      }
      state.installAggregatedBodyBridge();
    } else if (!handleIncompleteBody(cnxIt, state, routingResult, found100Continue)) {
      break;
    }

    RequestFinalizationRAII requestFinalizationRAII(consumedInput, consumedBytes);
    // The response to the last request of the input is written right away, with the batched ones. So is a streamed
    // response, wherever its request is (see serveStreamingRequest()).
    ctx.io.batchOutputOf(input.size() > consumedBytes ? &state : nullptr);

    // Handle OPTIONS, TRACE and CONNECT per RFC 9110.
    // processSpecialMethods may insert an upstream connection and updates cnxIt if insertion invalidates it.
    // However, no need to update state because the pointer stays valid.
    if (http::IsMethodSet(kSpecialMethods, request.method())) [[unlikely]] {
      const LoopAction action =
          processSpecialMethods(cnxIt, consumedInput.nbBytes + consumedBytes, pCorsPolicy, bodyReady);
      if (action == LoopAction::SwitchProtocol) {
        if (state.tunnelPending) {
          // The CONNECT request is answered once its target is resolved and connected: the input buffer, where the
          // request views point to, stays as is until then. The tunnel then consumes it up to the end of the request.
          requestFinalizationRAII.consumedBytes = 0;
          consumedInput.nbBytes = 0;
          return true;  // stop reading
        }
        return state.isAnyCloseRequested();
      }
      if (action == LoopAction::Continue) {
        continue;
      }
      if (action == LoopAction::Break) {
        break;
      }
    }

    const LoopAction handlerAction = callHandlers(cnxIt, state, routingResult, bodyReady);
    if (handlerAction == LoopAction::SwitchProtocol) [[unlikely]] {
      // The connection is now a WebSocket and will be handled differently
      return false;
    }
    if (handlerAction == LoopAction::Break) [[unlikely]] {
      break;
    }
    if (handlerAction == LoopAction::Continue) [[likely]] {
      continue;
    }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    if (dispatchAsyncHandler(cnxIt, routingResult.sharedAsyncRequestHandler(), bodyReady, isChunked, found100Continue,
                             consumedInput.nbBytes + consumedBytes, pCorsPolicy, routingResult.postMiddlewareRange(),
                             routingResult.pathConfig().maxBodyBytes) &&
        state.pAsyncHandlerState()->active) {
      // The request bytes are consumed by the async handler completion. With its body, along with the requests served
      // before it: the input buffer, where its body is, must not move until then. Without, it starts the input buffer
      // once this call returns (its head was copied), its body being received behind it.
      requestFinalizationRAII.consumedBytes = 0;
      if (bodyReady) {
        consumedInput.nbBytes = 0;
      }
      return state.isAnyCloseRequested() || PauseReadingDuringAsyncHandler(state);
    }
    // Completed right away: consumed at once with the requests pipelined around it. Serve the next one.
#endif
  } while (!state.isAnyCloseRequested());

  // Started at the last activity, before the handlers run by this call.
  if (startedReadTimer && (state.parsingHeaders || state.waitingForBody)) [[unlikely]] {
    ConnectionMaintenance::RestartReadTimer(state);
  }
  return state.isAnyCloseRequested();
}

AERONET_ALWAYS_INLINE Http1Pipeline::LoopAction Http1Pipeline::readHead(ConnectionIt cnxIt, ConnectionState& state,
                                                                        std::span<char> input, bool& isChunked) {
  ServerContext& ctx = *_pCtx;
  HttpRequestView& request = state.request;

  // The head of a request whose body is received in several reads is parsed once, and the request counted once.
  HttpRequestView::HeadParseState& headParseState = state.pendingRequest.headParseState;
  const bool headWaitingForBody = headParseState == HttpRequestView::HeadParseState::WaitingForBody;
  http::StatusCode statusCode = http::StatusCodeOK;
  if (headWaitingForBody) {
    request.resumeHeadWaitingForBody(input);
    headParseState = HttpRequestView::HeadParseState::None;
  } else {
    // The previous request ended: nothing of it is pending, only the parsing of this head may have started.
    assert(OnlyHeadParsingPending(state.pendingRequest));
    if (ctx.config.traceMethodPolicy != HttpServerConfig::TraceMethodPolicy::Disabled) [[unlikely]] {
      // A TRACE request echoes its head as received: it is copied before being parsed in place, once complete. A head
      // parsed in part already (received while TRACE was disabled) has no echo.
      if (headParseState == HttpRequestView::HeadParseState::Partial) {
        ctx.sharedBuffers.trailersOrTraceEcho.clear();
      } else if (!CopyTraceEcho(std::string_view(input.data(), input.size()), ctx.config.maxHeaderBytes,
                                ctx.sharedBuffers.trailersOrTraceEcho)) {
        return LoopAction::Break;
      }
    }
    statusCode = request.initTrySetHead(input, headParseState, ctx.sharedBuffers.buf, ctx.config.maxHeaderBytes,
                                        ctx.config.mergeUnknownRequestHeaders, &ctx.telemetry);
    if (statusCode == HttpRequestView::kStatusNeedMoreData) {
      return LoopAction::Break;
    }

    ++state.requestsServed;
    ++ctx.stats.totalRequestsServed;
  }

  if (statusCode != http::StatusCodeOK) {
    emitSimpleError(cnxIt, statusCode, {});

    // We break unconditionally; the connection will be torn down after any queued error bytes are flushed. No partial
    // recovery is attempted for a malformed / protocol-violating start line or headers.
    return LoopAction::Break;
  }

  if (!headWaitingForBody) {
    request._reqStart = state.lastActivity;
  }

  // A full request head (and body, if present) will now be processed; mark header parsing as done.
  // headerStartTp is kept alive as the reference for relative body/deadline timestamps.
  ctx.maintenance.stopHeaderReadTimer(state);

  // Automatic HTTP -> HTTPS redirect: answer every request on this plaintext listener with a 3xx redirect
  // to the equivalent https:// URL, bypassing routing, upgrades and body handling. The connection is closed
  // afterwards (the client reconnects over TLS).
  if (ctx.config.httpsRedirect.enabled()) {
    emitHttpsRedirect(cnxIt);
    return LoopAction::Break;
  }

  // Parse content-length. We are strict here - even if transfer encoding is present, we reject for empty or invalid
  // content-length header value.
  if (const std::optional<std::string_view> optContentLength = request.framingFieldValue(FramingField::ContentLength)) {
    std::string_view lenViewAll = *optContentLength;
    std::size_t declaredContentLen;
    const auto [ptr, err] =
        std::from_chars(lenViewAll.data(), lenViewAll.data() + lenViewAll.size(), declaredContentLen);
    if (err != std::errc() || ptr != lenViewAll.data() + lenViewAll.size()) {
      emitSimpleError(cnxIt, http::StatusCodeBadRequest, "Invalid Content-Length");
      return LoopAction::Break;
    }
    request._body = SvSizeOnlyView(declaredContentLen);
  } else {
    request._body = std::string_view{};
  }

  const std::optional<std::string_view> optTransferEncoding = request.framingFieldValue(FramingField::TransferEncoding);
  if (optTransferEncoding) {
    if (!acceptChunkedTransferEncoding(cnxIt, *optTransferEncoding)) {
      return LoopAction::Break;
    }
    isChunked = true;
  }

  const auto [encoding, reject] = ctx.compressionState.selector.negotiateAcceptEncoding(
      request.framingFieldValue(FramingField::AcceptEncoding).value_or(std::string_view{}));
  // Set before answering a rejected request (none): its response must not use the coding of the previous request.
  request._responsePossibleEncoding = encoding;

  // If the client explicitly forbids identity (identity;q=0) and we have no acceptable
  // alternative encodings to offer, emit a 406 per RFC 9110 Section 12.5.3 guidance.
  if (reject) {
    // Not a framing error: the connection persists (RFC 9112 §9.3), unless the request announces a body, which is not
    // read and could not be told apart from the next request.
    finalizeAndSendResponse(
        cnxIt, request.makeResponse(http::StatusCodeNotAcceptable, "No acceptable content-coding available"), nullptr,
        optTransferEncoding.has_value() || !request._body.empty());
    return LoopAction::Continue;
  }

  return LoopAction::Nothing;
}

AERONET_ALWAYS_INLINE bool Http1Pipeline::applyRouteLimits(ConnectionIt cnxIt, ConnectionState& state,
                                                           const Router::RoutingResult& routingResult) {
  // The start of the request is the reference of its relative timestamps (see ConnectionState::headerStartTp).
  assert(state.headerStartTp.time_since_epoch().count() != 0);
  // Arm per-route request deadline for sweep enforcement (async/streaming handlers).
  if (routingResult.pathConfig().requestTimeout != std::chrono::milliseconds::max()) {
    _pCtx->maintenance.trackRequestDeadline(state, routingResult.pathConfig().requestTimeout);
  }

  // `Upgrade: h2c` (HTTP/1.1 -> cleartext HTTP/2) is deliberately not honored: RFC 9113 §3.1 deprecated that
  // mechanism and RFC 9110 §7.8 lets a server ignore Upgrade, so such a request is answered over HTTP/1.1 like any
  // other. Cleartext HTTP/2 is only available with prior knowledge (Http2Config::enableH2c).

  // Per-route request head size limit (already clamped against the global one, see Router::clampConfigs())
  if (state.request.headSpanSize() > routingResult.pathConfig().maxHeaderBytes) {
    emitSimpleError(cnxIt, http::StatusCodeRequestHeaderFieldsTooLarge, {});
    return false;
  }
  return true;
}

AERONET_ALWAYS_INLINE bool Http1Pipeline::answerBeforeHandler(ConnectionIt cnxIt, ConnectionState& state,
                                                              const Router::RoutingResult& routingResult,
                                                              bool bodyReady) {
  HttpRequestView& request = state.request;

  const bool isStreaming = routingResult.streamingHandler() != nullptr;
  // Each response is constructed in place from its call: assigning an optional HttpResponse would move and destroy one
  // (out of line) for each request.
  if (state.pendingRequest.requestMiddlewareRan) [[unlikely]] {
    // It ran before 100 Continue was sent. Its path and query parameters, reset when the request was served again with
    // its body, are installed again. Its route, matched again, is checked again below: a router update may have changed
    // it meanwhile.
    request.finalizeBeforeHandlerCall(routingResult.pathParams());
  } else if (HttpResponse shortCircuit =
                 _pCtx->requestPipeline().runRequestMiddleware(request, routingResult, isStreaming);
             !shortCircuit.empty()) {
    sendResponse(cnxIt, std::move(shortCircuit), routingResult, isStreaming, CloseIfBodyPending(bodyReady));
    return true;
  }
  // A WebSocket upgrade is answered by its endpoint, which checks its origin (see processWebSocketUpgrade()).
  if (RequestPipeline::IsAnsweredWithoutHandler(request, routingResult) &&
      !IsWebSocketUpgrade(request, routingResult)) {
    sendResponse(cnxIt, RequestPipeline::AnswerWithoutHandler(request, routingResult), routingResult, isStreaming,
                 CloseIfBodyPending(bodyReady));
    return true;
  }
  return false;
}

AERONET_ALWAYS_INLINE Http1Pipeline::LoopAction Http1Pipeline::callHandlers(ConnectionIt cnxIt, ConnectionState& state,
                                                                            const Router::RoutingResult& routingResult,
                                                                            bool bodyReady) {
  if (answerBeforeHandler(cnxIt, state, routingResult, bodyReady)) {
    return LoopAction::Continue;
  }
  HttpRequestView& request = state.request;
#ifdef AERONET_ENABLE_WEBSOCKET
  // A WebSocket upgrade goes through the request middleware (see answerBeforeHandler()) and the origin checks, like a
  // request.
  if (IsWebSocketUpgrade(request, routingResult)) {
    return processWebSocketUpgrade(cnxIt, routingResult);
  }
#endif
  const bool isStreaming = routingResult.streamingHandler() != nullptr;
  if (HttpResponse response = RequestPipeline::CallRequestHandler(request, routingResult); !response.empty()) {
    sendResponse(cnxIt, std::move(response), routingResult, isStreaming, CloseIfBodyPending(bodyReady));
    return LoopAction::Continue;
  }
  if (isStreaming) {
    return serveStreamingRequest(cnxIt, routingResult);
  }
  // Its async handler is to be called.
  return LoopAction::Nothing;
}

void Http1Pipeline::handleShortInput(ConnectionIt cnxIt, ConnectionState& state, std::span<const char> input) {
  if (!CanStillBeValidLines(input.data(), input.data() + input.size())) [[unlikely]] {
    ++state.requestsServed;
    ++_pCtx->stats.totalRequestsServed;
    emitSimpleError(cnxIt, http::StatusCodeBadRequest);
  }
}

bool Http1Pipeline::handleIncompleteBody(ConnectionIt cnxIt, ConnectionState& state,
                                         const Router::RoutingResult& routingResult, bool found100Continue) {
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  if (routingResult.asyncRequestHandler() != nullptr) {
    // Dispatched right away: the async handler runs before the body arrives (and awaits bodyAwaitable() if it needs
    // it).
    return true;
  }
#endif
  // Its client may wait for 100 Continue before sending its body: unless it is answered without it, 100 Continue is
  // sent once (a body already complete with its head does not need it, RFC 9110 §10.1.1).
  if (found100Continue && answerBeforeBody(cnxIt, state, routingResult)) {
    return false;
  }
  // Served again once more of its body is received, without parsing its head again.
  state.pendingRequest.headParseState = HttpRequestView::HeadParseState::WaitingForBody;
  return false;
}

bool Http1Pipeline::answerBeforeBody(ConnectionIt cnxIt, ConnectionState& state,
                                     const Router::RoutingResult& routingResult) {
  // A CONNECT request is not routed: its tunnel is established once its body is received.
  if (state.request.method() != http::Method::CONNECT) {
    // Its client may send its body anyway, not waiting for 100 Continue any longer (RFC 9110 §10.1.1): a response sent
    // before it closes the connection (see CloseIfBodyPending()).
    static constexpr bool kBodyReady = false;
    if (processSpecialMethods(cnxIt, 0, routingResult.corsPolicy(), kBodyReady) != LoopAction::Nothing ||
        answerBeforeHandler(cnxIt, state, routingResult, kBodyReady)) {
      assert(state.isAnyCloseRequested());
      return true;
    }
    state.pendingRequest.requestMiddlewareRan = true;
  }
  queue100Continue(cnxIt);
  return false;
}

void Http1Pipeline::queue100Continue(ConnectionIt cnxIt) {
  _pCtx->io.queueData(cnxIt, HttpMessageData(RawChars{http::HTTP11_100_CONTINUE}));
}

bool Http1Pipeline::acceptChunkedTransferEncoding(ConnectionIt cnxIt, std::string_view transferEncoding) {
  const HttpRequestView& request = _pCtx->connections.connectionState(cnxIt).request;
  if (request.version() == http::HTTP_1_0) {
    emitSimpleError(cnxIt, http::StatusCodeBadRequest, "Transfer-Encoding not allowed in HTTP/1.0");
    return false;
  }
  if (!CaseInsensitiveEqual(transferEncoding, http::chunked)) {
    // RFC 9112 §6.3: without chunked as final coding, the body length cannot be determined. Otherwise, chunked follows
    // codings the server cannot decode (RFC 9112 §6.1).
    if (http::LastTransferCodingIsChunked(transferEncoding)) {
      emitSimpleError(cnxIt, http::StatusCodeNotImplemented, "Unsupported Transfer-Encoding");
    } else {
      emitSimpleError(cnxIt, http::StatusCodeBadRequest, "Transfer-Encoding must end with chunked");
    }
    return false;
  }
  if (request.headerValue(http::ContentLength)) {
    emitSimpleError(cnxIt, http::StatusCodeBadRequest, "Content-Length and Transfer-Encoding cannot be used together");
    return false;
  }
  return true;
}

void Http1Pipeline::sendResponse(ConnectionIt cnxIt, HttpResponse&& resp, const Router::RoutingResult& routingResult,
                                 bool streaming, bool close) {
  _pCtx->requestPipeline().applyResponseMiddleware(_pCtx->connections.connectionState(cnxIt).request, resp,
                                                   routingResult.postMiddlewareRange(), streaming);
  finalizeAndSendResponse(cnxIt, std::move(resp), routingResult.corsPolicy(), close);
}

Http1Pipeline::LoopAction Http1Pipeline::serveStreamingRequest(ConnectionIt cnxIt,
                                                               const Router::RoutingResult& routingResult) {
  static constexpr bool kStreaming = true;
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  HttpRequestView& request = state.request;

  // Its writes are written as the handler makes them, even when input follows the request (a request pipelined behind
  // it, or an empty line after its body): batched (see ConnectionIo::batchOutputOf()), they would wait for the end of
  // the handler, or for the batch limit, holding back a stream of events. The responses batched before it are written
  // with its first write.
  ctx.io.batchOutputOf(nullptr);

  // Create the protocol-specific transport backend and the protocol-agnostic writer
  Http1WriterTransport transport(ctx, cnxIt->fd(), routingResult.corsPolicy(), routingResult.postMiddlewareRange());
  HttpMessage::Options opts;
  if (ctx.config.addTrailerHeader) {
    opts.addTrailerHeader();
  }
  if (request.method() == http::Method::HEAD) {
    opts.setHeadMethod();
  }
  opts.setPrepared();

  HttpResponseWriter writer(transport, request, request.responsePossibleEncoding(), ctx.config.compression,
                            ctx.compressionState, ctx.config.globalHeaders.fullStringWithLastSep(), opts);

  bool handlerThrew = false;
  try {
    (*routingResult.streamingHandler())(request, writer);
  } catch (const std::exception& ex) {
    handlerThrew = true;
    log::error("Exception in streaming handler: {}", ex.what());
  } catch (...) {
    handlerThrew = true;
    log::error("Unknown exception in streaming handler");
  }
  if (handlerThrew) {
    if (writer.headersPending()) {
      // Nothing was sent: answer like for any handler throwing.
      sendResponse(cnxIt, request.makeResponse(http::StatusCodeInternalServerError), routingResult, kStreaming);
      return LoopAction::Continue;
    }
    // Part of the response was sent: close the connection without completing the body (no final chunk, or a short
    // Content-Length), so that the client knows that it is incomplete.
    ctx.maintenance.endRequestTimers(state);
    endRequest(state, http::StatusCodeInternalServerError);
    state.requestDrainAndClose();
    return LoopAction::Break;
  }
  if (!writer.finished()) {
    writer.end();
  }

  // The timers of the next request start with its first bytes, or right away for a request pipelined behind this one.
  ctx.maintenance.endRequestTimers(state);
  // A failed writer leaves the response incomplete (or not as declared): a server error, as for a handler throwing
  // after the head and as over HTTP/2, whatever the status sent (set by the handler or changed by the response
  // middleware).
  endRequest(state, writer.failed() ? http::StatusCodeInternalServerError : writer.status());

  // A close-delimited body (HTTP/1.0 without Content-Length) ends with the connection, announced by its head.
  // A drain or a stop that began after the head was sent, announcing a persistent connection, closes it too. So does a
  // failed writer (a compression error): the client must not take the next response for the rest of this one.
  // A close requested meanwhile (a write error, the output limit...) made the transport fail the writer.
  assert(!state.isAnyCloseRequested() || writer.failed());
  if (transport.closeAnnounced() || writer.failed() || !ctx.lifecycle.isRunning()) {
    state.requestDrainAndClose();
    return LoopAction::Break;
  }
  return LoopAction::Continue;
}

bool Http1Pipeline::maybeDecompressRequestBody(ConnectionIt cnxIt, bool usePerConnectionBodyStorage) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  HttpRequestView& request = state.request;

  RawChars& decompressedBuffer =
      usePerConnectionBodyStorage ? state.bodyAndTrailersBuffer : ctx.sharedBuffers.decompressedBody;

  const auto res = HttpCodec::MaybeDecompressRequestBody(ctx.decompressionState, ctx.config.decompression, request,
                                                         decompressedBuffer, ctx.sharedBuffers.buf);

  if (res.message != nullptr) {
    emitSimpleError(cnxIt, res.status, res.message);
    return false;
  }

  return true;
}

bool Http1Pipeline::isKeepAlive(const HttpRequestView& request) const {
  const ServerContext& ctx = *_pCtx;
  return ctx.config.enableKeepAlive && request._pConnectionInfo->requestsServed < ctx.config.maxRequestsPerConnection &&
         ctx.lifecycle.isRunning() && request.clientKeepsAliveForHttp1();
}

void Http1Pipeline::endRequest(ConnectionState& state, http::StatusCode status) {
  if (_pCtx->callbacks.metrics || _pCtx->accessLog) {
    _pCtx->emitRequestMetrics(state.request, status);
  }
  state.endHttp1Request(status);
}

bool Http1Pipeline::rejectIncompleteHead(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  const ConnectionState& state = ctx.connections.connectionState(cnxIt);
  // The reading stops while the output waits for the socket (see processRequests()): the requests read behind it, left
  // unparsed, are never taken for an incomplete head, and the error response does not queue behind another one.
  assert(!state.hasPendingOutputOrFile());
  if (!state.protocolHandler && state.parsingHeaders && state.inBuffer.size() > ctx.config.maxHeaderBytes) {
    // Safety cap: prevent unbounded buffer growth while headers are still being received. Checked after the input
    // processing so that a single read delivering headers + body together does not falsely trigger: initTrySetHead
    // clears parsingHeaders once the request head is parsed. A head received in part is parsed at each read, which
    // rejects it once over the limit (telling 414 from 431, see HttpRequestView::initTrySetHead()): only empty lines
    // waiting for a request line, which are not parsed, can exceed it here.
    assert(LeadingEmptyLinesSize(state.inBuffer) == kWaitForRequestLine);
    emitSimpleError(cnxIt, http::StatusCodeRequestHeaderFieldsTooLarge, {});
    return true;
  }

  // Header read timeout enforcement: if headers of current pending request are not complete yet
  // (heuristic: no full request parsed and buffer not empty) and duration exceeded -> close.
  if (state.parsingHeaders && ctx.connections.now > DeadlineAfter(state.headerStartTp, ctx.config.headerReadTimeout)) {
    emitSimpleError(cnxIt, http::StatusCodeRequestTimeout, {});
    return true;
  }
  return false;
}

void Http1Pipeline::emitSimpleError(ConnectionIt cnxIt, http::StatusCode statusCode, std::string_view body) {
  ServerContext& ctx = *_pCtx;
  // The response to a HEAD request has no content (RFC 9110 §9.3.2). The method of a request whose request line is not
  // parsed yet is the one of the previous request, if any: the errors answering such a request have no body anyway.
  const bool isHeadMethod = ctx.connections.connectionState(cnxIt).request.method() == http::Method::HEAD;
  ctx.io.queueData(cnxIt, HttpMessageData(BuildSimpleError(statusCode, ctx.config.globalHeaders, body,
                                                           ctx.dateHeader.current(), isHeadMethod)));

  if (ctx.callbacks.parserErr) {
    // Swallow exceptions from user callback to avoid destabilizing the server
    try {
      ctx.callbacks.parserErr(statusCode);
    } catch (const std::exception& ex) {
      log::error("Exception raised in user callback: {}", ex.what());
    } catch (...) {
      log::error("Unknown exception raised in user callback");
    }
  }

  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  const bool headParsed = !state.parsingHeaders;

  // Answered: its header or body read timeout must not close the connection before the error response, queued behind
  // the output waiting for the socket, is written (keepAliveTimeout bounds that wait, see
  // ConnectionMaintenance::closeExpiredKeepAliveConnections()).
  ctx.maintenance.stopHeaderReadTimer(state);
  ctx.maintenance.endRequestTimers(state);
  state.requestDrainAndClose();
  if (!headParsed) {
    // Not recorded: the request still holds the previous one.
    state.endHttp1Request(statusCode);
    return;
  }
  if (state.pendingRequest.headParseState == HttpRequestView::HeadParseState::WaitingForBody) {
    // Timed out between two reads of its body: its head may have moved since it was parsed.
    state.request.resumeHeadWaitingForBody(state.inBuffer);
  }
  endRequest(state, statusCode);
}

void Http1Pipeline::emitHttpsRedirect(ConnectionIt cnxIt) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  HttpRequestView& request = state.request;

  // Build the absolute https:// target into a scratch buffer, re-encoding the (decoded) path and query so the
  // result is always a valid URL / header value. HttpResponse::location() copies it out, so the scratch buffer
  // can be reused freely afterwards.
  RawChars& urlBuf = ctx.sharedBuffers.buf;
  if (!http::BuildHttpsRedirectUrl(urlBuf, request, ctx.config.httpsRedirect.targetPort)) {
    // No (or empty) Host header: an absolute https URL cannot be constructed.
    emitSimpleError(cnxIt, http::StatusCodeBadRequest, "Missing Host header for HTTPS redirect");
    return;
  }

  const http::StatusCode statusCode = ctx.config.httpsRedirect.statusCode;
  HttpResponse resp(statusCode);
  resp.location(urlBuf);

  ctx.maintenance.endRequestTimers(state);

  // Force connection close: the redirected client reconnects over TLS, and closing avoids any
  // request-body framing concerns since the body is intentionally not consumed.
  HttpResponse::Options opts;
  opts.setClose();
  if (request.method() == http::Method::HEAD) {
    opts.setHeadMethod();
  }

  ctx.io.queueData(cnxIt, resp.finalizeForHttp1(ctx.dateHeader.current(), request.version(), opts,
                                                &ctx.config.globalHeaders, ctx.config.minCapturedBodySize));

  state.requestDrainAndClose();
  endRequest(state, statusCode);
}

bool Http1Pipeline::handleExpectHeader(ConnectionIt cnxIt, std::string_view expectHeader, const CorsPolicy* pCorsPolicy,
                                       bool& found100Continue) {
  const HttpRequestView& request = _pCtx->connections.connectionState(cnxIt).request;
  // Parse comma-separated tokens (trim OWS). Case-insensitive comparison for 100-continue.
  for (std::size_t pos = 0; pos < expectHeader.size();) {
    const auto commaPos = expectHeader.find(',', pos);
    const auto tokenEnd = (commaPos == std::string_view::npos) ? expectHeader.size() : commaPos;

    const auto token = TrimOws(expectHeader.substr(pos, tokenEnd - pos));
    pos = (commaPos == std::string_view::npos) ? expectHeader.size() : commaPos + 1;

    if (token.empty()) {
      continue;
    }
    if (CaseInsensitiveEqual(token, http::h100_continue)) {
      // The 100 Continue is sent by the body decoding. An HTTP/1.0 client cannot receive a 1xx response (RFC 9110
      // §15.2): its 100-continue expectation is ignored (§10.1.1).
      found100Continue = request.version() == http::HTTP_1_1;
      continue;
    }
    if (handleCustomExpectationToken(cnxIt, token, pCorsPolicy)) {
      return true;
    }
  }
  return false;
}

bool Http1Pipeline::handleCustomExpectationToken(ConnectionIt cnxIt, std::string_view token,
                                                 const CorsPolicy* pCorsPolicy) {
  ServerContext& ctx = *_pCtx;
  if (!ctx.callbacks.expectation) {
    // No handler and not 100-continue -> RFC says respond 417
    emitSimpleError(cnxIt, http::StatusCodeExpectationFailed, {});
    return true;
  }
  HttpRequestView& request = ctx.connections.connectionState(cnxIt).request;
  try {
    ExpectationResult expectationResult = ctx.callbacks.expectation(request, token);
    switch (expectationResult.kind) {
      case ExpectationResultKind::Reject:
        emitSimpleError(cnxIt, http::StatusCodeExpectationFailed, {});
        return true;
      case ExpectationResultKind::Interim:
        return !emitInterimResponse(cnxIt, expectationResult.interimStatus);
      case ExpectationResultKind::FinalResponse:
        // Send the provided final response immediately and skip body processing. The client may send the body that
        // the request announces anyway (it is not required to wait for the response), which could not be told apart
        // from the next request: the connection then closes after the response.
        finalizeAndSendResponse(cnxIt, std::move(expectationResult.finalResponse), pCorsPolicy,
                                request.hasHeader(http::TransferEncoding) || !request._body.empty());
        return true;
      default:
        assert(expectationResult.kind == ExpectationResultKind::Continue);
        return false;
    }
  } catch (const std::exception& ex) {
    log::error("Exception in ExpectationHandler: {}", ex.what());
    emitSimpleError(cnxIt, http::StatusCodeInternalServerError, {});
    return true;
  } catch (...) {
    log::error("Unknown exception in ExpectationHandler");
    emitSimpleError(cnxIt, http::StatusCodeInternalServerError, {});
    return true;
  }
}

bool Http1Pipeline::emitInterimResponse(ConnectionIt cnxIt, http::StatusCode status) {
  // Validate that the handler returned an informational 1xx status. 101 Switching Protocols is not an interim
  // response: the connection would no longer speak HTTP/1.1 after it (RFC 9110 §15.2.2).
  if (status < http::StatusCodeContinue || status >= http::StatusCodeOK ||
      status == http::StatusCodeSwitchingProtocols) {
    emitSimpleError(cnxIt, http::StatusCodeInternalServerError, "Invalid interim status (must be 1xx other than 101)");
    return false;
  }
  ServerContext& ctx = *_pCtx;
  // An HTTP/1.0 client cannot receive a 1xx response (RFC 9110 §15.2): the request goes on without it.
  if (ctx.connections.connectionState(cnxIt).request.version() == http::HTTP_1_0) {
    return true;
  }

  if (status == http::StatusCodeContinue) {
    queue100Continue(cnxIt);
    return true;
  }
  if (status == http::StatusCodeProcessing) {
    ctx.io.queueData(cnxIt, HttpMessageData(RawChars{http::HTTP11_102_PROCESSING}));
    return true;
  }
  // The reason phrase is optional, not the space before it (RFC 9112 §4).
  static constexpr std::string_view kEmptyReasonDoubleCRLF = " \r\n\r\n";

  RawChars buf(http::HTTP11SPSv.size() + http::StatusCodeLen + kEmptyReasonDoubleCRLF.size());

  char* pData = AppendFixed<http::HTTP11SPSv>(buf.data());
  pData = writeStatusCode(pData, status);
  pData = AppendFixed<kEmptyReasonDoubleCRLF>(pData);

  buf.setEnd(pData);

  ctx.io.queueData(cnxIt, HttpMessageData(std::move(buf)));
  return true;
}

Http1Pipeline::LoopAction Http1Pipeline::processSpecialMethods(ConnectionIt& cnxIt, std::size_t requestEnd,
                                                               const CorsPolicy* pCorsPolicy, bool bodyReady) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  HttpRequestView& request = state.request;

  // CONNECT requires protocol-specific handling (TCP tunnel setup)
  if (request.method() == http::Method::CONNECT) {
    return TunnelManager::Of(ctx).startHttp1Tunnel(cnxIt, requestEnd);
  }

  // Handle OPTIONS and TRACE via shared protocol-agnostic code
  if (request.method() == http::Method::OPTIONS || request.method() == http::Method::TRACE) {
    const SpecialMethodConfig config{
        .tracePolicy = ctx.config.traceMethodPolicy,
        .isTls = !request.tlsVersion().empty(),
    };

    // A TRACE request echoes the copy of its head made before its parsing (see readHead()).
    std::string_view traceEcho;
    if (request.method() == http::Method::TRACE && config.traceEnabled()) {
      // A client must not send content in a TRACE request (RFC 9110 §9.3.8). Without, the request is served right after
      // its head is parsed, and has no chunked body whose trailers would overwrite the copy of its head: no other
      // request, TRACE or chunked, was served meanwhile.
      if (request.hasHeader(http::TransferEncoding) || !request._body.empty()) {
        emitSimpleError(cnxIt, http::StatusCodeBadRequest, "TRACE request with content");
        return LoopAction::Break;
      }
      traceEcho = ctx.sharedBuffers.trailersOrTraceEcho;
    }

    HttpResponse result = ProcessSpecialMethods(request, ctx.router, config, pCorsPolicy, traceEcho);
    if (!result.empty()) {
      finalizeAndSendResponse(cnxIt, std::move(result), pCorsPolicy, CloseIfBodyPending(bodyReady));
      return LoopAction::Continue;
    }
    // Not handled (e.g., not a preflight), fall through to normal processing
  }

  return LoopAction::Nothing;
}

void Http1Pipeline::finalizeAndSendResponse(ConnectionIt cnxIt, HttpResponse&& resp, const CorsPolicy* pCorsPolicy,
                                            bool close) {
  ServerContext& ctx = *_pCtx;
  ConnectionState& state = ctx.connections.connectionState(cnxIt);
  HttpRequestView& request = state.request;
  if (pCorsPolicy != nullptr) {
    (void)pCorsPolicy->applyToResponse(request, resp);
  }

  // The timers of the next request start with its first bytes, or right away for a request pipelined behind this one.
  ctx.maintenance.endRequestTimers(state);

  request.prefinalizeHttpResponse(resp, ctx.telemetry);

  const bool keepAlive = !close && isKeepAlive(request);

  const auto respStatusCode = resp.status();

  HttpResponse::Options opts;

  if (!keepAlive) {
    opts.setClose();
  }
  if (ctx.config.addTrailerHeader) {
    opts.addTrailerHeader();
  }
  if (request.method() == http::Method::HEAD) {
    opts.setHeadMethod();
  }

  ctx.io.queueData(cnxIt, resp.finalizeForHttp1(ctx.dateHeader.current(), request.version(), opts,
                                                &ctx.config.globalHeaders, ctx.config.minCapturedBodySize));

  if (!keepAlive) {
    // Always request drain+close for non-keep-alive connections. The actual close only triggers once the output is
    // written (checked by canCloseConnectionForDrain), so it is safe to call this before a large response finishes
    // flushing.
    state.requestDrainAndClose();
  }
  // End the span after response is finalized
  endRequest(state, respStatusCode);
}

}  // namespace aeronet::internal
