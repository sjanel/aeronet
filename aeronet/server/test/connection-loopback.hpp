#pragma once

#include <string>
#include <string_view>

#include "aeronet/base-fd.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/internal/connection-io.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/router.hpp"
#include "aeronet/test-pipe.hpp"
#include "test-server-context.hpp"

namespace aeronet::test {

// A plaintext connection of a server context served in memory: the bytes fed by the test are read by the server as from
// its socket, and served as by the event loop of a SingleHttpServer, which gives them to the protocol of the connection
// (internal::ProtocolDispatch): HTTP/1.1, or HTTP/2 when the connection starts with the connection preface of a client
// with prior knowledge (h2c). The output is what the server writes. No byte goes through a socket: the connection only
// owns one end of a local socket pair, for the system calls of the server on its connections (event registration,
// shutdown, close).
// A WebSocket upgrade or a CONNECT tunnel is a test failure. The time does not move (no timeout expires), and the
// server writes all of its output at once: no HTTP/1.1 file response (sent to the socket).
class ConnectionLoopback {
 public:
  explicit ConnectionLoopback(HttpServerConfig config = HttpServerConfig(), Router router = Router());

  ConnectionLoopback(const ConnectionLoopback&) = delete;
  ConnectionLoopback(ConnectionLoopback&&) = delete;
  ConnectionLoopback& operator=(const ConnectionLoopback&) = delete;
  ConnectionLoopback& operator=(ConnectionLoopback&&) = delete;

  ~ConnectionLoopback();

  // Delivers 'data' to the server, which reads and serves it as on a readable event of its socket. Once the server
  // closed the connection, the data is dropped.
  void feed(std::string_view data);

  // Writes the output of the connection once, as on a writable event.
  void flush() { ctx.io.flushOutbound(ctx.connections.iterator(_fd)); }

  // The client closes its connection after the data fed: the server reads the end of the input, then closes it once
  // its responses are written.
  void closeClient();

#ifdef AERONET_ENABLE_HTTP2
  // Serves the connection with HTTP/2 from its first byte on, as after a TLS handshake negotiating "h2", but waiting
  // for the client preface before sending its own, as for h2c. Before the first feed only.
  void startHttp2();
#endif

  // The bytes written by the server since the last call.
  [[nodiscard]] std::string takeOutput() { return _pipe.pullFromServer(); }

  // Whether the server closed the connection.
  [[nodiscard]] bool closed() const noexcept { return ctx.connections.empty(); }

  // The number of exceptions that the server threw while serving the connection, which closes it.
  [[nodiscard]] int nbExceptions() const noexcept { return _nbExceptions; }

  // The server end of the connection, until it is closed.
  [[nodiscard]] NativeHandle fd() const noexcept { return _fd; }

  // The state of the connection, until it is closed.
  [[nodiscard]] ConnectionState& state() { return ctx.connections.connectionState(_fd); }

 private:
  // Serves the connection with 'serve', then closes it if it says so or throws, as the event loop for an event of the
  // connection.
  void serveEvent(internal::CloseStatus (ConnectionLoopback::*serve)());

  // The input fed, or the rest of the input discarded by a lingering close.
  [[nodiscard]] internal::CloseStatus serveInput();

  // Serves a readable event of the connection, as SingleHttpServer::handleReadableClient() for a plaintext connection.
  [[nodiscard]] internal::CloseStatus readAndServe();

  // Serves the deferred input of the connection, as SingleHttpServer::resumeDeferredConnection().
  [[nodiscard]] internal::CloseStatus resumeDeferredConnection();

 public:
  // The server context of the connection: its configuration and callbacks can be changed between two feeds.
  TestServerContext ctx;

 private:
  TestPipe _pipe;
  BaseFd _clientFd;
  NativeHandle _fd{kInvalidHandle};  // the server end, owned by the connection
  int _nbExceptions{0};
};

}  // namespace aeronet::test
