#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-info.hpp"
#include "aeronet/file-load-progress.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/output-queue.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/zerocopy-buffers.hpp"
#include "aeronet/zerocopy.hpp"

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/tls-config.hpp"
#include "aeronet/tls-handshake-callback.hpp"
#include "aeronet/tls-handshake-observer.hpp"
#include "aeronet/tls-metrics.hpp"
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/async-handler-state.hpp"
#include "aeronet/object-pool.hpp"
#endif

struct sockaddr_storage;

namespace aeronet {

namespace internal {
struct SharedBuffers;
}  // namespace internal

struct HttpServerConfig;

#ifdef AERONET_ENABLE_OPENSSL
class TlsContext;
#endif

// The state of a connection of the server. The part read by its requests (TLS information, client address) is its
// ConnectionInfo base.
struct ConnectionState : public ConnectionInfo {
  void initializeStateNewConnection(const HttpServerConfig& config, const sockaddr_storage& peerAddress);

  [[nodiscard]] bool isDrainCloseRequested() const noexcept { return closeMode == CloseMode::DrainThenClose; }
  [[nodiscard]] bool isAnyCloseRequested() const noexcept { return closeMode != CloseMode::None; }
  // Tells whether the connection, whose write side is shut down, discards its input until the client closes it (see
  // internal::ConnectionIo::startLingeringClose()).
  [[nodiscard]] bool isLingering() const noexcept { return closeMode == CloseMode::Linger; }

  [[nodiscard]] bool isTunneling() const noexcept { return peerFd != kInvalidHandle; }
  [[nodiscard]] bool isSendingFile() const noexcept { return fileSendActive; }

  [[nodiscard]] bool hasPendingOutput() const noexcept {
    return !outQueue.empty() || (protocolHandler != nullptr && protocolHandler->hasPendingOutput());
  }

  // Tells whether output is still to write: buffered output, or a file being sent. Once flushed, it waits for the
  // socket.
  [[nodiscard]] bool hasPendingOutputOrFile() const noexcept { return hasPendingOutput() || isSendingFile(); }

  // Tells whether the output waiting for the socket stops the reading of the input (see inputBlockedByOutput): any
  // HTTP/1 output (the 101 response of an upgrade included), and the output of a protocol handler unless it reads on
  // below its own limit (see IProtocolHandler::outputBlocksInput()).
  [[nodiscard]] bool outputBlocksInput() const noexcept {
    return !outQueue.empty() || isSendingFile() || (protocolHandler != nullptr && protocolHandler->outputBlocksInput());
  }

  // Size of the HTTP/1 output not written yet (the files to send excluded).
  [[nodiscard]] std::size_t bufferedOutputBytes() const noexcept { return outQueue.bytes(); }

  // Tells whether the output of this connection is encrypted by OpenSSL (TLS without kTLS send), which writes each of
  // its TLS records on its own.
  [[nodiscard]] bool encryptsOutputInUserSpace() const noexcept;

  // Tells whether the DATA frames of files can be written with sendfile(): the socket is plain, or encrypted by the
  // kernel (kTLS). Only on Linux, the only system where it was measured to be faster.
  [[nodiscard]] bool sendsFilesWithSendfile() const noexcept {
#ifdef AERONET_LINUX
    return transport && transport.supportsSendfile();
#else
    return false;
#endif
  }

  // Tells whether a flush of 'nbBytes' of output, written in several parts if 'severalParts' (like a response head then
  // its file), should be wrapped in TCP_CORK (see corkable): only when it most likely takes several writes, that it
  // coalesces into full TCP segments. A single write gains nothing from it, at the cost of two setsockopt syscalls.
  [[nodiscard]] bool needsCork(std::size_t nbBytes, bool severalParts) const noexcept;

  // needsCork() for a flush of all the pending output: the HTTP/1 output with its files, then the protocol handler one.
  [[nodiscard]] bool flushNeedsCork() const noexcept;

  // Tells whether a requested drain close can proceed. Besides buffered output, it waits for the files being loaded,
  // and for the completion of the zerocopy sends: after close, the kernel would still send from their buffers, released
  // with the connection. After the end of the input, also for the responses that deferred work still prepares.
  [[nodiscard]] bool canCloseConnectionForDrain() const noexcept {
    return isDrainCloseRequested() && !hasPendingOutput() && tunnelOrFileBuffer.empty() && !isSendingFile() &&
           !hasZerocopySendsInFlight() && !isLoadingProtocolFile() &&
           !(eofReceived && isProtocolAwaitingDeferredWork());
  }

  // Tells whether the protocol handler waits for a file to be loaded from the disk: its output then goes on, without
  // any event of the connection.
  [[nodiscard]] bool isLoadingProtocolFile() const noexcept {
    return protocolHandler != nullptr && protocolHandler->isLoadingFile();
  }

  // Same for the deferred work of its requests in progress, whose responses follow.
  // NOLINTNEXTLINE(readability-convert-member-functions-to-static) -- non-static to match the build with async handlers
  [[nodiscard]] bool isProtocolAwaitingDeferredWork() const noexcept {
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    return protocolHandler != nullptr && protocolHandler->isAwaitingDeferredWork();
#else
    return false;
#endif
  }

  // Tells whether the input is not watched, being not read for now (see internal::ConnectionIo::unwatchInput()).
  // NOLINTNEXTLINE(readability-convert-member-functions-to-static) -- non-static to match the Windows build
  [[nodiscard]] bool isInputUnwatched() const noexcept {
#ifdef AERONET_WINDOWS
    return inputUnwatched;
#else
    return false;
#endif
  }

  // Tells whether the file being sent waits for the disk, not for the client.
  [[nodiscard]] bool isFileSendWaitingForDisk() const noexcept {
    return isSendingFile() && tunnelOrFileBuffer.empty() && fileSend.loadProgress.blocks(fileSend.filePayload.offset);
  }

  // Tells whether some zerocopy sends were not completed yet, as of their last poll (pollZerocopyCompletions()).
  // Always false when zerocopy is not used.
  [[nodiscard]] bool hasZerocopySendsInFlight() const noexcept {
    const PlainTransport* plain = transport.get<PlainTransport>();
    return plain != nullptr && plain->zerocopy().pendingCompletions();
  }

  // Tells whether the output queued while the input is served is left to the writable event of the socket, awaited by
  // an HTTP/2 connection with zerocopy sends in flight. HTTP/2 reads on meanwhile, and a send at each read would only
  // fill the room left by the last acknowledgements, each one costing its notification.
  [[nodiscard]] bool postponesServedOutput() const noexcept {
    return waitingWritable && protocol == ProtocolType::Http2 && hasZerocopySendsInFlight();
  }

  // Request to close after draining currently buffered writes (graceful half-close semantics).
  void requestDrainAndClose() {
    if (closeMode == CloseMode::None) {
      closeMode = CloseMode::DrainThenClose;
    }
  }

  // Reads up to chunkSize bytes (see HttpServerConfig::computeReadChunkSize()) into inBuffer, then adapts the read size
  // of the connection to the bytes read.
  TransportResult transportRead(const HttpServerConfig& config, std::size_t chunkSize);

  // A write never marks the TLS handshake as established, even when it completes it: only
  // SingleHttpServer::finalizeTlsHandshakeIfReady() does, after recording the negotiated parameters and setting up the
  // protocol selected by ALPN.
  TransportResult transportWrite(std::string_view data) { return transport.write(data); }

  TransportResult transportWrite(std::span<const std::string_view> buffers) { return transport.write(buffers); }

  // Writes the tunnel buffer, then shuts the write side down once it is empty if shutdownWritePending. Return true if
  // success, false if fatal error.
  bool tunnelTransportWrite(NativeHandle fd);

  // Result of a kernel sendfile operation performed on this connection's fileSend state.
  struct FileResult {
    // WouldBlock: the socket is full, the caller should enable writable interest. An interrupted syscall is retried.
    enum class Code : uint8_t { Read, Sent, WouldBlock, Error };

    std::size_t bytesDone{0};
    Code code{Code::Sent};
  };

  // if tls is false:
  //   Attempt to send up to maxChunk bytes from the currently tracked file via the kernel
  //   sendfile(2) syscall. The method updates fileSend.offset and fileSend.remaining on
  //   successful transfers. It does NOT modify EPOLL interest; the caller should consult
  //   the returned SendfileResult and invoke enableWritableInterest/disableWritableInterest
  //   as appropriate.
  // if tls is true:
  //   Read up to `maxBytes` from the tracked file into `tunnelOrFileBuffer`. The method
  //   will not request EPOLL changes or log; it simply fills the buffer and returns a
  //   structured result so callers can decide on logging/closing/enabling writable interest.
  // At most 'maxBytes' (not 0) are sent or read.
  FileResult transportFile(NativeHandle clientFd, bool tlsFlow,
                           std::size_t maxBytes = std::numeric_limits<std::size_t>::max());

  // Helper to set up request body streaming bridges for aggregated body reading.
  void installAggregatedBodyBridge() const { request().installAggregatedBodyBridge(pRequest->bodyContext); }

#ifdef AERONET_ENABLE_OPENSSL
  // Finalize TLS handshake (if this transport is TLS) and emit the handshake event.
  // Returns true if a TLS transport was finalized (caller may perform transport-specific book-keeping).
  bool finalizeAndEmitTlsHandshakeIfNeeded(NativeHandle fd, const TlsHandshakeCallback& cb, TlsMetricsInternal& metrics,
                                           const TLSConfig& cfg);
#endif
  // Resets the state of a closed connection for a new one. Called once it is cached for reuse (see
  // internal::ConnectionStorage): what the closed connection used is released then (its file, transport, TLS context,
  // protocol handler...), and its buffers above kMaxIdleBufferCapacity are halved. The smaller ones are kept as is.
  void reset();

  // Sets the file to send, before the HTTP/1 output not written yet (its response head being written). Returns true if
  // it is not empty (see isSendingFile()).
  bool attachFilePayload(FilePayload filePayload);

  void reclaimMemoryFromOversizedBuffers();

#ifdef AERONET_LINUX
  /// Reads the completion notifications of the zerocopy sends, and releases the buffers no longer read by the kernel
  /// (see internal::SharedBuffers::recycle()).
  /// Once the kernel reports a copy, stops using MSG_ZEROCOPY if zerocopyStopOnCopy is set.
  ZerocopyCompletions pollZerocopyCompletions(internal::SharedBuffers& sharedBuffers) noexcept;

  /// Retains 'data', written (in part) with MSG_ZEROCOPY, until the completion of the zerocopy sends issued so far:
  /// the kernel reads it until then. Freeing it earlier would let the kernel send whatever reuses its memory.
  void retainZerocopyBuffer(HttpMessageData data);

  /// Moves the first entry of outQueue to the retained buffers if zerocopy sends may read it. Never fails: the write
  /// that sent it made room for it, kept until then.
  void retainZerocopySentFront();
#endif

  /// Queues 'data' (its file payload included) behind the HTTP/1 output not written yet. Neither 'data' nor that output
  /// is copied, except small ones (see OutputQueue::CanMerge()): 'data' is then appended to the last of them, unless
  /// zerocopy sends may read it. Returns true if 'data' was appended to the output ahead of it (its buffer is then left
  /// to 'data'), false if queued on its own.
  bool queueOutput(HttpMessageData&& data) { return outQueue.push(std::move(data), !outQueueFrontZerocopySent); }

  struct GatheredOutput {
    std::size_t size;          // bytes of the gathered buffers
    std::size_t retainedSize;  // bytes of their messages (see HttpMessageData::retainedSize())
    std::size_t nbMessages;    // number of their messages
  };

  /// Gathers in 'buffers' (cleared first) the non-empty unsent buffers of the first entries of outQueue, written in a
  /// single write: up to the first one with a file payload included (its file is sent before what follows it), within
  /// 'maxBuffers' buffers. No file must be being sent (it is sent before outQueue).
  GatheredOutput gatherOutput(StringViewBuffer& buffers, std::size_t maxBuffers) const;

  /// Records that the first 'written' bytes of outQueue (gathered in a single write) were written, with MSG_ZEROCOPY if
  /// 'zerocopySent'. The written entries are released, or retained while zerocopy sends may read them, the file of the
  /// last one being attached to be sent next.
  void outputWritten(std::size_t written, bool zerocopySent);

  /// Removes the first entry of outQueue, fully written: released, or retained while zerocopy sends may read it. Its
  /// file payload, if any, is attached to be sent next.
  void popWrittenOutput();

  /// Drops the output not written yet (the first entry of outQueue being retained if zerocopy sends may read it, the
  /// queued entries, the file being sent and the output of the protocol handler), then requests a drain close.
  void clearBuffers();

  // The HTTP/1 request being received or served.
  struct Http1Request {
    HttpRequestView view;
    // Read position of its body (see installAggregatedBodyBridge()).
    HttpRequestView::AggregatedBodyContext bodyContext;
  };

  // The current HTTP/1 request (see pRequest).
  [[nodiscard]] HttpRequestView& request() const noexcept {
    assert(pRequest != nullptr);
    return pRequest->view;
  }

  // Progress of the decoding of the chunked body of the HTTP/1 request at the head of inBuffer, kept between the reads
  // of that body: each one decodes the chunks received since the previous one only, instead of the whole body again.
  // The chunks decoded are in bodyAndTrailersBuffer (unless the body is decompressed from its chunks, which are then
  // not copied, decided with its first chunk): it must be kept as is until the body is complete.
  struct ChunkedBodyProgress {
    bool operator==(const ChunkedBodyProgress&) const noexcept = default;

    // Offset, from the start of the request, of the first byte not decoded yet: the size line of the next chunk.
    // 0 if the decoding did not start (the request head is not empty).
    std::size_t pos{0};
    // Sum of the sizes of the chunks decoded: the size of the body before its decompression.
    std::size_t bodySize{0};
  };

  using HeadParseState = HttpRequestView::HeadParseState;

  // The state of the HTTP/1 request at the head of inBuffer kept between the passes serving it: when its head or its
  // body is received in several reads, or while its async handler runs. Reset as a whole once it ends (see
  // endHttp1Request()), whatever answered it: the next request starts from it.
  struct PendingHttp1Request {
    bool operator==(const PendingHttp1Request&) const noexcept = default;

    // Length of its trailer headers, at the end of bodyAndTrailersBuffer (0 if none).
    uint32_t trailerLen{0};
    HeadParseState headParseState{HeadParseState::None};
    // True once its expectations (Expect header) were answered: interim responses are sent once.
    bool expectationAnswered{false};
    // True when its request middleware ran before 100 Continue was sent for its body: it does not run again once its
    // body is received (see internal::Http1Pipeline::answerBeforeHandler()).
    bool requestMiddlewareRan{false};
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    // True while its client may wait for 100 Continue, not sent yet: its async handler sends it once it waits for the
    // body, so that a handler answering from the head alone does not make the client send it (RFC 9110 §10.1.1).
    bool continueExpected{false};
#endif
    ChunkedBodyProgress chunkedBody;
  };

  // Tells whether the decoding of the chunked body of the current request started: the chunks decoded so far are kept
  // until it ends.
  [[nodiscard]] bool isDecodingChunkedBody() const noexcept { return pendingRequest.chunkedBody.pos != 0; }

  // Ends the HTTP/1 request at the head of inBuffer, answered with 'status': ends its span, then resets its pending
  // state.
  void endHttp1Request(http::StatusCode status) noexcept {
    if (pRequest != nullptr) {
      pRequest->view.end(status);
    }
    pendingRequest = {};
  }

  // Tells whether the input processing must stop, once the output was flushed: close requested, or output waiting for
  // the socket. In the latter case, records whether it leaves input behind (see inputBlockedByOutput).
  [[nodiscard]] bool stopReadingIfOutputBlocked();

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // The async handler state of the connection, nullptr until allocated (see ensureAsyncState()).
  [[nodiscard]] AsyncHandlerState* pAsyncHandlerState() const noexcept { return asyncState.get(); }

  // The async handler state of the connection, already allocated.
  [[nodiscard]] AsyncHandlerState& asyncHandlerState() const noexcept {
    AsyncHandlerState* pAsyncHandlerState = asyncState.get();
    assert(pAsyncHandlerState != nullptr);
    return *pAsyncHandlerState;
  }

  // Tells whether the async handler of the HTTP/1 request runs, or was abandoned while its deferred work still does:
  // they use the request, and the buffers holding it.
  [[nodiscard]] bool isRequestUsedByAsyncHandler() const noexcept {
    return asyncState && (asyncState->active || asyncState->task.coroutine.valid());
  }

  // Tells whether deferred work (deferWork()) is still running for a coroutine of this connection: its frame and its
  // request must then be kept until the work completes, even if the connection is closed.
  [[nodiscard]] bool hasAsyncWorkInFlight() const noexcept {
    return (asyncState && asyncState->task.isAwaitingCallback()) ||
           (protocolHandler != nullptr && protocolHandler->hasAsyncWorkInFlight());
  }

  /// Allocate async state on first use from the bound pool and return it.
  AsyncHandlerState& ensureAsyncState(AsyncHandlerStatePool& asyncStatePool);
#endif

  /// Capacity above which a buffer whose content is not needed anymore is halved instead of kept as is for the next
  /// requests: a large upload does not leave all its memory with an idle connection (see
  /// internal::ConnectionIo::releaseServedInBuffer()), or with the cached state of a closed one (see reset()).
  static constexpr std::size_t kMaxIdleBufferCapacity = 64UL * 1024UL;

  /// Sentinel value for bodyLastActivityMs / requestDeadlineMs indicating no active timestamp.
  static constexpr uint32_t kInactiveRelativeMs = static_cast<uint32_t>(-1);
  static constexpr uint32_t kNoKeepAliveDeadlineIndex = static_cast<uint32_t>(-1);

  /// Sentinel value for zerocopyStallCheckAckedBytes when no stall check was made.
  static constexpr uint32_t kNoZerocopyStallCheck = static_cast<uint32_t>(-1);

  // Connection close lifecycle: a drain close may linger before the close (see isLingering()).
  enum class CloseMode : uint8_t { None, DrainThenClose, Linger };

  // Small lifecycle / protocol state, packed in bit-fields. Declared first: with the TLS handshake observer, they fill
  // the tail padding of ConnectionInfo (4 + 1 bytes after its client address).
  CloseMode closeMode : 2 {CloseMode::None};
  ProtocolType protocol : 2 {ProtocolType::Http11};  // Current protocol type.
  bool waitingWritable : 1 {false};                  // EPOLLOUT registered
  bool tlsEstablished : 1 {false};                   // true once the TLS handshake completed and was finalized
  bool waitingForBody : 1 {false};  // true when awaiting missing body bytes (bodyReadTimeout enforcement)
  bool parsingHeaders : 1 {false};  // true while request headers are being received (headerStartTp to head-parsed)
  // Tunnel state: true when peerFd != -1. Use accessor isTunneling() to query.
  // True when a non-blocking connect() was issued and completion is pending (EPOLLOUT will signal).
  bool connectPending : 1 {false};
  // True while the tunnel of the HTTP/1.1 CONNECT request in inBuffer is not established yet: its target host name is
  // resolved in the background, or the connection to its target is in progress. The connection reads nothing until
  // the tunnel is established (or refused).
  bool tunnelPending : 1 {false};
  bool shutdownWritePending : 1 {false};  // true when we should shutdown(SHUT_WR) after tunnelOrFileBuffer is drained
  bool eofReceived : 1 {false};           // true when transportRead returned 0 (EOF), or failed (HTTP/1)
  bool corkable : 1 {false};              // true when TCP_NODELAY is active; enables TCP_CORK coalescing
  bool fileSendActive : 1 {false};        // true while a file payload is attached and in progress

#ifdef AERONET_LINUX
  // Whether the large writes of the responses use MSG_ZEROCOPY (plain sockets only, Linux).
  // Decided at accept time from the server configuration and the peer address.
  bool zerocopyEnabled : 1 {false};
  // Whether zerocopyEnabled is cleared once the kernel reports that it copied the data of a zerocopy send anyway
  // (local peer, device without scatter-gather): ZerocopyMode::Opportunistic.
  bool zerocopyStopOnCopy : 1 {false};
#elifdef AERONET_WINDOWS
  // See isInputUnwatched().
  bool inputUnwatched : 1 {false};
#endif

  // Whether some bytes of the first entry of outQueue were written with MSG_ZEROCOPY by sends not completed yet: it
  // must then neither be modified nor freed (see clearBuffers()).
  bool outQueueFrontZerocopySent : 1 {false};

  // True when socket bytes may have been left unread while an HTTP/1 async handler was running (see
  // SingleHttpServer::handleReadableClient()): they must be read once it completes, no new event reporting them.
  bool readPaused : 1 {false};

  // True while the connection waits for its input to be resumed (see internal::ConnectionIo::deferInput()).
  bool inputDeferred : 1 {false};

  // True while the connection waits for its output to be resumed (see internal::ConnectionIo::deferOutput()).
  bool outputDeferred : 1 {false};

  // True when the input processing stopped on output backpressure, leaving input in inBuffer, in the transport or in
  // the socket: no read event reports it, so it is resumed once the output drained, whatever drained it (see
  // internal::ConnectionIo::flushOutbound()).
  bool inputBlockedByOutput : 1 {false};

  // Tunnel backpressure: true when a relay toward this connection stopped reading its source because of the bytes this
  // connection has not written yet (its tunnel buffer, or its HTTP/2 output): it is resumed once they are written (see
  // internal::TunnelManager::resumeRelaysTowards()).
  bool relayPausedByBacklog : 1 {false};

#ifdef AERONET_ENABLE_HTTP2
  // True once the input of the connection is known not to start with the HTTP/2 connection preface of a client with
  // prior knowledge, or once h2c cannot apply (TLS, disabled): the connection serves HTTP/1.1 (see
  // internal::ProtocolDispatch::processConnectionInput()).
  bool h2cRuledOut : 1 {false};

  // True once the connection of the upstream of an HTTP/2 tunnel failed after the end of its input, while its stream
  // still waits for the last bytes of the target: nothing more is written to it, and it closes once they are relayed
  // (see internal::TunnelManager::handleFailure()).
  bool failedAfterEnd : 1 {false};
#endif

  static constexpr uint8_t kReadSizeShiftNbBits = 5;

  // Number of times the read size of the connection was doubled from HttpServerConfig::minReadChunkBytes (see
  // HttpServerConfig::adaptReadSizeShift()).
  uint8_t readSizeShift : kReadSizeShiftNbBits{0};

#ifdef AERONET_ENABLE_OPENSSL
  // Ensures the TLS handshake event callback is emitted at most once per connection.
  bool tlsHandshakeEventEmitted : 1 {false};

  // True while the TLS handshake for this connection is in-flight and counted against
  // concurrency limits.
  bool tlsHandshakeInFlight : 1 {false};

  // True once the TLS buffers of the idle connection were released, until its next event (see
  // TLSConfig::idleBufferReleaseDelay and internal::ConnectionMaintenance::refreshKeepAliveDeadline()).
  bool tlsBuffersReleased : 1 {false};

  // Observability / attribution for handshake failures.
  // Populated by OpenSSL callbacks via SSL ex_data (see tls-handshake-observer).
  TlsHandshakeObserver tlsHandshakeObserver;
#endif

  // The fields that each request reads or writes follow: at thousands of connections, each cache line is a miss. The
  // ones of the other uses of a connection come last.

  // decoded body + optional trailer headers (RFC 7230 §4.1.2)
  RawChars bodyAndTrailersBuffer;
  // accumulated input raw data
  RawChars inBuffer;
  // Lent by the event loop while the connection has HTTP/1 input to serve, nullptr otherwise (see
  // internal::ConnectionIo::lendRequest()).
  std::unique_ptr<Http1Request> pRequest;
  // Protocol handler for upgraded connections (WebSocket, HTTP/2).
  // nullptr when using default HTTP/1.1 processing (most connections).
  // When set, the server routes data through this handler instead of HTTP parsing.
  std::unique_ptr<IProtocolHandler> protocolHandler;
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Async handler state is pooled by ConnectionStorage to avoid per-connection inline bloat. Declared after the
  // request, that its coroutine frame may use until destroyed.
  PoolPtr<AsyncHandlerState> asyncState;
#endif
  Transport transport;  // set after accept (plain or TLS)
  // HTTP/1 output not written yet, sent after the file being sent (if any). The next member fills its tail padding.
  [[no_unique_address]] OutputQueue outQueue;
  // Intrusive index in the server keep-alive deadline heap. kNoKeepAliveDeadlineIndex means unscheduled.
  uint32_t keepAliveDeadlineIndex{kNoKeepAliveDeadlineIndex};
  // Time of the last event of the connection (of the end of its handlers if they blocked), or of the last write of its
  // output (the client reading it), WebSocket frames excluded.
  std::chrono::steady_clock::time_point lastActivity;
  // Start of the header read timer of the current HTTP/1.1 request: the accept of the connection for its first request,
  // the first bytes of the next ones, or the answer of the previous one for a request pipelined behind it (see
  // internal::ConnectionMaintenance::startHeaderReadTimer()).
  // Kept alive for the full request lifecycle as the reference point for bodyLastActivityMs / requestDeadlineMs.
  // Epoch means inactive (no request in progress).
  std::chrono::steady_clock::time_point headerStartTp;
  // Tunnel support: when a connection is acting as a tunnel endpoint, peerFd holds the
  // file descriptor of the other side (upstream or client).
  NativeHandle peerFd{kInvalidHandle};
  // Milliseconds since headerStartTp of per-route handler deadline. kInactiveRelativeMs means inactive.
  uint32_t requestDeadlineMs{kInactiveRelativeMs};
  PendingHttp1Request pendingRequest;

  // Milliseconds since headerStartTp of last body read progress. kInactiveRelativeMs means inactive.
  uint32_t bodyLastActivityMs{kInactiveRelativeMs};
  // Bytes acknowledged by the client (modulo 2^31) at the previous check that the zerocopy sends in flight progress
  // (see internal::ConnectionMaintenance::watchZerocopySends()). kNoZerocopyStallCheck if none.
  uint32_t zerocopyStallCheckAckedBytes{kNoZerocopyStallCheck};
#ifdef AERONET_ENABLE_HTTP2
  // HTTP/2 CONNECT tunnel: when non-zero, this upstream connection is paired with a specific
  // HTTP/2 stream on the peer (HTTP/2 client) connection. Zero for HTTP/1.1 tunnels.
  uint32_t peerStreamId{0};
#endif
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  uint32_t generation{0};
#endif
#ifdef AERONET_LINUX
  // Written buffers still read by the kernel for zerocopy sends in flight.
  ZerocopyBuffers zerocopyBuffers;
#endif
  // Buffer used for tunneling raw bytes when peer is not writable, or for send file buffer (they are both mutually
  // exclusive).
  RawChars tunnelOrFileBuffer;

#ifdef AERONET_ENABLE_OPENSSL
  // Keep the TLS context alive for as long as this connection's SSL/handshake may reference callback user pointers
  // (ALPN/SNI). This is required for safe hot-reload of TLS contexts.
  std::shared_ptr<const TlsContext> tlsContextKeepAlive;
#endif

  struct FileSendState {
    FilePayload filePayload;
    internal::FileLoadProgress loadProgress;
  };

  FileSendState fileSend;
};

}  // namespace aeronet
