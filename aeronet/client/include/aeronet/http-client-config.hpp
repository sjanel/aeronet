#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <ranges>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/client-protocol.hpp"
#include "aeronet/compression-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/decompression-config.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/retry-config.hpp"
#include "aeronet/static-concatenated-strings.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/telemetry-config.hpp"
#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/tls-config.hpp"  // reuse the server's TLSConfig::Version type for API symmetry
#endif
#ifdef AERONET_ENABLE_GLAZE
#include <glaze/forward.hpp>
#endif

namespace aeronet {

namespace internal {
// First compiled-in content coding (in aeronet's preference order) used by default when the client
// is asked to auto-compress request bodies. Resolves to Encoding::none when no codec is compiled in,
// in which case request auto-compression stays a no-op even if enabled.
constexpr Encoding DefaultRequestEncoding() {
#ifdef AERONET_ENABLE_ZSTD
  return Encoding::zstd;
#elifdef AERONET_ENABLE_BROTLI
  return Encoding::br;
#elifdef AERONET_ENABLE_ZLIB
  return Encoding::gzip;
#else
  return Encoding::none;
#endif
}
}  // namespace internal

// Configuration for HttpClient. Scalar knobs are public fields (ordered by descending size to
// minimise padding); the variable-length strings are packed into a single contiguous buffer
// (one allocation, trivially relocatable) and exposed through a small fluent method API, mirroring
// how aeronet's other config objects (e.g. TLSConfig) store their strings.
// It is an aggregate, reflected by glaze to load it from a JSON / YAML file (see client-config-loader.hpp).
class HttpClientConfig {
 public:
  using Duration = std::chrono::milliseconds;

  void validate() const;

  // Maximum time to establish a TCP connection (and, for https, complete the TLS handshake).
  Duration connectTimeout{std::chrono::seconds{10}};

  // Maximum time for a single request/response exchange once connected (excludes connect time).
  // Must be positive, Duration::max() for no deadline.
  Duration requestTimeout{std::chrono::seconds{30}};

  // Maximum time an exchange may wait for the connection to send or receive any byte.
  // Typically combined with a large requestTimeout for long downloads, so that a stalled transfer fails fast while a
  // slow but steady one completes. Must be positive, Duration::max() for no limit. Default: 60s (matches common LB /
  // proxy idle timeouts). With the default requestTimeout (30s) it is only effective once requestTimeout is raised.
  Duration inactivityTimeout{std::chrono::seconds{60}};

  // Max idle age of a pooled keep-alive connection: when older, it is dropped instead of reused (the
  // origin server may have closed it after its own keep-alive timeout, saving a doomed reuse attempt).
  // Must be positive, Duration::max() for no expiry. Mirrors HttpServerConfig::keepAliveTimeout. Default: 30s.
  Duration keepAliveTimeout{std::chrono::seconds{30}};

  // Over HTTP/1.1, maximum wait for the 100 (Continue) response of a request with 'Expect: 100-continue' and a body
  // before sending the body anyway (RFC 9110 §10.1.1). A final response received meanwhile answers the request without
  // its body being sent. Must be >= 0: 0 sends the body right after the head, Duration::max() waits until
  // requestTimeout. Default: 1s.
  Duration expectContinueTimeout{std::chrono::seconds{1}};

  // Hard cap on the total response size (headers + decoded body) accepted before aborting.
  // For HTTP/1.1, all the bytes of the response (including headers and body) count towards this limit.
  // For HTTP/2, all header bytes (including pseudo-headers) and the decoded body count towards this limit.
  // A body delivered to a ResponseBodySink as it arrives is not counted: the limit then only bounds the head.
  // Must be > 0.
  std::size_t maxResponseBytes{64UL * 1024UL * 1024UL};

  // Maximum number of automatic redirections performed.
  uint32_t maxRedirects{5};

  // Maximum idle connections retained per origin in the pool.
  uint32_t maxIdleConnectionsPerHost{8};

  // Minimum number of bytes read by the client per syscall and event.
  uint32_t minReadChunkBytes{16384};

  // Will add all the headers defined here in all client requests, if not explicitly set by the user for a given
  // response. Defaults to a list of one entry "user-agent: aeronet".
  // Each added header MUST have their key and value separated by (exactly one) aeronet::http::HeaderSep.
  // The maximum number of global headers is kMaxGlobalHeaders.
  ConcatenatedHeaders globalHeaders{{"user-agent: aeronet"}};

  // Transparent retry + exponential-backoff policy (subsumes the previous `maxRetries` knob). The default
  // (`retry.maxAttempts == 1`) keeps the historical behaviour: the always-safe pre-send stale-pool retry
  // stays on, while no extra backoff retries happen. See RetryConfig for the full semantics.
  RetryConfig retry;

  // HTTP/2 SETTINGS / limits used by the native HTTP/2 engine, mirroring HttpServerConfig::http2 (the
  // server-only knobs -- enableH2c, enableH2cUpgrade -- and the deprecated enablePush are ignored here).
  // Only consulted when a connection actually speaks HTTP/2 (see `httpVersion`) and requires a build with
  // AERONET_ENABLE_HTTP2.
  Http2Config http2;

  // --- Built-in response cache for safe / idempotent requests ---
  //
  // A simple in-process TTL cache: while a cached response is
  // younger than `refreshPeriod`, a repeated eligible request is served straight from memory with no network
  // round trip; once older, the next request refetches and refreshes the entry. It is a pure time-based
  // cache and deliberately does NOT interpret HTTP cache-control semantics (`Cache-Control`, `ETag`,
  // `Vary`, `Age`, ...): the refresh period is authoritative. Entries are keyed by request method + URL +
  // request headers + body, so requests that differ in any of those (e.g. a different `Authorization`) never
  // share an entry. File bodies are identified without reading their contents, using the byte range, and
  // current descriptor metadata. Only successful (2xx) responses are stored, and only for methods in `methods` (default
  // GET + HEAD). Disabled by default (`maxEntries == 0`); enable it with withCache(), or by setting maxEntries. The
  // cache lives in the HttpClient and shares its single-threaded assumption.
  struct RequestCache {
    static constexpr Duration kDefaultRefreshPeriod = std::chrono::minutes{1};
    static constexpr std::uint32_t kDefaultMaxEntries = 1024;

    // Whether the cache is active. A cache of 0 entries stores nothing: off (opt-in).
    [[nodiscard]] bool enabled() const noexcept { return maxEntries != 0; }

    // Time-to-live of a cached response: an entry at least this old is refetched on the next request. Must be
    // positive; Duration::max() never expires an entry.
    Duration refreshPeriod{kDefaultRefreshPeriod};

    // Hard cap on the number of cached entries (memory guard). When inserting into a full cache, expired
    // entries are pruned first, then -- if still full -- the least-recently-refreshed entry is evicted. 0 (the
    // default) disables the cache.
    std::uint32_t maxEntries{0};

    // Maximum size of a cached request in bytes (default: 16 MiB)
    // Will only consider requests for caching whose total size (headers + body in memory, excluding file payloads)
    // does not exceed this limit.
    std::uint32_t maxRequestSize{1U << 24U};

    // Request methods eligible for caching. Must be a subset of the safe methods (GET / HEAD / OPTIONS):
    // caching an unsafe or non-idempotent method's response is nonsensical and is rejected by validate().
    http::MethodBmp methods{http::Method::GET | http::Method::HEAD};
  };
  RequestCache cache;

  // --- Cookies (RFC 6265bis) ---
  //
  // Opt-in (disabled by default): the cookies set by the responses (Set-Cookie headers, those of the followed redirects
  // included) are stored in the CookieJar of the client (see HttpClient::cookieJar()), and sent back in the Cookie
  // header of the next requests whose URL they match. A Cookie header of the request (or of globalHeaders) is kept,
  // the cookies of the jar being added to it.
  struct Cookies {
    // The number of cookies that RFC 6265 §6.1 asks a user agent to hold at least.
    static constexpr std::uint32_t kDefaultMaxCookies = 3000;

    // The limit of Chrome.
    static constexpr std::uint32_t kDefaultMaxCookiesPerDomain = 180;

    // Whether the cookies are stored and sent. A zero maxCookies keeps them off (opt-in).
    [[nodiscard]] bool enabled() const noexcept { return maxCookies != 0; }

    // Maximum number of stored cookies. 0 (the default) disables the cookies.
    std::uint32_t maxCookies{0};

    // Maximum number of cookies per registrable domain (example.com for www.example.com). Must be > 0 when enabled.
    std::uint32_t maxCookiesPerDomain{kDefaultMaxCookiesPerDomain};
  };
  Cookies cookies;

  bool followRedirects{true};
  bool keepAlive{true};

  // Whether to add a `Trailer` header to every request containing trailers.
  bool addTrailerHeader{true};

  // Which HTTP version(s) the client may speak (see HttpVersionMode). Auto (the default) negotiates
  // HTTP/2 via ALPN over https when the build has HTTP/2 support and falls back to HTTP/1.1 everywhere
  // else; Http2 requires HTTP/2 (prior-knowledge h2c over plain http); Http1_1 disables HTTP/2 entirely.
  HttpVersionMode httpVersion{HttpVersionMode::Auto};

  // TCP_NODELAY (disable Nagle). A request/response client almost always wants the request flushed
  // immediately rather than batched, so Auto enables it. Mirrors HttpServerConfig::tcpNoDelay.
  // Default: Auto.
  TcpNoDelayMode tcpNoDelay{TcpNoDelayMode::Auto};
#ifdef AERONET_ENABLE_OPENSSL
  // Verify the server certificate chain and hostname for https requests.
  bool tlsVerifyPeer{true};

  // Negotiated TLS protocol bounds. minVersion defaults to TLS 1.2 (secure default, preserving the
  // client's previous hard-coded floor); an unset maxVersion lets the library pick the highest it
  // supports. Mirrors the min/max version knobs of HttpServerConfig::tls.
  TLSConfig::Version tlsMinVersion{TLSConfig::TLS_1_2};
  TLSConfig::Version tlsMaxVersion;  // unset => library default (highest supported)
#endif

  // --- Automatic response decompression (gzip / deflate / br / zstd) ---
  //
  // Reuses the very same DecompressionConfig knobs as the server's inbound request decompression
  // (size caps, ratio guards, streaming threshold, ...). When enabled (the default whenever at least
  // one codec is compiled in) the client transparently decodes a Content-Encoding'd response body and
  // replaces it with the decoded bytes. Like the server for a decoded request body, it replaces the
  // Content-Encoding header by 'x-aeronet-original-encoding' (its value, lower-cased, stacked codings as
  // received), and tells the number of body bytes received before decoding in
  // 'x-aeronet-original-encoded-length' (absent for an empty body). Disabled, the body and the
  // Content-Encoding header are left as received. In addition, unless the user provides an explicit
  // defaultAcceptEncoding, the client advertises the codecs it can decode in the Accept-Encoding request
  // header so origins know they may compress.
  DecompressionConfig decompression;

  // --- Automatic request body compression (large outbound payloads, e.g. big POST/PUT) ---
  //
  // Opt-in (disabled by default): not every origin understands a Content-Encoding'd request body, so
  // enabling this is the caller's explicit choice. When enabled, an outbound body whose size is at
  // least `codec.minBytes` is compressed with `encoding` (adding a Content-Encoding header and an
  // updated Content-Length) provided the result satisfies `codec.maxCompressRatio`; otherwise the body
  // is sent verbatim. The body is never compressed when the request already carries a Content-Encoding
  // or Transfer-Encoding header.
  struct RequestCompression {
    // Request body compression is active iff a (non-identity) codec is selected.
    [[nodiscard]] bool enabled() const noexcept { return encoding != Encoding::none; }

    // Codec used for outbound bodies. Encoding::none (the default) disables request body compression;
    // any other value selects that codec and must be compiled in (otherwise HttpClient construction
    // throws). There is no separate on/off flag: the encoding is the single source of truth.
    Encoding encoding{Encoding::none};
    // Per-algorithm levels and the `minBytes` / `maxCompressRatio` thresholds, mirroring the server's
    // CompressionConfig so the two ends share one mental model (and one set of bricks).
    CompressionConfig codec;
  };
  RequestCompression requestCompression;

  // For requests with captured bodies smaller than this threshold, HttpRequest will concatenate the captured body
  // contents with the head in the same buffer. This can be efficient for small
  // bodies because it improves cache locality. Only used in HTTP/1.1.
  // Larger bodies will be kept separate. Default: 1 KiB.
  std::size_t minCapturedBodySize{1024UL};

  // Telemetry configuration (OpenTelemetry tracing + DogStatsD metrics)
  TelemetryConfig telemetry;

  HttpClientConfig& addGlobalHeader(const http::HeaderView& header) {
    globalHeaders.appendAsHttp1Header(header.name, header.value);
    return *this;
  }

  // Replace the global request headers list with the headers of any range whose elements convert to
  // http::HeaderView (http::Header, http::HeaderView, ...), without intermediate copy.
  template <std::ranges::input_range R = std::initializer_list<http::HeaderView>>
    requires std::convertible_to<std::ranges::range_reference_t<R>, http::HeaderView>
  HttpClientConfig& withGlobalHeaders(R&& headers) {
    globalHeaders.clear();
    for (auto&& header : headers) {
      http::HeaderView headerView(header);
      globalHeaders.appendAsHttp1Header(headerView.name, headerView.value);
    }
    return *this;
  }

  // Replace the global request headers list with the headers of the iterator range [first, last).
  template <class InputIt>
  HttpClientConfig& withGlobalHeaders(InputIt first, InputIt last) {
    return withGlobalHeaders(std::ranges::subrange(first, last));
  }

  // Default Accept-Encoding advertised when the request does not set one. When left empty and response
  // decompression is enabled, the client auto-advertises the codecs it can actually decode; set this to
  // override that (e.g. "identity" to opt out, or a curated list). Responses are still auto-decoded when
  // `decompression.enable` is set, regardless of what was advertised.
  [[nodiscard]] std::string_view defaultAcceptEncoding() const { return _strings[kAcceptEncoding]; }

  HttpClientConfig& withDefaultAcceptEncoding(std::string_view acceptEncoding) {
    _strings.set(kAcceptEncoding, acceptEncoding);
    return *this;
  }

  // Enable/disable automatic response decompression (see `decompression`).
  HttpClientConfig& withDecompression(bool enable = true) {
    decompression.enable = enable;
    return *this;
  }

  // Enable automatic request body compression with the default compiled-in codec (or disable it).
  HttpClientConfig& withRequestCompression(bool enable = true) {
    requestCompression.encoding = enable ? internal::DefaultRequestEncoding() : Encoding::none;
    return *this;
  }
  // Select the codec for automatic request body compression (Encoding::none disables it).
  HttpClientConfig& withRequestCompression(Encoding encoding) {
    requestCompression.encoding = encoding;
    return *this;
  }

  // Threshold below which an outbound body is folded into the head buffer for a single contiguous write.
  HttpClientConfig& withMinCapturedBodySize(std::size_t minBytes) {
    minCapturedBodySize = minBytes;
    return *this;
  }

  // Set TCP_NODELAY mode for new connections. Default: Auto (enabled for this request/response client).
  HttpClientConfig& withTcpNoDelayMode(TcpNoDelayMode mode) {
    tcpNoDelay = mode;
    return *this;
  }

  // Convenience: enable/disable TCP_NODELAY explicitly.
  HttpClientConfig& withTcpNoDelay(bool on = true) {
    tcpNoDelay = on ? TcpNoDelayMode::Enabled : TcpNoDelayMode::Disabled;
    return *this;
  }

  // Set the max idle age of pooled keep-alive connections (Duration::max() for no expiry).
  HttpClientConfig& withKeepAliveTimeout(Duration timeout) {
    keepAliveTimeout = timeout;
    return *this;
  }

  // Set the transparent retry + backoff policy.
  HttpClientConfig& withRetry(RetryConfig retryConfig) {
    retry = std::move(retryConfig);
    return *this;
  }

  // Enable the built-in response cache with its TTL and its maximum number of entries (see `cache`).
  // withCacheMaxEntries(0) disables it.
  HttpClientConfig& withCache(Duration refreshPeriod = RequestCache::kDefaultRefreshPeriod,
                              std::uint32_t maxEntries = RequestCache::kDefaultMaxEntries) {
    cache.refreshPeriod = refreshPeriod;
    cache.maxEntries = maxEntries;
    return *this;
  }

  // Set the maximum number of cached responses retained before eviction (see `cache.maxEntries`). 0 disables the cache.
  HttpClientConfig& withCacheMaxEntries(std::uint32_t maxEntries) {
    cache.maxEntries = maxEntries;
    return *this;
  }

  // Restrict which request methods are eligible for caching (subset of GET / HEAD / OPTIONS). Pass a single
  // method or an OR-combination (e.g. http::Method::GET | http::Method::HEAD).
  HttpClientConfig& withCacheMethods(http::MethodBmp methods) {
    cache.methods = methods;
    return *this;
  }
  HttpClientConfig& withCacheMethods(http::Method method) {
    cache.methods = static_cast<http::MethodBmp>(method);
    return *this;
  }

  HttpClientConfig& withCacheMaxRequestSize(std::uint32_t maxRequestSize) {
    cache.maxRequestSize = maxRequestSize;
    return *this;
  }

  // Store at most 'maxCookies' cookies set by the responses, sent back with the next requests (see `cookies`). 0
  // disables the cookies.
  HttpClientConfig& withCookies(std::uint32_t maxCookies = Cookies::kDefaultMaxCookies) {
    cookies.maxCookies = maxCookies;
    return *this;
  }

  // Deleted: withCookies(true) would store a single cookie. Use withCookies() to enable, withCookies(0) to disable.
  template <std::same_as<bool> Bool>
  HttpClientConfig& withCookies(Bool) = delete;

  // Select which HTTP version(s) the client may speak (Auto / Http1_1 / Http2).
  HttpClientConfig& withHttpVersion(HttpVersionMode mode) {
    httpVersion = mode;
    return *this;
  }

  // Set the HTTP/2 SETTINGS / limits used by the native HTTP/2 engine.
  HttpClientConfig& withHttp2Config(Http2Config http2Config) {
    http2 = http2Config;
    return *this;
  }

  // --- Forward proxy (HTTP CONNECT tunnelling) ---
  //
  // Route every request through an HTTP forward proxy given as an absolute URL ("http://host:port"; a bare
  // "host[:port]" is also accepted and assumed to be http, defaulting to port 80). For an https origin the
  // client opens a tunnel to the origin with an HTTP CONNECT request to the proxy, then performs the origin
  // TLS handshake through it; for a plain http origin the request is sent to the proxy in absolute-form
  // ("GET http://origin/path HTTP/1.1"), unless it speaks h2c (HttpVersionMode::Http2), which goes through a CONNECT
  // tunnel too. Only cleartext (http) proxies are supported -- HttpClient
  // construction throws HttpClientException for an https proxy URL or a malformed one. Empty disables it.
  [[nodiscard]] bool hasProxy() const { return !_strings[kProxyUrl].empty(); }
  [[nodiscard]] std::string_view proxyUrl() const { return _strings[kProxyUrl]; }
  HttpClientConfig& withProxy(std::string_view proxyUrl) {
    _strings.set(kProxyUrl, proxyUrl);
    return *this;
  }

  // Optional CA bundle used to verify the origin TLS handshake when the proxy intercepts (re-signs) it --
  // e.g. a debugging proxy such as mitmproxy that presents certificates signed by its own CA. When set it
  // overrides the default trust store / tlsCaFile for proxied https requests. Empty keeps the normal TLS
  // trust settings. Only meaningful for https origins in an OpenSSL build (ignored otherwise).
  [[nodiscard]] std::string_view proxyCaFile() const { return _strings[kProxyCaFile]; }
  [[nodiscard]] const char* proxyCaFileCStr() const { return _strings.c_str(kProxyCaFile); }
  HttpClientConfig& withProxy(std::string_view proxyUrl, std::string_view caFile) {
    _strings.set(kProxyUrl, proxyUrl);
    _strings.set(kProxyCaFile, caFile);
    return *this;
  }

#ifdef AERONET_ENABLE_OPENSSL
  // Optional CA bundle file / directory. When both empty, the system trust store is used: OpenSSL's own
  // default paths (honouring the SSL_CERT_FILE / SSL_CERT_DIR environment variables) plus, when neither
  // env var is set, any well-known system CA location that exists (e.g. /etc/ssl/certs/ca-certificates.crt)
  // - so verification works out of the box on minimal images whose OpenSSL default directory is absent.
  [[nodiscard]] std::string_view tlsCaFile() const { return _strings[kCaFile]; }
  [[nodiscard]] const char* tlsCaFileCStr() const { return _strings.c_str(kCaFile); }
  HttpClientConfig& withTlsCaFile(std::string_view caFile) {
    _strings.set(kCaFile, caFile);
    return *this;
  }

  [[nodiscard]] std::string_view tlsCaPath() const { return _strings[kCaPath]; }
  [[nodiscard]] const char* tlsCaPathCStr() const { return _strings.c_str(kCaPath); }
  HttpClientConfig& withTlsCaPath(std::string_view caPath) {
    _strings.set(kCaPath, caPath);
    return *this;
  }

  // Set minimum / maximum negotiated TLS version (e.g. TLSConfig::TLS_1_3).
  HttpClientConfig& withTlsMinVersion(TLSConfig::Version version) {
    tlsMinVersion = version;
    return *this;
  }
  HttpClientConfig& withTlsMaxVersion(TLSConfig::Version version) {
    tlsMaxVersion = version;
    return *this;
  }

  // Optional OpenSSL cipher list (TLS 1.2 and below). Empty leaves the library default.
  [[nodiscard]] std::string_view tlsCipherList() const { return _strings[kCipherList]; }
  [[nodiscard]] const char* tlsCipherListCStr() const { return _strings.c_str(kCipherList); }
  HttpClientConfig& withTlsCipherList(std::string_view cipherList) {
    _strings.set(kCipherList, cipherList);
    return *this;
  }

  // Client certificate + key for mutual TLS (mTLS), provided as file paths. Both empty disables mTLS.
  [[nodiscard]] std::string_view tlsClientCertFile() const { return _strings[kClientCertFile]; }
  [[nodiscard]] const char* tlsClientCertFileCStr() const { return _strings.c_str(kClientCertFile); }
  [[nodiscard]] std::string_view tlsClientKeyFile() const { return _strings[kClientKeyFile]; }
  [[nodiscard]] const char* tlsClientKeyFileCStr() const { return _strings.c_str(kClientKeyFile); }
  HttpClientConfig& withTlsClientCertKeyFile(std::string_view certFile, std::string_view keyFile) {
    _strings.set(kClientCertFile, certFile);
    _strings.set(kClientKeyFile, keyFile);
    return *this;
  }

  // Client certificate + key for mutual TLS, provided as in-memory PEM. Both empty disables mTLS.
  [[nodiscard]] std::string_view tlsClientCertPem() const { return _strings[kClientCertPem]; }
  [[nodiscard]] std::string_view tlsClientKeyPem() const { return _strings[kClientKeyPem]; }
  HttpClientConfig& withTlsClientCertKeyMemory(std::string_view certPem, std::string_view keyPem) {
    _strings.set(kClientCertPem, certPem);
    _strings.set(kClientKeyPem, keyPem);
    return *this;
  }
#endif

 private:
#ifdef AERONET_ENABLE_GLAZE
  // Sets the strings that have no setter of their own (they are set by pairs).
  friend struct glz::meta<HttpClientConfig>;
#endif

  enum : uint8_t {
    kAcceptEncoding,
    kProxyUrl,
    kProxyCaFile,
#ifdef AERONET_ENABLE_OPENSSL
    kCaFile,
    kCaPath,
    kCipherList,
    kClientCertFile,
    kClientKeyFile,
    kClientCertPem,
    kClientKeyPem,
#endif
    kNbStrings,
  };

 public:
  // Internal storage of the strings, read and written through the methods above. Public only so that
  // HttpClientConfig stays an aggregate, whose members glaze reflects (see glaze-internal-members.hpp).
  // [acceptEncoding, proxyUrl, proxyCaFile, caFile, caPath, cipherList, clientCertFile, clientKeyFile, clientCertPem,
  //  clientKeyPem] (the TLS ones only with OpenSSL)
  // Secure: holds the private key of the client certificate, and the proxy URL may hold credentials.
  StaticConcatenatedStrings<kNbStrings, uint32_t, true> _strings;
};

}  // namespace aeronet
