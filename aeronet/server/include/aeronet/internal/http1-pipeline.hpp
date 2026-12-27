#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "aeronet/compiler-config.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/router.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/async-handler-state.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/path-handlers.hpp"
#endif

namespace aeronet {

class CorsPolicy;

namespace internal {

struct ServerContext;

// The HTTP/1.1 side of a SingleHttpServer: the framing of the requests (head, fixed-length and chunked bodies with
// their trailers, Expect handling, request body decompression), the protocol-specific answers (errors, HTTPS redirect,
// OPTIONS / TRACE / CONNECT, WebSocket upgrade), the call of the handlers through the request pipeline shared with
// HTTP/2 (streaming and async handlers included), and the framing of the responses.
class Http1Pipeline {
 public:
  using ConnectionIt = ConnectionStorage::ConnectionIt;

  // What the request loop does after a step of the handling of a request.
  enum class LoopAction : uint8_t { Nothing, Continue, Break, SwitchProtocol };

  explicit Http1Pipeline(ServerContext& ctx) noexcept : _pCtx(&ctx) {}

  // Points to the context of the server owning this component, after a move of that context.
  void bind(ServerContext& ctx) noexcept { _pCtx = &ctx; }

  // Serves the HTTP/1.1 requests in the input buffer of the connection, then writes their responses not written yet.
  // The responses to the requests followed by others are batched (see ConnectionIo::batchOutputOf()). The bytes
  // following an upgrade request are left in the input buffer, for the new protocol.
  // Returns true if the connection should stop reading (or close), its output waiting for the socket included.
  bool processRequests(ConnectionIt cnxIt);

  // Whether the connection of this HTTP/1.x request stays open after its response: false when the client asked to close
  // it, keep-alive is disabled, the request is the last one allowed on the connection, or the server drains or stops.
  // The response then announces the close (RFC 9112 §9.6).
  [[nodiscard]] bool isKeepAlive(const HttpRequestView& request) const {
    return request._connectionPersists && serverKeepsAlive(request);
  }

  // Sends the response to the current HTTP/1.1 request, applying the CORS policy of its route (if any). With 'close',
  // the connection closes after it, as when the request does not keep it alive.
  void finalizeAndSendResponse(ConnectionIt cnxIt, HttpResponse&& resp, const CorsPolicy* pCorsPolicy,
                               bool close = false);

  // Builds & queues a simple error response, invoking the parser error callback (if any). The response to a HEAD
  // request has the header fields of the GET one, without its body.
  // The connection will be closed after draining buffered writes.
  void emitSimpleError(ConnectionIt cnxIt, http::StatusCode statusCode, std::string_view body = {});

  // End the HTTP/1.1 request of the connection answered with 'status': emit its metrics (if observed), then end it
  // (see ConnectionState::endHttp1Request()).
  void endRequest(ConnectionState& state, http::StatusCode status);

  // Answers the request whose head is still being received after a read when the empty lines preceding it exceed
  // maxHeaderBytes (431: the parsing of a head rejects it itself) or its headerReadTimeout elapsed (408). Returns true
  // if it was answered: the connection then closes.
  bool rejectIncompleteHead(ConnectionIt cnxIt);

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Tells whether the given HTTP/1 connection must stop reading because of its async handler (and records it).
  static bool PauseReadingDuringAsyncHandler(ConnectionState& state) noexcept;

  // Gives up the request of an async handler, its connection closing.
  static void AbandonAsyncHandler(AsyncHandlerState& async) noexcept;

  // Resumes the coroutine of the async handler of the connection, then sends its response if it completed.
  void resumeAsyncHandler(ConnectionIt cnxIt);
#endif

 private:
  using FramingField = HttpRequestView::FramingField;

  enum class BodyDecodeStatus : uint8_t { Ready, NeedMore, Error };

  // The part of isKeepAlive() that does not depend on what the client asked.
  [[nodiscard]] bool serverKeepsAlive(const HttpRequestView& request) const;

  // The loop of processRequests().
  // Returns true if reading should stop (connection closed or paused, output waiting for the socket), false otherwise.
  bool serveRequests(ConnectionIt cnxIt);

  // The steps of serveRequests() on the current request of the connection (state), inlined into it (they run for each
  // request, and are only called there).

  // Parses the head of the current request starting 'input' (or resumes the one received before its body), then runs
  // the checks that do not depend on its route: HTTPS redirect, Transfer-Encoding (sets isChunked), Accept-Encoding.
  // Returns Nothing when the request can be routed, Continue when it was answered from its head (406), its head being
  // left to consume, and Break otherwise.
  AERONET_ALWAYS_INLINE LoopAction readHead(ConnectionIt cnxIt, ConnectionState& state, std::span<char> input,
                                            bool& isChunked);

  // Arms the per-route request deadline of the current request, and checks its head against the per-route head size
  // limit. Returns false if it is answered by an error.
  AERONET_ALWAYS_INLINE bool applyRouteLimits(ConnectionIt cnxIt, ConnectionState& state,
                                              const Router::RoutingResult& routingResult);

  // The steps of callHandlers() before the call of the handler, shared with answerBeforeBody(): runs the request
  // middleware of the current request, routed and with its special methods handled (unless it ran before 100 Continue
  // was sent), then answers it when no handler is to be called: a request middleware answering, a CORS denial, or no
  // handler for its method and path (404, 405, trailing slash redirect). A WebSocket upgrade is left to its endpoint.
  // Without bodyReady, the response closes the connection. Returns true if it was answered.
  AERONET_ALWAYS_INLINE bool answerBeforeHandler(ConnectionIt cnxIt, ConnectionState& state,
                                                 const Router::RoutingResult& routingResult, bool bodyReady);

  // Answers the current request, routed and with its special methods handled: answerBeforeHandler(), then its
  // WebSocket upgrade or its handler. Returns Nothing when its async handler is to be dispatched.
  AERONET_ALWAYS_INLINE LoopAction callHandlers(ConnectionIt cnxIt, ConnectionState& state,
                                                const Router::RoutingResult& routingResult, bool bodyReady);

  // Cold path when fewer than kHttpReqLineMinLen bytes are buffered: rejects input that can no longer start a valid
  // request line (a bare CR or LF) with 400 Bad Request, otherwise waits for more bytes.
  AERONET_NOINLINE void handleShortInput(ConnectionIt cnxIt, ConnectionState& state, std::span<const char> input);

  // Cold path when the body of the routed request has not been fully received yet: returns true to proceed immediately
  // to an async handler, or answers a 100-continue expectation / marks the head as waiting for its body and returns
  // false to stop the request loop.
  [[nodiscard]] AERONET_NOINLINE bool handleIncompleteBody(ConnectionIt cnxIt, ConnectionState& state,
                                                           const Router::RoutingResult& routingResult,
                                                           bool found100Continue);

  // The client of the current request, routed, waits for 100 Continue before sending its body (RFC 9110 §10.1.1), that
  // its handler needs. Answers it right away when its final status is known without its body: a special method, a
  // request middleware answering, a CORS denial, or no handler for its method and path (404, 405, trailing slash
  // redirect). The connection then closes, its body not being read. Otherwise, sends 100 Continue, its request
  // middleware having run: its handler is called once its body is received.
  // Returns true when the request was answered (connection closing), false when 100 Continue was sent.
  [[nodiscard]] bool answerBeforeBody(ConnectionIt cnxIt, ConnectionState& state,
                                      const Router::RoutingResult& routingResult);

  // Queues the interim 100 (Continue) response to the current request, whose client may wait for it before sending its
  // body.
  void queue100Continue(ConnectionIt cnxIt);

  // Validate the Transfer-Encoding of the current request. Returns true for chunked, the only coding supported.
  // Otherwise, queues the error response (the connection then closes) and returns false.
  AERONET_NOINLINE bool acceptChunkedTransferEncoding(ConnectionIt cnxIt, std::string_view transferEncoding);

  // Apply the response middleware of the route, then send the response to the current request. With 'close', the
  // connection closes after it.
  void sendResponse(ConnectionIt cnxIt, HttpResponse&& resp, const Router::RoutingResult& routingResult, bool streaming,
                    bool close = false);

  // Run the streaming handler of the current request. Returns Break when the connection closes afterwards, Continue
  // otherwise.
  AERONET_NOINLINE LoopAction serveStreamingRequest(ConnectionIt cnxIt, const Router::RoutingResult& routingResult);

  // Decodes the body of the current request, whose head starts 'input' (the input buffer from the request on).
  // Sets consumedBytes to the bytes of the request (head, body and trailers) once Ready. With deferBody, the body is
  // only validated, the request staying untouched: finishAsyncBody() sets it later.
  BodyDecodeStatus decodeBodyIfReady(ConnectionIt cnxIt, std::span<char> input, bool isChunked,
                                     std::size_t maxBodyBytes, std::size_t& consumedBytes, bool deferBody = false);
  AERONET_ALWAYS_INLINE BodyDecodeStatus decodeFixedLengthBody(ConnectionIt cnxIt, std::span<const char> input,
                                                               std::size_t maxBodyBytes, std::size_t& consumedBytes,
                                                               bool deferBody);
  // Decodes the chunks of the body of the current request received since its last decoding, up to its end (trailers
  // included). A body received in several reads is decoded once: the progress of its decoding is kept in the
  // connection until the request ends (see ConnectionState::PendingHttp1Request), each read decoding the chunks
  // received since the previous one.
  BodyDecodeStatus decodeChunkedBody(ConnectionIt cnxIt, std::span<char> input, std::size_t maxBodyBytes,
                                     std::size_t& consumedBytes, bool deferBody);

  // Sets the body of a chunked request fully decoded, decompressed from compressedChunks unless empty, then parses its
  // trailers, at their final place.
  BodyDecodeStatus finishChunkedBody(ConnectionIt cnxIt, std::span<const std::string_view> compressedChunks,
                                     std::size_t compressedSize);

  // Decodes the trailers of a chunked body, starting at pos in 'input' (after the last chunk): validates them and
  // copies them to the body and trailers buffer of the connection. Sets pos after the blank line ending them once
  // Ready.
  BodyDecodeStatus decodeTrailers(ConnectionIt cnxIt, std::span<char> input, std::size_t& pos);

  // Decompresses the body of the current request, if compressed. The body and its updated Content-Length are then in
  // the buffer of the connection with usePerConnectionBodyStorage, otherwise in the buffer shared by the connections,
  // overwritten by the next compressed request of any of them: resumeAsyncHandler() makes the connection of a suspended
  // handler take it over.
  bool maybeDecompressRequestBody(ConnectionIt cnxIt, bool usePerConnectionBodyStorage);

  // Handle Expect header tokens other than the built-in 100-continue, whose presence (in an HTTP/1.1 request) sets
  // found100Continue.
  // Returns true if processing should stop for this request (response already queued/sent): only its head is consumed.
  [[nodiscard]] AERONET_NOINLINE bool handleExpectHeader(ConnectionIt cnxIt, std::string_view expectHeader,
                                                         const CorsPolicy* pCorsPolicy, bool& found100Continue);

  // Dispatches a non-100-continue Expect token to the registered expectation callback (or responds 417 if none).
  // Returns true if processing should stop for this request (error or final response queued).
  [[nodiscard]] bool handleCustomExpectationToken(ConnectionIt cnxIt, std::string_view token,
                                                  const CorsPolicy* pCorsPolicy);

  // Validates and queues a 1xx interim response (other than 101 Switching Protocols) for the current request, skipping
  // emission for HTTP/1.0 clients (RFC 9110 §15.2). Emits 500 and returns false if 'status' is invalid.
  [[nodiscard]] bool emitInterimResponse(ConnectionIt cnxIt, http::StatusCode status);

  // Build & queue an automatic HTTP -> HTTPS redirect response (used when config.httpsRedirect.enabled()).
  // Derives the target from the request Host header + config.httpsRedirect, then closes the connection.
  AERONET_NOINLINE void emitHttpsRedirect(ConnectionIt cnxIt);

  // Answers the OPTIONS, TRACE and CONNECT requests that are not routed like the other ones. The current request ends
  // at requestEnd in the input buffer. Without bodyReady, an OPTIONS or TRACE response closes the connection.
  AERONET_NOINLINE LoopAction processSpecialMethods(ConnectionIt& cnxIt, std::size_t requestEnd,
                                                    const CorsPolicy* pCorsPolicy, bool bodyReady);

#ifdef AERONET_ENABLE_WEBSOCKET
  // Answer the WebSocket upgrade request of the connection, once its request middleware ran: checks its origin, then
  // switches the connection to WebSocket (SwitchProtocol), or answers it with an error (Continue, or Break when the
  // connection closes).
  LoopAction processWebSocketUpgrade(ConnectionIt cnxIt, const Router::RoutingResult& routingResult);
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Returns true if the handler was dispatched (it may have completed already), false if it returned an invalid task.
  // With bodyReady, consumedBytes is the size of the input buffer up to the end of the request (the requests served
  // before it included): erased once the handler completed if it suspends, the input buffer not moving meanwhile (the
  // caller consumes it otherwise, along with the requests pipelined around it). Without, and with found100Continue,
  // 100 Continue is sent once the handler waits for the body.
  bool dispatchAsyncHandler(ConnectionIt cnxIt, const SharedAsyncRequestHandler& handler, bool bodyReady,
                            bool isChunked, bool found100Continue, std::size_t consumedBytes,
                            const CorsPolicy* pCorsPolicy, std::span<const ResponseMiddleware> responseMiddleware,
                            std::size_t perRouteMaxBodyBytes);
  void handleAsyncBodyProgress(ConnectionIt cnxIt);
  void onAsyncHandlerCompleted(ConnectionIt cnxIt);
  // Makes readable the body received after the dispatch of the async handler, decompressing it if needed: done once its
  // deferred work is over, so that the server never modifies a request that the work may read. On failure, the request
  // is answered with an error and the handler released, without being resumed: returns false.
  bool finishAsyncBody(ConnectionIt cnxIt, AsyncHandlerState& async);

  // The part of finishAsyncBody() specific to a chunked body, validated by decodeBodyIfReady().
  bool finishDeferredChunkedBody(ConnectionIt cnxIt);

  // Sends the response of the completed async handler. With 'close', before its body is received: the connection then
  // closes.
  void tryFlushPendingAsyncResponse(ConnectionIt cnxIt, bool close = false);
#endif

  ServerContext* _pCtx;
};

}  // namespace internal
}  // namespace aeronet
