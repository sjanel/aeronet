#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/zerocopy-output.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <coroutine>
#endif

namespace aeronet {

/// Protocol type identifier for runtime protocol switching.
/// Used after successful Upgrade (101) or ALPN negotiation.
enum class ProtocolType : uint8_t {
  Http11,     // HTTP/1.1 (default)
  WebSocket,  // WebSocket (RFC 6455)
  Http2,      // HTTP/2 (RFC 9113, formerly RFC 7540)
};

/// Result of processing incoming data by a protocol handler.
struct ProtocolProcessResult {
  enum class Action : uint8_t {
    Continue,        // More data needed or processing can continue
    ResponseReady,   // A response/frame is ready to be sent
    Upgrade,         // Protocol upgrade requested (101 Switching Protocols)
    Close,           // Connection should be closed gracefully
    CloseImmediate,  // Connection should be closed immediately (protocol error)
  };

  std::size_t bytesConsumed{0};  // Bytes consumed from input buffer
  Action action{Action::Continue};
  // The pending output refers to the processed input: it must be written, then releaseInput() called, before the input
  // is modified or freed.
  bool outputRefersToInput{false};
};

/// Base interface for protocol handlers.
///
/// This abstraction enables the server to support multiple protocols (HTTP/1.1,
/// WebSocket, HTTP/2) through a common interface. Each protocol implementation
/// handles its own framing, parsing, and response generation.
///
/// Lifecycle:
///   1. Connection accepted -> HTTP/1.1 handler installed (default)
///   2. Client requests upgrade (Upgrade header or ALPN) -> switchProtocol() called
///   3. New protocol handler processes subsequent data
///
/// Thread safety:
///   Protocol handlers are not thread-safe by design; they execute on the
///   server's single-threaded event loop.
class IProtocolHandler {
 public:
  virtual ~IProtocolHandler() = default;

  /// Returns the protocol type this handler implements.
  [[nodiscard]] virtual ProtocolType type() const noexcept = 0;

  /// Process incoming data from the connection.
  ///
  /// @param data   Incoming bytes from the transport layer
  /// @return       Processing result indicating next action
  ///
  /// The handler should:
  ///   - Parse incoming frames/messages according to protocol rules
  ///   - Return how many bytes were consumed
  ///   - Indicate if a response is ready, upgrade requested, or error occurred
  [[nodiscard]] virtual ProtocolProcessResult processInput(std::span<const std::byte> data) = 0;

  /// Get pending output data to be written to the transport.
  [[nodiscard]] virtual std::span<const std::byte> getPendingOutput() const noexcept = 0;

  /// Replace `fragments` with the ordered pending output views for gather writes: all of them, or those before the
  /// first region of a file in the output if any. Returns whether there is one, sent by sendFileRegion() right after
  /// them (at once if there is none).
  virtual bool getPendingOutputFragments(StringViewBuffer& fragments) const {
    fragments.clear();
    const auto pending = getPendingOutput();
    assert(!pending.empty());
    fragments.emplace_back(reinterpret_cast<const char*>(pending.data()), pending.size());
    return false;
  }

  /// Replace `fragments` with the start of the pending output, for a write with MSG_ZEROCOPY if it has a payload of at
  /// least `minPayloadSize` bytes: this payload and the ones around it are read in place, and what is between them
  /// (frame headers, small payloads) is moved to `copies`, as the handler reuses its memory once written. Too much
  /// output before the large payload is to be written first, without MSG_ZEROCOPY (ZerocopyOutput::nbPayloads is 0).
  /// The output ends before a payload that would take the memory to retain beyond `maxRetainedSize`, the first one
  /// excepted, each one counting for at least `minPayloadSize`. By default, no output is worth it (its size is 0).
  /// Once some of it is written with MSG_ZEROCOPY, onZerocopyOutputWritten() is called instead of onOutputWritten():
  /// the handler hands the memory of these payloads over to its connection instead of freeing it, at most
  /// ZerocopyOutput::nbPayloads times (see ConnectionState::retainZerocopyBuffer()).
  virtual ZerocopyOutput getZerocopyOutput([[maybe_unused]] StringViewBuffer& fragments,
                                           [[maybe_unused]] RawChars& copies,
                                           [[maybe_unused]] std::size_t minPayloadSize,
                                           [[maybe_unused]] std::size_t maxRetainedSize) const {
    return {};
  }

  /// Send a part of the region of a file at the start of the pending output (see getPendingOutputFragments()) to the
  /// transport, like a write. Without error nor bytes sent, the handler waits for the disk (see onFileLoaded()).
  virtual TransportResult sendFileRegion() { return {0, TransportHint::Error}; }

  /// Return the total pending output size.
  [[nodiscard]] virtual std::size_t pendingOutputSize() const noexcept { return getPendingOutput().size(); }
  /// Check if the handler has pending outbound data to write.

  [[nodiscard]] bool hasPendingOutput() const noexcept { return pendingOutputSize() != 0; }

  /// Tells whether the pending output, waiting for the socket, stops the reading of the input. By default, any pending
  /// output does: it is read once the output is written.
  [[nodiscard]] virtual bool outputBlocksInput() const noexcept { return hasPendingOutput(); }

  /// Notify the handler that output was successfully written.
  /// @param bytesWritten Number of bytes successfully written to transport
  virtual void onOutputWritten(std::size_t bytesWritten) = 0;

  /// Same for the first bytes of getZerocopyOutput(), written with MSG_ZEROCOPY.
  virtual void onZerocopyOutputWritten(std::size_t bytesWritten) { onOutputWritten(bytesWritten); }

  /// Called once the output that processInput() reported referring to its input (outputRefersToInput) was written as
  /// far as the transport accepted, before that input is modified or freed: the handler copies the part still unsent.
  virtual void releaseInput() {}

  /// Discard queued output when the transport can no longer make progress.
  virtual void discardPendingOutput() noexcept {
    for (;;) {
      const auto pending = getPendingOutput();
      if (pending.empty()) {
        return;
      }
      onOutputWritten(pending.size());
    }
  }

  /// Called when serving the connection threw, mostly in processInput() (an exception of an application callback, or an
  /// allocation failure): what was processed of the input is unknown, and the connection closes once its pending output
  /// is written. By default this output is discarded, the state of the protocol being unknown.
  virtual void onInputProcessingException() { discardPendingOutput(); }

  /// Called when the underlying transport is about to be closed.
  /// Allows cleanup of protocol-specific state.
  virtual void onTransportClosing() = 0;

  /// Called by the maintenance of the server, which then sends the output queued meanwhile: when a timer of an HTTP/2
  /// handler elapses, and periodically while the server drains. Runs the timers of the handler, which lets its current
  /// requests complete during a drain, then requests the close of its connection.
  /// @return false when the connection should be closed now.
  [[nodiscard]] virtual bool onSweep([[maybe_unused]] std::chrono::steady_clock::time_point now,
                                     [[maybe_unused]] bool draining) {
    return true;
  }

  /// Tells whether the peer sends nothing more (a WebSocket peer after its Close frame): its connection then closes
  /// without lingering. By default it may still send.
  [[nodiscard]] virtual bool inputEnded() const noexcept { return false; }

  /// Tells whether requests are in progress on the connection: the keep-alive idle timeout, which applies between
  /// requests, does not close it meanwhile (a response waiting for flow-control credit produces no socket event).
  [[nodiscard]] virtual bool hasRequestsInProgress() const noexcept { return false; }

  /// Called once the region at 'offset' of the file sent on stream 'streamId' (possibly closed since) was loaded from
  /// the disk (see internal::FileLoader). Returns true if a file waited for it: its output is written next.
  [[nodiscard]] virtual bool onFileLoaded([[maybe_unused]] uint32_t streamId, [[maybe_unused]] std::size_t offset) {
    return false;
  }

  /// Tells whether a file is being loaded, onFileLoaded() being called next.
  [[nodiscard]] virtual bool isLoadingFile() const noexcept { return false; }

  /// Called when the connection reached its keep-alive idle timeout, without request in progress: the handler queues
  /// what announces the close to its peer, the connection closing once its output is written.
  virtual void onKeepAliveTimeout() {}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  /// Tells whether background work started by an async handler of this connection is still running: the handler (and
  /// its connection state) must then be kept until it completes, even after the connection is closed.
  [[nodiscard]] virtual bool hasAsyncWorkInFlight() const noexcept { return false; }

  /// Tells whether some of this work is the one of a request in progress, whose response follows.
  [[nodiscard]] virtual bool isAwaitingDeferredWork() const noexcept { return false; }

  /// Destroys the async task identified by its coroutine handle without resuming it: its connection was closed while
  /// its background work was running, which has now completed.
  virtual void dropAsyncTask([[maybe_unused]] std::coroutine_handle<> handle) noexcept {}
#endif

  /// Drains all pending output into dest, returning true if any data was transferred.
  ///
  /// The default implementation copies pending output via getPendingOutput() + onOutputWritten().
  /// Protocol handlers may override this to perform a zero-copy move of their internal buffer.
  virtual bool drainOutputBuffer(HttpMessageData& dest) {
    bool drained = false;
    for (;;) {
      const auto pending = getPendingOutput();
      if (pending.empty()) {
        return drained;
      }
      dest.append(std::string_view(reinterpret_cast<const char*>(pending.data()), pending.size()));
      onOutputWritten(pending.size());
      drained = true;
    }
  }
};

}  // namespace aeronet
