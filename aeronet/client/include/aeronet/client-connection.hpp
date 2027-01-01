#pragma once

#include <concepts>
#include <cstdint>
#include <expected>

#ifdef AERONET_ENABLE_HTTP2
#include <memory>
#include <string_view>
#include <type_traits>
#endif

#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/transport.hpp"

namespace aeronet {

class HttpClient;
class HttpRequest;

#ifdef AERONET_ENABLE_HTTP2
namespace http2::internal {
class Http2ClientEngine;  // defined in http2-connection.cpp (client module): Http2Connection + exchange state
}
#endif

// Result of an HttpClient request: the HttpResponse on success, or an HttpClientErrc on failure. The
// success state carries a normal HttpResponse even for non-2xx statuses; only transport/protocol failures
// land in the error state.
using HttpClientResult = std::expected<HttpResponse, HttpClientErrc>;

namespace internal {

// Per-connection protocol engine: the seam between HttpClient's (protocol-agnostic) connection
// management -- DNS/connect, pooling, redirects, retries -- and the wire protocol. One instance lives
// alongside each pooled connection.
//
// A handler borrows the resources it needs straight from the owning HttpClient passed to exchange(): the
// socket waits (HttpClient::waitExchangeIo), the lazily-created (de)compression codec and the two reusable scratch
// buffers. The HttpClient owns all of these once and reuses them across every connection/request; the
// client is single-threaded and runs one exchange at a time, so sharing the scratch buffers is safe. The
// HttpClient is passed in rather than stored, so a handler holds no back-reference and the HttpClient stays
// movable.
//
// Two engines exist: HTTP/1.1 (stateless between exchanges, no allocation) and -- with
// AERONET_ENABLE_HTTP2 -- HTTP/2, whose per-connection state (HPACK tables, flow-control windows, stream
// ids) lives in a single heap-allocated Http2ClientEngine that travels with the pooled connection.
// Dispatch is a switch on `Type` (no virtual dispatch).
class ClientConnection {
 public:
  enum class Type : uint8_t { Empty, Http11, Http2 };

#ifdef AERONET_ENABLE_HTTP2
  // All special members are defined out-of-line (in http2-connection.cpp) because the header only
  // forward-declares the engine type behind the unique_ptr.
  explicit ClientConnection(Type type = Type::Empty) noexcept;

  // Construct the HTTP/2 engine (Type::Http2) with the client's HTTP/2 SETTINGS. The engine allocation is
  // the only per-connection setup cost. `received` holds the frames already received on the connection, processed
  // before the first read: those that a proxy relayed with its response to the CONNECT request.
  explicit ClientConnection(const HttpClientConfig& config, std::string_view received = {});

  ClientConnection(const ClientConnection&) = delete;
  ClientConnection& operator=(const ClientConnection&) = delete;
  ClientConnection(ClientConnection&&) noexcept;
  ClientConnection& operator=(ClientConnection&&) noexcept;

  ~ClientConnection();
#else
  explicit ClientConnection(Type type = Type::Empty) noexcept : _type(type) {}
#endif

  [[nodiscard]] bool empty() const noexcept { return _type == Type::Empty; }

  // Perform a single request/response exchange over `transport`, returning the HttpResponse or an
  // HttpClientErrc on transport failure (never throws). Redirect rewrites are already applied to `req`.
  // The owning `client` is borrowed for its socket waits / scratch buffers / codec, not stored. `requestSent`
  // is set to true (even when the call later returns an error) as soon as any request byte reaches the
  // transport, so the caller can tell a pre-send failure (safe to retry) from a post-send one (never retried,
  // to avoid re-submitting a non-idempotent request).
  [[nodiscard]] HttpClientResult exchange(HttpClient& client, Transport& transport, NativeHandle fd,
                                          const HttpRequest& req, SteadyClock::time_point ioDeadline,
                                          bool& requestSent) {
#ifdef AERONET_ENABLE_HTTP2
    if (_type == Type::Http2) {
      return exchangeForHttp2(client, transport, fd, req, ioDeadline, requestSent);
    }
#endif
    return exchangeForHttp11(client, transport, fd, req, ioDeadline, requestSent);
  }

  template <typename Backend>
    requires std::derived_from<Backend, ErasedTransportBackend>
  [[nodiscard]] HttpClientResult exchange(HttpClient& client, Backend& backend, NativeHandle fd, const HttpRequest& req,
                                          SteadyClock::time_point ioDeadline, bool& requestSent) {
    Transport transport = Transport::Borrow(backend);
    return exchange(client, transport, fd, req, ioDeadline, requestSent);
  }

  // Whether the connection may be returned to the idle pool for a later exchange (verdict of the most
  // recent exchange: keep-alive plus bounded framing for HTTP/1.1; connection still open, no GOAWAY, for
  // HTTP/2).
  [[nodiscard]] bool keepAlive() const noexcept { return _keepAlive; }

  // Whether the most recent exchange failed because the server closed (or reset) the connection before any byte of the
  // response: no byte over HTTP/1.1, no HEADERS of the stream over HTTP/2, whose server may also break the protocol,
  // which closes the connection, or refuse the stream (see refused()). A server closing a persistent connection (its
  // idle timeout) when the request reaches it does so (RFC 9112 §9.3.1).
  [[nodiscard]] bool closedUnanswered() const noexcept { return _unanswered != Unanswered::No; }

  // Whether the server refused the request of the most recent exchange before any HEADERS of its response, which tells
  // that it did not process it (RFC 9113 §8.7): an HTTP/2 GOAWAY naming a last stream below its stream, or a
  // RST_STREAM(REFUSED_STREAM). It can be sent again, whatever its method. The connection is not kept.
  [[nodiscard]] bool refused() const noexcept { return _unanswered == Unanswered::Refused; }

  [[nodiscard]] bool isHttp2() const noexcept { return _type == Type::Http2; }

#ifdef AERONET_ENABLE_HTTP2
  // Whether a pooled connection can host one more exchange. Always true for HTTP/1.1 (an idle pooled
  // connection is by definition free); for HTTP/2 the engine is consulted (no GOAWAY seen, stream ids not
  // exhausted, stream budget left). The pool checks this before reusing a connection so the 1:1
  // connection<->request assumption stays out of the pool itself.
  [[nodiscard]] bool canTakeAnotherStream() const noexcept;

  // Consume any already-arrived HTTP/2 control frames before a pooled connection is reused. Returns false
  // for a close, protocol error, GOAWAY, or incomplete frame, ensuring the caller can reconnect before any
  // bytes of a possibly non-idempotent request are sent. HTTP/1.1 has no protocol-level idle traffic.
  [[nodiscard]] bool prepareForReuse(Transport& transport, NativeHandle fd);

  // Give back some memory of a pooled connection.
  void releaseUnusedMemory() noexcept;

  void reset() noexcept;

  using trivially_relocatable = std::true_type;
#else
  // NOLINTNEXTLINE(readability-convert-member-functions-to-static) -- non-static to match the HTTP/2 build
  [[nodiscard]] bool canTakeAnotherStream() const noexcept { return true; }

  // NOLINTNEXTLINE(readability-convert-member-functions-to-static) -- non-static to match the HTTP/2 build
  [[nodiscard]] bool prepareForReuse(Transport&, NativeHandle) const noexcept { return false; }

  void reset() noexcept { _type = Type::Empty; }
#endif

 private:
  // How the server left the most recent exchange unanswered (see closedUnanswered() and refused()).
  enum class Unanswered : uint8_t { No, Closed, Refused };

  [[nodiscard]] HttpClientResult exchangeForHttp11(HttpClient& client, Transport& transport, NativeHandle fd,
                                                   const HttpRequest& req, SteadyClock::time_point ioDeadline,
                                                   bool& requestSent);

  // Writes the request of an HTTP/1.1 exchange, watching the connection for an early response (defined in
  // http11-connection.cpp).
  class Http11RequestWriter;

  // Parses the response of an HTTP/1.1 exchange as it is received (defined in http11-connection.cpp).
  class Http11ResponseReader;

#ifdef AERONET_ENABLE_HTTP2
  [[nodiscard]] HttpClientResult exchangeForHttp2(HttpClient& client, Transport& transport, NativeHandle fd,
                                                  const HttpRequest& req, SteadyClock::time_point ioDeadline,
                                                  bool& requestSent);

  // Drives the stream of an HTTP/2 exchange (defined in http2-connection.cpp).
  class Http2Exchange;

  std::unique_ptr<http2::internal::Http2ClientEngine> _h2;  // engaged iff _type == Type::Http2
#endif
  Type _type{Type::Empty};
  bool _keepAlive{false};
  Unanswered _unanswered{Unanswered::No};
};

}  // namespace internal
}  // namespace aeronet
