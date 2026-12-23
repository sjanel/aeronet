#include "aeronet/tls-config.hpp"

#include <algorithm>
#include <span>
#include <stdexcept>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/log.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/secure-zero.hpp"
#include "aeronet/tolower-str.hpp"

namespace aeronet {

namespace {
auto NormalizeHostname(std::string_view host) {
  RawChars normalized(host.size());
  tolower_n(host.data(), host.size(), normalized.data());
  normalized.setSize(host.size());
  return normalized;
}

void ValidateKtlsMode(TLSConfig::KtlsMode ktlsMode) {
  switch (ktlsMode) {
    case TLSConfig::KtlsMode::Disabled:
      [[fallthrough]];
    case TLSConfig::KtlsMode::Opportunistic:
      [[fallthrough]];
    case TLSConfig::KtlsMode::Enabled:
      [[fallthrough]];
    case TLSConfig::KtlsMode::Required:
      break;
    default:
      throw std::invalid_argument("Invalid kTLS mode");
  }
}

// A certificate and a key are required, either as files or as in-memory PEM.
void ValidateCertificateAndKey(const TLSConfig& config) {
  if ((!config.certFile().empty() || !config.keyFile().empty()) &&
      (!config.certPem().empty() || !config.keyPem().empty())) {
    throw std::invalid_argument("TLS certificate and key must be given either as files or as in-memory PEM, not both");
  }
  if (config.certFile().empty() && config.certPem().empty()) {
    throw std::invalid_argument("TLS configured: certificate missing");
  }
  if (config.keyFile().empty() && config.keyPem().empty()) {
    throw std::invalid_argument("TLS configured: private key missing");
  }
}

// An unset bound is valid. errorMessage names the bound.
void ValidateVersionBound(TLSConfig::Version version, const char* errorMessage) {
  if (version == TLSConfig::Version{} || version == TLSConfig::TLS_1_2 || version == TLSConfig::TLS_1_3) {
    return;
  }
  char buf[TLSConfig::Version::kStrLen];
  version.writeFull(buf);
  log::critical("{} '{}', allowed: TLS1.2, TLS1.3", errorMessage, std::string_view(buf, sizeof(buf)));
  throw std::invalid_argument(errorMessage);
}

void ValidateProtocolVersionsAndCiphers(const TLSConfig& config) {
  ValidateVersionBound(config.minVersion, "Unsupported tls minVersion");
  ValidateVersionBound(config.maxVersion, "Unsupported tls maxVersion");
  // An unset minimum is TLS 1.2.
  const TLSConfig::Version minVersion =
      config.minVersion == TLSConfig::Version{} ? TLSConfig::TLS_1_2 : config.minVersion;
  if (config.maxVersion != TLSConfig::Version{} && config.maxVersion < minVersion) {
    throw std::invalid_argument("TLS maxVersion is lower than minVersion: no protocol version would be allowed");
  }
  if (config.cipherPolicy != TLSConfig::CipherPolicy::Default && !config.cipherList().empty()) {
    throw std::invalid_argument("TLS cipherList cannot be combined with a cipherPolicy other than Default");
  }
}

void ValidateAlpnProtocols(const TLSConfig& config) {
  const auto alpnProtocols = config.alpnProtocols();
  if (config.alpnMustMatch && alpnProtocols.empty()) {
    throw std::invalid_argument("alpnMustMatch is true but alpnProtocols is empty");
  }
  for (const std::string_view proto : alpnProtocols) {
    if (proto.empty()) {
      throw std::invalid_argument("ALPN protocol entries must be non-empty");
    }
    if (proto.size() > TLSConfig::kMaxAlpnProtocolLength) {
      throw std::invalid_argument("ALPN protocol entry exceeds maximum length");
    }
    // "h2c" names HTTP/2 over cleartext TCP: a server must not select it through ALPN (RFC 9113 §3.2).
    if (proto == "h2c") {
      throw std::invalid_argument(R"(ALPN protocol "h2c" cannot be negotiated over TLS, use "h2")");
    }
  }
}

void ValidateSessionTickets(const TLSConfig& config) {
  if (config.sessionTickets.maxKeys == 0) {
    throw std::invalid_argument("Session ticket maxKeys must be greater than zero");
  }
  if (!config.sessionTickets.enabled && !config.sessionTicketKeys().empty()) {
    throw std::invalid_argument("Session ticket keys configured but tickets disabled");
  }
}

void ValidateRevocationChecks(const TLSConfig& config) {
  if ((!config.crlFile().empty() || config.revocationCallback != nullptr) && !config.requestClientCert) {
    throw std::invalid_argument("TLS client-certificate revocation checks require client certificate verification");
  }
  if (config.crlCheckAll && config.crlFile().empty()) {
    throw std::invalid_argument("crlCheckAll is true but no CRL file is configured");
  }
}

void ValidateSniCertificates(std::span<const TLSConfig::SniCertificate> sniCertificates) {
  for (auto it = sniCertificates.begin(); it != sniCertificates.end(); ++it) {
    // Patterns are normalized (lowercase): the first match would always shadow a duplicate.
    if (std::ranges::any_of(it + 1, sniCertificates.end(), [it](const TLSConfig::SniCertificate& other) {
          return other.pattern() == it->pattern();
        })) {
      throw std::invalid_argument("Duplicate SNI certificate pattern");
    }
  }
}

}  // namespace

void TLSConfig::StaticTicketKeys::scrub() noexcept {
  if (!keys.empty()) {
    SecureZero(keys.data(), keys.size() * sizeof(SessionTicketKey));
  }
}

void TLSConfig::validate() {
  if (!enabled) {
    return;
  }

  ValidateKtlsMode(ktlsMode);
  ValidateCertificateAndKey(*this);

  // requireClientCert implies requestClientCert: enforcing mTLS is meaningless unless the server
  // actually asks for a certificate during the handshake. Normalize here so every config path
  // (builders, direct field assignment, JSON/glaze deserialization) converges to a consistent state
  // before the TLS context is built. Without this, requireClientCert=true combined with
  // requestClientCert=false would silently disable client-certificate verification and let
  // certificate-less clients through.
  if (requireClientCert) {
    requestClientCert = true;
    if (trustedClientCertsPem().empty()) {
      // Policy: require at least one trusted client cert when enforcing mTLS
      throw std::invalid_argument("requireClientCert=true but no trustedClientCertsPem configured");
    }
  }

  ValidateProtocolVersionsAndCiphers(*this);

  // max() disables it.
  if (handshakeTimeout.count() <= 0) {
    throw std::invalid_argument("TLS handshakeTimeout must be positive");
  }
  // max() for no limit.
  if (maxConcurrentHandshakes == 0) {
    throw std::invalid_argument("TLS maxConcurrentHandshakes must be positive");
  }

  ValidateAlpnProtocols(*this);
  ValidateSessionTickets(*this);

  if (idleBufferReleaseDelay < std::chrono::milliseconds{0}) {
    throw std::invalid_argument("TLS idleBufferReleaseDelay must be greater than or equal to 0");
  }
  if (handshakeRateLimitPerSecond == 0 && handshakeRateLimitBurst != 0) {
    throw std::invalid_argument("TLS handshake rate limit burst set but rate is zero");
  }

  ValidateRevocationChecks(*this);
  ValidateSniCertificates(_sniCertificates);

#ifdef NDEBUG
  if (!keyLogFile().empty()) {
    throw std::invalid_argument("TLS key logging is available only in debug builds");
  }
#endif
}

TLSConfig& TLSConfig::withTlsSessionTicketKey(SessionTicketKey keyMaterial) {
  struct KeyMaterialGuard {
    explicit KeyMaterialGuard(SessionTicketKey& key) : key(key) {}

    KeyMaterialGuard(const KeyMaterialGuard&) = delete;
    KeyMaterialGuard(KeyMaterialGuard&&) = delete;
    KeyMaterialGuard& operator=(const KeyMaterialGuard&) = delete;
    KeyMaterialGuard& operator=(KeyMaterialGuard&&) = delete;

    ~KeyMaterialGuard() { SecureZero(key.data(), key.size()); }

    SessionTicketKey& key;
  } guard(keyMaterial);

  // Avoid leaving an abandoned key copy behind when the vector grows: relocate through a pre-reserved replacement,
  // scrub the old inline elements, then publish the replacement.
  vector<SessionTicketKey>& keys = _staticTicketKeys.keys;
  if (keys.size() == keys.capacity()) {
    vector<SessionTicketKey> replacement;
    replacement.reserve((keys.size() * 2U) + 1U);
    for (const auto& key : keys) {
      replacement.push_back(key);
    }
    clearTlsSessionTicketKeys();
    keys.swap(replacement);
  }
  keys.push_back(keyMaterial);

  sessionTickets.enabled = true;
  return *this;
}

TLSConfig& TLSConfig::clearTlsSessionTicketKeys() noexcept {
  _staticTicketKeys.scrub();
  _staticTicketKeys.keys.clear();
  return *this;
}

TLSConfig& TLSConfig::withTlsMinVersion(std::string_view ver) {
  minVersion = Version(ver);
  if (minVersion == Version{}) {
    throw std::invalid_argument("Invalid TLS minVersion string");
  }
  return *this;
}

TLSConfig& TLSConfig::withTlsMaxVersion(std::string_view ver) {
  maxVersion = Version(ver);
  if (maxVersion == Version{}) {
    throw std::invalid_argument("Invalid TLS maxVersion string");
  }
  return *this;
}

namespace {
bool ValidateSniCertificateParameters(std::string_view pattern, std::string_view cert, std::string_view key) {
  if (pattern.empty()) {
    throw std::invalid_argument("SNI certificate pattern must be non-empty");
  }
  if (cert.empty() || key.empty()) {
    throw std::invalid_argument("SNI certificate and key must be non-empty");
  }
  bool isWildcard = pattern.starts_with("*.");
  if (isWildcard && pattern.size() == 2) {
    throw std::invalid_argument("Wildcard SNI certificate patterns must start with '*.'");
  }
  return isWildcard;
}
}  // namespace

TLSConfig& TLSConfig::withTlsSniCertificateFiles(std::string_view hostname, std::string_view certPath,
                                                 std::string_view keyPath) {
  const bool isWildcard = ValidateSniCertificateParameters(hostname, certPath, keyPath);
  SniCertificate& entry = _sniCertificates.emplace_back();
  entry.setPattern(NormalizeHostname(hostname));
  entry.isWildcard = isWildcard;
  entry.setCertFile(certPath);
  entry.setKeyFile(keyPath);
  return *this;
}

TLSConfig& TLSConfig::withTlsSniCertificateMemory(std::string_view hostname, std::string_view certPem,
                                                  std::string_view keyPem) {
  const bool isWildcard = ValidateSniCertificateParameters(hostname, certPem, keyPem);
  SniCertificate& entry = _sniCertificates.emplace_back();
  entry.setPattern(NormalizeHostname(hostname));
  entry.isWildcard = isWildcard;
  entry.setCertPem(certPem);
  entry.setKeyPem(keyPem);
  return *this;
}

TLSConfig& TLSConfig::withTlsSniOcspStapleFile(std::string_view hostname, std::string_view derFile) {
  if (hostname.empty() || derFile.empty()) {
    throw std::invalid_argument("SNI hostname and OCSP response file must be non-empty");
  }
  auto normalized = NormalizeHostname(hostname);
  const auto it = std::ranges::find_if(
      _sniCertificates, [&](const SniCertificate& certificate) { return certificate.pattern() == normalized; });
  if (it == _sniCertificates.end()) {
    throw std::invalid_argument("SNI OCSP response has no matching certificate mapping");
  }
  it->setOcspResponseFile(derFile);
  return *this;
}

TLSConfig& TLSConfig::clearTlsSniCertificates() {
  _sniCertificates.clear();
  return *this;
}

}  // namespace aeronet
