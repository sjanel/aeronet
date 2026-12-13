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
#include "aeronet/header-write.hpp"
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
  /// @param fd The socket of the connection. Without one (kInvalidHandle), the owner of the protocol handler writes its
  ///        output once the streaming handler returned.
  /// @param existingDeferredBytes The bytes retained by the pending sends of the other streams, which must not change
  ///        while the handler runs (see Http2ProtocolHandler::onOutputWritten()).
  Http2WriterTransport(::aeronet::internal::ServerContext& ctx, NativeHandle fd, Http2Connection& connection,
                       uint32_t streamId, const RequestPipeline& pipeline, const Router::RoutingResult& routingResult,
                       std::size_t existingDeferredBytes)
      : _pCtx(&ctx),
        _pConnection(&connection),
        _pPipeline(&pipeline),
        _pRoutingResult(&routingResult),
        _existingDeferredBytes(existingDeferredBytes),
        _maxConnectionPendingBytes(ctx.config.maxOutboundBufferBytes),
        _maxStreamPendingBytes(connection.localSettings().maxStreamPendingBytes),
        _streamId(streamId),
        _fd(fd) {}

  void prepareHead(HttpResponse& response, const HttpRequestView& req) override {
    _pPipeline->prepareStreamingHead(req, response, _pRoutingResult->postMiddlewareRange(),
                                     _pRoutingResult->corsPolicy());
  }

  bool emitHeaders(HttpResponse& response, [[maybe_unused]] const HttpRequestView& req,
                   [[maybe_unused]] std::size_t declaredLength, bool isHead) override {
    _isHead = isHead;

    response.finalizeHeadersAndBody();

    // Finalize Date header (same as sendResponse path), at the time the headers are emitted.
    CopyCRLFDateHeader(_pCtx->dateHeader.current(), response._data.data() + response.dateHeaderStartPos());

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

    const ErrorCode err = _pConnection->sendHeaders(_streamId, response.status(),
                                                    HeadersView(response.headersFlatViewWithDate()), endStream);
    if (err != ErrorCode::NoError) {
      log::error("HTTP/2 streaming: failed to send headers on stream {}: {}", _streamId, ErrorCodeName(err));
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
      const ErrorCode err =
          _pConnection->sendData(_streamId, std::as_bytes(std::span<const char>(part)), /*endStream=*/false);
      if (err != ErrorCode::NoError) {
        log::error("HTTP/2 streaming: failed to send data on stream {}: {}", _streamId, ErrorCodeName(err));
        return false;
      }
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
    if (_isHead) {
      // HEAD: send empty DATA frame with END_STREAM
      if (!reserveConnectionCapacity(FrameHeader::kSize)) {
        return false;
      }
      const ErrorCode err = _pConnection->sendData(_streamId, std::span<const std::byte>{}, /*endStream=*/true);
      if (err != ErrorCode::NoError) {
        log::error("HTTP/2 streaming: failed to send END_STREAM on stream {}: {}", _streamId, ErrorCodeName(err));
        return false;
      }
      return true;
    }

    if (!trailers.empty()) {
      // Emit trailers as a HEADERS frame with END_STREAM
      if (!reserveConnectionCapacity(trailers.size() + FrameHeader::kSize)) {
        return false;
      }
      const ErrorCode err =
          _pConnection->sendHeaders(_streamId, http::StatusCode{}, HeadersView(trailers), /*endStream=*/true);
      if (err != ErrorCode::NoError) {
        log::error("HTTP/2 streaming: failed to send trailers on stream {}: {}", _streamId, ErrorCodeName(err));
        return false;
      }
      return true;
    }

    // No trailers - send empty DATA frame with END_STREAM
    if (!reserveConnectionCapacity(FrameHeader::kSize)) {
      return false;
    }
    const ErrorCode err = _pConnection->sendData(_streamId, std::span<const std::byte>{}, /*endStream=*/true);
    if (err != ErrorCode::NoError) {
      log::error("HTTP/2 streaming: failed to send END_STREAM on stream {}: {}", _streamId, ErrorCodeName(err));
      return false;
    }
    return true;
  }

  [[nodiscard]] uint32_t logId() const override { return _streamId; }

  // ============================
  // Post-handler state extraction
  // ============================

  /// Whether any data/file/end is pending (needs deferred flushing by the protocol handler).
  [[nodiscard]] bool hasPendingData() const noexcept { return !_pendingBuffer.empty() || _pendingEnd; }

  /// Whether a file payload was extracted from the response (needs PendingFileSend handling).
  [[nodiscard]] bool hasPendingFile() const noexcept { return _pendingFile; }

  [[nodiscard]] bool overflowed() const noexcept { return _overflowed; }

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

  // The body bytes that the windows of the stream and of the connection allow to send.
  [[nodiscard]] std::size_t sendCredit() const noexcept {
    const Http2Stream* pStream = _pConnection->getStream(_streamId);
    assert(pStream != nullptr && "no frame is processed while the handler runs: its stream stays open");
    return static_cast<std::size_t>(std::max(std::min(pStream->sendWindow(), _pConnection->connectionSendWindow()), 0));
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
  const RequestPipeline* _pPipeline;
  const Router::RoutingResult* _pRoutingResult;
  std::size_t _existingDeferredBytes;
  // The output left by the last write of writeOutput().
  std::size_t _unwrittenOutputSize{0};
  uint32_t _maxConnectionPendingBytes;
  uint32_t _maxStreamPendingBytes;
  uint32_t _streamId;
  NativeHandle _fd;
  bool _isHead{false};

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
