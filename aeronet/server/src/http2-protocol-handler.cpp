#include "aeronet/http2-protocol-handler.hpp"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <ratio>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/connect-target.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/header-write.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-headers-view.hpp"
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
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-error-code-name.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg-strings.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/https-redirect.hpp"
#include "aeronet/internal/http-response-access.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log.hpp"
#include "aeronet/metric-label.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/object-pool.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/router.hpp"
#include "aeronet/safe-cast.hpp"
#include "aeronet/simple-charconv.hpp"
#include "aeronet/small-vector.hpp"
#include "aeronet/supported-accept-encoding.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/tchars.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "aeronet/tunnel-bridge.hpp"
#include "aeronet/uri-host.hpp"
#include "http2-writer-transport.hpp"
#include "tunnel-manager.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <coroutine>
#include <variant>

#include "aeronet/request-task.hpp"
#endif

namespace aeronet::http2 {

// ============================
// Http2ProtocolHandler
// ============================

Http2ProtocolHandler::Http2ProtocolHandler(::aeronet::internal::ServerContext& ctx,
                                           ::aeronet::ConnectionState& connectionState, NativeHandle fd,
                                           std::unique_ptr<ITunnelBridge> tunnelBridge)
    : _connection(ctx.config.http2, true, &ctx.telemetry),
      _pCtx(&ctx),
      _pConnectionState(&connectionState),
      _tunnelBridge(std::move(tunnelBridge)),
      _fd(fd) {
  setupCallbacks();
}

Http2ProtocolHandler::~Http2ProtocolHandler() = default;

namespace {

// Largest buffer, and map, that a recycled request keeps: the ones that grew larger (for a large body or header block)
// are released, so that the requests kept by an idle connection stay small.
constexpr std::size_t kMaxRecycledBufferBytes = 16UL << 10U;  // 16 KiB
constexpr std::size_t kMaxRecycledMapBuckets = 64;

}  // namespace

Http2ProtocolHandler::StreamRequest::~StreamRequest() = default;

void Http2ProtocolHandler::StreamRequest::clear() noexcept {
  // Start over from a new request, giving it back the buckets of the maps of this one.
  HttpRequestView newRequest;
  for (const auto pMap : {
           &HttpRequestView::_headers,
           &HttpRequestView::_trailers,
           &HttpRequestView::_pathParams,
           &HttpRequestView::_queryParams,
       }) {
    SvToSvMap& map = request.*pMap;
    if (map.bucket_count() <= kMaxRecycledMapBuckets) {
      map.clear();
      (newRequest.*pMap).swap(map);
    }
  }
  request = std::move(newRequest);

  if (bodyBuffer.capacity() <= kMaxRecycledBufferBytes) {
    bodyBuffer.clear();
  } else {
    bodyBuffer = {};
  }
  declaredBodyLength = kUnknownBodyLength;
  if (storage.capacity() <= kMaxRecycledBufferBytes) {
    storage.clear();
  } else {
    storage.reset();
  }
  bodyContext = {};
  requestMiddlewareRan = false;
}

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

  return output;
}

void Http2ProtocolHandler::onHeadersDecoded(uint32_t streamId, DecodedHeaders& decodedHeaders, bool endStream) {
  auto [it, inserted] = _streams.try_emplace(streamId);
  if (!inserted) [[unlikely]] {
    // A second HEADERS block on a stream that already has one carries request trailers (RFC 9113 §8.1).
    onTrailersReceived(it, decodedHeaders, endStream);
    return;
  }
  const bool outboundAtLimit = retainedOutboundBytes() >= _pCtx->config.maxOutboundBufferBytes;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // A stream closed while its deferred work runs frees its slot in the connection, but its thread, its coroutine frame
  // and its request live until the work completes: without this, opening then resetting streams would not be bounded.
  const bool asyncTasksAtLimit =
      _connection.activeStreamCount() + _orphanedAsyncTasks.size() > _connection.localSettings().maxConcurrentStreams;
  if (outboundAtLimit || asyncTasksAtLimit) [[unlikely]] {
#else
  if (outboundAtLimit) [[unlikely]] {
#endif
    refuseOverloadedStream(it);
    return;
  }

  StreamState& state = it->second;
  state.request = acquireRequest();
  StreamRequest& streamReq = *state.request;

  HttpRequestView& req = streamReq.request;

  req.init(_pCtx->config, _pCtx->compressionState, nullptr);
  req._pConnectionInfo = _pConnectionState;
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
    rejectInvalidPseudoHeaders(it, decodedHeaders, parsedMethod);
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

  if (!validateRequestTargetAndHost(it, pathValue)) [[unlikely]] {
    return;
  }

  // RFC 9113 §8.1.1: a request is malformed when its content-length is not a number, or differs from the sum of the
  // lengths of its DATA frames, checked as they arrive (none follow END_STREAM). CONNECT has no content: its DATA
  // frames carry the tunneled bytes.
  DeclaredBody declaredBody;
  if (!isConnect) {
    const auto contentLengthValue = req.headerValue(http::ContentLength);
    if (contentLengthValue && !parseDeclaredContentLength(streamId, req, *contentLengthValue, endStream, declaredBody))
        [[unlikely]] {
      return;
    }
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
    answerHttpsRedirect(it);
    return;
  }

  const auto [encoding, reject] =
      _pCtx->compressionState.selector.negotiateAcceptEncoding(req.headerValueOrEmpty(http::AcceptEncoding));
  // If the client explicitly forbids identity (identity;q=0) and we have no acceptable
  // alternative encodings to offer, emit a 406 per RFC 9110 Section 12.5.3 guidance.
  if (reject) [[unlikely]] {
    rejectNotAcceptable(it);
    return;
  }
  req._responsePossibleEncoding = encoding;

  // CONNECT requests must be dispatched immediately after headers regardless of endStream,
  // because CONNECT has no request body - subsequent DATA frames carry tunnel payload.
  if (endStream || isConnect) {
    dispatchRequest(it);
    return;
  }

  prepareForRequestBody(it, declaredBody);
}

void Http2ProtocolHandler::refuseOverloadedStream(StreamsMap::iterator it) {
  const uint32_t streamId = it->first;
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
  _streams.erase(it);
  _connection.sendRstStream(streamId, ErrorCode::RefusedStream);
  _pCtx->telemetry.counterAdd(metricName);
}

void Http2ProtocolHandler::rejectInvalidPseudoHeaders(StreamsMap::iterator it, const DecodedHeaders& decodedHeaders,
                                                      http::Method parsedMethod) {
  const uint32_t streamId = it->first;
  for (std::size_t pseudoHeaderIdx = 0; pseudoHeaderIdx < std::size(kPseudoHeaderNames); ++pseudoHeaderIdx) {
    const PseudoHeader pseudoHeader = static_cast<PseudoHeader>(pseudoHeaderIdx);
    if (decodedHeaders.hasPseudoHeader(pseudoHeader) && decodedHeaders.pseudoHeader(pseudoHeader).empty()) {
      // There is no possible valid HTTP/2 request with an empty pseudo-header field value, so this is a protocol error.
      rejectMalformedRequest(streamId, "empty pseudo-header field value");
      return;
    }
  }
  if (decodedHeaders.hasPseudoHeader(PseudoHeader::Status) || decodedHeaders.hasPseudoHeader(PseudoHeader::Protocol)) {
    rejectMalformedRequest(streamId, "unexpected or unsupported pseudo-header field");
    return;
  }
  if (parsedMethod == http::kMethodInvalid) {
    const std::string_view methodValue = decodedHeaders.pseudoHeader(PseudoHeader::Method);
    if (methodValue.empty()) {
      rejectMalformedRequest(streamId, "missing :method pseudo-header field");
      return;
    }
    if (!std::ranges::all_of(methodValue, [](char ch) { return is_tchar(ch); })) {
      rejectMalformedRequest(streamId, "invalid :method pseudo-header field");
      return;
    }
    // Unknown extension methods are syntactically valid but unsupported by aeronet.
    log::debug("Unknown HTTP method received: {}", methodValue);
    rejectInvalidHead(it, http::StatusCodeNotImplemented, "Unsupported HTTP method");
    return;
  }
  if (parsedMethod == http::Method::CONNECT) {
    rejectMalformedRequest(streamId, "CONNECT requires :authority and forbids :scheme and :path");
    return;
  }
  rejectMalformedRequest(streamId, "missing or invalid :scheme or :path pseudo-header field");
}

void Http2ProtocolHandler::rejectInvalidHead(StreamsMap::iterator it, http::StatusCode status,
                                             std::string_view reason) {
  HttpRequestView& req = it->second.request->request;
  sendInMemoryResponse(req, req.makeResponse(status, reason));
  releaseStreamAfterResponse(it);
}

void Http2ProtocolHandler::rejectNotAcceptable(StreamsMap::iterator it) {
  HttpRequestView& req = it->second.request->request;
  onRequestCompleted(req, sendInMemoryResponse(req, req.makeResponse(http::StatusCodeNotAcceptable,
                                                                     "No acceptable content-coding available")));
  releaseStreamAfterResponse(it);
}

bool Http2ProtocolHandler::validateRequestTargetAndHost(StreamsMap::iterator it, std::string_view pathValue) {
  HttpRequestView& req = it->second.request->request;
  const bool isConnect = req._method == http::Method::CONNECT;
  if (isConnect) {
    // As over HTTP/1.1, the path of a CONNECT request is its target (it is recorded by the access log).
    req._pPath = req._pAuthority;
    req._pathLength = req._authorityLength;
  } else {
    // RFC 9113 §8.3.1: a :path starts with '/', except the '*' of OPTIONS. Another one is refused as over HTTP/1.1: the
    // middleware and the handlers check paths starting with '/', which "admin" would bypass for "/admin".
    if (pathValue.front() != '/' && (pathValue != "*" || req._method != http::Method::OPTIONS)) [[unlikely]] {
      rejectInvalidHead(it, http::StatusCodeBadRequest, "Invalid :path header - it must start with '/'");
      return false;
    }
    // Split :path at '?' to separate path from query string, mirroring HTTP/1.1 parsing. The decoder stores its value
    // in the storage now owned by the request (never in the static table), so in-place decoding is safe.
    char* pPath = const_cast<char*>(pathValue.data());
    if (!req.decodePath(pPath, pPath + pathValue.size())) [[unlikely]] {
      rejectInvalidHead(
          it, http::StatusCodeBadRequest,
          "Invalid :path header - unable to decode percent-encoded characters or path is not valid UTF-8");
      return false;
    }
  }

  // As over HTTP/1 (RFC 9112 §3.2), a request is refused when its host, from which the https redirect and the handlers
  // build URLs, is not uri-host [ ":" port ] (RFC 9110 §7.2): in its :authority (absent when empty, see above) or its
  // Host header field, which a request may send instead (RFC 9113 §8.3.1).
  const std::string_view authorityValue = req.authority();
  const std::string_view hostValue = req.headerValueOrEmpty(http::Host);
  if (!http::IsValidHostFieldValue(authorityValue) || !http::IsValidHostFieldValue(hostValue)) [[unlikely]] {
    rejectInvalidHead(it, http::StatusCodeBadRequest, "Invalid :authority or Host header");
    return false;
  }
  // Both must name the same host (RFC 9113 §8.3.1): a handler checking one of them would otherwise trust the other.
  // Only the :authority of a CONNECT is used, by the server itself.
  if (!isConnect && !authorityValue.empty() && !hostValue.empty() &&
      !http::IsSameHostAndPort(authorityValue, hostValue, req.scheme())) [[unlikely]] {
    rejectInvalidHead(it, http::StatusCodeBadRequest, "The Host header differs from :authority");
    return false;
  }
  return true;
}

bool Http2ProtocolHandler::parseDeclaredContentLength(uint32_t streamId, const HttpRequestView& req,
                                                      std::string_view contentLengthValue, bool endStream,
                                                      DeclaredBody& declaredBody) {
  const char* const pContentLengthBeg = contentLengthValue.data();
  const char* const pContentLengthEnd = pContentLengthBeg + contentLengthValue.size();
  const auto [ptr, errc] = std::from_chars(pContentLengthBeg, pContentLengthEnd, declaredBody.length);
  if (errc == std::errc::result_out_of_range) {
    declaredBody.tooLarge = true;
  } else if (errc != std::errc{} || ptr != pContentLengthEnd) {
    rejectMalformedRequest(streamId, "invalid content-length");
    return false;
  } else {
    declaredBody.tooLarge = exceedsBodyLimits(req, declaredBody.length);
  }
  if (endStream && (declaredBody.tooLarge || declaredBody.length != 0)) {
    rejectMalformedRequest(streamId, "non-zero content-length on a request without content");
    return false;
  }
  return true;
}

void Http2ProtocolHandler::prepareForRequestBody(StreamsMap::iterator it, DeclaredBody declaredBody) {
  // A declared body above the server limit is refused before it is received. A smaller one is allocated at once, so
  // that its DATA frames are appended without reallocating (and copying) the body as it grows. The allocation is capped
  // by the connection receive window: a client declaring a large body without sending it allocates no more.
  if (declaredBody.tooLarge) {
    rejectTooLargeBody(it);
    return;
  }
  StreamRequest& streamReq = *it->second.request;
  HttpRequestView& req = streamReq.request;
  // Its client may wait for 100 Continue before sending its body (RFC 9110 §10.1.1): it is sent unless the head alone
  // tells the answer, which then spares the body, as over HTTP/1.1.
  if (declaredBody.length != 0 && req.hasExpectContinue()) {
    const Router::RoutingResult routingResult = _pCtx->router.match(req.method(), req.path());
    const std::size_t knownBodySize =
        declaredBody.length == StreamRequest::kUnknownBodyLength ? 0 : declaredBody.length;
    if (answerBeforeHandler(it, routingResult, knownBodySize)) {
      return;
    }
    streamReq.requestMiddlewareRan = true;
    [[maybe_unused]] const ErrorCode err =
        _connection.sendHeaders(it->first, http::StatusCodeContinue, HeadersView{}, /*endStream=*/false);
    assert(err == ErrorCode::NoError && "sendHeaders cannot fail for a just-opened stream");
  }
  if (declaredBody.length != StreamRequest::kUnknownBodyLength) {
    streamReq.declaredBodyLength = declaredBody.length;
    streamReq.bodyBuffer.reserve(
        std::min(declaredBody.length, static_cast<std::size_t>(_connection.localSettings().connectionWindowSize)));
  }
  // The body is awaited from the client.
  it->second.deadline = streamIdleDeadline();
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

  // The body is bounded while it is received, by the server limit: the route limit, which cannot exceed it, is
  // checked once the request is routed.
  if (exceedsBodyLimits(streamReq.request, streamReq.bodyBuffer.size() + data.size())) {
    rejectTooLargeBody(it);
    return;
  }
  if (streamReq.bodyBuffer.size() + data.size() > streamReq.declaredBodyLength) {
    rejectMalformedRequest(streamId, "request body longer than its content-length");
    return;
  }

  // Accumulate body data
  streamReq.bodyBuffer.append(reinterpret_cast<const char*>(data.data()), data.size());

  // When the client attached request trailers, END_STREAM rides the trailing HEADERS block instead of the
  // final DATA frame; the body is then finalized and dispatched from onTrailersReceived.
  if (endStream) {
    finalizeRequestBodyAndDispatch(it);
  } else if (!data.empty()) {
    state.deadline = streamIdleDeadline();
  }
}

bool Http2ProtocolHandler::exceedsBodyLimits(const HttpRequestView& request, std::size_t bodySize) const {
  // The headers are only looked up for a body above the limit of the compressed size.
  return bodySize > _pCtx->config.maxBodyBytes ||
         (bodySize > _pCtx->config.decompression.maxCompressedBytes &&
          HttpCodec::WillDecompress(_pCtx->config.decompression, request.headers()));
}

void Http2ProtocolHandler::rejectTooLargeBody(StreamsMap::iterator it) {
  HttpRequestView& req = it->second.request->request;
  onRequestCompleted(req, sendInMemoryResponse(req, req.makeResponse(http::StatusCodePayloadTooLarge)));
  // A response without body is never deferred: the stream entry is released.
  assert(!it->second.pending);
  releaseStreamAfterResponse(it);
}

void Http2ProtocolHandler::rejectMalformedRequest(uint32_t streamId, std::string_view reason) {
  log::debug("Malformed HTTP/2 request on stream {}: {}", streamId, reason);
  _connection.resetMalformedStream(streamId);
}

void Http2ProtocolHandler::finalizeRequestBodyAndDispatch(StreamsMap::iterator it) {
  const uint32_t streamId = it->first;
  StreamRequest& streamReq = *it->second.request;
  HttpRequestView& req = streamReq.request;

  // A longer body was already rejected while received.
  assert(streamReq.bodyBuffer.size() <= streamReq.declaredBodyLength);
  if (streamReq.declaredBodyLength != StreamRequest::kUnknownBodyLength &&
      streamReq.bodyBuffer.size() != streamReq.declaredBodyLength) {
    rejectMalformedRequest(streamId, "request body shorter than its content-length");
    return;
  }

  // Set body on HttpRequestView, applying any request-body decompression.
  req._body = streamReq.bodyBuffer;

  if (!req._body.empty()) {
    const auto res = HttpCodec::MaybeDecompressRequestBody(_pCtx->decompressionState, _pCtx->config.decompression, req,
                                                           streamReq.bodyBuffer, _pCtx->sharedBuffers.buf);
    if (res.message != nullptr) {
      HttpResponse resp = req.makeResponse(res.status, res.message);
      if (res.status == http::StatusCodeUnsupportedMediaType) {
        // Lists the decoded codings, as the HTTP/1 error does (RFC 9110 §12.5.3).
        resp.headerAddLine(http::AcceptEncoding, internal::kSupportedAcceptEncoding);
      }
      onRequestCompleted(req, sendInMemoryResponse(req, std::move(resp)));
      releaseStreamAfterResponse(it);
      return;
    }
  }

  // The whole body is received: let the handlers read it with body() as well as with readBody() / readBodyAsync().
  req.installAggregatedBodyBridge(streamReq.bodyContext);

  dispatchRequest(it);
}

void Http2ProtocolHandler::onTrailersReceived(StreamsMap::iterator it, DecodedHeaders& trailers, bool endStream) {
  const uint32_t streamId = it->first;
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

  finalizeRequestBodyAndDispatch(it);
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
  } else {
    // Stream-level window update
    auto it = _streams.find(streamId);
    if (it != _streams.end() && it->second.tunnelUpstreamFd != kInvalidHandle) {
      _tunnelBridge->onTunnelWindowUpdate(it->second.tunnelUpstreamFd);
    }
  }
}

template <class PendingSend>
void Http2ProtocolHandler::deferSend(uint32_t streamId, PendingSend&& pendingSend) {
  StreamState& state = _streams[streamId];
  assert(!state.hasPendingSend());
  auto pendingWork = _pendingWorkPool.allocateAndConstructPoolPtr(std::forward<PendingSend>(pendingSend));
  _pendingSends.push_back(streamId);
  state.pending = std::move(pendingWork);
}

void Http2ProtocolHandler::releasePendingSend(uint32_t streamId, const StreamState& state) noexcept {
  if (!state.hasPendingSend()) {
    return;
  }
  const auto idIt = std::ranges::find(_pendingSends, streamId);
  assert(idIt != _pendingSends.end());
  _pendingSends.erase(idIt);
  if (const PendingStreamingSend* pending = state.streamingSend(); pending != nullptr) {
    const std::size_t retained = pending->body.size() + pending->trailersData.size();
    assert(retained <= _deferredOutputBytes);
    _deferredOutputBytes -= retained;
  }
}

Http2ProtocolHandler::StreamRequestPtr Http2ProtocolHandler::acquireRequest() {
  if (_recycledRequests.empty()) {
    return std::make_unique<StreamRequest>();
  }
  return _recycledRequests.pop_back_val();
}

void Http2ProtocolHandler::recycleRequest(StreamRequestPtr& pRequest) {
  if (!pRequest) {
    return;
  }
  // The limit may have been lowered by a configuration update: the requests kept beyond it are reused first.
  if (_recycledRequests.size() >= _pCtx->config.http2.maxRecycledRequests) {
    pRequest.reset();
    return;
  }
  pRequest->clear();
  _recycledRequests.push_back(std::move(pRequest));
}

void Http2ProtocolHandler::releaseStreamAfterResponse(StreamsMap::iterator it) {
  assert(it != _streams.end());
  recycleRequest(it->second.request);
  if (it->second.pending) {
    // The rest of the response waits for the client (flow-control credit, or the reads of the output holding its first
    // frames): the stream is closed once it is sent (flushPendingSends()).
    it->second.deadline = streamIdleDeadline();
    it->second.waitsForOutput = true;
  } else {
    closeAnsweredStream(it);
  }
}

Http2ProtocolHandler::StreamsMap::iterator Http2ProtocolHandler::closeAnsweredStream(StreamsMap::iterator it) {
  const uint32_t streamId = it->first;
  // Sending END_STREAM transitions a half-closed-remote stream to Closed, but send-path closure is finalized
  // explicitly so callbacks cannot invalidate protocol-handler iterators mid-send. Our state is released first: the
  // stream-closed callback then finds nothing to erase, which keeps the returned iterator valid.
  const StreamsMap::iterator nextIt = _streams.erase(it);
  if (_connection.finalizeSendClosedStream(streamId)) [[likely]] {
    return nextIt;
  }

  // The stream of a response is known to the connection until closed.
  const Http2Stream* pStream = _connection.getStream(streamId);
  assert(pStream != nullptr);
  if (pStream->canReceive()) {
    // The response is complete while the client still sends its request: ask it to stop, without error (RFC 9113 §8.1).
    _connection.sendRstStream(streamId, ErrorCode::NoError);
  }
  return nextIt;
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

ErrorCode Http2ProtocolHandler::sendFileBody(uint32_t streamId, FilePayload filePayload) {
  // A file body has no trailers (HttpResponse::trailerAddLine() requires an in-memory body, and the writer refuses them
  // after file()): its last DATA frame ends the stream.
  static constexpr bool kEndStreamAfterBody = true;
  const ErrorCode err = sendPendingFileBody(streamId, filePayload, kEndStreamAfterBody, fileReadBudget(1));
  if (err == ErrorCode::NoError && filePayload.length != 0) {
    deferSend(streamId, PendingFileSend{std::move(filePayload)});
  }
  return err;
}

ErrorCode Http2ProtocolHandler::sendPendingFileBody(uint32_t streamId, FilePayload& pending, bool endStreamAfterBody,
                                                    std::size_t maxBytes) {
  // Largest read of the file: its bytes are sent in as many DATA frames as needed, sharing its allocation. Reading
  // frame by frame would cost a read syscall and an allocation per 16 KiB (the default maximum frame size).
  static constexpr std::size_t kMaxReadSize = 256UL << 10U;  // 256 KiB

  // Its last DATA frame ends the stream: a file without bytes is answered by headers ending it.
  assert(pending.length != 0);

  while (pending.length != 0 && maxBytes != 0) {
    Http2Stream* pStream = _connection.getStream(streamId);
    // Stream cannot vanish during synchronous output buffer writes - only processInput
    // (which is not re-entered) can close/reset streams.
    assert(pStream != nullptr && "stream disappeared during synchronous file send loop");

    const int32_t streamWin = pStream->sendWindow();
    const int32_t connWin = _connection.connectionSendWindow();
    if (streamWin <= 0 || connWin <= 0) {
      break;  // wait for WINDOW_UPDATE
    }

    const std::size_t windowLimit = static_cast<std::size_t>(std::min(streamWin, connWin));
    const std::size_t chunkSize = std::min({pending.length, windowLimit, kMaxReadSize, maxBytes});

    // All min() inputs are > 0: pending.length and maxBytes (loop condition), windowLimit (checked > 0).
    assert(chunkSize != 0 && "chunkSize cannot be 0 when all inputs are positive");

    RawBytes buf(chunkSize);

    const std::size_t readCount = pending.file.readAt(std::span<std::byte>(buf.data(), chunkSize), pending.offset);
    if (readCount == 0 || readCount == File::kError) [[unlikely]] {
      log::error("HTTP/2 file payload short read at offset {}", pending.offset);
      return ErrorCode::InternalError;
    }

    buf.setSize(readCount);

    const bool lastBodyChunk = (readCount >= pending.length);
    const bool endStream = lastBodyChunk && endStreamAfterBody;

    // sendData cannot fail here: stream is valid (asserted above), flow control windows
    // are sufficient (chunkSize bounded by both), and stream state allows sending.
    [[maybe_unused]] const ErrorCode err = _connection.sendData(streamId, std::move(buf), 0UL, readCount, endStream);
    assert(err == ErrorCode::NoError && "sendData failed despite valid stream and sufficient flow control");

    pending.offset += readCount;
    pending.length -= readCount;
    maxBytes -= readCount;
  }

  return ErrorCode::NoError;
}

bool Http2ProtocolHandler::outputBlocksInput() const noexcept {
  // The high-water mark of processInput(): below it, the frames read are processed.
  return _connection.pendingOutputSize() >= _pCtx->config.maxOutboundBufferBytes;
}

void Http2ProtocolHandler::onOutputWritten(std::size_t bytesWritten) {
  assert(bytesWritten != 0);
  _lastOutputWrite = _pCtx->connections.now;
  if (_connection.outputHoldsData()) {
    _lastDataWrite = _lastOutputWrite;
  }
  _connection.onOutputWritten(bytesWritten);
  // A streaming handler writing the output while it runs uses its own stream, the credit of the connection and the
  // limits of its output, which the pending sends of the others would change: they resume at the end of processInput(),
  // in which it runs.
  if (!_pendingSends.empty() && !_connection.hasPendingOutput() && !_streamingHandlerRuns) {
    flushPendingSends();
  }
}

void Http2ProtocolHandler::flushPendingSends() {
  const auto nbPendingSends = _pendingSends.size();
  // The file sends share the read-ahead room (the streaming sends counted among them, which only lowers their share).
  const std::size_t fileReadShare = fileReadBudget(nbPendingSends);
  // Each stream sends as much as the credit left by the previous ones allows. When the credit of the connection does
  // not suffice for all of them, the next flush starts with the first one that the previous ones left without enough:
  // each gets its turn, whatever the others could send. A flush that sends nothing keeps the order (one also follows
  // the write of the output that used all the credit).
  auto nextFirstPos = nbPendingSends;
  bool creditUsed = false;
  for (decltype(_pendingSends)::size_type pos = 0; pos < _pendingSends.size();) {
    const uint32_t streamId = _pendingSends[pos];
    const auto it = _streams.find(streamId);
    // The streams closed or reset meanwhile forgot their pending send (see releasePendingSend()).
    assert(it != _streams.end() && _connection.getStream(streamId) != nullptr);
    StreamState& state = it->second;

    bool sent = false;
    bool progressed = false;
    // Without credit left on the connection, nothing can be sent on this stream, nor on the next ones.
    if (_connection.connectionSendWindow() > 0) {
      if (PendingFileSend* pFileSend = state.fileSend(); pFileSend != nullptr) {
        // File + trailers is unreachable via the public HttpResponse API (trailerAddLine
        // requires an in-memory body, which file() clears), so endStreamAfterBody is always true.
        constexpr bool endStreamAfterBody = true;
        const std::size_t lengthBefore = pFileSend->filePayload.length;
        const ErrorCode err = sendPendingFileBody(streamId, pFileSend->filePayload, endStreamAfterBody, fileReadShare);
        if (err != ErrorCode::NoError) [[unlikely]] {
          _pendingSends.erase(_pendingSends.begin() + pos);
          _streams.erase(it);
          _connection.sendRstStream(streamId, err);
          continue;
        }
        sent = pFileSend->filePayload.length == 0;
        progressed = pFileSend->filePayload.length != lengthBefore;
      } else {
        PendingStreamingSend& pending = *state.streamingSend();
        const std::size_t sizeBefore = pending.body.size();
        // Its trailers never wait without body: they are sent with its end.
        assert(sizeBefore != 0);
        sent = sendPendingStreamingBody(streamId, pending);
        progressed = pending.body.size() != sizeBefore;
      }
    }
    if (!sent) {
      // A flush follows any input, a PING for instance: only the bytes sent on the stream restart its idle time, or the
      // write that just drained the output, if it held frames of the stream (a flush only starts on an empty output, so
      // such a stream waited for it until now). The stream then waits for the output again, or for credit.
      if (progressed || state.waitsForOutput) {
        state.deadline = streamIdleDeadline();
      }
      state.waitsForOutput = progressed;
      if (creditUsed && nextFirstPos == nbPendingSends && _connection.connectionSendWindow() <= 0 &&
          _connection.getStream(streamId)->sendWindow() > 0) {
        nextFirstPos = pos;
      }
      creditUsed = creditUsed || progressed;
      ++pos;
      continue;
    }

    creditUsed = true;
    _pendingSends.erase(_pendingSends.begin() + pos);
    state.pending.reset();

    // Every call site that leaves a pending send (dispatchRequest, onAsyncTaskCompleted, handleStreamingRequest)
    // immediately follows up with releaseStreamAfterResponse(it), so it->second.hasRequest() is impossible.
    // CONNECT tunnels never have a pending send: tunnel bytes flow through injectTunnelData() → _connection.sendData()
    // directly, bypassing the deferred-send machinery entirely.
    assert(!state.hasRequest() && state.tunnelUpstreamFd == kInvalidHandle);

    // The deferred body completed outside frame processing (from onOutputWritten): the stream has no other active
    // state, finalize its connection-level lifecycle (active-stream accounting + retention).
    closeAnsweredStream(it);
  }
  // No stream is forgotten once the credit of the connection is used up, thus after the position found.
  if (nextFirstPos != nbPendingSends) {
    std::ranges::rotate(_pendingSends, _pendingSends.begin() + nextFirstPos);
  }
}

bool Http2ProtocolHandler::sendPendingStreamingBody(uint32_t streamId, PendingStreamingSend& pending) {
  // Try to send buffered body data.
  while (!pending.body.empty()) {
    // Stream cannot vanish during synchronous output buffer writes.
    Http2Stream* pStream = _connection.getStream(streamId);
    assert(pStream != nullptr && "stream disappeared during synchronous streaming send loop");

    const int32_t streamWin = pStream->sendWindow();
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
    [[maybe_unused]] ErrorCode err;
    if (lastBodyChunk) {
      // The DATA frames of the last chunk take over the storage (the body bytes do not move), the previous ones copy
      // their chunk, the storage having to outlive them.
      err = _connection.sendData(streamId, std::move(pending.storage), chunk, endStream);
    } else {
      err = _connection.sendData(streamId, chunk, endStream);
    }
    pending.body.remove_prefix(chunkSize);
    assert(chunkSize <= _deferredOutputBytes);
    _deferredOutputBytes -= chunkSize;
    // sendData cannot fail: stream is valid and chunkSize is bounded by both flow-control windows.
    assert(err == ErrorCode::NoError && "sendData failed despite valid stream and sufficient flow control");
  }

  // Body fully sent. Send trailers if present.
  if (!pending.trailersData.empty()) {
    const std::size_t trailersSize = pending.trailersData.size();
    HeadersView tv(std::string_view{pending.trailersData.data(), pending.trailersData.size()});
    // sendHeaders cannot fail: stream is valid (asserted) and in correct state
    // (we just successfully sent DATA on it).
    [[maybe_unused]] const ErrorCode sendErr =
        _connection.sendHeaders(streamId, http::StatusCode{}, tv, /*endStream=*/true);
    assert(sendErr == ErrorCode::NoError && "sendHeaders failed for trailers on a valid stream");
    assert(trailersSize <= _deferredOutputBytes);
    _deferredOutputBytes -= trailersSize;
  }
  return true;
}

void Http2ProtocolHandler::handleStreamingRequest(StreamsMap::iterator it, const Router::RoutingResult& routingResult) {
  static constexpr bool kStreaming = true;
  const uint32_t streamId = it->first;
  StreamState& state = it->second;
  HttpRequestView& request = state.request->request;
  const bool isHeadMethod = request.method() == http::Method::HEAD;

  // Create H2 transport and writer
  const RequestPipeline requestPipeline = _pCtx->requestPipeline();
  Http2WriterTransport transport(*_pCtx, _fd, _connection, streamId, requestPipeline, routingResult,
                                 _deferredOutputBytes);

  HttpMessage::Options opts;
  if (_pCtx->config.addTrailerHeader) {
    opts.addTrailerHeader();
  }
  if (isHeadMethod) {
    opts.setHeadMethod();
  }
  if (!_pCtx->config.http2.sendContentLengthHeader) {
    opts.setDoNotSendContentLengthHeader();
  }
  opts.setPrepared();

  // Negotiate compression has been done in onHeadersDecoded.
  HttpResponseWriter writer(transport, request, request.responsePossibleEncoding(), _pCtx->config.compression,
                            _pCtx->compressionState, _pCtx->config.globalHeaders.fullStringWithLastSep(), opts);

  bool handlerThrew = false;
  _streamingHandlerRuns = true;
  try {
    (*routingResult.streamingHandler())(request, writer);
  } catch (const std::exception& ex) {
    handlerThrew = true;
    log::error("HTTP/2 streaming handler exception on stream {}: {}", streamId, ex.what());
  } catch (...) {
    handlerThrew = true;
    log::error("HTTP/2 streaming handler unknown exception on stream {}", streamId);
  }
  if (!handlerThrew && !writer.finished()) {
    writer.end();
  }
  _streamingHandlerRuns = false;
  if (handlerThrew) {
    if (writer.headersPending()) {
      // Nothing was sent: answer like for any handler throwing.
      HttpResponse response = request.makeResponse(http::StatusCodeInternalServerError);
      requestPipeline.applyResponseMiddleware(request, response, routingResult.postMiddlewareRange(), kStreaming);
      finalizeAndSendResponse(it, std::move(response), routingResult.corsPolicy());
      return;
    }
    // Part of the response was sent.
    resetIncompleteStreamingResponse(it, ErrorCode::InternalError);
    return;
  }

  if (transport.overflowed()) {
    log::warn("HTTP/2 streaming response exceeded pending-output limit on stream {}", streamId);
    _pCtx->telemetry.counterAdd("aeronet.http2.responses.rejected_outbound_limit");
    resetIncompleteStreamingResponse(it, ErrorCode::EnhanceYourCalm);
    return;
  }
  if (writer.failed()) {
    // A compression or send error, a body not matching its declared length: as when the handler throws after the head.
    resetIncompleteStreamingResponse(it, ErrorCode::InternalError);
    return;
  }

  // Transfer any pending data from the transport to the stream's deferred-send state.
  if (transport.hasPendingFile()) {
    const ErrorCode err = sendFileBody(streamId, transport.extractPendingFile());
    if (err != ErrorCode::NoError) [[unlikely]] {
      // The file failed at its start, as for a buffered response.
      resetIncompleteStreamingResponse(it, err);
      return;
    }
  } else if (transport.hasPendingData()) {
    RawChars pendingBuffer = transport.extractPendingBuffer();
    // Moving the buffer below does not move its bytes.
    const std::string_view pendingBody = pendingBuffer;
    RawChars pendingTrailers = transport.extractPendingTrailers();
    _deferredOutputBytes += pendingBody.size() + pendingTrailers.size();
    deferSend(streamId, PendingStreamingSend{
                            .storage = HttpMessageData(std::move(pendingBuffer)),
                            .body = pendingBody,
                            .trailersData = std::move(pendingTrailers),
                        });
  }

  // The status sent, set by the handler or changed by the response middleware.
  onRequestCompleted(request, writer.status());
  releaseStreamAfterResponse(it);
}

void Http2ProtocolHandler::resetIncompleteStreamingResponse(StreamsMap::iterator it, ErrorCode errorCode) {
  const uint32_t streamId = it->first;
  // Recorded as a server error whatever its head, like a buffered response failing to be sent.
  onRequestCompleted(it->second.request->request, http::StatusCodeInternalServerError);
  _streams.erase(it);
  _connection.sendRstStream(streamId, errorCode);
}

void Http2ProtocolHandler::dispatchRequest(StreamsMap::iterator it) {
  const uint32_t streamId = it->first;
  HttpRequestView& req = it->second.request->request;

  // CONNECT requests establish a per-stream TCP tunnel (RFC 7540 §8.3).
  // Handle separately from normal request/response dispatch.
  if (req.method() == http::Method::CONNECT) {
    handleConnectRequest(streamId, req);
    it = _streams.find(streamId);
    if (it->second.tunnelUpstreamFd != kInvalidHandle) {
      // A successful CONNECT remains active until both sides of the tunnel close. A client with nothing to send ended
      // its side with its HEADERS: the upstream gets the end of its input, and may still answer.
      recycleRequest(it->second.request);
      if (tunnelClientEnded(streamId)) {
        _tunnelBridge->shutdownTunnelWrite(it->second.tunnelUpstreamFd);
      }
    } else if (!it->second.tunnelPending) {
      releaseStreamAfterResponse(it);
    }
    // A pending CONNECT keeps its request until onTunnelResolved().
    return;
  }

  // Validate required pseudo-headers
  assert(!req.path().empty() && "path should have been validated in onHeadersDecoded");

  const Router::RoutingResult routingResult = _pCtx->router.match(req.method(), req.path());
  if (answerBeforeHandler(it, routingResult, req._body.size())) {
    return;
  }

  // Arm per-route request deadline for sweep enforcement (async/streaming handlers). The client is no longer waited
  // for: this also ends the idle time of a request body.
  const std::chrono::milliseconds requestTimeout = routingResult.pathConfig().requestTimeout;
  it->second.deadline = DeadlineAfter(req.reqStart(), requestTimeout);

  if (HttpResponse response = RequestPipeline::CallRequestHandler(req, routingResult); !response.empty()) {
    sendPipelineResponse(it, routingResult, std::move(response));
    return;
  }

  if (routingResult.streamingHandler() != nullptr) {
    handleStreamingRequest(it, routingResult);
    return;
  }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  startAsyncHandler(it, routingResult);
#endif
}

bool Http2ProtocolHandler::answerBeforeHandler(StreamsMap::iterator it, const Router::RoutingResult& routingResult,
                                               std::size_t bodySize) {
  StreamRequest& streamReq = *it->second.request;
  HttpRequestView& req = streamReq.request;

  // Check path-specific HTTP/2 config
  if (routingResult.pathConfig().http2Enable == PathEntryConfig::Http2Enable::Disable) {
    onRequestCompleted(req, sendInMemoryResponse(req, req.makeResponse(http::StatusCodeNotFound)));
    releaseStreamAfterResponse(it);
    return true;
  }

  // Per-route request head size limit (already clamped against the global one, see Router::clampConfigs())
  if (req.headSpanSize() > routingResult.pathConfig().maxHeaderBytes) {
    onRequestCompleted(req, sendInMemoryResponse(req, req.makeResponse(http::StatusCodeRequestHeaderFieldsTooLarge)));
    releaseStreamAfterResponse(it);
    return true;
  }

  // Per-route body size limit (already clamped against the global one, see Router::clampConfigs())
  if (bodySize > routingResult.pathConfig().maxBodyBytes) {
    onRequestCompleted(req, sendInMemoryResponse(req, req.makeResponse(http::StatusCodePayloadTooLarge)));
    releaseStreamAfterResponse(it);
    return true;
  }

  // Handle OPTIONS and TRACE via shared protocol-agnostic code
  if (req.method() == http::Method::OPTIONS || req.method() == http::Method::TRACE) {
    // TRACE is never echoed over HTTP/2, whatever the policy: the request has no wire format to echo. The default
    // configuration (TRACE disabled) answers it 405, and does not list it in the Allow header of OPTIONS *.
    static constexpr SpecialMethodConfig kConfig{};
    HttpResponse result = ProcessSpecialMethods(req, _pCtx->router, kConfig, routingResult.corsPolicy(), {});
    if (!result.empty()) {
      finalizeAndSendResponse(it, std::move(result), routingResult.corsPolicy());
      return true;
    }
    // Not handled (e.g., not a preflight), fall through to normal processing
  }

  if (streamReq.requestMiddlewareRan) {
    // It ran before 100 Continue was sent. The parameters of the request point to its route, matched again since, which
    // a router update may have changed meanwhile: it is also checked again below.
    req.finalizeBeforeHandlerCall(routingResult.pathParams());
  } else if (HttpResponse shortCircuit = _pCtx->requestPipeline().runRequestMiddleware(
                 req, routingResult, routingResult.streamingHandler() != nullptr);
             !shortCircuit.empty()) {
    sendPipelineResponse(it, routingResult, std::move(shortCircuit));
    return true;
  }
  if (RequestPipeline::IsAnsweredWithoutHandler(req, routingResult)) {
    sendPipelineResponse(it, routingResult, RequestPipeline::AnswerWithoutHandler(req, routingResult));
    return true;
  }
  return false;
}

void Http2ProtocolHandler::sendPipelineResponse(StreamsMap::iterator it, const Router::RoutingResult& routingResult,
                                                HttpResponse&& response) {
  const bool streaming = routingResult.streamingHandler() != nullptr;
  _pCtx->requestPipeline().applyResponseMiddleware(it->second.request->request, response,
                                                   routingResult.postMiddlewareRange(), streaming);
  finalizeAndSendResponse(it, std::move(response), routingResult.corsPolicy());
}

void Http2ProtocolHandler::finalizeAndSendResponse(StreamsMap::iterator it, HttpResponse&& response,
                                                   const CorsPolicy* pCorsPolicy) {
  const uint32_t streamId = it->first;
  HttpRequestView& req = it->second.request->request;
  if (pCorsPolicy != nullptr) {
    (void)pCorsPolicy->applyToResponse(req, response);
  }
  req.prefinalizeHttpResponse(response, _pCtx->telemetry);
  response.finalizeHeadersAndBody();

  const auto [err, status] = sendResponse(req, std::move(response), pCorsPolicy);
  onRequestCompleted(req, err == ErrorCode::NoError ? status : http::StatusCodeInternalServerError);
  if (err == ErrorCode::NoError) [[likely]] {
    releaseStreamAfterResponse(it);
  } else {
    log::warn("HTTP/2 failed to send response on stream {}: {}", streamId, ErrorCodeName(err));

    _streams.erase(it);
    _connection.sendRstStream(streamId, err);
  }
}

void Http2ProtocolHandler::answerHttpsRedirect(StreamsMap::iterator it) {
  HttpRequestView& request = it->second.request->request;

  // Like for HTTP/1.1: bypasses routing, the request middleware and the body.
  RawChars& urlBuf = _pCtx->sharedBuffers.buf;
  HttpResponse response = ::aeronet::internal::HttpResponseAccess::MakeUnallocated();
  if (http::BuildHttpsRedirectUrl(urlBuf, request, _pCtx->config.httpsRedirect.targetPort)) {
    response = HttpResponse(_pCtx->config.httpsRedirect.statusCode);
    response.location(std::string_view(urlBuf));
  } else {
    // No (or empty) :authority and Host header: an absolute https URL cannot be constructed.
    response = request.makeResponse(http::StatusCodeBadRequest, "Missing Host header for HTTPS redirect");
  }
  onRequestCompleted(request, sendInMemoryResponse(request, std::move(response)));
  releaseStreamAfterResponse(it);
}

// ============================
// CONNECT tunnel methods
// ============================

void Http2ProtocolHandler::handleConnectRequest(uint32_t streamId, HttpRequestView& request) {
  const auto refuse = [this, &request](http::StatusCode statusCode, std::string_view reason) {
    onRequestCompleted(request, sendInMemoryResponse(request, request.makeResponse(statusCode, reason)));
  };
  // Per RFC 7540 §8.3, CONNECT uses :authority as the target (host:port).
  // authority-form requires a numeric port (RFC 9110 §9.3.6 / RFC 3986 port = *DIGIT). Reject anything
  // else (non-numeric or > 65535) up front with 400 instead of handing it to the resolver.
  const ConnectTarget target(request.authority());
  if (target.invalid()) {
    log::warn("HTTP/2 CONNECT stream {} malformed target: {}", streamId, request.authority());
    refuse(http::StatusCodeBadRequest, "Malformed CONNECT target");
    return;
  }

  // CONNECT is disabled unless the target is explicitly allowlisted or unrestricted access was requested with "*".
  if (!_pCtx->config.connectTargetAllowed(target.host)) {
    log::info("HTTP/2 CONNECT stream {} target {} not in allowlist", streamId, request.authority());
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
      establishTunnel(streamId, setup.upstreamFd);
      log::debug("HTTP/2 CONNECT tunnel established on stream {} → {}", streamId, request.authority());
      break;
    case ITunnelBridge::TunnelSetup::Status::Pending:
      // The server calls onTunnelResolved() once the target host name is resolved and connected. Until then, the client
      // may only send the credit it has left.
      _streams[streamId].tunnelPending = true;
      _connection.holdStreamRecvWindow(streamId);
      break;
    case ITunnelBridge::TunnelSetup::Status::Overloaded:
      log::warn("HTTP/2 CONNECT stream {} refused: too many targets being resolved", streamId);
      refuse(http::StatusCodeServiceUnavailable, "Too many CONNECT targets being resolved");
      break;
    default:
      assert(setup.status == ITunnelBridge::TunnelSetup::Status::Failed);
      log::warn("HTTP/2 CONNECT stream {} failed to connect to {}", streamId, request.authority());
      refuse(http::StatusCodeBadGateway, "Unable to connect to CONNECT target");
      break;
  }
}

void Http2ProtocolHandler::establishTunnel(uint32_t streamId, NativeHandle upstreamFd) {
  // Send 200 headers WITHOUT END_STREAM - the stream stays open for bidirectional DATA.
  [[maybe_unused]] ErrorCode err =
      _connection.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, /*endStream=*/false);
  assert(err == ErrorCode::NoError && "sendHeaders cannot fail for a just-opened CONNECT stream");

  // Track the tunnel mapping in the unified stream state.
  StreamState& state = _streams[streamId];
  state.tunnelUpstreamFd = upstreamFd;
  _tunnelUpstreams[upstreamFd] = streamId;

  // Recorded once answered, as over HTTP/1.1, not when its tunnel closes.
  onRequestCompleted(state.request->request, http::StatusCodeOK);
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
  auto it = _streams.find(streamId);
  assert(it != _streams.end() && it->second.tunnelPending);
  it->second.tunnelPending = false;

  establishTunnel(streamId, upstreamFd);
  log::debug("HTTP/2 CONNECT tunnel established on stream {} → {}", streamId, it->second.request->request.authority());

  // Forward what the client sent while the target was resolved, then drop the request. A failed write closes the
  // upstream, and the stream with it if the client ended its side: whether it did is known before.
  it = _streams.find(streamId);
  StreamState& state = it->second;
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
  it->second.tunnelPending = false;
  HttpRequestView& req = it->second.request->request;
  onRequestCompleted(req, sendInMemoryResponse(req, req.makeResponse(statusCode, reason)));
  releaseStreamAfterResponse(_streams.find(streamId));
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

bool Http2ProtocolHandler::responseExceedsPendingLimits(uint32_t streamId, const HttpResponse& response,
                                                        bool isHeadMethod) {
  const bool hasFile = !isHeadMethod && response.hasBodyFile();
  const std::string_view body = !isHeadMethod && !hasFile ? response.bodyInMemory() : std::string_view{};
  const std::string_view trailers = !isHeadMethod ? response.trailersFlatView() : std::string_view{};

  std::size_t deferredBodySize = 0;
  if (!body.empty()) {
    Http2Stream* pStream = _connection.getStream(streamId);
    assert(pStream != nullptr);
    const auto windowLimit =
        static_cast<std::size_t>(std::max(std::min(pStream->sendWindow(), _connection.connectionSendWindow()), 0));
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

Http2ProtocolHandler::SendResult Http2ProtocolHandler::sendResponse(HttpRequestView& request, HttpResponse&& response,
                                                                    const CorsPolicy* pCorsPolicy) {
  const bool isHeadMethod = request.method() == http::Method::HEAD;
  const uint32_t streamId = request.streamId();
  if (responseExceedsPendingLimits(streamId, response, isHeadMethod)) {
    log::warn(
        "Rejecting HTTP/2 response on stream {} at pending-output limit: response={} retained={} "
        "connection-limit={} stream-limit={}",
        streamId, response.bodyInMemory().size(), retainedOutboundBytes(), _pCtx->config.maxOutboundBufferBytes,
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

  // Finalize Date header
  CopyCRLFDateHeader(_pCtx->dateHeader.current(), response._data.data() + response.dateHeaderStartPos());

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

  // Send HEADERS frame (response headers)
  ErrorCode err = _connection.sendHeaders(streamId, response.status(), HeadersView(response.headersFlatViewWithDate()),
                                          endStreamOnHeaders, pGlobalHeaders);
  assert(err == ErrorCode::NoError && "sendHeaders cannot fail for a valid open stream");

  // Send DATA frame(s) with body if present.
  // For file payloads, stream the file content in chunks and respect flow control.
  if (hasBody) {
    if (hasFile) {
      assert(endStreamOnData && "file + trailers is not supported by the HttpResponse API");
      return {sendFileBody(streamId, std::move(*pFilePayload)), status};
    }
    // The body is sent from the storage of the response (its buffer, or its captured body), handed over to the
    // connection output or to a pending send without copying it: moving the storage does not move the body bytes.
    HttpMessageData storage = response.releaseMessageData();
    Http2Stream* pStream = _connection.getStream(streamId);
    assert(pStream != nullptr && "stream vanished between sendHeaders and the body send");
    const auto windowLimit =
        static_cast<std::size_t>(std::max(std::min(pStream->sendWindow(), _connection.connectionSendWindow()), 0));
    if (bodyView.size() <= windowLimit) {
      // Note: sendData() already handles splitting into multiple frames based on peer's maxFrameSize.
      err = _connection.sendData(streamId, std::move(storage), std::as_bytes(std::span<const char>(bodyView)),
                                 endStreamOnData);
      if (err == ErrorCode::NoError && hasTrailers) {
        // sendData() copies a small body into the batched output buffer, leaving the storage here, and otherwise
        // hands it over to the output: either way, the trailers stay alive while encoded.
        err = _connection.sendHeaders(streamId, http::StatusCode{}, trailersView, true);
      }
      return {err, status};
    }
    // A body exceeding the flow-control windows (e.g. any response larger than the peer's
    // SETTINGS_INITIAL_WINDOW_SIZE, 65535 by default) cannot be sent in one go: send what they allow now and keep the
    // remainder (plus any trailers) as a pending streaming send, flushed as WINDOW_UPDATEs arrive.
    PendingStreamingSend pendingSend{.storage = std::move(storage), .body = bodyView, .trailersData = {}};
    if (hasTrailers) {
      pendingSend.trailersData.assign(trailersFlatView);
    }
    _deferredOutputBytes += bodyView.size() + pendingSend.trailersData.size();
    [[maybe_unused]] const bool sent = sendPendingStreamingBody(streamId, pendingSend);
    assert(!sent && "a body exceeding the flow-control windows cannot be sent at once");
    deferSend(streamId, std::move(pendingSend));
    return {ErrorCode::NoError, status};  // trailers (if any) ride with the pending send
  }

  // Send trailers as a HEADERS frame with END_STREAM (RFC 9113 §8.1)
  if (hasTrailers && !hasFile) {
    // END_STREAM must be set on trailers
    err = _connection.sendHeaders(streamId, http::StatusCode{}, trailersView, true);
  }

  return {err, status};
}

http::StatusCode Http2ProtocolHandler::sendInMemoryResponse(HttpRequestView& request, HttpResponse&& response) {
  const SendResult sent = sendResponse(request, std::move(response), nullptr);
  assert(sent.err == ErrorCode::NoError && "only reading a file payload can fail");
  return sent.status;
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS

void Http2ProtocolHandler::startAsyncHandler(StreamsMap::iterator it, const Router::RoutingResult& routingResult) {
  const uint32_t streamId = it->first;
  StreamState& state = it->second;

  // Prepare the pending task entry, which owns the request while the coroutine runs (its address does not change).
  auto pendingPtr = _pendingWorkPool.allocateAndConstructPoolPtr(PendingAsyncTask{});
  PendingAsyncTask& pendingRef = std::get<PendingAsyncTask>(*pendingPtr);
  assert(state.hasRequest());
  pendingRef.streamRequest = std::move(state.request);
  HttpRequestView& req = pendingRef.streamRequest->request;

  // The path parameter names are owned by the router, which may be updated while the coroutine is suspended.
  req.pinPathParamKeys(pendingRef.pathParamKeys);

  // Store in the variant
  state.pending = std::move(pendingPtr);

  auto requestTask = RequestPipeline::CallAsyncHandler(*routingResult.sharedAsyncRequestHandler(), req);
  if (!requestTask.valid()) {
    // pendingRef is dangling once the pending task is released: use the restored request.
    HttpRequestView& restoredReq = ReleaseAsyncTask(state);
    HttpResponse response = restoredReq.makeResponse(http::StatusCodeInternalServerError, "Async handler inactive");
    _pCtx->requestPipeline().applyResponseMiddleware(restoredReq, response, routingResult.postMiddlewareRange(), false);
    finalizeAndSendResponse(it, std::move(response), routingResult.corsPolicy());
    return;
  }

  pendingRef.task.start(std::move(requestTask), routingResult.sharedAsyncRequestHandler(), routingResult.corsPolicy(),
                        routingResult.postMiddlewareRange(),
                        _pCtx->asyncResumePoster(_fd, _pConnectionState->generation), *_pCtx->threadPool);
  pendingRef.task.bind(req);

  // Run the coroutine (it starts suspended due to initial_suspend = suspend_always) until it completes or suspends to
  // wait for deferred work. It is then resumed by resumeAsyncTaskByHandle() when the work completes.
  if (!pendingRef.task.run()) {
    log::debug("HTTP/2 async handler suspended on stream {}", streamId);
    // Completes later: the router may be updated meanwhile.
    pendingRef.task.routeMayHaveChanged = true;
    return;
  }

  onAsyncTaskCompleted(streamId);
}

void Http2ProtocolHandler::resumeAsyncTask(uint32_t streamId) {
  auto it = _streams.find(streamId);
  // Only called from resumeAsyncTaskByHandle which just found the entry - cannot be absent.
  PendingAsyncTask* pAsync = it->second.asyncTask();
  assert(it != _streams.end() && pAsync != nullptr);

  if (pAsync->task.run()) {
    onAsyncTaskCompleted(streamId);
  }
}

void Http2ProtocolHandler::onAsyncTaskCompleted(uint32_t streamId) {
  auto it = _streams.find(streamId);
  assert(it != _streams.end());
  // Called from startAsyncHandler (just inserted) or resumeAsyncTask (just found) - cannot be absent.
  PendingAsyncTask* pAsync = it->second.asyncTask();
  assert(pAsync != nullptr);

  HttpRequestView& req = pAsync->streamRequest->request;
  HttpResponse resp = pAsync->task.takeResponse(req);
  const CorsPolicy* pCorsPolicy = pAsync->task.applyResponseMiddleware(_pCtx->requestPipeline(), req, resp);

  // Move the request back to the stream and free the pending variant, so that the response can store a deferred send.
  ReleaseAsyncTask(it->second);
  finalizeAndSendResponse(it, std::move(resp), pCorsPolicy);
}

HttpRequestView& Http2ProtocolHandler::ReleaseAsyncTask(StreamState& state) noexcept {
  PendingAsyncTask* pAsync = state.asyncTask();
  assert(pAsync != nullptr);
  state.request = std::move(pAsync->streamRequest);
  HttpRequestView& req = state.request->request;
  // Their names were copied to the task, released below.
  req._pathParams.clear();
  state.pending.reset();
  return req;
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
    resumeAsyncTask(pAsyncIt->first);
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
  return !_orphanedAsyncTasks.empty() || std::ranges::any_of(_streams, [](const auto& pair) {
    const auto* pAsync = pair.second.asyncTask();
    return pAsync != nullptr && pAsync->task.isAwaitingCallback();
  });
}

#endif  // AERONET_ENABLE_ASYNC_HANDLERS

void Http2ProtocolHandler::onRequestCompleted(HttpRequestView& request, http::StatusCode status) {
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
    _pCtx->emitRequestMetrics(request, status);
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

std::chrono::steady_clock::time_point Http2ProtocolHandler::streamIdleDeadline() const noexcept {
  // The time of the event loop iteration: no clock read per DATA frame.
  return DeadlineAfter(_pCtx->connections.now, _pCtx->config.http2.streamIdleTimeout);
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
  for (auto it = _streams.begin(); it != _streams.end();) {
    StreamState& streamState = it->second;
    if (streamState.deadline.time_since_epoch().count() == 0 || now <= streamState.deadline) {
      ++it;
      continue;
    }
    const uint32_t streamId = it->first;
    if (streamState.hasPendingSend()) {
      // A response whose frames wait in the output progresses as the client reads it. So does a response with credit of
      // its own: it waits for the output (a flush only starts once it is written) or for its turn with the credit of
      // the connection, used by the other streams. The wait of both restarts from the last write of DATA, whatever its
      // stream: a slow but steady reader keeps them, even when the output read ahead of the socket (see
      // fileReadBudget()), or the turns of the others, take longer than streamIdleTimeout.
      const Http2Stream* pStream = _connection.getStream(streamId);
      assert(pStream != nullptr);  // a stream with a pending send is open (see flushPendingSends())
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
    HttpResponse response = request.makeResponse(http::StatusCodeRequestTimeout);

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    // The deferred work of the task may still be running, using its coroutine frame and its request: keep them out of
    // the stream before answering, so that nothing the response stores in the stream can destroy them.
    orphanAsyncTask(streamState);
#endif
    const http::StatusCode status = sendInMemoryResponse(request, std::move(response));
    // The 408 has no body: it does not wait for flow-control credit, and it ends the stream (a request body still
    // received is then stopped with a NO_ERROR reset, see closeAnsweredStream()).
    assert(!streamState.hasPendingSend());
    onRequestCompleted(request, status);

    it = closeAnsweredStream(it);
  }

  _connection.reclaimOutputBufferMemory();

  // A client reading the output is alive, even if it sends nothing (its windows may be large enough for the whole
  // download): it is not pinged, and the acknowledgement of a PING may wait behind the output written before it.
  const Http2Connection::ProcessResult result =
      _connection.checkTimeouts(now, std::max(_pConnectionState->lastActivity, _lastOutputWrite));
  if (result.action == Http2Connection::ProcessResult::Action::Error) [[unlikely]] {
    log::debug("HTTP/2 connection fd # {} closed: {}", _fd, ConvertProcessResultErrorMsgToSv(result.errorMsg));
    _pCtx->telemetry.counterAdd(TimeoutCounterName(result.errorMsg));
    // The write of its GOAWAY must not resume the pending sends.
    onTransportClosing();
    return false;
  }
  return true;
}

std::unique_ptr<IProtocolHandler> CreateHttp2ProtocolHandler(::aeronet::internal::ServerContext& ctx,
                                                             ::aeronet::ConnectionState& connectionState,
                                                             NativeHandle fd, bool sendServerPrefaceForTls) {
  auto protocolHandler = std::make_unique<Http2ProtocolHandler>(ctx, connectionState, fd);
  if (sendServerPrefaceForTls) {
    // For TLS ALPN "h2", the server must send SETTINGS immediately after TLS handshake
    protocolHandler->connection().sendServerPreface();
  }
  return protocolHandler;
}

}  // namespace aeronet::http2
