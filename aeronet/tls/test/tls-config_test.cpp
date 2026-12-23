#include "aeronet/tls-config.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-server-config.hpp"

#ifdef AERONET_ENABLE_GLAZE
#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>

#include "aeronet/tls-config-glaze.hpp"  // IWYU pragma: keep (glz::meta of TLSConfig and its members)

using TlsVersion = aeronet::TLSConfig::Version;

static_assert(glz::meta<TlsVersion>::custom_write);

#endif

namespace aeronet {

namespace {

constexpr std::string_view kDummyCertPem = "-----BEGIN CERTIFICATE-----\nFAKE\n-----END CERTIFICATE-----\n";
constexpr std::string_view kDummyKeyPem = "-----BEGIN PRIVATE KEY-----\nFAKE\n-----END PRIVATE KEY-----\n";

TlsRevocationStatus NoRevocationOpinion([[maybe_unused]] TlsPeerCertificateView view,
                                        [[maybe_unused]] void* ptr) noexcept {
  return TlsRevocationStatus::NoOpinion;
}

// The message of the exception thrown by validate(), empty when the configuration is valid.
std::string ValidationError(TLSConfig& cfg) {
  try {
    cfg.validate();
  } catch (const std::invalid_argument& ex) {
    return ex.what();
  }
  return {};
}

}  // namespace

TEST(TLSConfigTest, AdvancedRevocationSettingsRequireClientVerification) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem).withKeyPem(kDummyKeyPem);
  cfg.withTlsCrlFile("clients.crl");
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg.requestClientCert = true;
  EXPECT_NO_THROW(cfg.validate());

  cfg.withoutTlsCrl().withTlsRevocationCallback(&NoRevocationOpinion);
  EXPECT_NO_THROW(cfg.validate());
}

TEST(TLSConfigTest, CrlCheckAllRequiresCrlFile) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem).withKeyPem(kDummyKeyPem);
  cfg.requestClientCert = true;
  cfg.crlCheckAll = true;

  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(TLSConfigTest, SniOcspStapleIsAssociatedWithExistingNormalizedRoute) {
  TLSConfig cfg;
  cfg.withTlsSniCertificateMemory("API.EXAMPLE.COM", kDummyCertPem, kDummyKeyPem)
      .withTlsSniOcspStapleFile("api.example.com", "api.ocsp.der");

  ASSERT_EQ(cfg.sniCertificates().size(), 1U);
  EXPECT_EQ(cfg.sniCertificates().front().ocspResponseFile(), "api.ocsp.der");
  EXPECT_STREQ(cfg.sniCertificates().front().ocspResponseFileCstr(), "api.ocsp.der");
  EXPECT_STREQ(cfg.sniCertificates().front().ocspResponseFileCstr(), "api.ocsp.der");
  EXPECT_THROW(cfg.withTlsSniOcspStapleFile("missing.example.com", "missing.der"), std::invalid_argument);
  EXPECT_THROW(cfg.withTlsSniOcspStapleFile("api.example.com", ""), std::invalid_argument);
  EXPECT_THROW(cfg.withTlsSniOcspStapleFile("", "api.ocsp.der"), std::invalid_argument);
}

TEST(TLSConfigTest, AdvancedTlsSettingsSurviveCopyAndMove) {
  int context = 0;
  TLSConfig original;
  original.withTlsOcspStapleFile("server.ocsp.der")
      .withTlsCrlFile("clients.crl", true)
      .withTlsRevocationCallback(&NoRevocationOpinion, &context)
      .withTlsKeyLogFile("debug.keys");
  original.withTlsSniCertificateMemory("api.example.com", kDummyCertPem, kDummyKeyPem)
      .withTlsSniOcspStapleFile("api.example.com", "api.ocsp.der");

  TLSConfig copy = original;
  EXPECT_EQ(copy, original);
  TLSConfig moved = std::move(copy);
  EXPECT_EQ(moved, original);

  TLSConfig assigned;
  assigned = original;
  EXPECT_EQ(assigned, original);
  TLSConfig moveAssigned;
  moveAssigned = std::move(assigned);
  EXPECT_EQ(moveAssigned, original);
}

TEST(HttpServerConfigTest, AdvancedTlsConvenienceBuildersEnableTlsAndForwardSettings) {
  int context = 0;
  HttpServerConfig cfg;
  cfg.withTlsOcspStapleFile("server.ocsp.der")
      .withTlsCrlFile("clients.crl", true)
      .withTlsRevocationCallback(&NoRevocationOpinion, &context)
      .withTlsKeyLogFile("debug.keys");

  EXPECT_TRUE(cfg.tls.enabled);
  EXPECT_EQ(cfg.tls.ocspResponseFile(), "server.ocsp.der");
  EXPECT_STREQ(cfg.tls.ocspResponseFileCstr(), "server.ocsp.der");
  EXPECT_EQ(cfg.tls.crlFile(), "clients.crl");
  EXPECT_TRUE(cfg.tls.crlCheckAll);
  EXPECT_EQ(cfg.tls.revocationCallback, &NoRevocationOpinion);
  EXPECT_EQ(cfg.tls.revocationUserContext, &context);
  EXPECT_EQ(cfg.tls.keyLogFile(), "debug.keys");
  EXPECT_STREQ(cfg.tls.keyLogFileCstr(), "debug.keys");

  cfg.tls.withoutTlsOcspStaple().withoutTlsCrl();
  EXPECT_TRUE(cfg.tls.ocspResponseFile().empty());
  EXPECT_TRUE(cfg.tls.crlFile().empty());
  EXPECT_FALSE(cfg.tls.crlCheckAll);
}

TEST(TLSConfigTest, KeyLoggingValidationMatchesBuildType) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem).withKeyPem(kDummyKeyPem).withTlsKeyLogFile("debug.keys");
#ifdef NDEBUG
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
#else
  EXPECT_NO_THROW(cfg.validate());
#endif
}

TEST(HttpTlsVersionBounds, ValidMinVersion) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withTlsMinVersion("TLS1.2");
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  EXPECT_NO_THROW(cfg.validate());
}

TEST(HttpTlsVersionBounds, UnsupportedMinVersionThrows) {
  // Provide unsupported version token -> validate() should throw
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withTlsMinVersion("TLS1.1");
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(HttpTlsVersionBounds, InvalidMinVersionThrows) {
  // Provide unsupported version token -> validate() should throw
  TLSConfig cfg;
  cfg.enabled = true;
  EXPECT_THROW(cfg.withTlsMinVersion("TLS1.10"), std::invalid_argument);
}

TEST(HttpTlsVersionBounds, InvalidMaxVersionThrows) {
  // Provide unsupported version token -> validate() should throw
  TLSConfig cfg;
  cfg.enabled = true;
  EXPECT_THROW(cfg.withTlsMaxVersion("TLS2."), std::invalid_argument);
}

TEST(TlsConfigTest, InvalidMinVersionThrows) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem("DUMMY").withKeyPem("DUMMY");
  cfg.withTlsMinVersion("TLS1.0");

  EXPECT_EQ(ValidationError(cfg), "Unsupported tls minVersion");
}

TEST(TlsConfigTest, InvalidMaxVersionThrows) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem("DUMMY").withKeyPem("DUMMY");
  cfg.maxVersion = {1, 1};  // TLS 1.1 is not supported

  EXPECT_EQ(ValidationError(cfg), "Unsupported tls maxVersion");
}

TEST(TLSConfigTest, SessionTicketKeysConfigured) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  cfg.withTlsSessionTicketKey(TLSConfig::SessionTicketKey{});
  cfg.withTlsSessionTickets();
  EXPECT_NO_THROW(cfg.validate());

  EXPECT_TRUE(cfg.sniCertificates().empty());
  EXPECT_EQ(cfg.certFile(), std::string_view());
  EXPECT_EQ(cfg.keyFile(), std::string_view());
}

TEST(TLSConfigTest, SessionTicketKeysConfiguredButTicketsDisabledThrows) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  cfg.withTlsSessionTicketKey(TLSConfig::SessionTicketKey{});
  cfg.withTlsSessionTickets(false);
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(TLSConfigTest, HandshakeRateLimitBurstWithRate) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  cfg.handshakeRateLimitPerSecond = 1;
  cfg.handshakeRateLimitBurst = 10;
  cfg.validate();
}

TEST(TLSConfigTest, IdleBufferReleaseDelayValidation) {
  HttpServerConfig serverCfg;
  serverCfg.withTlsIdleBufferReleaseDelay(std::chrono::milliseconds{250});
  TLSConfig& cfg = serverCfg.tls;
  EXPECT_TRUE(cfg.enabled);
  EXPECT_EQ(cfg.idleBufferReleaseDelay, std::chrono::milliseconds{250});
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  cfg.validate();
  cfg.withTlsIdleBufferReleaseDelay(std::chrono::milliseconds{0});
  cfg.validate();
  cfg.withTlsIdleBufferReleaseDelay(std::chrono::milliseconds::max());
  cfg.validate();
  cfg.withTlsIdleBufferReleaseDelay(std::chrono::milliseconds{-1});
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(TLSConfigTest, HandshakeTimeoutMustBePositive) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  cfg.withTlsHandshakeTimeout(std::chrono::milliseconds{0});
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
  cfg.withTlsHandshakeTimeout(std::chrono::milliseconds{-1});
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
  cfg.withTlsHandshakeTimeout(std::chrono::milliseconds::max());  // no handshake timeout
  EXPECT_NO_THROW(cfg.validate());
}

TEST(TLSConfigTest, HandshakeRateLimitBurstWithoutRateThrows) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  cfg.handshakeRateLimitPerSecond = 0;
  cfg.handshakeRateLimitBurst = 10;
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(TLSConfigTest, SniCertificatePatternNonEmpty) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  EXPECT_THROW(cfg.withTlsSniCertificateMemory("", kDummyCertPem, kDummyKeyPem), std::invalid_argument);
}

TEST(TLSConfigTest, InvalidWildcard) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  EXPECT_THROW(cfg.withTlsSniCertificateMemory("*.", kDummyCertPem, kDummyKeyPem), std::invalid_argument);
}

TEST(TLSConfigTest, SessionTicketsConfigEquality) {
  TLSConfig::SessionTicketsConfig cfg1;
  cfg1.enabled = true;
  cfg1.lifetime = std::chrono::seconds(7200);
  cfg1.maxKeys = 5;

  TLSConfig cfg;

  cfg.withTlsSessionTickets(true);
  cfg.withTlsSessionTicketLifetime(std::chrono::seconds(7200));
  cfg.withTlsSessionTicketMaxKeys(5);

  EXPECT_EQ(cfg1, cfg.sessionTickets);

  cfg.withTlsSessionTicketMaxKeys(10);
  EXPECT_NE(cfg1, cfg.sessionTickets);
}

TEST(TLSConfigTest, SniCertificateEquality) {
  TLSConfig::SniCertificate cert1;
  cert1.setPattern("example.com");
  cert1.isWildcard = false;
  cert1.setCertPem(kDummyCertPem);
  cert1.setKeyPem(kDummyKeyPem);
  TLSConfig::SniCertificate cert2;
  cert2.setPattern("example.com");
  cert2.isWildcard = false;
  cert2.setCertPem(kDummyCertPem);
  cert2.setKeyPem(kDummyKeyPem);
  EXPECT_EQ(cert1, cert2);

  cert2.setKeyPem("-----BEGIN PRIVATE KEY-----\nDIFFERENT\n-----END PRIVATE KEY-----\n");
  EXPECT_NE(cert1, cert2);
}

TEST(TLSConfigTest, SniCertificateIsCopyable) {
  TLSConfig::SniCertificate cert1;
  cert1.setPattern("example.com");
  cert1.isWildcard = false;
  cert1.setCertPem(kDummyCertPem);
  cert1.setKeyPem(kDummyKeyPem);

  TLSConfig::SniCertificate cert2 = cert1;  // copy constructor
  EXPECT_EQ(cert1, cert2);

  TLSConfig::SniCertificate cert3;
  cert3 = cert1;  // copy assignment
  EXPECT_EQ(cert1, cert3);
}

TEST(TLSConfigTest, SniCertificateIsMovable) {
  TLSConfig::SniCertificate cert1;
  cert1.setPattern("example.com");
  cert1.isWildcard = false;
  cert1.setCertPem(kDummyCertPem);
  cert1.setKeyPem(kDummyKeyPem);

  TLSConfig::SniCertificate cert2 = std::move(cert1);  // move constructor
  EXPECT_EQ(cert2.pattern(), "example.com");
  EXPECT_EQ(cert2.certPem(), kDummyCertPem);
  EXPECT_EQ(cert2.keyPem(), kDummyKeyPem);

  TLSConfig::SniCertificate cert3;
  cert3 = std::move(cert2);  // move assignment
  EXPECT_EQ(cert3.pattern(), "example.com");
  EXPECT_EQ(cert3.certPem(), kDummyCertPem);
  EXPECT_EQ(cert3.keyPem(), kDummyKeyPem);
}

TEST(TLSConfigTest, RequiresCertAndKeyWhenEnabled) {
  TLSConfig cfg;
  cfg.enabled = true;
  // neither cert nor key -> error
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  // only cert provided
  cfg.withCertPem(kDummyCertPem);
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  // only key provided
  TLSConfig cfg2;
  cfg2.enabled = true;
  cfg2.withKeyPem(kDummyKeyPem);
  EXPECT_THROW(cfg2.validate(), std::invalid_argument);

  // both present -> ok
  TLSConfig cfg3;
  cfg3.enabled = true;
  cfg3.withCertPem(kDummyCertPem);
  cfg3.withKeyPem(kDummyKeyPem);
  EXPECT_NO_THROW(cfg3.validate());
}

TEST(TLSConfigTest, RequireClientCertNeedsTrustedCerts) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem);
  cfg.withKeyPem(kDummyKeyPem);

  cfg.requireClientCert = true;
  // no trusted client certs -> validation fails
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg.withTlsTrustedClientCert("-----BEGIN CERTIFICATE-----\nFAKECLIENT\n-----END CERTIFICATE-----\n");
  EXPECT_NO_THROW(cfg.validate());
}

// requireClientCert must imply requestClientCert: otherwise the TLS layer never asks the client for a
// certificate and strict mTLS is silently disabled. validate() normalizes the flag regardless of how
// the config was constructed (direct field assignment here mimics JSON/glaze deserialization).
TEST(TLSConfigTest, RequireClientCertImpliesRequestClientCert) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem).withKeyPem(kDummyKeyPem);
  cfg.requireClientCert = true;  // set directly, requestClientCert intentionally left false
  cfg.withTlsTrustedClientCert("-----BEGIN CERTIFICATE-----\nFAKECLIENT\n-----END CERTIFICATE-----\n");
  ASSERT_FALSE(cfg.requestClientCert);

  cfg.validate();

  EXPECT_TRUE(cfg.requestClientCert);
  EXPECT_TRUE(cfg.requireClientCert);
}

TEST(TLSConfigTest, DisableCompression) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem).withKeyPem(kDummyKeyPem);
  cfg.withTlsDisableCompression();

  EXPECT_NO_THROW(cfg.validate());

  EXPECT_TRUE(cfg.disableCompression);
}

TEST(TLSConfigTest, AlpnMustMatchRequiresProtocols) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem);
  cfg.withKeyPem(kDummyKeyPem);

  cfg.alpnMustMatch = true;
  // no protocols configured
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg.withTlsAlpnProtocols(std::initializer_list<std::string_view>{"http/1.1"});
  EXPECT_NO_THROW(cfg.validate());

  // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
  EXPECT_STREQ(cfg.certPemCstr(), kDummyCertPem.data());
  EXPECT_STREQ(cfg.keyPemCstr(), kDummyKeyPem.data());  // NOLINT(bugprone-suspicious-stringview-data-usage)
}

TEST(TLSConfigTest, AlpnProtocolEntriesNonEmptyAndWithinLimit) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem);
  cfg.withKeyPem(kDummyKeyPem);

  // empty entry -> invalid
  cfg.withTlsAlpnProtocols(std::initializer_list<std::string_view>{"http/1.1", ""});
  EXPECT_EQ(ValidationError(cfg), "ALPN protocol entries must be non-empty");

  // too-long entry -> invalid
  std::string longProto(TLSConfig::kMaxAlpnProtocolLength + 1, 'x');
  cfg.withTlsAlpnProtocols(std::initializer_list<std::string_view>{longProto});
  EXPECT_EQ(ValidationError(cfg), "ALPN protocol entry exceeds maximum length");

  // valid short entries -> ok
  cfg.withTlsAlpnProtocols(std::initializer_list<std::string_view>{"http/1.1", "h2"});
  EXPECT_NO_THROW(cfg.validate());
}

// "h2c" is HTTP/2 over cleartext TCP: a server must not select it through ALPN (RFC 9113 §3.2).
TEST(TLSConfigTest, AlpnH2cIsRejected) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem);
  cfg.withKeyPem(kDummyKeyPem);

  cfg.withTlsAlpnProtocols(std::initializer_list<std::string_view>{"h2", "h2c", "http/1.1"});
  EXPECT_EQ(ValidationError(cfg), R"(ALPN protocol "h2c" cannot be negotiated over TLS, use "h2")");

  cfg.withTlsAlpnProtocols(std::initializer_list<std::string_view>{"h2", "http/1.1"});
  EXPECT_NO_THROW(cfg.validate());
}

TEST(TLSConfigTest, MinMaxVersionValidation) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem);
  cfg.withKeyPem(kDummyKeyPem);

  cfg.withTlsMinVersion("TLS1.2");
  cfg.withTlsMaxVersion("TLS1.3");
  EXPECT_NO_THROW(cfg.validate());

  cfg.withTlsMinVersion("TLS1.3");
  cfg.withTlsMaxVersion("TLS1.3");
  EXPECT_NO_THROW(cfg.validate());

  // A maximum below the minimum would allow no protocol version: every handshake would fail.
  cfg.withTlsMaxVersion("TLS1.2");
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  // An unset minimum is TLS 1.2.
  cfg.minVersion = {};
  EXPECT_NO_THROW(cfg.validate());
}

TEST(TLSConfigTest, KtlsModeBuildGuard) {
  TLSConfig cfg;
  EXPECT_EQ(cfg.ktlsMode, TLSConfig::KtlsMode::Disabled);
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem);
  cfg.withKeyPem(kDummyKeyPem);

  cfg.withKtlsMode(TLSConfig::KtlsMode::Opportunistic);
  EXPECT_NO_THROW(cfg.validate());

  cfg.withKtlsMode(TLSConfig::KtlsMode::Disabled);
  EXPECT_NO_THROW(cfg.validate());

  cfg.withKtlsMode(TLSConfig::KtlsMode::Enabled);

  EXPECT_NO_THROW(cfg.validate());

  cfg.withKtlsMode(TLSConfig::KtlsMode::Required);

  EXPECT_NO_THROW(cfg.validate());

  cfg.withKtlsMode(
      std::bit_cast<TLSConfig::KtlsMode>(std::numeric_limits<std::underlying_type_t<TLSConfig::KtlsMode>>::max()));
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(TlsConfigTest, ClearSniCertificatesWorks) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem).withKeyPem(kDummyKeyPem);
  cfg.withTlsSniCertificateMemory("sub.example.com", kDummyCertPem, kDummyKeyPem);

  EXPECT_EQ(cfg.sniCertificates().size(), 1U);
  const auto& cert = cfg.sniCertificates().front();
  EXPECT_EQ(cert.pattern(), "sub.example.com");

  cfg.clearTlsSniCertificates();
  EXPECT_TRUE(cfg.sniCertificates().empty());
}

TEST(TlsConfigTest, SessionTicketsMaxKeysZeroThrows) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem("DUMMY").withKeyPem("DUMMY");
  cfg.sessionTickets.maxKeys = 0;

  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(TlsConfigTest, EmptySniHostnameMemoryThrows) {
  TLSConfig cfg;
  cfg.enabled = true;

  EXPECT_THROW(cfg.withTlsSniCertificateMemory("", "cert", "key"), std::invalid_argument);
}

TEST(TlsConfigTest, EmptySniHostnameFilesThrows) {
  TLSConfig cfg;
  cfg.enabled = true;

  EXPECT_THROW(cfg.withTlsSniCertificateFiles("", "/path/cert", "/path/key"), std::invalid_argument);
}

TEST(TlsConfigTest, EmptySniCertPemThrows) {
  TLSConfig cfg;
  cfg.enabled = true;

  EXPECT_THROW(cfg.withTlsSniCertificateMemory("example.com", "", "key"), std::invalid_argument);
  EXPECT_THROW(cfg.withTlsSniCertificateMemory("example.com", "cert", ""), std::invalid_argument);
}

TEST(TlsConfigTest, EmptySniCertFileThrows) {
  TLSConfig cfg;
  cfg.enabled = true;

  EXPECT_THROW(cfg.withTlsSniCertificateFiles("example.com", "", "/path/key"), std::invalid_argument);
  EXPECT_THROW(cfg.withTlsSniCertificateFiles("example.com", "/path/cert", ""), std::invalid_argument);
}

TEST(TlsConfigSniCertificateTest, HasFilesAndHasPemCombinations) {
  TLSConfig::SniCertificate cert;
  // All empty
  EXPECT_TRUE(cert.certFile().empty());
  EXPECT_TRUE(cert.keyFile().empty());
  EXPECT_TRUE(cert.certPem().empty());
  EXPECT_TRUE(cert.keyPem().empty());
  EXPECT_FALSE(cert.hasFiles());
  EXPECT_FALSE(cert.hasPem());

  // Cert file only
  cert.setCertFile("/etc/ssl/cert.pem");
  EXPECT_TRUE(cert.hasFiles());
  EXPECT_FALSE(cert.hasPem());

  // Reset, Key file only
  cert.setCertFile("");
  cert.setKeyFile("/etc/ssl/key.pem");
  EXPECT_TRUE(cert.hasFiles());
  EXPECT_FALSE(cert.hasPem());

  // Both files
  cert.setCertFile("/etc/ssl/cert.pem");
  EXPECT_TRUE(cert.hasFiles());

  // Clear files, set PEM cert only
  cert.setCertFile("");
  cert.setKeyFile("");
  cert.setCertPem("-----BEGIN CERTIFICATE-----\nFAKE\n-----END CERTIFICATE-----\n");
  EXPECT_FALSE(cert.hasFiles());
  EXPECT_TRUE(cert.hasPem());

  // PEM key only
  cert.setCertPem("");
  cert.setKeyPem("-----BEGIN PRIVATE KEY-----\nFAKE\n-----END PRIVATE KEY-----\n");
  EXPECT_FALSE(cert.hasFiles());
  EXPECT_TRUE(cert.hasPem());

  // Both PEMs
  cert.setCertPem("-----BEGIN CERTIFICATE-----\nFAKE\n-----END CERTIFICATE-----\n");
  EXPECT_TRUE(cert.hasPem());

  // Mixed: file for cert, PEM for key -> both hasFiles and hasPem true/false appropriately
  cert.setCertPem("");
  cert.setKeyPem("-----BEGIN PRIVATE KEY-----\nFAKE\n-----END PRIVATE KEY-----\n");
  cert.setCertFile("/etc/ssl/cert.pem");
  EXPECT_TRUE(cert.hasFiles());
  EXPECT_TRUE(cert.hasPem());
}

TEST(TlsConfigTest, ClearTlsSessionTicketKeys) {
  TLSConfig cfg;
  cfg.enabled = true;

  TLSConfig::SessionTicketKey key{};
  key.fill(std::byte{0x1});

  cfg.withTlsSessionTicketKey(key);
  EXPECT_EQ(cfg.sessionTicketKeys().size(), 1U);
  cfg.withTlsSessionTicketKey(key);
  EXPECT_EQ(cfg.sessionTicketKeys().size(), 2U);
  cfg._staticTicketKeys.keys.reserve(8U);
  cfg.withTlsSessionTicketKey(key);
  EXPECT_EQ(cfg.sessionTicketKeys().size(), 3U);

  cfg.clearTlsSessionTicketKeys();
  EXPECT_TRUE(cfg.sessionTicketKeys().empty());
}

TEST(TlsConfigTest, SessionTicketKeysSurviveCopyAndMoveAssignment) {
  TLSConfig cfg;
  cfg.enabled = true;
  TLSConfig::SessionTicketKey key{};
  key.fill(std::byte{0x2});
  cfg.withTlsSessionTicketKey(key).withTlsSessionTicketKey(key);

  TLSConfig copy;
  TLSConfig::SessionTicketKey otherKey{};
  otherKey.fill(std::byte{0x3});
  copy.withTlsSessionTicketKey(otherKey);
  copy = cfg;
  ASSERT_EQ(copy.sessionTicketKeys().size(), 2U);
  EXPECT_EQ(copy.sessionTicketKeys()[1], key);
  EXPECT_EQ(copy, cfg);

  const auto& self = copy;
  copy = self;
  EXPECT_EQ(copy, cfg);

  TLSConfig moved;
  moved.withTlsSessionTicketKey(otherKey);
  moved = std::move(copy);
  ASSERT_EQ(moved.sessionTicketKeys().size(), 2U);
  EXPECT_EQ(moved.sessionTicketKeys()[0], key);

  auto& movedRef = moved;
  moved = std::move(movedRef);
  EXPECT_EQ(moved.sessionTicketKeys().size(), 2U);
}

TEST(TlsConfigTest, PrivateKeySurvivesReplacementOfTheOtherStrings) {
  TLSConfig cfg;
  cfg.withKeyPem(kDummyKeyPem).withCertPem(kDummyCertPem);
  // Grows, then shrinks the strings around the key.
  cfg.withCipherList(std::string(4096, 'c')).withCertFile(std::string(1024, 'f')).withCipherList("short");
  cfg.withCertFile({});
  EXPECT_EQ(cfg.keyPem(), kDummyKeyPem);
  EXPECT_EQ(cfg.certPem(), kDummyCertPem);
  EXPECT_EQ(cfg.cipherList(), "short");

  // Replacing the key by a shorter one leaves no byte of the previous key behind the strings.
  cfg.withKeyPem("k");
  EXPECT_EQ(cfg.keyPem(), "k");
  const char* end = cfg.keyLogFileCstr() + cfg.keyLogFile().size() + 1;
  const std::string_view previousKeyTail = kDummyKeyPem.substr(kDummyKeyPem.size() - 8);
  EXPECT_FALSE(std::string_view(end, kDummyKeyPem.size()).contains(previousKeyTail));
}

TEST(TlsConfigTest, CertificateAndKeyFilesAndPemAreExclusive) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem).withKeyPem(kDummyKeyPem).withCertFile("cert.pem");
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg.withCertFile({}).withKeyFile("key.pem");
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  cfg.withKeyFile({});
  EXPECT_NO_THROW(cfg.validate());

  // The HttpServerConfig builders replace one form by the other.
  HttpServerConfig serverCfg;
  serverCfg.withTlsCertKeyMemory(kDummyCertPem, kDummyKeyPem).withTlsCertKey("cert.pem", "key.pem");
  EXPECT_TRUE(serverCfg.tls.certPem().empty());
  EXPECT_TRUE(serverCfg.tls.keyPem().empty());
  EXPECT_NO_THROW(serverCfg.tls.validate());
  serverCfg.withTlsCertKeyMemory(kDummyCertPem, kDummyKeyPem);
  EXPECT_TRUE(serverCfg.tls.certFile().empty());
  EXPECT_TRUE(serverCfg.tls.keyFile().empty());
  EXPECT_NO_THROW(serverCfg.tls.validate());
}

TEST(TlsConfigTest, CipherListIsExclusiveWithACipherPolicy) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem).withKeyPem(kDummyKeyPem).withCipherList("ECDHE-RSA-AES128-GCM-SHA256");
  EXPECT_NO_THROW(cfg.validate());
  cfg.withTlsCipherPolicy(TLSConfig::CipherPolicy::Modern);
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
  cfg.withCipherList({});
  EXPECT_NO_THROW(cfg.validate());
}

TEST(TlsConfigTest, DuplicateSniPatternsAreRejected) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(kDummyCertPem).withKeyPem(kDummyKeyPem);
  cfg.withTlsSniCertificateMemory("api.example.com", kDummyCertPem, kDummyKeyPem)
      .withTlsSniCertificateMemory("*.example.com", kDummyCertPem, kDummyKeyPem);
  EXPECT_NO_THROW(cfg.validate());
  // Patterns are compared once normalized.
  cfg.withTlsSniCertificateFiles("API.Example.com", "cert.pem", "key.pem");
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(TlsConfigTest, HandshakeTimeoutIsTenSecondsByDefault) {
  EXPECT_EQ(TLSConfig{}.handshakeTimeout, std::chrono::seconds{10});
}

TEST(HttpServerConfigTest, AlpnH2RequiresHttp2) {
  HttpServerConfig cfg;
  cfg.withTlsCertKeyMemory(kDummyCertPem, kDummyKeyPem).withTlsAlpnProtocols({"h2", "http/1.1"});
#ifdef AERONET_ENABLE_HTTP2
  EXPECT_NO_THROW(cfg.validate());
  cfg.http2.enable = false;
#endif
  EXPECT_THROW(cfg.validate(), std::invalid_argument);

  // Without "h2", HTTP/2 does not matter.
  cfg.withTlsAlpnProtocols({"http/1.1"});
  EXPECT_NO_THROW(cfg.validate());
}

TEST(HttpServerConfigTest, WithTlsKtlsModeEnablesTls) {
  HttpServerConfig config;
  config.withTlsKtlsMode(TLSConfig::KtlsMode::Enabled);
  EXPECT_TRUE(config.tls.enabled);
  EXPECT_EQ(config.tls.ktlsMode, TLSConfig::KtlsMode::Enabled);
}

TEST(HttpServerConfigTest, WithTlsCipherListEnablesTls) {
  HttpServerConfig config;
  config.withTlsCipherList("ECDHE-RSA-AES128-GCM-SHA256");
  EXPECT_TRUE(config.tls.enabled);
  EXPECT_EQ(config.tls.cipherList(), "ECDHE-RSA-AES128-GCM-SHA256");
}

TEST(HttpServerConfigTest, WithoutTlsShouldDisableTls) {
  HttpServerConfig config;
  config.withTlsAlpnProtocols({"http/1.1"});
  EXPECT_TRUE(config.tls.enabled);
  config.withoutTls();
  EXPECT_FALSE(config.tls.enabled);
}

TEST(HttpServerConfigTest, HttpsRedirectRejectsCombinationWithTls) {
  HttpServerConfig config;
  config.withHttpsRedirect().withTlsCertKeyMemory(kDummyCertPem, kDummyKeyPem);
  try {
    config.validate();
    FAIL() << "validate() should throw for httpsRedirect on a TLS listener";
  } catch (const std::invalid_argument& ex) {
    EXPECT_TRUE(std::string_view(ex.what()).contains("httpsRedirect")) << ex.what();
  }

  // Each of them alone is valid.
  config.withoutTls();
  EXPECT_NO_THROW(config.validate());
  config.withTlsCertKeyMemory(kDummyCertPem, kDummyKeyPem).withHttpsRedirect(0);
  EXPECT_NO_THROW(config.validate());
}

TEST(TlsConfigTest, WithTlsHandshakeConcurrencyLimitSetsValue) {
  TLSConfig cfg;
  cfg.enabled = true;

  cfg.withTlsHandshakeConcurrencyLimit(5);
  EXPECT_EQ(cfg.maxConcurrentHandshakes, 5U);

  cfg.withTlsHandshakeConcurrencyLimit(std::numeric_limits<std::uint32_t>::max());
  EXPECT_EQ(cfg.maxConcurrentHandshakes, std::numeric_limits<std::uint32_t>::max());
}

TEST(TLSConfigTest, HandshakeConcurrencyLimitMustBePositive) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withKeyPem(kDummyKeyPem);
  cfg.withCertPem(kDummyCertPem);
  EXPECT_EQ(cfg.maxConcurrentHandshakes, std::numeric_limits<std::uint32_t>::max());  // no limit by default
  EXPECT_NO_THROW(cfg.validate());
  cfg.withTlsHandshakeConcurrencyLimit(0);
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(TlsConfigTest, WithTlsHandshakeRateLimitSetsValues) {
  TLSConfig cfg;
  cfg.enabled = true;

  cfg.withTlsHandshakeRateLimit(20, 100);
  EXPECT_EQ(cfg.handshakeRateLimitPerSecond, 20U);
  EXPECT_EQ(cfg.handshakeRateLimitBurst, 100U);

  // Changing values should overwrite previous ones
  cfg.withTlsHandshakeRateLimit(0, 0);
  EXPECT_EQ(cfg.handshakeRateLimitPerSecond, 0U);
  EXPECT_EQ(cfg.handshakeRateLimitBurst, 0U);
}

TEST(TlsConfigTest, WithoutTlsTrustedClientCertClearsList) {
  TLSConfig cfg;
  cfg.enabled = true;

  cfg.withTlsTrustedClientCert("-----BEGIN CERTIFICATE-----\nCLIENT1\n-----END CERTIFICATE-----\n");
  cfg.withTlsTrustedClientCert("-----BEGIN CERTIFICATE-----\nCLIENT2\n-----END CERTIFICATE-----\n");

  auto before = cfg.trustedClientCertsPem();
  EXPECT_GT(std::distance(before.begin(), before.end()), 0);

  cfg.withoutTlsTrustedClientCert();
  auto after = cfg.trustedClientCertsPem();
  EXPECT_EQ(std::distance(after.begin(), after.end()), 0);
}

#ifdef AERONET_ENABLE_GLAZE

TEST(GlazeAdaptersTest, TlsVersionYamlAcceptsShortForm) {
  TlsVersion version;

  auto error = glz::read<glz::opts{.format = glz::YAML}>(version, R"("1.3")");
  ASSERT_FALSE(bool(error));

  EXPECT_TRUE(version.isValid());
  EXPECT_EQ(version.major(), 1);
  EXPECT_EQ(version.minor(), 3);
}

TEST(GlazeAdaptersTest, TlsVersionYamlAcceptsFullForm) {
  TlsVersion version;

  auto error = glz::read<glz::opts{.format = glz::YAML}>(version, R"("TLS1.2")");
  ASSERT_FALSE(bool(error));

  EXPECT_TRUE(version.isValid());
  EXPECT_EQ(version.major(), 1);
  EXPECT_EQ(version.minor(), 2);
}

TEST(GlazeAdaptersTest, TlsVersionYamlRejectsInvalidFullForm) {
  TlsVersion version;

  auto error = glz::read<glz::opts{.format = glz::YAML}>(version, R"("TLS1.10")");

  EXPECT_TRUE(bool(error));
}

TEST(GlazeAdaptersTest, TlsVersionYamlSerializesValidVersionAsShortForm) {
  auto yaml = glz::write<glz::opts{.format = glz::YAML}>(TlsVersion{1, 3});
  ASSERT_TRUE(yaml);

  EXPECT_TRUE(yaml.value().contains("1.3"));
}

TEST(GlazeAdaptersTest, SniCertificate) {
  TLSConfig::SniCertificate cert;
  cert.setPattern("example.com");
  cert.isWildcard = false;
  cert.setCertPem("some cert pem");
  cert.setKeyPem("some key pem");

  EXPECT_EQ(cert.pattern(), "example.com");
  EXPECT_EQ(cert.certPem(), "some cert pem");
  EXPECT_EQ(cert.keyPem(), "some key pem");

  auto json = glz::write<glz::opts{.format = glz::JSON}>(cert);
  ASSERT_TRUE(json);

  auto str = json.value();

  EXPECT_TRUE(str.contains("example.com")) << str;
  EXPECT_TRUE(str.contains("some cert pem")) << str;
  EXPECT_TRUE(str.contains("some key pem")) << str;
}

#endif

}  // namespace aeronet
