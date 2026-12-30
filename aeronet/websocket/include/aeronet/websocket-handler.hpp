#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-frame.hpp"

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/websocket-deflate.hpp"
#endif

namespace aeronet::websocket {

#ifdef AERONET_ENABLE_ZLIB
class DeflateContext;
#endif

/// Callbacks for WebSocket events.
/// All callbacks are invoked on the event loop thread. A connection ends with exactly one call of onClose or onError.
struct WebSocketCallbacks {
  /// Called when a complete message (text or binary) is received.
  /// @param payload   The complete message payload (fragments reassembled), a view only valid during the call
  /// @param isBinary  True if binary message, false if text message
  /// Note: For text messages, the payload is guaranteed to be valid UTF-8.
  std::function<void(std::span<const std::byte> payload, bool isBinary)> onMessage;

  /// Called when a Ping frame is received.
  /// The handler automatically sends Pong response; this is informational.
  /// @param payload Ping payload (up to 125 bytes)
  std::function<void(std::span<const std::byte> payload)> onPing;

  /// Called when a Pong frame is received.
  /// @param payload Pong payload (up to 125 bytes)
  std::function<void(std::span<const std::byte> payload)> onPong;

  /// Called when the connection ends: on the Close frame of the peer, answered automatically (its code,
  /// NoStatusReceived without code), or with AbnormalClosure when the transport closes without closing handshake
  /// (connection lost, idle timeout, unanswered Close frame after closeTimeout, server stopping, see
  /// WebSocketHandler::onTransportClosing()). Nothing can be sent anymore.
  /// @param code   Close status code
  /// @param reason Close reason string
  std::function<void(CloseCode code, std::string_view reason)> onClose;

  /// Called when a protocol error occurs.
  /// The connection will be closed after this callback, without onClose.
  /// @param code    Error close code (e.g., ProtocolError, InvalidPayloadData)
  /// @param message Error description
  std::function<void(CloseCode code, std::string_view message)> onError;
};

/// WebSocket protocol handler implementing IProtocolHandler.
///
/// Handles WebSocket frame parsing, message assembly, control frames,
/// and close handshake according to RFC 6455.
///
/// Usage:
///   1. Create with configuration and callbacks
///   2. Install as ConnectionState.protocolHandler after successful upgrade
///   3. Server routes incoming data through processInput()
///   4. Use sendText/sendBinary/sendClose to transmit data
///
/// Thread safety: Not thread-safe (designed for single-threaded event loop).
class WebSocketHandler final : public IProtocolHandler {
 public:
  /// Create a WebSocket handler.
  /// @param config     Configuration options
  /// @param callbacks  Event callbacks (can be set later via setCallbacks)
  /// @param deflateParams Optional negotiated deflate parameters for compression, ignored if config.deflateConfig is
  ///                      not enabled
  /// @param sharedStreams Streams shared by the connections of an event loop, used by the compression for the
  ///                      directions negotiated without context takeover (see enableCompression()), if not null. They
  ///                      must outlive the handler.
  explicit WebSocketHandler(WebSocketConfig config = WebSocketConfig(),
                            WebSocketCallbacks callbacks = WebSocketCallbacks()
#ifdef AERONET_ENABLE_ZLIB
                                ,
                            DeflateNegotiatedParams deflateParams = DeflateNegotiatedParams(),
                            SharedDeflateStreams* sharedStreams = nullptr
#endif
  );

  // Non-copyable, movable
  WebSocketHandler(const WebSocketHandler&) = delete;
  WebSocketHandler& operator=(const WebSocketHandler&) = delete;
  WebSocketHandler(WebSocketHandler&&) noexcept;
  WebSocketHandler& operator=(WebSocketHandler&&) noexcept;

  ~WebSocketHandler() override;

  // IProtocolHandler implementation
  [[nodiscard]] ProtocolType type() const noexcept override { return ProtocolType::WebSocket; }

  [[nodiscard]] ProtocolProcessResult processInput(std::span<const std::byte> data) override;

  [[nodiscard]] std::span<const std::byte> getPendingOutput() const noexcept override {
    std::span<const std::byte> pending(_outputBuffer.begin() + _outputOffset, _outputBuffer.end());
    return pending.empty() ? _unbufferedPayload : pending;
  }

  bool getPendingOutputFragments(StringViewBuffer& fragments) const override;

  [[nodiscard]] std::size_t pendingOutputSize() const noexcept override {
    return _outputBuffer.size() - _outputOffset + _unbufferedPayload.size();
  }

  void onOutputWritten(std::size_t bytesWritten) override;

  void releaseInput() override;

  /// Ends the connection: unless onClose or onError was called, calls onClose with AbnormalClosure.
  void onTransportClosing() override;

  /// A callback threw while the input was processed: the connection fails with InternalError (1011), the rest of the
  /// input is ignored, and onTransportClosing() reports its end.
  void onInputProcessingException() override;

  bool drainOutputBuffer(HttpMessageData& dest) override;

  /// While the server drains, closes the connection with Going Away (1001), then waits for the peer's Close frame, for
  /// closeTimeout at most. Returns false once it elapsed.
  [[nodiscard]] bool onSweep(std::chrono::steady_clock::time_point now, bool draining) override;

  /// The closing handshake is complete: the peer sent its Close frame.
  [[nodiscard]] bool inputEnded() const noexcept override { return isCloseComplete(); }

  // WebSocket-specific API

  /// Set or update callbacks.
  void setCallbacks(WebSocketCallbacks callbacks);

  /// From onMessage: processInput() returns once this message is delivered, without consuming the next frames.
  void pauseInput() noexcept { _inputPaused = true; }

  /// Send a text message.
  /// @param text UTF-8 encoded text message. The peer fails the connection on invalid UTF-8 (RFC 6455 §8.1): it is a
  ///             precondition, checked by an assert in debug builds only.
  /// @return true if queued successfully, false if connection is closing
  bool sendText(std::string_view text);

  /// Send a binary message.
  /// @param data Binary data to send
  /// @return true if queued successfully, false if connection is closing
  bool sendBinary(std::span<const std::byte> data) { return sendData(Opcode::Binary, data); }

  /// Send a Ping frame.
  /// @param payload Optional payload (max 125 bytes)
  /// @return true if queued successfully, false if connection is closing
  bool sendPing(std::span<const std::byte> payload = {});

  /// Send a Pong frame (usually automatic in response to Ping).
  /// @param payload Payload to echo back
  /// @return true if queued successfully, false if connection is closing
  bool sendPong(std::span<const std::byte> payload);

  /// Initiate close handshake.
  /// @param code   Close status code
  /// @param reason Close reason (max ~123 bytes, will be truncated)
  /// @return true if close frame was sent, false if already closing
  bool sendClose(CloseCode code = CloseCode::Normal, std::string_view reason = {});

  /// Check if the connection is in closing state.
  [[nodiscard]] bool isClosing() const noexcept { return _closeState != CloseState::Open; }

  /// Check if the close handshake is complete (ready to close transport).
  [[nodiscard]] bool isCloseComplete() const noexcept { return _closeState == CloseState::Closed; }

  /// Get current configuration.
  [[nodiscard]] const WebSocketConfig& config() const noexcept { return _config; }

#ifdef AERONET_ENABLE_ZLIB
  /// Check if compression is enabled.
  [[nodiscard]] bool hasCompression() const noexcept { return static_cast<bool>(_deflateContext); }

  /// Enable permessage-deflate with the negotiated parameters, keeping the callbacks and configuration.
  /// Used when compression is negotiated for a handler created without it (e.g. by an endpoint factory).
  /// The directions negotiated without context takeover use sharedStreams if not null (the streams of the event loop
  /// serving the connection, which must outlive this handler) instead of streams of their own.
  void enableCompression(DeflateNegotiatedParams deflateParams, SharedDeflateStreams* sharedStreams = nullptr);
#endif

  /// Get the time when our Close frame was queued (for timeout tracking).
  /// Returns a zero duration if not in closing state.
  [[nodiscard]] std::chrono::steady_clock::time_point closeInitiatedAt() const noexcept { return _closeInitiatedAt; }

  /// Check if the close handshake has timed out.
  /// Returns true once closeTimeout elapsed at 'now' since our Close frame was queued: the peer did not answer it, or
  /// did not read it (the answer to its own Close frame).
  [[nodiscard]] bool hasCloseTimedOut(
      std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const noexcept {
    return isClosing() && now >= DeadlineAfter(_closeInitiatedAt, _config.closeTimeout);
  }

  /// Force close the connection after timeout (call after hasCloseTimedOut() returns true).
  /// This marks the close handshake as complete without receiving peer's close frame.
  void forceCloseOnTimeout() noexcept {
    if (_closeState == CloseState::CloseSent) {
      _closeState = CloseState::Closed;
    }
  }

  /// Timeout reported by checkTimeouts().
  enum class Timeout : uint8_t {
    None,   // no timeout elapsed
    Idle,   // nothing was received for idleTimeout
    Close,  // our Close frame was not answered, or not written, within closeTimeout (see hasCloseTimedOut())
  };

  /// Earliest time at which checkTimeouts() must run, given the time of the last activity of the connection.
  /// Returns time_point::max() when no timeout applies (no idle timeout and no close handshake in progress).
  [[nodiscard]] std::chrono::steady_clock::time_point nextTimeoutCheck(
      std::chrono::steady_clock::time_point lastActivity) const noexcept;

  /// Check the idle and close timeouts at 'now'. When the connection has been idle for half of idleTimeout, queues a
  /// Ping frame (autoPing, once per idle period). Returns the elapsed timeout: the connection must then be closed.
  Timeout checkTimeouts(std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point lastActivity);

 private:
  friend struct WebSocketHandlerTestAccess;

  /// Whether the input of the peer is processed, and the end of the connection reported to the application.
  enum class End : uint8_t {
    None,          // the input is processed
    InputIgnored,  // a callback threw: the input is ignored, onTransportClosing() reports the end
    Reported,      // onClose or onError was called (closing handshake done, or connection failed): input ignored
  };

  /// Close handshake state machine.
  enum class CloseState : uint8_t {
    Open,       // Normal operation
    CloseSent,  // We sent Close, waiting for peer's Close
    Closed,     // Close handshake complete
  };

  /// Masking keys of the next frames sent on the client side (defined in the source file).
  struct MaskingKeys;

  /// State for message reassembly from fragments.
  struct MessageState {
    RawBytes buffer;              // Accumulated payload from fragments
    Opcode opcode{Opcode::Text};  // Message type from first fragment
    bool inProgress{false};       // True when receiving a fragmented message
    // Uncompressed text: size of the incomplete code point ending the buffer, validated with the next fragment
    uint8_t utf8TailSize{0};
  };

  /// Largest payload of the frame starting with 'firstByte': maxFrameSize, and for a data frame what its message may
  /// still hold, so that a too large message fails at the header of its frame, before its payload is buffered.
  [[nodiscard]] std::size_t maxFramePayloadSize(std::byte firstByte) const noexcept;

  /// Fail the connection on a frame whose payload exceeds maxFramePayloadSize().
  ProtocolProcessResult failOversizedFrame(const FrameHeader& header);

  /// Process a single complete frame.
  /// @return Processing result
  ProtocolProcessResult processFrame(const FrameParseResult& frame);

  /// Handle a data frame (Text, Binary, Continuation).
  ProtocolProcessResult handleDataFrame(const FrameHeader& header, std::span<const std::byte> payload);

  /// Handle a frame of a fragmented or compressed message: its payload is appended to the message buffer.
  AERONET_NOINLINE ProtocolProcessResult handleBufferedDataFrame(const FrameHeader& header,
                                                                 std::span<const std::byte> payload);

  /// Handle a control frame (Ping, Pong, Close).
  ProtocolProcessResult handleControlFrame(const FrameHeader& header, std::span<const std::byte> payload);

  /// Complete a message (called when FIN=1 after fragment reassembly or decompression).
  ProtocolProcessResult completeMessage();

  /// Forget the message being received (complete or not), and free the memory of its buffers if they grew too large.
  void resetMessage() noexcept;

  /// Fail the WebSocket connection (RFC 6455 §7.1.7): report the error to onError, send a Close frame with code, and
  /// forget the message being received. Returns the Close action.
  ProtocolProcessResult failConnection(CloseCode code, std::string_view message);

  /// Queue a frame for sending.
  void queueFrame(Opcode opcode, std::span<const std::byte> payload, bool fin = true);

  /// Masking key of the next frame sent on the client side, from the secure generator of the system (RFC 6455 §5.3).
  MaskingKey nextMaskingKey();

  /// Send a data message with optional compression.
  bool sendData(Opcode opcode, std::span<const std::byte> payload);

  /// Queue a data message compressed. Returns false, the message not queued, if it must be sent uncompressed:
  /// compression not negotiated (or not built), message too small or that does not shrink.
  bool trySendCompressed(Opcode opcode, std::span<const std::byte> payload);

  /// Before appending anything else to the output buffer: erase its written bytes if they are many, then copy
  /// _unbufferedPayload at its end.
  void prepareOutputAppend();

  /// Tells whether _unbufferedPayload is a part of the processed input (not of _compressBuffer).
  [[nodiscard]] bool unbufferedPayloadInInput() const noexcept;

  // The fields that each message reads or writes come first, up to the onMessage callback.
#ifdef AERONET_ENABLE_ZLIB
  std::unique_ptr<DeflateContext> _deflateContext;  // Compression context (null if not negotiated)
#endif
  std::chrono::steady_clock::time_point _idlePingSentAt;  // Time of the last Ping sent by checkTimeouts()
  RawBytes _outputBuffer;                                 // Pending output data
  std::size_t _outputOffset{0};                           // Bytes of _outputBuffer already written
  // Input being processed by processInput() (empty outside of it).
  std::span<const std::byte> _input;
  // Payload of the last queued frame, sent from where it is, after _outputBuffer, which holds its header: in the
  // processed input (a large echo), copied by releaseInput() if the transport did not take all of it, or in
  // _compressBuffer (a large compressed message), copied before this buffer is written again. Copied to _outputBuffer
  // before anything else is queued.
  std::span<const std::byte> _unbufferedPayload;
#ifdef AERONET_ENABLE_ZLIB
  RawBytes _compressBuffer;  // Output of the compression / decompression (may hold _unbufferedPayload)
#endif
  MessageState _message;  // Current message being assembled
  CloseState _closeState{CloseState::Open};
  bool _messageCompressed{false};  // True if current message was received with RSV1 set
  bool _inputPaused{false};        // processInput() stops after the current frame (pauseInput())
  End _end{End::None};
  WebSocketConfig _config;
  WebSocketCallbacks _callbacks;
  std::chrono::steady_clock::time_point _closeInitiatedAt;  // Time when our Close frame was queued
  // Masking keys of the frames sent on the client side, allocated with the first one (none on the server side).
  std::unique_ptr<MaskingKeys> _maskingKeys;
};

/// Create a WebSocket handler for server-side use.
/// Convenience factory function.
[[nodiscard]] std::unique_ptr<WebSocketHandler> CreateServerWebSocketHandler(
    WebSocketCallbacks callbacks = WebSocketCallbacks(), std::size_t maxMessageSize = kDefaultMaxMessageSize);

/// Create a WebSocket handler for client-side use.
/// Convenience factory function.
[[nodiscard]] std::unique_ptr<WebSocketHandler> CreateClientWebSocketHandler(
    WebSocketCallbacks callbacks = WebSocketCallbacks(), std::size_t maxMessageSize = kDefaultMaxMessageSize);

}  // namespace aeronet::websocket
