#include "aeronet/http-client.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/adaptive-poll-timeout.hpp"
#include "aeronet/address-space.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/client-connection.hpp"
#include "aeronet/client-protocol.hpp"
#include "aeronet/connection.hpp"
#include "aeronet/cookie-jar.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client-exception.hpp"
#include "aeronet/http-codec-result.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/response-streamer.hpp"
#include "aeronet/internal/url-parsed-result.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/memory-utils.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/response-body-sink.hpp"
#include "aeronet/retry-config.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/supported-accept-encoding.hpp"
#include "aeronet/tcp-connector.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/upgraded-connection.hpp"
#include "aeronet/vector.hpp"
#include "proxy-tunnel.hpp"
#include "transport-io.hpp"
#include "upgrade-handshake.hpp"
#include "url-parse.hpp"

#ifdef AERONET_LINUX
#include "aeronet/sigpipe-blocker.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include <openssl/ssl.h>

#include "aeronet/http-client-tls-context.hpp"
#include "aeronet/tls-transport.hpp"
#endif

namespace aeronet {

namespace internal {

// The state of the redirect chain of a request for the cookies: whether it reached another site, or another origin,
// than that of the document of a subresource (see PageRequestContext), or than the first URL of a navigation.
struct CookieChain {
  // The cookies that the next exchange of 'req' sends and stores.
  [[nodiscard]] CookieSiteContext context(const HttpRequest& req) const noexcept {
    if (credentials == RequestCredentials::Omit || (credentials == RequestCredentials::SameOrigin && crossOrigin)) {
      return CookieSiteContext::Omitted;
    }
    if (!crossSite) {
      return CookieSiteContext::SameSite;
    }
    if (subresource) {
      return CookieSiteContext::CrossSiteSubresource;
    }
    return http::IsSafe(req.method()) ? CookieSiteContext::CrossSiteSafe : CookieSiteContext::CrossSiteUnsafe;
  }

  RequestCredentials credentials{RequestCredentials::Include};
  bool subresource{false};
  bool crossSite{false};
  bool crossOrigin{false};
};

}  // namespace internal

namespace {

// Fixed, short poll interval so the synchronous driver re-checks its deadlines promptly, unless a timeout is
// really small, in which case it will be based on it clamped to a minimum of 1ms.
PollTimeoutPolicy CreatePollTimeoutPolicy(const HttpClientConfig& config) {
  PollTimeoutPolicy policy;
  auto smallestDeadline = std::min({config.connectTimeout, config.requestTimeout, config.inactivityTimeout});

  // A few checks against the deadline before it expires, capped so typical (multi-second) timeouts still
  // get the old 25ms granularity, floored so a pathologically tight timeout can't cause a busy-spin at 0ms.
  policy.baseTimeout = std::clamp(smallestDeadline / 4, std::chrono::milliseconds{1}, std::chrono::milliseconds{25});
  policy.minFactor = 1.0F;
  policy.maxFactor = 1.0F;
  return policy;
}

void FinalizeConfig(HttpClientConfig& config) {
  // Bake the resolved default Accept-Encoding into the per-request global headers so every request the
  // client builds advertises it (a per-request Accept-Encoding header still overrides it, since header()
  // replaces the first occurrence). An explicit defaultAcceptEncoding() wins; otherwise, when response
  // decompression is enabled, advertise exactly what this build can decode so origins know they may compress
  // (and the response is transparently decoded). Nothing is injected when neither applies.
  std::string_view acceptEncoding = config.defaultAcceptEncoding();
  if (acceptEncoding.empty() && config.decompression.enable) {
    acceptEncoding = internal::kSupportedAcceptEncoding;
  }
  if (!acceptEncoding.empty() && std::ranges::none_of(config.globalHeaders, [](std::string_view part) {
        const auto colon = part.find(':');
        assert(colon != std::string_view::npos);  // validated in config.validate() above
        return part.substr(0, colon) == http::AcceptEncoding;
      })) {
    config.globalHeaders.appendAsHttp1Header(http::AcceptEncoding, acceptEncoding);
  }
}

internal::UrlParseResult FinalizeProxyUrl(HttpClientConfig& config) {
  // throws here deterministically rather than failing every request. Only cleartext (http) proxies are
  // supported. _proxyHost keeps a spare trailing byte for ConnectTCP's transient null-termination.
  internal::UrlParseResult res;
  std::string_view proxyUrl = config.proxyUrl();
  if (!proxyUrl.empty()) {
    const auto schemeEnd = proxyUrl.find("://");
    std::string_view scheme = (schemeEnd == std::string_view::npos) ? "http" : proxyUrl.substr(0, schemeEnd);
    if (!CaseInsensitiveEqual(scheme, "http")) {
      throw HttpClientException("Only cleartext (http) forward proxies are supported");
    }
    if (schemeEnd != std::string_view::npos) {
      proxyUrl = proxyUrl.substr(schemeEnd + 3);
    }

    internal::ParseAuthority(proxyUrl, res);
    if (res.host.empty()) {
      // Without it, the requests would go to their origins, in the absolute-form meant for the proxy.
      throw HttpClientException("Invalid forward proxy URL");
    }
  }
  return res;
}

// Whether the plain http requests speak HTTP/2 with prior knowledge (h2c, RFC 9113 §3.4). A forward proxy relays
// HTTP/1.1 requests, not the frames of an HTTP/2 connection: these reach their origin through a CONNECT tunnel, as the
// https ones, in origin-form.
bool CleartextSpeaksHttp2([[maybe_unused]] const HttpClientConfig& config) noexcept {
#ifdef AERONET_ENABLE_HTTP2
  return config.httpVersion == HttpVersionMode::Http2;
#else
  return false;
#endif
}

// The cookie chain of the first exchange of 'req', made in the context 'pPage' (null for a navigation), after the
// redirects of a continued chain.
internal::CookieChain FirstCookieChain(const HttpRequest& req, const PageRequestContext* pPage) {
  internal::CookieChain chain;
  if (pPage == nullptr) {
    return chain;
  }
  chain.credentials = pPage->credentials;
  chain.crossSite = pPage->crossSiteChain;
  chain.crossOrigin = pPage->crossOriginChain || pPage->crossSiteChain;
  if (!pPage->documentUrl.empty()) {
    const internal::UrlParseResult document = internal::ParseUrl(pPage->documentUrl);
    chain.subresource = true;
    chain.crossSite =
        chain.crossSite || document.isTls != req.isTlsRequest() || !CaseInsensitiveEqual(document.host, req.host());
    chain.crossOrigin = chain.crossOrigin || chain.crossSite || document.port != req.port();
  }
  return chain;
}

// Flushes a telemetry context when destroyed.
class FlushTelemetryOnExit {
 public:
  explicit FlushTelemetryOnExit(const tracing::TelemetryContext& telemetry) noexcept : _telemetry(telemetry) {}

  FlushTelemetryOnExit(const FlushTelemetryOnExit&) = delete;
  FlushTelemetryOnExit(FlushTelemetryOnExit&&) = delete;
  FlushTelemetryOnExit& operator=(const FlushTelemetryOnExit&) = delete;
  FlushTelemetryOnExit& operator=(FlushTelemetryOnExit&&) = delete;

  ~FlushTelemetryOnExit() { _telemetry.flush(); }

 private:
  const tracing::TelemetryContext& _telemetry;
};

}  // namespace

internal::HttpClientMembers::HttpClientMembers(HttpClientConfig config)
    : _config(std::move(config)),
      _loop(CreatePollTimeoutPolicy(_config)),
      _codec(_config.requestCompression.codec),
      _telemetry(_config.telemetry) {}

HttpClient::HttpClient() : HttpClientMembers(HttpClientConfig{}) {
#ifndef NDEBUG
  _config.validate();  // default constructed HttpClientConfig should never throw on validate.
#endif
  FinalizeConfig(_config);

  const auto proxyRes = FinalizeProxyUrl(_config);
  _proxyHost = proxyRes.host;
  _proxyPort = proxyRes.port;
}

HttpClient::HttpClient(HttpClientConfig config) : HttpClientMembers(std::move(config)) {
  // Fail fast on inconsistent configuration (mirrors the server's validate-on-construct policy): timeouts,
  // HTTP version selection (Http2 requires a build with AERONET_ENABLE_HTTP2) and HTTP/2 settings.
  _config.validate();

  if (_config.cookies.enabled()) {
    _cookieJar = CookieJar(_config.cookies.maxCookies, _config.cookies.maxCookiesPerDomain);
  }

  FinalizeConfig(_config);

  const auto proxyRes = FinalizeProxyUrl(_config);
  _proxyHost = proxyRes.host;
  _proxyPort = proxyRes.port;
}

HttpClient::HttpClient(HttpClient&& rhs) noexcept : HttpClientMembers(std::move(rhs)) { bindCompressionConfig(); }

HttpClient::HttpClient(const HttpClient& rhs) : HttpClient(rhs._config) {}

HttpClient& HttpClient::operator=(HttpClient&& rhs) noexcept {
  if (&rhs != this) [[likely]] {
    HttpClientMembers::operator=(std::move(rhs));
    bindCompressionConfig();
  }
  return *this;
}

HttpClient& HttpClient::operator=(const HttpClient& rhs) {
  if (&rhs != this) [[likely]] {
    *this = HttpClient(rhs._config);
  }
  return *this;
}

HttpClient::~HttpClient() = default;

class HttpClient::SentRequest {
 public:
  // A request changed in place.
  explicit SentRequest(HttpRequest& req) noexcept : _pSent(&req), _pChangeable(&req) {}

  // A request that the caller keeps unchanged.
  explicit SentRequest(const HttpRequest& req) noexcept : _pSent(&req) {}

  SentRequest(const SentRequest&) = delete;
  SentRequest(SentRequest&&) = delete;
  SentRequest& operator=(const SentRequest&) = delete;
  SentRequest& operator=(SentRequest&&) = delete;

  ~SentRequest() = default;

  // The request to send, valid until the next call of toChange().
  [[nodiscard]] const HttpRequest& get() const noexcept { return *_pSent; }

  // The request to send, to be changed: from the first call, a copy of the one that the caller keeps.
  [[nodiscard]] HttpRequest& toChange() {
    if (_pChangeable == nullptr) {
      _copy = *_pSent;
      _pChangeable = &_copy;
      _pSent = &_copy;
    }
    return *_pChangeable;
  }

 private:
  const HttpRequest* _pSent;
  HttpRequest* _pChangeable{nullptr};  // same as _pSent, null while it is the one that the caller keeps
  HttpRequest _copy{HttpRequest::Check::No};
};

HttpClientResult HttpClient::requestKept(const HttpRequest& req, ResponseBodySink* sink) {
  SentRequest sent(req);
#ifdef AERONET_WINDOWS
  if (req.hasBodyFile()) {
    // Reading a file moves its position there, which the threads sending this request would share: the file of a copy
    // has its own.
    sent.toChange();
  }
#endif
  return requestProcess(sent, sink, nullptr);
}

HttpClientResult HttpClient::requestInPlace(HttpRequest& req, ResponseBodySink* sink, const PageRequestContext* pPage) {
  SentRequest sent(req);
  return requestProcess(sent, sink, pPage);
}

HttpClientResult HttpClient::requestProcess(SentRequest& sent, ResponseBodySink* sink,
                                            const PageRequestContext* pPage) {
  // The client has no periodic tick: the counters of a request are exported when it ends.
  const FlushTelemetryOnExit flushTelemetryOnExit(_telemetry);

  maybeCompressBody(sent);

  // Reset at every request, so that a request interrupted by an exception leaves no sink behind.
  _streamer.beginRequest(sink, _config, _codec);
  if (sink != nullptr) {
    HttpClientResult result = requestUncached(sent);
    // A final response received whole (bodyless, or not streamed) is given to the sink now.
    if (result && !_streamer.headDelivered()) {
      if (const HttpClientErrc err = _streamer.deliverBuffered(*result); err != HttpClientErrc::noError) {
        return std::unexpected(err);
      }
    }
    return result;
  }

  if (pPage != nullptr) {
    // A cached response does not tell the URL it came from, nor the cookies of the page context it was received in.
    return requestUncached(sent, nullptr, pPage);
  }

  const HttpRequest& req = sent.get();
  const bool isCacheEligible = cacheEligible(req);

  std::string_view cacheKey;
  if (isCacheEligible) {
    if (_config.cookies.enabled()) {
      // The cookies sent with the request distinguish its response, like its headers do. A cached response sends none:
      // they are not marked as sent.
      _cookieJar.prepareCacheKeyCookies(req, SysClock::now());
    }
    cacheKey = buildCacheKey(req);
    const HttpResponse* pCachedHttpResponse = cacheLookupFresh(cacheKey);
    if (pCachedHttpResponse != nullptr) {
      return HttpResponse(*pCachedHttpResponse);
    }
  }

  HttpClientResult result = requestUncached(sent, isCacheEligible ? &cacheKey : nullptr);
  // Cache only genuine 2xx responses; transport errors and non-success statuses are never stored.
  // Both HTTP/1.1 (Http1ResponseParser::decideFraming(), gated on _statusCode >= 200) and HTTP/2 (interim HEADERS are
  // consumed before a final response completes the exchange) guarantee a completed exchange never surfaces status() <
  // 200 here; asserted rather than left as a permanently-uncovered branch.
  assert(!result || result->status() >= 200);
  if (isCacheEligible && result && result->status() < 300) {
    cacheStore(cacheKey, HttpResponse(*result));
  }

  return result;
}

bool HttpClient::armLoop(NativeHandle fd, EventBmp interest) {
  if (_loopFd == fd) {
    // Same connection as the last wait: reuse the registration, re-arming only if the interest changed (the common
    // response-read path keeps EventIn, so this is a no-op - no syscall).
    if (_loopInterest == interest) {
      return true;
    }
    if (!_loop.mod(EventLoop::EventFd{fd, interest})) {
      return false;
    }
    _loopInterest = interest;
    return true;
  }
  // Switching to a different fd: drop the previous registration (a connection was pooled or closed) and register this
  // one. Only ever one fd is watched at a time, so the poll loop never sees a foreign fd.
  if (_loopFd != kInvalidHandle) {
    _loop.del(_loopFd);
  }
  if (!_loop.add(EventLoop::EventFd{fd, interest})) {
    _loopFd = kInvalidHandle;
    _loopInterest = 0;
    return false;
  }
  _loopFd = fd;
  _loopInterest = interest;
  return true;
}

void HttpClient::unregisterIfCurrent(NativeHandle fd) noexcept {
  if (fd == _loopFd) {
    _loop.del(_loopFd);
    _loopFd = kInvalidHandle;
    _loopInterest = 0;
  }
}

void HttpClient::dropConnection(ActiveConnection& conn) noexcept {
  // Only ever called on a live connection: freshly connected, or just popped from the idle pool.
  assert(static_cast<bool>(conn.cnx));
  unregisterIfCurrent(conn.cnx.fd());
  conn.reset();
}

void HttpClient::dropIdleBucket(vector<ActiveConnection>& bucket) noexcept {
  for (ActiveConnection& conn : bucket) {
    // Pooled entries are always live: releaseConnection never stores an invalid connection.
    assert(static_cast<bool>(conn.cnx));
    unregisterIfCurrent(conn.cnx.fd());
  }
  bucket.clear();
}

void HttpClient::clearIdleConnections() {
  for (auto& [key, bucket] : _idle) {
    dropIdleBucket(bucket);
  }
  _idle.clear();
}

void HttpClient::sweepIdleConnections(SteadyClock::time_point now) noexcept {
  const auto timeout = _config.keepAliveTimeout;
  for (auto it = _idle.begin(); it != _idle.end();) {
    auto& bucket = it->second;
    // Buckets are LIFO: idleSince grows from front (oldest) to back (freshest), so the expired connections (same
    // criterion as acquireConnection) form a prefix.
    const auto firstLive = std::ranges::find_if(
        bucket, [now, timeout](const ActiveConnection& conn) { return now <= DeadlineAfter(conn.idleSince, timeout); });
    for (auto connIt = bucket.begin(); connIt != firstLive; ++connIt) {
      unregisterIfCurrent(connIt->cnx.fd());
    }
    bucket.erase(bucket.begin(), firstLive);
    if (bucket.empty()) {
      it = _idle.erase(it);
    } else {
      ++it;
    }
  }
  _nextIdleSweep = DeadlineAfter(now, timeout);
}

void HttpClient::releaseUnusedMemory() {
  const auto now = SteadyClock::now();
  sweepIdleConnections(now);
  _idle.shrink_to_fit();
  pruneExpiredCache(now, EjectType::OnlyExpired);
  _cache.shrink_to_fit();
  _cookieJar.removeExpired(SysClock::now());
  // Shrink rather than free the scratch buffers: RawChars::shrink_to_fit() halves a mostly unused buffer, so periodic
  // calls bound the high-water capacity of a long-running client while keeping room for the next exchanges.
  _cacheKeyScratch.shrink_to_fit();
  _reqBodyScratch.shrink_to_fit();
  _responseBuffer.shrink_to_fit();
  _codec.decompressOut.shrink_to_fit();
  _codec.decompressTmp.shrink_to_fit();
#ifdef AERONET_ENABLE_HTTP2
  _outputFragmentsScratch.shrink_to_fit();
  for (auto& [originKey, bucket] : _idle) {
    for (ActiveConnection& conn : bucket) {
      conn.proto.releaseUnusedMemory();
    }
  }
#endif
}

internal::HttpClientMembers::ActiveConnection::~ActiveConnection() { internal::SendCloseNotify(transport); }

void internal::HttpClientMembers::ActiveConnection::reset() noexcept {
  internal::SendCloseNotify(transport);
  transport.reset();
  idleSince = {};
  proto.reset();
  cnx = {};
  protocol = ClientProtocol::Http1_1;
  reused = false;
  addressSpace = AddressSpace::Loopback;
}

EventBmp HttpClient::waitEvents(NativeHandle fd, EventBmp interest, SteadyClock::time_point deadline) {
  if (!armLoop(fd, interest)) {
    return 0;
  }
  for (;;) {
    if (SteadyClock::now() >= deadline) {
      return 0;
    }
    const std::span<const EventLoop::EventFd> events = _loop.poll();
    if (events.data() == nullptr) {
      return 0;  // unrecoverable poll failure (already logged)
    }
    // kqueue (macOS) reports the read and write readiness of a fd as separate events: all of them are merged, so that a
    // writer waiting for both does not miss a readable response behind a writable event.
    EventBmp signaled = 0;
    for (EventLoop::EventFd ev : events) {
      if (ev.fd == fd) {
        signaled |= ev.eventBmp & (interest | EventErr | EventHup | EventRdHup);
      }
    }
    if (signaled != 0U) {
      // Poll may return an event after the deadline (notably when this thread was descheduled). The
      // request timeout is a hard upper bound, so a late error/hup must not replace it with an I/O error.
      // Otherwise surface error/hup to the next I/O attempt, and report interest readiness.
      return SteadyClock::now() < deadline ? signaled : 0;
    }
    // Empty span => poll timeout; loop and re-check the deadline.
  }
}

EventBmp HttpClient::waitExchangeEvents(NativeHandle fd, EventBmp interest, SteadyClock::time_point deadline) {
  deadline = std::min(deadline, DeadlineAfter(SteadyClock::now(), _config.inactivityTimeout));
  return waitEvents(fd, interest, deadline);
}

// Unregisters `fd` from the client event loop when destroyed by stack unwinding only (a normal exit keeps the
// registration of a pooled keep-alive connection, reused by the next request).
class HttpClient::UnregisterOnUnwind {
 public:
  UnregisterOnUnwind(HttpClient& client, NativeHandle fd) noexcept
      : _client(client), _fd(fd), _uncaughtExceptions(std::uncaught_exceptions()) {}

  UnregisterOnUnwind(const UnregisterOnUnwind&) = delete;
  UnregisterOnUnwind(UnregisterOnUnwind&&) = delete;
  UnregisterOnUnwind& operator=(const UnregisterOnUnwind&) = delete;
  UnregisterOnUnwind& operator=(UnregisterOnUnwind&&) = delete;

  ~UnregisterOnUnwind() {
    if (std::uncaught_exceptions() > _uncaughtExceptions) {
      _client.unregisterIfCurrent(_fd);
    }
  }

 private:
  HttpClient& _client;
  NativeHandle _fd;
  int _uncaughtExceptions;
};

std::expected<HttpClient::ActiveConnection, HttpClientErrc> HttpClient::connectNew(const HttpRequest& req,
                                                                                   AddressSpace minAddressSpace) {
  // For https, build (and thereby validate) the shared TLS context up front -- before spending a connect on
  // it. A misconfiguration (bad cipher list, unusable cert/key, ...) is a hard setup error: it throws an
  // HttpClientException deterministically here, independently of whether the origin is even reachable.
  // The context is built once (lazily, on the first https request) and reused; this is a no-op on every
  // subsequent connect.
  const bool isTls = req.isTlsRequest();
  if (isTls) {
#ifdef AERONET_ENABLE_OPENSSL
    tlsContext();
#else
    throw std::logic_error("https requested but aeronet was built without OpenSSL support");
#endif
  }

  // With a forward proxy configured, connect to the proxy instead of the origin (the origin is reached
  // through it -- via CONNECT for https, absolute-form requests for http). Otherwise connect straight to the
  // origin.
  const bool proxied = usesProxy();
  const auto hostWithoutPort = req.host();

  // The proxy resolves the host: only an address or localhost tells the address space of the server, the proxy being
  // connected to whatever its address.
  AddressSpace proxiedAddressSpace = AddressSpace::Loopback;
  if (proxied) {
    proxiedAddressSpace = HostAddressSpace(hostWithoutPort);
    if (proxiedAddressSpace < minAddressSpace) {
      return std::unexpected(HttpClientErrc::addressBlocked);
    }
    minAddressSpace = AddressSpace::Loopback;
  }

  // getaddrinfo (via ConnectTCP) needs a writable host buffer with one spare byte at the end: the configuration of this
  // client has one after the host of the proxy.
  const std::span<char> connectHost =
      proxied ? std::span<char>(const_cast<char*>(_proxyHost.data()), _proxyHost.size()) : hostInScratch(req);
  const uint16_t connectPort = proxied ? _proxyPort : req.port();

  // Opt into ConnectTCP's blocking multi-address fallback (bounded by the connect timeout): a host
  // that resolves to several addresses (e.g. "localhost" -> ::1 then 127.0.0.1) must try them in turn instead of
  // committing to the first, whose non-blocking connect would otherwise hide a deferred ECONNREFUSED.
  const auto connectTimeoutMs = static_cast<int>(_config.connectTimeout.count());
  ConnectResult cr = ConnectTCP(connectHost, connectPort, 0, connectTimeoutMs, minAddressSpace);
  if (cr.failed()) {
    return std::unexpected(cr.status == ConnectResult::Status::Blocked ? HttpClientErrc::addressBlocked
                                                                       : HttpClientErrc::connectFailed);
  }
  ActiveConnection conn;
  conn.cnx = std::move(cr.cnx);
  conn.addressSpace = proxied ? proxiedAddressSpace : cr.addressSpace;
  const NativeHandle fd = conn.cnx.fd();
  // The proxy tunnel may register the fd, which an exception thrown after it (by the setup of TLS) closes.
  const UnregisterOnUnwind unregisterOnUnwind(*this, fd);
  // Disable Nagle unless explicitly turned off: a request/response client wants the request flushed
  // without waiting for more data to coalesce (Auto resolves to enabled here).
  if (_config.tcpNoDelay != TcpNoDelayMode::Disabled) {
    SetTcpNoDelay(fd);
  }
  // For an https or h2c origin reached through a proxy, open the CONNECT tunnel to the origin now -- before the
  // (origin) TLS handshake driven later by finishConnect. The tunnel exchange runs on the raw socket via a
  // throwaway plain transport; the TLS transport then wraps the same fd and handshakes through the tunnel.
  const bool tunnelled = proxied && (isTls || CleartextSpeaksHttp2(_config));
  if (tunnelled) {
    Transport tunnelTransport(fd);
    if (auto err = establishProxyTunnel(tunnelTransport, fd, req); err != HttpClientErrc::noError) {
      unregisterIfCurrent(fd);  // establishProxyTunnel may have armed the loop on this fd before failing
      return std::unexpected(err);
    }
  }
#ifdef AERONET_ENABLE_OPENSSL
  if (isTls) {
    // The context is already built above; makeTransport only wraps the freshly connected fd.
    // Copied again: the proxy tunnel uses the scratch buffer.
    conn.transport = tlsContext().makeTransport(fd, hostInScratch(req).data(), _config.tlsVerifyPeer);
  } else
#endif
  {
    conn.transport = Transport(fd);
#ifdef AERONET_ENABLE_HTTP2
    if (tunnelled) {
      // An h2c server may send its SETTINGS as soon as the tunnel opens, before it receives the connection preface:
      // the proxy relays them right behind its response, received in the same read. The engine starts with them.
      conn.protocol = ClientProtocol::Http2;
      conn.proto = internal::ClientConnection(_config, _responseBuffer);
    }
#endif
  }
  return conn;
}

std::span<char> HttpClient::hostInScratch(const HttpRequest& req) {
  const std::string_view host = req.host();
  _reqBodyScratch.clear();
  _reqBodyScratch.ensureAvailableCapacity(host.size() + 1U);
  char* const pHost = _reqBodyScratch.data();
  *Append(host, pHost) = '\0';
  return {pHost, host.size()};
}

HttpClientErrc HttpClient::establishProxyTunnel(Transport& transport, NativeHandle fd, const HttpRequest& req) {
  const auto deadline = SteadyClock::now() + _config.connectTimeout;

  RawChars& reqBuffer = _reqBodyScratch;
  internal::BuildProxyConnectRequest(req, reqBuffer);

  // Write the CONNECT request in full, pumping the event loop on would-block.
  const std::string_view head = reqBuffer;
  std::size_t off = 0;
  while (off < head.size()) {
    const TransportResult wr = transport.write(head.substr(off));
    off += wr.bytesProcessed;
    if (off >= head.size()) {
      break;
    }
    if (wr.want == TransportHint::Error) {
      return HttpClientErrc::proxyError;
    }
    if (!waitIo(fd, internal::InterestFor(wr.want), deadline)) {
      return HttpClientErrc::timeout;
    }
  }

  RawChars& respBuffer = _responseBuffer;
  respBuffer.clear();
  for (;;) {
    const internal::ProxyTunnelResponse response = internal::ReadProxyTunnelResponse(transport, respBuffer);
    switch (response.status) {
      case internal::ProxyTunnelStatus::Open:
        // Only the bytes received after the responses stay: the origin speaking first (see connectNew()).
        respBuffer.erase_front(response.headSize);
        return HttpClientErrc::noError;
      case internal::ProxyTunnelStatus::Refused:
        return HttpClientErrc::proxyError;
      default:
        if (!waitIo(fd, internal::InterestFor(response.want), deadline)) {
          return HttpClientErrc::timeout;
        }
        break;
    }
  }
}

std::expected<HttpClient::ActiveConnection, HttpClientErrc> HttpClient::acquireConnection(
    const HttpRequest& req, AddressSpace minAddressSpace) {
  if (_config.keepAlive) {
    // A pooled connection to a server less public than allowed stays in the pool, for the requests that may reach it.
    if (auto it = _idle.find(req.originKey());
        it != _idle.end() && !it->second.empty() && it->second.back().addressSpace >= minAddressSpace) {
      auto& bucket = it->second;
      // Bucket is LIFO: back() is the most-recently-released (freshest) connection. If even it has exceeded the idle
      // limit, every older entry has too, so drop the whole bucket and reconnect.
      if (SteadyClock::now() > DeadlineAfter(bucket.back().idleSince, _config.keepAliveTimeout)) {
        dropIdleBucket(bucket);
      } else {
        ActiveConnection conn = std::move(bucket.back());
        bucket.pop_back();
        // Vet the pooled connection before reusing it. A keep-alive connection the origin already closed (its own idle
        // timeout) would otherwise accept the request bytes locally and fail only on the subsequent read, where a
        // transparent retry could re-submit a non-idempotent request. Discard a  stale connection here (and its
        // likely-stale siblings) so the request is always issued on a socket we have just confirmed is still open.
        // HTTP/2 first consumes already-arrived frames so harmless traffic (flow control, late DATA of a reset stream)
        // does not force a reconnect, while GOAWAY (even partial), close, and malformed frames are rejected before any
        // new request byte is sent. The final raw probe catches EOF and errors, and data that raced in after the
        // protocol drain is drained too.
        const bool reusable = conn.proto.isHttp2() ? conn.proto.prepareForReuse(conn.transport, conn.cnx.fd())
                                                   : !IsConnectionStale(conn.cnx.fd());
        if (reusable && conn.proto.canTakeAnotherStream()) {
          conn.reused = true;
          return conn;
        }
        dropConnection(conn);    // unregister + close the stale connection we popped
        dropIdleBucket(bucket);  // and its likely-stale siblings
      }
    }
  }
  return connectNew(req, minAddressSpace);
}

void HttpClient::releaseConnection(const HttpRequest& req, ActiveConnection&& conn) {
  assert(_config.keepAlive);
  // Only released after a completed exchange, so the connection is always live at this point.
  assert(static_cast<bool>(conn.cnx));
  // This is the only place the pool needs to own (and therefore allocate) an origin key: create the
  // bucket on first release for this origin so subsequent requests can actually reuse the connection.
  // The key is materialized once per distinct origin and never rebuilt; all other accesses are
  // transparent string_view lookups.
  auto& bucket = _idle.try_emplace(req.originKey()).first->second;
  if (bucket.size() >= _config.maxIdleConnectionsPerHost) {
    dropConnection(conn);  // pool full: unregister its fd from the loop before it closes
    return;
  }
  const auto now = SteadyClock::now();
  conn.idleSince = now;  // stamp for idle-expiry on the next acquire
  bucket.emplace_back(std::move(conn));
  // acquireConnection only expires the pooled connections of the requested origin: sweep the other origins too,
  // at most once per keepAliveTimeout. Done after the insertion so that this (fresh) bucket is never erased.
  if (now >= _nextIdleSweep) {
    sweepIdleConnections(now);
  }
}

HttpClientErrc HttpClient::finishTlsHandshake(ActiveConnection& conn, SteadyClock::time_point deadline) {
  const NativeHandle fd = conn.cnx.fd();
  // The TCP connect (including multi-address fallback) is already complete here: connectNew() resolves it
  // synchronously via ConnectTCP's blocking fallback. Only the TLS handshake remains.
  // Drive the TLS handshake to completion (no-op for plain transport).
  while (!conn.transport.handshakeDone()) {
    const TransportResult transportRes = conn.transport.write(std::string_view{});
    if (conn.transport.handshakeDone()) {
      break;
    }
    if (transportRes.want == TransportHint::Error) {
      return HttpClientErrc::tlsError;
    }
    if (!waitIo(fd, internal::InterestFor(transportRes.want), deadline)) {
      return HttpClientErrc::timeout;
    }
  }
  return HttpClientErrc::noError;
}

HttpClientErrc HttpClient::finishConnect(ActiveConnection& conn, [[maybe_unused]] bool isTls,
                                         SteadyClock::time_point deadline) {
  if (const HttpClientErrc err = finishTlsHandshake(conn, deadline); err != HttpClientErrc::noError) {
    return err;
  }
  // This is the single point where conn.protocol is decided for a fresh connection; a reused pooled
  // connection keeps the protocol it negotiated originally (re-resolving here is idempotent).
#ifdef AERONET_ENABLE_OPENSSL
  // Resolve the negotiated application protocol from ALPN. Only https negotiates ALPN; an empty / unknown
  // selection stays HTTP/1.1 -- unless HTTP/2 is required, in which case the connection is unusable
  // (over TLS, HTTP/2 requires an explicit ALPN "h2" selection, RFC 9113 §3.3).
  if (isTls && conn.transport) {
    const unsigned char* alpn = nullptr;
    unsigned int alpnLen = 0;
    ::SSL_get0_alpn_selected(conn.transport.get<TlsTransport>()->rawSsl(), &alpn, &alpnLen);
    if (alpn != nullptr && alpnLen != 0) {
      conn.protocol = ClientProtocolFromAlpnId(std::string_view(reinterpret_cast<const char*>(alpn), alpnLen));
    }
#ifdef AERONET_ENABLE_HTTP2
    if (_config.httpVersion == HttpVersionMode::Http2 && conn.protocol != ClientProtocol::Http2) {
      log::error("HTTP/2 required but the origin did not select ALPN \"h2\"");
      return HttpClientErrc::protocolUnsupported;
    }
#endif
  }
#endif
#ifdef AERONET_ENABLE_HTTP2
  // Plain http with HTTP/2 required: speak h2c with prior knowledge (RFC 9113 §3.4) -- the client sends
  // its connection preface directly. Auto stays HTTP/1.1 on cleartext (the Upgrade dance is deprecated).
  if (!isTls && _config.httpVersion == HttpVersionMode::Http2) {
    conn.protocol = ClientProtocol::Http2;
  }
#endif
  return HttpClientErrc::noError;
}

HttpClientErrc HttpClient::ensureProtocolHandler(ActiveConnection& conn) const {
  if (!conn.proto.empty()) {
    // reused from the pool: the protocol engine (and any per-connection state) travels with it; or created by
    // connectNew() for an h2c tunnel
    return HttpClientErrc::noError;
  }
  switch (conn.protocol) {
    case ClientProtocol::Http1_1:
      break;
#ifdef AERONET_ENABLE_HTTP2
    case ClientProtocol::Http2:
      conn.proto = internal::ClientConnection(_config);
      return HttpClientErrc::noError;
#else
    // Unreachable in practice: without HTTP/2 support "h2" is never advertised (so ALPN cannot select
    // it) and HttpVersionMode::Http2 is rejected at construction. Kept as a defensive guard.
    default:
      return HttpClientErrc::protocolUnsupported;
#endif
  }
  conn.proto = internal::ClientConnection(internal::ClientConnection::Type::Http11);
  return HttpClientErrc::noError;
}

#ifdef AERONET_ENABLE_OPENSSL
internal::HttpClientTlsContext& HttpClient::tlsContext() {
  if (_tls.empty()) {
    // Build (and validate) the SSL_CTX once, on the first https request. A bad TLS configuration throws
    // HttpClientException here rather than at construction, so a plain-http client never pays for it.
    _tls = internal::HttpClientTlsContext(_config);
  }
  return _tls;
}
#endif

double HttpClient::nextJitterUnit() noexcept {
  // xorshift64* step; map the top 53 bits to a double in [0, 1). Quality is irrelevant here -- this only
  // spreads backoff delays so a fleet of clients does not retry in lockstep.
  _jitterState ^= _jitterState << 13U;
  _jitterState ^= _jitterState >> 7U;
  _jitterState ^= _jitterState << 17U;
  return static_cast<double>(_jitterState >> 11U) * (1.0 / 9007199254740992.0);  // 1 / 2^53
}

HttpRequest::Options HttpClient::makeRequestOptions() noexcept {
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  HttpRequest::Options opts(_codec.compressionState, _config.requestCompression.encoding);
  // Vary header does not make sense for a request, we don't add it.
#else
  HttpRequest::Options opts;
#endif
  if (!_config.keepAlive) {
    opts.setClose();
  }
  if (_config.addTrailerHeader) {
    opts.addTrailerHeader();
  }
  // A plain http request is sent to a forward proxy in absolute-form, unless it is tunnelled (see connectNew()).
  if (_config.hasProxy() && !CleartextSpeaksHttp2(_config)) {
    opts.setHasProxy();
  }
  opts.setHttpRequest();
  // We cannot know at this point if we are in HTTP/2 mode, so we cannot decide whether to set the
  // DoNotSendContentLengthHeader option. This will have to be handled later when the protocol is known.
  opts.setPrepared();
  return opts;
}

namespace {

[[nodiscard]] constexpr std::expected<void, HttpClientErrc> check(HttpClientErrc ec) noexcept {
  if (ec == HttpClientErrc::noError) {
    return {};
  }
  return std::unexpected(ec);
}

}  // namespace

HttpClientResult HttpClient::executeAttempt(const HttpRequest& req, ActiveConnection& conn,
                                            internal::CookieSiteContext siteContext, AttemptOutcome& outcome) {
  const NativeHandle fd = conn.cnx.fd();
  // An exception escaping the exchange (thrown by a ResponseBodySink, or std::bad_alloc) closes the connection: its
  // fd must not stay registered in the event loop, where the next connection, likely given the same fd number, would
  // otherwise be considered already registered.
  const UnregisterOnUnwind unregisterOnUnwind(*this, fd);
  // The fd is registered with the event loop lazily, on the first would-block wait (armLoop). A reused
  // keep-alive connection is already the loop's registered fd, so it costs no syscall; a request whose
  // I/O never blocks touches the loop not at all.
  const auto now = SteadyClock::now();
  const auto connectDeadline = now + _config.connectTimeout;
  const SteadyClock::time_point ioDeadline = DeadlineAfter(now, _config.requestTimeout);
  bool requestSent = false;
  if (_config.cookies.enabled()) {
    // Each attempt sends the cookies of the jar at this time: a retried response may have set some.
    _cookieJar.prepareRequestCookies(req, siteContext, SysClock::now());
  }

  // Drive the connection to a full exchange: finish the (TLS) connect, ensure a protocol engine, then hand
  // it the connection. `requestSent` flips to true as soon as any request byte is written, even when the
  // exchange later returns an error. Any step short-circuits to its HttpClientErrc.
  HttpClientResult result =
      check(finishConnect(conn, req.isTlsRequest(), connectDeadline))
          .and_then([&] { return check(ensureProtocolHandler(conn)); })
          .and_then([&] { return conn.proto.exchange(*this, conn.transport, fd, req, ioDeadline, requestSent); });

  // Read before the connection leaves.
  outcome.reused = conn.reused;
  outcome.closedUnanswered = conn.proto.closedUnanswered();
  // A request refused by the server was not processed (HTTP/2, RFC 9113 §8.7): retried like one never sent, whatever
  // its method.
  outcome.unsent = !requestSent || conn.proto.refused();
  // The connection goes back to the pool when it stays usable (also after a failure confined to its HTTP/2 stream,
  // which was reset), for a retry or a later request.
  if (_config.keepAlive && conn.proto.keepAlive()) {
    releaseConnection(req, std::move(conn));
  } else {
    dropConnection(conn);  // close the socket / transport (and unregister its fd from the loop)
  }

  if (result && _config.cookies.enabled()) {
    // Every response sets its cookies: those of redirects and of retried statuses too.
    _cookieJar.storeResponseCookies(req, *result, siteContext, SysClock::now());
  }
  return result;
}

HttpClientResult HttpClient::performExchange(SentRequest& sent, bool redirectFollowed,
                                             internal::CookieSiteContext siteContext, AddressSpace minAddressSpace,
                                             AddressSpace& serverAddressSpace) {
#ifdef AERONET_LINUX
  // TLS (OpenSSL writes on the socket itself) and file bodies (sendfile()) may raise SIGPIPE if the server resets the
  // connection, terminating the process by default: keep it pending in this thread during the exchange, then discard
  // it. Plain in-memory requests are sent with MSG_NOSIGNAL and need no system call for this.
  const SigpipeBlocker sigpipeBlocker(sent.get().isTlsRequest() || sent.get().hasBodyFile());
#endif
  const RetryConfig& retry = _config.retry;
  uint32_t attempt = 0;  // backoff retries already consumed (0-based index of the next one)

  // Whether the backoff budget still allows one more retry.
  const auto canBackoff = [&attempt, maxAttempts = retry.maxAttempts] { return attempt + 1U < maxAttempts; };
  // Sleep `delay` (a zero delay -- e.g. "Retry-After: 0" -- means retry immediately) and consume one slot.
  const auto sleepBackoff = [this, &attempt](RetryConfig::Duration delay) {
    if (delay > RetryConfig::Duration::zero()) {
      std::this_thread::sleep_for(delay);
    }
    _telemetry.counterAdd("aeronet.http_requests.retries", 1);
    ++attempt;
  };
  // Computed exponential-backoff delay for the upcoming retry (jitter consulted only when enabled).
  const auto computedBackoff = [&] { return retry.delayFor(attempt, retry.jitter > 0.0F ? nextJitterUnit() : 0.0); };

  for (;;) {
    const HttpRequest& req = sent.get();  // for each attempt: a 417 response changes it
    std::expected<ActiveConnection, HttpClientErrc> acquired = acquireConnection(req, minAddressSpace);
    if (!acquired) {
      // A fresh connect failed (acquireConnection already drained any stale pool entry and reconnected).
      // Nothing was sent, so a backoff retry is always safe, but useless for a server not public enough.
      if (acquired.error() != HttpClientErrc::addressBlocked && canBackoff()) {
        sleepBackoff(computedBackoff());
        continue;
      }
      return std::unexpected(acquired.error());
    }
    serverAddressSpace = acquired->addressSpace;
    if (_streamer.active()) {
      // A response this loop would retry for its status is never given to a sink.
      _streamer.beginExchange(redirectFollowed, canBackoff(), req.expectsContinue());
    }

    AttemptOutcome outcome;
    HttpClientResult result = executeAttempt(req, *acquired, siteContext, outcome);
    if (result) {
      // Such responses are buffered by the streamer, never delivered to a sink (see beginExchange above).
      if (result->status() == http::StatusCodeExpectationFailed && req.expectsContinue()) {
        // RFC 9110 §10.1.1: a 417 only tells that a server along the way does not support expectations (such as an
        // HTTP/1.0 one): the request is repeated without its expectation.
        assert(!_streamer.headDelivered());
        sent.toChange().headerRemoveLine(http::Expect);
        continue;
      }
      // A retryable status (e.g. 429 / 503) is a *successful* exchange we choose to retry: back off (honoring
      // a delta-seconds Retry-After when present) and try again, discarding this response.
      if (canBackoff() && retry.retryStatuses.contains(result->status())) {
        assert(!_streamer.headDelivered());
        sleepBackoff(retry.statusRetryDelay(result->headerValueOrEmpty(http::RetryAfter), computedBackoff()));
        continue;
      }
      return result;
    }

    if (_streamer.headDelivered()) {
      return result;  // the sink already received part of this response: retrying would deliver it twice
    }
    // The stale keep-alive race: the server closed the pooled connection before the request reached it, or when it did
    // (its idle timeout), without answering. Free retry on another connection (no backoff), when the request was not
    // sent or refused, or for an idempotent method (RFC 9112 §9.3.1). Bounded: each retry consumes a pooled connection.
    if (outcome.reused && (outcome.unsent || (outcome.closedUnanswered && http::IsIdempotent(req.method())))) {
      continue;
    }
    // Genuine failure on a connection we cannot reuse. A pre-send failure (or a refused request) is always safe to
    // retry; a post-send failure only for an idempotent method when the caller explicitly opted in (a re-submission).
    const bool safeToRetry = outcome.unsent || (retry.retryIdempotentAfterSend && http::IsIdempotent(req.method()));
    if (canBackoff() && safeToRetry) {
      sleepBackoff(computedBackoff());
      continue;
    }
    return result;  // terminal failure
  }
}

HttpRequest HttpClient::makeUpgradeRequest(std::string_view url, std::string_view protocol,
                                           std::size_t additionalCapacity) const {
  // The WebSocket schemes name the same origins as the HTTP ones (RFC 6455 §3): "ws" + "://..." becomes "http" +
  // "://...", "wss" + "://..." becomes "http" + "s://...". The copy is only made for them.
  static constexpr std::string_view kWs = "ws";
  static constexpr std::string_view kHttp = "http";
  RawChars httpUrl;
  if (const std::size_t schemeEnd = url.find(':'); (schemeEnd == 2 || schemeEnd == 3) &&
                                                   CaseInsensitiveEqual(url.substr(0, kWs.size()), kWs) &&
                                                   (schemeEnd == 2 || url[2] == 's' || url[2] == 'S')) {
    httpUrl.reserve(kHttp.size() + url.size() - kWs.size());
    httpUrl.setEnd(Append(url.substr(kWs.size()), AppendFixed<kHttp>(httpUrl.data())));
    url = httpUrl;
  }

  // Unlike makeRequestOptions(): an upgrade request does not close its connection, and is never sent in absolute-form
  // to a proxy (see connectNew()). It has no body to compress.
  HttpRequest::Options opts;
  if (_config.addTrailerHeader) {
    opts.addTrailerHeader();
  }
  opts.setHttpRequest();
  opts.setPrepared();

  // Added without the checks of headerAddLine(), which refuses Upgrade in requests: validated here, so that no CR or LF
  // can inject header lines.
  protocol = TrimOws(protocol);
  if (protocol.empty() || !http::IsValidHeaderValue(protocol)) [[unlikely]] {
    throw std::invalid_argument("invalid Upgrade protocol");
  }

  // The spelling of the browsers, for the servers matching the Connection option case-sensitively.
  static constexpr std::string_view kUpgradeOption = "Upgrade";
  const std::size_t upgradeHeadersSize = http::HeaderSize(http::Connection.size(), kUpgradeOption.size()) +
                                         http::HeaderSize(http::Upgrade.size(), protocol.size());
  HttpRequest req(upgradeHeadersSize + additionalCapacity, http::Method::GET, url,
                  _config.globalHeaders.fullStringWithLastSep(), opts);
  // Upgrade is reserved in requests: only the client sets it, with the Connection option that goes with it.
  req.headerAddLineUnchecked(http::Connection, kUpgradeOption);
  req.headerAddLineUnchecked(http::Upgrade, protocol);
  return req;
}

UpgradedConnection& UpgradedConnection::operator=(UpgradedConnection&& rhs) noexcept {
  if (this != &rhs) [[likely]] {
    internal::SendCloseNotify(transport);
    transport = std::move(rhs.transport);
    received = std::move(rhs.received);
    cnx = std::move(rhs.cnx);
  }
  return *this;
}

UpgradedConnection::~UpgradedConnection() { internal::SendCloseNotify(transport); }

HttpUpgradeResult HttpClient::upgrade(HttpRequest&& req) {
  internal::UpgradeHandshake::CheckRequest(req);
  const FlushTelemetryOnExit flushTelemetryOnExit(_telemetry);
#ifdef AERONET_LINUX
  // See performExchange().
  const SigpipeBlocker sigpipeBlocker(req.isTlsRequest());
#endif
  internal::UpgradeHandshake handshake(std::move(req));
  handshake.run(*this, {});
  req = std::move(handshake.request());  // left as sent
  if (handshake.phase() == internal::UpgradeHandshake::Phase::Failed) {
    return std::unexpected(handshake.error());
  }
  HttpUpgradeResult upgraded(std::in_place);
  if (handshake.response().status() == http::StatusCodeSwitchingProtocols) {
    upgraded->connection = handshake.takeConnection();
  }
  upgraded->response = std::move(handshake.response());
  return upgraded;
}

bool HttpClient::cacheEligible(const HttpRequest& req) const noexcept {
  return _config.cache.enabled() && http::IsMethodSet(_config.cache.methods, req.method()) &&
         req.headSize() + req.bodyInMemoryLength() <= _config.cache.maxRequestSize;
}

std::string_view HttpClient::buildCacheKey(const HttpRequest& req) {
  // The cookies of the jar sent with the request (see requestProcess) end the key, followed by their size so that no
  // other request has the same key.
  const std::string_view cookies = _cookieJar.requestCookies();
  const auto appendNumber = [](auto value, char* pData) {
    std::memcpy(pData, reinterpret_cast<const char*>(&value), sizeof(value));
    return pData + sizeof(value);
  };
  const auto appendCookies = [cookies, &appendNumber](char* pData) {
    return cookies.empty() ? pData : appendNumber(static_cast<uint32_t>(cookies.size()), Append(cookies, pData));
  };
  const std::size_t cookiesKeySize = cookies.empty() ? 0 : cookies.size() + sizeof(uint32_t);

  if (req.hasNoExternalPayload() && cookies.empty() && !req.expectsContinue()) {
    // Optim - all data of the request is in the first buffer, so we can use it directly as the cache key without
    // copying. A followed redirect, which rewrites the request, copies it then (see requestUncached()). A request
    // expecting 100-continue, whose Expect header a 417 response removes (see performExchange()), is copied now.
    return req._data;
  }

  static_assert(sizeof(_config.cache.maxRequestSize) == 4U, "_cacheKeyScratch is a RawChars32");

  const FilePayload* filePayload = req.filePayloadPtr();

  const std::size_t wireSize = req.wireDataSize();

  _cacheKeyScratch.clear();  // avoids a useless Copy in the next reserve call.

  if (filePayload == nullptr) {
    const std::string_view bodyInMemory = req.bodyInMemory();
    const std::string_view trailers = req.trailersFlatView();
    // An inlined body and its trailers are part of the wire data.
    const bool external = !req.hasNoExternalPayload();

    _cacheKeyScratch.reserve(wireSize + (external ? bodyInMemory.size() + trailers.size() : 0) + cookiesKeySize);

    char* pData = _cacheKeyScratch.data();

    pData = Append(req._data.data(), wireSize, pData);
    if (external) {
      pData = Append(bodyInMemory, pData);
      pData = Append(trailers, pData);
    }

    _cacheKeyScratch.setEnd(appendCookies(pData));

    return _cacheKeyScratch;
  }

  const File& file = filePayload->file;
  const auto fileSz = file.size();

  // Path, range, and the descriptor's current identity are enough to distinguish file payloads without walking
  // their contents.
  const auto lastModifiedCount = file.lastModified().time_since_epoch().count();

  _cacheKeyScratch.reserve(File::kIdentitySize + sizeof(filePayload->offset) + sizeof(filePayload->length) +
                           sizeof(lastModifiedCount) + sizeof(fileSz) + wireSize + cookiesKeySize);

  char* pData = _cacheKeyScratch.data();

  pData = file.appendIdentityData(pData);

  pData = appendNumber(filePayload->offset, pData);
  pData = appendNumber(filePayload->length, pData);
  pData = appendNumber(lastModifiedCount, pData);
  pData = appendNumber(fileSz, pData);
  pData = Append(req._data.data(), wireSize, pData);

  _cacheKeyScratch.setEnd(appendCookies(pData));

  return _cacheKeyScratch;
}

void HttpClient::pruneExpiredCache(SteadyClock::time_point now, EjectType ejectType) {
  const auto refresh = _config.cache.refreshPeriod;

  assert(ejectType != EjectType::AtLeastOne || !_cache.empty());

  bool doEjectOne = ejectType == EjectType::AtLeastOne;
  auto oldestIt = _cache.end();

  for (auto it = _cache.begin(); it != _cache.end();) {
    if (std::chrono::duration_cast<HttpClientConfig::Duration>(now - it->second.lastUpdated) >= refresh) {
      it = _cache.erase(it);
      doEjectOne = false;
    } else {
      // Note that doEjectOne check in below if is important and not redundant because if false, an erase has happened
      // and may have invalidated oldestIt.
      if (doEjectOne && (oldestIt == _cache.end() || it->second.lastUpdated < oldestIt->second.lastUpdated)) {
        oldestIt = it;
      }
      ++it;
    }
  }
  if (doEjectOne) {
    _cache.erase(oldestIt);
  }
}

const HttpResponse* HttpClient::cacheLookupFresh(std::string_view key) {
  // Amortized housekeeping: every so often sweep expired entries so a cache of one-shot URLs does not keep
  // dead entries around until it hits maxEntries. Cheap relative to a network round trip.
  static constexpr uint32_t kCachePruneInterval = 256;

  if (++_cachePruneCounter >= kCachePruneInterval) {
    _cachePruneCounter = 0;
    pruneExpiredCache(SteadyClock::now(), EjectType::OnlyExpired);
  }

  const auto it = _cache.find(key);
  if (it == _cache.end()) {
    return nullptr;  // miss
  }
  if (std::chrono::duration_cast<HttpClientConfig::Duration>(SteadyClock::now() - it->second.lastUpdated) >=
      _config.cache.refreshPeriod) {
    return nullptr;  // stale: caller refetches and overwrites this entry
  }
  return &it->second.response;
}

void HttpClient::cacheStore(std::string_view key, HttpResponse resp) {
  const auto now = SteadyClock::now();

  auto [it, inserted] = _cache.try_emplace(key, std::move(resp), now);

  if (!inserted) {
    // The above move actually did not happen, so it's safe to move again here.
    it->second.response = std::move(resp);
    it->second.lastUpdated = now;
  } else if (_cache.size() > _config.cache.maxEntries) {
    // Insert happened, but now we are holding more entries than allowed, so we need to prune.
    pruneExpiredCache(now, EjectType::AtLeastOne);
  }
}

HttpClient::RedirectAction HttpClient::applyRedirect(HttpRequest& req, const HttpResponse& resp,
                                                     std::string_view location, std::string_view* pCacheKey,
                                                     const PageRequestContext* pPage,
                                                     internal::CookieChain& cookieChain) {
  // Method/body rewriting per RFC 9110 §15.4 and the Fetch Standard, applied once the redirect is accepted: a
  // rejected one leaves the request unchanged. A 303 asks for a retrieval (GET, or HEAD for a HEAD), a 301 or 302
  // turns only a POST into a GET: the other methods are redirected with their content.
  const http::StatusCode code = resp.status();
  const http::Method method = req.method();
  const bool dropContent =
      code == http::StatusCodeSeeOther ||
      ((code == http::StatusCodeMovedPermanently || code == http::StatusCodeFound) && method == http::Method::POST);

  if (pCacheKey != nullptr && pCacheKey->data() == req._data.data()) {
    // The cache key is the request itself (see buildCacheKey()), which the redirect rewrites in place: the response
    // is stored under a copy of it, the key of the request made by the caller. The one of a request that the caller
    // keeps views its buffer, still unchanged.
    _cacheKeyScratch.assign(*pCacheKey);
    *pCacheKey = _cacheKeyScratch;
  }
  const HttpRequest::RedirectOutcome outcome = req.resolveRedirect(location);

  switch (outcome) {
    case HttpRequest::RedirectOutcome::Invalid:
      return RedirectAction::InvalidUrl;
    case HttpRequest::RedirectOutcome::Downgrade:
      // Following it would send the request, and receive its response, in clear over the network.
      log::warn("Not following the redirect of {} to the cleartext URL '{}'", req.originKey(), location);
      return RedirectAction::ReturnResponse;
    case HttpRequest::RedirectOutcome::CrossSite:
      cookieChain.crossSite = true;
      [[fallthrough]];
    case HttpRequest::RedirectOutcome::SameSite:
      cookieChain.crossOrigin = true;
      // Credentials are meant for the origin the request was made for, not for an origin chosen by a redirect. The
      // cookies of the jar are chosen again for each URL.
      req.headerRemoveAllLines(http::Authorization).headerRemoveAllLines(http::Cookie);
      break;
    default:
      assert(outcome == HttpRequest::RedirectOutcome::SameOrigin);
      break;
  }

  if (dropContent) {
    // Not body({}), which refuses to change a body after its trailers: the trailers go with the content.
    if (req.hasBodyHeaders()) {
      req.removeBodyAndItsHeaders();
    }
    if (method != http::Method::HEAD) {
      req.method(http::Method::GET);
    }
    // A request without content must not carry the 100-continue expectation (RFC 9110 §10.1.1).
    req.headerRemoveLine(http::Expect);
  }

  if (pPage != nullptr) {
    if (pPage->onRedirect != nullptr && !pPage->onRedirect(pPage->pRedirectData, req, resp, outcome)) {
      return RedirectAction::ReturnResponse;
    }
    // The fragment is never sent: the request drops it, the URL of the page keeps it.
    if (const std::size_t hashPos = location.find('#');
        pPage->pFragment != nullptr && hashPos != std::string_view::npos) {
      pPage->pFragment->assign(location.substr(hashPos));
    }
  }
  return RedirectAction::Follow;
}

HttpClientResult HttpClient::requestUncached(SentRequest& sent, std::string_view* pCacheKey,
                                             const PageRequestContext* pPage) {
  uint32_t redirectsLeft = _config.maxRedirects;
  internal::CookieChain cookieChain = FirstCookieChain(sent.get(), pPage);
  // The requests of a page reach the servers of its address space or of a more public one, the other requests every
  // server.
  AddressSpace minAddressSpace = pPage == nullptr ? AddressSpace::Loopback : pPage->addressSpace;

  while (true) {
    // performExchange owns the (idempotent-safe) transparent retry of a stale pooled connection; any
    // failure it surfaces here is terminal.
    AddressSpace serverAddressSpace = minAddressSpace;
    HttpClientResult result = performExchange(sent, _config.followRedirects && redirectsLeft != 0,
                                              cookieChain.context(sent.get()), minAddressSpace, serverAddressSpace);
    if (!result) {
      return result;
    }
    if (pPage != nullptr) {
      if (!pPage->allowLessPublicRedirects) {
        // Not less public than minAddressSpace: the redirects of this server lead to servers at least as public as it.
        minAddressSpace = serverAddressSpace;
      }
      if (pPage->pAddressSpace != nullptr) {
        *pPage->pAddressSpace = serverAddressSpace;
      }
    }
    const HttpResponse& resp = *result;

    if (!_config.followRedirects || !internal::IsRedirectStatus(resp.status()) || redirectsLeft == 0) {
      return result;
    }
    const std::string_view location = resp.headerValueOrEmpty(http::Location);
    if (location.empty()) {
      return result;  // 3xx without a Location: hand the response back rather than following.
    }

    switch (applyRedirect(sent.toChange(), resp, location, pCacheKey, pPage, cookieChain)) {
      case RedirectAction::Follow:
        break;
      case RedirectAction::ReturnResponse:
        return result;
      default:
        return std::unexpected(HttpClientErrc::invalidUrl);
    }

    --redirectsLeft;
    _telemetry.counterAdd("aeronet.http_requests.redirects", 1);
  }
}

void HttpClient::maybeCompressBody(SentRequest& sent) {
  const HttpClientConfig::RequestCompression& rc = _config.requestCompression;
  // Checked first: a request to compress is copied when the caller keeps it.
  if (!rc.enabled() || !IsEncodingEnabled(rc.encoding) || !HttpCodec::IsCompressible(rc.codec, sent.get())) {
    return;
  }
  const CompressResponseResult result =
      HttpCodec::TryCompressBody(_codec.compressionState, rc.encoding, sent.toChange());
  switch (result) {
    case CompressResponseResult::Compressed:
      _telemetry.counterAdd("aeronet.http_requests.compression.total", 1);
      break;
    case CompressResponseResult::ExceedsMaxRatio:
      _telemetry.counterAdd("aeronet.http_requests.compression.exceeds_max_ratio_total", 1);
      break;
    default:
      assert(result == CompressResponseResult::Error);  // never Uncompressed for a compressible body
      _telemetry.counterAdd("aeronet.http_requests.compression.errors_total", 1);
      break;
  }
}

}  // namespace aeronet
