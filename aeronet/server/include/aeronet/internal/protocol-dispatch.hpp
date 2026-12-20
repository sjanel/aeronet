#pragma once

#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/native-handle.hpp"

namespace aeronet {

struct ConnectionState;

namespace internal {

struct ServerContext;

// The input of the connections of a SingleHttpServer given to their protocol: HTTP/1.1 (Http1Pipeline), HTTP/2 with
// prior knowledge (h2c), or the protocol handler of the connection (WebSocket, HTTP/2), whose output it writes.
class ProtocolDispatch {
 public:
  using ConnectionIt = ConnectionStorage::ConnectionIt;

  explicit ProtocolDispatch(ServerContext& ctx) noexcept : _pCtx(&ctx) {}

  // Points to the context of the server owning this component, after a move of that context.
  void bind(ServerContext& ctx) noexcept { _pCtx = &ctx; }

  // Gives the input buffer of the connection to its protocol: its protocol handler, HTTP/2 when a plaintext connection
  // starts with the connection preface of a client with prior knowledge (RFC 9113 §3.3), or HTTP/1.1.
  // Returns true if the connection should stop reading (or close).
  bool processConnectionInput(ConnectionIt cnxIt);

  // Serves the input already in the input buffer of a connection whose output is not blocked: the complete requests
  // (HTTP/2 frames) left by the output backpressure or the fairness budget, that no event reports.
  void processBufferedInput(NativeHandle fd);

  // Serves the HTTP/1.1 requests in the input buffer of the connection (see Http1Pipeline::processRequests()), then
  // gives the bytes following an upgrade request to the new protocol.
  // Returns true if the connection should stop reading (or close).
  bool processHttp1Input(ConnectionIt cnxIt);

#ifdef AERONET_ENABLE_HTTP2
  // Installs the HTTP/2 protocol handler of a connection (ALPN "h2" or h2c prior knowledge), with its CONNECT tunnel
  // bridge and its callbacks.
  void installHttp2Handler(NativeHandle clientFd, ConnectionState& state, bool sendServerPrefaceForTls);
#endif

 private:
  // Processes the input of a connection served by a protocol handler (see processSpecialProtocolHandler()), then
  // re-arms the deadline of a WebSocket connection. Returns true if the connection should stop reading (or close).
  bool processProtocolHandlerInput(ConnectionIt cnxIt);

  // Process WebSocket / HTTP/2 data through the protocol handler. The HTTP/2 frames left at the output high-water mark
  // are resumed by the writable event, or by deferInput() if the socket took the output at once.
  // Returns true if the connection should stop reading (or close).
  bool processSpecialProtocolHandler(ConnectionIt cnxIt);

  // The protocol handler of the connection whose socket is 'fd' threw while processing its input (logged): the
  // connection closes once the handler said why (WebSocket: Close frame with InternalError). Returns true.
  bool closeAfterInputProcessingException(NativeHandle fd);

  ServerContext* _pCtx;
};

}  // namespace internal
}  // namespace aeronet
