#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include "aeronet/connection-state.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-request-dispatch.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-error-code-name.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/router.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/writer-transport.hpp"

namespace aeronet::http2 {

/// HTTP/2 transport backend for HttpResponseWriter.
/// Emits HEADERS and DATA frames on an HTTP/2 stream, buffering data when flow-control windows are exhausted.
///
/// The frames join the output of the connection, written to the socket once the handler returns, or while it runs each
/// time kMinWriteSize more bytes wait: the length of a response is not bounded by the memory that its stream and its
/// connection may retain, and a small one is still written at once, along with those of the other streams.
///
/// After the streaming handler returns, the caller must check hasPendingData()
/// and transfer any remaining buffer/trailers/file into the protocol handler's
/// pending-send maps for deferred flushing.
class Http2WriterTransport final : public IWriterTransport {
 public:
  /// The server context, the connection, the pipeline and the routing result of the request must outlive the transport.
  /// So must the stream: no frame is processed while the handler runs, it stays open.
  /// @param fd The socket of the connection. Without one (kInvalidHandle), the owner of the protocol handler writes its
  ///        output once the streaming handler returned.
  /// @param existingDeferredBytes The bytes retained by the pending sends of the other streams, which must not change
  ///        while the handler runs (see Http2ProtocolHandler::onOutputWritten()).
  Http2WriterTransport(::aeronet::internal::ServerContext& ctx, NativeHandle fd, Http2Connection& connection,
                       Http2Stream& stream, const RequestPipeline& pipeline, const Router::RoutingResult& routingResult,
                       std::size_t existingDeferredBytes)
      : _pCtx(&ctx),
        _pConnection(&connection),
        _pStream(&stream),
        _pPipeline(&pipeline),
        _pRoutingResult(&routingResult),
        _existingDeferredBytes(existingDeferredBytes),
        _maxConnectionPendingBytes(ctx.config.maxOutboundBufferBytes),
        _maxStreamPendingBytes(connection.localSettings().maxStreamPendingBytes),
        _fd(fd) {}

  void prepareHead(HttpResponse& response, const HttpRequestView& req) override {
    _pPipeline->prepareStreamingHead(req, response, _pRoutingResult->postMiddlewareRange(),
                                     _pRoutingResult->corsPolicy());
  }

  bool emitHeaders(HttpResponse& response, [[maybe_unused]] const HttpRequestView& req,
                   [[maybe_unused]] std::size_t declaredLength, bool isHead) override {
    _isHead = isHead;

    response.finalizeHeadersAndBody();

    if (!reserveConnectionCapacity(FrameHeader::kSize + response.headersFlatViewWithDate().size())) {
      return false;
    }

    // END_STREAM is sent by emitEnd(), the writer not knowing when the head is sent whether more data follows. A file
    // body is complete when its head is sent (the writer refuses writes and trailers after file(), and does not call
    // emitEnd()): the protocol handler sends its bytes, the last DATA frame ending the stream. A file without bytes to
    // send (HEAD request, empty file or slice) has no DATA frame: its HEADERS end the stream.
    FilePayload* pFilePayload = response.filePayloadPtr();
    const bool hasFileBody = pFilePayload != nullptr && !isHead && pFilePayload->length != 0;
    const bool endStream = pFilePayload != nullptr && !hasFileBody;

    // The Date header (same as sendResponse path) is the one of the time the headers are emitted.
    const ErrorCode err =
        sendHeaders(response.status(), response.headers(), endStream, {_pCtx->dateHeader.current(), RFC7231DateStrLen});
    if (err != ErrorCode::NoError) {
      log::error("HTTP/2 streaming: failed to send headers on stream {}: {}", _pStream->id(), ErrorCodeName(err));
      return false;
    }

    if (hasFileBody) {
      // Extracted for the deferred send of the protocol handler.
      _pendingFile = true;
      _filePayload = std::move(*pFilePayload);
    }

    return true;
  }

  bool emitData(std::string_view data) override {
    assert(!data.empty() && !_isHead);

    // The frames of the client are not processed while the handler runs: once the credit that it granted before is used
    // up, the rest of the body waits for the end of the handler.
    while (_pendingBuffer.empty()) {
      const std::size_t credit = sendCredit();
      if (credit == 0) {
        break;
      }
      // Sent part by part, each one fitting the output limit of the connection once the previous ones are written.
      const std::size_t maxPartSize = std::min<std::size_t>(kMinWriteSize, _maxConnectionPendingBytes / 2U);
      const std::string_view part = data.substr(0, std::min(credit, maxPartSize));
      if (!reserveConnectionCapacity(framedDataSize(part.size()))) {
        return false;
      }
      const ErrorCode err = sendData(std::as_bytes(std::span<const char>(part)), /*endStream=*/false);
      if (err != ErrorCode::NoError) {
        log::error("HTTP/2 streaming: failed to send data on stream {}: {}", _pStream->id(), ErrorCodeName(err));
        return false;
      }
      _sentBodySize += part.size();
      // While the socket is full, the write is retried once as many bytes more wait, not for each write of the handler.
      if (_pConnection->pendingOutputSize() >= _unwrittenOutputSize + kMinWriteSize && !writeOutput()) {
        return false;
      }
      data.remove_prefix(part.size());
      if (data.empty()) {
        return true;
      }
    }

    if (!reservePendingCapacity(data.size())) {
      return false;
    }
    _pendingBuffer.append(data);
    return true;
  }

  bool emitEnd(RawChars trailers) override {
    // File payloads are handled by HttpResponseWriter::end() which early-returns before calling emitEnd().
    // The protocol handler reads pending file state directly from extractPendingFile().
    assert(!_pendingFile && "emitEnd should not be called when a file payload is pending");

    if (!_pendingBuffer.empty()) {
      // We have buffered data that couldn't be sent due to flow control.
      // Store trailers for the protocol handler to send later.
      if (!reservePendingCapacity(trailers.size())) {
        return false;
      }
      _pendingTrailers = std::move(trailers);
      _pendingEnd = true;
      return true;
    }

    // All data was sent inline - emit the stream end now.
    if (!_isHead && !trailers.empty()) {
      // Emit trailers as a HEADERS frame with END_STREAM
      if (!reserveConnectionCapacity(trailers.size() + FrameHeader::kSize)) {
        return false;
      }
      const ErrorCode err = sendHeaders(http::StatusCode{}, HeadersView(trailers), /*endStream=*/true);
      if (err != ErrorCode::NoError) {
        log::error("HTTP/2 streaming: failed to send trailers on stream {}: {}", _pStream->id(), ErrorCodeName(err));
        return false;
      }
      return true;
    }

    // HEAD request or no trailers - send empty DATA frame with END_STREAM
    if (!reserveConnectionCapacity(FrameHeader::kSize)) {
      return false;
    }
    const ErrorCode err = sendData(std::span<const std::byte>{}, /*endStream=*/true);
    if (err != ErrorCode::NoError) {
      log::error("HTTP/2 streaming: failed to send END_STREAM on stream {}: {}", _pStream->id(), ErrorCodeName(err));
      return false;
    }
    return true;
  }

  [[nodiscard]] uint32_t logId() const override { return _pStream->id(); }

  // ============================
  // Post-handler state extraction
  // ============================

  /// Whether any data/file/end is pending (needs deferred flushing by the protocol handler).
  [[nodiscard]] bool hasPendingData() const noexcept { return !_pendingBuffer.empty() || _pendingEnd; }

  /// Whether a file payload was extracted from the response (needs PendingFileSend handling).
  [[nodiscard]] bool hasPendingFile() const noexcept { return _pendingFile; }

  /// The body bytes sent in DATA frames, without the pending ones nor the file.
  [[nodiscard]] std::size_t sentBodySize() const noexcept { return _sentBodySize; }

  [[nodiscard]] bool overflowed() const noexcept { return _overflowed; }

  /// Whether an exception interrupted the sending of a frame. The state of the connection is then unknown: its output
  /// may end with a part of a HEADERS frame, its HPACK encoder refer to fields that the client never receives, or the
  /// stream count as ended while the client waits for its end. Nothing more can be sent on the connection.
  [[nodiscard]] bool sendInterrupted() const noexcept { return _sendInterrupted; }

  FilePayload extractPendingFile() noexcept {
    _pendingFile = false;
    return {std::move(_filePayload.file), _filePayload.offset, _filePayload.length};
  }

  RawChars extractPendingBuffer() noexcept { return std::move(_pendingBuffer); }
  RawChars extractPendingTrailers() noexcept { return std::move(_pendingTrailers); }

 private:
  // The output added while the handler runs is written each time it reaches this size (see emitData()). Less of it
  // waits for the end of the handler: written alone, the last frames of a small response could wait for the client to
  // acknowledge the first ones (Nagle's algorithm, without TCP_NODELAY).
  static constexpr std::size_t kMinWriteSize = std::size_t{64} << 10U;

  // Both leave _sendInterrupted set when the connection throws.
  [[nodiscard]] ErrorCode sendHeaders(http::StatusCode statusCode, HeadersView headers, bool endStream,
                                      std::string_view date = {}) {
    _sendInterrupted = true;
    const ErrorCode err =
        _pConnection->sendHeaders(*_pStream, statusCode, headers, endStream, /*pGlobalHeaders=*/nullptr, date);
    _sendInterrupted = false;
    return err;
  }

  [[nodiscard]] ErrorCode sendData(std::span<const std::byte> data, bool endStream) {
    _sendInterrupted = true;
    const ErrorCode err = _pConnection->sendData(*_pStream, data, endStream);
    _sendInterrupted = false;
    return err;
  }

  // The body bytes that the windows of the stream and of the connection allow to send.
  [[nodiscard]] std::size_t sendCredit() const noexcept {
    return static_cast<std::size_t>(
        std::max(std::min(_pStream->sendWindow(), _pConnection->connectionSendWindow()), 0));
  }

  // Writes the output of the connection as far as its socket takes it. Returns false once the connection closes: the
  // write failed.
  [[nodiscard]] bool writeOutput() {
    if (_fd != kInvalidHandle) {
      const auto cnxIt = _pCtx->connections.iterator(_fd);
      _pCtx->io.flushOutbound(cnxIt);
      if (_pCtx->connections.connectionState(cnxIt).isAnyCloseRequested()) {
        return false;
      }
    }
    _unwrittenOutputSize = _pConnection->pendingOutputSize();
    return true;
  }

  [[nodiscard]] std::size_t framedDataSize(std::size_t payloadSize) const noexcept {
    const std::size_t maxFrameSize = _pConnection->peerSettings().maxFrameSize;
    const std::size_t frameCount = (payloadSize + maxFrameSize - 1U) / maxFrameSize;
    return payloadSize + (frameCount * FrameHeader::kSize);
  }

  [[nodiscard]] bool hasConnectionCapacity(std::size_t additionalBytes) const noexcept {
    const std::size_t retained =
        _pConnection->pendingOutputSize() + _existingDeferredBytes + _pendingBuffer.size() + _pendingTrailers.size();
    return additionalBytes <= _maxConnectionPendingBytes && retained <= _maxConnectionPendingBytes - additionalBytes;
  }

  // Whether 'additionalBytes' more fit the output limit of the connection, writing its output first if they do not.
  // Otherwise the response cannot go on: it overflows, or the connection closes.
  [[nodiscard]] bool reserveConnectionCapacity(std::size_t additionalBytes) {
    if (hasConnectionCapacity(additionalBytes)) {
      return true;
    }
    if (!writeOutput()) {
      return false;
    }
    if (hasConnectionCapacity(additionalBytes)) {
      return true;
    }
    markOverflow();
    return false;
  }

  // Same for 'additionalBytes' waiting for the credit of the client, which the stream limit bounds as well.
  [[nodiscard]] bool reservePendingCapacity(std::size_t additionalBytes) {
    const std::size_t streamPending = _pendingBuffer.size() + _pendingTrailers.size();
    if (additionalBytes > _maxStreamPendingBytes || streamPending > _maxStreamPendingBytes - additionalBytes) {
      markOverflow();
      return false;
    }
    return reserveConnectionCapacity(additionalBytes);
  }

  void markOverflow() noexcept {
    _overflowed = true;
    _pendingBuffer.clear();
    _pendingTrailers.clear();
    _pendingEnd = false;
  }

  ::aeronet::internal::ServerContext* _pCtx;
  Http2Connection* _pConnection;
  Http2Stream* _pStream;
  const RequestPipeline* _pPipeline;
  const Router::RoutingResult* _pRoutingResult;
  std::size_t _existingDeferredBytes;
  std::size_t _sentBodySize{0};
  // The output left by the last write of writeOutput().
  std::size_t _unwrittenOutputSize{0};
  uint32_t _maxConnectionPendingBytes;
  uint32_t _maxStreamPendingBytes;
  NativeHandle _fd;
  bool _isHead{false};
  bool _sendInterrupted{false};

  // Flow-control buffering
  bool _pendingFile{false};
  bool _pendingEnd{false};
  bool _overflowed{false};
  RawChars _pendingBuffer;
  RawChars _pendingTrailers;

  // File payload extracted from response
  FilePayload _filePayload;
};

}  // namespace aeronet::http2
