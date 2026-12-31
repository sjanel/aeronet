#include "aeronet/http2-protocol-handler.hpp"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ratio>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/chunk-buffer-pool.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/connect-target.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-dispatch.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-error-code-name.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg-strings.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/https-redirect.hpp"
#include "aeronet/internal/connection-maintenance.hpp"
#include "aeronet/internal/http-response-access.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/metric-label.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/object-pool.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/reserved-headers.hpp"
#include "aeronet/router.hpp"
#include "aeronet/safe-cast.hpp"
#include "aeronet/simple-charconv.hpp"
#include "aeronet/small-vector.hpp"
#include "aeronet/supported-accept-encoding.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/tchars.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/tunnel-bridge.hpp"
#include "aeronet/uri-host.hpp"
#include "http2-writer-transport.hpp"
#include "tunnel-manager.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <coroutine>

#include "aeronet/request-task.hpp"
#endif

namespace aeronet::http2 {

// ============================
// Http2ProtocolHandler
// ============================

Http2ProtocolHandler::Http2ProtocolHandler(::aeronet::internal::ServerContext& ctx,
                                           ::aeronet::ConnectionState& connectionState, NativeHandle fd,
                                           std::unique_ptr<ITunnelBridge> tunnelBridge)
    : _connection(ctx.config.http2, true, &ctx.telemetry, &ctx.http2DecodedHeaders),
      _pCtx(&ctx),
      _pConnectionState(&connectionState),
      _tunnelBridge(std::move(tunnelBridge)),
      _fd(fd) {
  setupCallbacks();
}

Http2ProtocolHandler::~Http2ProtocolHandler() = default;

Http2ProtocolHandler::Http2ProtocolHandler(Http2ProtocolHandler&&) noexcept = default;
Http2ProtocolHandler& Http2ProtocolHandler::operator=(Http2ProtocolHandler&&) noexcept = default;

ProtocolProcessResult Http2ProtocolHandler::processInput(std::span<const std::byte> data) {
  Http2Connection::ProcessResult result = _connection.processInput(data, _pCtx->config.maxOutboundBufferBytes);

  // If the client granted more flow control (WINDOW_UPDATE), try to continue any pending sends.
  // Only do this when we don't already have pending output to avoid unbounded buffering.
  if (!_pendingSends.empty() && !_connection.hasPendingOutput()) {
    flushPendingSends();
    if (result.action == Http2Connection::ProcessResult::Action::Continue && _connection.hasPendingOutput()) {
      result.action = Http2Connection::ProcessResult::Action::OutputReady;
    }
  }

  ProtocolProcessResult output;
  output.bytesConsumed = result.bytesConsumed;

  switch (result.action) {
    case Http2Connection::ProcessResult::Action::Continue:
      output.action = ProtocolProcessResult::Action::Continue;
      break;
    case Http2Connection::ProcessResult::Action::OutputReady:
      output.action = ProtocolProcessResult::Action::ResponseReady;
      break;
    case Http2Connection::ProcessResult::Action::Error:
      output.action = ProtocolProcessResult::Action::CloseImmediate;
      // A connection error caused by the input of the peer: not logged above debug level, as any client can cause it.
      log::debug("HTTP/2 protocol error: {} ({})", ErrorCodeName(result.errorCode),
                 ConvertProcessResultErrorMsgToSv(result.errorMsg));
      // Its GOAWAY is the last frame: the streams end here, before its write could resume their pending sends.
      onTransportClosing();
      break;
    case Http2Connection::ProcessResult::Action::GoAway:
      if (result.errorCode != ErrorCode::NoError || goAwayCompleted()) {
        output.action = ProtocolProcessResult::Action::Close;
      } else {
        output.action = _connection.hasPendingOutput() ? ProtocolProcessResult::Action::ResponseReady
                                                       : ProtocolProcessResult::Action::Continue;
      }
      break;
    default:
      assert(result.action == Http2Connection::ProcessResult::Action::Closed);
      output.action = ProtocolProcessResult::Action::Close;
      break;
  }

  if (_connection.hasTimeoutToStart()) [[unlikely]] {
    // From now: a handler may have blocked since the start of the event loop iteration.
    _connection.startTimeouts(std::chrono::steady_clock::now());
    _pCtx->maintenance.bringDeadlineForward(*_pConnectionState, _fd, _connection.nextTimeout(lastActivity()));
  }

  return output;
}

void Http2ProtocolHandler::onHeadersDecoded(uint32_t streamId, DecodedHeaders& decodedHeaders, bool endStream) {
  // The ids of the streams that a client opens increase (RFC 9113 §5.1.1, checked by the connection).
  if (streamId <= _lastRequestStreamId) [[unlikely]] {
    // A second HEADERS block on a stream that already has one carries request trailers (RFC 9113 §8.1).
    onTrailersReceived(streamId, decodedHeaders, endStream);
    return;
  }
  _lastRequestStreamId = streamId;

  const auto isOutboundAtLimit = [this] { return retainedOutboundBytes() >= _pCtx->config.maxOutboundBufferBytes; };
  const bool outboundAtLimit = isOutboundAtLimit() && (!writePostponedOutput() || isOutboundAtLimit());
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // A stream closed while its deferred work runs frees its slot in the connection, but its thread, its coroutine frame
  // and its request live until the work completes: without this, opening then resetting streams would not be bounded.
  const bool asyncTasksAtLimit =
      _connection.activeStreamCount() + _orphanedAsyncTasks.size() > _connection.localSettings().maxConcurrentStreams;
  if (outboundAtLimit || asyncTasksAtLimit) [[unlikely]] {
#else
  if (outboundAtLimit) [[unlikely]] {
#endif
    refuseOverloadedStream(streamId);
    return;
  }

  // Most requests are answered before this function returns: only the ones that wait for something join _streams.
  StreamRequestPtr request = _pCtx->http2Requests.acquire(_pCtx->config.http2.maxRecycledRequests);
  StreamRequest& streamReq = *request;
  HttpRequestView& req = streamReq.request;

  req.init(_pCtx->config, _pCtx->compressionState, nullptr, *_pConnectionState);
  req._addTrailerHeader = false;  // no trailer header in HTTP/2
  req._streamId = streamId;
  req._version = http::HTTP_2_0;
  // Event loop time of the read that delivered these headers (as for HTTP/1): no clock read per stream.
  req._reqStart = _pConnectionState->lastActivity;

  // RFC 9113 §8.3: request pseudo-headers are context-specific, unique (enforced while decoding), and mandatory
  // according to the request form. :authority is optional for ordinary requests because a target URI can legitimately
  // have no authority component; CONNECT is the exception and requires it instead of :scheme/:path.
  const std::string_view methodValue = decodedHeaders.pseudoHeader(PseudoHeader::Method);
  const http::Method parsedMethod = http::ParseMethodStr(methodValue);
  const std::string_view schemeValue = decodedHeaders.pseudoHeader(PseudoHeader::Scheme);
  const std::string_view authorityValue = decodedHeaders.pseudoHeader(PseudoHeader::Authority);
  const std::string_view pathValue = decodedHeaders.pseudoHeader(PseudoHeader::Path);
  const bool isConnect = parsedMethod == http::Method::CONNECT;

  // uint32_t masks: the bitwise operators promote uint8_t operands to (signed) int.
  static constexpr uint32_t kMethodBit = DecodedHeaders::PseudoHeaderBit(PseudoHeader::Method);
  static constexpr uint32_t kAuthorityBit = DecodedHeaders::PseudoHeaderBit(PseudoHeader::Authority);
  static constexpr uint32_t kOrdinaryRequiredMask = kMethodBit | DecodedHeaders::PseudoHeaderBit(PseudoHeader::Scheme) |
                                                    DecodedHeaders::PseudoHeaderBit(PseudoHeader::Path);
  static constexpr uint32_t kConnectRequiredMask = kMethodBit | kAuthorityBit;
  // A mask comparison and emptiness checks accept the valid requests; rejectInvalidPseudoHeaders() finds what is wrong
  // with the others.
  const bool validPseudoHeaders =
      parsedMethod != http::kMethodInvalid &&
      (isConnect ? (decodedHeaders.pseudoHeadersMask == kConnectRequiredMask && !authorityValue.empty())
                 : ((decodedHeaders.pseudoHeadersMask & ~kAuthorityBit) == kOrdinaryRequiredMask &&
                    !schemeValue.empty() && !pathValue.empty() &&
                    (!decodedHeaders.hasPseudoHeader(PseudoHeader::Authority) || !authorityValue.empty())));
  if (!validPseudoHeaders) [[unlikely]] {
    rejectInvalidPseudoHeaders(request, decodedHeaders, parsedMethod);
    return;
  }

  // The request takes the decoded headers and their bytes over, without copying them: the decoder is given the
  // (empty) map and storage of the request instead, which keep the capacity of the previous requests.
  req._headers.swap(decodedHeaders.headers);
  streamReq.storage.swap(decodedHeaders.storage);

  req._method = parsedMethod;
  req._headSpanSize = decodedHeaders.namesAndValuesSize;
  req._pAuthority = authorityValue.data();
  req._authorityLength = SafeCast<decltype(req._authorityLength)>(authorityValue.size());
  req._pScheme = schemeValue.data();
  req._schemeLength = SafeCast<decltype(req._schemeLength)>(schemeValue.size());

  if (!validateRequestTargetAndHost(request, pathValue, decodedHeaders.field(RecordedField::Host))) [[unlikely]] {
    return;
  }

  // RFC 9113 §8.1.1: a request is malformed when its content-length is not a number, or differs from the sum of the
  // lengths of its DATA frames, checked as they arrive (none follow END_STREAM). CONNECT has no content: its DATA
  // frames carry the tunneled bytes.
  DeclaredBody declaredBody;
  if (!isConnect && decodedHeaders.hasField(RecordedField::ContentLength) &&
      !parseDeclaredContentLength(req, decodedHeaders.field(RecordedField::ContentLength), endStream, declaredBody))
      [[unlikely]] {
    recycleRequest(request);
    return;
  }

  // Create trace span for HTTP/2 request (mirrors HTTP/1 span from initTrySetHead)
  req._traceSpan = _pCtx->telemetry.createSpan("http.request");
  if (req._traceSpan) {
    req._traceSpan->setAttribute("http.method", http::MethodToStr(req._method));
    req._traceSpan->setAttribute("http.target", req.path());
    req._traceSpan->setAttribute("http.scheme", req.scheme());
    req._traceSpan->setAttribute("http.host", req.authority());
  }

  // Automatic HTTP -> HTTPS redirect of the requests of a plaintext listener (h2c), as for HTTP/1.1.
  if (_pCtx->config.httpsRedirect.enabled()) {
    answerHttpsRedirect(request);
    return;
  }

  const auto [encoding, reject] =
      _pCtx->compressionState.selector.negotiateAcceptEncoding(decodedHeaders.field(RecordedField::AcceptEncoding));
  // If the client explicitly forbids identity (identity;q=0) and we have no acceptable
  // alternative encodings to offer, emit a 406 per RFC 9110 Section 12.5.3 guidance.
  if (reject) [[unlikely]] {
    answerInMemory(request, req.makeResponse(http::StatusCodeNotAcceptable, "No acceptable content-coding available"));
    return;
  }
  req._responsePossibleEncoding = encoding;

  // CONNECT requests must be dispatched immediately after headers regardless of endStream,
  // because CONNECT has no request body - subsequent DATA frames carry tunnel payload.
  if (endStream || isConnect) {
    dispatchRequest(request);
    return;
  }

  awaitRequestBody(request, declaredBody, decodedHeaders.hasField(RecordedField::Expect));
}

void Http2ProtocolHandler::refuseOverloadedStream(uint32_t streamId) {
  const char* metricName = "aeronet.http2.responses.rejected_outbound_limit";
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  if (retainedOutboundBytes() < _pCtx->config.maxOutboundBufferBytes) {
    assert(_connection.activeStreamCount() + _orphanedAsyncTasks.size() >
           _connection.localSettings().maxConcurrentStreams);
    log::debug("Rejecting HTTP/2 stream {}: {} async task(s) of closed streams still running", streamId,
               _orphanedAsyncTasks.size());
    metricName = "aeronet.http2.streams.rejected_orphaned_async_tasks";
  } else
#endif
  {
    log::debug("Rejecting HTTP/2 stream {} at connection outbound high-water mark: retained={} limit={}", streamId,
               retainedOutboundBytes(), _pCtx->config.maxOutboundBufferBytes);
  }
  _connection.sendRstStream(streamId, ErrorCode::RefusedStream);
  _pCtx->telemetry.counterAdd(metricName);
}

void Http2ProtocolHandler::rejectInvalidPseudoHeaders(StreamRequestPtr& request, const DecodedHeaders& decodedHeaders,
                                                      http::Method parsedMethod) {
  const std::string_view malformedReason = [&decodedHeaders, parsedMethod] -> std::string_view {
    for (std::size_t pseudoHeaderIdx = 0; pseudoHeaderIdx < std::size(kPseudoHeaderNames); ++pseudoHeaderIdx) {
      const PseudoHeader pseudoHeader = static_cast<PseudoHeader>(pseudoHeaderIdx);
      if (decodedHeaders.hasPseudoHeader(pseudoHeader) && decodedHeaders.pseudoHeader(pseudoHeader).empty()) {
        // There is no possible valid HTTP/2 request with an empty pseudo-header field value, so this is a protocol
        // error.
        return "empty pseudo-header field value";
      }
    }
    if (decodedHeaders.hasPseudoHeader(PseudoHeader::Status) ||
        decodedHeaders.hasPseudoHeader(PseudoHeader::Protocol)) {
      return "unexpected or unsupported pseudo-header field";
    }
    if (parsedMethod == http::kMethodInvalid) {
      const std::string_view methodValue = decodedHeaders.pseudoHeader(PseudoHeader::Method);
      if (methodValue.empty()) {
        return "missing :method pseudo-header field";
      }
      if (!std::ranges::all_of(methodValue, [](char ch) { return is_tchar(ch); })) {
        return "invalid :method pseudo-header field";
      }
      return {};
    }
    if (parsedMethod == http::Method::CONNECT) {
      return "CONNECT requires :authority and forbids :scheme and :path";
    }
    return "missing or invalid :scheme or :path pseudo-header field";
  }();
  if (malformedReason.empty()) {
    // Unknown extension methods are syntactically valid but unsupported by aeronet.
    log::debug("Unknown HTTP method received: {}", decodedHeaders.pseudoHeader(PseudoHeader::Method));
    rejectInvalidHead(request, http::StatusCodeNotImplemented, "Unsupported HTTP method");
    return;
  }
  rejectMalformedRequest(request->request.streamId(), malformedReason);
  recycleRequest(request);
}

void Http2ProtocolHandler::rejectInvalidHead(StreamRequestPtr& request, http::StatusCode status,
                                             std::string_view reason) {
  HttpRequestView& req = request->request;
  Http2Stream& stream = streamOf(req);
  sendInMemoryResponse(stream, req, req.makeResponse(status, reason));
  releaseAnsweredRequest(request, stream);
}

void Http2ProtocolHandler::answerInMemory(StreamRequestPtr& request, HttpResponse&& response) {
  HttpRequestView& req = request->request;
  Http2Stream& stream = streamOf(req);
  const SendResult sent = sendInMemoryResponse(stream, req, std::move(response));
  onRequestCompleted(req, sent.status, sent.bodySize);
  releaseAnsweredRequest(request, stream);
}

bool Http2ProtocolHandler::validateRequestTargetAndHost(StreamRequestPtr& request, std::string_view pathValue,
                                                        std::string_view hostValue) {
  HttpRequestView& req = request->request;
  const bool isConnect = req._method == http::Method::CONNECT;
  if (isConnect) {
    // As over HTTP/1.1, the path of a CONNECT request is its target (it is recorded by the access log).
    req._pPath = req._pAuthority;
    req._pathLength = req._authorityLength;
  } else {
    // RFC 9113 §8.3.1: a :path starts with '/', except the '*' of OPTIONS. Another one is refused as over HTTP/1.1: the
    // middleware and the handlers check paths starting with '/', which "admin" would bypass for "/admin".
    if (pathValue.front() != '/' && (pathValue != "*" || req._method != http::Method::OPTIONS)) [[unlikely]] {
      rejectInvalidHead(request, http::StatusCodeBadRequest, "Invalid :path header - it must start with '/'");
      return false;
    }
    // Split :path at '?' to separate path from query string, mirroring HTTP/1.1 parsing. The decoder stores its value
    // in the storage now owned by the request (never in the static table), so in-place decoding is safe.
    char* pPath = const_cast<char*>(pathValue.data());
    if (!req.decodePath(pPath, pPath + pathValue.size())) [[unlikely]] {
      rejectInvalidHead(
          request, http::StatusCodeBadRequest,
          "Invalid :path header - unable to decode percent-encoded characters or path is not valid UTF-8");
      return false;
    }
  }

  // As over HTTP/1 (RFC 9112 §3.2), a request is refused when its host, from which the https redirect and the handlers
  // build URLs, is not uri-host [ ":" port ] (RFC 9110 §7.2): in its :authority (absent when empty, see above) or its
  // Host header field, which a request may send instead (RFC 9113 §8.3.1).
  const std::string_view authorityValue = req.authority();
  if (!http::IsValidHostFieldValue(authorityValue) || !http::IsValidHostFieldValue(hostValue)) [[unlikely]] {
    rejectInvalidHead(request, http::StatusCodeBadRequest, "Invalid :authority or Host header");
    return false;
  }
  // Both must name the same host (RFC 9113 §8.3.1): a handler checking one of them would otherwise trust the other.
  // Only the :authority of a CONNECT is used, by the server itself.
  if (!isConnect && !authorityValue.empty() && !hostValue.empty() &&
      !http::IsSameHostAndPort(authorityValue, hostValue, req.scheme())) [[unlikely]] {
    rejectInvalidHead(request, http::StatusCodeBadRequest, "The Host header differs from :authority");
    return false;
  }
  return true;
}

bool Http2ProtocolHandler::parseDeclaredContentLength(const HttpRequestView& req, std::string_view contentLengthValue,
                                                      bool endStream, DeclaredBody& declaredBody) {
  const char* const pContentLengthBeg = contentLengthValue.data();
  const char* const pContentLengthEnd = pContentLengthBeg + contentLengthValue.size();
  const auto [ptr, errc] = std::from_chars(pContentLengthBeg, pContentLengthEnd, declaredBody.length);
  if (errc == std::errc::result_out_of_range) {
    declaredBody.tooLarge = true;
  } else if (errc != std::errc{} || ptr != pContentLengthEnd) {
    rejectMalformedRequest(req.streamId(), "invalid content-length");
    return false;
  } else {
    declaredBody.tooLarge = exceedsBodyLimits(req, declaredBody.length);
  }
  if (endStream && (declaredBody.tooLarge || declaredBody.length != 0)) {
    rejectMalformedRequest(req.streamId(), "non-zero content-length on a request without content");
    return false;
  }
  return true;
}

void Http2ProtocolHandler::awaitRequestBody(StreamRequestPtr& request, DeclaredBody declaredBody, bool hasExpect) {
  HttpRequestView& req = request->request;
  // A declared body above the server limit is refused before it is received.
  if (declaredBody.tooLarge) {
    answerInMemory(request, req.makeResponse(http::StatusCodePayloadTooLarge));
    return;
  }
  const uint32_t streamId = req.streamId();
  // Its client may wait for 100 Continue before sending its body (RFC 9110 §10.1.1): it is sent unless the head alone
  // tells the answer, which then spares the body, as over HTTP/1.1.
  if (hasExpect && declaredBody.length != 0 && req.hasExpectContinue()) {
    const Router::RoutingResult routingResult = _pCtx->router.match(req.method(), req.path());
    const std::size_t knownBodySize =
        declaredBody.length == StreamRequest::kUnknownBodyLength ? 0 : declaredBody.length;
    if (refuseBeyondRouteLimits(request, routingResult, knownBodySize) || answerBeforeHandler(request, routingResult)) {
      return;
    }
    request->requestMiddlewareRan = true;
    [[maybe_unused]] const ErrorCode err =
        _connection.sendHeaders(streamId, http::StatusCodeContinue, HeadersView{}, /*endStream=*/false);
    assert(err == ErrorCode::NoError && "sendHeaders cannot fail for a just-opened stream");
  }
  request->declaredBodyLength = declaredBody.length;

  StreamState& state = _streams[streamId];
  state.request = std::move(request);
  state.deadline = streamIdleDeadline();
}

void Http2ProtocolHandler::onData(uint32_t streamId, std::span<const std::byte> data, bool endStream) {
  const auto it = _streams.find(streamId);
  if (it == _streams.end()) [[unlikely]] {
    log::debug("HTTP/2 DATA frame for unknown stream {}", streamId);
    return;
  }

  StreamState& state = it->second;

  // A CONNECT waiting for its target resolution or connection: keep the data until the tunnel is established. Its
  // receive window is held meanwhile (see handleConnectRequest()), which bounds this buffer by the initial stream
  // window. The end of the client side, if any, is forwarded then too (see onTunnelResolved()).
  if (state.tunnelPending) {
    state.request->bodyBuffer.append(reinterpret_cast<const char*>(data.data()), data.size());
    return;
  }

  // Check if this is a CONNECT tunnel stream - forward data to upstream.
  if (state.tunnelUpstreamFd != kInvalidHandle) {
    // A failed write closes the upstream, and the stream with it: 'state' must not be used after the write.
    const NativeHandle upstreamFd = state.tunnelUpstreamFd;
    if (!data.empty() && !_tunnelBridge->writeTunnel(upstreamFd, data)) {
      // The upstream does not keep up: no more credit for the client until it wrote these bytes.
      _connection.holdStreamRecvWindow(streamId);
    }
    if (endStream) {
      // Client closed their end of the tunnel - half-close the upstream side.
      _tunnelBridge->shutdownTunnelWrite(upstreamFd);
    }
    return;
  }

  if (!state.hasRequest()) [[unlikely]] {
    log::debug("HTTP/2 DATA frame for stream {} with no active request", streamId);
    return;
  }

  StreamRequest& streamReq = *state.request;
  RawChars& bodyBuffer = streamReq.bodyBuffer;

  // The body is bounded while it is received, by the server limit: the route limit, which cannot exceed it, is
  // checked once the request is routed.
  const std::size_t bodySize = bodyBuffer.size() + data.size();
  if (exceedsBodyLimits(streamReq.request, bodySize)) {
    StreamRequestPtr request = extractRequest(it);
    answerInMemory(request, request->request.makeResponse(http::StatusCodePayloadTooLarge));
    return;
  }
  if (bodySize > streamReq.declaredBodyLength) {
    rejectMalformedRequest(streamId, "request body longer than its content-length");
    return;
  }

  // A body received in a single frame, as most of the small ones are, is read from the input, without copying it.
  std::string_view body(reinterpret_cast<const char*>(data.data()), data.size());
  if (!data.empty() && (!endStream || !bodyBuffer.empty())) {
    if (bodyBuffer.empty() && streamReq.declaredBodyLength != StreamRequest::kUnknownBodyLength) {
      // Allocated at once, so that the next frames are appended without reallocating (and copying) the body as it
      // grows. The allocation is capped by the connection receive window: a client declaring a large body without
      // sending it allocates no more.
      bodyBuffer.reserve(std::min(streamReq.declaredBodyLength,
                                  static_cast<std::size_t>(_connection.localSettings().connectionWindowSize)));
    }
    bodyBuffer.append(body);
  }

  // When the client attached request trailers, END_STREAM rides the trailing HEADERS block instead of the
  // final DATA frame; the body is then finalized and dispatched from onTrailersReceived.
  if (endStream) {
    if (!bodyBuffer.empty()) {
      body = bodyBuffer;
    }
    finalizeRequestBodyAndDispatch(it, body);
  } else if (!data.empty()) {
    state.deadline = streamIdleDeadline();
  }
}

Http2ProtocolHandler::StreamRequestPtr Http2ProtocolHandler::extractRequest(StreamsMap::iterator it) {
  assert(it->second.hasRequest() && !it->second.pending);
  StreamRequestPtr request = std::move(it->second.request);
  _streams.erase(it);
  return request;
}

bool Http2ProtocolHandler::exceedsBodyLimits(const HttpRequestView& request, std::size_t bodySize) const {
  // The headers are only looked up for a body above the limit of the compressed size.
  return bodySize > _pCtx->config.maxBodyBytes ||
         (bodySize > _pCtx->config.decompression.maxCompressedBytes &&
          HttpCodec::WillDecompress(_pCtx->config.decompression, request.headers()));
}

void Http2ProtocolHandler::rejectMalformedRequest(uint32_t streamId, std::string_view reason) {
  log::debug("Malformed HTTP/2 request on stream {}: {}", streamId, reason);
  _connection.resetMalformedStream(streamId);
}

void Http2ProtocolHandler::finalizeRequestBodyAndDispatch(StreamsMap::iterator it, std::string_view body) {
  // A longer body was already rejected while received.
  const std::size_t declaredBodyLength = it->second.request->declaredBodyLength;
  assert(body.size() <= declaredBodyLength);
  if (declaredBodyLength != StreamRequest::kUnknownBodyLength && body.size() != declaredBodyLength) {
    rejectMalformedRequest(it->first, "request body shorter than its content-length");
    return;
  }

  // Nothing is awaited from the client anymore.
  StreamRequestPtr request = extractRequest(it);
  request->request._body = body;
  dispatchRequest(request);
}

bool Http2ProtocolHandler::decompressBody(StreamRequestPtr& request) {
  HttpRequestView& req = request->request;
  const auto res = HttpCodec::MaybeDecompressRequestBody(_pCtx->decompressionState, _pCtx->config.decompression, req,
                                                         request->bodyBuffer, _pCtx->sharedBuffers.buf);
  if (res.message == nullptr) {
    return true;
  }
  HttpResponse resp = req.makeResponse(res.status, res.message);
  if (res.status == http::StatusCodeUnsupportedMediaType) {
    // Lists the decoded codings, as the HTTP/1 error does (RFC 9110 §12.5.3).
    resp.headerAddLine(http::AcceptEncoding, internal::kSupportedAcceptEncoding);
  }
  answerInMemory(request, std::move(resp));
  return false;
}

void Http2ProtocolHandler::onTrailersReceived(uint32_t streamId, DecodedHeaders& trailers, bool endStream) {
  // A stream on which the client still sends its request is open, thus waits for it, or for the rest of its response.
  const auto it = _streams.find(streamId);
  assert(it != _streams.end());
  StreamState& state = it->second;

  // Trailers are only meaningful for a stream still aggregating a normal request. A reset closes the stream:
  // onStreamClosed() erases its entry and cleans up any tunnel.

  // A CONNECT has no content, thus no trailers: while its target is resolved, or on its established tunnel.
  if (state.tunnelPending || state.tunnelUpstreamFd != kInvalidHandle) {
    rejectMalformedRequest(streamId, "header block on a CONNECT stream");
    return;
  }

  // A trailing HEADERS block must end the stream, and cannot carry pseudo-header fields (RFC 9113 §8.1).
  if (!endStream) {
    rejectMalformedRequest(streamId, "trailers not ending the stream");
    return;
  }
  if (trailers.hasPseudoHeaders()) {
    rejectMalformedRequest(streamId, "pseudo-header field in trailers");
    return;
  }
  // The names of the decoded fields are in lower case.
  if (std::ranges::any_of(trailers.headers, [](const auto& field) {
        return http::IsForbiddenTrailerHeader(LowerAsciiKey{std::string_view(field.first)});
      })) {
    rejectMalformedRequest(streamId, "forbidden field in trailers");
    return;
  }

  // The request was released: its response is complete, the end of its body waiting for flow-control credit. Its
  // trailers are ignored, like its DATA frames.
  if (!state.hasRequest()) {
    return;
  }

  // The request takes the decoded trailers over without copying them, like its headers (see onHeadersDecoded()): their
  // map is swapped, and the blocks of their storage join the storage of the request, after the bytes of its headers.
  StreamRequest& streamReq = *state.request;
  HttpRequestView& req = streamReq.request;
  req._trailers.swap(trailers.headers);
  streamReq.storage.splice(trailers.storage);

  // Trailers count toward the request head-size budget, combined with the initial headers.
  req._headSpanSize += trailers.namesAndValuesSize;

  finalizeRequestBodyAndDispatch(it, streamReq.bodyBuffer);
}

void Http2ProtocolHandler::onStreamClosed(uint32_t streamId) {
  if (const auto it = _streams.find(streamId); it != _streams.end()) {
    if (it->second.tunnelPending) {
      // Reset before its tunnel was established: its target is no longer resolved, nor connected.
      _tunnelBridge->abandonTunnel(streamId);
    }
    // Its tunnel closes with it: at once when it failed, else once its upstream wrote the last bytes of the client.
    const auto upstreamFd = it->second.tunnelUpstreamFd;
    if (upstreamFd != kInvalidHandle) {
      it->second.tunnelUpstreamFd = kInvalidHandle;
      const Http2Stream* pStream = _connection.getStream(streamId);
      assert(pStream != nullptr);
      if (_tunnelBridge->closeTunnel(upstreamFd, pStream->errorCode() != ErrorCode::NoError)) {
        _tunnelUpstreams.erase(upstreamFd);
      }
    }
    releasePendingSend(streamId, it->second);
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    orphanAsyncTask(it->second);
#endif
    recycleRequest(it->second.request);
    _streams.erase(it);
  }

  // It may be the last stream served after the GOAWAY of the connection (see Http2Config::maxStreamsPerConnection).
  requestCloseIfGoAwayCompleted();
}

void Http2ProtocolHandler::requestCloseIfGoAwayCompleted() {
  if (goAwayCompleted()) {
    _pConnectionState->requestDrainAndClose();
  }
}

void Http2ProtocolHandler::onTransportClosing() {
  // Also the upstreams whose stream closed, which still write the last bytes of their client.
  for (const auto& [upstreamFd, streamId] : _tunnelUpstreams) {
    [[maybe_unused]] const bool closed = _tunnelBridge->closeTunnel(upstreamFd, /*streamFailed=*/true);
  }
  _tunnelUpstreams.clear();

  for (auto& [streamId, state] : _streams) {
    if (state.tunnelPending) {
      _tunnelBridge->abandonTunnel(streamId);
    }
    if (PendingStreamingSend* pPendingStreamingSend = state.streamingSend(); pPendingStreamingSend != nullptr) {
      retainSentBody(*pPendingStreamingSend);
    }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    orphanAsyncTask(state);
#endif
  }
  _streams.clear();
  _pendingSends.clear();
  _deferredOutputBytes = 0;

  // The connection reports nothing more about its streams.
  _connection.setEventSink(nullptr);
}

void Http2ProtocolHandler::onWindowUpdate(uint32_t streamId, [[maybe_unused]] uint32_t increment) {
  if (streamId == 0) {
    // Credit for every stream (a WINDOW_UPDATE of the connection, or a SETTINGS_INITIAL_WINDOW_SIZE increase): notify
    // all tunnel streams. A notification may close its tunnel (its upstream ended), erasing it from _tunnelUpstreams:
    // they are notified from a copy of their upstream fds.
    if (_tunnelUpstreams.empty()) {
      return;
    }
    SmallVector<NativeHandle, 16U> upstreamFds;
    for (const auto& entry : _tunnelUpstreams) {
      upstreamFds.push_back(entry.first);
    }
    for (const NativeHandle upstreamFd : upstreamFds) {
      if (_tunnelUpstreams.contains(upstreamFd)) {
        _tunnelBridge->onTunnelWindowUpdate(upstreamFd);
      }
    }
  } else if (!_tunnelUpstreams.empty()) {
    // Stream-level window update
    auto it = _streams.find(streamId);
    if (it != _streams.end() && it->second.tunnelUpstreamFd != kInvalidHandle) {
      _tunnelBridge->onTunnelWindowUpdate(it->second.tunnelUpstreamFd);
    }
  }
}

template <class PendingSend>
std::remove_cvref_t<PendingSend>& Http2ProtocolHandler::deferSend(uint32_t streamId, PendingSend&& pendingSend) {
  // The stream waits for nothing else: its request is answered.
  assert(!_streams.contains(streamId));
  StreamState& state = _streams[streamId];
  auto pendingWork = _pendingWorkPool.allocateAndConstructPoolPtr(std::forward<PendingSend>(pendingSend));
  _pendingSends.push_back(streamId);
  state.pending = std::move(pendingWork);
  // The rest of the response waits for the client (flow-control credit, or the reads of the output holding its first
  // frames): the stream is closed once it is sent (flushPendingSends()).
  state.deadline = streamIdleDeadline();
  state.waitsForOutput = true;
  return std::get<std::remove_cvref_t<PendingSend>>(*state.pending);
}

void Http2ProtocolHandler::releasePendingSend(uint32_t streamId, const StreamState& state) noexcept {
  if (!state.hasPendingSend()) {
    return;
  }
  const auto idIt = std::ranges::find(_pendingSends, streamId);
  assert(idIt != _pendingSends.end());
  _pendingSends.erase(idIt);
  if (PendingStreamingSend* pending = state.streamingSend(); pending != nullptr) {
    const std::size_t retained = pending->body.size() + pending->trailersData.size();
    assert(retained <= _deferredOutputBytes);
    _deferredOutputBytes -= retained;
    retainSentBody(*pending);
  }
}

void Http2ProtocolHandler::retainSentBody(PendingStreamingSend& pending) noexcept {
  const std::span<const char> sentBody(pending.body.data() - pending.sentSize, pending.sentSize);
  _connection.retainUntilWritten(std::move(pending.storage), std::as_bytes(sentBody));
}

void Http2ProtocolHandler::recycleRequest(StreamRequestPtr& pRequest) {
  if (pRequest) {
    pRequest->clear();
    _pCtx->http2Requests.recycle(std::move(pRequest), _pCtx->config.http2.maxRecycledRequests);
  }
}

Http2Stream& Http2ProtocolHandler::streamOf(const HttpRequestView& request) {
  Http2Stream* pStream = _connection.getStream(request.streamId());
  assert(pStream != nullptr && "the stream of a request is known to the connection until answered");
  return *pStream;
}

void Http2ProtocolHandler::releaseAnsweredRequest(StreamRequestPtr& request, Http2Stream& stream) {
  recycleRequest(request);
  // END_STREAM was sent with the last frame of the response, unless the rest of it is deferred.
  assert(stream.canSend() == _streams.contains(stream.id()));
  if (!stream.canSend()) {
    closeAnsweredStream(stream);
  }
}

void Http2ProtocolHandler::closeAnsweredStream(Http2Stream& stream) {
  // Nothing is held for the stream anymore.
  assert(!_streams.contains(stream.id()));
  if (_connection.finalizeAnsweredStream(stream)) [[likely]] {
    // It may be the last stream served after the GOAWAY of the connection (see onStreamClosed(), not called for it).
    requestCloseIfGoAwayCompleted();
    return;
  }
  // The response is complete while the client still sends its request: ask it to stop, without error (RFC 9113 §8.1).
  assert(stream.canReceive());
  _connection.sendRstStream(stream.id(), ErrorCode::NoError);
}

std::size_t Http2ProtocolHandler::fileReadBudget(std::size_t nbFileSends) const noexcept {
  // Files are read ahead of the socket only while the output retained by the connection is under half of its limit,
  // whatever the credit granted by the client (h2load grants 1 GiB): the other streams keep room for their responses
  // (new streams are refused, and responses answered 503, at the limit). The file sends share this room, each reading
  // at least a DATA frame of the default maximum size, so that all of them progress.
  static constexpr std::size_t kMinFileRead = 16UL << 10U;  // 16 KiB
  assert(nbFileSends != 0);
  const std::size_t readAheadLimit = _pCtx->config.maxOutboundBufferBytes / 2U;
  const std::size_t retained = retainedOutboundBytes();
  const std::size_t room = retained < readAheadLimit ? readAheadLimit - retained : 0;
  return std::max(room / nbFileSends, kMinFileRead);
}

Http2ProtocolHandler::SendResult Http2ProtocolHandler::sendFileBody(Http2Stream& stream, http::StatusCode status,
                                                                    FilePayload filePayload) {
  // A file body has no trailers (HttpResponse::trailerAddLine() requires an in-memory body, and the writer refuses them
  // after file()): its last DATA frame ends the stream.
  static constexpr bool kEndStreamAfterBody = true;
  const std::size_t bodySize = filePayload.length;
  PendingFileSend fileSend{.filePayload = std::move(filePayload), .loadProgress = {}, .checkTime = {}};
  const ErrorCode err = sendPendingFileBody(stream, fileSend, kEndStreamAfterBody, fileReadBudget(1));
  if (err != ErrorCode::NoError) [[unlikely]] {
    return {err, status, bodySize - fileSend.filePayload.length};
  }
  if (fileSend.filePayload.length != 0) {
    deferSend(stream.id(), std::move(fileSend));
  }
  return {err, status, bodySize};
}

ErrorCode Http2ProtocolHandler::sendPendingFileBody(Http2Stream& stream, PendingFileSend& fileSend,
                                                    bool endStreamAfterBody, std::size_t maxBytes) {
  // Largest read of the file: its bytes are sent in as many DATA frames as needed, sharing its allocation. Reading
  // frame by frame would cost a read syscall and an allocation per 16 KiB (the default maximum frame size).
  static constexpr std::size_t kMaxReadSize = ChunkBufferPool::kBufferCapacity;
  // Smaller reads use buffers of their size, that malloc keeps.
  static constexpr std::size_t kMinPooledReadSize = kMaxReadSize / 4U;
  // Beyond this output, the reads that would leave more than half of a pooled buffer unused do as well: it would
  // otherwise retain up to 4 times the bytes that it counts.
  static constexpr std::size_t kMaxOutputForPartialBuffers = 2U * kMaxReadSize;

  // Its last DATA frame ends the stream: a file without bytes is answered by headers ending it.
  FilePayload& pending = fileSend.filePayload;
  assert(pending.length != 0);

  std::size_t nbLoadedBytes =
      fileSend.checkTime == _pCtx->connections.now ? std::min(fileSend.checkedSize, maxBytes) : 0;
  while (pending.length != 0 && maxBytes != 0) {
    const int32_t streamWin = stream.sendWindow();
    const int32_t connWin = _connection.connectionSendWindow();
    if (streamWin <= 0 || connWin <= 0) {
      break;  // wait for WINDOW_UPDATE
    }

    if (nbLoadedBytes == 0) {
      nbLoadedBytes = _pCtx->loadedFileBytes(pending, fileSend.loadProgress, maxBytes, _fd, stream.id());
      if (nbLoadedBytes == 0) {
        break;  // resumed by onFileLoaded()
      }
    }

    assert(nbLoadedBytes <= std::min(maxBytes, pending.length));

    const std::size_t windowLimit = static_cast<std::size_t>(std::min(streamWin, connWin));
    if (queueFileFrame(stream, fileSend, nbLoadedBytes, windowLimit)) {
      break;  // resumed once the output is written
    }

    const std::size_t chunkSize = std::min({windowLimit, kMaxReadSize, nbLoadedBytes});

    // All min() inputs are > 0.
    assert(chunkSize != 0 && "chunkSize cannot be 0 when all inputs are positive");

    // A small one is read directly in the output.
    const bool isInline = chunkSize <= Http2Connection::kMaxInlineDataFrameCopySize;
    RawBytes buf;
    if (chunkSize >= kMaxReadSize / 2U ||
        (chunkSize > kMinPooledReadSize && _connection.pendingOutputSize() < kMaxOutputForPartialBuffers)) {
      buf = _pCtx->sharedBuffers.chunkBuffers.acquire();
    } else if (!isInline) {
      buf = RawBytes(chunkSize);
    }
    std::byte* pData = isInline ? _connection.nextInlineDataPayload(chunkSize) : buf.data();

    const std::size_t readCount = pending.file.readAt(std::span<std::byte>(pData, chunkSize), pending.offset);
    if (readCount == 0 || readCount == File::kError) [[unlikely]] {
      log::error("HTTP/2 file payload short read at offset {}", pending.offset);
      return ErrorCode::InternalError;
    }

    const bool lastBodyChunk = (readCount >= pending.length);
    const bool endStream = lastBodyChunk && endStreamAfterBody;

    // sendData cannot fail here: the flow control windows are sufficient (chunkSize bounded by both), and the stream
    // state allows sending.
    [[maybe_unused]] ErrorCode err;
    if (isInline) {
      err = _connection.sendData(stream, std::span<const std::byte>(pData, readCount), endStream);
    } else {
      buf.setSize(readCount);
      err = _connection.sendData(stream, std::move(buf), 0UL, readCount, endStream);
    }
    assert(err == ErrorCode::NoError && "sendData failed despite valid stream and sufficient flow control");

    pending.offset += readCount;
    pending.length -= readCount;
    maxBytes -= readCount;
    nbLoadedBytes -= readCount;
    fileSend.checkedSize -= std::min(fileSend.checkedSize, readCount);
  }

  return ErrorCode::NoError;
}

bool Http2ProtocolHandler::queueFileFrame(Http2Stream& stream, PendingFileSend& fileSend, std::size_t nbLoadedBytes,
                                          std::size_t maxSize) {
  // From this size, a DATA frame costs less CPU written with sendfile() than read, then written with the next ones: the
  // smaller ones take too many system calls. Most clients keep the default maximum of 16 KiB, but not the Go ones
  // (1 MiB), reverse proxies among them.
  static constexpr std::size_t kMinFrameSize = 128UL << 10U;
  // Larger frames would delay the ones of the other streams for no gain.
  static constexpr std::size_t kMaxFrameSize = 256UL << 10U;

  FilePayload& pending = fileSend.filePayload;
  const std::size_t maxFrameSize = std::min<std::size_t>(_connection.peerSettings().maxFrameSize, kMaxFrameSize);
  const std::size_t frameSize = std::min({maxSize, nbLoadedBytes, pending.length - 1U, maxFrameSize});
  if (frameSize < kMinFrameSize || !_pConnectionState->sendsFilesWithSendfile()) {
    return false;
  }
  const auto now = _pCtx->connections.now;
  if (fileSend.checkTime != now || fileSend.checkedSize < frameSize) {
    // A file already too short is read up to its end, without zeros (see sendFileRegion()).
    std::byte lastByte;
    if (pending.file.readAt(std::span<std::byte>(&lastByte, 1U), pending.offset + nbLoadedBytes - 1U) != 1U)
        [[unlikely]] {
      return false;
    }
    fileSend.checkedSize = nbLoadedBytes;
    fileSend.checkTime = now;
  }
  _queuedFileFrames.reserve(_queuedFileFrames.size() + 1U);  // nothing throws once the frame is in the output
  _connection.sendFileFrame(stream, static_cast<uint32_t>(frameSize));
  _queuedFileFrames.push_back({
      .filePayload =
          {
              .file = std::move(pending.file),
              .offset = pending.offset,
              .length = frameSize,
          },
      .loadProgress = {},
      .loadedTime = now,
      .streamId = stream.id(),
  });
  pending.offset += frameSize;
  pending.length -= frameSize;
  fileSend.checkedSize -= frameSize;
  return true;
}

void Http2ProtocolHandler::releaseFileFrame() noexcept {
  QueuedFileFrame& frame = _queuedFileFrames.front();
  if (const auto it = _streams.find(frame.streamId); it != _streams.end()) {
    PendingFileSend* pFileSend = it->second.fileSend();
    assert(pFileSend != nullptr);
    pFileSend->filePayload.file = std::move(frame.filePayload.file);
  }
  _queuedFileFrames.erase(_queuedFileFrames.begin());
}

TransportResult Http2ProtocolHandler::sendFileRegion() {
  QueuedFileFrame& frame = _queuedFileFrames.front();
  FilePayload& filePayload = frame.filePayload;
  if (const auto now = _pCtx->connections.now; frame.loadedTime != now) {
    static constexpr bool kWereLoaded = true;
    if (_pCtx->loadedFileBytes(filePayload, frame.loadProgress, filePayload.length, _fd, frame.streamId, kWereLoaded) ==
        0) {
      return {0, TransportHint::None};  // resumed by onFileLoaded()
    }
    frame.loadedTime = now;
  }

  std::size_t offset = filePayload.offset;
  const TransportResult result = _pConnectionState->transport.sendFile(filePayload.file, offset, filePayload.length);
#ifdef AERONET_ENABLE_OPENSSL
  if (_pConnectionState->transport.isTls()) {
    _pCtx->tls.metrics().ktlsSendBytes += static_cast<std::uint64_t>(result.bytesProcessed);
  }
#endif
  // Not after a read error: zeros in place of the bytes of an unchanged file would corrupt a download that its client
  // resumes from what it received. The validators of a file that changed prevent it.
  std::byte byte;
  if (result.want != TransportHint::Error ||
      filePayload.file.readAt(std::span<std::byte>(&byte, 1U), filePayload.offset) != 0) {
    return result;
  }

  log::error("HTTP/2 file became shorter than its response, stream {} reset at offset {}", frame.streamId,
             filePayload.offset);
  _connection.fillFileFrame();
  const uint32_t streamId = frame.streamId;
  releaseFileFrame();
  // Unless the client reset it before.
  if (const auto it = _streams.find(streamId); it != _streams.end()) {
    releasePendingSend(streamId, it->second);
    _streams.erase(it);
    _connection.sendRstStream(streamId, ErrorCode::InternalError);
  }
  // Written now: no event may come to write them.
  StringViewBuffer& fragments = _pCtx->sharedBuffers.sv;
  _connection.getPendingOutputFragments(fragments);
  return _pConnectionState->transportWrite(fragments);
}

bool Http2ProtocolHandler::outputBlocksInput() const noexcept {
  // The high-water mark of processInput(): below it, the frames read are processed.
  return _connection.pendingOutputSize() >= _pCtx->config.maxOutboundBufferBytes;
}

OutputMemoryRecycler Http2ProtocolHandler::memoryRecycler() noexcept {
  const auto recycle = [](void* pContext, HttpMessageData&& memory, [[maybe_unused]] bool zerocopySent) noexcept {
    Http2ProtocolHandler& handler = *static_cast<Http2ProtocolHandler*>(pContext);
#ifdef AERONET_LINUX
    if (zerocopySent && handler._pConnectionState->hasZerocopySendsInFlight()) {
      // Never fails: the send made room for it.
      handler._pConnectionState->retainZerocopyBuffer(std::move(memory));
      return;
    }
#endif
    handler._pCtx->sharedBuffers.recycle(std::move(memory));
  };
  return {.recycle = recycle, .pContext = this};
}

bool Http2ProtocolHandler::writePostponedOutput() {
  if (!_outputBatched && !_pConnectionState->postponesServedOutput()) {
    return false;
  }
  // The pending sends resume later: they erase streams, that the caller may iterate (see onSweep()).
  _writesWithinRequest = true;
  _pCtx->io.flushOutbound(_pCtx->connections.iterator(_fd));
  _writesWithinRequest = false;
  // Nothing was queued since the resumption of the async task, if any: the response making room for itself will be.
  _completeOutputSize = std::min(_completeOutputSize, pendingOutputSize());
  return true;
}

void Http2ProtocolHandler::outputWritten(std::size_t bytesWritten, bool zerocopySent) {
  assert(bytesWritten != 0);
  _lastOutputWrite = cachedNow();
  if (_connection.outputHoldsData()) {
    _lastDataWrite = _lastOutputWrite;
  }
  const std::size_t nbFileBytes = _connection.onOutputWritten(bytesWritten, memoryRecycler(), zerocopySent);
  if (nbFileBytes != 0) {
    // A write ends with the payload of a file frame.
    FilePayload& filePayload = _queuedFileFrames.front().filePayload;
    assert(nbFileBytes <= filePayload.length);
    filePayload.offset += nbFileBytes;
    filePayload.length -= nbFileBytes;
    if (filePayload.length == 0) {
      releaseFileFrame();
    }
  }
  // A streaming handler writing the output while it runs uses its own stream, the credit of the connection and the
  // limits of its output, which the pending sends of the others would change: they resume at the end of processInput(),
  // in which it runs.
  if (!_pendingSends.empty() && !_connection.hasPendingOutput() && !_writesWithinRequest) {
    flushPendingSends();
  }
}

void Http2ProtocolHandler::onInputProcessingException() {
  if (_completeOutputSize != 0) {
    StringViewBuffer& fragments = _pCtx->sharedBuffers.sv;
    _connection.getPendingOutputFragments(fragments);
    for (std::string_view fragment : fragments) {
      fragment = fragment.substr(0, _completeOutputSize);
      const std::size_t written = _pConnectionState->transportWrite(fragment).bytesProcessed;
      _pCtx->stats.totalBytesWrittenFlush += written;
      _completeOutputSize -= written;
      if (written != fragment.size() || _completeOutputSize == 0) {
        break;
      }
    }
    _completeOutputSize = 0;
  }
  discardPendingOutput();
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // The responses still to come would follow a frame possibly cut.
  for (auto it = _streams.begin(); it != _streams.end();) {
    if (it->second.asyncTask() == nullptr) {
      ++it;
    } else {
      orphanAsyncTask(it->second);
      it = _streams.erase(it);
    }
  }
#endif
}

void Http2ProtocolHandler::discardPendingOutput() noexcept {
  _queuedFileFrames.clear();
  while (!_pendingSends.empty()) {
    // Its stream may still receive the end of its request: it stays, waiting for nothing.
    const auto it = _streams.find(_pendingSends.back());
    releasePendingSend(it->first, it->second);
    it->second.pending.reset();
    it->second.deadline = {};
  }
  // Last: it may own the bodies of these responses.
  _connection.discardPendingOutput(memoryRecycler());
}

bool Http2ProtocolHandler::onFileLoaded(uint32_t streamId, std::size_t offset) {
  if (!_queuedFileFrames.empty() && _queuedFileFrames.front().streamId == streamId &&
      _queuedFileFrames.front().loadProgress.complete(offset)) {
    // The output waited for the disk, not for the client (see onSweep()).
    _lastDataWrite = cachedNow();
    return true;
  }
  const auto it = _streams.find(streamId);
  if (it == _streams.end()) {
    return false;
  }
  PendingFileSend* pFileSend = it->second.fileSend();
  if (pFileSend == nullptr || !pFileSend->loadProgress.complete(offset)) {
    return false;
  }
  // Otherwise once its output is written (see onOutputWritten()).
  if (!_connection.hasPendingOutput()) {
    flushPendingSends();
  }
  return true;
}

bool Http2ProtocolHandler::isLoadingFile() const noexcept {
  return std::ranges::any_of(_pendingSends, [this](uint32_t streamId) {
    const PendingFileSend* pFileSend = _streams.find(streamId)->second.fileSend();
    return pFileSend != nullptr && pFileSend->loadProgress.loading != 0;
  });
}

void Http2ProtocolHandler::flushPendingSends() {
  if (_connection.connectionSendWindow() <= 0) {
    // Often the case once the output that used all the credit is written: no need to visit the streams.
    return;
  }
  // The file sends share the read-ahead room (the streaming sends counted among them, which only lowers their share).
  const std::size_t fileReadShare = fileReadBudget(_pendingSends.size());
  // Each stream sends as much as the credit left by the previous ones allows. When the credit of the connection does
  // not suffice for all of them, the flush ends at the first one that the previous ones left without enough, and the
  // next flush starts with it: each gets its turn, whatever the others could send.
  bool creditUsed = false;
  for (decltype(_pendingSends)::size_type pos = 0; pos < _pendingSends.size();) {
    const uint32_t streamId = _pendingSends[pos];
    const auto it = _streams.find(streamId);
    Http2Stream* pStream = _connection.getStream(streamId);
    // The streams closed or reset meanwhile forgot their pending send (see releasePendingSend()).
    assert(it != _streams.end() && pStream != nullptr);
    StreamState& state = it->second;
    const ResumedSend resumed = resumePendingSend(*pStream, state, fileReadShare);

    if (resumed.completed || resumed.err != ErrorCode::NoError) {
      creditUsed = creditUsed || resumed.progressed;
      // The stream waited for nothing else (see deferSend()). CONNECT tunnels never have a pending send: tunnel bytes
      // flow through injectTunnelData() → _connection.sendData() directly, bypassing the deferred-send machinery
      // entirely.
      assert(!state.hasRequest() && state.tunnelUpstreamFd == kInvalidHandle);
      _pendingSends.erase(_pendingSends.begin() + pos);
      _streams.erase(it);
      if (resumed.completed) [[likely]] {
        closeAnsweredStream(*pStream);
      } else {
        _connection.sendRstStream(streamId, resumed.err);
      }
      continue;
    }

    // A flush follows any input, a PING for instance: only the bytes sent on the stream restart its idle time, or the
    // write that just drained the output, if it held frames of the stream (a flush only starts on an empty output, so
    // such a stream waited for it until now). The stream then waits for the output again, or for credit.
    if (resumed.progressed || state.waitsForOutput) {
      state.deadline = streamIdleDeadline();
    }
    state.waitsForOutput = resumed.progressed;
    if (creditUsed && _connection.connectionSendWindow() <= 0 && pStream->sendWindow() > 0) {
      std::ranges::rotate(_pendingSends, _pendingSends.begin() + pos);
      return;
    }
    creditUsed = creditUsed || resumed.progressed;
    ++pos;
  }
}

Http2ProtocolHandler::ResumedSend Http2ProtocolHandler::resumePendingSend(Http2Stream& stream, StreamState& state,
                                                                          std::size_t maxFileBytes) {
  ResumedSend ret;
  if (_connection.connectionSendWindow() <= 0) {
    // Nothing can be sent on this stream, nor on the next ones.
    return ret;
  }
  if (PendingFileSend* pFileSend = state.fileSend(); pFileSend != nullptr) {
    // File + trailers is unreachable via the public HttpResponse API (trailerAddLine requires an in-memory body, which
    // file() clears): its last DATA frame always ends the stream.
    static constexpr bool kEndStreamAfterBody = true;
    const std::size_t lengthBefore = pFileSend->filePayload.length;
    ret.err = sendPendingFileBody(stream, *pFileSend, kEndStreamAfterBody, maxFileBytes);
    ret.progressed = pFileSend->filePayload.length != lengthBefore;
    ret.completed = pFileSend->filePayload.length == 0;
    return ret;
  }
  PendingStreamingSend& pending = *state.streamingSend();
  const std::size_t sizeBefore = pending.body.size();
  // Its trailers never wait without body: they are sent with its end.
  assert(sizeBefore != 0);
  ret.completed = sendPendingStreamingBody(stream, pending);
  ret.progressed = pending.body.size() != sizeBefore;
  return ret;
}

bool Http2ProtocolHandler::sendPendingStreamingBody(Http2Stream& stream, PendingStreamingSend& pending) {
  // Try to send buffered body data.
  while (!pending.body.empty()) {
    const int32_t streamWin = stream.sendWindow();
    const int32_t connWin = _connection.connectionSendWindow();
    if (streamWin <= 0 || connWin <= 0) {
      // Flow control still blocked - wait for WINDOW_UPDATE.
      return false;
    }

    const std::size_t remaining = pending.body.size();
    const auto chunkSize =
        std::min({remaining, static_cast<std::size_t>(streamWin), static_cast<std::size_t>(connWin)});

    // All min() inputs are positive: remaining is non-zero and both windows were checked above.
    assert(chunkSize != 0 && "chunkSize cannot be 0 when all inputs are positive");

    const bool lastBodyChunk = chunkSize == remaining;
    const bool endStream = lastBodyChunk && pending.trailersData.empty();

    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
    const auto chunk = std::as_bytes(std::span<const char>(pending.body.data(), chunkSize));
    // The DATA frames of the last chunk take over the storage (the body bytes do not move). The previous ones only
    // refer to their chunk: they are written before the next flush of the pending sends, or take the storage over if
    // the stream ends meanwhile (see retainSentBody()).
    [[maybe_unused]] const ErrorCode err =
        _connection.sendData(stream, lastBodyChunk ? std::move(pending.storage) : HttpMessageData{}, chunk, endStream);
    pending.body.remove_prefix(chunkSize);
    pending.sentSize += chunkSize;
    assert(chunkSize <= _deferredOutputBytes);
    _deferredOutputBytes -= chunkSize;
    // sendData cannot fail: stream is valid and chunkSize is bounded by both flow-control windows.
    assert(err == ErrorCode::NoError && "sendData failed despite valid stream and sufficient flow control");
  }

  // Body fully sent. Send trailers if present.
  if (!pending.trailersData.empty()) {
    const std::size_t trailersSize = pending.trailersData.size();
    HeadersView tv(std::string_view{pending.trailersData.data(), pending.trailersData.size()});
    // sendHeaders cannot fail: DATA was just sent on the stream.
    [[maybe_unused]] const ErrorCode sendErr =
        _connection.sendHeaders(stream, http::StatusCode{}, tv, /*endStream=*/true);
    assert(sendErr == ErrorCode::NoError && "sendHeaders failed for trailers on a valid stream");
    assert(trailersSize <= _deferredOutputBytes);
    _deferredOutputBytes -= trailersSize;
  }
  return true;
}

void Http2ProtocolHandler::handleStreamingRequest(StreamRequestPtr& request,
                                                  const Router::RoutingResult& routingResult) {
  static constexpr bool kStreaming = true;
  HttpRequestView& req = request->request;
  Http2Stream& stream = streamOf(req);
  const uint32_t streamId = stream.id();

  // Create H2 transport and writer
  const RequestPipeline requestPipeline = _pCtx->requestPipeline();
  Http2WriterTransport transport(*_pCtx, _fd, _connection, stream, requestPipeline, routingResult,
                                 _deferredOutputBytes);

  // Negotiate compression has been done in onHeadersDecoded.
  HttpResponseWriter writer(transport, req, _pCtx->config, _pCtx->compressionState);

  _writesWithinRequest = true;
  const bool completed = RequestPipeline::CallStreamingHandler(req, routingResult, writer);
  _writesWithinRequest = false;
  if (transport.sendInterrupted()) [[unlikely]] {
    // Fails the connection (see ProtocolDispatch::processSpecialProtocolHandler()): it cannot be answered, nor reset.
    throw std::runtime_error("HTTP/2 frame of a streamed response interrupted by an exception");
  }
  if (!completed) {
    if (writer.headersPending()) {
      // Nothing was sent: answer like for any handler throwing.
      HttpResponse response = req.makeResponse(http::StatusCodeInternalServerError);
      requestPipeline.applyResponseMiddleware(req, response, routingResult.postMiddlewareRange(), kStreaming);
      finalizeAndSendResponse(request, std::move(response), routingResult.corsPolicy());
      return;
    }
    // Part of the response was sent.
    resetIncompleteStreamingResponse(request, ErrorCode::InternalError, transport.sentBodySize());
    return;
  }

  if (transport.overflowed()) {
    log::warn("HTTP/2 streaming response exceeded pending-output limit on stream {}", streamId);
    _pCtx->telemetry.counterAdd("aeronet.http2.responses.rejected_outbound_limit");
    resetIncompleteStreamingResponse(request, ErrorCode::EnhanceYourCalm, transport.sentBodySize());
    return;
  }
  if (writer.failed()) {
    // A compression or send error, a body not matching its declared length: as when the handler throws after the head.
    resetIncompleteStreamingResponse(request, ErrorCode::InternalError, transport.sentBodySize());
    return;
  }

  // Transfer any pending data from the transport to the stream's deferred-send state.
  std::size_t bodySize = transport.sentBodySize();
  if (transport.hasPendingFile()) {
    const SendResult sent = sendFileBody(stream, writer.status(), transport.extractPendingFile());
    if (sent.err != ErrorCode::NoError) [[unlikely]] {
      // The file failed at its start, as for a buffered response.
      resetIncompleteStreamingResponse(request, sent.err, sent.bodySize);
      return;
    }
    bodySize = sent.bodySize;
  } else if (transport.hasPendingData()) {
    RawChars pendingBuffer = transport.extractPendingBuffer();
    // Moving the buffer below does not move its bytes.
    const std::string_view pendingBody = pendingBuffer;
    RawChars pendingTrailers = transport.extractPendingTrailers();
    const std::size_t deferredSize = pendingBody.size() + pendingTrailers.size();
    bodySize += pendingBody.size();
    deferSend(streamId, PendingStreamingSend{
                            .storage = HttpMessageData(std::move(pendingBuffer)),
                            .body = pendingBody,
                            .trailersData = std::move(pendingTrailers),
                        });
    _deferredOutputBytes += deferredSize;
  }

  // The status sent, set by the handler or changed by the response middleware.
  onRequestCompleted(req, writer.status(), bodySize);
  releaseAnsweredRequest(request, stream);
}

void Http2ProtocolHandler::resetIncompleteStreamingResponse(StreamRequestPtr& request, ErrorCode errorCode,
                                                            std::size_t sentBodySize) {
  const uint32_t streamId = request->request.streamId();
  // Recorded as a server error whatever its head, like a buffered response failing to be sent.
  onRequestCompleted(request->request, http::StatusCodeInternalServerError, sentBodySize);
  recycleRequest(request);
  _connection.sendRstStream(streamId, errorCode);
}

void Http2ProtocolHandler::dispatchRequest(StreamRequestPtr& request) {
  HttpRequestView& req = request->request;

  // CONNECT requests establish a per-stream TCP tunnel (RFC 7540 §8.3).
  // Handle separately from normal request/response dispatch.
  if (req.method() == http::Method::CONNECT) {
    handleConnectRequest(request);
    return;
  }

  // Validate required pseudo-headers
  assert(!req.path().empty() && "path should have been validated in onHeadersDecoded");

  const Router::RoutingResult routingResult = _pCtx->router.match(req.method(), req.path());
  // The limits of the route apply to the body as received, before its decompression.
  if (refuseBeyondRouteLimits(request, routingResult, req._body.size()) ||
      (!req._body.empty() && !decompressBody(request))) {
    return;
  }
  // The whole body is received, or the request has none: let the handlers read it with body() as well as with
  // readBody() / readBodyAsync().
  req.installAggregatedBodyBridge(request->bodyContext);

  if (answerBeforeHandler(request, routingResult)) {
    return;
  }

  if (HttpResponse response =
          RequestPipeline::CallRequestHandler(req, routingResult, _pCtx->config.maxFileLoadThreads != 0);
      !response.empty()) {
    sendPipelineResponse(request, routingResult, std::move(response));
    return;
  }

  if (routingResult.streamingHandler() != nullptr) {
    handleStreamingRequest(request, routingResult);
    return;
  }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  startAsyncHandler(request, routingResult);
#endif
}

bool Http2ProtocolHandler::refuseBeyondRouteLimits(StreamRequestPtr& request,
                                                   const Router::RoutingResult& routingResult, std::size_t bodySize) {
  HttpRequestView& req = request->request;

  // Check path-specific HTTP/2 config
  if (routingResult.pathConfig().http2Enable == PathEntryConfig::Http2Enable::Disable) {
    answerInMemory(request, req.makeResponse(http::StatusCodeNotFound));
    return true;
  }

  // Per-route request head size limit (already clamped against the global one, see Router::clampConfigs())
  if (req.headSpanSize() > routingResult.pathConfig().maxHeaderBytes) {
    answerInMemory(request, req.makeResponse(http::StatusCodeRequestHeaderFieldsTooLarge));
    return true;
  }

  // Per-route body size limit (already clamped against the global one, see Router::clampConfigs())
  if (bodySize > routingResult.pathConfig().maxBodyBytes) {
    answerInMemory(request, req.makeResponse(http::StatusCodePayloadTooLarge));
    return true;
  }
  return false;
}

bool Http2ProtocolHandler::answerBeforeHandler(StreamRequestPtr& request, const Router::RoutingResult& routingResult) {
  HttpRequestView& req = request->request;

  // Handle OPTIONS and TRACE via shared protocol-agnostic code
  if (req.method() == http::Method::OPTIONS || req.method() == http::Method::TRACE) {
    // TRACE is never echoed over HTTP/2, whatever the policy: the request has no wire format to echo. The default
    // configuration (TRACE disabled) answers it 405, and does not list it in the Allow header of OPTIONS *.
    static constexpr SpecialMethodConfig kConfig{};
    HttpResponse result = ProcessSpecialMethods(req, _pCtx->router, kConfig, routingResult.corsPolicy(), {});
    if (!result.empty()) {
      finalizeAndSendResponse(request, std::move(result), routingResult.corsPolicy());
      return true;
    }
    // Not handled (e.g., not a preflight), fall through to normal processing
  }

  if (request->requestMiddlewareRan) {
    // It ran before 100 Continue was sent. The parameters of the request point to its route, matched again since, which
    // a router update may have changed meanwhile: it is also checked again below.
    req.finalizeBeforeHandlerCall(routingResult.pathParams());
  } else if (HttpResponse shortCircuit = _pCtx->requestPipeline().runRequestMiddleware(
                 req, routingResult, routingResult.streamingHandler() != nullptr);
             !shortCircuit.empty()) {
    sendPipelineResponse(request, routingResult, std::move(shortCircuit));
    return true;
  }
  if (RequestPipeline::IsAnsweredWithoutHandler(req, routingResult)) {
    sendPipelineResponse(request, routingResult, RequestPipeline::AnswerWithoutHandler(req, routingResult));
    return true;
  }
  return false;
}

void Http2ProtocolHandler::sendPipelineResponse(StreamRequestPtr& request, const Router::RoutingResult& routingResult,
                                                HttpResponse&& response) {
  const bool streaming = routingResult.streamingHandler() != nullptr;
  _pCtx->requestPipeline().applyResponseMiddleware(request->request, response, routingResult.postMiddlewareRange(),
                                                   streaming);
  finalizeAndSendResponse(request, std::move(response), routingResult.corsPolicy());
}

void Http2ProtocolHandler::finalizeAndSendResponse(StreamRequestPtr& request, HttpResponse&& response,
                                                   const CorsPolicy* pCorsPolicy) {
  HttpRequestView& req = request->request;
  if (pCorsPolicy != nullptr) {
    (void)pCorsPolicy->applyToResponse(req, response);
  }
  req.prefinalizeHttpResponse(response, _pCtx->telemetry);
  response.finalizeHeadersAndBody();

  Http2Stream& stream = streamOf(req);
  const auto [err, status, bodySize] = sendResponse(stream, req, std::move(response), pCorsPolicy);
  if (err == ErrorCode::NoError) [[likely]] {
    onRequestCompleted(req, status, bodySize);
    releaseAnsweredRequest(request, stream);
  } else {
    log::warn("HTTP/2 failed to send response on stream {}: {}", stream.id(), ErrorCodeName(err));
    onRequestCompleted(req, http::StatusCodeInternalServerError, bodySize);
    recycleRequest(request);
    _connection.sendRstStream(stream.id(), err);
  }
}

void Http2ProtocolHandler::answerHttpsRedirect(StreamRequestPtr& request) {
  HttpRequestView& req = request->request;

  // Like for HTTP/1.1: bypasses routing, the request middleware and the body.
  RawChars& urlBuf = _pCtx->sharedBuffers.buf;
  HttpResponse response = ::aeronet::internal::HttpResponseAccess::MakeUnallocated();
  if (http::BuildHttpsRedirectUrl(urlBuf, req, _pCtx->config.httpsRedirect.targetPort)) {
    response = HttpResponse(_pCtx->config.httpsRedirect.statusCode);
    response.location(std::string_view(urlBuf));
  } else {
    // No (or empty) :authority and Host header: an absolute https URL cannot be constructed.
    response = req.makeResponse(http::StatusCodeBadRequest, "Missing Host header for HTTPS redirect");
  }
  answerInMemory(request, std::move(response));
}

// ============================
// CONNECT tunnel methods
// ============================

void Http2ProtocolHandler::handleConnectRequest(StreamRequestPtr& request) {
  HttpRequestView& req = request->request;
  const uint32_t streamId = req.streamId();
  const auto refuse = [this, &request](http::StatusCode statusCode, std::string_view reason) {
    answerInMemory(request, request->request.makeResponse(statusCode, reason));
  };
  // Per RFC 7540 §8.3, CONNECT uses :authority as the target (host:port).
  // authority-form requires a numeric port (RFC 9110 §9.3.6 / RFC 3986 port = *DIGIT). Reject anything
  // else (non-numeric or > 65535) up front with 400 instead of handing it to the resolver.
  const ConnectTarget target(req.authority());
  if (target.invalid()) {
    log::warn("HTTP/2 CONNECT stream {} malformed target: {}", streamId, req.authority());
    refuse(http::StatusCodeBadRequest, "Malformed CONNECT target");
    return;
  }

  // CONNECT is disabled unless the target is explicitly allowlisted or unrestricted access was requested with "*".
  if (!_pCtx->config.connectTargetAllowed(target.host)) {
    log::info("HTTP/2 CONNECT stream {} target {} not in allowlist", streamId, req.authority());
    refuse(http::StatusCodeForbidden, "CONNECT target not allowed");
    return;
  }

  // Delegate TCP connection setup to the server (which owns the event loop).
  if (_tunnelBridge == nullptr) {
    assert(_fd != kInvalidHandle && "the tunnels of a stream are bound to the socket of its connection");
    _tunnelBridge = ::aeronet::internal::TunnelManager::MakeH2Bridge(*_pCtx, _fd);
  }
  const auto setup = _tunnelBridge->setupTunnel(streamId, target.host, target.port);
  switch (setup.status) {
    case ITunnelBridge::TunnelSetup::Status::Established:
      // It remains active until both sides of the tunnel close.
      establishTunnel(_streams[streamId], req, setup.upstreamFd);
      recycleRequest(request);
      // A client with nothing to send ended its side with its HEADERS: the upstream gets the end of its input, and may
      // still answer.
      if (tunnelClientEnded(streamId)) {
        _tunnelBridge->shutdownTunnelWrite(setup.upstreamFd);
      }
      break;
    case ITunnelBridge::TunnelSetup::Status::Pending: {
      // The server calls onTunnelResolved() once the target host name is resolved and connected. Until then, the client
      // may only send the credit it has left.
      StreamState& state = _streams[streamId];
      state.request = std::move(request);
      state.tunnelPending = true;
      _connection.holdStreamRecvWindow(streamId);
      break;
    }
    case ITunnelBridge::TunnelSetup::Status::Overloaded:
      log::warn("HTTP/2 CONNECT stream {} refused: too many targets being resolved", streamId);
      refuse(http::StatusCodeServiceUnavailable, "Too many CONNECT targets being resolved");
      break;
    default:
      assert(setup.status == ITunnelBridge::TunnelSetup::Status::Failed);
      log::warn("HTTP/2 CONNECT stream {} failed to connect to {}", streamId, req.authority());
      refuse(http::StatusCodeBadGateway, "Unable to connect to CONNECT target");
      break;
  }
}

void Http2ProtocolHandler::establishTunnel(StreamState& state, HttpRequestView& request, NativeHandle upstreamFd) {
  const uint32_t streamId = request.streamId();
  // Send 200 headers WITHOUT END_STREAM - the stream stays open for bidirectional DATA.
  [[maybe_unused]] ErrorCode err =
      _connection.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, /*endStream=*/false);
  assert(err == ErrorCode::NoError && "sendHeaders cannot fail for a just-opened CONNECT stream");

  // Track the tunnel mapping in the unified stream state.
  state.tunnelUpstreamFd = upstreamFd;
  _tunnelUpstreams[upstreamFd] = streamId;

  // Recorded once answered, as over HTTP/1.1, not when its tunnel closes.
  onRequestCompleted(request, http::StatusCodeOK, 0);
  log::debug("HTTP/2 CONNECT tunnel established on stream {} → {}", streamId, request.authority());
}

bool Http2ProtocolHandler::isTunnelPending(uint32_t streamId) const noexcept {
  const auto it = _streams.find(streamId);
  return it != _streams.end() && it->second.tunnelPending;
}

void Http2ProtocolHandler::onTunnelResolved(uint32_t streamId, NativeHandle upstreamFd) {
  if (upstreamFd == kInvalidHandle) {
    failPendingTunnel(streamId, http::StatusCodeBadGateway, "Unable to connect to CONNECT target");
    return;
  }
  const auto it = _streams.find(streamId);
  assert(it != _streams.end() && it->second.tunnelPending);
  StreamState& state = it->second;
  state.tunnelPending = false;
  establishTunnel(state, state.request->request, upstreamFd);

  // Forward what the client sent while the target was resolved, then drop the request. A failed write closes the
  // upstream, and the stream with it if the client ended its side: whether it did is known before.
  const RawChars earlyData = std::move(state.request->bodyBuffer);
  const bool clientEnded = tunnelClientEnded(streamId);
  recycleRequest(state.request);
  // The receive window, held while resolving, stays held while the upstream has not written these bytes (see
  // onTunnelUpstreamDrained()).
  if (earlyData.empty() || _tunnelBridge->writeTunnel(
                               upstreamFd, std::as_bytes(std::span<const char>(earlyData.data(), earlyData.size())))) {
    _connection.releaseStreamRecvWindow(streamId);
  }
  if (clientEnded) {
    _tunnelBridge->shutdownTunnelWrite(upstreamFd);
  }
}

bool Http2ProtocolHandler::tunnelClientEnded(uint32_t streamId) {
  // The server ends its side of a tunnel only when its upstream closes, which closes the tunnel: a tunnel stream on
  // which the client can no longer send was ended by the client, with END_STREAM on a DATA frame, or on its HEADERS
  // when it had nothing to send (RFC 9113 §8.5: END_STREAM is the TCP FIN).
  const Http2Stream* pStream = _connection.getStream(streamId);
  assert(pStream != nullptr);
  return !pStream->canReceive();
}

void Http2ProtocolHandler::failPendingTunnel(uint32_t streamId, http::StatusCode statusCode, std::string_view reason) {
  const auto it = _streams.find(streamId);
  assert(it != _streams.end() && it->second.tunnelPending);
  StreamRequestPtr request = extractRequest(it);
  answerInMemory(request, request->request.makeResponse(statusCode, reason));
}

void Http2ProtocolHandler::onTunnelUpstreamDrained(NativeHandle upstreamFd) {
  const auto it = _tunnelUpstreams.find(upstreamFd);
  if (it != _tunnelUpstreams.end()) {
    _connection.releaseStreamRecvWindow(it->second);
  }
}

bool Http2ProtocolHandler::endTunnelStream(uint32_t streamId) {
  [[maybe_unused]] const ErrorCode err =
      _connection.sendData(streamId, std::span<const std::byte>{}, /*endStream=*/true);
  assert(err == ErrorCode::NoError && "a tunnel stream can send until its upstream ends");
  return _connection.getStream(streamId)->isClosed();
}

void Http2ProtocolHandler::closeTunnelByUpstreamFd(NativeHandle upstreamFd) {
  const auto it = _tunnelUpstreams.find(upstreamFd);
  if (it == _tunnelUpstreams.end()) {
    return;
  }

  const uint32_t streamId = it->second;
  _tunnelUpstreams.erase(it);

  const auto streamIt = _streams.find(streamId);
  if (streamIt == _streams.end()) {
    // Its tunnel ended on both sides, its stream closed before (see onStreamClosed()): it may be the last work of the
    // connection after its GOAWAY.
    requestCloseIfGoAwayCompleted();
    return;
  }

  streamIt->second.tunnelUpstreamFd = kInvalidHandle;
  // A failure of the connection to the target fails the stream (RFC 9113 §8.5). A stream closed by the end of both
  // sides of its tunnel (see endTunnelStream()) is only finalized.
  _connection.sendRstStream(streamId, ErrorCode::ConnectError);
}

bool Http2ProtocolHandler::isTunnelStream(uint32_t streamId) const noexcept {
  auto it = _streams.find(streamId);
  return it != _streams.end() && it->second.tunnelUpstreamFd != kInvalidHandle;
}

Http2ProtocolHandler::TunnelUpstreamsMap Http2ProtocolHandler::drainTunnelUpstreamFds() {
  TunnelUpstreamsMap ret = std::move(_tunnelUpstreams);
  for (auto& [streamId, state] : _streams) {
    state.tunnelUpstreamFd = kInvalidHandle;
  }
  _tunnelUpstreams.clear();
  return ret;
}

bool Http2ProtocolHandler::responseExceedsPendingLimits(const Http2Stream& stream, const HttpResponse& response,
                                                        bool isHeadMethod) const {
  const bool hasFile = !isHeadMethod && response.hasBodyFile();
  const std::string_view body = !isHeadMethod && !hasFile ? response.bodyInMemory() : std::string_view{};
  const std::string_view trailers = !isHeadMethod ? response.trailersFlatView() : std::string_view{};

  std::size_t deferredBodySize = 0;
  if (!body.empty()) {
    const auto windowLimit =
        static_cast<std::size_t>(std::max(std::min(stream.sendWindow(), _connection.connectionSendWindow()), 0));
    deferredBodySize = body.size() - std::min(body.size(), windowLimit);
    const std::size_t deferredTrailersSize = deferredBodySize != 0 ? trailers.size() : 0;
    const auto streamLimit = _connection.localSettings().maxStreamPendingBytes;
    if (deferredBodySize > streamLimit || deferredTrailersSize > streamLimit - deferredBodySize) {
      return true;
    }
  }

  const std::size_t limit = _pCtx->config.maxOutboundBufferBytes;
  const std::size_t retained = retainedOutboundBytes();
  if (limit <= retained) {
    return true;
  }
  // When nothing waits for the credit of the client, a response that fits the limit on its own may take the output over
  // it: the input is then paused until the socket took enough of the output (see outputBlocksInput()), so that a single
  // response does, and the output stays under twice the limit. Refused instead, the responses to requests received
  // together would depend on how fast the previous ones are written. The bytes waiting for credit must fit in what
  // remains: the input, which brings this credit, is not paused for them.
  const bool waitsForCredit = deferredBodySize != 0 || _deferredOutputBytes != 0;
  std::size_t available = waitsForCredit ? limit - retained : limit;
  const auto consumeBudget = [&available](std::size_t size) {
    if (available < size) {
      return false;
    }
    available -= size;
    return true;
  };

  // Raw header bytes are a conservative proxy for HPACK output and also account for the already-computed
  // response storage that exists until sendResponse returns. Global headers are encoded separately.
  const std::size_t globalHeadersSize =
      response._opts.isPrepared() ? 0 : _pCtx->config.http2GlobalHeaders().fullSizeWithLastSep();
  if (!consumeBudget(FrameHeader::kSize) || !consumeBudget(response.headersFlatViewWithDate().size()) ||
      !consumeBudget(globalHeadersSize)) {
    return true;
  }

  if (!body.empty()) {
    const std::size_t maxFrameSize = _connection.peerSettings().maxFrameSize;
    const std::size_t frameCount = 1U + ((body.size() - 1U) / maxFrameSize);
    if (!consumeBudget(body.size()) || !consumeBudget(frameCount * FrameHeader::kSize)) {
      return true;
    }
  }
  return !trailers.empty() && (!consumeBudget(trailers.size()) || !consumeBudget(FrameHeader::kSize));
}

Http2ProtocolHandler::SendResult Http2ProtocolHandler::sendResponse(Http2Stream& stream, HttpRequestView& request,
                                                                    HttpResponse&& response,
                                                                    const CorsPolicy* pCorsPolicy) {
  const bool isHeadMethod = request.method() == http::Method::HEAD;
  if (responseExceedsPendingLimits(stream, response, isHeadMethod) &&
      (!writePostponedOutput() || responseExceedsPendingLimits(stream, response, isHeadMethod))) {
    log::warn(
        "Rejecting HTTP/2 response on stream {} at pending-output limit: response={} retained={} "
        "connection-limit={} stream-limit={}",
        stream.id(), response.bodyInMemory().size(), retainedOutboundBytes(), _pCtx->config.maxOutboundBufferBytes,
        _connection.localSettings().maxStreamPendingBytes);
    _pCtx->telemetry.counterAdd("aeronet.http2.responses.rejected_outbound_limit");

    response = request.makeResponse(http::StatusCodeServiceUnavailable);
    // The page that sent a CORS request reads the 503 only with the CORS headers of the response it replaces. Without
    // body, it needs no other finalization.
    if (pCorsPolicy != nullptr) {
      (void)pCorsPolicy->applyToResponse(request, response);
    }
  }

  const http::StatusCode status = response.status();
  FilePayload* pFilePayload = response.filePayloadPtr();

  const ConcatenatedHeaders* pGlobalHeaders =
      response._opts.isPrepared() ? nullptr : &_pCtx->config.http2GlobalHeaders();

  // The trailers and body views stay valid once the response storage is released (see releaseMessageData()), as long
  // as the released storage lives.
  const std::string_view trailersFlatView = response.trailersFlatView();
  const HeadersView trailersView(trailersFlatView);
  const bool hasTrailers = !isHeadMethod && (trailersView.begin() != trailersView.end());
  const bool hasFile = !isHeadMethod && pFilePayload != nullptr;
  const std::string_view bodyView = response.bodyInMemory();
  const bool hasBody = !isHeadMethod && (hasFile ? (pFilePayload->length != 0) : !bodyView.empty());

  // Determine when to set END_STREAM:
  // - On HEADERS if no body and no trailers
  // - On DATA if body present but no trailers
  // - On trailer HEADERS if trailers present
  const bool endStreamOnHeaders = !hasBody && !hasTrailers;
  const bool endStreamOnData = hasBody && !hasTrailers;

  // Send HEADERS frame (response headers). The Date header is encoded from its cache: its room in the response, that an
  // HTTP/1.1 response writes it to, is not used.
  ErrorCode err = _connection.sendHeaders(stream, response.status(), response.headers(), endStreamOnHeaders,
                                          pGlobalHeaders, {_pCtx->dateHeader.current(), RFC7231DateStrLen});
  assert(err == ErrorCode::NoError && "sendHeaders cannot fail for a valid open stream");

  // Send DATA frame(s) with body if present.
  // For file payloads, stream the file content in chunks and respect flow control.
  if (hasBody) {
    if (hasFile) {
      assert(endStreamOnData && "file + trailers is not supported by the HttpResponse API");
      return sendFileBody(stream, status, std::move(*pFilePayload));
    }
    // The body is sent from the storage of the response (its buffer, or its captured body), handed over to the
    // connection output or to a pending send without copying it: moving the storage does not move the body bytes.
    HttpMessageData storage = response.releaseMessageData();
    const auto windowLimit =
        static_cast<std::size_t>(std::max(std::min(stream.sendWindow(), _connection.connectionSendWindow()), 0));
    if (bodyView.size() <= windowLimit) {
      // Note: sendData() already handles splitting into multiple frames based on peer's maxFrameSize.
      err = _connection.sendData(stream, std::move(storage), std::as_bytes(std::span<const char>(bodyView)),
                                 endStreamOnData);
      if (err == ErrorCode::NoError && hasTrailers) {
        // sendData() copies a small body into the batched output buffer, leaving the storage here, and otherwise
        // hands it over to the output: either way, the trailers stay alive while encoded.
        err = _connection.sendHeaders(stream, http::StatusCode{}, trailersView, true);
      }
      return {err, status, bodyView.size()};
    }
    // A body exceeding the flow-control windows (e.g. any response larger than the peer's
    // SETTINGS_INITIAL_WINDOW_SIZE, 65535 by default) cannot be sent in one go: send what they allow now and keep the
    // remainder (plus any trailers) as a pending streaming send, flushed as WINDOW_UPDATEs arrive.
    RawChars trailersData;
    if (hasTrailers) {
      trailersData.assign(trailersFlatView);
    }
    const std::size_t deferredSize = bodyView.size() + trailersData.size();
    PendingStreamingSend& pendingSend = deferSend(stream.id(), PendingStreamingSend{
                                                                   .storage = std::move(storage),
                                                                   .body = bodyView,
                                                                   .trailersData = std::move(trailersData),
                                                               });
    _deferredOutputBytes += deferredSize;
    [[maybe_unused]] const bool sent = sendPendingStreamingBody(stream, pendingSend);
    assert(!sent && "a body exceeding the flow-control windows cannot be sent at once");
    return {ErrorCode::NoError, status, bodyView.size()};  // trailers (if any) ride with the pending send
  }

  // Send trailers as a HEADERS frame with END_STREAM (RFC 9113 §8.1)
  if (hasTrailers && !hasFile) {
    // END_STREAM must be set on trailers
    err = _connection.sendHeaders(stream, http::StatusCode{}, trailersView, true);
  }

  return {err, status, 0};
}

Http2ProtocolHandler::SendResult Http2ProtocolHandler::sendInMemoryResponse(Http2Stream& stream,
                                                                            HttpRequestView& request,
                                                                            HttpResponse&& response) {
  const SendResult sent = sendResponse(stream, request, std::move(response), nullptr);
  assert(sent.err == ErrorCode::NoError && "only reading a file payload can fail");
  return sent;
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS

void Http2ProtocolHandler::startAsyncHandler(StreamRequestPtr& request, const Router::RoutingResult& routingResult) {
  // The body of the request may be read from the input, which does not outlive a suspension of the coroutine.
  StreamRequest& streamReq = *request;
  HttpRequestView& req = streamReq.request;
  if (!req._body.empty() && req._body.data() != streamReq.bodyBuffer.data()) {
    streamReq.bodyBuffer.assign(req._body);
    req._body = streamReq.bodyBuffer;
    streamReq.bodyContext.body = streamReq.bodyBuffer;
  }

  // Prepare the pending task entry, which owns the request while the coroutine runs (its address does not change). The
  // stream waits for it from now on: once its deferred work is started, nothing can fail before it is kept.
  const auto it = _streams.try_emplace(req.streamId()).first;
  StreamState& state = it->second;
  state.pending = _pendingWorkPool.allocateAndConstructPoolPtr(PendingAsyncTask{});
  PendingAsyncTask& pendingTask = *state.asyncTask();
  pendingTask.streamRequest = std::move(request);
  // Per-route request deadline, enforced by the sweep.
  state.deadline = DeadlineAfter(req.reqStart(), routingResult.pathConfig().requestTimeout);

  // The path parameter names are owned by the router, which may be updated while the coroutine is suspended.
  req.pinPathParamKeys(pendingTask.pathParamKeys);

  auto [handler, pThreadPool] = _pCtx->asyncRoute(routingResult);
  auto requestTask = RequestPipeline::CallAsyncHandler(*handler, req);
  if (!requestTask.valid()) {
    request = releaseAsyncTask(it);
    HttpResponse response = req.makeResponse(http::StatusCodeInternalServerError, "Async handler inactive");
    _pCtx->requestPipeline().applyResponseMiddleware(req, response, routingResult.postMiddlewareRange(), false);
    finalizeAndSendResponse(request, std::move(response), routingResult.corsPolicy());
    return;
  }

  pendingTask.task.start(std::move(requestTask), std::move(handler), routingResult.corsPolicy(),
                         routingResult.postMiddlewareRange(),
                         _pCtx->asyncResumePoster(_fd, _pConnectionState->generation), *pThreadPool);
  pendingTask.task.bind(req);

  // Run the coroutine (it starts suspended due to initial_suspend = suspend_always) until it completes or suspends to
  // wait for deferred work. It is then resumed by resumeAsyncTaskByHandle() when the work completes.
  if (!pendingTask.task.run()) {
    log::debug("HTTP/2 async handler suspended on stream {}", req.streamId());
    // Completes later: the router may be updated meanwhile.
    pendingTask.task.routeMayHaveChanged = true;
    _pCtx->maintenance.bringDeadlineForward(*_pConnectionState, _fd, state.deadline);
    return;
  }

  onAsyncTaskCompleted(it);
}

void Http2ProtocolHandler::onAsyncTaskCompleted(StreamsMap::iterator it) {
  PendingAsyncTask& asyncTask = *it->second.asyncTask();
  HttpRequestView& req = asyncTask.streamRequest->request;
  HttpResponse resp = asyncTask.task.takeResponse(req);
  const CorsPolicy* pCorsPolicy = asyncTask.task.applyResponseMiddleware(_pCtx->requestPipeline(), req, resp);

  StreamRequestPtr request = releaseAsyncTask(it);
  finalizeAndSendResponse(request, std::move(resp), pCorsPolicy);
}

Http2ProtocolHandler::StreamRequestPtr Http2ProtocolHandler::releaseAsyncTask(StreamsMap::iterator it) {
  StreamRequestPtr request = std::move(it->second.asyncTask()->streamRequest);
  // Their names were copied to the task, released below.
  request->request._pathParams.clear();
  _streams.erase(it);
  return request;
}

void Http2ProtocolHandler::orphanAsyncTask(StreamState& state) {
  if (const auto* pAsync = state.asyncTask(); pAsync != nullptr && pAsync->task.isAwaitingCallback()) {
    // Its deferred work may still use the coroutine frame and the request: keep them until it completes (the frame
    // address then also identifies the task without ambiguity, no other frame being allocated there meanwhile).
    _orphanedAsyncTasks.push_back(std::move(state.pending));
  }
}

bool Http2ProtocolHandler::resumeAsyncTaskByHandle(std::coroutine_handle<> handle) {
  auto pAsyncIt = std::ranges::find_if(_streams, [handle](const auto& pair) {
    const auto* pAsync = pair.second.asyncTask();
    return pAsync != nullptr && pAsync->task.runs(handle);
  });
  if (pAsyncIt != _streams.end()) {
    _completeOutputSize = pendingOutputSize();
    if (pAsyncIt->second.asyncTask()->task.run()) {
      onAsyncTaskCompleted(pAsyncIt);
    }
    _completeOutputSize = 0;
    return true;
  }

  // The stream was closed while the work was running.
  dropAsyncTask(handle);
  return false;
}

void Http2ProtocolHandler::dropAsyncTask(std::coroutine_handle<> handle) noexcept {
  const auto isTask = [handle](const PendingWork* pPendingWork) {
    const auto* pAsync = std::get_if<PendingAsyncTask>(pPendingWork);
    return pAsync != nullptr && pAsync->task.runs(handle);
  };
  const auto orphanIt = std::ranges::find_if(
      _orphanedAsyncTasks, [&isTask](const PoolPtr<PendingWork>& pendingWork) { return isTask(pendingWork.get()); });
  if (orphanIt != _orphanedAsyncTasks.end()) {
    _orphanedAsyncTasks.erase(orphanIt);
    return;
  }
  // Task of a stream still open on a closed connection.
  for (auto& [streamId, streamState] : _streams) {
    if (streamState.pending && isTask(streamState.pending.get())) {
      streamState.pending.reset();
      return;
    }
  }
}

bool Http2ProtocolHandler::hasAsyncWorkInFlight() const noexcept {
  return !_orphanedAsyncTasks.empty() || isAwaitingDeferredWork();
}

bool Http2ProtocolHandler::isAwaitingDeferredWork() const noexcept {
  return std::ranges::any_of(_streams, [](const auto& pair) {
    const auto* pAsync = pair.second.asyncTask();
    return pAsync != nullptr && pAsync->task.isAwaitingCallback();
  });
}

#endif  // AERONET_ENABLE_ASYNC_HANDLERS

void Http2ProtocolHandler::onRequestCompleted(HttpRequestView& request, http::StatusCode status, std::size_t bodySize) {
  if (_pCtx->telemetry.enabled()) {
    char statusBuffer[3];
    writeStatusCode(statusBuffer, status);

    const MetricLabel labels[]{
        {"http.request.method", http::MethodToStr(request.method())},
        {"http.response.status_code", std::string_view(statusBuffer, sizeof(statusBuffer))},
    };
    const auto duration =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - request.reqStart());
    _pCtx->telemetry.counterAdd("aeronet.http2.stream.requests", 1UL, labels);
    _pCtx->telemetry.histogram("aeronet.http2.stream.duration", duration.count(), labels);
    _pCtx->telemetry.histogram("aeronet.http2.stream.request.body.bytes", static_cast<double>(request._body.size()),
                               labels);
  }

  request.end(status);
  ++_pConnectionState->requestsServed;
  ++_pCtx->stats.totalRequestsServed;
  if (_pCtx->callbacks.metrics || _pCtx->accessLog) {
    _pCtx->emitRequestMetrics(request, status, bodySize);
  }
}

void Http2ProtocolHandler::initiateGoAway(ErrorMsg msg) {
  // Before the client preface, the connection has no stream, and a GOAWAY would make the preface be read as frames.
  if (_connection.state() == ConnectionState::AwaitingPreface) {
    _pConnectionState->requestDrainAndClose();
    return;
  }
  _connection.initiateGoAway(ErrorCode::NoError, msg);
  requestCloseIfGoAwayCompleted();
}

std::chrono::steady_clock::time_point Http2ProtocolHandler::cachedNow() const noexcept {
  return std::max(_pCtx->connections.now, _pConnectionState->lastActivity);
}

std::chrono::steady_clock::time_point Http2ProtocolHandler::lastActivity() const noexcept {
  return std::max(_pConnectionState->lastActivity, _lastOutputWrite);
}

std::chrono::steady_clock::time_point Http2ProtocolHandler::streamIdleDeadline() const noexcept {
  return DeadlineAfter(cachedNow(), _pCtx->config.http2.streamIdleTimeout);
}

void Http2ProtocolHandler::restartStreamIdleTimes(std::chrono::steady_clock::time_point workEnd) noexcept {
  const std::chrono::milliseconds timeout = _pCtx->config.http2.streamIdleTimeout;
  const auto workStart = cachedNow();
  if (workEnd - workStart < timeout / ::aeronet::internal::ConnectionMaintenance::kIdleWindowPrecision) {
    return;
  }
  const auto startedDuringWork = streamIdleDeadline();
  for (auto& [streamId, state] : _streams) {
    // Not the per-route request deadline of a running handler.
    if (state.deadline == startedDuringWork && (state.hasRequest() || state.hasPendingSend())) {
      state.deadline = DeadlineAfter(workEnd, timeout);
    }
  }
  if (_lastDataWrite == workStart) {
    _lastDataWrite = workEnd;
  }
}

namespace {

// The counter of the connections closed when the timer of Http2Connection::checkTimeouts() reporting 'msg' expired.
std::string_view TimeoutCounterName(ErrorMsg msg) noexcept {
  switch (msg) {
    case ErrorMsg::SETTINGSTimeout:
      return "aeronet.connections.closed_for_http2_settings_timeout";
    case ErrorMsg::HeaderBlockTimeout:
      return "aeronet.connections.closed_for_http2_header_block_timeout";
    default:
      assert(msg == ErrorMsg::PINGTimeout);
      return "aeronet.connections.closed_for_http2_ping_timeout";
  }
}

}  // namespace

bool Http2ProtocolHandler::onSweep(std::chrono::steady_clock::time_point now, bool draining) {
  // A drain ends HTTP/2 connections like the HTTP/1.1 ones, once their current requests are answered: a graceful GOAWAY
  // makes their clients open their next streams elsewhere.
  if (draining) {
    initiateGoAway(ErrorMsg::ServerDraining);
  }
  if (!_queuedFileFrames.empty() && _queuedFileFrames.front().loadProgress.loading != 0) {
    // The output waits for the disk, not for the client.
    _lastDataWrite = now;
  }
  for (auto it = _streams.begin(); it != _streams.end();) {
    StreamState& streamState = it->second;
    if (streamState.deadline.time_since_epoch().count() == 0 || now <= streamState.deadline) {
      ++it;
      continue;
    }
    const uint32_t streamId = it->first;
    Http2Stream* pStream = _connection.getStream(streamId);
    assert(pStream != nullptr);  // a stream waiting for something is open
    if (const PendingFileSend* pFileSend = streamState.fileSend();
        pFileSend != nullptr && pFileSend->loadProgress.blocks(pFileSend->filePayload.offset)) {
      // The disk is late, not the client.
      streamState.deadline = streamIdleDeadline();
      ++it;
      continue;
    }
    if (streamState.hasPendingSend()) {
      // A response whose frames wait in the output progresses as the client reads it. So does a response with credit of
      // its own: it waits for the output (a flush only starts once it is written) or for its turn with the credit of
      // the connection, used by the other streams. The wait of both restarts from the last write of DATA, whatever its
      // stream: a slow but steady reader keeps them, even when the output read ahead of the socket (see
      // fileReadBudget()), or the turns of the others, take longer than streamIdleTimeout.
      if (streamState.waitsForOutput || pStream->sendWindow() > 0) {
        streamState.deadline = DeadlineAfter(_lastDataWrite, _pCtx->config.http2.streamIdleTimeout);
        if (now <= streamState.deadline) {
          ++it;
          continue;
        }
      }
      // The rest of the response waited for the client without progress for streamIdleTimeout: its memory is released.
      log::debug("HTTP/2 stream {} reset: its response made no progress for streamIdleTimeout", streamId);
      _pCtx->telemetry.counterAdd("aeronet.http2.streams.closed_for_idle_timeout");
      releasePendingSend(streamId, streamState);
      it = _streams.erase(it);
      _connection.sendRstStream(streamId, ErrorCode::Cancel);
      continue;
    }

    // A request body stalled for streamIdleTimeout (the stream still has its request), or a handler exceeding the
    // per-route request timeout (the request is owned by its async task).
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    PendingAsyncTask* pAsync = streamState.asyncTask();
    HttpRequestView& request = pAsync != nullptr ? pAsync->streamRequest->request : streamState.request->request;
#else
    HttpRequestView& request = streamState.request->request;
#endif
    if (streamState.hasRequest()) {
      log::debug("HTTP/2 stream {} timed out (request body stalled for streamIdleTimeout)", streamId);
      _pCtx->telemetry.counterAdd("aeronet.http2.streams.closed_for_idle_timeout");
    } else {
      log::debug("HTTP/2 stream {} timed out (per-route request deadline exceeded)", streamId);
    }
    // The 408 has no body: it does not wait for flow-control credit, thus is never deferred in _streams, and it ends
    // the stream (a request body still received is then stopped with a NO_ERROR reset, see closeAnsweredStream()).
    const SendResult sent =
        sendInMemoryResponse(*pStream, request, request.makeResponse(http::StatusCodeRequestTimeout));
    onRequestCompleted(request, sent.status, sent.bodySize);
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    // The deferred work of the task may still be running, using its coroutine frame and its request.
    orphanAsyncTask(streamState);
#endif
    recycleRequest(streamState.request);
    it = _streams.erase(it);
    closeAnsweredStream(*pStream);
  }

  _connection.reclaimOutputBufferMemory();

  // A client reading the output is not pinged (its windows may be large enough for the whole download), and the
  // acknowledgement of a PING may wait behind the output written before it.
  const Http2Connection::ProcessResult result = _connection.checkTimeouts(now, lastActivity());
  if (result.action == Http2Connection::ProcessResult::Action::Error) [[unlikely]] {
    log::debug("HTTP/2 connection fd # {} closed: {}", _fd, ConvertProcessResultErrorMsgToSv(result.errorMsg));
    _pCtx->telemetry.counterAdd(TimeoutCounterName(result.errorMsg));
    // The write of its GOAWAY must not resume the pending sends.
    onTransportClosing();
    return false;
  }
  return true;
}

std::chrono::steady_clock::time_point Http2ProtocolHandler::nextSweep(
    std::chrono::steady_clock::time_point now) const noexcept {
  // The timers starting after this sweep elapse later than these timeouts: the requests do not schedule a sweep.
  const HttpServerConfig& config = _pCtx->config;
  std::chrono::milliseconds delay =
      std::min({config.keepAliveTimeout, config.http2.streamIdleTimeout, _connection.localSettings().pingInterval});
  if (_connection.keepsLargeOutputBuffer()) {
    // Each sweep halves it.
    delay = std::min(delay, std::chrono::milliseconds{1000});
  }
  auto next = std::min(DeadlineAfter(now, delay), _connection.nextTimeout(lastActivity()));
  for (const auto& [streamId, state] : _streams) {
    if (state.deadline.time_since_epoch().count() != 0) {
      next = std::min(next, state.deadline);
    }
  }
  // The deadline of a stream elapses after its time: it may be 'now'.
  return std::max(next, now + std::chrono::steady_clock::duration{1});
}

std::unique_ptr<IProtocolHandler> CreateHttp2ProtocolHandler(::aeronet::internal::ServerContext& ctx,
                                                             ::aeronet::ConnectionState& connectionState,
                                                             NativeHandle fd, bool sendServerPrefaceForTls) {
  auto protocolHandler = std::make_unique<Http2ProtocolHandler>(ctx, connectionState, fd);
  if (sendServerPrefaceForTls) {
    // For TLS ALPN "h2", the server must send SETTINGS immediately after TLS handshake
    protocolHandler->connection().sendServerPreface();
    protocolHandler->connection().startTimeouts(std::chrono::steady_clock::now());
  }
  return protocolHandler;
}

}  // namespace aeronet::http2
