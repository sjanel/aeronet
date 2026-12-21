// Native HTTP/2 client engine: drives a client-mode http2::Http2Connection (the same frame codec +
// HPACK bricks as the server) through HttpClient's synchronous transport / event-loop machinery.
// The whole translation unit is compiled out when HTTP/2 support is disabled.
#include "aeronet/http2-connection.hpp"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <system_error>

#include "aeronet/client-connection.hpp"
#include "aeronet/event.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-client-codec.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-message-common.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-error-code-name.hpp"
#include "aeronet/http2-event-sink.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg-strings.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/internal/http-response-access.hpp"
#include "aeronet/internal/response-streamer.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/response-body-sink.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "buffered-body.hpp"
#include "transport-io.hpp"

namespace aeronet::http2::internal {

namespace {

// Upper bound on the DATA bytes encoded into the output buffer per flush while uploading a request body.
// Flow-control windows can be large (the peer may grant hundreds of megabytes); without a cap the whole
// window would be copied into the output buffer at once. 64 KiB keeps memory bounded while amortizing the
// per-frame overhead (4 full frames at the default SETTINGS_MAX_FRAME_SIZE).
constexpr std::size_t kMaxDataBytesPerFlush = 64UL * 1024UL;

// Highest client-initiated stream id (31-bit space, odd ids only -- RFC 9113 §5.1.1).
constexpr uint32_t kMaxStreamId = 0x7FFFFFFFU;

}  // namespace

// Per-connection HTTP/2 client state: the client-mode Http2Connection (HPACK tables, flow-control
// windows, stream table) plus the bookkeeping of the single in-flight exchange. It travels with the
// pooled connection so a reused connection keeps its negotiated settings and HPACK dynamic tables.
//
// The engine is driven synchronously: HttpClient runs one exchange at a time, so exactly one stream is
// in flight per exchange (the connection still multiplexes housekeeping frames -- SETTINGS, PING,
// WINDOW_UPDATE, GOAWAY -- freely). Callbacks are installed once at construction and route into the
// per-exchange state below; the engine address is stable (heap-allocated behind ClientConnection).
class Http2ClientEngine : private EventSink {
 public:
  // First failure observed on the current exchange (first error wins; None when the exchange is healthy).
  enum class Failure : uint8_t {
    None,
    TooBig,         // response exceeded HttpClientConfig::maxResponseBytes, or a field section maxHeaderListSize
    Malformed,      // invalid :status, pseudo-header or content-length, body not matching it, connection-specific
                    // field, trailers not ending the stream, other stream error of the server
    StreamReset,    // peer sent RST_STREAM for our stream
    StreamRefused,  // peer sent GOAWAY with lastStreamId below our stream, or RST_STREAM(REFUSED_STREAM): request not
                    // processed (RFC 9113 §8.7)
    Sink,           // delivery to the ResponseBodySink failed (see ResponseStreamer::error())
  };

  // `received`: the frames already received on the connection (see ClientConnection).
  Http2ClientEngine(const Http2Config& config, uint32_t minReadChunkBytes, std::string_view received)
      : _conn(config, /*isServer=*/false), _minReadChunkBytes(minReadChunkBytes) {
    _conn.setEventSink(this);
    _inBuf.append(received);
  }

  [[nodiscard]] Http2Connection& conn() noexcept { return _conn; }

  // Prepare the per-exchange state and allocate the next (odd) stream id. `streamer` is the client's when it is active
  // (sink request), null otherwise: a final response with a body to come is delivered to it as it arrives, never one
  // without content (to a HEAD request, a 204, a 304), received whole.
  uint32_t beginExchange(HttpResponse& resp, RawChars& bodyBuf, std::size_t maxResponseBytes, bool headRequest,
                         aeronet::internal::ResponseStreamer* streamer) noexcept {
    _resp = &resp;
    _bodyBuf = &bodyBuf;
    _streamer = streamer;
    _maxResponseBytes = maxResponseBytes;
    _receivedBytes = 0;
    _contentLength = ResponseBodyInfo::kUnknownSize;
    _bodyBytes = 0;
    _contentType.clear();
    _streamId = _nextStreamId;
    _nextStreamId += 2;
    _failure = Failure::None;
    _streamClosed = false;
    _headersSeen = false;
    _finalHeadersSeen = false;
    _responseComplete = false;
    _streamingBody = false;
    _hasContentEncoding = false;
    _headRequest = headRequest;
    return _streamId;
  }

  // Detach the per-exchange state so late frames on the (now finished) stream cannot touch it.
  void endExchange() noexcept {
    _resp = nullptr;
    _bodyBuf = nullptr;
    _streamingBody = false;
  }

  [[nodiscard]] Failure failure() const noexcept { return _failure; }
  [[nodiscard]] bool streamClosed() const noexcept { return _streamClosed; }
  // Whether a HEADERS block of the response (interim or final) was received for the current exchange.
  [[nodiscard]] bool headersSeen() const noexcept { return _headersSeen; }
  // Whether the body of the current response is delivered to the streamer as it arrives.
  [[nodiscard]] bool streamingBody() const noexcept { return _streamingBody; }
  // Whether the response is fully received (END_STREAM seen). The stream itself may still be open on
  // our side when the server responded before the request body was fully uploaded (RFC 9113 §8.1).
  [[nodiscard]] bool responseComplete() const noexcept { return _responseComplete || _streamClosed; }
  [[nodiscard]] std::string_view contentType() const noexcept { return _contentType; }
  // Whether the body of the final response has a Content-Encoding. The one of a response without content describes the
  // content that a GET would receive.
  [[nodiscard]] bool codedBody() const noexcept { return _hasContentEncoding && !_bodyless; }

  [[nodiscard]] HttpClientErrc failureErrc() const noexcept {
    switch (_failure) {
      case Failure::TooBig:
        return HttpClientErrc::responseTooLarge;
      case Failure::Malformed:
        return HttpClientErrc::malformedResponse;
      case Failure::Sink:
        return _streamer->error();
      default:
        return HttpClientErrc::connectionClosed;  // StreamReset / StreamRefused: peer aborted the exchange
    }
  }

  // Send-side flow-control budget for `streamId`: min(stream window, connection window), never negative.
  [[nodiscard]] std::size_t sendWindow(uint32_t streamId) noexcept {
    const Http2Stream* pStream = _conn.getStream(streamId);
    if (pStream == nullptr) {
      return 0;
    }
    return static_cast<std::size_t>(std::max(std::min(pStream->sendWindow(), _conn.connectionSendWindow()), 0));
  }

  // Whether this pooled connection can host one more exchange: connection open (no GOAWAY in either
  // direction), stream-id space left, and the optional per-connection stream budget not exhausted.
  [[nodiscard]] bool reusable() const noexcept {
    if (!_conn.isOpen() || _goAwayReceived || _nextStreamId > kMaxStreamId) {
      return false;
    }
    return (_nextStreamId - 1U) / 2U < _conn.localSettings().maxStreamsPerConnection;
  }

  // Drain protocol input that arrived while this connection was idle. This is deliberately non-blocking:
  // a ReadReady result means all currently available TLS/application data was consumed. A frame can still be
  // arriving, like the DATA the peer sent on a stream reset by the last exchange before it received the RST_STREAM:
  // the next exchange processes its end. Refuse reuse when such a partial frame could be the prefix of a GOAWAY (its
  // header is incomplete or announces one); reconnecting before sending is the conservative choice for non-idempotent
  // requests.
  [[nodiscard]] bool prepareForReuse(Transport& transport, NativeHandle fd) {
    if (!reusable()) {
      return false;
    }

    // Most pool hits are quiet. Preserve the single raw socket probe used by HTTP/1.1 and avoid an
    // additional read/EAGAIN syscall unless the engine, TLS layer, or socket actually has input.
    if (_inBuf.empty() && !transport.hasPendingReadData() && !IsConnectionStale(fd)) {
      return true;
    }

    for (;;) {
      if (!_inBuf.empty()) {
        const auto processed = _conn.processInput(std::as_bytes(std::span<const char>(_inBuf.data(), _inBuf.size())));
        using Action = Http2Connection::ProcessResult::Action;
        if (processed.action == Action::Error) {
          log::error("HTTP/2 client: protocol error while draining pooled connection: {} ({})",
                     ErrorCodeName(processed.errorCode), ConvertProcessResultErrorMsgToSv(processed.errorMsg));
          return false;
        }
        if (processed.action == Action::Closed) {
          return false;
        }
        if (processed.bytesConsumed != 0) {
          _inBuf.erase_front(processed.bytesConsumed);
          if (!reusable()) {
            return false;
          }
          continue;
        }
      }

      const TransportResult res = aeronet::internal::ReadAppend(transport, _inBuf, _minReadChunkBytes);
      if (res.bytesProcessed != 0) {
        continue;
      }
      if (res.want == TransportHint::ReadReady) {
        // TlsTransport conservatively maps an unclean EOF with an empty OpenSSL error queue to
        // ReadReady. The final raw probe distinguishes that EOF from bytes that raced in after the
        // read, which are drained too.
        if (IsConnectionStale(fd)) {
          if (IsPeerClosed(fd)) {
            return false;
          }
          continue;
        }
        // Complete frames are all processed: the buffer holds at most the beginning of one.
        const auto partialFrame = std::as_bytes(std::span<const char>(_inBuf.data(), _inBuf.size()));
        return reusable() && (partialFrame.empty() || (partialFrame.size() >= FrameHeader::kSize &&
                                                       ParseFrameHeader(partialFrame).type() != FrameType::GoAway));
      }
      return false;
    }
  }

  // Flush the connection's pending output to the transport, pumping the event loop on would-block. Sets
  // `requestSent` as soon as any byte reaches the transport. While it waits for the transport, the frames the server
  // sends are read and processed: a server writing its response before it reads the rest of the request (full duplex,
  // RFC 9113 §8.1) waits for the client to read it, while the client waits for the server to read the request.
  [[nodiscard]] HttpClientErrc flushOutput(HttpClient& client, Transport& transport, NativeHandle fd,
                                           SteadyClock::time_point deadline, bool& requestSent) {
    StringViewBuffer& fragments = client._outputFragmentsScratch;
    while (_conn.hasPendingOutput()) {
      _conn.getPendingOutputFragments(fragments);

      assert(!fragments.empty());

      const TransportResult res = transport.write(fragments);
      if (res.bytesProcessed != 0) {
        _conn.onOutputWritten(res.bytesProcessed);
        requestSent = true;
      }
      if (res.want == TransportHint::Error) {
        return HttpClientErrc::writeError;
      }
      if (!_conn.hasPendingOutput() || (res.bytesProcessed != 0 && res.want == TransportHint::None)) {
        continue;
      }
      const EventBmp events =
          client.waitExchangeEvents(fd, aeronet::internal::InterestFor(res.want) | EventIn, deadline);
      if (events == 0U) {
        return HttpClientErrc::timeout;
      }
      if ((events & ~EventOut) != 0U) {
        // Readable, or an error / hang-up, that the read tells.
        if (const HttpClientErrc err = readAvailableInput(transport); err != HttpClientErrc::noError) {
          return err;
        }
      }
    }
    return HttpClientErrc::noError;
  }

  // Read the bytes the server sent and process their complete frames, without waiting for more: a partial frame stays
  // buffered. The frames they call for (WINDOW_UPDATE for DATA, SETTINGS and PING ACKs) are queued after the output.
  [[nodiscard]] HttpClientErrc readAvailableInput(Transport& transport) {
    do {
      const TransportResult res = aeronet::internal::ReadAppend(transport, _inBuf, _minReadChunkBytes);
      if (res.bytesProcessed == 0) {
        // Nothing to read yet, or the end of the input (an error or a hang-up signaled by the wait).
        return res.want == TransportHint::ReadReady || res.want == TransportHint::WriteReady
                   ? HttpClientErrc::noError
                   : HttpClientErrc::connectionClosed;
      }
      // All the complete frames, also those behind a GOAWAY, at which processInput() stops.
      for (std::size_t bufferedBytes = 0; !_inBuf.empty() && _inBuf.size() != bufferedBytes;) {
        bufferedBytes = _inBuf.size();
        if (const HttpClientErrc err = processBufferedInput(); err != HttpClientErrc::noError) {
          return err;
        }
      }
      // TLS may hold more decrypted bytes than read, which the readiness of the socket does not signal.
    } while (transport.hasPendingReadData());
    return HttpClientErrc::noError;
  }

  // Process the frames of the input buffer up to the first GOAWAY, and erase them: a partial frame stays buffered.
  // Frame effects surface through the callbacks.
  [[nodiscard]] HttpClientErrc processBufferedInput() {
    const auto processed = _conn.processInput(std::as_bytes(std::span<const char>(_inBuf.data(), _inBuf.size())));
    using Action = Http2Connection::ProcessResult::Action;
    if (processed.action == Action::Error) {
      log::error("HTTP/2 client: protocol error: {} ({})", ErrorCodeName(processed.errorCode),
                 ConvertProcessResultErrorMsgToSv(processed.errorMsg));
      return HttpClientErrc::malformedResponse;
    }
    // The connection is only closed by a connection error, after which the client drops it.
    assert(processed.action != Action::Closed);
    // Continue / OutputReady / GoAway: frames were handled (GOAWAY effects arrive via the callback).
    _inBuf.erase_front(processed.bytesConsumed);
    return HttpClientErrc::noError;
  }

  // Feed buffered / freshly read bytes to the connection until at least one frame is consumed, pumping
  // the event loop on would-block. Frame effects surface through the callbacks; unconsumed bytes (a
  // partial frame) stay in the engine's input buffer so nothing is lost across calls -- or exchanges, on
  // a pooled connection. Bytes already buffered are re-processed before reading: processInput stops
  // early at a GOAWAY frame, so complete frames may still be waiting behind it from a previous call.
  // With `awaitInput` (the answer to the bytes just written is expected, which takes a round trip at least), the first
  // read waits for the socket to become readable instead of failing with EAGAIN most of the time, unless TLS already
  // holds bytes that the (level-triggered) readiness of the socket does not signal.
  [[nodiscard]] HttpClientErrc readAndProcess(HttpClient& client, Transport& transport, NativeHandle fd,
                                              SteadyClock::time_point deadline, bool awaitInput) {
    for (;;) {
      if (!_inBuf.empty()) {
        const std::size_t bufferedBytes = _inBuf.size();
        const HttpClientErrc err = processBufferedInput();
        if (err != HttpClientErrc::noError || _inBuf.size() != bufferedBytes) {
          return err;
        }
        // Only a partial frame is buffered: fall through and read more.
      }
      if (awaitInput) {
        awaitInput = false;
        if (!transport.hasPendingReadData() && !client.waitExchangeIo(fd, EventIn, deadline)) {
          return HttpClientErrc::timeout;
        }
      }
      const TransportResult res = aeronet::internal::ReadAppend(transport, _inBuf, _minReadChunkBytes);
      if (res.bytesProcessed > 0) {
        continue;  // process what we just buffered
      }
      if (res.want != TransportHint::ReadReady && res.want != TransportHint::WriteReady) {
        // 0 bytes, no want => orderly close before the exchange completed.
        return HttpClientErrc::connectionClosed;
      }
      if (!client.waitExchangeIo(fd, aeronet::internal::InterestFor(res.want), deadline)) {
        return HttpClientErrc::timeout;
      }
    }
  }

 private:
  void setFailure(Failure failure) noexcept {
    if (_failure == Failure::None) {
      _failure = failure;
    }
  }

  void onHeadersDecoded(uint32_t streamId, DecodedHeaders& decodedHeaders, bool endStream) override {
    if (streamId != _streamId || _resp == nullptr) {
      return;  // foreign stream (push is disabled) or an exchange already detached: ignore
    }
    _headersSeen = true;
    // RFC 9113 §8.2.2, in any of the field sections of the response.
    if (decodedHeaders.hasConnectionSpecificField) {
      log::error("HTTP/2 client: response field section on stream {} with a connection-specific field", streamId);
      setFailure(Failure::Malformed);
      return;
    }
    bool finalHead = false;  // this block is the head of the final response (not an interim one, nor trailers)
    if (!_finalHeadersSeen) {
      // The head of a response (interim or final) has a :status, its only pseudo-header field (RFC 9113 §8.3.2).
      if (decodedHeaders.pseudoHeadersMask != DecodedHeaders::PseudoHeaderBit(PseudoHeader::Status)) {
        log::error("HTTP/2 client: response HEADERS on stream {} {}", streamId,
                   decodedHeaders.hasPseudoHeader(PseudoHeader::Status) ? "with a request pseudo-header field"
                                                                        : "without a :status");
        setFailure(Failure::Malformed);
        return;
      }

      const std::string_view statusValue = decodedHeaders.pseudoHeader(PseudoHeader::Status);
      const auto pBeg = statusValue.data();
      const auto pEnd = pBeg + statusValue.size();
      if (pEnd - pBeg != http::StatusCodeLen) {
        log::error("HTTP/2 client: response HEADERS on stream {} without a valid :status", streamId);
        setFailure(Failure::Malformed);
        return;
      }

      http::StatusCode statusCode;
      const auto [pActualEnd, err] = std::from_chars(pBeg, pEnd, statusCode);
      if (err != std::errc{} || pActualEnd != pEnd) {
        log::error("HTTP/2 client: response HEADERS on stream {} without a valid :status", streamId);
        setFailure(Failure::Malformed);
        return;
      }

      // 1xx interim block: skip it and await the final response headers, which cannot follow an interim block ending
      // the stream (RFC 9113 §8.1). HTTP/2 has no 101 (Switching Protocols) (RFC 9113 §8.6): it makes the response
      // malformed, as for nghttp2, instead of being skipped as an interim response.
      if (statusCode < 200) {
        if (statusCode < 100 || statusCode == http::StatusCodeSwitchingProtocols || endStream) {
          log::error("HTTP/2 client: invalid interim response {} on stream {}{}", statusValue, streamId,
                     endStream ? " (it ends the stream)" : "");
          setFailure(Failure::Malformed);
        }
        return;
      }
      _resp->status(statusCode);
      _finalHeadersSeen = true;
      finalHead = true;
      // A response that has no content (RFC 9110 §6.4.1) is counted against a length of zero: DATA holding content
      // makes it malformed, as for nghttp2. Its content-length describes another response: it is not checked against
      // the received DATA (RFC 9113 §8.1.1).
      _bodyless = _headRequest || statusCode == http::StatusCodeNoContent || statusCode == http::StatusCodeNotModified;
      if (_bodyless) {
        _contentLength = 0;
      }
    } else if (!endStream || decodedHeaders.hasPseudoHeaders()) {
      // A HEADERS block after the final head holds the trailers: it ends the stream, without pseudo-header fields
      // (RFC 9113 §8.1).
      log::error("HTTP/2 client: response trailers on stream {} {}", streamId,
                 endStream ? "with a pseudo-header field" : "not ending the stream");
      setFailure(Failure::Malformed);
      return;
    }

    // Count the received bytes of this header block (pseudo-header fields included)
    if (_receivedBytes + decodedHeaders.namesAndValuesSize > _maxResponseBytes) {
      log::error("HTTP/2 client: response headers on stream {} exceed maxResponseBytes", streamId);
      setFailure(Failure::TooBig);
      return;
    }
    _receivedBytes += decodedHeaders.namesAndValuesSize;

    if (!finalHead) {
      // Trailers, which end the stream, are discarded as by the HTTP/1.1 response parser: a recipient must not merge
      // them into the head (RFC 9110 §6.5.2), where a content-type or content-encoding trailer would replace the
      // description of the body, and set-cookie or location ones would reach the cookie jar and the redirects.
      endResponse(streamId);
      return;
    }

    // Each line of a repeated field stays a line of its own, as over HTTP/1.1 (see
    // DecodedHeaders::kFieldLineSeparator). The decoded views only live for this callback, so values are copied.
    for (const auto& [name, value] : decodedHeaders.headers) {
      assert(!name.empty());
      for (std::string_view lines = value;;) {
        const std::size_t separatorPos = lines.find(DecodedHeaders::kFieldLineSeparator);
        if (!addHeadField(streamId, name, lines.substr(0, separatorPos))) {
          return;
        }
        if (separatorPos == std::string_view::npos) {
          break;
        }
        lines.remove_prefix(separatorPos + 1);
      }
    }
    if (endStream) {
      endResponse(streamId);  // response head carrying END_STREAM
    } else if (_streamer != nullptr && !_bodyless) {
      // Final response head of a sink request, with a body to come: deliver it as it arrives, unless it is buffered. A
      // response without content is received whole, even when its HEADERS frame does not end the stream.
      if (_streamer->startResponse(*_resp, {.contentType = _contentType, .size = _contentLength}, _streamingBody) !=
          HttpClientErrc::noError) {
        setFailure(Failure::Sink);
      }
    }
  }

  // Add a field line of the head of the final response, failing the exchange when it is invalid. Regular header values
  // are preserved, except Content-Type and Content-Length which HttpResponse reconstructs via body(), mirroring the
  // HTTP/1.1 response parser: those of a response without content describe the content of another response (RFC 9110
  // §8.6, §9.3.2), and are kept as received. Names are already lower-case.
  bool addHeadField(uint32_t streamId, std::string_view name, std::string_view value) {
    if (name == http::ContentType) {
      // An invalid value is ignored, as by the HTTP/1.1 response parser: HttpResponse cannot hold it. Of repeated ones,
      // the last valid one describes the body.
      if (!IsValidContentType(value)) {
        return true;
      }
      if (!_bodyless) {
        _contentType.assign(value);
        return true;
      }
    } else if (name == http::ContentLength) {
      if (!_bodyless) {
        return parseContentLength(streamId, value);
      }
      // Not checked against the received DATA (RFC 9113 §8.1.1), but an invalid one is ignored, like a Content-Type.
      const char* const pBeg = value.data();
      const char* const pEnd = pBeg + value.size();
      std::size_t length = 0;
      if (const auto [ptr, err] = std::from_chars(pBeg, pEnd, length); err != std::errc{} || ptr != pEnd) {
        return true;
      }
    } else if (name == http::ContentEncoding) {
      _hasContentEncoding = true;
    }
    ::aeronet::internal::HttpResponseAccess::HeaderAddLineUnchecked(*_resp, LowerAsciiKey{name}, value);
    return true;
  }

  // Record the content-length of the final response, failing the exchange when it is invalid.
  bool parseContentLength(uint32_t streamId, std::string_view value) {
    const char* const pBeg = value.data();
    const char* const pEnd = pBeg + value.size();
    const auto [ptr, err] = std::from_chars(pBeg, pEnd, _contentLength);
    if (err != std::errc{} || ptr != pEnd || _contentLength == ResponseBodyInfo::kUnknownSize) {
      log::error("HTTP/2 client: response HEADERS on stream {} with an invalid content-length '{}'", streamId, value);
      _contentLength = ResponseBodyInfo::kUnknownSize;
      setFailure(Failure::Malformed);
      return false;
    }
    return true;
  }

  // END_STREAM received: the response is complete, with a body of the announced content-length (RFC 9113 §8.1.1).
  // Once the exchange failed (a sink that stopped the transfer, for instance), the body is no longer counted.
  void endResponse(uint32_t streamId) {
    _responseComplete = true;
    if (_failure == Failure::None && _contentLength != ResponseBodyInfo::kUnknownSize && _bodyBytes != _contentLength) {
      log::error("HTTP/2 client: response body on stream {} has {} bytes instead of its content-length {}", streamId,
                 _bodyBytes, _contentLength);
      setFailure(Failure::Malformed);
    }
  }

  void onData(uint32_t streamId, std::span<const std::byte> data, bool endStream) override {
    if (streamId != _streamId || _bodyBuf == nullptr) {
      return;
    }
    if (!_finalHeadersSeen) {
      // The content of a response follows its final head (RFC 9113 §8.1): DATA before it, with no HEADERS at all or
      // after interim ones only, makes the response malformed, even an empty one ending the stream. Otherwise it would
      // be returned with the default 200 status of HttpResponse, or put in front of the body of the final response.
      if (_failure == Failure::None) {
        log::error("HTTP/2 client: response DATA on stream {} before its final HEADERS", streamId);
        setFailure(Failure::Malformed);
      }
      return;
    }
    if (!data.empty() && _failure == Failure::None) {
      receiveBody(streamId, std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
    }
    if (endStream) {
      endResponse(streamId);
    }
  }

  void receiveBody(uint32_t streamId, std::string_view data) {
    _bodyBytes += data.size();
    if (_bodyBytes > _contentLength) {
      if (_bodyless) {
        log::error("HTTP/2 client: response DATA on stream {} of a response without content", streamId);
      } else {
        log::error("HTTP/2 client: response body on stream {} exceeds its content-length {}", streamId, _contentLength);
      }
      setFailure(Failure::Malformed);  // before delivering the excess to a sink
      return;
    }
    if (_streamingBody) {
      // A streamed body is not bounded by maxResponseBytes: it is consumed as it arrives.
      if (!_streamer->feed(data)) {
        setFailure(Failure::Sink);
      }
      return;
    }
    if (_receivedBytes + data.size() > _maxResponseBytes) {
      log::error("HTTP/2 client: response body on stream {} exceeds maxResponseBytes", streamId);
      setFailure(Failure::TooBig);
      return;
    }
    _receivedBytes += data.size();
    _bodyBuf->append(data);
  }

  void onStreamReset(uint32_t streamId, ErrorCode errorCode, bool byPeer) override {
    if (streamId != _streamId || _resp == nullptr) {
      return;  // the reset of a failed exchange, sent once it is detached
    }
    if (!byPeer) {
      // A stream error of the server: a field section above maxHeaderListSize (ENHANCE_YOUR_CALM, the only local reset
      // with this code), or a malformed one, a flow-control violation, a frame that the state of the stream forbids.
      log::error("HTTP/2 client: response on stream {} rejected ({})", streamId, ErrorCodeName(errorCode));
      setFailure(errorCode == ErrorCode::EnhanceYourCalm ? Failure::TooBig : Failure::Malformed);
    } else if (errorCode == ErrorCode::RefusedStream) {
      // Not processed by the server: HttpClient sends the request again on another connection.
      log::debug("HTTP/2 client: stream {} refused by peer", streamId);
      setFailure(Failure::StreamRefused);
    } else if (errorCode != ErrorCode::NoError || !_responseComplete) {
      // A server answering before the whole request was sent may stop its upload without error once the response is
      // complete: the response must not be discarded (RFC 9113 §8.1).
      log::error("HTTP/2 client: stream {} reset by peer ({})", streamId, ErrorCodeName(errorCode));
      setFailure(Failure::StreamReset);
    }
  }

  void onStreamClosed(uint32_t streamId) override {
    if (streamId == _streamId) {
      _streamClosed = true;
    }
  }

  void onGoAway(uint32_t lastStreamId, ErrorCode errorCode, std::string_view debugData) override {
    _goAwayReceived = true;
    if (_streamId > lastStreamId && !_streamClosed && _resp != nullptr) {
      log::debug("HTTP/2 client: stream {} refused by GOAWAY ({}{}{})", _streamId, ErrorCodeName(errorCode),
                 debugData.empty() ? "" : ": ", debugData);
      setFailure(Failure::StreamRefused);
    }
  }

  void onWindowUpdate([[maybe_unused]] uint32_t streamId, [[maybe_unused]] uint32_t increment) override {}

  Http2Connection _conn;
  HttpResponse* _resp{nullptr};  // response of the in-flight exchange (null between exchanges)
  RawChars* _bodyBuf{nullptr};   // borrowed body accumulator (HttpClient::responseBuffer())
  aeronet::internal::ResponseStreamer* _streamer{nullptr};  // sink delivery of the in-flight exchange, if any
  RawChars _inBuf;          // frame input accumulator; persists so a partial frame survives exchanges
  RawChars32 _contentType;  // owned copy of the response Content-Type value (views die with decode)
  std::size_t _receivedBytes{0};
  std::size_t _maxResponseBytes{0};
  std::size_t _contentLength{ResponseBodyInfo::kUnknownSize};  // of the final response, when checked against its body
  std::size_t _bodyBytes{0};                                   // DATA bytes received for the final response
  uint32_t _streamId{0};                                       // stream id of the in-flight exchange
  uint32_t _nextStreamId{1};                                   // next client-initiated (odd) stream id
  uint32_t _minReadChunkBytes;
  Failure _failure{Failure::None};
  bool _streamClosed{false};
  bool _headersSeen{false};         // a response HEADERS block (interim or final) was received
  bool _finalHeadersSeen{false};    // a non-interim (>= 200) response HEADERS block was received
  bool _responseComplete{false};    // END_STREAM received for the response (see responseComplete())
  bool _streamingBody{false};       // the body of the response goes to _streamer (see streamingBody())
  bool _headRequest{false};         // the in-flight request is a HEAD
  bool _bodyless{false};            // the final response has no content, whatever its content-length
  bool _hasContentEncoding{false};  // the final response has a content-encoding line
  bool _goAwayReceived{false};
};

}  // namespace aeronet::http2::internal

namespace aeronet::internal {

ClientConnection::ClientConnection(Type type) noexcept : _type(type) {}

ClientConnection::ClientConnection(const HttpClientConfig& config, std::string_view received)
    : _h2(std::make_unique<http2::internal::Http2ClientEngine>(config.http2, config.minReadChunkBytes, received)),
      _type(Type::Http2) {}

ClientConnection::ClientConnection(ClientConnection&&) noexcept = default;
ClientConnection& ClientConnection::operator=(ClientConnection&&) noexcept = default;
ClientConnection::~ClientConnection() = default;

void ClientConnection::reset() noexcept {
  _h2.reset();
  _type = Type::Empty;
  _keepAlive = false;
  _unanswered = Unanswered::No;
}

bool ClientConnection::canTakeAnotherStream() const noexcept { return _type != Type::Http2 || _h2->reusable(); }

bool ClientConnection::prepareForReuse(Transport& transport, NativeHandle fd) {
  return _type == Type::Http2 && _h2->prepareForReuse(transport, fd);
}

// The stream of one exchange: sends the request, awaits the response, then closes the stream. The methods sending the
// request return the error of a request that cannot be sent, a failure of the client. The I/O errors, which may tell
// that the server closed the connection, are kept apart in ioError().
class ClientConnection::Http2Exchange {
 public:
  using Engine = http2::internal::Http2ClientEngine;

  Http2Exchange(HttpClient& client, Engine& engine, Transport& transport, NativeHandle fd, const HttpRequest& req,
                uint32_t streamId, SteadyClock::time_point ioDeadline, bool& requestSent) noexcept
      : _client(client),
        _engine(engine),
        _transport(transport),
        _req(req),
        _requestSent(requestSent),
        _ioDeadline(ioDeadline),
        _fd(fd),
        _streamId(streamId),
        _endStreamSent(req.bodyLength() == 0) {}

  [[nodiscard]] HttpClientErrc ioError() const noexcept { return _ioError; }

  // Send the head of the request (plus the preface / housekeeping frames), its body, then its trailers. The response is
  // read as it arrives whenever the transport makes the upload wait (see flushOutput()). Once complete, an early
  // response (RFC 9113 §8.1: the server answers before the whole request was uploaded) stops the upload, like a failure
  // of the exchange: finalizeStream() aborts the leftover half-open stream.
  [[nodiscard]] HttpClientErrc sendRequest() {
    HttpClientErrc err = sendRequestHead();
    if (err == HttpClientErrc::noError) {
      err = sendRequestBody();
    }
    if (err == HttpClientErrc::noError && _req.trailersSize() != 0 && ongoing()) {
      err = sendRequestTrailers();
    }
    return err;
  }

  // Pump frames until the response is fully received (or the exchange fails). Its first bytes take a round trip at
  // least: the first read waits for them.
  void awaitResponse() {
    for (bool awaitInput = true; ongoing(); awaitInput = false) {
      // Flush housekeeping frames first (WINDOW_UPDATE for received DATA, SETTINGS ack) so a server
      // streaming a large response is never stalled on flow control.
      flush();
      if (_ioError == HttpClientErrc::noError) {
        read(awaitInput);
      }
    }
  }

  // Close the stream of an exchange without I/O error, detached from the engine so that the callbacks fired here have
  // nothing to touch, then flush the last frames so that the pooled connection is clean: returns whether it is, which
  // never affects the response. `streamErr` is the failure confined to the stream, if any.
  // A stream that did not close through the frame-receive path needs explicit closure. A failed one is reset, which
  // stops the response (RST_STREAM with PROTOCOL_ERROR for a malformed one, CANCEL otherwise): the DATA the server sent
  // meanwhile is ignored when it arrives. Otherwise, finalize a stream whose final END_STREAM went out through the
  // send path (via HEADERS, the last DATA frame, or the trailing HEADERS block), or abort the still-open half with
  // RST_STREAM(NO_ERROR) -- an early response left the upload unfinished (RFC 9113 §8.1). All keep the pooled
  // connection's active-stream accounting exact.
  [[nodiscard]] bool finalizeStream(HttpClientErrc streamErr) {
    if (!_engine.streamClosed()) {
      http2::Http2Connection& conn = _engine.conn();
      if (streamErr != HttpClientErrc::noError) {
        conn.sendRstStream(_streamId, _engine.failure() == Engine::Failure::Malformed ? http2::ErrorCode::ProtocolError
                                                                                      : http2::ErrorCode::Cancel);
      } else if (_endStreamSent) {
        conn.finalizeSendClosedStream(_streamId);
      } else {
        conn.sendRstStream(_streamId, http2::ErrorCode::NoError);
      }
    }
    flush();
    return _ioError == HttpClientErrc::noError;
  }

 private:
  // Whether the response is still to receive, without any failure.
  [[nodiscard]] bool ongoing() const noexcept {
    return _ioError == HttpClientErrc::noError && _engine.failure() == Engine::Failure::None &&
           !_engine.responseComplete();
  }

  void flush() { _ioError = _engine.flushOutput(_client, _transport, _fd, _ioDeadline, _requestSent); }

  void read(bool awaitInput) { _ioError = _engine.readAndProcess(_client, _transport, _fd, _ioDeadline, awaitInput); }

  [[nodiscard]] HttpClientErrc sendRequestHead() {
    // The global headers of the configuration are already part of the request (see HttpClient::makeRequest()): they
    // are not added again, so that a header removed from the request (Authorization on a redirect to another origin,
    // for instance) is not sent. The cookies of the jar are sent besides the Cookie header of the request, if any.
    const http2::ErrorCode err = _engine.conn().sendRequestHeaders(
        _streamId, _req.method(), _req.isTlsRequest(), _req.target(), _req.hostHeaderValue(),
        HeadersView(_req.headersFlatView()), _endStreamSent, _client.requestCookies());
    if (err != http2::ErrorCode::NoError) {
      log::error("HTTP/2 client: cannot open stream {} to {} ({})", _streamId, _req.originKey(), ErrorCodeName(err));
      return HttpClientErrc::connectionClosed;
    }
    flush();
    return HttpClientErrc::noError;
  }

  // Send the body under send flow control. It is either held in memory (inlined or captured) or a captured file, read
  // in flow-control-bounded chunks (never fully materialized in memory).
  [[nodiscard]] HttpClientErrc sendRequestBody() {
    http2::Http2Connection& conn = _engine.conn();
    const std::size_t bodyLen = _req.bodyLength();
    const FilePayload* const pFilePayload = _req.filePayloadPtr();
    const std::string_view body = _req.bodyInMemory();  // empty for a file
    // The trailers ride in a trailing HEADERS block that carries END_STREAM (RFC 9113 §8.1): it is then held back.
    const bool hasTrailers = _req.trailersSize() != 0;
    std::size_t bodyOff = 0;
    while (bodyOff < bodyLen && ongoing()) {
      const std::size_t window = _engine.sendWindow(_streamId);
      if (window == 0) {
        // Flow-control stall: pump the connection until the server grants more window. The frames that its frames call
        // for (SETTINGS and PING ACKs, WINDOW_UPDATE for the DATA of an early response) go out first: its credit may
        // wait for them, like the one of a server window below 65535, which applies once the SETTINGS are acknowledged.
        if (conn.hasPendingOutput()) {
          flush();
        } else {
          read(/*awaitInput=*/false);
        }
        continue;
      }
      const std::size_t chunkSize = std::min({
          bodyLen - bodyOff,
          window,
          http2::internal::kMaxDataBytesPerFlush,
          static_cast<std::size_t>(conn.peerSettings().maxFrameSize),
      });
      const bool endStream = bodyOff + chunkSize == bodyLen && !hasTrailers;
      const bool sent = pFilePayload != nullptr ? sendFileChunk(*pFilePayload, bodyOff, chunkSize, endStream)
                                                : sendChunk(body.substr(bodyOff, chunkSize), endStream);
      if (!sent) {
        return HttpClientErrc::writeError;
      }
      _endStreamSent = endStream;
      bodyOff += chunkSize;
      flush();
    }
    return HttpClientErrc::noError;
  }

  [[nodiscard]] bool sendChunk(std::string_view chunk, bool endStream) {
    return dataSent(_engine.conn().sendData(_streamId, std::as_bytes(std::span<const char>(chunk.data(), chunk.size())),
                                            endStream));
  }

  [[nodiscard]] bool sendFileChunk(const FilePayload& filePayload, std::size_t bodyOff, std::size_t chunkSize,
                                   bool endStream) {
    const auto [pData, err] = _engine.conn().sendDataInline(_streamId, chunkSize, endStream);
    if (!dataSent(err)) {
      return false;
    }
    // The DATA frame header already declares chunkSize payload bytes: a short read (file truncated under us) or an
    // I/O error would leave stale buffer bytes in that frame. Fail before it is flushed - the connection is then
    // dropped along with its unsent output.
    const std::size_t fileOff = filePayload.offset + bodyOff;
    if (filePayload.file.readAt(std::span<std::byte>(pData, chunkSize), fileOff) != chunkSize) {
      log::error("HTTP/2 client: reading request file body on stream {} failed (offset={}, remaining={})", _streamId,
                 fileOff, filePayload.length - bodyOff);
      return false;
    }
    return true;
  }

  [[nodiscard]] bool dataSent(http2::ErrorCode err) const {
    if (err != http2::ErrorCode::NoError) {
      log::error("HTTP/2 client: sending DATA on stream {} failed ({})", _streamId, ErrorCodeName(err));
      return false;
    }
    return true;
  }

  // Send the trailers once the whole body has gone out.
  [[nodiscard]] HttpClientErrc sendRequestTrailers() {
    const http2::ErrorCode err =
        _engine.conn().sendRequestHeaders(_streamId, _req.method(), _req.isTlsRequest(), {}, {},
                                          HeadersView(_req.trailersFlatView()), /*endStream=*/true);
    if (err != http2::ErrorCode::NoError) {
      log::error("HTTP/2 client: sending trailers on stream {} failed ({})", _streamId, ErrorCodeName(err));
      return HttpClientErrc::writeError;
    }
    _endStreamSent = true;
    flush();
    return HttpClientErrc::noError;
  }

  HttpClient& _client;
  Engine& _engine;
  Transport& _transport;
  const HttpRequest& _req;
  bool& _requestSent;
  SteadyClock::time_point _ioDeadline;
  NativeHandle _fd;
  uint32_t _streamId;
  HttpClientErrc _ioError{HttpClientErrc::noError};
  bool _endStreamSent;  // our side of the stream is closed, through HEADERS, DATA, or trailers (see finalizeStream())
};

HttpClientResult ClientConnection::exchangeForHttp2(HttpClient& client, Transport& transport, NativeHandle fd,
                                                    const HttpRequest& req, SteadyClock::time_point ioDeadline,
                                                    bool& requestSent) {
  using Failure = http2::internal::Http2ClientEngine::Failure;
  assert(_h2 != nullptr);
  auto& engine = *_h2;
  const HttpClientConfig& config = client.config();
  _keepAlive = false;
  _unanswered = Unanswered::No;

  // Fresh connection: queue the client connection preface (magic + SETTINGS + connection WINDOW_UPDATE);
  // no-op on a pooled connection. The preface bytes ride the same flush as the first HEADERS frame, and
  // the request is sent without waiting for the server's SETTINGS (RFC 9113 §3.4).
  engine.conn().sendClientPreface();

  RawChars& bodyBuf = client.responseBuffer();
  bodyBuf.clear();  // reuse the buffer's allocation across requests

  HttpResponse resp;
  ResponseStreamer& streamer = client._streamer;
  const uint32_t streamId =
      engine.beginExchange(resp, bodyBuf, config.maxResponseBytes, req.method() == http::Method::HEAD,
                           streamer.active() ? &streamer : nullptr);
  Http2Exchange exchange(client, engine, transport, fd, req, streamId, ioDeadline, requestSent);
  if (const HttpClientErrc sendErr = exchange.sendRequest(); sendErr != HttpClientErrc::noError) {
    engine.endExchange();
    return std::unexpected(sendErr);
  }
  exchange.awaitResponse();
  const HttpClientErrc ioErr = exchange.ioError();

  // A failure confined to the stream (stopped by the sink, malformed or too large response, stream reset by the server,
  // truncated content coding) leaves the connection usable. The end of a streamed body is signaled before detaching
  // the exchange (a truncated content coding fails here).
  const bool streamedBody = engine.streamingBody();
  HttpClientErrc streamErr = HttpClientErrc::noError;
  if (ioErr == HttpClientErrc::noError) {
    if (engine.failure() != Failure::None) {
      streamErr = engine.failureErrc();
    } else if (streamedBody && !streamer.finish(resp)) {
      streamErr = streamer.error();
    }
  }
  // The server closed or reset the connection, or refused the stream, before any HEADERS of the response (see
  // closedUnanswered() and refused()).
  const bool streamRefused = engine.failure() == Failure::StreamRefused;
  if (!engine.headersSeen()) {
    if (ioErr == HttpClientErrc::noError && streamRefused) {
      _unanswered = Unanswered::Refused;
    } else if (ioErr == HttpClientErrc::connectionClosed || ioErr == HttpClientErrc::writeError) {
      _unanswered = Unanswered::Closed;
    }
  }
  engine.endExchange();
  if (ioErr != HttpClientErrc::noError) {
    return std::unexpected(ioErr);  // the connection is in an unknown state: never reused
  }

  // A refused stream drops the connection: its refusal is usually tied to it (its server at an output or stream limit),
  // and a request sent again right away on it would most likely be refused again.
  _keepAlive = exchange.finalizeStream(streamErr) && engine.reusable() && !streamRefused;
  if (streamErr != HttpClientErrc::noError) {
    return std::unexpected(streamErr);
  }
  if (streamedBody) {
    return resp;
  }

  BufferedBody body{.data = bodyBuf, .pOwner = &bodyBuf};
  if (config.decompression.enable && engine.codedBody()) {
    HttpClientCodec& codec = client._codec;
    const HttpClientErrc decodeErr = DecodeBufferedBody(
        {
            .pState = &codec.decompressionState,
            .pConfig = &config.decompression,
            .pOut = &codec.decompressOut,
            .pTmp = &codec.decompressTmp,
        },
        resp, body);
    if (decodeErr != HttpClientErrc::noError) {
      return std::unexpected(decodeErr);
    }
  }
  if (streamer.active()) {
    // Received whole: the body stays in the scratch buffers, delivered by HttpClient if it is the final response.
    streamer.setBufferedBody(body.data, engine.contentType());
  } else {
    InstallBufferedBody(resp, body, engine.contentType());
  }
  return resp;
}

}  // namespace aeronet::internal
