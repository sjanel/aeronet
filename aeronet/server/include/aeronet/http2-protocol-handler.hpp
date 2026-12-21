#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <variant>

#include "aeronet/amc-type-traits.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-event-sink.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/object-pool.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/tunnel-bridge.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <coroutine>

#include "aeronet/async-handler-state.hpp"
#endif

namespace aeronet {

struct ConnectionState;

namespace internal {
struct ServerContext;
}  // namespace internal

namespace http2 {

/// HTTP/2 protocol handler implementing IProtocolHandler.
///
/// This handler bridges the HTTP/2 protocol implementation to the aeronet server
/// infrastructure. It manages:
/// - HTTP/2 connection state machine
/// - Incoming request aggregation per stream
/// - Response encoding and sending
/// - Flow control integration
///
/// Usage:
/// The handler is installed after ALPN negotiates "h2", or when a cleartext client sends the HTTP/2 connection
/// preface directly (h2c prior knowledge).
/// The server then routes all I/O through this handler instead of HTTP/1.1 parsing.
///
/// Thread safety: NOT thread-safe. Executes on the single-threaded event loop.
class Http2ProtocolHandler final : public IProtocolHandler, private EventSink {
 public:
  /// Create an HTTP/2 protocol handler.
  /// @param ctx The server context: configuration, request pipeline shared with HTTP/1.1 (through which the requests
  ///        are routed and answered), states shared by the connections, statistics and metrics. It must outlive the
  ///        handler.
  /// @param connectionState The connection owning the handler, to which its requests belong (client address, TLS
  ///        information). It must outlive the handler.
  /// @param fd The socket of the connection, which identifies it to the server (CONNECT tunnels, async handlers).
  /// @param tunnelBridge Bridge to the server for the CONNECT tunnels of the streams, owned by the handler. Without
  ///        one, the first CONNECT request creates the one forwarding to the tunnels of the server context.
  Http2ProtocolHandler(::aeronet::internal::ServerContext& ctx, ::aeronet::ConnectionState& connectionState,
                       NativeHandle fd, std::unique_ptr<ITunnelBridge> tunnelBridge = {});

  Http2ProtocolHandler(const Http2ProtocolHandler&) = delete;
  Http2ProtocolHandler& operator=(const Http2ProtocolHandler&) = delete;

  Http2ProtocolHandler(Http2ProtocolHandler&&) noexcept;
  Http2ProtocolHandler& operator=(Http2ProtocolHandler&&) noexcept;

  ~Http2ProtocolHandler() override;

  // ============================
  // IProtocolHandler interface
  // ============================

  [[nodiscard]] ProtocolType type() const noexcept override { return ProtocolType::Http2; }

  [[nodiscard]] ProtocolProcessResult processInput(std::span<const std::byte> data) override;

  [[nodiscard]] std::span<const std::byte> getPendingOutput() const noexcept override {
    return _connection.getPendingOutput();
  }

  void getPendingOutputFragments(StringViewBuffer& fragments) const override {
    _connection.getPendingOutputFragments(fragments);
  }

  [[nodiscard]] std::size_t pendingOutputSize() const noexcept override { return _connection.pendingOutputSize(); }

  /// The input is read while the output waits for the socket, up to the high-water mark where the frame processing
  /// stops (maxOutboundBufferBytes): the client keeps sending frames while it receives (the acknowledgement of the
  /// SETTINGS, WINDOW_UPDATE, the bodies of its uploads), and the output of a download may never be written entirely
  /// before its end, the pending sends refilling it each time it is.
  [[nodiscard]] bool outputBlocksInput() const noexcept override;

  /// Records the write as progress of the client: of the connection for its PING keepalive and, if the output holds
  /// DATA, of the responses waiting for the output or for their turn with the credit of the connection (see onSweep()).
  /// Resumes the pending sends once the output is written, except while a streaming handler runs: it writes the output
  /// of its response itself (see Http2WriterTransport), and they resume after it.
  void onOutputWritten(std::size_t bytesWritten) override;

  void discardPendingOutput() noexcept override { _connection.discardPendingOutput(); }

  /// Ends every stream without another frame, as the connection fails: its transport closes, or its GOAWAY for a
  /// connection error is its last frame (RFC 9113 §5.4.1). The tunnels fail (RFC 9113 §8.5), the targets still being
  /// resolved or connected are abandoned, the rest of the responses is dropped, and the deferred work of the streams
  /// is released once it completes, without answer.
  void onTransportClosing() override;

  /// Sends the GOAWAY of a drain first (see initiateGoAway()), then answers 408 + RST_STREAM to the streams whose
  /// per-route request deadline expired, resets the streams that waited for their client longer than
  /// Http2Config::streamIdleTimeout, then runs the timers of the connection (SETTINGS acknowledgement, PING keepalive
  /// and unfinished field block, see Http2Connection::checkTimeouts(), the writes of the output counting as activity).
  /// @return false when a timer of the connection expired: it should be closed.
  [[nodiscard]] bool onSweep(std::chrono::steady_clock::time_point now, bool draining) override;

  /// An open stream, or the upstream of a tunnel writing the last bytes of its client after its stream closed. None
  /// once the connection failed (see onTransportClosing()): its output, waiting for its client, is bounded by
  /// keepAliveTimeout.
  [[nodiscard]] bool hasRequestsInProgress() const noexcept override {
    return (_connection.activeStreamCount() != 0 && _connection.state() != ConnectionState::Closed) ||
           !_tunnelUpstreams.empty();
  }

  /// Sends a graceful GOAWAY (NO_ERROR) naming the last stream processed: the client knows that the requests it sent
  /// meanwhile were not, and may send them again on another connection, whatever their method (RFC 9113 §8.7).
  void onKeepAliveTimeout() override { initiateGoAway(ErrorMsg::IdleTimeout); }

  // ============================
  // HTTP/2 specific
  // ============================

  /// Get the underlying HTTP/2 connection for advanced usage.
  [[nodiscard]] Http2Connection& connection() noexcept { return _connection; }

  /// Inject data received from an upstream tunnel fd into the corresponding HTTP/2 stream.
  /// Called by the server when an upstream fd becomes readable.
  /// @return ErrorCode::NoError on success, or an error if the stream is gone.
  [[nodiscard]] ErrorCode injectTunnelData(uint32_t streamId, std::span<const std::byte> data) {
    return _connection.sendData(streamId, data, /*endStream=*/false);
  }

  /// The upstream of a tunnel ended its side (TCP FIN), its bytes all relayed: ends its stream with an empty DATA frame
  /// with END_STREAM (RFC 9113 §8.5). The client may still send, until it ends its side too.
  /// @return Whether the tunnel ended on both sides (the client ended its side before): its stream is then closed, and
  ///         finalized once its upstream closes (see closeTunnelByUpstreamFd())
  [[nodiscard]] bool endTunnelStream(uint32_t streamId);

  /// Notify the handler that a tunnel upstream fd closes. Its stream, if not closed by the end of both sides of its
  /// tunnel, fails with RST_STREAM CONNECT_ERROR (RFC 9113 §8.5: a reset, a failed read or write of the upstream).
  void closeTunnelByUpstreamFd(NativeHandle upstreamFd);

  /// Tell whether the CONNECT request of the stream waits for the resolution of its target host name, or for the
  /// connection to it (see ITunnelBridge::TunnelSetup::Status::Pending).
  [[nodiscard]] bool isTunnelPending(uint32_t streamId) const noexcept;

  /// Complete the CONNECT request of a stream for which isTunnelPending() is true, now that its target host name was
  /// resolved and connected: answers 200 and starts tunneling with upstreamFd, or answers 502 when it is
  /// kInvalidHandle.
  void onTunnelResolved(uint32_t streamId, NativeHandle upstreamFd);

  /// Answer the CONNECT request of a stream for which isTunnelPending() is true with an error (its target could not be
  /// reached, or was not resolved in time).
  void failPendingTunnel(uint32_t streamId, http::StatusCode statusCode, std::string_view reason);

  /// The upstream of a tunnel wrote all the bytes buffered for it, after ITunnelBridge::writeTunnel() returned false:
  /// the client stream gets flow-control credit again.
  void onTunnelUpstreamDrained(NativeHandle upstreamFd);

  /// Check if a given stream is a CONNECT tunnel.
  [[nodiscard]] bool isTunnelStream(uint32_t streamId) const noexcept;

  using TunnelUpstreamsMap = FlatHashMap<NativeHandle, uint32_t>;

  /// The upstream fds of the tunnels of this connection, with their stream.
  [[nodiscard]] const TunnelUpstreamsMap& tunnelUpstreams() const noexcept { return _tunnelUpstreams; }

  /// Drain all tunnel upstream fds and clear internal tunnel maps.
  /// Returns the list of upstream fds that must be closed by the caller.
  /// Used during connection teardown to avoid recursive closeConnection calls.
  [[nodiscard]] TunnelUpstreamsMap drainTunnelUpstreamFds();

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  /// Resume a pending async task identified by its coroutine handle.
  /// Called by the server when an async callback fires for this connection.
  /// The coroutine of a task whose stream was closed meanwhile is destroyed instead (it was kept for its work).
  /// @return true if a matching task was found and resumed, false otherwise.
  bool resumeAsyncTaskByHandle(std::coroutine_handle<> handle);

  /// Destroy the async task identified by its coroutine handle without resuming it: its connection was closed while its
  /// deferred work was running.
  void dropAsyncTask(std::coroutine_handle<> handle) noexcept override;

  /// Tells whether deferred work started by a coroutine of this connection is still running.
  [[nodiscard]] bool hasAsyncWorkInFlight() const noexcept override;
#endif

 private:
  /// Per-stream request state during aggregation.
  /// Allocated on the heap, so that it never moves while handled (the body bridge of the request points to
  /// bodyContext), and recycled for the next streams (see acquireRequest()), which reuse the capacity of its maps and
  /// buffers.
  struct StreamRequest {
    /// declaredBodyLength of a request without content-length.
    static constexpr std::size_t kUnknownBodyLength = std::numeric_limits<std::size_t>::max();

    StreamRequest() noexcept = default;

    StreamRequest(const StreamRequest&) = delete;
    StreamRequest(StreamRequest&&) noexcept = delete;
    StreamRequest& operator=(const StreamRequest&) = delete;
    StreamRequest& operator=(StreamRequest&&) noexcept = delete;

    ~StreamRequest();

    /// Make it a new request for the next stream, keeping the memory of its maps and buffers unless it grew large.
    void clear() noexcept;

    HttpRequestView request;
    RawChars bodyBuffer;
    // The content-length of the request, which its DATA frames must match (RFC 9113 §8.1.1).
    std::size_t declaredBodyLength{kUnknownBodyLength};
    // The decoded bytes of the headers and of the trailers of the request, taken over from the HPACK decoder.
    DecodedHeaders::Storage storage{DecodedHeaders::kStorageInitialCapacity};
    // Read position of the body for readBody() / hasMoreBody().
    HttpRequestView::AggregatedBodyContext bodyContext;
    // Whether its request middleware ran before 100 Continue was sent for its body: it does not run again with it.
    bool requestMiddlewareRan{false};
  };

  using StreamRequestPtr = std::unique_ptr<StreamRequest>;

  // Moved by memcpy in _recycledRequests (see amc-type-traits.hpp).
  static_assert(amc::is_trivially_relocatable_v<StreamRequestPtr>);

  struct PendingFileSend {
    FilePayload filePayload;
  };

  /// In-memory body data (and trailers) waiting for flow-control credit.
  struct PendingStreamingSend {
    // Owns the memory of body: the storage of a response (possibly with its captured body), or a streaming buffer.
    HttpMessageData storage;
    std::string_view body;  // Body bytes not sent yet, in storage
    RawChars trailersData;  // Trailer lines (may be empty)
  };

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  /// Per-stream async handler state for coroutines that suspend (e.g., co_await deferWork).
  struct PendingAsyncTask {
    // Path parameter names of the request, owned by the router until copied here (see startAsyncHandler()).
    RawChars pathParamKeys;
    // The request, owned by the task while the coroutine runs: an orphaned task keeps it for its deferred work.
    StreamRequestPtr streamRequest;
    // Declared last, destroyed first: the coroutine may use the request.
    AsyncHandlerTask task;
  };

  using PendingWork = std::variant<PendingFileSend, PendingStreamingSend, PendingAsyncTask>;
#else
  using PendingWork = std::variant<PendingFileSend, PendingStreamingSend>;
#endif

  /// Consolidated per-stream state.
  /// All per-stream state lives in a single struct stored in one map.
  /// Cold pending work uses a single heap-allocated variant to keep inline size small.
  struct StreamState {
    /// Whether there is an active request being aggregated (headers received).
    [[nodiscard]] bool hasRequest() const noexcept { return request != nullptr; }

    [[nodiscard]] PendingFileSend* fileSend() const noexcept {
      return pending ? std::get_if<PendingFileSend>(pending.get()) : nullptr;
    }

    [[nodiscard]] PendingStreamingSend* streamingSend() const noexcept {
      return pending ? std::get_if<PendingStreamingSend>(pending.get()) : nullptr;
    }

    /// Whether the response body waits for flow-control credit (a PendingFileSend or a PendingStreamingSend).
    [[nodiscard]] bool hasPendingSend() const noexcept { return fileSend() != nullptr || streamingSend() != nullptr; }

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    [[nodiscard]] PendingAsyncTask* asyncTask() const noexcept {
      return pending ? std::get_if<PendingAsyncTask>(pending.get()) : nullptr;
    }
#endif

    using trivially_relocatable = std::bool_constant<amc::is_trivially_relocatable_v<StreamRequestPtr> &&
                                                     amc::is_trivially_relocatable_v<PoolPtr<PendingWork>>>;

    StreamRequestPtr request;
    PoolPtr<PendingWork> pending;
    NativeHandle tunnelUpstreamFd{kInvalidHandle};  ///< Valid if this is a CONNECT tunnel stream
    /// True while the target host name of the CONNECT request is resolved, or the connection to the target in progress.
    /// The DATA received meanwhile is kept in request.bodyBuffer.
    bool tunnelPending{false};
    /// True while the pending send of the stream waits for the output of the connection to be written: the last flush
    /// of the pending sends (or the response) queued frames of the stream, and the next one only runs once the whole
    /// output is written (see flushPendingSends()). The writes of the output are then the progress of the stream (see
    /// onSweep()).
    bool waitsForOutput{false};
    /// The deadline of the stream, the epoch when none (swept by onSweep()): while its request body is received, or
    /// while the rest of its response waits for the client, the end of its idle time (Http2Config::streamIdleTimeout,
    /// see streamIdleDeadline()); while its handler runs, its per-route request deadline.
    std::chrono::steady_clock::time_point deadline;
  };

  using StreamsMap = FlatHashMap<uint32_t, StreamState>;

  void setupCallbacks() { _connection.setEventSink(this); }

  void onHeadersDecoded(uint32_t streamId, DecodedHeaders& decodedHeaders, bool endStream) override;

  void onData(uint32_t streamId, std::span<const std::byte> data, bool endStream) override;

  void onStreamReset([[maybe_unused]] uint32_t streamId, [[maybe_unused]] ErrorCode errorCode,
                     [[maybe_unused]] bool byPeer) override {}

  void onStreamClosed(uint32_t streamId) override;

  void onGoAway([[maybe_unused]] uint32_t lastStreamId, [[maybe_unused]] ErrorCode errorCode,
                [[maybe_unused]] std::string_view debugData) override {}

  void onWindowUpdate(uint32_t streamId, [[maybe_unused]] uint32_t increment) override;

  /// Send a graceful GOAWAY (NO_ERROR) with 'msg' as debug data, for a drain of the server or the keep-alive timeout:
  /// the client opens its next streams on another connection, while this one serves its open streams, then closes.
  /// No-op once a GOAWAY was sent. A connection whose client preface was not received yet, without streams, is closed
  /// without GOAWAY.
  void initiateGoAway(ErrorMsg msg);

  /// Whether a GOAWAY was sent or received, and the connection has no stream open, nor tunnel upstream: the upstream of
  /// a tunnel ended on both sides may still write the last bytes of its client (see ITunnelBridge::closeTunnel()).
  [[nodiscard]] bool goAwayCompleted() const noexcept {
    return _connection.goAwayCompleted() && _tunnelUpstreams.empty();
  }

  /// Once the streams served after a GOAWAY of the connection are closed, the connection closes when its output is
  /// written.
  void requestCloseIfGoAwayCompleted();

  /// The end of the idle time of a stream waiting for the client from now (see Http2Config::streamIdleTimeout),
  /// time_point::max() without timeout.
  [[nodiscard]] std::chrono::steady_clock::time_point streamIdleDeadline() const noexcept;

  [[nodiscard]] std::size_t retainedOutboundBytes() const noexcept {
    return _connection.pendingOutputSize() + _deferredOutputBytes;
  }

  /// Keeps the rest of the response body of a stream, sent as flow-control credit is granted (see flushPendingSends()).
  template <class PendingSend>
  void deferSend(uint32_t streamId, PendingSend&& pendingSend);

  /// Forgets the pending send of a stream about to be erased, if any.
  void releasePendingSend(uint32_t streamId, const StreamState& state) noexcept;

  /// Whether a response is refused (see sendResponse()) for the memory that the connection would retain: it exceeds the
  /// limit of its stream or of the connection on its own, the output already reached the latter, or bytes waiting for
  /// the credit of the client leave too little room. Otherwise, it may take the output over the limit of the connection
  /// once, the input waiting meanwhile (see outputBlocksInput()).
  [[nodiscard]] bool responseExceedsPendingLimits(uint32_t streamId, const HttpResponse& response, bool isHeadMethod);

  /// Result of validating a request's Content-Length header.
  struct DeclaredBody {
    std::size_t length{StreamRequest::kUnknownBodyLength};
    bool tooLarge{false};
  };

  /// Handle a trailing HEADERS block on an already-open request stream: request trailers (RFC 9113 §8.1).
  AERONET_NOINLINE void onTrailersReceived(StreamsMap::iterator it, DecodedHeaders& trailers, bool endStream);

  /// Refuse a newly-opened stream with REFUSED_STREAM when the connection is at its outbound or orphaned-async limit.
  AERONET_NOINLINE void refuseOverloadedStream(StreamsMap::iterator it);

  /// Reject a request whose pseudo-headers failed RFC 9113 §8.3 validation (PROTOCOL_ERROR) or carried an unsupported
  /// extension method (501).
  AERONET_NOINLINE void rejectInvalidPseudoHeaders(StreamsMap::iterator it, const DecodedHeaders& decodedHeaders,
                                                   http::Method parsedMethod);

  /// Answer a request refused before its head is valid (400 or 501, not recorded in request metrics) and release its
  /// stream.
  AERONET_NOINLINE void rejectInvalidHead(StreamsMap::iterator it, http::StatusCode status, std::string_view reason);

  /// Answer 406 Not Acceptable when Accept-Encoding forbids identity and no other encoding is available, then release
  /// the stream.
  AERONET_NOINLINE void rejectNotAcceptable(StreamsMap::iterator it);

  /// Validate and decode the request target (:path, or :authority for CONNECT) and verify :authority / Host consistency
  /// (RFC 9113 §8.3.1, RFC 9110 §7.2). Answers 400 and releases the stream on failure.
  [[nodiscard]] bool validateRequestTargetAndHost(StreamsMap::iterator it, std::string_view pathValue);

  /// Parse and validate a request's Content-Length header (RFC 9113 §8.1.1). Resets the stream with PROTOCOL_ERROR and
  /// returns false if malformed.
  [[nodiscard]] AERONET_NOINLINE bool parseDeclaredContentLength(uint32_t streamId, const HttpRequestView& req,
                                                                 std::string_view contentLengthValue, bool endStream,
                                                                 DeclaredBody& declaredBody);

  /// Prepare a non-END_STREAM non-CONNECT stream to receive its request body: refuse a declared body exceeding the
  /// server limit (413), handle Expect: 100-continue, reserve body storage, and arm the stream idle deadline.
  AERONET_NOINLINE void prepareForRequestBody(StreamsMap::iterator it, DeclaredBody declaredBody);

  /// A request for a new stream: a recycled one if any.
  [[nodiscard]] StreamRequestPtr acquireRequest();

  /// Release the request of a stream (if any), kept for the next streams up to Http2Config::maxRecycledRequests.
  void recycleRequest(StreamRequestPtr& pRequest);

  /// Tells whether a body of 'bodySize' bytes of 'request' exceeds the server limit, or the limit of the compressed
  /// size of a body to decompress.
  [[nodiscard]] bool exceedsBodyLimits(const HttpRequestView& request, std::size_t bodySize) const;

  /// Answer 413 to a request whose body exceeds the server limit, while the client is still sending it, then reset the
  /// stream (NO_ERROR) so that the client stops sending it.
  void rejectTooLargeBody(StreamsMap::iterator it);

  /// Reset the stream of a malformed request with PROTOCOL_ERROR (RFC 9113 §8.1.1), which releases its state.
  AERONET_NOINLINE void rejectMalformedRequest(uint32_t streamId, std::string_view reason);

  /// Install the aggregated request body (applying request-body decompression) and dispatch the request.
  /// Shared by the DATA-END_STREAM path and the trailing-HEADERS (trailers) path.
  void finalizeRequestBodyAndDispatch(StreamsMap::iterator it);

  /// Continue the pending sends of the streams, as far as the flow-control windows allow. They take turns with the
  /// credit of the connection when it does not suffice for all of them.
  void flushPendingSends();

  /// The most bytes of their file that each of 'nbFileSends' file sends may read now (see the definition).
  [[nodiscard]] std::size_t fileReadBudget(std::size_t nbFileSends) const noexcept;

  /// Send the file body of a response whose HEADERS were just sent on 'streamId', as far as the flow-control windows
  /// and the read-ahead budget allow: its first DATA frames are written with the HEADERS. The rest is deferred.
  [[nodiscard]] ErrorCode sendFileBody(uint32_t streamId, FilePayload filePayload);

  /// Read and send up to 'maxBytes' of the file of a response, as far as the flow-control windows allow.
  [[nodiscard]] ErrorCode sendPendingFileBody(uint32_t streamId, FilePayload& pending, bool endStreamAfterBody,
                                              std::size_t maxBytes);

  /// Send the buffered body (then the trailers) of a pending streaming send as far as the flow-control windows allow.
  /// Returns true once all of it is sent.
  bool sendPendingStreamingBody(uint32_t streamId, PendingStreamingSend& pending);

  /// Release request state after a response, retaining it only while deferred output remains.
  void releaseStreamAfterResponse(StreamsMap::iterator it);

  /// Erase the state of a stream whose response is sent whole, and close the stream: a client still sending its request
  /// is asked to stop with RST_STREAM(NO_ERROR) (RFC 9113 §8.1).
  /// @return The iterator following the erased entry
  StreamsMap::iterator closeAnsweredStream(StreamsMap::iterator it);

  /// Call the streaming handler of the route of the request of a stream.
  void handleStreamingRequest(StreamsMap::iterator it, const Router::RoutingResult& routingResult);

  /// Complete the request of a streaming response that cannot be sent whole as a 500, erase the state of its stream and
  /// reset it, so that the client knows that the response is incomplete.
  void resetIncompleteStreamingResponse(StreamsMap::iterator it, ErrorCode errorCode);

  /// Route a completed request and answer it through the request pipeline (see RequestPipeline).
  void dispatchRequest(StreamsMap::iterator it);

  /// Answer a routed request, with a body of 'bodySize' bytes (0 if not known yet), unless its handler has to: limits
  /// of its route, OPTIONS and TRACE, request middleware (run once per request, see
  /// StreamRequest::requestMiddlewareRan) and requests without handler. None of them reads its body: it may not be
  /// received yet.
  /// @return Whether the request was answered, its stream then being released.
  [[nodiscard]] bool answerBeforeHandler(StreamsMap::iterator it, const Router::RoutingResult& routingResult,
                                         std::size_t bodySize);

  /// Run the response middleware on the response to the routed request of a stream, then finalize and send it (see
  /// finalizeAndSendResponse()).
  void sendPipelineResponse(StreamsMap::iterator it, const Router::RoutingResult& routingResult,
                            HttpResponse&& response);

  /// Answer the request of a stream with its redirect to https (see HttpServerConfig::httpsRedirect), before its body
  /// is received: the stream is then reset (NO_ERROR) if the client did not end it.
  AERONET_NOINLINE void answerHttpsRedirect(StreamsMap::iterator it);

  /// Apply the CORS policy of the route to the response to the request of a stream, finalize and send it, then release
  /// the stream.
  void finalizeAndSendResponse(StreamsMap::iterator it, HttpResponse&& response, const CorsPolicy* pCorsPolicy);

  /// Handle a CONNECT request: validate target, set up tunnel, send 200 response.
  void handleConnectRequest(uint32_t streamId, HttpRequestView& request);

  // Answer 200 to the CONNECT request of the stream, which tunnels with upstreamFd from now on.
  void establishTunnel(uint32_t streamId, NativeHandle upstreamFd);

  // Whether the client of the established tunnel of the stream ended its side (END_STREAM).
  [[nodiscard]] bool tunnelClientEnded(uint32_t streamId);

  /// Emit metrics, account the request in the server statistics and end its trace span. Called once for each request
  /// answered, except the ones refused before their head is valid (501 and 400, not recorded over HTTP/1.1 either).
  void onRequestCompleted(HttpRequestView& request, http::StatusCode status);

  /// What sendResponse() sent.
  struct SendResult {
    ErrorCode err;
    http::StatusCode status;
  };

  /// Send an HTTP response on a stream, or a 503 instead when it exceeds the pending-output limits (see
  /// responseExceedsPendingLimits()), to which the CORS policy of its route applies if not null.
  /// @return The status sent, and the error of a file payload whose first read failed.
  [[nodiscard]] SendResult sendResponse(HttpRequestView& request, HttpResponse&& response,
                                        const CorsPolicy* pCorsPolicy);

  /// Send a response built in memory by the server, which cannot fail (only reading a file payload can).
  /// @return The status sent: the one of the response, or 503 (see sendResponse()).
  http::StatusCode sendInMemoryResponse(HttpRequestView& request, HttpResponse&& response);

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  /// Start an async handler for a stream. Its response is already sent if it completed synchronously, otherwise it will
  /// be sent when resumeAsyncTask() completes it.
  void startAsyncHandler(StreamsMap::iterator it, const Router::RoutingResult& routingResult);

  /// Resume a pending async task's coroutine after suspension.
  void resumeAsyncTask(uint32_t streamId);

  /// Called when an async task completes: finalize and send the response.
  void onAsyncTaskCompleted(uint32_t streamId);

  /// Keeps the async task of a stream about to be erased if its coroutine waits for deferred work (which may use it).
  void orphanAsyncTask(StreamState& state);

  /// Moves the request of the async task of a stream back to the stream, destroys the task and returns the request.
  static HttpRequestView& ReleaseAsyncTask(StreamState& state) noexcept;
#endif

  Http2Connection _connection;

  /// Requests of closed streams, reused by the next ones (see recycleRequest()).
  vector<StreamRequestPtr> _recycledRequests;

  /// Pool for PendingWork allocations (avoids repeated heap alloc/free cycles).
  ObjectPool<PendingWork> _pendingWorkPool;

  /// Unified per-stream state map (replaces _streamRequests, _pendingFileSends,
  /// _pendingStreamingSends, _pendingAsyncTasks, and _tunnelStreams).
  StreamsMap _streams;

  // The streams with a pending send (see StreamState::hasPendingSend()), in the order in which the next flush serves
  // them.
  vector<uint32_t> _pendingSends;

  // Bytes owned by flow-control-deferred in-memory response bodies and trailers across all streams.
  std::size_t _deferredOutputBytes{0};

  // The time of the event loop iteration of the last write of the output, and of the last one of an output holding DATA
  // (see onOutputWritten()).
  std::chrono::steady_clock::time_point _lastOutputWrite;
  std::chrono::steady_clock::time_point _lastDataWrite;

  ::aeronet::internal::ServerContext* _pCtx;
  // Connection owning this handler.
  ::aeronet::ConnectionState* _pConnectionState;

  // Reverse tunnel map: upstream fd → stream ID (needed for closeTunnelByUpstreamFd). An upstream stays until it
  // closes: the one of a tunnel ended on both sides may outlive its stream (see ITunnelBridge::closeTunnel()).
  TunnelUpstreamsMap _tunnelUpstreams;  // upstreamFd → streamId

  // Null until the first CONNECT request (unless given at construction).
  std::unique_ptr<ITunnelBridge> _tunnelBridge;

  NativeHandle _fd;

  // Whether a streaming handler runs (see onOutputWritten()).
  bool _streamingHandlerRuns{false};

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Async tasks of closed streams whose deferred work is still running: destroyed when it completes.
  vector<PoolPtr<PendingWork>> _orphanedAsyncTasks;
#endif
};

/// Factory function for creating HTTP/2 protocol handlers (see Http2ProtocolHandler for the parameters).
/// @param sendServerPrefaceForTls If true, sends SETTINGS immediately (for TLS ALPN "h2").
///        For h2c (cleartext), this should be false as server waits for client preface first.
/// @return Unique pointer to the created handler
std::unique_ptr<IProtocolHandler> CreateHttp2ProtocolHandler(::aeronet::internal::ServerContext& ctx,
                                                             ::aeronet::ConnectionState& connectionState,
                                                             NativeHandle fd, bool sendServerPrefaceForTls);

}  // namespace http2
}  // namespace aeronet
