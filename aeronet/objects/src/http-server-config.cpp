#include "aeronet/http-server-config.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "aeronet/adaptive-poll-timeout.hpp"
#include "aeronet/builtin-probes-config.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/compression-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/decompression-config.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/safe-cast.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/telemetry-config.hpp"
#include "aeronet/zerocopy-mode.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/thread-pool-config.hpp"
#endif

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/reserved-headers.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/tls-config.hpp"
#endif

namespace aeronet {

namespace {

void ValidateSizes(const HttpServerConfig& config) {
  if (config.minReadChunkBytes == 0) {
    throw std::invalid_argument("minReadChunkBytes must be > 0");
  }
  if (config.maxPerEventReadBytes == 0) {
    throw std::invalid_argument("maxPerEventReadBytes must be > 0");
  }
  if (config.minReadChunkBytes > config.maxPerEventReadBytes) {
    throw std::invalid_argument("minReadChunkBytes cannot be greater than maxPerEventReadBytes");
  }
  if (config.maxAcceptBatchSize == 0) {
    throw std::invalid_argument("maxAcceptBatchSize must be > 0");
  }
  // NOLINTNEXTLINE(modernize-use-integer-sign-comparison)
  if (config.socketSendBufferBytes > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
    throw std::invalid_argument("socketSendBufferBytes must be <= INT_MAX");
  }
  if (config.zerocopyMode != ZerocopyMode::Disabled && config.zerocopyMinBytes == 0) {
    throw std::invalid_argument("HttpServerConfig.zerocopyMinBytes cannot be zero");
  }
  if (config.maxHeaderBytes < 128U) {
    throw std::invalid_argument("maxHeaderBytes must be >= 128");
  }
  if (config.maxBodyBytes == 0) {
    throw std::invalid_argument("maxBodyBytes must be > 0");
  }
  if (config.maxOutboundBufferBytes < 1024U) {
    throw std::invalid_argument("maxOutboundBufferBytes must be >= 1024");
  }
  if (config.maxZerocopyPendingBytes < 1024U) {
    throw std::invalid_argument("maxZerocopyPendingBytes must be >= 1024");
  }
}

void ValidateTimeouts(const HttpServerConfig& config) {
  // Relative milliseconds in ConnectionState are stored as uint32_t. The maximum representable
  // value (~49.7 days) is reserved as a sentinel, so configured durations must be strictly below it.
  static constexpr auto kMaxTimeoutMs = std::chrono::milliseconds(std::numeric_limits<uint32_t>::max() - 1);

  // Positive: the maintenance re-arms deadlines at now + keepAliveTimeout, which must come after now.
  if (config.keepAliveTimeout.count() < 1) {
    throw std::invalid_argument("keepAliveTimeout must be at least 1 ms");
  }
  if (config.keepAliveTimeout > kMaxTimeoutMs) {
    throw std::invalid_argument("keepAliveTimeout exceeds maximum representable duration (~49.7 days)");
  }
  PollTimeoutPolicy{
      .baseTimeout = config.pollInterval,
      .minFactor = config.pollIntervalMinFactor,
      .maxFactor = config.pollIntervalMaxFactor,
  }
      .validate();
  // Not bounded: their deadlines saturate (see DeadlineAfter()), std::chrono::milliseconds::max() never expires.
  if (config.headerReadTimeout.count() <= 0) {
    throw std::invalid_argument("headerReadTimeout must be positive");
  }
  if (config.bodyReadTimeout.count() <= 0) {
    throw std::invalid_argument("bodyReadTimeout must be positive");
  }
  if (config.lingeringCloseTimeout.count() < 0) {
    throw std::invalid_argument("lingeringCloseTimeout must be non-negative");
  }
  if (config.lingeringCloseTimeout > kMaxTimeoutMs) {
    throw std::invalid_argument("lingeringCloseTimeout exceeds maximum representable duration (~49.7 days)");
  }
}

// Validates the global headers, and stores those that HTTP/2 responses can carry.
void ValidateGlobalHeaders(HttpServerConfig& config) {
  if (config.globalHeaders.nbConcatenatedStrings() > HttpServerConfig::kMaxGlobalHeaders) {
    throw std::invalid_argument("too many global headers");
  }
  Validate(config.globalHeaders, HeaderType::Response);

#ifdef AERONET_ENABLE_HTTP2
  config._http2GlobalHeaders.clear();
  for (const auto [name, value] : HeadersView(config.globalHeaders.fullStringWithLastSep())) {
    if (!http::IsConnectionSpecificField(name, value)) {
      config._http2GlobalHeaders.appendAsHttp1Header(name, value);
    }
  }
#endif
}

void ValidateHttpsRedirect(const HttpServerConfig& config) {
  if (!config.httpsRedirect.enabled()) {
    return;
  }
  switch (config.httpsRedirect.statusCode) {
    case http::StatusCodeMovedPermanently:
      [[fallthrough]];
    case http::StatusCodeFound:
      [[fallthrough]];
    case http::StatusCodeTemporaryRedirect:
      [[fallthrough]];
    case http::StatusCodePermanentRedirect:
      break;
    default:
      throw std::invalid_argument("httpsRedirect.statusCode must be one of 301, 302, 307, 308");
  }
}

#ifdef AERONET_ENABLE_OPENSSL
// Validates the TLS configuration and its interactions with the rest of the configuration.
void ValidateTls(HttpServerConfig& config) {
  config.tls.validate();
  if (!config.tls.enabled) {
    return;
  }
  if (config.httpsRedirect.enabled()) {
    throw std::invalid_argument("httpsRedirect cannot be enabled together with TLS on the same listener");
  }
#ifdef AERONET_ENABLE_HTTP2
  if (config.http2.enable) {
    return;
  }
#endif
  // Selecting "h2" (http2::kAlpnH2) commits the client to HTTP/2: the server must be able to speak it.
  if (std::ranges::any_of(config.tls.alpnProtocols(), [](std::string_view proto) { return proto == "h2"; })) {
    throw std::invalid_argument("TLS ALPN protocols offer \"h2\" but HTTP/2 is disabled");
  }
}
#endif

}  // namespace

HttpServerConfig& HttpServerConfig::withNbThreads(uint32_t threads) {
  this->nbThreads = SafeCast<decltype(this->nbThreads)>(threads);
  return *this;
}

HttpServerConfig& HttpServerConfig::withPort(uint16_t serverPort) {
  this->port = serverPort;
  return *this;
}

HttpServerConfig& HttpServerConfig::withReusePort(bool on) {
  this->reusePort = on;
  return *this;
}

HttpServerConfig& HttpServerConfig::withKeepAliveMode(bool on) {
  this->enableKeepAlive = on;
  return *this;
}

HttpServerConfig& HttpServerConfig::withTcpNoDelay(bool on) {
  this->tcpNoDelay = on ? TcpNoDelayMode::Enabled : TcpNoDelayMode::Disabled;
  return *this;
}

HttpServerConfig& HttpServerConfig::withTcpNoDelayMode(TcpNoDelayMode tcpNoDelayMode) {
  this->tcpNoDelay = tcpNoDelayMode;
  return *this;
}

HttpServerConfig& HttpServerConfig::withTrailerHeader(bool on) {
  this->addTrailerHeader = on;
  return *this;
}

HttpServerConfig& HttpServerConfig::withMaxHeaderBytes(std::uint32_t bytes) {
  this->maxHeaderBytes = bytes;
  return *this;
}

HttpServerConfig& HttpServerConfig::withMaxBodyBytes(std::size_t bytes) {
  this->maxBodyBytes = bytes;
  return *this;
}

HttpServerConfig& HttpServerConfig::withMaxOutboundBufferBytes(uint32_t maxOutbound) {
  this->maxOutboundBufferBytes = maxOutbound;
  return *this;
}

HttpServerConfig& HttpServerConfig::withMaxZerocopyPendingBytes(uint32_t maxPending) {
  maxZerocopyPendingBytes = maxPending;
  return *this;
}

HttpServerConfig& HttpServerConfig::withZerocopyMinBytes(std::uint32_t minBytes) {
  this->zerocopyMinBytes = minBytes;
  return *this;
}

HttpServerConfig& HttpServerConfig::withMaxRequestsPerConnection(uint32_t maxRequests) {
  this->maxRequestsPerConnection = maxRequests;
  return *this;
}

HttpServerConfig& HttpServerConfig::withKeepAliveTimeout(std::chrono::milliseconds timeout) {
  this->keepAliveTimeout = timeout;
  return *this;
}

HttpServerConfig& HttpServerConfig::withMaxCachedConnections(uint32_t nbCachedConnections) {
  this->maxCachedConnections = nbCachedConnections;
  return *this;
}

HttpServerConfig& HttpServerConfig::withMaxAcceptBatchSize(uint32_t batchSize) {
  this->maxAcceptBatchSize = batchSize;
  return *this;
}

HttpServerConfig& HttpServerConfig::withSocketSendBufferBytes(uint32_t bytes) {
  this->socketSendBufferBytes = bytes;
  return *this;
}

HttpServerConfig& HttpServerConfig::withPollInterval(std::chrono::milliseconds interval) {
  this->pollInterval = interval;
  return *this;
}

HttpServerConfig& HttpServerConfig::withPollIntervalFactors(float minFactor, float maxFactor) {
  pollIntervalMinFactor = minFactor;
  pollIntervalMaxFactor = maxFactor;
  return *this;
}

HttpServerConfig& HttpServerConfig::withHeaderReadTimeout(std::chrono::milliseconds timeout) {
  this->headerReadTimeout = timeout;
  return *this;
}

HttpServerConfig& HttpServerConfig::withBodyReadTimeout(std::chrono::milliseconds timeout) {
  this->bodyReadTimeout = timeout;
  return *this;
}

HttpServerConfig& HttpServerConfig::withLingeringCloseTimeout(std::chrono::milliseconds timeout) {
  this->lingeringCloseTimeout = timeout;
  return *this;
}

#ifdef AERONET_ENABLE_OPENSSL
TLSConfig& HttpServerConfig::ensureTls() {
  tls.enabled = true;
  return tls;
}

HttpServerConfig& HttpServerConfig::withTlsCertKey(std::string_view certFile, std::string_view keyFile) {
  auto& tlsCfg = ensureTls();
  tlsCfg.withCertPem({});
  tlsCfg.withKeyPem({});
  tlsCfg.withCertFile(certFile);
  tlsCfg.withKeyFile(keyFile);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsCipherList(std::string_view cipherList) {
  ensureTls().withCipherList(cipherList);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsMinVersion(std::string_view ver) {
  ensureTls().withTlsMinVersion(ver);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsMaxVersion(std::string_view ver) {
  ensureTls().withTlsMaxVersion(ver);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsCertKeyMemory(std::string_view certPem, std::string_view keyPem) {
  auto& tlsCfg = ensureTls();
  tlsCfg.withCertFile({});
  tlsCfg.withKeyFile({});
  tlsCfg.withCertPem(certPem);
  tlsCfg.withKeyPem(keyPem);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsRequestClientCert(bool on) {
  ensureTls().requestClientCert = on;
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsRequireClientCert(bool on) {
  auto& tlsCfg = ensureTls();
  tlsCfg.requireClientCert = on;
  if (on) {
    tlsCfg.requestClientCert = true;  // logical implication
  }
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsKtlsMode(TLSConfig::KtlsMode mode) {
  ensureTls().ktlsMode = mode;
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsAlpnMustMatch(bool on) {
  ensureTls().alpnMustMatch = on;
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsHandshakeLogging(bool on) {
  ensureTls().logHandshake = on;
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsHandshakeTimeout(std::chrono::milliseconds timeout) {
  ensureTls().withTlsHandshakeTimeout(timeout);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsIdleBufferReleaseDelay(std::chrono::milliseconds delay) {
  ensureTls().withTlsIdleBufferReleaseDelay(delay);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsOcspStapleFile(std::string_view derFile) {
  ensureTls().withTlsOcspStapleFile(derFile);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsCrlFile(std::string_view file, bool checkAll) {
  ensureTls().withTlsCrlFile(file, checkAll);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsRevocationCallback(TlsRevocationCallback callback, void* userContext) {
  ensureTls().withTlsRevocationCallback(callback, userContext);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsKeyLogFile(std::string_view file) {
  ensureTls().withTlsKeyLogFile(file);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTlsTrustedClientCert(std::string_view certPem) {
  ensureTls().withTlsTrustedClientCert(certPem);
  return *this;
}

HttpServerConfig& HttpServerConfig::withoutTls() {
  tls.enabled = false;
  return *this;
}
#endif

HttpServerConfig& HttpServerConfig::withHttpsRedirect(std::uint16_t targetHttpsPort, http::StatusCode statusCode) {
  httpsRedirect.targetPort = targetHttpsPort;
  httpsRedirect.statusCode = statusCode;
  return *this;
}

// Enable / configure response compression. Passing by value allows caller to move.
HttpServerConfig& HttpServerConfig::withCompression(CompressionConfig cfg) {
  compression = std::move(cfg);
  return *this;
}

HttpServerConfig& HttpServerConfig::withRequestDecompression(DecompressionConfig cfg) {
  decompression = std::move(cfg);
  return *this;
}

HttpServerConfig& HttpServerConfig::withMergeUnknownRequestHeaders(bool on) {
  mergeUnknownRequestHeaders = on;
#ifdef AERONET_ENABLE_HTTP2
  http2.mergeUnknownRequestHeaders = on;
#endif
  return *this;
}

// Set the telemetry configuration for this server instance
HttpServerConfig& HttpServerConfig::withTelemetryConfig(TelemetryConfig cfg) {
  telemetry = std::move(cfg);
  return *this;
}

HttpServerConfig& HttpServerConfig::withMinReadChunkBytes(std::size_t bytes) {
  if (bytes > std::numeric_limits<std::uint32_t>::max()) {
    throw std::invalid_argument("minReadChunkBytes value too large");
  }
  this->minReadChunkBytes = static_cast<std::uint32_t>(bytes);
  return *this;
}

// Configure a per-event read fairness cap (must be > 0)
HttpServerConfig& HttpServerConfig::withMaxPerEventReadBytes(std::size_t capBytes) {
  if (capBytes == 0) {
    throw std::invalid_argument("maxPerEventReadBytes must be > 0");
  }
  if (capBytes > std::numeric_limits<std::uint32_t>::max()) {
    throw std::invalid_argument("maxPerEventReadBytes value too large");
  }
  maxPerEventReadBytes = static_cast<std::uint32_t>(capBytes);
  return *this;
}

HttpServerConfig& HttpServerConfig::withMinCapturedBodySize(std::size_t bytes) {
  this->minCapturedBodySize = bytes;
  return *this;
}

HttpServerConfig& HttpServerConfig::withInlineFileThresholdBytes(std::size_t bytes) {
  inlineFileThresholdBytes = bytes;
  return *this;
}

HttpServerConfig& HttpServerConfig::withMaxFileLoadThreads(std::uint16_t maxThreads) {
  maxFileLoadThreads = maxThreads;
  return *this;
}

HttpServerConfig& HttpServerConfig::addGlobalHeader(const http::HeaderView& header) {
  globalHeaders.appendAsHttp1Header(header.name, header.value);
  return *this;
}

HttpServerConfig& HttpServerConfig::withTracePolicy(TraceMethodPolicy policy) {
  traceMethodPolicy = policy;
  return *this;
}

HttpServerConfig& HttpServerConfig::withZerocopyMode(ZerocopyMode mode) {
  zerocopyMode = mode;
  return *this;
}

// Enable and configure builtin probes
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
HttpServerConfig& HttpServerConfig::withThreadPool(ThreadPoolConfig cfg) {
  threadPool = cfg;
  return *this;
}
#endif

HttpServerConfig& HttpServerConfig::withBuiltinProbes(BuiltinProbesConfig cfg) {
  builtinProbes = std::move(cfg);
  builtinProbes.enabled = true;
  return *this;
}

HttpServerConfig& HttpServerConfig::enableBuiltinProbes(bool on) {
  builtinProbes.enabled = on;
  return *this;
}

#ifdef AERONET_ENABLE_HTTP2
HttpServerConfig& HttpServerConfig::withHttp2(Http2Config cfg) {
  http2 = std::move(cfg);
  return *this;
}

HttpServerConfig& HttpServerConfig::enableHttp2(bool on) {
  http2.enable = on;
  return *this;
}
#endif

void HttpServerConfig::validate() {
  compression.validate();
  decompression.validate();
  ValidateSizes(*this);
  ValidateTimeouts(*this);
  ValidateGlobalHeaders(*this);
  telemetry.validate();
#ifdef AERONET_ENABLE_OPENSSL
  ValidateTls(*this);
#endif
  ValidateHttpsRedirect(*this);
  builtinProbes.validate();
  accessLog.validate();
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  threadPool.validate();
#endif
  if (connectAllowlist.size() > 1U && connectAllowlist.contains("*")) {
    throw std::invalid_argument("CONNECT allow list cannot contain \"*\" with other hosts");
  }
#ifdef AERONET_ENABLE_HTTP2
  http2.validate();
#endif
}

}  // namespace aeronet
