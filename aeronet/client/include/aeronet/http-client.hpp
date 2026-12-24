#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "aeronet/address-space.hpp"
#include "aeronet/amc-type-traits.hpp"
#include "aeronet/city-hash.hpp"
#include "aeronet/client-connection.hpp"
#include "aeronet/client-protocol.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/connection.hpp"
#include "aeronet/cookie-jar.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/http-client-codec.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/internal/response-streamer.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/response-body-sink.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/upgraded-connection.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/http-client-tls-context.hpp"
#endif

#ifdef AERONET_ENABLE_GLAZE
#include <filesystem>

#include "aeronet/config-file.hpp"
#endif

namespace aeronet {

class WebSocketClient;

namespace internal {
class UpgradeHandshake;  // defined in upgrade-handshake.hpp (opening handshake of upgrade())
struct CookieChain;      // defined in http-client.cpp (cookie rules of a redirect chain)
}  // namespace internal

#ifdef AERONET_ENABLE_HTTP2
namespace http2::internal {
class Http2ClientEngine;  // defined in http2-connection.cpp (native HTTP/2 client engine)
}  // namespace http2::internal
#endif

// The credentials mode of a request made for a web page (Fetch Standard): whether it uses the cookie jar.
enum class RequestCredentials : uint8_t {
  Include,     // cookies sent and stored (navigations, classic scripts, fetch() with credentials: 'include')
  SameOrigin,  // only while every URL of the redirect chain is of the origin of the document (fetch() by default)
  Omit,        // no cookie sent nor stored
};

// The context of a request that HttpClient::requestUpdating() makes for a web page (aeronet/web): the cookie rules of a
// browser (RFC 6265bis §5.2 and §5.7, credentials of the Fetch Standard), the address spaces it may reach (Local
// Network Access), the fragment of its final URL, and the rules of its redirects.
struct PageRequestContext {
  // Called before a redirect is followed, with 'pData' (pRedirectData), 'req' already pointing to the URL of its
  // Location with the method and body that the redirect gives it (the headers can be changed), the redirect response
  // 'redirect', and how the URL changed ('outcome': SameOrigin, SameSite or CrossSite). Returns false to stop there:
  // requestUpdating() then returns 'redirect', and continues the chain when called again with 'req' (with
  // crossSiteChain and crossOriginChain of the redirects followed so far).
  using RedirectHook = bool (*)(void* pData, HttpRequest& req, const HttpResponse& redirect,
                                HttpRequest::RedirectOutcome outcome);

  // The URL of the document that makes the request when it is a subresource (a script, fetch(), XMLHttpRequest): its
  // site (scheme and host) is the site for cookies. A request to another site, or redirected through one, sends no
  // SameSite=Strict or Lax cookie and stores none. Empty for a navigation, which is its own site for cookies: after a
  // redirect to another site, it sends no SameSite=Strict cookie (nor Lax ones for an unsafe method).
  // Without {}, designated initializers that omit it ({.pFragment = ...}) warn about a missing initializer.
  // NOLINTNEXTLINE(readability-redundant-member-init)
  std::string_view documentUrl{};

  // When not null, receives the fragment (with its '#') of the last Location with one among the redirects followed,
  // the fragment of the final URL (RFC 9110 §10.2.2), and is left unchanged when none had one.
  RawChars32* pFragment{};

  // When not null, receives the address space of the server of the final response (see addressSpace).
  AddressSpace* pAddressSpace{};

  // When not null, decides whether each redirect is followed (see RedirectHook), within HttpClientConfig::maxRedirects
  // for each call. Null follows them all.
  RedirectHook onRedirect{};
  void* pRedirectData{};

  RequestCredentials credentials{RequestCredentials::Include};

  // The address space of what makes the request: the document of a subresource or of a navigation started by a page,
  // Loopback, the most private one, for a navigation of the application. The request only connects to the addresses of
  // this address space or of a more public one, and each redirect only to those of the address space of the server
  // that sent it or of a more public one: neither a page nor a server can make the client reach a server less public
  // than itself (as the Local Network Access of browsers prevents for the pages). A server none of whose addresses is
  // public enough is not connected to: the request fails with HttpClientErrc::addressBlocked. Through a forward proxy,
  // which resolves the names itself, only an IP address or localhost in the URL tells the address space of a server:
  // the other names are taken as public.
  AddressSpace addressSpace{AddressSpace::Loopback};

  // Whether a redirect may lead to a server less public than the one that sent it, as browsers allow: the redirects are
  // then only checked against addressSpace, so that a chain through a public server back to the local network (a single
  // sign-on of an intranet) is followed, but also a public server redirecting a navigation of the application there.
  bool allowLessPublicRedirects{};

  // For a chain of redirects continued after onRedirect stopped it: whether the redirects followed before went through
  // another site (for the SameSite cookies) or another origin (for RequestCredentials::SameOrigin).
  bool crossSiteChain{};
  bool crossOriginChain{};
};

namespace internal {

// The data members of HttpClient that its default move operations transfer to the new client.
struct HttpClientMembers {
  // A live transport (plain or TLS) plus the socket it owns. A TLS connection is closed after a close_notify alert.
  struct ActiveConnection {
    ActiveConnection() = default;

    ActiveConnection(const ActiveConnection&) = delete;
    ActiveConnection(ActiveConnection&&) noexcept = default;
    ActiveConnection& operator=(const ActiveConnection&) = delete;
    ActiveConnection& operator=(ActiveConnection&&) = delete;

    ~ActiveConnection();

    void reset() noexcept;

    using trivially_relocatable = std::bool_constant<amc::is_trivially_relocatable_v<internal::ClientConnection> &&
                                                     amc::is_trivially_relocatable_v<Connection>>::type;

    Transport transport;
    SteadyClock::time_point idleSince;  // when this connection was returned to the idle pool
    internal::ClientConnection proto;
    // Wire-protocol engine for this connection (HTTP/1.1 or HTTP/2). Created lazily once the protocol is
    // known (after ALPN), then pooled with the connection so a reused connection keeps its handler/state
    // (for HTTP/2: negotiated settings, HPACK dynamic tables, stream ids).
    Connection cnx;
    ClientProtocol protocol{ClientProtocol::Http1_1};  // negotiated via ALPN (https) or assumed (http)
    bool reused{false};                                // taken from the idle pool
    // Of the server (see PageRequestContext::addressSpace): of its address, or of the host of the first request
    // through a forward proxy.
    AddressSpace addressSpace{AddressSpace::Loopback};
  };

  // A cached response plus the timestamp it was last refreshed (for TTL expiry).
  struct CacheEntry {
    HttpResponse response;
    SteadyClock::time_point lastUpdated;
  };

  explicit HttpClientMembers(HttpClientConfig config);

  HttpClientConfig _config;
  EventLoop _loop;
  // Single-fd registration cache for _loop: the fd currently watched (kInvalidHandle if none) and the
  // interest it is watched for. Keeping only the actively-driven fd registered lets a keep-alive
  // connection be reused across requests without re-adding / re-arming the loop on every request, while
  // never leaving idle pooled fds registered (which, level-triggered, could spin the poll loop).
  NativeHandle _loopFd{kInvalidHandle};
  uint32_t _cachePruneCounter{0};  // amortizes the periodic sweep of expired cache entries
  EventBmp _loopInterest{0};
  uint16_t _proxyPort{0};                        // forward-proxy port (see _proxyHost)
  uint64_t _jitterState{0x9E3779B97F4A7C15ULL};  // backoff jitter PRNG state (non-zero seed)
  SteadyClock::time_point _nextIdleSweep;        // earliest time of the next automatic idle pool sweep

  // Idle keep-alive connections keyed by origin ("scheme://host:port"); transparent string_view lookup.
  HashMap<RawChars32, vector<ActiveConnection>, CityHash, std::equal_to<>> _idle;

  // Built-in response cache keyed by request identity (method + url + headers + body); transparent string_view lookup.
  // Empty / unused unless HttpClientConfig::cache is enabled.
  HashMap<RawChars32, CacheEntry, CityHash, std::equal_to<>> _cache;

  // reused buffer to build lookup keys without per-request allocation
  RawChars32 _cacheKeyScratch;

  // Cookies set by the responses, used when HttpClientConfig::cookies is enabled.
  CookieJar _cookieJar;

  // Scratch shared by two phases: first the outgoing request (HTTP/1.1 head, HTTP/2 header block or proxy CONNECT
  // line), then the HTTP/1.1 chunked de-framing target (HTTP/2 only uses the first role), from the end of the write, or
  // from a 2xx response received during it, the writer then moving what it still sends from here into its own buffer.
  // Distinct from _responseBuffer, which de-framing reads from while writing here. When the body is
  // complete, a suitably-sized scratch moves into the response and is replaced by one of equal capacity; an oversized
  // one is kept and the body copied. See requestBuffer() / bodyBuffer().
  RawChars _reqBodyScratch;

  // HTTP/1.1 raw receive bytes or the HTTP/2 DATA accumulator. A suitably-sized HTTP/1.1 identity-body suffix or
  // assembled HTTP/2 body rotates into the response with an equal-capacity replacement; oversized scratch stays
  // reusable.
  RawChars _responseBuffer;
#ifdef AERONET_ENABLE_HTTP2
  StringViewBuffer _outputFragmentsScratch;  // reused by HTTP/2 gather writes across flushes
#endif
  // Forward-proxy host, empty when no proxy is configured (parsed once from HttpClientConfig::proxyUrl at
  // construction). Valid as long as HttpClientConfig does not change (the client owns the config copy), also once
  // moved: it views the heap storage of the config strings, which moves with them.
  std::string_view _proxyHost;
  HttpClientCodec _codec;
#ifdef AERONET_ENABLE_OPENSSL
  HttpClientTlsContext _tls;
#endif
  tracing::TelemetryContext _telemetry;
};

}  // namespace internal

// Synchronous HTTP/1.1 + HTTP/2 client built on aeronet's non-blocking transport + event-loop bricks.
//
// Highlights:
//   * Plain HTTP and (when AERONET_ENABLE_OPENSSL is set) HTTPS via the shared TlsTransport.
//   * Native HTTP/2 (when AERONET_ENABLE_HTTP2 is set), reusing the server's HPACK + frame codecs:
//     negotiated via ALPN over https, or spoken directly over plain http with prior knowledge --
//     see HttpClientConfig::httpVersion (Auto / Http1_1 / Http2).
//   * Per-origin keep-alive connection pooling with bounded idle reuse.
//   * Automatic redirect following and connection-level retry.
//   * Reuses HttpResponse as the response/request field container (no bespoke header/body types).
//
// The returned response is an HttpResponse. Received header values are preserved except Content-Type,
// Content-Length and Transfer-Encoding, which are normalized: Content-Type and the decoded Content-Length are
// reconstructed via body(), and chunked framing is de-framed away. A decoded body (see HttpClientConfig::decompression)
// has its Content-Encoding header replaced by x-aeronet-original-encoding (same value), and its size before decoding in
// x-aeronet-original-encoded-length. Every other header (Connection, Date, Trailer, Upgrade, Location, ETag,
// Set-Cookie, custom ...) is available as usual, with its field name in lower-case. The trailers of a response are
// discarded: a recipient must not merge them into its headers (RFC 9110 §6.5.2).
//
// Thread-safety: a single HttpClient instance is NOT thread-safe (it owns one event loop and a
// connection pool). Use one instance per thread, or guard externally.
//
// Error model: every request returns an HttpClientResult (std::expected<HttpResponse, HttpClientErrc>).
// A per-request runtime failure (invalid URL, DNS/connect failure, timeout, TLS error, malformed/oversized
// response, ...) lands in the error state and is never thrown. A non-2xx HTTP status is NOT an error: it is
// a normal HttpResponse in the success state. Exceptions are reserved for hard setup errors detected when
// building the client / TLS context (misconfiguration, certificate failures): those still throw
// HttpClientException (or std::logic_error when https is requested in a build without OpenSSL).
//
// NOTE: This is a deliberately simple synchronous iteration: one exchange runs at a time, so an HTTP/2
// connection carries one stream at a time (the pool is multiplexing-aware, nothing more). Coroutine
// integration with a running server event loop is tracked in docs/ROADMAP.md. The wire protocol lives
// behind the internal::ClientConnection seam (see acquireConnection / performExchange), where the HTTP/2
// engine sits beside the HTTP/1.1 one without touching the connection-pool / redirect / retry code.
//
// Protocol handlers borrow HttpClient's event loop, reusable scratch buffers and codec directly from the
// HttpClient handed to internal::ClientConnection::exchange (see performExchange). ClientConnection is a
// friend so those resources stay private to HttpClient's public API.
class HttpClient : private internal::HttpClientMembers {
 public:
  // Create a HttpClient with default configuration.
  HttpClient();

  // Create a HttpClient with the given config. The config is copied and can be modified after construction without
  // affecting the client. The config is used to pre-configure every request (global headers, decompression, redirect
  // following, retry, ...).
  explicit HttpClient(HttpClientConfig config);

#ifdef AERONET_ENABLE_GLAZE
  // Create a HttpClient from the 'client' section of a JSON or YAML configuration file (see LoadClientConfig).
  // Format is auto-detected from file extension (.json, .yaml, .yml).
  // Throws std::runtime_error on parse or file I/O errors, std::invalid_argument on invalid values.
  explicit HttpClient(const std::filesystem::path& configPath);
#endif

  // Moves the client with its pooled connections and response cache. The moved-from client can only be destroyed or
  // assigned to. HttpRequest objects made by 'rhs' (makeRequest()) keep referring to it: make new requests from this
  // client instead.
  HttpClient(HttpClient&& rhs) noexcept;

  // Duplicates a HttpClient from another instance's configuration, without its connections, cached responses and
  // cookies.
  HttpClient(const HttpClient& rhs);

  // Move-assigns the client, see the move constructor.
  HttpClient& operator=(HttpClient&& rhs) noexcept;

  // Assigns a HttpClient from another instance's configuration, see the copy constructor.
  HttpClient& operator=(const HttpClient& rhs);

  ~HttpClient();

  // Build a request with the given method and url. The returned HttpRequest is mutable and
  // can be further configured (headers, body, ...). The request is pre-configured based on the client config (e.g.
  // Accept-Encoding, User-Agent, ...).
  // Throws std::invalid_argument if the url is invalid (e.g. malformed, missing scheme, unsupported scheme, ...): see
  // HttpRequest::IsValidUrl() to check it beforehand.
  [[nodiscard]] HttpRequest makeRequest(http::Method method, std::string_view url) {
    return {0, method, url, _config.globalHeaders.fullStringWithLastSep(), makeRequestOptions()};
  }

  // Build a request with the given method and url, and additional capacity for the request buffer. The returned
  // HttpRequest is mutable and can be further configured (headers, body, ...). The request is pre-configured based on
  // the client config (e.g. Accept-Encoding, User-Agent, ...). Throws std::invalid_argument if the url is invalid (e.g.
  // malformed, missing scheme, unsupported scheme, ...).
  [[nodiscard]] HttpRequest makeRequest(std::size_t additionalCapacity, http::Method method, std::string_view url) {
    return {additionalCapacity, method, url, _config.globalHeaders.fullStringWithLastSep(), makeRequestOptions()};
  }

  // Build a request with the given method, url and body. The returned HttpRequest is mutable and
  // can be further configured (headers, ...). The request is pre-configured based on the client config (e.g.
  // Accept-Encoding, User-Agent, ...).
  // Throws std::invalid_argument if the url is invalid (e.g. malformed, missing scheme, unsupported scheme, ...).
  [[nodiscard]] HttpRequest makeRequest(http::Method method, std::string_view url, std::string_view body,
                                        std::string_view contentType = http::ContentTypeTextPlain) {
    return {0, method, url, _config.globalHeaders.fullStringWithLastSep(), makeRequestOptions(), body, contentType};
  }

  // Build a request with the given method, url and body. The returned HttpRequest is mutable and
  // can be further configured (headers, ...). The request is pre-configured based on the client config (e.g.
  // Accept-Encoding, User-Agent, ...).
  // Throws std::invalid_argument if the url is invalid (e.g. malformed, missing scheme, unsupported scheme, ...).
  [[nodiscard]] HttpRequest makeRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
                                        std::string_view body,
                                        std::string_view contentType = http::ContentTypeTextPlain) {
    return {additionalCapacity,   method, url,        _config.globalHeaders.fullStringWithLastSep(),
            makeRequestOptions(), body,   contentType};
  }

  // Same as makeRequest(method, url, std::string_view, ...), but with a C-string for the body (nullptr is an empty
  // body).
  [[nodiscard]] HttpRequest makeRequest(http::Method method, std::string_view url, const char* body,
                                        std::string_view contentType = http::ContentTypeTextPlain) {
    return makeRequest(0, method, url, body, contentType);
  }

  // Same as makeRequest(additionalCapacity, method, url, std::string_view, ...), but with a C-string for the body
  // (nullptr is an empty body).
  [[nodiscard]] HttpRequest makeRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
                                        const char* body, std::string_view contentType = http::ContentTypeTextPlain) {
    return makeRequest(additionalCapacity, method, url, body == nullptr ? std::string_view() : std::string_view(body),
                       contentType);
  }

  // Build a request with the given method, url and body, captured without copy like HttpRequest::body(std::string&&,
  // ...). Same as makeRequest(method, url, std::string_view, ...) otherwise.
  [[nodiscard]] HttpRequest makeRequest(http::Method method, std::string_view url, std::string&& body,
                                        std::string_view contentType = http::ContentTypeTextPlain) {
    return makeRequest(0, method, url, std::move(body), contentType);
  }

  // Same as above, with additional capacity for the request buffer.
  [[nodiscard]] HttpRequest makeRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
                                        std::string&& body, std::string_view contentType = http::ContentTypeTextPlain) {
    return makeCapturedRequest(additionalCapacity, method, url, HttpPayload(std::move(body)), contentType);
  }

  // Same as makeRequest(method, url, std::string&&, ...), but with a vector of char for the body, and
  // 'application/octet-stream' as the default content type.
  [[nodiscard]] HttpRequest makeRequest(http::Method method, std::string_view url, std::vector<char>&& body,
                                        std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    return makeRequest(0, method, url, std::move(body), contentType);
  }

  // Same as above, with additional capacity for the request buffer.
  [[nodiscard]] HttpRequest makeRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
                                        std::vector<char>&& body,
                                        std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    return makeCapturedRequest(additionalCapacity, method, url, HttpPayload(std::move(body)), contentType);
  }

  // Same as makeRequest(method, url, std::string&&, ...), but with a vector of byte for the body, and
  // 'application/octet-stream' as the default content type.
  [[nodiscard]] HttpRequest makeRequest(http::Method method, std::string_view url, std::vector<std::byte>&& body,
                                        std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    return makeRequest(0, method, url, std::move(body), contentType);
  }

  // Same as above, with additional capacity for the request buffer.
  [[nodiscard]] HttpRequest makeRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
                                        std::vector<std::byte>&& body,
                                        std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    return makeCapturedRequest(additionalCapacity, method, url, HttpPayload(std::move(body)), contentType);
  }

  // Same as makeRequest(method, url, std::string&&, ...), but with a unique_ptr to a char array of 'size' bytes, like
  // HttpRequest::body(std::unique_ptr<char[]>, ...), and 'application/octet-stream' as the default content type.
  [[nodiscard]] HttpRequest makeRequest(http::Method method, std::string_view url, std::unique_ptr<char[]> body,
                                        std::size_t size,
                                        std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    return makeRequest(0, method, url, std::move(body), size, contentType);
  }

  // Same as above, with additional capacity for the request buffer.
  [[nodiscard]] HttpRequest makeRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
                                        std::unique_ptr<char[]> body, std::size_t size,
                                        std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    return makeCapturedRequest(additionalCapacity, method, url, HttpPayload(std::move(body), size), contentType);
  }

  // Same as makeRequest(method, url, std::unique_ptr<char[]>, ...), but with a unique_ptr to a byte array.
  [[nodiscard]] HttpRequest makeRequest(http::Method method, std::string_view url, std::unique_ptr<std::byte[]> body,
                                        std::size_t size,
                                        std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    return makeRequest(0, method, url, std::move(body), size, contentType);
  }

  // Same as above, with additional capacity for the request buffer.
  [[nodiscard]] HttpRequest makeRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
                                        std::unique_ptr<std::byte[]> body, std::size_t size,
                                        std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    return makeCapturedRequest(additionalCapacity, method, url, HttpPayload(std::move(body), size), contentType);
  }

  // Execute an arbitrary request (method + url + headers + body), following redirects per config.
  // `req` is sent from its own buffers, and copied when something has to change in what is sent (a followed redirect, a
  // body to compress, trailers over HTTP/1.1, an Expect header refused by the server). It can be sent again and again,
  // but must not change before this call returns. The clients of other threads can send it at the same time.
  HttpClientResult request(const HttpRequest& req) { return requestKept(req, nullptr); }

  // Rvalue overload: execute an arbitrary request (method + url + headers + body), following redirects per config.
  HttpClientResult request(HttpRequest&& req) { return requestInPlace(req, nullptr); }

  // Execute a request, delivering the body of its final response to `sink` as it arrives instead of buffering it (see
  // ResponseBodySink). The returned response then holds the status and headers only, with the
  // x-aeronet-original-encoded-length of a body decoded without Content-Length, only known at its end. The response
  // cache is not used. An exception thrown by the sink propagates out of this call. As above, `req` must not change
  // before this call returns: neither in the sink.
  HttpClientResult request(const HttpRequest& req, ResponseBodySink& sink) { return requestKept(req, &sink); }

  // Rvalue overload of request(const HttpRequest&, ResponseBodySink&).
  HttpClientResult request(HttpRequest&& req, ResponseBodySink& sink) { return requestInPlace(req, &sink); }

  // Execute a request as request(HttpRequest&&) does, leaving 'req' as the last request sent: after the redirects
  // followed, its URL (originKey() and target()) is the final one, the URL of the returned response, and its method and
  // body are those that the redirects gave it (a 303 turns a POST into a GET). The response cache is not used: a
  // cached response does not tell the URL it came from. 'context' gives the cookie rules of a browser for a request of
  // a web page (see PageRequestContext).
  HttpClientResult requestUpdating(HttpRequest& req, const PageRequestContext& context = {}) {
    return requestInPlace(req, nullptr, &context);
  }

  // Build a GET request to `url` asking the server to switch the connection to `protocol`, the value of its Upgrade
  // header (such as "websocket"), for upgrade(). The ws and wss schemes are accepted, as http and https (RFC 6455 §3).
  // Its target stays in origin-form with a forward proxy, which upgrade() always crosses with a CONNECT tunnel. Headers
  // can be added to it like to any request, within `additionalCapacity` without reallocation.
  // Throws std::invalid_argument if the url is invalid, or if `protocol` is empty or not a valid header value.
  [[nodiscard]] HttpRequest makeUpgradeRequest(std::string_view url, std::string_view protocol,
                                               std::size_t additionalCapacity = 0) const;

  // Send `req`, made by makeUpgradeRequest(), on a new connection speaking HTTP/1.1 (ALPN only offers "http/1.1" over
  // TLS), and read its response. On 101 (Switching Protocols), the connection is handed over in
  // HttpUpgradeResponse::connection, with the first bytes of the new protocol received meanwhile. Any other response is
  // read whole and returned like a regular one, its connection closed. The connection is never pooled; redirects are
  // not followed and nothing is retried. The cookies of the jar are sent, and the ones of the response stored, as by
  // request(). A transport failure (connect, TLS, timeout, malformed response...) is returned as an HttpClientErrc.
  // `req` is not moved from: its headers are those sent, except the cookies of the jar, added on the wire only.
  // Throws std::invalid_argument if `req` has a file body or trailers.
  HttpUpgradeResult upgrade(HttpRequest&& req);

  // Convenience verbs.
  HttpClientResult get(std::string_view url) { return request(makeRequest(http::Method::GET, url)); }

  // GET whose response body is delivered to `sink` as it arrives (see request(HttpRequest&&, ResponseBodySink&)).
  HttpClientResult get(std::string_view url, ResponseBodySink& sink) {
    return request(makeRequest(http::Method::GET, url), sink);
  }

  HttpClientResult head(std::string_view url) { return request(makeRequest(http::Method::HEAD, url)); }

  HttpClientResult post(std::string_view url, std::string_view body,
                        std::string_view contentType = http::ContentTypeTextPlain) {
    return request(makeRequest(http::Method::POST, url, body, contentType));
  }

  HttpClientResult put(std::string_view url, std::string_view body,
                       std::string_view contentType = http::ContentTypeTextPlain) {
    return request(makeRequest(http::Method::PUT, url, body, contentType));
  }

  HttpClientResult del(std::string_view url) { return request(makeRequest(http::Method::DELETE, url)); }

  [[nodiscard]] const HttpClientConfig& config() const noexcept { return _config; }

#ifdef AERONET_ENABLE_GLAZE
  // Serialize the configuration of this client as a JSON or YAML string, as the 'client' section of a configuration
  // file.
  [[nodiscard]] std::string dumpConfig(ConfigFormat format = ConfigFormat::json) const;

  // Write the configuration of this client to a file.
  // Format is auto-detected from the file extension (.json, .yaml, .yml).
  void saveConfig(const std::filesystem::path& filePath) const;
#endif

  // Drop all idle pooled connections (e.g. after a server restart). In-flight requests unaffected.
  void clearIdleConnections();

  // Evict every entry from the built-in response cache, forcing the next eligible request to refetch. No-op
  // when the cache is disabled. See HttpClientConfig::cache.
  void clearResponseCache() noexcept { _cache.clear(); }

  // The cookies of the client: those set by the responses, sent back with the next requests, when
  // HttpClientConfig::cookies is enabled (the jar is unused otherwise). Cookies can also be added
  // (CookieJar::setCookie()), listed (CookieJar::forEach()) or removed (CookieJar::clear()) through it.
  [[nodiscard]] CookieJar& cookieJar() noexcept { return _cookieJar; }
  [[nodiscard]] const CookieJar& cookieJar() const noexcept { return _cookieJar; }

  // Trim the memory the client only keeps for reuse, so that a long-running client does not slowly grow forever.
  // Closes the idle pooled connections older than keepAliveTimeout (and erases the per-origin pool entries left
  // empty), drops the expired cached responses and cookies, and shrinks the request / response / decompression scratch
  // buffers and those of the pooled HTTP/2 connections, which otherwise keep the capacity of the largest exchange so
  // far. The buffers are not freed: each call at most halves a mostly unused one, so the next requests do not allocate
  // from scratch. Still valid pooled connections and fresh cache entries are kept. Meant to be called periodically
  // (e.g. from a maintenance timer); use clearIdleConnections() / clearResponseCache() to drop everything.
  void releaseUnusedMemory();

 private:
  friend class HttpClientTest;

  // The request of a call as its exchanges send it: the one of the caller, or a copy of it once changed when the caller
  // keeps its own (defined in http-client.cpp).
  class SentRequest;

  // Run a request that the caller keeps unchanged, see requestProcess().
  HttpClientResult requestKept(const HttpRequest& req, ResponseBodySink* sink);

  // Run a request changed in place by the redirects and the compression, see requestProcess().
  HttpClientResult requestInPlace(HttpRequest& req, ResponseBodySink* sink, const PageRequestContext* pPage = nullptr);

  // Run a finalized request, with its final response delivered to `sink` when not null (the cache is then bypassed).
  // `pPage` is the context of a request of requestUpdating(), which bypasses the cache too, null for the others.
  HttpClientResult requestProcess(SentRequest& sent, ResponseBodySink* sink, const PageRequestContext* pPage);

  // Run a request end to end (URL parse + redirect following), bypassing the response cache. request() wraps
  // this with the cache lookup/store when caching is enabled and the request is eligible, giving `pCacheKey`: when it
  // views the request (see buildCacheKey()), a followed redirect first copies it into _cacheKeyScratch. `pPage` is the
  // context of a request of requestUpdating(), null for the others (navigations).
  HttpClientResult requestUncached(SentRequest& sent, std::string_view* pCacheKey = nullptr,
                                   const PageRequestContext* pPage = nullptr);

  // What a redirect response leads to.
  enum class RedirectAction : uint8_t {
    Follow,          // the request, rewritten for the redirect, is sent again
    ReturnResponse,  // not followed: the response is the final one
    InvalidUrl,      // the request fails
  };

  // Rewrite `req` for the redirect `resp` to `location`, and update the cookie rules of the chain. See
  // requestUncached() for `pCacheKey` and `pPage`.
  AERONET_NOINLINE RedirectAction applyRedirect(HttpRequest& req, const HttpResponse& resp, std::string_view location,
                                                std::string_view* pCacheKey, const PageRequestContext* pPage,
                                                internal::CookieChain& cookieChain);

  // Perform a single (non-redirect) exchange against an absolute URL, returning the HttpResponse or an
  // HttpClientErrc on transport failure. Redirect rewrites are already applied to `sent` by requestUncached.
  // `redirectFollowed` tells whether a redirect response would be followed (so is never given to a sink).
  // `siteContext` tells which cookies of the jar the exchange sends and stores. The exchange only connects to servers
  // of `minAddressSpace` or of a more public one (see PageRequestContext::addressSpace), and sets `serverAddressSpace`
  // to that of the server of its connection.
  HttpClientResult performExchange(SentRequest& sent, bool redirectFollowed, internal::CookieSiteContext siteContext,
                                   AddressSpace minAddressSpace, AddressSpace& serverAddressSpace);

  // What an attempt of performExchange() tells about its retry, apart from its result.
  struct AttemptOutcome {
    bool reused{false};            // made on a pooled connection
    bool unsent{false};            // nothing of the request was sent, or the server refused it without processing it
    bool closedUnanswered{false};  // the server closed the connection without answering
  };

  // Send `req` once on `conn`, store the cookies of the response, and give the connection back to the pool or close it.
  HttpClientResult executeAttempt(const HttpRequest& req, ActiveConnection& conn,
                                  internal::CookieSiteContext siteContext, AttemptOutcome& outcome);

  // --- Built-in response cache (see HttpClientConfig::cache) ---
  // Whether `req` is eligible for caching (cache enabled and its method is in cache.methods).
  [[nodiscard]] bool cacheEligible(const HttpRequest& req) const noexcept;

  // Build the cache key (method + url + headers + body + cookies of the jar) into the reusable _cacheKeyScratch buffer
  // and return a view of it. Requests fully stored in _data return that buffer directly, avoiding a copy: a redirect
  // rewriting the request copies it then (see requestUncached()). A file body whose descriptor cannot be statted has
  // no usable key, so caching is bypassed. The view stays valid until the next buildCacheKey call.
  std::string_view buildCacheKey(const HttpRequest& req);

  // Return the cached response for `key` if present and still fresh, else nullptr (a miss or a stale entry).
  // Amortized periodic pruning of expired entries happens here.
  const HttpResponse* cacheLookupFresh(std::string_view key);

  // Store (a deep copy of) `resp` under `key`, refreshing an existing entry or inserting a new one; enforces
  // the cache.maxEntries bound (prune expired, then evict the least-recently-refreshed entry).
  void cacheStore(std::string_view key, HttpResponse resp);

  enum class EjectType : uint8_t { AtLeastOne, OnlyExpired };

  // Erase every cache entry at least refreshPeriod old.
  void pruneExpiredCache(SteadyClock::time_point now, EjectType ejectType);

  // Acquire a connection for the origin to a server of `minAddressSpace` or of a more public one: reuse an idle pooled
  // one or establish a fresh one.
  std::expected<ActiveConnection, HttpClientErrc> acquireConnection(const HttpRequest& req,
                                                                    AddressSpace minAddressSpace);

  // Establish a fresh connection for `req` to an address of `minAddressSpace` or of a more public one (see
  // PageRequestContext::addressSpace).
  std::expected<ActiveConnection, HttpClientErrc> connectNew(const HttpRequest& req, AddressSpace minAddressSpace);

  // Copies the host of `req` into the request scratch buffer, followed by a null terminator (out of the returned span):
  // the resolver and OpenSSL need one, that cannot be written in a request that the caller keeps. Valid until the next
  // use of the buffer.
  std::span<char> hostInScratch(const HttpRequest& req);

  // Whether a forward proxy is configured (see HttpClientConfig::withProxy). When true, connectNew connects
  // to the proxy and, for an https or h2c origin, opens a CONNECT tunnel (before the TLS handshake for https).
  [[nodiscard]] bool usesProxy() const noexcept { return !_proxyHost.empty(); }

  // Open an HTTP CONNECT tunnel to `url`'s origin through the configured proxy, on the already-connected raw
  // socket `fd` (wrapped by the throwaway plain `transport`). Drives the request/response on the event loop
  // up to `deadline`; returns an empty result once the proxy answers 2xx, or an HttpClientErrc otherwise. On success,
  // _responseBuffer holds the bytes received after the response of the proxy.
  HttpClientErrc establishProxyTunnel(Transport& transport, NativeHandle fd, const HttpRequest& req);

  void releaseConnection(const HttpRequest& req, ActiveConnection&& conn);

  // Drop the idle pooled connections older than keepAliveTimeout (none when it is max()) of every origin, erase the
  // pool entries left empty, and schedule the next automatic sweep. releaseConnection runs it at most once per
  // keepAliveTimeout, so idle connections to origins that are no longer requested do not stay open forever.
  void sweepIdleConnections(SteadyClock::time_point now) noexcept;

  // Drive the TLS handshake to completion (the TCP connect is already established by connectNew), then
  // resolve the negotiated application protocol (ALPN for https; HTTP/1.1 otherwise) into conn.protocol.
  HttpClientErrc finishConnect(ActiveConnection& conn, bool isTls, SteadyClock::time_point deadline);

  // Drive the TLS handshake of a fresh connection to completion (nothing for a plain transport).
  HttpClientErrc finishTlsHandshake(ActiveConnection& conn, SteadyClock::time_point deadline);

  // Create conn.proto for conn.protocol if it is not already present (fresh connection, unless connectNew() created it
  // for an h2c tunnel). Returns
  // HttpClientErrc::protocolUnsupported when the negotiated protocol has no engine in this build
  // (ClientProtocol::Http2 without AERONET_ENABLE_HTTP2).
  HttpClientErrc ensureProtocolHandler(ActiveConnection& conn) const;

#ifdef AERONET_ENABLE_OPENSSL
  // Lazily build (once) and return the shared OpenSSL client context. Deferred to the first https request
  // so a plain-http client never allocates an SSL_CTX and a bad TLS configuration surfaces as an
  // HttpClientException here (at first-request time), not at client construction. Reused across connections.
  internal::HttpClientTlsContext& tlsContext();
#endif

  // --- Resources protocol engines borrow (see client-connection.hpp) ---
  // internal::ClientConnection (and the HTTP/2 engine it owns) read these (private) accessors during an
  // exchange, so they are friends.
  friend class internal::ClientConnection;
  // The opening handshake of upgrade(), also driven step by step by WebSocketClient, which picks the backoff jitter of
  // its reconnections from this client.
  friend class internal::UpgradeHandshake;
  friend class WebSocketClient;
#ifdef AERONET_ENABLE_HTTP2
  friend class http2::internal::Http2ClientEngine;
#endif

  // Block (up to the deadline) until fd signals one of the interest events. Returns the signaled events (among the
  // interest ones, EventErr, EventHup and EventRdHup), 0 on timeout or poll failure.
  EventBmp waitEvents(NativeHandle fd, EventBmp interest, SteadyClock::time_point deadline);

  // Block (up to the deadline) until fd signals one of the interest events. Returns true if ready.
  bool waitIo(NativeHandle fd, EventBmp interest, SteadyClock::time_point deadline) {
    return waitEvents(fd, interest, deadline) != 0U;
  }

  // waitEvents() for the request / response exchange: also gives up after HttpClientConfig::inactivityTimeout.
  EventBmp waitExchangeEvents(NativeHandle fd, EventBmp interest, SteadyClock::time_point deadline);

  // waitIo() for the request / response exchange: also gives up after HttpClientConfig::inactivityTimeout.
  bool waitExchangeIo(NativeHandle fd, EventBmp interest, SteadyClock::time_point deadline) {
    return waitExchangeEvents(fd, interest, deadline) != 0U;
  }

  // Ensure the event loop is watching `fd` for exactly `interest`, reusing the existing registration when
  // possible. The client keeps a single fd registered at a time (the one it is currently driving): a
  // request that keeps hitting the same keep-alive connection reuses the registration untouched (no
  // epoll_ctl on the hot path), and switching to a different connection swaps it (del old + add new).
  // Returns false if the loop rejects the registration.
  bool armLoop(NativeHandle fd, EventBmp interest);

  // Drop `fd` from the event loop if it is the currently-registered one. Called right before a socket is
  // closed so the registration never outlives the fd (and the cache never matches a recycled fd number).
  void unregisterIfCurrent(NativeHandle fd) noexcept;

  // Calls unregisterIfCurrent() for the connection of an exchange left by an exception (defined in http-client.cpp).
  class UnregisterOnUnwind;

  // Close a connection we are done with: unregister its fd from the loop (if current), then reset it.
  void dropConnection(ActiveConnection& conn) noexcept;

  // Unregister every still-registered fd in `bucket` from the loop, then clear the bucket.
  void dropIdleBucket(vector<ActiveConnection>& bucket) noexcept;

  [[nodiscard]] RawChars& responseBuffer() noexcept { return _responseBuffer; }

  [[nodiscard]] RawChars& bodyBuffer() noexcept { return _reqBodyScratch; }

  // The cookies of the jar for the current exchange (cookie-pairs separated by "; "), empty when there is none or when
  // the jar is not used: the protocol engines add them to the Cookie header of the request.
  [[nodiscard]] std::string_view requestCookies() const noexcept { return _cookieJar.requestCookies(); }

  // Draw a uniform value in [0, 1) from the backoff jitter PRNG (a tiny xorshift; quality is irrelevant
  // here, only spread). Only consulted when RetryConfig::jitter > 0, so a jitter-free client is fully
  // deterministic. Defined in http-client.cpp.
  double nextJitterUnit() noexcept;

  [[nodiscard]] HttpRequest::Options makeRequestOptions() noexcept;

  [[nodiscard]] HttpRequest makeCapturedRequest(std::size_t additionalCapacity, http::Method method,
                                                std::string_view url, HttpPayload body, std::string_view contentType) {
    return {additionalCapacity,   method,          url,        _config.globalHeaders.fullStringWithLastSep(),
            makeRequestOptions(), std::move(body), contentType};
  }

  void maybeCompressBody(SentRequest& sent);

  // Make the compression state use the configuration of this client, once moved.
  void bindCompressionConfig() noexcept {
    _codec.compressionState.pCompressionConfig = &_config.requestCompression.codec;
  }

  // Delivery of the final response to the ResponseBodySink of the current request (inactive for regular requests).
  // Not moved with the client: it only holds state during a request.
  internal::ResponseStreamer _streamer;
};

}  // namespace aeronet
