#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "aeronet/amc-type-traits.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-event-sink.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/http2-stream-table.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/zerocopy-output.hpp"

namespace aeronet::tracing {
class TelemetryContext;
}

namespace aeronet::http2 {

/// HTTP/2 connection state.
enum class ConnectionState : uint8_t {
  /// Waiting for connection preface (client magic string).
  AwaitingPreface,
  /// Connection preface received, waiting for initial SETTINGS.
  AwaitingSettings,
  /// Connection established, normal operation.
  Open,
  /// GOAWAY sent, no new streams, draining existing streams.
  GoAwaySent,
  /// GOAWAY received, no new streams, processing existing streams.
  GoAwayReceived,
  /// Connection closed.
  Closed,
};

/// Gets the memory of a payload that a connection sent without copying it, once it is written whole or discarded,
/// instead of freeing it.
struct OutputMemoryRecycler {
  /// `zerocopySent` tells that zerocopy sends read it: the kernel may still do.
  void (*recycle)(void* pContext, HttpMessageData&& memory, bool zerocopySent) noexcept {nullptr};
  void* pContext{nullptr};
};

/// HTTP/2 connection manager (RFC 9113).
///
/// Manages the HTTP/2 protocol state machine for a single connection including:
/// - Connection preface and SETTINGS exchange
/// - Frame parsing and dispatching
/// - Stream lifecycle management
/// - Flow control (connection and stream level)
/// - HPACK compression state
/// - Error handling and GOAWAY
///
/// Thread safety: NOT thread-safe. The connection is managed on the single-threaded event loop.
class Http2Connection {
 public:
  /// Result of processing incoming data.
  struct ProcessResult {
    enum class Action : uint8_t {
      Continue,     ///< More data needed or can continue
      OutputReady,  ///< Output buffer has data to send
      Error,        ///< Protocol error, connection should be closed
      GoAway,       ///< GOAWAY sent/received, begin drain
      Closed,       ///< Connection is closed
    };

    // Construct a ProcessResult with the specified action.
    // bytesConsumed is initialized to 0, errorCode and errorMsg to NoError.
    explicit ProcessResult(Action action) : action(action) {}

    // Construct a ProcessResult with the specified action and bytes consumed.
    // errorCode and errorMsg are initialized to NoError.
    ProcessResult(Action action, std::size_t bytesConsumed) : action(action), bytesConsumed(bytesConsumed) {}

    // Construct a ProcessResult with the specified action, error code, and error message.
    // bytesConsumed is initialized to 0.
    ProcessResult(Action action, ErrorCode errorCode, ErrorMsg errorMsg)
        : errorCode(errorCode), action(action), errorMsg(errorMsg) {}

    ErrorCode errorCode{ErrorCode::NoError};
    Action action{Action::Continue};
    ErrorMsg errorMsg{ErrorMsg::NoError};
    std::size_t bytesConsumed{0};
  };

  /// Create a new HTTP/2 connection with the specified configuration.
  /// @param config HTTP/2 configuration
  /// @param isServer True if this is the server side of the connection
  /// @param telemetryContext Optional telemetry destination for detailed HTTP/2 metrics; must outlive the connection
  /// @param pDecodedHeaders Optional decoded headers shared by the connections of a thread (see HpackDecoder()); must
  /// outlive the connection
  explicit Http2Connection(const Http2Config& config, bool isServer = true,
                           tracing::TelemetryContext* telemetryContext = nullptr,
                           DecodedHeaders* pDecodedHeaders = nullptr);

  // ============================
  // Connection lifecycle
  // ============================

  /// Get the current connection state.
  [[nodiscard]] ConnectionState state() const noexcept { return _state; }

  /// Check if the connection is open for new streams.
  [[nodiscard]] bool isOpen() const noexcept { return _state == ConnectionState::Open; }

  /// Check if the connection can accept new streams. A client may create streams as soon as its
  /// connection preface is sent, before the server's SETTINGS arrives (RFC 9113 §3.4) -- the peer
  /// settings still hold the RFC defaults until then, which is exactly what the RFC prescribes.
  [[nodiscard]] bool canCreateStreams() const noexcept {
    if (_activeStreamCount >= _peerSettings.maxConcurrentStreams) {
      return false;
    }
    return _state == ConnectionState::Open || (!_isServer && _state == ConnectionState::AwaitingSettings);
  }

  /// Whether a GOAWAY was sent (see initiateGoAway()) or received, and no stream is open: the connection has nothing
  /// left to do once its output is written. A GOAWAY of the client does not forbid it to open more streams (RFC 9113
  /// §6.8): one arriving while another is open is served, later ones are lost with the connection.
  [[nodiscard]] bool goAwayCompleted() const noexcept {
    return (_state == ConnectionState::GoAwaySent || _state == ConnectionState::GoAwayReceived) &&
           _activeStreamCount == 0;
  }

  /// Run the timers of the connection, to be called at nextTimeout() at the latest.
  /// - The SETTINGS of this endpoint must be acknowledged within Http2Config::settingsTimeout of startTimeouts(): a
  ///   connection error SETTINGS_TIMEOUT otherwise (RFC 9113 §6.5.3).
  /// - While streams are open, a PING is sent once nothing happened on the connection for Http2Config::pingInterval,
  ///   and must be acknowledged within pingTimeout of its sending, or of the last activity after it (the PING may wait
  ///   behind output that the peer reads slowly). An idle connection is not pinged: its keep-alive timeout applies.
  /// - A field block split in CONTINUATION frames must be complete within Http2Config::streamIdleTimeout of
  ///   startTimeouts(): a connection error NO_ERROR otherwise. The peer can send no other frame meanwhile (RFC 9113
  ///   §6.10), and the block cannot be dropped without losing the HPACK state of the connection.
  /// - None once a connection error closed the connection: its GOAWAY is its last frame (RFC 9113 §5.4.1).
  /// @param now The current time
  /// @param lastActivity The last time the connection received bytes, or wrote some to the peer
  /// @return Error when a timeout elapsed (a GOAWAY is queued, with SETTINGS_TIMEOUT, or NO_ERROR for the others): the
  ///         connection should be closed. OutputReady when a PING was queued, Continue otherwise.
  [[nodiscard]] ProcessResult checkTimeouts(std::chrono::steady_clock::time_point now,
                                            std::chrono::steady_clock::time_point lastActivity);

  /// Whether startTimeouts() has a wait to start: the connection does not read the clock itself.
  [[nodiscard]] bool hasTimeoutToStart() const noexcept {
    return (!_settingsAcked && _settingsSent && _settingsAckDeadline.time_since_epoch().count() == 0) ||
           (_headerBlockStreamId != 0 && _headerBlockDeadline.time_since_epoch().count() == 0);
  }

  /// Start from now the waits for the acknowledgement of the SETTINGS and for the end of a field block (see
  /// checkTimeouts(), which starts them otherwise).
  void startTimeouts(std::chrono::steady_clock::time_point now) noexcept;

  /// The time of the first of the timers of checkTimeouts() to elapse if nothing happens on the connection meanwhile,
  /// time_point::max() without any. Those not started yet are not considered.
  [[nodiscard]] std::chrono::steady_clock::time_point nextTimeout(
      std::chrono::steady_clock::time_point lastActivity) const noexcept;

  /// Process incoming data from the transport.
  /// @param data Incoming bytes from the socket
  /// @return ProcessResult indicating next action and bytes consumed
  [[nodiscard]] ProcessResult processInput(std::span<const std::byte> data) {
    return processInput(data, ~static_cast<uint32_t>(0));
  }

  /// Process input until `outputHighWaterMark` queued wire bytes are reached.
  /// The caller should drain output before passing the unconsumed input again.
  [[nodiscard]] ProcessResult processInput(std::span<const std::byte> data, uint32_t outputHighWaterMark);

  /// Check if there's pending output to write.
  [[nodiscard]] bool hasPendingOutput() const noexcept {
    return _outputBlockReadPos < _outputBlocks.size() || _outputWritePos < _outputBuffer.size();
  }

  /// Get the first contiguous pending output fragment, which must not be the payload of a file frame (see
  /// sendFileFrame()).
  /// @return View valid until the next operation that mutates output state
  [[nodiscard]] std::span<const std::byte> getPendingOutput() const noexcept;

  /// Replace `fragments` with the ordered pending output views for gather writes: all of them, or those before the
  /// payload of the first file frame (see sendFileFrame()) if any.
  /// @return The number of bytes of this payload not written yet, to send right after the fragments, 0 if none.
  std::size_t getPendingOutputFragments(StringViewBuffer& fragments) const {
    return getPendingOutputFragments(fragments, _outputBlocks.size());
  }

  /// Same for the start of the pending output, to write with MSG_ZEROCOPY (see IProtocolHandler::getZerocopyOutput()).
  /// Its large payload is one of at least `minPayloadSize` bytes, not sent yet, whose memory belongs to the output: the
  /// part of a body sent before the rest gets flow-control credit is not one, its stream may free it once written.
  ZerocopyOutput getZerocopyOutput(StringViewBuffer& fragments, RawChars& copies, std::size_t minPayloadSize,
                                   std::size_t maxRetainedSize) const;

  /// Get the total number of pending output bytes across all fragments.
  [[nodiscard]] std::size_t pendingOutputSize() const noexcept {
    return _outputBlocksSize + _outputBuffer.size() - _outputWritePos;
  }

  /// Whether DATA bytes were queued since the output was last empty: they are part of the pending output, or of what
  /// was written of it.
  [[nodiscard]] bool outputHoldsData() const noexcept { return _outputHoldsData; }

  /// Notify that output was successfully written to the transport.
  /// @param bytesWritten Number of bytes written
  /// @param recycler Gets the memory of the payloads written whole, freed without it
  /// @param zerocopySent Whether they are the first bytes of getZerocopyOutput(), written with MSG_ZEROCOPY
  /// @return The number of these bytes that are payloads of file frames (see sendFileFrame())
  std::size_t onOutputWritten(std::size_t bytesWritten, OutputMemoryRecycler recycler = {}, bool zerocopySent = false);

  /// Discard all queued output without changing protocol or flow-control state. `recycler` gets the memory of a payload
  /// that a zerocopy send wrote in part, if any.
  void discardPendingOutput(OutputMemoryRecycler recycler = {}) noexcept;

  /// Halve the capacity of the output buffer when it is mostly unused and no output is pending (see
  /// RawBytes::shrink_to_fit()): it keeps the capacity of its largest batch of frames otherwise, small DATA payloads
  /// being copied in it. Called periodically, like the reclaim of the other connection buffers.
  void reclaimOutputBufferMemory() noexcept {
    if (!hasPendingOutput()) {
      _outputBuffer.shrink_to_fit();
    }
  }

  /// Whether the output buffer keeps the memory of a large batch of frames without pending output: it is worth calling
  /// reclaimOutputBufferMemory() soon.
  [[nodiscard]] bool keepsLargeOutputBuffer() const noexcept {
    static constexpr std::size_t kLargeCapacity = 16384;
    return _outputBuffer.capacity() > kLargeCapacity && !hasPendingOutput();
  }

  /// Initiate graceful shutdown by sending GOAWAY.
  /// @param errorCode Error code to include in GOAWAY (default: NO_ERROR)
  /// @param debugData Optional debug data string
  void initiateGoAway(ErrorCode errorCode = ErrorCode::NoError, ErrorMsg msg = ErrorMsg::NoError);

  /// Send the server connection preface (SETTINGS frame) immediately.
  /// For HTTP/2 over TLS (ALPN "h2"), the server must send its SETTINGS frame
  /// immediately after the TLS handshake completes, without waiting for the client preface.
  /// This differs from h2c (cleartext) where the server waits for the client preface first.
  /// Call this method once immediately after creating the connection for TLS ALPN "h2".
  /// @note This is a no-op if SETTINGS have already been sent.
  void sendServerPreface();

  /// Send the client connection preface (magic string + SETTINGS frame).
  /// For HTTP/2 clients, the connection preface consists of:
  /// 1. The magic string "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
  /// 2. A SETTINGS frame
  /// Call this method once immediately after creating a client-side connection.
  /// @note This is a no-op if SETTINGS have already been sent.
  void sendClientPreface();

  // ============================
  // Stream management
  // ============================

  /// Get a stream by ID.
  /// @return Pointer to the stream, or nullptr if not found
  [[nodiscard]] Http2Stream* getStream(uint32_t streamId) noexcept;

  /// Get the number of active streams.
  [[nodiscard]] uint32_t activeStreamCount() const noexcept { return _activeStreamCount; }

  /// Get the highest stream ID received from the peer.
  [[nodiscard]] uint32_t lastPeerStreamId() const noexcept { return _lastPeerStreamId; }

  /// Get the highest stream ID of the streams this endpoint initiated.
  [[nodiscard]] uint32_t lastLocalStreamId() const noexcept { return _lastLocalStreamId; }

  // ============================
  // Frame sending
  // ============================

  /// Encode and send headers for a request, without its connection-specific fields (RFC 9113 §8.2.2).
  /// Use magic value empty target to indicate trailers.
  /// @param cookies Cookie-pairs separated by "; " (the cookies of a jar), each sent as a cookie field of its own
  /// (RFC 9113 §8.2.3), besides any cookie field of headersView.
  [[nodiscard]] ErrorCode sendRequestHeaders(uint32_t streamId, http::Method method, bool isTlsRequest,
                                             std::string_view target, std::string_view authority,
                                             HeadersView headersView, bool endStream, std::string_view cookies = {});

  /// Send HEADERS frame to start a new request/response, without its connection-specific fields (RFC 9113 §8.2.2).
  /// @param streamId Stream ID (must be valid for new stream creation)
  /// @param statusCode HTTP status code (for responses). Can be 0 to avoid sending a pseudo-header.
  /// @param headers Headers to send (already validated)
  /// @param endStream True to set END_STREAM flag
  /// @param pGlobalHeaders Headers to send unless present in `headers`. They must not hold any connection-specific
  ///                       field (see HttpServerConfig::http2GlobalHeaders()).
  /// @param date The value of the Date header of a response, which `headers` must not hold. Nothing is sent if empty.
  /// @return ErrorCode if the operation failed, NoError otherwise
  [[nodiscard]] ErrorCode sendHeaders(uint32_t streamId, http::StatusCode statusCode, HeadersView headersView,
                                      bool endStream, const ConcatenatedHeaders* pGlobalHeaders = nullptr,
                                      std::string_view date = {});

  /// Same as above on a stream of this connection (see getStream()), without looking it up.
  [[nodiscard]] ErrorCode sendHeaders(Http2Stream& stream, http::StatusCode statusCode, HeadersView headersView,
                                      bool endStream, const ConcatenatedHeaders* pGlobalHeaders = nullptr,
                                      std::string_view date = {});

  /// Send DATA frame. Its copy is never sent with MSG_ZEROCOPY (see getZerocopyOutput()): a CONNECT tunnel may wait for
  /// its client without limit, not the memory pinned by a send.
  /// @param streamId Stream ID
  /// @param data Data to send
  /// @param endStream True to set END_STREAM flag
  /// @return ErrorCode if the operation failed, NoError otherwise
  [[nodiscard]] ErrorCode sendData(uint32_t streamId, std::span<const std::byte> data, bool endStream);

  /// Send `data` without copying it: `owner` holds its memory (its message bytes or its embedded payload) and is kept
  /// until the data is written. A small `data` is copied beside its frame header instead, leaving `owner` untouched.
  /// With an empty `owner`, the caller keeps the memory until the output is written, or calls retainUntilWritten().
  [[nodiscard]] ErrorCode sendData(uint32_t streamId, HttpMessageData&& owner, std::span<const std::byte> data,
                                   bool endStream);

  /// Send a subrange of an owned allocation without copying it.
  [[nodiscard]] ErrorCode sendData(uint32_t streamId, RawBytes&& owner, std::size_t dataOffset, std::size_t dataSize,
                                   bool endStream);

  /// Same as above on a stream of this connection (see getStream()), without looking it up.
  [[nodiscard]] ErrorCode sendData(Http2Stream& stream, std::span<const std::byte> data, bool endStream);
  [[nodiscard]] ErrorCode sendData(Http2Stream& stream, HttpMessageData&& owner, std::span<const std::byte> data,
                                   bool endStream);
  [[nodiscard]] ErrorCode sendData(Http2Stream& stream, RawBytes&& owner, std::size_t dataOffset, std::size_t dataSize,
                                   bool endStream);

  /// Send a DATA frame of `payloadSize` bytes (at most SETTINGS_MAX_FRAME_SIZE of the peer) that whoever writes the
  /// output sends from a file (see getPendingOutputFragments()): they count in the pending output. It never ends the
  /// stream, so that a frame whose file cannot be sent whole does not complete the response. The stream must be able to
  /// send, and the credit of the peer cover the frame.
  void sendFileFrame(Http2Stream& stream, uint32_t payloadSize);

  /// Send zeros in place of the rest of the payload of the file frame at the start of the pending output, its header
  /// being written: only the bytes announced by the header can follow it.
  void fillFileFrame();

  /// The largest DATA payload that sendData() copies beside its frame header: one transport write then covers a batch
  /// of small responses. Larger bodies keep their owned allocation, gathered by the write without a copy.
  static constexpr uint32_t kMaxInlineDataFrameCopySize = 1024;

  /// The room in the output for the payload of the next frame, a DATA frame of `dataSize` bytes (at most
  /// kMaxInlineDataFrameCopySize): sendData() does not copy the data written there, if it is the next call.
  [[nodiscard]] std::byte* nextInlineDataPayload(std::size_t dataSize);

  /// Take over the memory of `sentData`, sent with sendData() and an empty owner, if some of it is not written yet:
  /// `owner`, which holds it, is kept until it is. Otherwise, or if the frames not written are less than half of it
  /// and could be copied instead, `owner` is left untouched: it can be released.
  void retainUntilWritten(HttpMessageData&& owner, std::span<const std::byte> sentData) noexcept;

  [[nodiscard]] std::pair<std::byte*, ErrorCode> sendDataInline(uint32_t streamId, std::size_t dataSize,
                                                                bool endStream);

  /// Send RST_STREAM frame.
  /// A stream already closed (by the END_STREAM of both endpoints) is not reset, no frame other than PRIORITY being
  /// sent on a closed stream (RFC 9113 §5.1): its closing is only finalized, as by finalizeSendClosedStream().
  /// @param streamId Stream ID, of a stream known to the connection (getStream() is not null)
  /// @param errorCode Error code for the reset
  void sendRstStream(uint32_t streamId, ErrorCode errorCode);

  /// Reset a stream carrying a malformed message with PROTOCOL_ERROR, counted by the
  /// aeronet.http2.streams.rejected_malformed metric.
  void resetMalformedStream(uint32_t streamId);

  /// Send PING frame.
  void sendPing(PingFrame pingFrame);

  /// Send WINDOW_UPDATE frame, ahead of the output queued beyond its next 16 KiB: the peer waits for this credit.
  /// @param streamId Stream ID (0 for connection-level)
  /// @param increment Window size increment, not 0 (a PROTOCOL_ERROR for the peer, RFC 9113 §6.9)
  void sendWindowUpdate(uint32_t streamId, uint32_t increment);

  /// Stop replenishing the receive window of a stream: the peer can then send at most the credit it has left, until
  /// releaseStreamRecvWindow(). For a stream whose data cannot be consumed for now (a CONNECT tunnel whose upstream is
  /// not writable). The connection-level window is still replenished. No-op when the stream does not exist.
  void holdStreamRecvWindow(uint32_t streamId) noexcept;

  /// Resume the replenishment of a receive window held by holdStreamRecvWindow(), sending the WINDOW_UPDATE that was
  /// withheld, if any. No-op when the stream does not exist or cannot receive anymore.
  void releaseStreamRecvWindow(uint32_t streamId);

  /// Finalize a stream whose Closed state was reached through the *send* path (END_STREAM sent while
  /// half-closed remote) outside frame processing -- a deferred / flow-controlled send completed from
  /// onOutputWritten, an async completion, or a client engine finishing an upload after the response.
  /// Frame-receive paths finalize closed streams automatically; without this call such a stream stays
  /// accounted as active (eventually exhausting the peer's concurrency budget) and is never pruned.
  /// Invokes the stream-closed callback, so the caller must have released its own per-stream state
  /// first. No-op when the stream does not exist or is not closed.
  /// @return true if the stream is closed
  bool finalizeSendClosedStream(uint32_t streamId);

  /// Same as above on a stream of this connection (see getStream()), without invoking the stream-closed callback: the
  /// sink, which finalizes the stream itself, holds nothing about it anymore. The stream may be erased.
  bool finalizeAnsweredStream(Http2Stream& stream);

  // ============================
  // Settings
  // ============================

  /// Get our (local) settings.
  [[nodiscard]] const Http2Config& localSettings() const noexcept { return _localSettings; }

  /// Get peer's settings.
  /// SETTINGS_ENABLE_PUSH is not stored: aeronet never pushes, and a client rejects a server sending 1.
  struct PeerSettings {
    uint32_t headerTableSize{4096};
    uint32_t maxConcurrentStreams{100};
    uint32_t initialWindowSize{65535};
    uint32_t maxFrameSize{16384};
    uint32_t maxHeaderListSize{~static_cast<uint32_t>(0)};
  };

  [[nodiscard]] const PeerSettings& peerSettings() const noexcept { return _peerSettings; }

  // ============================
  // Flow control
  // ============================

  /// Get the connection-level send window.
  [[nodiscard]] int32_t connectionSendWindow() const noexcept { return _connectionSendWindow; }

  /// Get the connection-level receive window.
  [[nodiscard]] int32_t connectionRecvWindow() const noexcept { return _connectionRecvWindow; }

  /// Install (or clear, with nullptr) the event sink. Not owned.
  void setEventSink(EventSink* pSink) noexcept { _pSink = pSink; }

 private:
  friend class Http2ConnectionTest;

  // When the retained closed streams are pruned. Not while a frame is processed: its handler keeps a reference to its
  // stream across the sink callbacks, which may close it, and others after it.
  enum class ClosedStreamsPruning : uint8_t {
    Immediate,   // no frame is processed: at the closing of a stream
    AfterFrame,  // a frame is processed, and no stream was closed meanwhile yet
    Pending,     // a stream was closed while the frame is processed: pruned once it is done
  };

  // The stream ids that the client skipped when it opened a stream (implicitly closed, RFC 9113 §5.1.1): those between
  // 'after', the last stream it opened before (0 if none), and 'before', the stream it opened, both excluded.
  struct SkippedStreamIds {
    uint32_t after;
    uint32_t before;
  };

  // A payload sent as frames without copy, its memory being owned by the block. It is sent after the bytes of the
  // output buffer before its buffer offset: the output buffer keeps accumulating the next frames after it.
  class OutputBlock {
   public:
    enum class Kind : uint8_t {
      Data,     // DATA frames
      File,     // a DATA frame whose payload is not known here (see sendFileFrame())
      Headers,  // a HEADERS frame and its CONTINUATION frames, that no other frame can separate (RFC 9113 §6.10)
      Control,  // whole control frames, sent ahead of the output queued before them (see sendLastFrameAhead())
    };

    // 'payload' sent after the first 'bufferOffset' bytes of the output buffer, as the frames of 'kind' (Data or
    // Headers). Its memory is owned by 'owner'.
    OutputBlock(HttpMessageData&& owner, std::span<const std::byte> payload, std::size_t bufferOffset,
                uint32_t maxFrameSize, uint32_t streamId, bool endStream, Kind kind);

    // A Control block of a copy of 'frame' (see also appendControlFrame()).
    OutputBlock(std::span<const std::byte> frame, std::size_t bufferOffset);

    // A File block of a frame of 'payloadSize' bytes.
    OutputBlock(uint32_t payloadSize, std::size_t bufferOffset, uint32_t streamId);

    [[nodiscard]] Kind kind() const noexcept { return _kind; }

    [[nodiscard]] uint32_t frameCount() const noexcept { return _frameCount; }

    // Index of the first frame starting at least 'nbBytes' (not 0) after the first pending byte of the block, and
    // before which another frame can be sent. frameCount() if there is none.
    [[nodiscard]] uint32_t separableFrameIndex(std::size_t nbBytes) const noexcept;

    // Take the pending frames before 'frameIndex' out of the block, as a block to send before this one, which keeps
    // owning the memory of their payload.
    [[nodiscard]] OutputBlock splitBefore(uint32_t frameIndex) { return {*this, frameIndex}; }

    // Whether the payload of the block starts in 'data'.
    [[nodiscard]] bool isPayloadIn(std::span<const std::byte> data) const noexcept {
      return reinterpret_cast<std::uintptr_t>(_pPayload) - reinterpret_cast<std::uintptr_t>(data.data()) < data.size();
    }

    // Whether the block owns the memory of its payload.
    [[nodiscard]] bool isOwner() const noexcept { return _owner.retainedSize() != 0; }

    // Size of the memory that the block owns.
    [[nodiscard]] std::size_t ownedSize() const noexcept { return _owner.retainedSize(); }

    // Whether a zerocopy send reads the payload in place. The smaller ones are copied: retaining their memory costs
    // more.
    [[nodiscard]] bool isReadInPlace() const noexcept {
      return _payloadSize >= kMinInPlacePayloadSize && _zerocopy != Zerocopy::Never && isOwner();
    }

    // Whether a zerocopy send is worth it for what is left of the payload, of at least 'minPayloadSize' bytes.
    [[nodiscard]] bool isWorthZerocopy(std::size_t minPayloadSize) const noexcept {
      return std::min(_payloadSize, _remainingSize) >= minPayloadSize && isReadInPlace();
    }

    // Whether a zerocopy send may have read the memory that the block owns.
    [[nodiscard]] bool zerocopySent() const noexcept { return _zerocopy == Zerocopy::Sent; }

    void setZerocopySent() noexcept {
      if (isReadInPlace()) {
        _zerocopy = Zerocopy::Sent;
      }
    }

    // The payload is always copied by the zerocopy sends, none of them having sent it yet.
    void forbidZerocopy() noexcept { _zerocopy = Zerocopy::Never; }

    // Own the memory of the payload from now on.
    void setOwner(HttpMessageData&& owner) noexcept { _owner = std::move(owner); }

    // Send the payload from a copy of it from now on, if it has fewer than 'maxSize' bytes. Returns false, the payload
    // staying where it is, if it is larger or if the memory of the copy cannot be allocated.
    [[nodiscard]] bool copyPayload(std::size_t maxSize) noexcept;

    // Send a copy of 'frame' after those of the Control block, not written yet.
    void appendControlFrame(std::span<const std::byte> frame);

    [[nodiscard]] bool empty() const noexcept { return _remainingSize == 0; }

    [[nodiscard]] std::size_t remainingSize() const noexcept { return _remainingSize; }

    // Send zeros in place of the payload of a File block not sent yet, its header being sent.
    void fillFilePayload();

    // Number of payload bytes not sent yet of a File block.
    [[nodiscard]] std::size_t remainingFileSize() const noexcept {
      assert(_kind == Kind::File);
      return std::min(_remainingSize, _payloadSize);
    }

    // Number of output buffer bytes sent before this block.
    [[nodiscard]] std::size_t bufferOffset() const noexcept { return _bufferOffset; }

    // Account for the erasure of the first 'nbBytes' bytes of the output buffer, all sent before this block.
    void onBufferFrontErased(std::size_t nbBytes) noexcept {
      assert(nbBytes <= _bufferOffset);
      _bufferOffset -= nbBytes;
    }

    [[nodiscard]] std::string_view firstFragment() const noexcept;

    [[nodiscard]] uint32_t pendingFragmentCount() const noexcept;

    std::string_view* appendFragments(std::string_view* pFragments) const;

    void consume(std::size_t bytesWritten) noexcept;

    // Release its memory, the one of the payload going to 'recycler' if any.
    void release(OutputMemoryRecycler recycler) noexcept;

    using trivially_relocatable = amc::is_trivially_relocatable<HttpMessageData>::type;

   private:
    enum class Zerocopy : uint8_t { Allowed, Sent, Never };

    static constexpr std::size_t kMinInPlacePayloadSize = 4096;

    // See splitBefore().
    OutputBlock(OutputBlock& block, uint32_t endFrameIndex);

    [[nodiscard]] uint32_t framePayloadSize(uint32_t frameIndex) const noexcept {
      return std::min(_payloadSize - (frameIndex * _maxFrameSize), _maxFrameSize);
    }

    [[nodiscard]] const std::byte* frameHeader(uint32_t frameIndex) const noexcept {
      if (frameIndex == 0) {
        return _firstHeader;
      }
      return frameIndex + 1U == _frameCount ? _lastHeader : _middleHeader;
    }

    // Owns the memory of the payload, which may be a captured body embedded in it: moving it does not move the payload.
    // The whole frames of a Control block.
    HttpMessageData _owner;
    const std::byte* _pPayload{nullptr};
    std::size_t _bufferOffset{0};
    // The flow control and the limits of the output keep the sizes below 4 GiB.
    uint32_t _payloadSize{0};
    uint32_t _remainingSize{0};
    uint32_t _maxFrameSize{0};
    uint32_t _frameCount{1};
    uint32_t _frameIndex{0};
    uint32_t _framePayloadOffset{0};
    // The frames between the first and the last one all have the same header.
    std::byte _firstHeader[FrameHeader::kSize]{};
    std::byte _middleHeader[FrameHeader::kSize]{};
    std::byte _lastHeader[FrameHeader::kSize]{};
    uint8_t _headerOffset{0};
    Kind _kind{Kind::Data};
    Zerocopy _zerocopy{Zerocopy::Allowed};
  };

  // ============================
  // Frame processing
  // ============================

  ProcessResult processPreface(std::span<const std::byte> data);
  ProcessResult processFrames(std::span<const std::byte> data, uint32_t outputHighWaterMark);
  ProcessResult processFrame(FrameHeader header, std::span<const std::byte> payload);

  ProcessResult handleDataFrame(FrameHeader header, std::span<const std::byte> payload);

  /// Outcome of a DATA frame that its stream (null when unknown) cannot receive, giving back the connection-level
  /// credit that it consumed.
  AERONET_NOINLINE ProcessResult discardDataFrame(uint32_t streamId, const Http2Stream* pStream);

  ProcessResult handleHeadersFrame(FrameHeader header, std::span<const std::byte> payload);
  ProcessResult handlePriorityFrame(FrameHeader header, std::span<const std::byte> payload);
  ProcessResult handleRstStreamFrame(FrameHeader header, std::span<const std::byte> payload);
  ProcessResult handleSettingsFrame(FrameHeader header, std::span<const std::byte> payload);
  ProcessResult handlePingFrame(FrameHeader header, std::span<const std::byte> payload);
  ProcessResult handleGoAwayFrame(std::span<const std::byte> payload);
  ProcessResult handleWindowUpdateFrame(FrameHeader header, std::span<const std::byte> payload);
  ProcessResult handleContinuationFrame(FrameHeader header, std::span<const std::byte> payload);

  // A HEADERS frame on a stream absent from _streams: opens a stream of the peer, or decodes only the field block.
  ProcessResult handleHeadersOnUnknownStream(FrameHeader header, const HeadersFrame& frame);

  // Count the stream 'streamId' that the peer just opened, the last one before a graceful GOAWAY if it ends the budget
  // of the connection. It is reset (REFUSED_STREAM) beyond the maximum number of concurrent streams.
  AERONET_ALWAYS_INLINE void admitPeerStream(uint32_t streamId);

  // The peer acknowledged our SETTINGS: they now apply to what it sends, with a smaller initial window size on the
  // streams it may have used the default window on.
  ProcessResult handleSettingsAck(std::span<const std::byte> payload);

  // Apply the entries of a SETTINGS frame of the peer. Returns Continue, or the connection error of an invalid one.
  ProcessResult applyPeerSettingsEntries(std::span<const std::byte> payload);

  // Move the send window of the open streams to a new initial size (RFC 9113 §6.9.2). Returns Continue, or the
  // connection error of a window that overflows.
  ProcessResult applyPeerInitialWindowSize(uint32_t initialWindowSize);

  // Keep the first fragment of a field block, completed by the CONTINUATION frames that follow.
  ProcessResult startFieldBlock(uint32_t streamId, std::span<const std::byte> fragment, bool endStream);

  // ============================
  // Stream management
  // ============================

  // The stream to send HEADERS on, opened if this endpoint did not yet. nullptr if it cannot open it.
  [[nodiscard]] Http2Stream* findOrOpenStream(uint32_t streamId);

  // Account for the closing of a stream, once, and prune the oldest closed ones: this one may be erased, unless a frame
  // is processed. The sink is told unless !notifySink.
  void closeStream(Http2Stream& stream, ErrorCode errorCode = ErrorCode::NoError, bool notifySink = true);

  // Whether a stream was initiated by the peer: odd ids are initiated by the client, even ones by the server.
  [[nodiscard]] bool isPeerStream(uint32_t streamId) const noexcept { return ((streamId & 1U) != 0) == _isServer; }

  // Whether a stream absent from _streams was never opened (idle, RFC 9113 §5.1): its id is above the last one opened
  // by its initiator. A lower one was closed, then pruned, or skipped by its initiator (implicitly closed, §5.1.1).
  // After the GOAWAY of this endpoint, a stream of the peer above its last stream id is not idle but ignored (§6.8):
  // the peer may have opened it before receiving the GOAWAY, and its frames are discarded instead of failing the
  // connection.
  [[nodiscard]] bool isIdleStream(uint32_t streamId) const noexcept {
    if (isPeerStream(streamId)) {
      return streamId > _lastPeerStreamId && _state != ConnectionState::GoAwaySent;
    }
    return streamId > _lastLocalStreamId;
  }

  // Whether a stream absent from _streams was opened, then pruned (see pruneClosedStreams()): a stream of the client
  // (the server does not push) up to the last one it opened, unless it skipped it (see _skippedStreamIds).
  [[nodiscard]] bool wasPruned(uint32_t streamId) const noexcept;

  // Remember the stream ids that the client skipped by opening 'streamId' after _lastPeerStreamId.
  void recordSkippedStreamIds(uint32_t streamId);

  /// Give back the connection-level credit once half of it was consumed (see handleDataFrame()).
  void replenishConnectionRecvWindow();

  // Give back the credit of a stream able to receive, once half of it was consumed.
  void replenishStreamRecvWindow(Http2Stream& stream);

  // The receive window of the stream 'streamId', opened now.
  [[nodiscard]] uint32_t newStreamRecvWindow(uint32_t streamId) const noexcept;

  // Erase the oldest closed streams beyond the retention limit.
  void pruneClosedStreams();

  // ============================
  // HPACK
  // ============================

  // Reserve the output of a header block, and return the position of the block, after the room of its frame header.
  [[nodiscard]] std::size_t beginHeaderBlock(std::size_t plainHeadersSize, std::size_t pseudoHeadersReserve);

  // Frame the header block written in the output from 'blockPos' (see beginHeaderBlock()): one HEADERS frame, followed
  // by CONTINUATION frames when it is larger than the maximum frame size of the peer.
  void finishHeaderBlock(uint32_t streamId, bool endStream, std::size_t blockPos, uint64_t headerListSize);

  /// Decode an HPACK header block and deliver decoded headers via `setOnHeadersDecoded`.
  /// Returns `CompressionError` for invalid HPACK and `ProtocolError` for malformed fields.
  ErrorCode decodeAndEmitHeaders(uint32_t streamId, std::span<const std::byte> headerBlock, bool endStream);

  // Ignore the field block of a closed stream (reset by this endpoint for instance), like any frame on it (RFC 9113
  // §5.1), after decoding it: the HPACK decoding state is shared by the whole connection (RFC 9113 §4.3). Only a
  // compression error fails the connection.
  ProcessResult discardFieldBlock(std::span<const std::byte> headerBlock);

  // Process the complete field block of a HEADERS frame (and of its CONTINUATION frames) on a stream: decoded and
  // delivered, or only decoded when the stream does not accept it.
  ProcessResult processFieldBlock(Http2Stream& stream, std::span<const std::byte> headerBlock, bool endStream);

  // ============================
  // Output helpers
  // ============================

  void sendSettings();

  void sendSettingsAck();

  // Check that a stream can send this DATA, and account for it.
  [[nodiscard]] ErrorCode prepareSendData(Http2Stream& stream, std::size_t dataSize, bool endStream);

  void queueDataBlock(HttpMessageData&& owner, std::span<const std::byte> data, uint32_t streamId, bool endStream) {
    queueOutputBlock(std::move(owner), data, streamId, endStream, OutputBlock::Kind::Data);
  }

  // Queue 'payload' (DATA or a header block, depending on 'kind'), owned by 'owner', after the output buffer bytes.
  void queueOutputBlock(HttpMessageData&& owner, std::span<const std::byte> payload, uint32_t streamId, bool endStream,
                        OutputBlock::Kind kind);

  // See the public one. The output also ends before the block at 'endBlockIndex', _outputBlocks.size() for all of it.
  std::size_t getPendingOutputFragments(StringViewBuffer& fragments,
                                        vector<OutputBlock>::size_type endBlockIndex) const;

  static constexpr auto kNoOutputBlock = static_cast<vector<OutputBlock>::size_type>(-1);

  // Insert a block before the one at 'blockIndex'. Not inlined in its two calls: its code is large, and rarely run.
  AERONET_NOINLINE void insertOutputBlock(vector<OutputBlock>::size_type blockIndex, OutputBlock&& block);

  // Send the control frame written last, the last 'frameSize' bytes of the output buffer, ahead of the output queued
  // before it, if there is enough of it (see sendLastFrameAhead()).
  void prioritizeLastFrame(std::size_t frameSize);

  // Move the control frame written last, the last 'frameSize' bytes of the output buffer, to the first frame boundary
  // of the pending output which is beyond the bytes that the transport may already have encrypted.
  void sendLastFrameAhead(std::size_t frameSize);

  // Copy 'frame' to a Control block at this boundary, 'bufferSize' being the size of the output buffer without it.
  // Returns the index of the block.
  [[nodiscard]] vector<OutputBlock>::size_type insertControlBlock(std::span<const std::byte> frame,
                                                                  std::size_t bufferSize);

  // Move forward a position of the output buffer, at the start of a frame, to the start of the next one.
  [[nodiscard]] std::size_t nextBufferFramePos(std::size_t framePos) const noexcept {
    return framePos + FrameHeader::kSize +
           ParseFrameHeader({_outputBuffer.data() + framePos, FrameHeader::kSize}).length();
  }

  // Move _outputFramePos forward to the first frame starting at or after _outputWritePos.
  void skipWrittenBufferFrames() noexcept;

  void recordFrame(bool sent, FrameType type, uint64_t payloadBytes, uint64_t count = 1UL) const noexcept;

  void recordHpack(bool sent, uint64_t compressedBytes, uint64_t headerListSize) const noexcept;

  void recordStreamOpened(bool locallyInitiated) const noexcept;

  void recordStreamClosed(uint32_t streamId, ErrorCode errorCode) const noexcept;

  // Record the priority of `stream` (unless Http2Config::enablePriority is false), on the root beyond
  // maxPriorityTreeDepth, a dependency on one of its descendants first moving that descendant (RFC 7540 §5.3.3).
  void recordPriority(Http2Stream& stream, uint32_t streamDependency, uint8_t weightMinusOne, bool exclusive) noexcept;

  // Count a received DATA, HEADERS or CONTINUATION frame, empty if it carries neither bytes nor any of its END flags.
  // Returns whether the empty frames received in a row exceed their bound (see kMaxConsecutiveEmptyFrames).
  [[nodiscard]] bool isEmptyFrameFlood(bool emptyFrame) noexcept;

  // ============================
  // Error handling
  // ============================

  void writeGoAway(ErrorCode errorCode, ErrorMsg msg);

  ProcessResult connectionError(ErrorCode code, ErrorMsg msg);
  ProcessResult streamError(uint32_t streamId, ErrorCode code, ErrorMsg msg);

  // ============================
  // Member variables
  // ============================

  Http2Config _localSettings;
  PeerSettings _peerSettings;
  uint32_t _activeStreamCount{0};  // after _peerSettings, in the room left before the 8-byte aligned fields

  // Stream management
  Http2StreamTable _streams;
  // The closed streams retained in _streams for their late frames, oldest first (see pruneClosedStreams()).
  vector<uint32_t> _closedStreamsFifo;
  // The stream ids that the client skipped, oldest first: its last ranges only (see recordSkippedStreamIds()). Empty
  // for most clients, which open their streams in sequence, like this endpoint as a client.
  vector<SkippedStreamIds> _skippedStreamIds;

  // Timers (see checkTimeouts()), the epoch when not running. startTimeouts() starts the SETTINGS one, no longer
  // checked once they are acknowledged, and the field block one, checked while _headerBlockStreamId is set.
  std::chrono::steady_clock::time_point _settingsAckDeadline;
  std::chrono::steady_clock::time_point _pingAckDeadline;
  std::chrono::steady_clock::time_point _headerBlockDeadline;

  uint32_t _headerBlockStreamId{0};  // the stream whose field block waits for a CONTINUATION frame, 0 if none
  uint32_t _lastPeerStreamId{0};
  uint32_t _lastLocalStreamId{0};

  // Security hardening: PRIORITY frames since the last stream opened by the client, this endpoint or the peer (flood
  // mitigation, see kMaxPriorityFrames)
  uint32_t _priorityFrameCount{0};

  // Security hardening: the streams opened by the peer, and those of them ended by a reset (see
  // Http2Config::maxResetStreams). At most 2^30 streams of the peer fit in the 31-bit stream identifiers.
  uint32_t _nbPeerStreamsOpened{0};
  uint32_t _nbPeerStreamsReset{0};

  // Flow control
  int32_t _connectionSendWindow;
  int32_t _connectionRecvWindow;

  // HPACK state
  HpackEncoder _hpackEncoder;
  HpackDecoder _hpackDecoder;

  // Header block accumulation (for CONTINUATION frames)
  RawBytes _headerBlockBuffer;

  // Output: the frames written in '_outputBuffer', with the queued blocks inserted at their buffer offset. The buffer
  // is kept across the blocks (and its capacity across responses), only its written bytes being erased.
  vector<OutputBlock> _outputBlocks;
  RawBytes _outputBuffer;
  std::size_t _outputBlocksSize{0};
  vector<OutputBlock>::size_type _outputBlockReadPos{0};
  // The Control block of the frames sent ahead since the last write, kNoOutputBlock if there is none.
  vector<OutputBlock>::size_type _controlBlockIndex{kNoOutputBlock};
  std::size_t _outputWritePos{0};
  // The start of a frame of the output buffer, or its end. It follows _outputWritePos, which may be in the middle of a
  // frame, only when needed (see skipWrittenBufferFrames()).
  std::size_t _outputFramePos{0};

  // Callbacks
  EventSink* _pSink{nullptr};
  tracing::TelemetryContext* _pTelemetryContext;

  ConnectionState _state{ConnectionState::AwaitingPreface};

  // Security hardening: the DATA, HEADERS and CONTINUATION frames received in a row without bytes nor END flag.
  uint8_t _nbConsecutiveEmptyFrames{0};

  bool _settingsSent{false};
  bool _settingsAcked{false};
  bool _isServer;
  bool _headerBlockEndStream{false};
  // See outputHoldsData()
  bool _outputHoldsData{false};
  ClosedStreamsPruning _closedStreamsPruning{ClosedStreamsPruning::Immediate};
};

}  // namespace aeronet::http2
