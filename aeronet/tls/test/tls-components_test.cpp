#include <gtest/gtest.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ocsp.h>
#include <openssl/pem.h>
#include <openssl/prov_ssl.h>
#include <openssl/rsa.h>
#include <openssl/safestack.h>
#include <openssl/ssl.h>
#include <openssl/sslerr.h>
#include <openssl/tls1.h>
#include <openssl/types.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>

#ifdef __GLIBC__
#include <link.h>
#include <unwind.h>
#endif

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/log-capture.hpp"
#include "aeronet/log.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sigpipe-test-helpers.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test-tls-helper.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/tls-config.hpp"
#include "aeronet/tls-context.hpp"
#include "aeronet/tls-handshake-observer.hpp"
#include "aeronet/tls-handshake.hpp"
#include "aeronet/tls-info.hpp"
#include "aeronet/tls-ktls.hpp"
#include "aeronet/tls-metrics.hpp"
#include "aeronet/tls-openssl-callouts.hpp"
#include "aeronet/tls-raii.hpp"
#include "aeronet/tls-socket-bio.hpp"
#include "aeronet/tls-ticket-key-store.hpp"
#include "aeronet/tls-transport.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"

using namespace aeronet;

namespace tls_test {
namespace {

// Certificate cache to avoid expensive RSA keygen + signing in every test.
// Most tests don't require unique certificates, so we cache and reuse them.
struct CertKeyCache {
  std::pair<std::string, std::string> localhost;
  std::pair<std::string, std::string> serverA;
  std::pair<std::string, std::string> serverB;
  std::pair<std::string, std::string> client;
  std::pair<std::string, std::string> wildcard;

  static CertKeyCache& Get() {
    static CertKeyCache instance{};
    return instance;
  }

 private:
  CertKeyCache() {
    // Pre-generate all certificate pairs on first access. A single RSA key: its generation takes 50 to 200 ms.
    localhost = test::MakeEphemeralCertKey("localhost");
    serverA = test::MakeEphemeralCertKey("server-a", 3600, test::KeyAlgorithm::EcdsaP256);
    serverB = test::MakeEphemeralCertKey("server-b", 3600, test::KeyAlgorithm::EcdsaP256);
    client = test::MakeEphemeralCertKey("client.example.com", 3600, test::KeyAlgorithm::EcdsaP256);
    wildcard = test::MakeEphemeralCertKey("main.example.com", 3600, test::KeyAlgorithm::EcdsaP256);
  }
};

std::vector<unsigned char> MakeAlpnWire(std::initializer_list<std::string_view> protos) {
  std::vector<unsigned char> wire;
  for (std::string_view proto : protos) {
    EXPECT_LE(proto.size(), TLSConfig::kMaxAlpnProtocolLength);
    wire.push_back(static_cast<unsigned char>(proto.size()));
    wire.insert(wire.end(), proto.begin(), proto.end());
  }
  return wire;
}

TLSConfig MakeTlsConfig(std::initializer_list<std::string_view> serverAlpn, bool strictAlpn) {
  auto cert = CertKeyCache::Get().localhost;

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(cert.first).withKeyPem(cert.second);
  cfg.withTlsAlpnProtocols(serverAlpn);
  cfg.alpnMustMatch = strictAlpn;
  return cfg;
}

struct SslTestPair {
  SslTestPair(std::initializer_list<std::string_view> serverAlpn, std::initializer_list<std::string_view> clientAlpn,
              bool strictAlpn = false)
      : SslTestPair(MakeTlsConfig(serverAlpn, strictAlpn), clientAlpn) {}

  SslTestPair(TLSConfig tlsConfig, std::initializer_list<std::string_view> clientAlpn)
      : cfg(std::move(tlsConfig)),
        context(cfg),
        clientCtx(nullptr, &::SSL_CTX_free),
        serverSsl(nullptr, &::SSL_free),
        clientSsl(nullptr, &::SSL_free) {
    auto* serverCtx = reinterpret_cast<SSL_CTX*>(context.raw());
    serverSsl = TlsTransport::SslPtr(::SSL_new(serverCtx), &::SSL_free);
    EXPECT_NE(serverSsl, nullptr);
    clientCtx.reset(::SSL_CTX_new(TLS_client_method()));
    EXPECT_NE(clientCtx, nullptr);
    ::SSL_CTX_set_verify(clientCtx.get(), SSL_VERIFY_NONE, nullptr);
    if (clientAlpn.size() > 0) {
      auto wire = MakeAlpnWire(clientAlpn);
      const unsigned int wireLen = static_cast<unsigned int>(wire.size());
      if (::SSL_CTX_set_alpn_protos(clientCtx.get(), wire.data(), wireLen) != 0) {
        throw std::runtime_error("Failed to set client ALPN protocols");
      }
    }
    clientSsl = SslPtr(::SSL_new(clientCtx.get()), &::SSL_free);
    EXPECT_NE(clientSsl, nullptr);
    int fds[2]{};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
      throw std::runtime_error("socketpair() failed");
    }
    serverFd = BaseFd(fds[0]);
    clientFd = BaseFd(fds[1]);
    if (AeronetSslSetFd(serverSsl.get(), serverFd.fd()) != 1) {
      throw std::runtime_error("Failed to set server SSL fd");
    }
    if (::SSL_set_fd(clientSsl.get(), clientFd.fd()) != 1) {
      throw std::runtime_error("Failed to set client SSL fd");
    }
    ::SSL_set_accept_state(serverSsl.get());
    ::SSL_set_connect_state(clientSsl.get());
  }

  TLSConfig cfg;
  TlsContext context;
  SslCtxPtr clientCtx{nullptr, &::SSL_CTX_free};
  TlsTransport::SslPtr serverSsl{nullptr, &::SSL_free};
  SslPtr clientSsl{nullptr, &::SSL_free};
  BaseFd serverFd;
  BaseFd clientFd;
};

std::string MakeOcspResponseDer(int status) {
  std::unique_ptr<OCSP_RESPONSE, decltype(&::OCSP_RESPONSE_free)> response(::OCSP_response_create(status, nullptr),
                                                                           &::OCSP_RESPONSE_free);
  if (!response) {
    throw std::runtime_error("OCSP_response_create failed");
  }
  unsigned char* data = nullptr;
  const int size = ::i2d_OCSP_RESPONSE(response.get(), &data);
  if (size <= 0 || data == nullptr) {
    throw std::runtime_error("i2d_OCSP_RESPONSE failed");
  }
  auto freeData = [](unsigned char* ptr) { ::OPENSSL_free(ptr); };
  std::unique_ptr<unsigned char, decltype(freeData)> owned(data, freeData);
  return {reinterpret_cast<const char*>(owned.get()), static_cast<std::size_t>(size)};
}

// OpenSSL 4 never staples an OCSP response for a self-signed certificate: the stapling tests serve the CA-signed leaf
// of test::MakeCertificateChain. This response has no BasicOCSPResponse, so OpenSSL does not match it to the leaf.
std::string MakeSuccessfulOcspResponseDer() { return MakeOcspResponseDer(OCSP_RESPONSE_STATUS_SUCCESSFUL); }

// A CRL signed by 'issuer' {certificate, key}, revoking 'revokedCertPem' unless empty. A CA issues the revoked
// certificate: OpenSSL does not check the revocation of a self-signed one, which would revoke itself (since 3.5.10).
std::string MakeCrlPem(const std::pair<std::string, std::string>& issuer, std::string_view revokedCertPem = {}) {
  auto certBio = MakeMemBio(issuer.first.data(), static_cast<int>(issuer.first.size()));
  auto certificate = MakeX509(::PEM_read_bio_X509(certBio.get(), nullptr, nullptr, nullptr));
  auto keyBio = MakeMemBio(issuer.second.data(), static_cast<int>(issuer.second.size()));
  auto key = MakePKey(::PEM_read_bio_PrivateKey(keyBio.get(), nullptr, nullptr, nullptr));
  std::unique_ptr<X509_CRL, decltype(&::X509_CRL_free)> crl(::X509_CRL_new(), &::X509_CRL_free);
  if (!crl || ::X509_CRL_set_version(crl.get(), 1) != 1 ||
      ::X509_CRL_set_issuer_name(crl.get(), ::X509_get_subject_name(certificate.get())) != 1) {
    throw std::runtime_error("Failed to initialize test CRL");
  }
  std::unique_ptr<ASN1_TIME, decltype(&::ASN1_TIME_free)> lastUpdate(::ASN1_TIME_new(), &::ASN1_TIME_free);
  std::unique_ptr<ASN1_TIME, decltype(&::ASN1_TIME_free)> nextUpdate(::ASN1_TIME_new(), &::ASN1_TIME_free);
  if (!lastUpdate || !nextUpdate || ::X509_gmtime_adj(lastUpdate.get(), -60) == nullptr ||
      ::X509_gmtime_adj(nextUpdate.get(), 3600) == nullptr ||
      ::X509_CRL_set1_lastUpdate(crl.get(), lastUpdate.get()) != 1 ||
      ::X509_CRL_set1_nextUpdate(crl.get(), nextUpdate.get()) != 1) {
    throw std::runtime_error("Failed to set test CRL validity");
  }
  if (!revokedCertPem.empty()) {
    auto revokedCertBio = MakeMemBio(revokedCertPem.data(), static_cast<int>(revokedCertPem.size()));
    auto revokedCert = MakeX509(::PEM_read_bio_X509(revokedCertBio.get(), nullptr, nullptr, nullptr));
    std::unique_ptr<X509_REVOKED, decltype(&::X509_REVOKED_free)> revoked(::X509_REVOKED_new(), &::X509_REVOKED_free);
    std::unique_ptr<ASN1_TIME, decltype(&::ASN1_TIME_free)> revokedAt(::ASN1_TIME_new(), &::ASN1_TIME_free);
    if (!revoked || !revokedAt || ::X509_gmtime_adj(revokedAt.get(), -30) == nullptr ||
        ::X509_REVOKED_set_serialNumber(revoked.get(), ::X509_get_serialNumber(revokedCert.get())) != 1 ||
        ::X509_REVOKED_set_revocationDate(revoked.get(), revokedAt.get()) != 1 ||
        ::X509_CRL_add0_revoked(crl.get(), revoked.release()) != 1) {
      throw std::runtime_error("Failed to add test CRL entry");
    }
    if (::X509_CRL_sort(crl.get()) != 1) {
      throw std::runtime_error("Failed to sort test CRL");
    }
  }
  if (::X509_CRL_sign(crl.get(), key.get(), ::EVP_sha256()) <= 0) {
    throw std::runtime_error("Failed to sign test CRL");
  }
  auto output = MakeMemoryBio();
  if (::PEM_write_bio_X509_CRL(output.get(), crl.get()) != 1) {
    throw std::runtime_error("Failed to serialize test CRL");
  }
  char* data = nullptr;
  const long size = ::BIO_get_mem_data(output.get(), &data);
  if (size <= 0 || data == nullptr) {
    throw std::runtime_error("Test CRL memory BIO is empty");
  }
  return {data, static_cast<std::size_t>(size)};
}

std::string ConvertCrlPemToDer(std::string_view pem) {
  auto input = MakeMemBio(pem.data(), static_cast<int>(pem.size()));
  std::unique_ptr<X509_CRL, decltype(&::X509_CRL_free)> crl(
      ::PEM_read_bio_X509_CRL(input.get(), nullptr, nullptr, nullptr), &::X509_CRL_free);
  if (!crl) {
    throw std::runtime_error("Failed to parse test CRL PEM");
  }
  unsigned char* data = nullptr;
  const int size = ::i2d_X509_CRL(crl.get(), &data);
  if (size <= 0 || data == nullptr) {
    throw std::runtime_error("Failed to serialize test CRL DER");
  }
  auto freeData = [](unsigned char* ptr) { ::OPENSSL_free(ptr); };
  std::unique_ptr<unsigned char, decltype(freeData)> owned(data, freeData);
  return {reinterpret_cast<const char*>(owned.get()), static_cast<std::size_t>(size)};
}

// Installs the client certificate {certificate, key}, sent along with 'intermediateCertPem' unless empty.
void InstallClientCertificate(SslTestPair& pair, const std::pair<std::string, std::string>& certKey,
                              std::string_view intermediateCertPem = {}) {
  auto certBio = MakeMemBio(certKey.first.data(), static_cast<int>(certKey.first.size()));
  auto certificate = MakeX509(::PEM_read_bio_X509(certBio.get(), nullptr, nullptr, nullptr));
  auto keyBio = MakeMemBio(certKey.second.data(), static_cast<int>(certKey.second.size()));
  auto key = MakePKey(::PEM_read_bio_PrivateKey(keyBio.get(), nullptr, nullptr, nullptr));
  if (::SSL_use_certificate(pair.clientSsl.get(), certificate.get()) != 1 ||
      ::SSL_use_PrivateKey(pair.clientSsl.get(), key.get()) != 1) {
    throw std::runtime_error("Failed to install TLS client certificate");
  }
  if (!intermediateCertPem.empty()) {
    auto intermediateBio = MakeMemBio(intermediateCertPem.data(), static_cast<int>(intermediateCertPem.size()));
    auto intermediate = MakeX509(::PEM_read_bio_X509(intermediateBio.get(), nullptr, nullptr, nullptr));
    if (::SSL_add1_chain_cert(pair.clientSsl.get(), intermediate.get()) != 1) {
      throw std::runtime_error("Failed to install the intermediate certificate of the TLS client certificate");
    }
  }
}

std::string PeerCommonName(SSL* ssl) {
  const X509* certificate = ::SSL_get0_peer_certificate(ssl);
  if (certificate == nullptr) {
    throw std::runtime_error("No test peer certificate");
  }
  return test::SubjectCommonName(certificate);
}

struct RevocationDecision {
  TlsRevocationStatus status;
  int calls{0};
};

TlsRevocationStatus DecideCertificateStatus(TlsPeerCertificateView certificate, void* userContext) noexcept {
  auto& decision = *static_cast<RevocationDecision*>(userContext);
  ++decision.calls;
  return certificate.nativeCertificate == nullptr ? TlsRevocationStatus::NoOpinion : decision.status;
}

struct ControlledBioState {
  int readResult{-1};
  int writeResult{-1};
  int errnoValue{error::kWouldBlock};
  bool retryRead{false};
  bool retryWrite{false};
};

int ControlledBioCreate(BIO* bio) {
  BIO_set_init(bio, 1);
  BIO_set_data(bio, nullptr);
  return 1;
}

int ControlledBioDestroy(BIO* bio) {
  BIO_set_init(bio, 0);
  BIO_set_data(bio, nullptr);
  return 1;
}

long ControlledBioCtrl(BIO* bio [[maybe_unused]], int cmd, [[maybe_unused]] long num, [[maybe_unused]] void* ptr) {
  return (cmd == BIO_CTRL_FLUSH) ? 1 : 0;
}

int ControlledBioRead(BIO* bio, char* buf [[maybe_unused]], int len [[maybe_unused]]) {
  auto* state = static_cast<ControlledBioState*>(BIO_get_data(bio));
  if (state == nullptr) {
    return 0;
  }
  errno = state->errnoValue;
  BIO_clear_retry_flags(bio);
  if (state->retryRead) {
    BIO_set_retry_read(bio);
  }
  if (state->retryWrite) {
    BIO_set_retry_write(bio);
  }
  return state->readResult;
}

int ControlledBioWrite(BIO* bio, const char* buf [[maybe_unused]], int len [[maybe_unused]]) {
  auto* state = static_cast<ControlledBioState*>(BIO_get_data(bio));
  if (state == nullptr) {
    return 0;
  }
  errno = state->errnoValue;
  BIO_clear_retry_flags(bio);
  if (state->retryWrite) {
    BIO_set_retry_write(bio);
  }
  return state->writeResult;
}

BIO_METHOD* ControlledBioMethod() {
  static BIO_METHOD* method = [] {
    BIO_METHOD* created = BIO_meth_new(BIO_TYPE_SOURCE_SINK, "tls_transport_test_bio");
    BIO_meth_set_create(created, &ControlledBioCreate);
    BIO_meth_set_destroy(created, &ControlledBioDestroy);
    BIO_meth_set_ctrl(created, &ControlledBioCtrl);
    BIO_meth_set_read(created, &ControlledBioRead);
    BIO_meth_set_write(created, &ControlledBioWrite);
    return created;
  }();
  return method;
}

BIO* MakeControlledBio(ControlledBioState* state) {
  BIO* bio = BIO_new(ControlledBioMethod());
  if (bio == nullptr) {
    ADD_FAILURE() << "Failed to allocate test BIO";
    return nullptr;
  }
  BIO_set_data(bio, state);
  BIO_set_init(bio, 1);
  return bio;
}

void AttachControlledBios(SSL* ssl, ControlledBioState& readState, ControlledBioState& writeState) {
  BIO* readBio = MakeControlledBio(&readState);
  BIO* writeBio = MakeControlledBio(&writeState);
  ASSERT_NE(readBio, nullptr);
  ASSERT_NE(writeBio, nullptr);
  ::SSL_set_bio(ssl, readBio, writeBio);
}

bool PerformHandshake(SslTestPair& pair) {
  int serverRc = 0;
  std::thread serverThread([&] { serverRc = ::SSL_accept(pair.serverSsl.get()); });
  const int clientRc = ::SSL_connect(pair.clientSsl.get());
  serverThread.join();
  return (serverRc == 1) && (clientRc == 1);
}

}  // namespace

TEST(TLSRaiiTest, ShouldThrowBadAllocOnNullPtrs) {
  EXPECT_THROW(MakeBio(nullptr), std::bad_alloc);
  EXPECT_THROW(MakePKey(nullptr), std::bad_alloc);
  EXPECT_THROW(MakeX509(nullptr), std::bad_alloc);
}

TEST(TlsContextTest, CollectsHandshakeInfo) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  const auto start = std::chrono::steady_clock::now();
  ASSERT_TRUE(PerformHandshake(pair));

  TlsMetricsInternal metrics;
  bool tlsHandshakeEventEmitted = false;
  auto tlsInfo = FinalizeTlsHandshake(pair.serverSsl.get(), pair.serverFd.fd(), true, tlsHandshakeEventEmitted, {},
                                      start, metrics);
  EXPECT_EQ(tlsInfo.selectedAlpn(), "http/1.1");
  EXPECT_EQ(metrics.handshakesSucceeded.load(), 1U);
  EXPECT_EQ(metrics.alpnDistribution[RawChars32("http/1.1")], 1U);
  EXPECT_EQ(metrics.versionCounts.size(), 1U);
  EXPECT_EQ(metrics.cipherCounts.size(), 1U);
  EXPECT_EQ(metrics.handshakeDurationCount.load(), 1U);
  EXPECT_EQ(metrics.handshakeDurationMaxNs.load(), metrics.handshakeDurationTotalNs.load());
}

TEST(TlsContextTest, StaplesCachedOcspResponseWhenClientRequestsIt) {
  const std::string responseDer = MakeSuccessfulOcspResponseDer();
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile responseFile(tmpDir, responseDer);
  const auto chain = test::MakeCertificateChain("localhost");
  TLSConfig cfg = MakeTlsConfig({"http/1.1"}, false);
  cfg.withCertPem(chain.leafCertPem).withKeyPem(chain.leafKeyPem);
  cfg.withTlsOcspStapleFile(responseFile.filePath().string());
  SslTestPair pair(std::move(cfg), {"http/1.1"});
  ASSERT_EQ(::SSL_set_tlsext_status_type(pair.clientSsl.get(), TLSEXT_STATUSTYPE_ocsp), 1);

  ASSERT_TRUE(PerformHandshake(pair));

  const unsigned char* stapled = nullptr;
  const long stapledSize = ::SSL_get_tlsext_status_ocsp_resp(pair.clientSsl.get(), static_cast<void*>(&stapled));
  ASSERT_EQ(stapledSize, static_cast<long>(responseDer.size()));
  ASSERT_NE(stapled, nullptr);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(stapled), responseDer.size()), responseDer);
}

TEST(TlsContextTest, RejectsInvalidOrMissingOcspResponseAtContextCreation) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile invalidFile(tmpDir, "not-an-ocsp-response");
  test::ScopedTempFile emptyFile(tmpDir, "");
  test::ScopedTempFile failedResponseFile(tmpDir, MakeOcspResponseDer(OCSP_RESPONSE_STATUS_TRYLATER));
  test::ScopedTempFile trailingDataFile(tmpDir, MakeSuccessfulOcspResponseDer() + "trailing");
  test::ScopedTempFile oversizedFile(tmpDir, std::string((1U << 20U) + 1U, 'x'));
  TLSConfig cfg = MakeTlsConfig({}, false);
  auto expectRejected = [&cfg](const std::filesystem::path& path) {
    cfg.withTlsOcspStapleFile(path.string());
    EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
    EXPECT_EQ(::ERR_peek_error(), 0U);
  };
  expectRejected(invalidFile.filePath());
  expectRejected(emptyFile.filePath());
  expectRejected(failedResponseFile.filePath());
  expectRejected(trailingDataFile.filePath());
  expectRejected(oversizedFile.filePath());
  expectRejected("/__aeronet_missing_ocsp_response__.der");
}

TEST(TlsContextTest, SniRouteCachesItsOwnOcspResponse) {
  const std::string responseDer = MakeSuccessfulOcspResponseDer();
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile responseFile(tmpDir, responseDer);
  const auto sniChain = test::MakeCertificateChain("api.example.com");
  TLSConfig cfg = MakeTlsConfig({"http/1.1"}, false);
  cfg.withTlsSniCertificateMemory("api.example.com", sniChain.leafCertPem, sniChain.leafKeyPem)
      .withTlsSniOcspStapleFile("api.example.com", responseFile.filePath().string());
  SslTestPair pair(std::move(cfg), {"http/1.1"});
  ASSERT_EQ(::SSL_set_tlsext_host_name(pair.clientSsl.get(), "api.example.com"), 1);
  ASSERT_EQ(::SSL_set_tlsext_status_type(pair.clientSsl.get(), TLSEXT_STATUSTYPE_ocsp), 1);

  ASSERT_TRUE(PerformHandshake(pair));

  const unsigned char* stapled = nullptr;
  const long stapledSize = ::SSL_get_tlsext_status_ocsp_resp(pair.clientSsl.get(), static_cast<void*>(&stapled));
  ASSERT_EQ(stapledSize, static_cast<long>(responseDer.size()));
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(stapled), responseDer.size()), responseDer);
}

// The default OCSP response was allocated in a pool replaced (and freed) when the SNI routes were built.
TEST(TlsContextTest, DefaultOcspResponseIsKeptWithSniCertificates) {
  const std::string responseDer = MakeSuccessfulOcspResponseDer();
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile responseFile(tmpDir, responseDer);
  auto sniCert = CertKeyCache::Get().serverA;
  const auto chain = test::MakeCertificateChain("localhost");
  TLSConfig cfg = MakeTlsConfig({"http/1.1"}, false);
  cfg.withCertPem(chain.leafCertPem).withKeyPem(chain.leafKeyPem);
  cfg.withTlsOcspStapleFile(responseFile.filePath().string());
  cfg.withTlsSniCertificateMemory("api.example.com", sniCert.first, sniCert.second);
  SslTestPair pair(std::move(cfg), {"http/1.1"});
  ASSERT_EQ(::SSL_set_tlsext_status_type(pair.clientSsl.get(), TLSEXT_STATUSTYPE_ocsp), 1);

  ASSERT_TRUE(PerformHandshake(pair));

  const unsigned char* stapled = nullptr;
  const long stapledSize = ::SSL_get_tlsext_status_ocsp_resp(pair.clientSsl.get(), static_cast<void*>(&stapled));
  ASSERT_EQ(stapledSize, static_cast<long>(responseDer.size()));
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(stapled), responseDer.size()), responseDer);
}

TEST(TlsContextTest, SniWildcardMatchesOneLabelAtADotBoundary) {
  auto makeConfig = [] {
    const auto& certificates = CertKeyCache::Get();
    TLSConfig cfg;
    cfg.enabled = true;
    cfg.withCertPem(certificates.localhost.first)
        .withKeyPem(certificates.localhost.second)
        .withTlsSniCertificateMemory("*.example.com", certificates.serverA.first, certificates.serverA.second);
    return cfg;
  };

  SslTestPair matching(makeConfig(), {});
  ASSERT_EQ(::SSL_set_tlsext_host_name(matching.clientSsl.get(), "api.example.com"), 1);
  ASSERT_TRUE(PerformHandshake(matching));
  EXPECT_EQ(PeerCommonName(matching.clientSsl.get()), "server-a");

  for (const char* nonMatchingName : {"notexample.com", "deep.api.example.com", "example.com"}) {
    SslTestPair nonMatching(makeConfig(), {});
    ASSERT_EQ(::SSL_set_tlsext_host_name(nonMatching.clientSsl.get(), nonMatchingName), 1);
    ASSERT_TRUE(PerformHandshake(nonMatching));
    EXPECT_EQ(PeerCommonName(nonMatching.clientSsl.get()), "localhost") << nonMatchingName;
  }
}

TEST(TlsContextTest, RevocationCallbackCanRejectVerifiedClientCertificate) {
  auto clientCert = CertKeyCache::Get().client;
  RevocationDecision decision{TlsRevocationStatus::Revoked};
  TLSConfig cfg = MakeTlsConfig({"http/1.1"}, false);
  cfg.requireClientCert = true;
  cfg.withTlsTrustedClientCert(clientCert.first).withTlsRevocationCallback(&DecideCertificateStatus, &decision);
  SslTestPair pair(std::move(cfg), {"http/1.1"});
  InstallClientCertificate(pair, clientCert);

  EXPECT_FALSE(PerformHandshake(pair));
  EXPECT_GT(decision.calls, 0);
  ::ERR_clear_error();
}

TEST(TlsContextTest, RevocationCallbackGoodOrNoOpinionAllowsVerifiedClientCertificate) {
  auto clientCert = CertKeyCache::Get().client;
  for (const TlsRevocationStatus status : {TlsRevocationStatus::Good, TlsRevocationStatus::NoOpinion}) {
    RevocationDecision decision{status};
    TLSConfig cfg = MakeTlsConfig({"http/1.1"}, false);
    cfg.requireClientCert = true;
    cfg.withTlsTrustedClientCert(clientCert.first).withTlsRevocationCallback(&DecideCertificateStatus, &decision);
    SslTestPair pair(std::move(cfg), {"http/1.1"});
    InstallClientCertificate(pair, clientCert);

    EXPECT_TRUE(PerformHandshake(pair));
    EXPECT_GT(decision.calls, 0);
  }
}

TEST(TlsContextTest, RevocationCallbackInvalidDecisionFailsClosed) {
  auto clientCert = CertKeyCache::Get().client;
  RevocationDecision decision{std::bit_cast<TlsRevocationStatus>(uint8_t{255})};
  TLSConfig cfg = MakeTlsConfig({"http/1.1"}, false);
  cfg.requireClientCert = true;
  cfg.withTlsTrustedClientCert(clientCert.first).withTlsRevocationCallback(&DecideCertificateStatus, &decision);
  SslTestPair pair(std::move(cfg), {"http/1.1"});
  InstallClientCertificate(pair, clientCert);

  EXPECT_FALSE(PerformHandshake(pair));
  EXPECT_GT(decision.calls, 0);
  ::ERR_clear_error();
}

TEST(TlsContextTest, RevocationSettingsWithoutClientVerificationFailClosed) {
  RevocationDecision decision{TlsRevocationStatus::Good};
  TLSConfig cfg = MakeTlsConfig({}, false);
  cfg.withTlsRevocationCallback(&DecideCertificateStatus, &decision);

  EXPECT_THROW(TlsContext{cfg}, std::invalid_argument);
}

TEST(TlsContextTest, MissingCrlFailsAtContextCreation) {
  TLSConfig cfg = MakeTlsConfig({}, false);
  cfg.requestClientCert = true;
  cfg.withTlsCrlFile("/__aeronet_missing_client_crl__.pem");

  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
  EXPECT_EQ(::ERR_peek_error(), 0U);
}

TEST(TlsContextTest, LoadsPemOrDerCrlAndEnablesLeafOrFullChainChecks) {
  auto clientCert = CertKeyCache::Get().client;
  const std::string crlPem = MakeCrlPem(clientCert);
  test::ScopedTempDir tmpDir;

  for (const std::string& crl : {crlPem, ConvertCrlPemToDer(crlPem)}) {
    test::ScopedTempFile crlFile(tmpDir, crl);
    for (const bool checkAll : {false, true}) {
      TLSConfig cfg = MakeTlsConfig({}, false);
      cfg.requestClientCert = true;
      cfg.withTlsTrustedClientCert(clientCert.first).withTlsCrlFile(crlFile.filePath().string(), checkAll);
      TlsContext context(cfg);
      auto* raw = reinterpret_cast<SSL_CTX*>(context.raw());
      const unsigned long flags = ::X509_VERIFY_PARAM_get_flags(::X509_STORE_get0_param(::SSL_CTX_get_cert_store(raw)));
      EXPECT_NE(flags & X509_V_FLAG_CRL_CHECK, 0U);
      if (checkAll) {
        EXPECT_NE(flags & X509_V_FLAG_CRL_CHECK_ALL, 0U);
      } else {
        EXPECT_EQ(flags & X509_V_FLAG_CRL_CHECK_ALL, 0U);
      }
    }
  }
}

TEST(TlsContextTest, CrlRejectsRevokedClientCertificate) {
  // The intermediate CA issuing the client certificate revokes it in its CRL. The same CA without the revocation is the
  // control: the handshake fails for the revocation alone.
  const auto chain = test::MakeCertificateChain("client.example.com");
  const std::pair<std::string, std::string> crlIssuer{chain.intermediateCertPem, chain.intermediateKeyPem};
  test::ScopedTempDir tmpDir;
  for (const bool revoke : {false, true}) {
    test::ScopedTempFile crlFile(tmpDir, MakeCrlPem(crlIssuer, revoke ? chain.leafCertPem : std::string_view{}));
    TLSConfig cfg = MakeTlsConfig({"http/1.1"}, false);
    cfg.requireClientCert = true;
    cfg.withTlsTrustedClientCert(chain.rootCertPem).withTlsCrlFile(crlFile.filePath().string());
    SslTestPair pair(std::move(cfg), {"http/1.1"});
    InstallClientCertificate(pair, {chain.leafCertPem, chain.leafKeyPem}, chain.intermediateCertPem);

    EXPECT_EQ(PerformHandshake(pair), !revoke);
    EXPECT_EQ(::SSL_get_verify_result(pair.serverSsl.get()), revoke ? X509_V_ERR_CERT_REVOKED : X509_V_OK);
    ::ERR_clear_error();
  }
}

TEST(TlsContextTest, AppliesHardenedContextDefaults) {
  TLSConfig cfg = MakeTlsConfig({}, false);
  TlsContext context(cfg);
  auto* raw = reinterpret_cast<SSL_CTX*>(context.raw());

  EXPECT_EQ(::SSL_CTX_get_min_proto_version(raw), TLS1_2_VERSION);
  EXPECT_NE(::SSL_CTX_get_options(raw) & SSL_OP_CIPHER_SERVER_PREFERENCE, 0U);
  EXPECT_EQ(::SSL_CTX_get_options(raw) & SSL_OP_ENABLE_KTLS, 0U);  // kTLS is opt-in
#ifdef SSL_OP_NO_RENEGOTIATION
  EXPECT_NE(::SSL_CTX_get_options(raw) & SSL_OP_NO_RENEGOTIATION, 0U);
#endif
}

#ifndef NDEBUG
TEST(TlsContextTest, DebugKeyLogWritesNssCompatibleSecretsToOwnerOnlyFile) {
  test::ScopedTempDir tmpDir;
  const std::filesystem::path keyLogPath = tmpDir.dirPath() / "tls.keys";
  TLSConfig cfg = MakeTlsConfig({"http/1.1"}, false);
  cfg.withTlsKeyLogFile(keyLogPath.string());
  SslTestPair pair(std::move(cfg), {"http/1.1"});

  ASSERT_TRUE(PerformHandshake(pair));

  std::ifstream keyLog(keyLogPath);
  ASSERT_TRUE(keyLog);
  const std::string contents{std::istreambuf_iterator<char>(keyLog), std::istreambuf_iterator<char>()};
  EXPECT_TRUE(contents.contains("CLIENT_HANDSHAKE_TRAFFIC_SECRET") ||
              contents.contains("SERVER_HANDSHAKE_TRAFFIC_SECRET"));
#ifdef AERONET_POSIX
  using Perms = std::filesystem::perms;
  const Perms permissions = std::filesystem::status(keyLogPath).permissions();
  EXPECT_EQ(permissions & (Perms::group_all | Perms::others_all), Perms::none);
#endif
}
#endif

TEST(TlsContextTest, StrictAlpnMismatchFlagsTheHandshakeObserver) {
  SslTestPair pair({"h2"}, {"http/1.1"}, true);
  TlsHandshakeObserver observer;
  ASSERT_EQ(SetTlsHandshakeObserver(pair.serverSsl.get(), &observer), 1);
  EXPECT_FALSE(PerformHandshake(pair));
  EXPECT_TRUE(observer.alpnStrictMismatch);
  ::ERR_clear_error();
}

#ifdef TLS1_3_VERSION
TEST(TlsContextTest, SupportsTls13VersionBounds) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.minVersion = TLSConfig::TLS_1_3;
  cfg.maxVersion = TLSConfig::TLS_1_3;
  EXPECT_NO_THROW(TlsContext{cfg});
}
#endif

TEST(TlsContextTest, InvalidKtlsModeThrows) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.withKtlsMode(
      std::bit_cast<TLSConfig::KtlsMode>(std::numeric_limits<std::underlying_type_t<TLSConfig::KtlsMode>>::max()));
  EXPECT_THROW(TlsContext{cfg}, std::invalid_argument);
}

TEST(TlsContextTest, InvalidMinVersionThrows) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.withTlsMinVersion("TLS1.1");
  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
}

TEST(TlsContextTest, InvalidMaxVersionThrows) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.withTlsMaxVersion("TLS1.1");

  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
}

TEST(TlsContextTest, ConfigureTlsProtocolBoundsAppliesAndValidatesBounds) {
  SslCtxPtr ctx(::SSL_CTX_new(::TLS_method()), &::SSL_CTX_free);
  ASSERT_NE(ctx, nullptr);

  // An unset maximum keeps the one of the context, that the OpenSSL configuration of the system may set (0: none).
  for (const int maxProto : {0, TLS1_2_VERSION}) {
    ASSERT_EQ(::SSL_CTX_set_max_proto_version(ctx.get(), maxProto), 1);
    ConfigureTlsProtocolBounds(ctx.get(), TLSConfig::Version{}, TLSConfig::Version{});
    EXPECT_EQ(::SSL_CTX_get_min_proto_version(ctx.get()), TLS1_2_VERSION);
    EXPECT_EQ(::SSL_CTX_get_max_proto_version(ctx.get()), maxProto);
  }

  ConfigureTlsProtocolBounds(ctx.get(), TLSConfig::TLS_1_2, TLSConfig::TLS_1_2);
  EXPECT_EQ(::SSL_CTX_get_min_proto_version(ctx.get()), TLS1_2_VERSION);
  EXPECT_EQ(::SSL_CTX_get_max_proto_version(ctx.get()), TLS1_2_VERSION);

#ifdef TLS1_3_VERSION
  ConfigureTlsProtocolBounds(ctx.get(), TLSConfig::TLS_1_3, TLSConfig::TLS_1_3);
  EXPECT_EQ(::SSL_CTX_get_min_proto_version(ctx.get()), TLS1_3_VERSION);
  EXPECT_EQ(::SSL_CTX_get_max_proto_version(ctx.get()), TLS1_3_VERSION);
#endif

  EXPECT_THROW(ConfigureTlsProtocolBounds(ctx.get(), TLSConfig::Version{1, 1}, TLSConfig::Version{}),
               std::runtime_error);
  EXPECT_THROW(ConfigureTlsProtocolBounds(ctx.get(), TLSConfig::TLS_1_2, TLSConfig::Version{1, 1}), std::runtime_error);
}

TEST(TlsContextTest, CipherPolicyAppliesPredefinedSuites) {
  auto certKey = CertKeyCache::Get().localhost;

  constexpr TLSConfig::CipherPolicy policies[]{
      TLSConfig::CipherPolicy::Modern,
      TLSConfig::CipherPolicy::Compatibility,
      TLSConfig::CipherPolicy::Legacy,
  };

  for (auto policy : policies) {
    TLSConfig cfg;
    cfg.enabled = true;
    cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
    cfg.withTlsCipherPolicy(policy);

    EXPECT_NO_THROW({
      TlsContext ctx(cfg);
      (void)ctx;
    }) << "policy="
       << static_cast<int>(policy);
  }
}

TEST(TlsContextTest, InvalidInMemoryPemThrows) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem("not-a-real-pem");
  cfg.withKeyPem("still-not-a-pem");

  try {
    TlsContext ctx(cfg);
    ADD_FAILURE() << "TlsContext construction should fail";
  } catch (const std::runtime_error& ex) {
    EXPECT_TRUE(std::string_view(ex.what()).starts_with("Failed to parse the in-memory TLS certificate: "))
        << ex.what();
  }
  EXPECT_EQ(::ERR_peek_error(), 0U);

  // A valid certificate with a malformed private key.
  cfg.withCertPem(CertKeyCache::Get().localhost.first);
  try {
    TlsContext ctx(cfg);
    ADD_FAILURE() << "TlsContext construction should fail";
  } catch (const std::runtime_error& ex) {
    EXPECT_TRUE(std::string_view(ex.what()).starts_with("Failed to parse the in-memory TLS private key: "))
        << ex.what();
  }
  EXPECT_EQ(::ERR_peek_error(), 0U);
}

TEST(TlsContextTest, MismatchedPrivateKeyFailsCheck) {
  auto certA = CertKeyCache::Get().serverA;
  auto certB = CertKeyCache::Get().serverB;
  ASSERT_FALSE(certA.first.empty());
  ASSERT_FALSE(certA.second.empty());
  ASSERT_FALSE(certB.first.empty());
  ASSERT_FALSE(certB.second.empty());
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certA.first);
  cfg.withKeyPem(certB.second);

  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
}

TEST(TlsContextTest, PrivateKeyCheckFailsWithMismatchedFiles) {
  auto certA = CertKeyCache::Get().serverA;
  auto certB = CertKeyCache::Get().serverB;
  ASSERT_FALSE(certA.first.empty());
  ASSERT_FALSE(certA.second.empty());
  ASSERT_FALSE(certB.second.empty());

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile certFile(tmpDir, certA.first);
  test::ScopedTempFile keyFile(tmpDir, certB.second);

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertFile(certFile.filePath().string());
  cfg.withKeyFile(keyFile.filePath().string());

  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
}

TEST(TlsContextTest, EmptyTrustedClientCertPemThrows) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.requestClientCert = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.withTlsTrustedClientCert("");

  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
}

TEST(TlsContextTest, InvalidTrustedClientCertPemThrows) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.requestClientCert = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.withTlsTrustedClientCert("not-a-cert");
  try {
    TlsContext ctx(cfg);
    ADD_FAILURE() << "TlsContext construction should fail";
  } catch (const std::runtime_error& ex) {
    EXPECT_TRUE(std::string_view(ex.what()).starts_with("Failed to parse a trusted TLS certificate: ")) << ex.what();
  }
  EXPECT_EQ(::ERR_peek_error(), 0U);

  // A valid certificate followed by a corrupted one.
  std::string corrupted = certKey.first;
  corrupted.insert(corrupted.find('\n') + 1, "!!");
  cfg.withoutTlsTrustedClientCert().withTlsTrustedClientCert(certKey.first + corrupted);
  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
  EXPECT_EQ(::ERR_peek_error(), 0U);
}

// Defense in depth: even if a TlsContext is built from a config that bypassed TLSConfig::validate()
// (requireClientCert set without requestClientCert), the context must still enforce client-cert
// verification rather than silently accepting certificate-less clients.
TEST(TlsContextTest, RequireClientCertEnforcesVerificationWithoutRequestFlag) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.requireClientCert = true;  // requestClientCert intentionally left false
  cfg.withTlsTrustedClientCert(certKey.first);

  TlsContext ctx(cfg);
  auto* raw = reinterpret_cast<SSL_CTX*>(ctx.raw());
  const int mode = ::SSL_CTX_get_verify_mode(raw);
  EXPECT_NE(static_cast<uint32_t>(mode) & SSL_VERIFY_PEER, 0);
  EXPECT_NE(static_cast<uint32_t>(mode) & SSL_VERIFY_FAIL_IF_NO_PEER_CERT, 0);
}

TEST(TlsContextTest, DisableCompressionFalseConfiguresSslCtx) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.disableCompression = false;

#ifdef SSL_OP_NO_COMPRESSION
  EXPECT_NO_THROW({
    TlsContext ctx(cfg);
    auto* raw = reinterpret_cast<SSL_CTX*>(ctx.raw());
    const unsigned long opts = ::SSL_CTX_get_options(raw);
    EXPECT_EQ((opts & SSL_OP_NO_COMPRESSION), 0U);
  });
#else
  GTEST_SKIP() << "OpenSSL built without SSL_OP_NO_COMPRESSION support";
#endif
}

TEST(TlsContextTest, MissingCertificateFilesThrow) {
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertFile("/__aeronet_missing_cert__.pem");
  cfg.withKeyFile("/__aeronet_missing_key__.pem");

  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
}

// A context may be built by a running event loop (configuration reload): its failure must name the faulty file and
// leave no error in the OpenSSL error queue of the thread, which would corrupt SSL_get_error() for its connections.
TEST(TlsContextTest, FileLoadFailureNamesTheFileAndLeavesNoOpenSslError) {
  const auto& certKey = CertKeyCache::Get().serverA;
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile certFile(tmpDir, certKey.first);
  test::ScopedTempFile keyFile(tmpDir, certKey.second);
  test::ScopedTempFile otherKeyFile(tmpDir, CertKeyCache::Get().serverB.second);
  test::ScopedTempFile garbageFile(tmpDir, "not a PEM file");

  const auto expectFailure = [](const TLSConfig& cfg, const std::string& expectedMessagePart) {
    try {
      TlsContext ctx(cfg);
      ADD_FAILURE() << "TlsContext construction should fail";
    } catch (const std::runtime_error& ex) {
      EXPECT_TRUE(std::string_view(ex.what()).contains(expectedMessagePart)) << ex.what();
    }
    EXPECT_EQ(::ERR_peek_error(), 0U);
  };

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertFile(garbageFile.filePath().string()).withKeyFile(keyFile.filePath().string());
  expectFailure(cfg, "Failed to load TLS certificate file '" + garbageFile.filePath().string() + "': ");

  cfg.withCertFile(certFile.filePath().string()).withKeyFile(garbageFile.filePath().string());
  expectFailure(cfg, "Failed to load TLS private key file '" + garbageFile.filePath().string() + "': ");

  // The key of another certificate.
  cfg.withKeyFile(otherKeyFile.filePath().string());
  expectFailure(cfg, "Failed to load TLS private key file '" + otherKeyFile.filePath().string() + "': ");

  cfg.withKeyFile("/__aeronet_missing_key__.pem");
  expectFailure(cfg, "Failed to load TLS private key file '/__aeronet_missing_key__.pem': ");

  // In-memory private key not matching its certificate.
  TLSConfig memoryCfg;
  memoryCfg.enabled = true;
  memoryCfg.withCertPem(certKey.first).withKeyPem(CertKeyCache::Get().serverB.second);
  expectFailure(memoryCfg, "Failed to use the in-memory TLS private key: ");
}

TEST(TlsContextTest, ChangedInputFileIsEmptyWithoutInputFile) {
  TlsContext ctx(MakeTlsConfig({"http/1.1"}, false));
  EXPECT_TRUE(ctx.changedInputFile().empty());
}

TEST(TlsContextTest, ChangedInputFileIgnoresFilesShadowedByInMemoryPems) {
  const auto& certKey = CertKeyCache::Get().localhost;
  const auto& sniCertKey = CertKeyCache::Get().serverA;
  test::ScopedTempDir tmpDir;
  const auto certPath = tmpDir.dirPath() / "cert.pem";
  test::WriteFile(certPath, certKey.first);

  // In-memory PEM pairs take precedence over the files, which are then not read.
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.withCertFile(certPath.string()).withKeyFile(certPath.string());
  cfg.withTlsSniCertificateMemory("api.example.com", sniCertKey.first, sniCertKey.second);
  TlsContext ctx(cfg);

  test::WriteFile(certPath, sniCertKey.first);
  EXPECT_TRUE(ctx.changedInputFile().empty());

  // Only a pair takes precedence: with a PEM certificate but no PEM key, the files are read.
  const auto keyPath = tmpDir.dirPath() / "key.pem";
  test::WriteFile(keyPath, sniCertKey.second);
  TLSConfig certPemOnlyCfg;
  certPemOnlyCfg.enabled = true;
  certPemOnlyCfg.withCertPem(certKey.first);
  certPemOnlyCfg.withCertFile(certPath.string()).withKeyFile(keyPath.string());
  TlsContext certPemOnlyCtx(certPemOnlyCfg);
  std::filesystem::last_write_time(keyPath, std::filesystem::last_write_time(keyPath) - std::chrono::hours{1});
  EXPECT_EQ(certPemOnlyCtx.changedInputFile(), keyPath.string());
}

TEST(TlsContextTest, ChangedInputFileDetectsFileRewrittenInPlace) {
  const auto& certKey = CertKeyCache::Get().serverA;
  // Another certificate of a different size: detected whatever the timestamp granularity of the file system.
  const auto& otherCertKey = CertKeyCache::Get().localhost;
  ASSERT_NE(certKey.first.size(), otherCertKey.first.size());

  test::ScopedTempDir tmpDir;
  const auto certPath = tmpDir.dirPath() / "cert.pem";
  const auto keyPath = tmpDir.dirPath() / "key.pem";
  test::WriteFile(certPath, certKey.first);
  test::WriteFile(keyPath, certKey.second);

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertFile(certPath.string()).withKeyFile(keyPath.string());
  TlsContext ctx(cfg);
  EXPECT_TRUE(ctx.changedInputFile().empty());

  test::WriteFile(certPath, otherCertKey.first);
  EXPECT_EQ(ctx.changedInputFile(), certPath.string());
}

TEST(TlsContextTest, ChangedInputFileDetectsAtomicReplacementWithSameContent) {
  const auto& certKey = CertKeyCache::Get().serverA;
  test::ScopedTempDir tmpDir;
  const auto certPath = tmpDir.dirPath() / "cert.pem";
  const auto keyPath = tmpDir.dirPath() / "key.pem";
  test::WriteFile(certPath, certKey.first);
  test::WriteFile(keyPath, certKey.second);

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertFile(certPath.string()).withKeyFile(keyPath.string());
  TlsContext ctx(cfg);

  // Same content and size, but a new file (inode).
  test::ReplaceFileAtomically(keyPath, certKey.second);
  EXPECT_EQ(ctx.changedInputFile(), keyPath.string());
}

TEST(TlsContextTest, ChangedInputFileFollowsSymlinkSwap) {
  const auto& certKey = CertKeyCache::Get().serverA;
  test::ScopedTempDir tmpDir;
  for (const char* version : {"v1", "v2"}) {
    std::filesystem::create_directory(tmpDir.dirPath() / version);
    test::WriteFile(tmpDir.dirPath() / version / "cert.pem", certKey.first);
    test::WriteFile(tmpDir.dirPath() / version / "key.pem", certKey.second);
  }
  // Same layout as a Kubernetes secret volume: the files are read through a link to the current version.
  const auto currentLink = tmpDir.dirPath() / "current";
  test::ReplaceSymlinkAtomically(currentLink, "v1");

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertFile((currentLink / "cert.pem").string()).withKeyFile((currentLink / "key.pem").string());
  TlsContext ctx(cfg);
  EXPECT_TRUE(ctx.changedInputFile().empty());

  test::ReplaceSymlinkAtomically(currentLink, "v2");
  EXPECT_EQ(ctx.changedInputFile(), (currentLink / "cert.pem").string());
}

TEST(TlsContextTest, ChangedInputFileDetectsRemovedFile) {
  test::ScopedTempDir tmpDir;
  const auto ocspPath = tmpDir.dirPath() / "ocsp.der";
  test::WriteFile(ocspPath, MakeSuccessfulOcspResponseDer());
  TLSConfig cfg = MakeTlsConfig({}, false);
  cfg.withTlsOcspStapleFile(ocspPath.string());
  TlsContext ctx(cfg);
  EXPECT_TRUE(ctx.changedInputFile().empty());

  std::filesystem::remove(ocspPath);
  EXPECT_EQ(ctx.changedInputFile(), ocspPath.string());
}

TEST(TlsContextTest, ChangedInputFileCoversEveryFileInput) {
  const auto& certificates = CertKeyCache::Get();
  test::ScopedTempDir tmpDir;
  const auto filePath = [&tmpDir](std::string_view name, std::string_view content) {
    auto path = tmpDir.dirPath() / name;
    test::WriteFile(path, content);
    return path;
  };
  const std::filesystem::path inputFiles[]{
      filePath("cert.pem", certificates.wildcard.first),
      filePath("key.pem", certificates.wildcard.second),
      filePath("ocsp.der", MakeSuccessfulOcspResponseDer()),
      filePath("crl.pem", MakeCrlPem(certificates.client)),
      // The files of the SNI certificate.
      filePath("sni-cert.pem", certificates.serverA.first),
      filePath("sni-key.pem", certificates.serverA.second),
      filePath("sni-ocsp.der", MakeSuccessfulOcspResponseDer()),
  };

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.requestClientCert = true;
  cfg.withCertFile(inputFiles[0].string()).withKeyFile(inputFiles[1].string());
  cfg.withTlsOcspStapleFile(inputFiles[2].string());
  cfg.withTlsTrustedClientCert(certificates.client.first).withTlsCrlFile(inputFiles[3].string());
  cfg.withTlsSniCertificateFiles("api.example.com", inputFiles[4].string(), inputFiles[5].string())
      .withTlsSniOcspStapleFile("api.example.com", inputFiles[6].string());

  for (const auto& path : inputFiles) {
    TlsContext ctx(cfg);
    EXPECT_TRUE(ctx.changedInputFile().empty());
    std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) - std::chrono::hours{1});
    EXPECT_EQ(ctx.changedInputFile(), path.string());
  }
}

TEST(TlsTransportTest, ReadWriteAndRetryHints) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));

  auto zeroWrite = transport.write(std::string_view{});
  EXPECT_EQ(zeroWrite.bytesProcessed, 0U);
  EXPECT_EQ(zeroWrite.want, TransportHint::None);

  SetNonBlocking(pair.serverFd.fd());
  char buf[16]{};
  auto wantRead = transport.read(buf, sizeof(buf));
  EXPECT_EQ(wantRead.bytesProcessed, 0U);
  EXPECT_EQ(wantRead.want, TransportHint::ReadReady);

  const std::string payload = "PING";
  const int written = ::SSL_write(pair.clientSsl.get(), payload.data(), static_cast<int>(payload.size()));
  ASSERT_EQ(written, static_cast<int>(payload.size()));
  auto readRes = transport.read(buf, sizeof(buf));
  EXPECT_EQ(readRes.want, TransportHint::None);
  EXPECT_EQ(readRes.bytesProcessed, payload.size());
  EXPECT_EQ(std::string_view(buf, readRes.bytesProcessed), std::string_view(payload));

  auto writeRes = transport.write("PONG");
  EXPECT_EQ(writeRes.want, TransportHint::None);
  EXPECT_EQ(writeRes.bytesProcessed, 4U);
  char clientBuf[8]{};
  const int clientRead = ::SSL_read(pair.clientSsl.get(), clientBuf, sizeof(clientBuf));
  ASSERT_EQ(clientRead, 4);
  EXPECT_EQ(std::string_view(clientBuf, 4), "PONG");

  ERR_put_error(ERR_LIB_SSL, 0, SSL_R_BAD_LENGTH, __FILE__, __LINE__);
  transport.logErrorIfAny();

  transport.shutdown();
  transport.shutdown();
}

namespace {

// Writes data through the client SSL object of the pair, whose socket is blocking.
void ClientWrite(SslTestPair& pair, std::string_view data) {
  std::size_t written = 0;
  ASSERT_EQ(::SSL_write_ex(pair.clientSsl.get(), data.data(), data.size(), &written), 1);
  ASSERT_EQ(written, data.size());
}

// Reads the bytes that the server end of the pair has received so far, without decrypting them.
std::string ReceiveRaw(SslTestPair& pair) {
  std::string raw(64, '\0');
  const auto nbRead = ::recv(pair.serverFd.fd(), raw.data(), raw.size(), 0);
  EXPECT_GT(nbRead, 0);
  raw.resize(static_cast<std::size_t>(std::max<ssize_t>(nbRead, 0)));
  return raw;
}

// Sends raw bytes to the server end of the pair, as the client would.
void SendRaw(SslTestPair& pair, std::string_view raw) {
  ASSERT_EQ(::send(pair.clientFd.fd(), raw.data(), raw.size(), 0), static_cast<ssize_t>(raw.size()));
}

}  // namespace

// The server SSL objects read ahead: the read stops once a socket read returned less than OpenSSL asked for and every
// record it brought is decrypted, without a socket read failing with EAGAIN (which would leave errno set: OpenSSL
// clears it before each socket read).
TEST(TlsTransportTest, ReadStopsAfterShortSocketReadWithoutEagain) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  // Several records, more than a socket read of OpenSSL: the first ones fill its read buffer.
  const std::string payload((3 * TlsTransport::kMaxRecordPlainSize) + 100, 'x');
  ClientWrite(pair, payload);
  std::string out(payload.size() + 1024, '\0');
  errno = 0;
  const auto res = transport.read(out.data(), out.size());
  EXPECT_EQ(errno, 0);
  EXPECT_EQ(res.want, TransportHint::None);
  ASSERT_EQ(res.bytesProcessed, payload.size());
  EXPECT_EQ(std::string_view(out).substr(0, res.bytesProcessed), payload);
  EXPECT_FALSE(transport.hasPendingReadData());

  // Nothing left: the next read fails with EAGAIN.
  const auto again = transport.read(out.data(), out.size());
  EXPECT_EQ(again.bytesProcessed, 0U);
  EXPECT_EQ(again.want, TransportHint::ReadReady);
}

// A read stopped by its buffer, after the socket read that drained the socket: the next read returns the rest of the
// buffered record and stops there too.
TEST(TlsTransportTest, ShortSocketReadStopsTheNextReadToo) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  ClientWrite(pair, "hello world");
  char buf[16]{};
  const auto first = transport.read(buf, 4);
  ASSERT_EQ(first.bytesProcessed, 4U);
  EXPECT_EQ(std::string_view(buf, 4), "hell");
  EXPECT_TRUE(transport.hasPendingReadData());

  errno = 0;
  const auto second = transport.read(buf, sizeof(buf));
  EXPECT_EQ(errno, 0);
  EXPECT_EQ(second.want, TransportHint::None);
  ASSERT_EQ(second.bytesProcessed, 7U);
  EXPECT_EQ(std::string_view(buf, 7), "o world");
  EXPECT_FALSE(transport.hasPendingReadData());
}

TEST(TlsTransportTest, ReleaseBuffersOfIdleConnection) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));
  // The transport has not seen the handshake complete yet.
  EXPECT_FALSE(transport.releaseBuffers());

  char buf[16]{};
  ClientWrite(pair, "ping");
  ASSERT_EQ(transport.read(buf, sizeof(buf)).bytesProcessed, 4U);
  EXPECT_TRUE(transport.releaseBuffers());
  EXPECT_TRUE(transport.releaseBuffers());

  // Allocated again by the next read and write.
  ClientWrite(pair, "again");
  const auto res = transport.read(buf, sizeof(buf));
  ASSERT_EQ(res.bytesProcessed, 5U);
  EXPECT_EQ(std::string_view(buf, 5), "again");
  ASSERT_TRUE(transport.releaseBuffers());
  const auto writeRes = transport.write("pong");
  EXPECT_EQ(writeRes.want, TransportHint::None);
  EXPECT_EQ(writeRes.bytesProcessed, 4U);
  char clientBuf[8]{};
  ASSERT_EQ(::SSL_read(pair.clientSsl.get(), clientBuf, sizeof(clientBuf)), 4);
  EXPECT_EQ(std::string_view(clientBuf, 4), "pong");
  EXPECT_TRUE(transport.releaseBuffers());
}

TEST(TlsTransportTest, ReleaseBuffersKeepsDecryptedDataNotReadYet) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  ClientWrite(pair, "hello world");
  char buf[16]{};
  ASSERT_EQ(transport.read(buf, 4).bytesProcessed, 4U);
  EXPECT_FALSE(transport.releaseBuffers());
  ASSERT_EQ(transport.read(buf, sizeof(buf)).bytesProcessed, 7U);
  EXPECT_EQ(std::string_view(buf, 7), "o world");
  EXPECT_TRUE(transport.releaseBuffers());
}

// A record received in pieces: neither its partial header nor its header without its body may be released. OpenSSL
// before 3.0.14 freed the buffer of the latter (CVE-2024-4741).
TEST(TlsTransportTest, ReleaseBuffersKeepsPartiallyReceivedRecord) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));
  char buf[16]{};
  ASSERT_EQ(transport.read(buf, sizeof(buf)).want, TransportHint::ReadReady);  // completes the handshake

  ClientWrite(pair, "hello");
  const std::string record = ReceiveRaw(pair);
  static constexpr std::size_t kRecordHeaderSize = 5;
  ASSERT_GT(record.size(), kRecordHeaderSize);
  EXPECT_FALSE(transport.holdsInput());

  SendRaw(pair, std::string_view(record).substr(0, 3));
  EXPECT_EQ(transport.read(buf, sizeof(buf)).want, TransportHint::ReadReady);
  EXPECT_TRUE(transport.holdsInput());
  EXPECT_FALSE(transport.hasPendingReadData());  // only new bytes of the socket complete the record
  EXPECT_FALSE(transport.releaseBuffers());

  SendRaw(pair, std::string_view(record).substr(3, kRecordHeaderSize - 3));
  EXPECT_EQ(transport.read(buf, sizeof(buf)).want, TransportHint::ReadReady);
  EXPECT_TRUE(transport.holdsInput());
  EXPECT_FALSE(transport.hasPendingReadData());
  EXPECT_FALSE(transport.releaseBuffers());

  SendRaw(pair, std::string_view(record).substr(kRecordHeaderSize));
  const auto res = transport.read(buf, sizeof(buf));
  ASSERT_EQ(res.bytesProcessed, 5U);
  EXPECT_EQ(std::string_view(buf, 5), "hello");
  EXPECT_FALSE(transport.holdsInput());
  EXPECT_TRUE(transport.releaseBuffers());
}

TEST(TlsTransportTest, ReleaseBuffersKeepsPartiallyWrittenRecord) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));
  char buf[16]{};
  ASSERT_EQ(transport.read(buf, sizeof(buf)).want, TransportHint::ReadReady);  // completes the handshake

  // More than the socket buffers: the write blocks with a record left in the write buffer of OpenSSL.
  const std::string payload(8UL << 20U, 'w');
  const auto res = transport.write(payload);
  ASSERT_EQ(res.want, TransportHint::WriteReady);
  ASSERT_LT(res.bytesProcessed, payload.size());
  EXPECT_FALSE(transport.releaseBuffers());
}

TEST(TlsTransportTest, HandshakeSyscallWriteFatalSetsError) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ControlledBioState readState{};
  readState.errnoValue = EBADF;
  ControlledBioState writeState{};
  writeState.errnoValue = EBADF;
  AttachControlledBios(pair.serverSsl.get(), readState, writeState);
  pair.serverFd.close();
  TlsTransport transport(std::move(pair.serverSsl));
  ERR_clear_error();
  errno = EBADF;
  auto res = transport.write("X");
  EXPECT_EQ(res.want, TransportHint::Error);
  EXPECT_EQ(res.bytesProcessed, 0U);
}

TEST(TlsTransportTest, ReadReportsReadReadyOnSslSyscallEagain) {
  // Construct a transport with a controlled BIO that simulates SSL_ERROR_SYSCALL with errno==EAGAIN
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  // Attach controlled bios where read returns -1 and sets errno to EAGAIN and marks retry
  ControlledBioState readState{};
  readState.readResult = -1;
  readState.errnoValue = error::kWouldBlock;
  readState.retryRead = false;  // SSL_ERROR_SYSCALL path uses errno, not BIO retry flags

  ControlledBioState writeState{};
  writeState.writeResult = 0;

  AttachControlledBios(pair.serverSsl.get(), readState, writeState);
  TlsTransport transport(std::move(pair.serverSsl));

  char buf[8];
  auto res = transport.read(buf, sizeof(buf));
  // Should report would-block (read ready) rather than error
  EXPECT_EQ(res.want, TransportHint::ReadReady);

  // Now test the WANT_WRITE path: create a fresh pair where BIO indicates a write retry
  SslTestPair pair2({"http/1.1"}, {"http/1.1"});
  ControlledBioState r2{};
  r2.readResult = -1;
  r2.errnoValue = 0;
  r2.retryRead = false;
  r2.retryWrite = true;
  ControlledBioState w2{};
  w2.writeResult = -1;
  w2.errnoValue = 0;
  w2.retryWrite = true;
  AttachControlledBios(pair2.serverSsl.get(), r2, w2);
  TlsTransport transport2(std::move(pair2.serverSsl));
  char buf2[8];
  ERR_clear_error();
  errno = 0;
  auto res2 = transport2.read(buf2, sizeof(buf2));
  // Debug output for failing investigation
  EXPECT_TRUE(res2.want == TransportHint::WriteReady || res2.want == TransportHint::ReadReady);
}

TEST(TlsTransportLogTest, SslSyscallEagainShouldReturnReadReady) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  // Perform a real handshake so the transport read path will call SSL_read_ex
  ASSERT_TRUE(PerformHandshake(pair));

  ControlledBioState readState{};
  readState.readResult = -1;
  readState.errnoValue = error::kWouldBlock;
  readState.retryRead = false;
  ControlledBioState writeState{};
  writeState.writeResult = 0;
  AttachControlledBios(pair.serverSsl.get(), readState, writeState);
  TlsTransport transport(std::move(pair.serverSsl));

  ERR_clear_error();
  errno = 0;
  char buf[8];
  auto res = transport.read(buf, sizeof(buf));

  EXPECT_EQ(res.want, TransportHint::ReadReady);
}

TEST(TlsTransportLogTest, ControlledBioSslReadErrorMapping) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ControlledBioState readState{};
  readState.readResult = -1;
  readState.errnoValue = error::kWouldBlock;
  readState.retryRead = false;
  ControlledBioState writeState{};
  writeState.writeResult = 0;
  AttachControlledBios(pair.serverSsl.get(), readState, writeState);

  char buf[8];
  int outLen = 0;
  errno = 0;
  int rc = ::SSL_read_ex(pair.serverSsl.get(), buf, sizeof(buf), reinterpret_cast<size_t*>(&outLen));
  int err_with_rc = ::SSL_get_error(pair.serverSsl.get(), rc);
  int err_with_zero = ::SSL_get_error(pair.serverSsl.get(), 0);

  // Ensure we observed the failing rc and some mapping
  EXPECT_NE(err_with_rc, 0);
  EXPECT_NE(err_with_zero, 0);
}

TEST(TlsTransportWriteHintTest, ReadReportsWriteReadyWhenWantWrite) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});

  ControlledBioState readState{};
  readState.readResult = -1;
  readState.errnoValue = 0;
  readState.retryRead = false;
  readState.retryWrite = true;

  ControlledBioState writeState{};
  writeState.writeResult = -1;
  writeState.errnoValue = 0;
  writeState.retryWrite = true;

  AttachControlledBios(pair.serverSsl.get(), readState, writeState);
  TlsTransport transport(std::move(pair.serverSsl));

  char buf[8];
  ERR_clear_error();
  errno = 0;
  auto res = transport.read(buf, sizeof(buf));
  EXPECT_TRUE(res.want == TransportHint::WriteReady || res.want == TransportHint::ReadReady);
}

TEST(TlsTransportTest, SyscallDuringReadWithErrnoZeroRetried) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SSL* rawSsl = pair.serverSsl.get();
  TlsTransport transport(std::move(pair.serverSsl));
  ControlledBioState readState{};
  readState.errnoValue = 0;
  ControlledBioState writeState{};
  writeState.errnoValue = 0;
  AttachControlledBios(rawSsl, readState, writeState);
  pair.serverFd.close();
  char tmp[1]{};
  ERR_clear_error();
  errno = 0;
  auto res = transport.read(tmp, sizeof(tmp));
  EXPECT_EQ(res.want, TransportHint::ReadReady);
  EXPECT_EQ(res.bytesProcessed, 0U);
}

TEST(TlsTransportTest, SyscallDuringReadFatalSetsErrorHint) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SSL* rawSsl = pair.serverSsl.get();
  TlsTransport transport(std::move(pair.serverSsl));
  ControlledBioState readState{};
  readState.errnoValue = EBADF;
  ControlledBioState writeState{};
  writeState.errnoValue = EBADF;
  AttachControlledBios(rawSsl, readState, writeState);
  pair.serverFd.close();
  char tmp[1]{};
  ERR_clear_error();
  errno = EBADF;
  auto res = transport.read(tmp, sizeof(tmp));
  EXPECT_EQ(res.want, TransportHint::Error);
  EXPECT_EQ(res.bytesProcessed, 0U);
}

TEST(TlsTransportTest, SyscallDuringWriteWithErrnoZeroRetried) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SSL* rawSsl = pair.serverSsl.get();
  TlsTransport transport(std::move(pair.serverSsl));
  ControlledBioState readState{};
  readState.errnoValue = 0;
  ControlledBioState writeState{};
  writeState.errnoValue = 0;
  AttachControlledBios(rawSsl, readState, writeState);
  pair.serverFd.close();
  ERR_clear_error();
  errno = 0;
  auto res = transport.write("ping");
  EXPECT_TRUE(res.want == TransportHint::WriteReady || res.want == TransportHint::Error);
  EXPECT_EQ(res.bytesProcessed, 0U);
}

// Regression tests for a rare truncated-body flake on large TLS transfers.
//
// The OpenSSL error queue is per-thread, shared by every SSL connection driven by one
// event-loop thread. SSL_get_error() consults ERR_peek_error() *before* the WANT_READ /
// WANT_WRITE state, so if any operation returns a fatal error but leaves that error on the
// queue, the *next* connection's would-block SSL_read/SSL_write is misread as a fatal
// SSL_ERROR_SSL. On the write path that made flushUserSpaceTlsBuffer drop the still-pending
// TLS record and close the connection, so a large response arrived short by ~one 16 KiB
// record. The fix is not to paper over a dirty queue before each op, but to make every
// TlsTransport operation drain (log + consume) the error it inspected, so no fatal path ever
// leaves the shared queue dirty. These tests assert that invariant: after a fatal error the
// queue is empty. A plaintext peer hitting the TLS port (like the test-server readiness probe)
// is the canonical poisoner — its handshake fails with "unexpected eof / http request".
TEST(TlsTransportTest, FatalHandshakeErrorDrainsSharedErrorQueue) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  // Speak plaintext HTTP to the TLS server: the first "record" byte 'G' is not a TLS record
  // type, so SSL_do_handshake fails with a queued SSL_R_HTTP_REQUEST / wrong-version error.
  // The peer socket stays open, so the server's alert write does not raise SIGPIPE.
  static constexpr std::string_view kHttpNoise = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
  ASSERT_EQ(::send(pair.clientFd.fd(), kHttpNoise.data(), kHttpNoise.size(), 0),
            static_cast<ssize_t>(kHttpNoise.size()));
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  ERR_clear_error();  // clean baseline
  char buf[16];
  auto res = transport.read(buf, sizeof(buf));  // drives the failing handshake
  EXPECT_EQ(res.want, TransportHint::Error);
  EXPECT_EQ(ERR_peek_error(), 0UL) << "fatal handshake must not leak onto the shared error queue";
}

TEST(TlsTransportTest, FatalReadErrorDrainsSharedErrorQueue) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));

  // Inject a complete but cryptographically-invalid application_data record straight onto the
  // server socket (bypassing the client SSL). The AEAD tag check fails, so SSL_read_ex returns
  // SSL_ERROR_SSL and queues a "bad record mac" error. 17-byte payload = the TLS 1.3 minimum
  // (1 content-type byte + 16-byte tag).
  static constexpr unsigned char kBadRecord[]{
      0x17, 0x03, 0x03, 0x00, 0x11, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
  };
  ASSERT_EQ(::send(pair.clientFd.fd(), kBadRecord, sizeof(kBadRecord), 0), static_cast<ssize_t>(sizeof(kBadRecord)));
  SetNonBlocking(pair.serverFd.fd());

  ERR_clear_error();  // clean baseline
  char buf[64];
  auto res = transport.read(buf, sizeof(buf));
  EXPECT_EQ(res.want, TransportHint::Error);
  EXPECT_EQ(ERR_peek_error(), 0UL) << "fatal read error must not leak onto the shared error queue";
}

// A peer closing without close_notify, after the handshake or during it (a TCP probe of a TLS port), fails the read
// but is logged at the debug level only: many peers do it.
TEST(TlsTransportTest, CloseWithoutCloseNotifyIsLoggedAtDebugLevel) {
  for (const bool handshakeDone : {false, true}) {
    for (const log::level::level_enum lvl : {log::level::info, log::level::debug}) {
      SCOPED_TRACE(testing::Message() << "handshake done " << handshakeDone << ", level " << static_cast<int>(lvl));
      SslTestPair pair({"http/1.1"}, {"http/1.1"});
      if (handshakeDone) {
        ASSERT_TRUE(PerformHandshake(pair));
      }
      TlsTransport transport(std::move(pair.serverSsl));
      // The peer stays open for the alert that the server may write.
      ASSERT_EQ(::shutdown(pair.clientFd.fd(), SHUT_WR), 0);
      SetNonBlocking(pair.serverFd.fd());

      const test::ScopedLogLevel scopedLevel(lvl);
      test::LogCapture capture;
      char buf[16];
      EXPECT_EQ(transport.read(buf, sizeof(buf)).want, TransportHint::Error);
      const std::string logs = capture.take();
      EXPECT_EQ(ERR_peek_error(), 0UL);
      if constexpr (test::LogCapture::kCapturesLogs) {
        EXPECT_EQ(logs.contains("unexpected eof while reading"), lvl == log::level::debug) << logs;
      }
    }
  }
}

TEST(TlsTransportTest, SyscallDuringWriteFatalSetsErrorHint) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SSL* rawSsl = pair.serverSsl.get();
  TlsTransport transport(std::move(pair.serverSsl));
  ControlledBioState readState{};
  readState.errnoValue = EBADF;
  ControlledBioState writeState{};
  writeState.errnoValue = EBADF;
  AttachControlledBios(rawSsl, readState, writeState);
  pair.serverFd.close();
  ERR_clear_error();
  errno = EBADF;
  auto res = transport.write("ping");
  EXPECT_EQ(res.want, TransportHint::Error);
  EXPECT_EQ(res.bytesProcessed, 0U);
}

// Once the peer sent its close_notify, SSL_get_error() reports a failed socket write as SSL_ERROR_ZERO_RETURN before
// OpenSSL 3.2 (later versions queue a system error, reported as SSL_ERROR_SYSCALL): an orderly close for a read, but a
// fatal error for a write, whose data is lost.
TEST(TlsTransportTest, FailedWriteAfterCloseNotifyIsAnError) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SSL* rawSsl = pair.serverSsl.get();
  TlsTransport transport(std::move(pair.serverSsl));
  SetNonBlocking(pair.serverFd.fd());
  ASSERT_GE(::SSL_shutdown(pair.clientSsl.get()), 0);
  char buf[16];
  const TransportResult readRes = transport.read(buf, sizeof(buf));
  EXPECT_EQ(readRes.want, TransportHint::None);
  EXPECT_EQ(readRes.bytesProcessed, 0U);
  ASSERT_NE(::SSL_get_shutdown(rawSsl) & SSL_RECEIVED_SHUTDOWN, 0);  // NOLINT(bugprone-signed-bitwise)

  ControlledBioState readState{};
  ControlledBioState writeState{};
  // As a failing socket: -1, not 0, which OpenSSL 3.2 to 3.5.7 takes for a successful write.
  writeState.writeResult = -1;
  writeState.errnoValue = EPIPE;
  AttachControlledBios(rawSsl, readState, writeState);
  const TransportResult writeRes = transport.write("ping");
  EXPECT_EQ(writeRes.want, TransportHint::Error);
  EXPECT_EQ(writeRes.bytesProcessed, 0U);
  EXPECT_EQ(::ERR_peek_error(), 0UL) << "fatal write error must not leak onto the shared error queue";
}

TEST(TlsTransportTest, SuccessfulReadReturnsData) {
  // Covers the success path in TlsTransport::read
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));
  // Server SSL objects read ahead: the read decrypts records until the socket would block.
  SetNonBlocking(pair.serverFd.fd());

  // Client writes data that server will read
  const std::string payload = "Hello from client";
  const int written = ::SSL_write(pair.clientSsl.get(), payload.data(), static_cast<int>(payload.size()));
  ASSERT_EQ(written, static_cast<int>(payload.size()));

  char buf[64]{};
  auto readRes = transport.read(buf, sizeof(buf));
  // This should hit the successful SSL_read_ex path and return immediately
  EXPECT_EQ(readRes.want, TransportHint::None);
  EXPECT_EQ(readRes.bytesProcessed, payload.size());
  EXPECT_EQ(std::string_view(buf, readRes.bytesProcessed), payload);
}

// OpenSSL reports a fatal read error once: in its error state, a later SSL_read_ex fails without queuing any error,
// which SSL_get_error() takes for a read that would block. The transport keeps reporting the error instead: its caller
// would wait for the socket to become readable, which its hang-up reports at once, in a busy loop until a deadline.
TEST(TlsTransportTest, ReadsAfterAFatalReadErrorKeepFailing) {
  for (const bool readAhead : {true, false}) {
    SslTestPair pair({"http/1.1"}, {"http/1.1"});
    ASSERT_TRUE(PerformHandshake(pair));
    // The server SSL object reads ahead, not the client one. Their peer stops sending without close_notify, so that the
    // read fails with "unexpected eof while reading". Half-closed only: the alert that OpenSSL sends then raises no
    // SIGPIPE.
    TlsTransport transport(std::move(readAhead ? pair.serverSsl : pair.clientSsl));
    ASSERT_TRUE(SetNonBlocking((readAhead ? pair.serverFd : pair.clientFd).fd()));
    ASSERT_TRUE(ShutdownWrite((readAhead ? pair.clientFd : pair.serverFd).fd()));
    ERR_clear_error();
    char buf[16];
    for (int readIdx = 0; readIdx < 3; ++readIdx) {
      const TransportResult res = transport.read(buf, sizeof(buf));
      EXPECT_EQ(res.bytesProcessed, 0U) << readAhead << ' ' << readIdx;
      EXPECT_EQ(res.want, TransportHint::Error) << readAhead << ' ' << readIdx;
    }
    EXPECT_EQ(ERR_peek_error(), 0UL) << readAhead;
  }
}

// Like a socket write, a write of more than a record writes them all, until the socket would block: SSL_write_ex
// returns after the first one (partial writes), and its caller would wait for a writability that it already has.
TEST(TlsTransportTest, WriteOfSeveralRecordsWritesThemAll) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  // Room for the whole payload in the socket buffers, that macOS does not give to a socket pair by default.
  static constexpr int kBufferSize = 512 * 1024;
  // NOLINTBEGIN(misc-include-cleaner) sys/socket.h is the correct header for SOL_SOCKET, SO_SNDBUF and SO_RCVBUF
  ASSERT_EQ(::setsockopt(pair.serverFd.fd(), SOL_SOCKET, SO_SNDBUF, &kBufferSize, sizeof(kBufferSize)), 0);
  ASSERT_EQ(::setsockopt(pair.clientFd.fd(), SOL_SOCKET, SO_RCVBUF, &kBufferSize, sizeof(kBufferSize)), 0);
  // NOLINTEND(misc-include-cleaner)
  ASSERT_TRUE(SetNonBlocking(pair.serverFd.fd()));
  TlsTransport transport(std::move(pair.serverSsl));
  std::string payload(4UL * TlsTransport::kMaxRecordPlainSize, '\0');
  for (std::size_t pos = 0; pos < payload.size(); ++pos) {
    payload[pos] = static_cast<char>('a' + (pos % 26U));
  }
  for (const bool emptySecondBuffer : {false, true}) {
    const TransportResult res =
        emptySecondBuffer ? transport.write(payload, std::string_view{}) : transport.write(payload);
    EXPECT_EQ(res.want, TransportHint::None) << emptySecondBuffer;
    ASSERT_EQ(res.bytesProcessed, payload.size()) << emptySecondBuffer;
    std::string received;
    char buf[TlsTransport::kMaxRecordPlainSize];
    for (std::size_t nbRead = 0; received.size() < payload.size(); received.append(buf, nbRead)) {
      ASSERT_EQ(::SSL_read_ex(pair.clientSsl.get(), buf, sizeof(buf), &nbRead), 1) << emptySecondBuffer;
    }
    EXPECT_EQ(received, payload) << emptySecondBuffer;
  }
}

TEST(TlsHandshakeTest, FinalizeTlsHandshakeLogsHandshake) {
  // Covers the logging path in collectAndLogTlsHandshake (line 64)
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));

  auto start = std::chrono::steady_clock::now();
  TlsMetricsInternal metrics{};

  // Call with logHandshake=true to cover the logging branch
  bool tlsHandshakeEventEmitted = false;
  auto tlsInfo = FinalizeTlsHandshake(pair.serverSsl.get(), pair.serverFd.fd(), true, tlsHandshakeEventEmitted, {},
                                      start, metrics);

  EXPECT_EQ(tlsInfo.selectedAlpn(), "http/1.1");
  EXPECT_FALSE(tlsInfo.negotiatedCipher().empty());
  EXPECT_FALSE(tlsInfo.negotiatedVersion().empty());
  EXPECT_TRUE(tlsInfo.peerSubject().empty());
  EXPECT_EQ(metrics.handshakesSucceeded.load(), 1U);
}

TEST(TlsHandshakeTest, CollectTlsHandshakeInfoBeforeHandshake) {
  // Covers the branches where SSL has not completed handshake yet: no ALPN selected,
  // no negotiated cipher/version and no peer certificate.
  SslTestPair pair({"http/1.1"}, {"http/1.1"});

  // Do NOT perform the handshake - inspect the values collected from an unnegotiated SSL
  auto start = std::chrono::steady_clock::now();
  TlsMetricsInternal metrics{};

  bool tlsHandshakeEventEmitted = false;
  auto tlsInfo = FinalizeTlsHandshake(pair.serverSsl.get(), pair.serverFd.fd(), false, tlsHandshakeEventEmitted, {},
                                      start, metrics);

  // Before handshake, ALPN and peer subject should be empty. Cipher/version may be present
  // (derived from the SSL_METHOD) so we don't assert on them.
  EXPECT_TRUE(tlsInfo.selectedAlpn().empty());
  EXPECT_TRUE(tlsInfo.peerSubject().empty());
  EXPECT_EQ(metrics.handshakesSucceeded.load(), 1U);
}

TEST(TlsHandshakeTest, CollectTlsHandshakeInfoNoAlpn) {
  // Server configured with no ALPN (empty list) should produce empty selectedAlpn after handshake
  SslTestPair pair({}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));

  TlsMetricsInternal metrics{};
  bool tlsHandshakeEventEmitted = false;
  auto tlsInfo = FinalizeTlsHandshake(pair.serverSsl.get(), pair.serverFd.fd(), false, tlsHandshakeEventEmitted, {},
                                      std::chrono::steady_clock::now(), metrics);

  EXPECT_TRUE(tlsInfo.selectedAlpn().empty());
  EXPECT_FALSE(tlsInfo.negotiatedCipher().empty());
  EXPECT_FALSE(tlsInfo.negotiatedVersion().empty());
}

TEST(TlsHandshakeTest, PeerSubjectNonEmptyAfterHandshake) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});

  // Create a client certificate and attach it to the client SSL so the server
  // can observe a peer certificate during handshake.
  auto clientCertKey = CertKeyCache::Get().client;
  ASSERT_FALSE(clientCertKey.first.empty());
  ASSERT_FALSE(clientCertKey.second.empty());

  auto certBio = MakeMemBio(clientCertKey.first.data(), static_cast<int>(clientCertKey.first.size()));
  auto xcert = MakeX509(::PEM_read_bio_X509(certBio.get(), nullptr, nullptr, nullptr));
  ASSERT_NE(xcert, nullptr);

  auto keyBio = MakeMemBio(clientCertKey.second.data(), static_cast<int>(clientCertKey.second.size()));
  auto pKey = MakePKey(::PEM_read_bio_PrivateKey(keyBio.get(), nullptr, nullptr, nullptr));
  ASSERT_NE(pKey, nullptr);

  // Install client cert/key into the client SSL
  ASSERT_EQ(1, ::SSL_use_certificate(pair.clientSsl.get(), xcert.get()));
  ASSERT_EQ(1, ::SSL_use_PrivateKey(pair.clientSsl.get(), pKey.get()));
  // Make the server request a client certificate. Add the client's cert to the
  // server's accepted CA list so the client will be prompted to send its cert.
  SSL_CTX* serverCtx = ::SSL_get_SSL_CTX(pair.serverSsl.get());
  ASSERT_NE(serverCtx, nullptr);
  // Add client's cert to server CA list
  ASSERT_EQ(1, ::SSL_CTX_add_client_CA(serverCtx, xcert.get()));
  // Also add client's cert to server trust store so verification succeeds
  X509_STORE* store = ::SSL_CTX_get_cert_store(serverCtx);
  ASSERT_NE(store, nullptr);
  ASSERT_EQ(1, ::X509_STORE_add_cert(store, xcert.get()));
  // Set verification mode on the server SSL object itself to ensure it's applied
  ::SSL_set_verify(pair.serverSsl.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);

  ASSERT_TRUE(PerformHandshake(pair));

  TlsMetricsInternal metrics{};
  bool tlsHandshakeEventEmitted = false;
  auto tlsInfo = FinalizeTlsHandshake(pair.serverSsl.get(), pair.serverFd.fd(), false, tlsHandshakeEventEmitted, {},
                                      std::chrono::steady_clock::now(), metrics);

  EXPECT_TRUE(tlsInfo.peerSubject().starts_with("CN=client.example.com"));
}

TEST(TlsTransportTest, KtlsSendAlreadyAttemptedReturnsFailed) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));

  // First attempt
  const auto result1 = transport.enableKtlsSend();
  EXPECT_NE(result1, KtlsEnableResult::Unknown);

  // Second attempt should return the same value
  const auto result2 = transport.enableKtlsSend();
  EXPECT_EQ(result1, result2);
}

TEST(TlsContextTest, SniCertificateWithWildcardPatternWorks) {
  // Test that a valid wildcard pattern starting with "*." is accepted
  auto mainCert = CertKeyCache::Get().wildcard;
  auto sniCert = CertKeyCache::Get().client;
  ASSERT_FALSE(mainCert.first.empty());
  ASSERT_FALSE(sniCert.first.empty());

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(mainCert.first).withKeyPem(mainCert.second);

  // Add SNI certificate with a proper wildcard pattern
  cfg.withTlsSniCertificateMemory("*.example.com", sniCert.first, sniCert.second);

  EXPECT_NO_THROW({
    TlsContext ctx(cfg);
    (void)ctx;
  });
}

TEST(TlsTransportTest, ShutdownWithNullSslDoesNotCrash) {
  // Covers the null check in TlsTransport::shutdown (line 147)
  TlsTransport::SslPtr nullSsl{nullptr, &::SSL_free};
  TlsTransport transport(std::move(nullSsl));

  // Should return early without crashing
  transport.shutdown();
}

TEST(TlsTransportTest, ErasedTransportCachesTlsKindAndBackend) {
  TlsTransport::SslPtr nullSsl{nullptr, &::SSL_free};
  auto backend = std::make_unique<TlsTransport>(std::move(nullSsl));
  TlsTransport* rawBackend = backend.get();
  Transport transport(std::move(backend));

  EXPECT_EQ(transport.kind(), TransportKind::Tls);
  EXPECT_TRUE(transport.isTls());
  EXPECT_FALSE(transport.isPlain());
  EXPECT_EQ(transport.get<TlsTransport>(), rawBackend);
  EXPECT_FALSE(transport.handshakeDone());
  EXPECT_FALSE(transport.hasPendingReadData());
}

TEST(TlsTransportTest, HandshakeDoneFalseInitially) {
  // Verify handshakeDone() returns false before handshake is complete
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  TlsTransport transport(std::move(pair.serverSsl));

  EXPECT_FALSE(transport.handshakeDone());
}

TEST(TlsTransportTest, WriteEmptyDataReturnsZero) {
  // Covers the empty data early return path in write (line 108)
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));

  auto result = transport.write("");
  EXPECT_EQ(result.bytesProcessed, 0U);
  EXPECT_EQ(result.want, TransportHint::None);
}

TEST(TlsTransportTest, ReadAfterPeerCloseReturnsZero) {
  // Covers the SSL_ERROR_ZERO_RETURN path in read (line 56-58)
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));

  TlsTransport transport(std::move(pair.serverSsl));

  // Client initiates shutdown - send close_notify
  ::SSL_shutdown(pair.clientSsl.get());

  // Server should see the clean shutdown
  char buf[16]{};
  auto result = transport.read(buf, sizeof(buf));
  // Depending on timing, we may get ZERO_RETURN (no error, 0 bytes) or ReadReady
  EXPECT_EQ(result.bytesProcessed, 0U);
  EXPECT_TRUE(result.want == TransportHint::None || result.want == TransportHint::ReadReady);
}

TEST(TlsContextTest, SessionTicketsEnabledAutoCreatesKeyStore) {
  // Covers lines 318-319: auto-creation of ticket key store when sessionTickets.enabled is true
  auto certKey = CertKeyCache::Get().localhost;

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.sessionTickets.enabled = true;
  cfg.sessionTickets.lifetime = std::chrono::seconds(60);
  cfg.sessionTickets.maxKeys = 2;

  EXPECT_NO_THROW({
    TlsContext ctx(cfg);
    (void)ctx;
  });
}

TEST(TlsContextTest, SessionTicketsWithStaticKeys) {
  // Covers line 321-322: loading static keys into ticket store
  auto certKey = CertKeyCache::Get().localhost;

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.sessionTickets.enabled = true;
  cfg.sessionTickets.lifetime = std::chrono::seconds(60);
  cfg.sessionTickets.maxKeys = 2;

  // Add a static session ticket key
  TLSConfig::SessionTicketKey staticKey;
  for (std::size_t ii = 0; ii < staticKey.size(); ++ii) {
    staticKey[ii] = static_cast<std::byte>(ii);
  }
  cfg.withTlsSessionTicketKey(std::move(staticKey));

  EXPECT_NO_THROW({
    TlsContext ctx(cfg);
    (void)ctx;
  });
}

TEST(TlsContextTest, SniCertificateWithFilePaths) {
  // This test covers line 342 in tls-context.cpp: the file-path branch in SNI loading
  // We use file paths that will fail, exercising the else branch
  auto mainCert = CertKeyCache::Get().wildcard;
  ASSERT_FALSE(mainCert.first.empty());

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(mainCert.first).withKeyPem(mainCert.second);

  // Add SNI certificate with file paths that don't exist - should throw
  cfg.withTlsSniCertificateFiles("test.example.com", "/__nonexistent_cert__.pem", "/__nonexistent_key__.pem");

  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
}

TEST(TlsContextTest, DefaultCipherPolicyDoesNotApplyPolicy) {
  auto certKey = CertKeyCache::Get().localhost;

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.cipherPolicy = TLSConfig::CipherPolicy::Default;  // Explicitly set to Default

  TlsContext ctx(cfg);
}

TEST(TlsContextTest, InvalidCipherPolicyThrowsInvalidArgument) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.cipherPolicy = std::bit_cast<TLSConfig::CipherPolicy>(
      std::numeric_limits<std::underlying_type_t<TLSConfig::CipherPolicy>>::max());

  EXPECT_THROW(TlsContext{cfg}, std::invalid_argument);
}

TEST(TlsContextTest, DefaultCipherPolicyWithCustomCipherList) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.cipherPolicy = TLSConfig::CipherPolicy::Default;
  cfg.withCipherList("AES256-SHA:AES128-SHA");

  EXPECT_NO_THROW(TlsContext{cfg});
}

TEST(TlsContextTest, InvalidCipherListThrows) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.cipherPolicy = TLSConfig::CipherPolicy::Default;
  cfg.withCipherList("INVALID-CIPHER-1234");

  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
}

TEST(TlsContextTest, SessionTicketsWithTlsHandshake) {
  auto certKey = CertKeyCache::Get().localhost;

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.sessionTickets.enabled = true;
  cfg.sessionTickets.lifetime = std::chrono::seconds(60);
  cfg.sessionTickets.maxKeys = 2;

  TlsContext ctx(cfg);

  // Create server/client socket pair
  int fds[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  BaseFd serverFd(fds[0]);
  BaseFd clientFd(fds[1]);

  // Create server SSL
  auto* rawCtx = reinterpret_cast<SSL_CTX*>(ctx.raw());
  TlsTransport::SslPtr serverSsl{::SSL_new(rawCtx), &::SSL_free};
  ASSERT_NE(serverSsl.get(), nullptr);
  ::SSL_set_fd(serverSsl.get(), serverFd.fd());
  ::SSL_set_accept_state(serverSsl.get());

  // Create client SSL context
  auto clientCtx = SslCtxPtr(::SSL_CTX_new(TLS_client_method()), &::SSL_CTX_free);
  ASSERT_NE(clientCtx.get(), nullptr);
  ::SSL_CTX_set_verify(clientCtx.get(), SSL_VERIFY_NONE, nullptr);

  // Enable session tickets on client
  ::SSL_CTX_set_session_cache_mode(clientCtx.get(), SSL_SESS_CACHE_CLIENT);

  SslPtr clientSsl{::SSL_new(clientCtx.get()), &::SSL_free};
  ASSERT_NE(clientSsl.get(), nullptr);
  ::SSL_set_fd(clientSsl.get(), clientFd.fd());
  ::SSL_set_connect_state(clientSsl.get());

  // Perform handshake in threads
  std::thread clientThread([&clientSsl] {
    while (true) {
      int ret = ::SSL_connect(clientSsl.get());
      if (ret == 1) {
        break;
      }
      int err = ::SSL_get_error(clientSsl.get(), ret);
      if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
        break;
      }
    }
  });

  while (true) {
    int ret = ::SSL_accept(serverSsl.get());
    if (ret == 1) {
      break;
    }
    int err = ::SSL_get_error(serverSsl.get(), ret);
    if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
      break;
    }
  }

  clientThread.join();

  // Verify handshake succeeded
  EXPECT_TRUE(::SSL_is_init_finished(serverSsl.get()));
}

TEST(TlsContextTest, SessionTicketsStoreCreatedWithoutStaticKeys) {
  auto certKey = CertKeyCache::Get().localhost;

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);
  cfg.sessionTickets.enabled = true;
  cfg.sessionTickets.lifetime = std::chrono::seconds(3600);
  cfg.sessionTickets.maxKeys = 5;

  TlsContext ctx(cfg);
}

TEST(TlsTransportTest, SetUnderlyingFdStoresFd) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));

  transport.setUnderlyingFd(42);
  EXPECT_EQ(transport.underlyingFd(), 42);
}

TEST(TlsContextTest, NoCertOrKeyConfigThrows) {
  TLSConfig cfg;
  cfg.enabled = true;
  // No cert/key PEM or file paths set — should throw "Certificate or key file path missing"
  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
}

TEST(TlsTransportTest, HasPendingReadDataFalseInitially) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));

  // No data written yet — nothing pending
  EXPECT_FALSE(transport.hasPendingReadData());
}

TEST(TlsTransportTest, HasPendingReadDataAfterPartialRead) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));

  // Client writes a large payload that becomes a single TLS record
  const std::string payload(2000, 'X');
  const int written = ::SSL_write(pair.clientSsl.get(), payload.data(), static_cast<int>(payload.size()));
  ASSERT_EQ(written, static_cast<int>(payload.size()));

  // Server reads only a small portion — rest stays buffered in SSL
  char buf[16]{};
  auto readRes = transport.read(buf, sizeof(buf));
  EXPECT_EQ(readRes.want, TransportHint::None);
  EXPECT_EQ(readRes.bytesProcessed, sizeof(buf));

  // OpenSSL decrypted the full record; remaining data is pending
  EXPECT_TRUE(transport.hasPendingReadData());
}

namespace {

// Reads from a non-blocking client SSL until it would block.
std::string DrainClient(SSL* clientSsl) {
  std::string received;
  while (test::SslReadAppend(clientSsl, received) != 0) {
  }
  EXPECT_EQ(::SSL_get_error(clientSsl, 0), SSL_ERROR_WANT_READ);
  return received;
}

// Reads from a non-blocking client SSL until at least `size` bytes are received (or a timeout).
std::string ReceiveAtLeast(SSL* clientSsl, int fd, std::size_t size) {
  std::string received;
  for (int attempt = 0; attempt < 50 && received.size() < size; ++attempt) {
    pollfd pfd{fd, POLLIN, 0};  // NOLINT(misc-include-cleaner)
    ::poll(&pfd, 1, 100);       // NOLINT(misc-include-cleaner)
    received += DrainClient(clientSsl);
  }
  return received;
}

// Returns the length of each TLS record received raw (not decrypted) on fd, until it would block.
std::vector<std::size_t> ReceiveRawRecordLengths(int fd) {
  std::string raw;
  while (test::RecvAppend(fd, raw, 65536, MSG_DONTWAIT) > 0) {
  }
  std::vector<std::size_t> lengths;
  std::size_t pos = 0;
  while (pos + 5 <= raw.size()) {
    const std::size_t len = (static_cast<std::size_t>(static_cast<unsigned char>(raw[pos + 3])) << 8U) |
                            static_cast<unsigned char>(raw[pos + 4]);
    lengths.push_back(len);
    pos += 5 + len;
  }
  EXPECT_EQ(pos, raw.size()) << "incomplete TLS record received";
  return lengths;
}

// The fragments left to write once `consumed` bytes of `fragments` were written.
std::vector<std::string_view> RemainingFragments(std::span<const std::string_view> fragments, std::size_t consumed) {
  std::vector<std::string_view> remaining;
  for (std::string_view fragment : fragments) {
    if (consumed >= fragment.size()) {
      consumed -= fragment.size();
      continue;
    }
    remaining.push_back(fragment.substr(consumed));
    consumed = 0;
  }
  return remaining;
}

// Writes all fragments through the transport, draining the client whenever the transport would block. Returns what the
// client received.
std::string WriteAllFragments(TlsTransport& transport, SSL* clientSsl, std::span<const std::string_view> fragments,
                              std::size_t& nbWouldBlock) {
  std::string received;
  std::size_t total = 0;
  for (std::string_view fragment : fragments) {
    total += fragment.size();
  }
  std::size_t written = 0;
  while (written < total) {
    const auto remaining = RemainingFragments(fragments, written);
    const auto [nbWritten, want] = transport.write(std::span<const std::string_view>(remaining));
    EXPECT_NE(want, TransportHint::Error);
    if (want == TransportHint::Error) {
      break;
    }
    written += nbWritten;
    if (want == TransportHint::WriteReady) {
      ++nbWouldBlock;
      received += DrainClient(clientSsl);
    }
  }
  received += DrainClient(clientSsl);
  return received;
}

std::string Concatenate(std::span<const std::string_view> fragments) {
  std::string all;
  for (std::string_view fragment : fragments) {
    all.append(fragment);
  }
  return all;
}

// A connected TCP loopback pair (kTLS requires TCP sockets).
struct TcpLoopbackPair {
  TcpLoopbackPair() {
    BaseFd listener(::socket(AF_INET, SOCK_STREAM, 0));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t addrLen = sizeof(addr);  // NOLINT(misc-include-cleaner)
    if (!listener || ::bind(listener.fd(), reinterpret_cast<sockaddr*>(&addr), addrLen) != 0 ||
        ::listen(listener.fd(), 1) != 0 ||
        ::getsockname(listener.fd(), reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0) {
      throw std::runtime_error("failed to set up the TCP listener");
    }
    clientFd = BaseFd(::socket(AF_INET, SOCK_STREAM, 0));
    if (::connect(clientFd.fd(), reinterpret_cast<sockaddr*>(&addr), addrLen) != 0) {
      throw std::runtime_error("failed to connect to the TCP listener");
    }
    serverFd = BaseFd(::accept(listener.fd(), nullptr, nullptr));
    if (!serverFd) {
      throw std::runtime_error("failed to accept the TCP connection");
    }
    // Like the server does for HTTP/2: small writes are not delayed.
    static constexpr int kOne = 1;
    ::setsockopt(serverFd.fd(), IPPROTO_TCP, TCP_NODELAY, &kOne, sizeof(kOne));
  }

  BaseFd serverFd;
  BaseFd clientFd;
};

// Mixes 9-byte headers with record-sized payloads, like HTTP/2 DATA frames, plus empty and small trailing buffers.
struct H2LikeFragments {
  explicit H2LikeFragments(std::size_t nbFrames) {
    for (std::size_t frameIdx = 0; frameIdx < nbFrames; ++frameIdx) {
      headers.emplace_back(9, static_cast<char>('a' + (frameIdx % 26)));
      payloads.emplace_back(16384, static_cast<char>('A' + (frameIdx % 26)));
    }
    views.emplace_back();  // empty buffers are skipped
    for (std::size_t frameIdx = 0; frameIdx < nbFrames; ++frameIdx) {
      views.emplace_back(headers[frameIdx]);
      views.emplace_back(payloads[frameIdx]);
    }
    views.emplace_back();
    views.emplace_back(kTail);
  }

  static constexpr std::string_view kTail = "trailing bytes";

  std::vector<std::string> headers;
  std::vector<std::string> payloads;
  std::vector<std::string_view> views;
};

}  // namespace

TEST(TlsTransportTest, ServerReadDecryptsRecordsUntilSocketWouldBlock) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  ASSERT_EQ(::SSL_get_read_ahead(pair.serverSsl.get()), 1) << "server contexts read ahead";
  TlsTransport transport(std::move(pair.serverSsl));
  SetNonBlocking(pair.serverFd.fd());

  // Three records.
  const std::string payload(40000, 'R');
  ASSERT_EQ(::SSL_write(pair.clientSsl.get(), payload.data(), static_cast<int>(payload.size())),
            static_cast<int>(payload.size()));

  std::string buf(65536, '\0');
  const auto readRes = transport.read(buf.data(), buf.size());
  EXPECT_EQ(readRes.want, TransportHint::None);
  ASSERT_EQ(readRes.bytesProcessed, payload.size());
  EXPECT_EQ(std::string_view(buf.data(), readRes.bytesProcessed), payload);
  // The short read drained the socket: nothing to read before it becomes readable again.
  EXPECT_FALSE(transport.hasPendingReadData());

  const auto nextRes = transport.read(buf.data(), buf.size());
  EXPECT_EQ(nextRes.bytesProcessed, 0U);
  EXPECT_EQ(nextRes.want, TransportHint::ReadReady);
  EXPECT_FALSE(transport.hasPendingReadData());
}

TEST(TlsTransportTest, ServerReadStopsWhenBufferIsFull) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));
  SetNonBlocking(pair.serverFd.fd());

  const std::string payload(40000, 'F');
  ASSERT_EQ(::SSL_write(pair.clientSsl.get(), payload.data(), static_cast<int>(payload.size())),
            static_cast<int>(payload.size()));

  std::string received;
  char buf[20000];
  auto readRes = transport.read(buf, sizeof(buf));
  EXPECT_EQ(readRes.want, TransportHint::None);
  ASSERT_EQ(readRes.bytesProcessed, sizeof(buf));
  received.append(buf, readRes.bytesProcessed);
  EXPECT_TRUE(transport.hasPendingReadData());

  readRes = transport.read(buf, sizeof(buf));
  EXPECT_EQ(readRes.want, TransportHint::None);
  ASSERT_EQ(readRes.bytesProcessed, payload.size() - sizeof(buf));
  received.append(buf, readRes.bytesProcessed);
  EXPECT_EQ(received, payload);
  EXPECT_FALSE(transport.hasPendingReadData());
}

TEST(TlsTransportTest, ServerReadReportsPeerCloseAfterTheData) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));
  SetNonBlocking(pair.serverFd.fd());

  const std::string payload = "last request";
  ASSERT_EQ(::SSL_write(pair.clientSsl.get(), payload.data(), static_cast<int>(payload.size())),
            static_cast<int>(payload.size()));
  ::SSL_shutdown(pair.clientSsl.get());  // close_notify right after the data

  char buf[64];
  auto readRes = transport.read(buf, sizeof(buf));
  EXPECT_EQ(readRes.want, TransportHint::None);
  ASSERT_EQ(readRes.bytesProcessed, payload.size());
  EXPECT_EQ(std::string_view(buf, readRes.bytesProcessed), payload);
  // The close_notify is reported by the next read: the caller must not wait for the socket to be readable again.
  EXPECT_TRUE(transport.hasPendingReadData());

  readRes = transport.read(buf, sizeof(buf));
  EXPECT_EQ(readRes.bytesProcessed, 0U);
  EXPECT_EQ(readRes.want, TransportHint::None);  // orderly close
}

TEST(TlsTransportTest, ServerReadReportsFatalErrorAfterTheData) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));

  const std::string payload = "valid record";
  ASSERT_EQ(::SSL_write(pair.clientSsl.get(), payload.data(), static_cast<int>(payload.size())),
            static_cast<int>(payload.size()));
  // Followed by a cryptographically-invalid application_data record (see FatalReadErrorDrainsSharedErrorQueue).
  static constexpr unsigned char kBadRecord[]{
      0x17, 0x03, 0x03, 0x00, 0x11, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
  };
  ASSERT_EQ(::send(pair.clientFd.fd(), kBadRecord, sizeof(kBadRecord), 0), static_cast<ssize_t>(sizeof(kBadRecord)));
  SetNonBlocking(pair.serverFd.fd());

  ERR_clear_error();
  char buf[64];
  auto readRes = transport.read(buf, sizeof(buf));
  EXPECT_EQ(readRes.want, TransportHint::None);
  ASSERT_EQ(readRes.bytesProcessed, payload.size());
  EXPECT_EQ(std::string_view(buf, readRes.bytesProcessed), payload);
  EXPECT_EQ(ERR_peek_error(), 0UL) << "the error must be drained even though the data is returned first";
  EXPECT_TRUE(transport.hasPendingReadData());

  for (int attempt = 0; attempt < 2; ++attempt) {
    readRes = transport.read(buf, sizeof(buf));
    EXPECT_EQ(readRes.bytesProcessed, 0U);
    EXPECT_EQ(readRes.want, TransportHint::Error);
  }
}

TEST(TlsTransportTest, ReadWithoutReadAheadReturnsOneRecord) {
  // Client SSL objects do not read ahead: a read returns the data of a single record.
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  ::SSL_set_read_ahead(pair.serverSsl.get(), 0);
  TlsTransport transport(std::move(pair.serverSsl));
  SetNonBlocking(pair.serverFd.fd());

  const std::string payload(20000, 'O');
  ASSERT_EQ(::SSL_write(pair.clientSsl.get(), payload.data(), static_cast<int>(payload.size())),
            static_cast<int>(payload.size()));

  std::string buf(65536, '\0');
  const auto readRes = transport.read(buf.data(), buf.size());
  EXPECT_EQ(readRes.want, TransportHint::None);
  EXPECT_EQ(readRes.bytesProcessed, 16384U);
  const auto nextRes = transport.read(buf.data(), buf.size());
  EXPECT_EQ(nextRes.bytesProcessed, payload.size() - 16384U);
}

TEST(TlsTransportTest, GatherWriteFillsWholeRecords) {
  SslTestPair pair({"h2"}, {"h2"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.clientFd.fd());
  // Consume what the handshake left for the client (session tickets), to only see the records written below.
  EXPECT_TRUE(DrainClient(pair.clientSsl.get()).empty());
  TlsTransport transport(std::move(pair.serverSsl));

  const H2LikeFragments fragments(3);
  const std::string expected = Concatenate(fragments.views);
  const auto res = transport.write(std::span<const std::string_view>(fragments.views));
  EXPECT_EQ(res.want, TransportHint::None);
  ASSERT_EQ(res.bytesProcessed, expected.size());

  // 3 * (9 + 16384) + 14 bytes fit in 4 records: 3 full ones and a short last one - not a record per buffer.
  const auto lengths = ReceiveRawRecordLengths(pair.clientFd.fd());
  ASSERT_EQ(lengths.size(), 4U);
  EXPECT_EQ(lengths[0], lengths[1]);
  EXPECT_EQ(lengths[1], lengths[2]);
  EXPECT_GT(lengths[0], 16384U);
  EXPECT_LT(lengths[3], lengths[0]);
}

TEST(TlsTransportTest, GatherWriteDeliversTheBytesInOrder) {
  SslTestPair pair({"h2"}, {"h2"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.clientFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  const H2LikeFragments fragments(3);
  const auto res = transport.write(std::span<const std::string_view>(fragments.views));
  EXPECT_EQ(res.want, TransportHint::None);
  EXPECT_EQ(DrainClient(pair.clientSsl.get()), Concatenate(fragments.views));
}

TEST(TlsTransportTest, GatherWriteRetriesTheSamePendingRecordAfterWouldBlock) {
  SslTestPair pair({"h2"}, {"h2"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.serverFd.fd());
  SetNonBlocking(pair.clientFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  // Much more than the socket buffers: writes block many times, in gathered records as well as in-place ones.
  const H2LikeFragments fragments(200);
  std::string largeBody(100000, 'L');
  std::vector<std::string_view> views = fragments.views;
  views.emplace_back(largeBody);
  views.emplace_back("end");

  std::size_t nbWouldBlock = 0;
  const std::string received = WriteAllFragments(transport, pair.clientSsl.get(), views, nbWouldBlock);
  EXPECT_GT(nbWouldBlock, 0U);
  EXPECT_EQ(received, Concatenate(views));
}

TEST(TlsTransportTest, GatherWriteIgnoresTrailingEmptyBuffers) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.clientFd.fd());
  EXPECT_TRUE(DrainClient(pair.clientSsl.get()).empty());
  TlsTransport transport(std::move(pair.serverSsl));

  // Below, at and above the size of a record.
  for (const std::size_t size : {1UL, 1000UL, 16383UL, 16384UL, 40000UL}) {
    const std::string response(size, 'r');
    const std::string_view buffers[]{response, {}, {}};
    const auto res = transport.write(std::span<const std::string_view>(buffers));
    EXPECT_EQ(res.want, TransportHint::None);
    EXPECT_EQ(res.bytesProcessed, size);
    EXPECT_EQ(DrainClient(pair.clientSsl.get()), response);
  }

  // Nothing to write: no record is sent.
  const std::string_view emptyBuffers[3]{};
  for (const std::size_t nbBuffers : {0UL, 1UL, 3UL}) {
    const auto res = transport.write(std::span<const std::string_view>(emptyBuffers, nbBuffers));
    EXPECT_EQ(res.want, TransportHint::None);
    EXPECT_EQ(res.bytesProcessed, 0U);
  }
  EXPECT_TRUE(ReceiveRawRecordLengths(pair.clientFd.fd()).empty());
}

// The server writes a response alone, then gathers it with the next ones queued behind it once the socket is full: the
// retry starts with the bytes of the pending record, from another buffer and with more data.
TEST(TlsTransportTest, SingleBufferWriteThatWouldBlockIsRetriedGatheredWithMoreData) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.serverFd.fd());
  SetNonBlocking(pair.clientFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  const std::string response(3000, 'r');
  std::string expected;
  TransportResult res;
  for (;;) {
    res = transport.write(std::string_view(response));
    ASSERT_NE(res.want, TransportHint::Error);
    if (res.want == TransportHint::WriteReady) {
      break;
    }
    ASSERT_EQ(res.bytesProcessed, response.size());
    expected += response;
  }
  ASSERT_EQ(res.bytesProcessed, 0U);  // the record of the last response is pending

  const std::string nextResponse(20000, 'n');
  const std::string_view queued[]{response, nextResponse};
  std::string received = DrainClient(pair.clientSsl.get());
  std::size_t nbWouldBlock = 0;
  received += WriteAllFragments(transport, pair.clientSsl.get(), queued, nbWouldBlock);
  EXPECT_EQ(received, expected + response + nextResponse);
}

TEST(TlsTransportTest, SetsTheWriteModesItReliesOn) {
  SslTestPair pair({"h2"}, {"h2"});
  SSL* ssl = pair.serverSsl.get();
  const auto modes = [ssl] { return static_cast<uint64_t>(::SSL_get_mode(ssl)); };
  ASSERT_EQ(modes() & SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER, 0U);
  TlsTransport transport(std::move(pair.serverSsl));
  // A write that would block is retried with the same bytes from another buffer (gather writes rebuild their records
  // on the stack), and returns once a record is written.
  EXPECT_NE(modes() & SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER, 0U);
  EXPECT_NE(modes() & SSL_MODE_ENABLE_PARTIAL_WRITE, 0U);
}

TEST(TlsTransportTest, GatherWriteDuringHandshakeReportsHandshakeHint) {
  SslTestPair pair({"h2"}, {"h2"});
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  const std::string_view buffers[]{"head", "body"};
  const auto res = transport.write(std::span<const std::string_view>(buffers));
  EXPECT_EQ(res.bytesProcessed, 0U);
  EXPECT_EQ(res.want, TransportHint::ReadReady);  // the server waits for the ClientHello
  EXPECT_FALSE(transport.handshakeDone());
}

TEST(TlsTransportTest, TwoBufferWriteDeliversBothBuffers) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.clientFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  const std::string head = "HTTP/1.1 200 OK\r\ncontent-length: 20000\r\n\r\n";
  const std::string body(20000, 'b');
  auto res = transport.write(head, body);
  EXPECT_EQ(res.want, TransportHint::None);
  EXPECT_EQ(res.bytesProcessed, head.size() + body.size());
  res = transport.write(head, std::string_view{});
  EXPECT_EQ(res.bytesProcessed, head.size());
  EXPECT_EQ(DrainClient(pair.clientSsl.get()), head + body + head);
}

TEST(TlsTransportTest, WriteToADepartedPeerFailsWithoutSigpipe) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  TlsTransport transport(std::move(pair.serverSsl));
  pair.clientFd.close();

  test::DefaultSigpipeScope sigpipeScope;  // a SIGPIPE reaching the process terminates the test
  const auto res = transport.write("response");
  EXPECT_EQ(res.bytesProcessed, 0U);
  EXPECT_EQ(res.want, TransportHint::Error);
}

// Without kTLS, the server writes its records itself. The kernel only encrypts those of the socket BIO of OpenSSL.
TEST(TlsSocketBioTest, ServerUsesTheSocketBioOfOpenSslWithKtlsOnly) {
  for (const auto ktlsMode : {TLSConfig::KtlsMode::Disabled, TLSConfig::KtlsMode::Opportunistic}) {
    TLSConfig cfg = MakeTlsConfig({}, false);
    cfg.withKtlsMode(ktlsMode);
    const SslTestPair pair(std::move(cfg), {});
    EXPECT_EQ(::SSL_get_rfd(pair.serverSsl.get()), pair.serverFd.fd());
    EXPECT_EQ(::SSL_get_wfd(pair.serverSsl.get()), ktlsMode == TLSConfig::KtlsMode::Disabled ? -1 : pair.serverFd.fd());
  }
}

TEST(TlsTransportTest, KtlsSendWritesInClearOnTheSocket) {
  TcpLoopbackPair tcp;
  TLSConfig cfg = MakeTlsConfig({"h2"}, false);
  cfg.withKtlsMode(TLSConfig::KtlsMode::Enabled);
  TlsContext context(cfg);
  TlsTransport::SslPtr serverSsl(::SSL_new(reinterpret_cast<SSL_CTX*>(context.raw())), &::SSL_free);
  SslCtxPtr clientCtx(::SSL_CTX_new(TLS_client_method()), &::SSL_CTX_free);
  ::SSL_CTX_set_verify(clientCtx.get(), SSL_VERIFY_NONE, nullptr);
  SslPtr clientSsl(::SSL_new(clientCtx.get()), &::SSL_free);
  ASSERT_EQ(::SSL_set_fd(serverSsl.get(), tcp.serverFd.fd()), 1);
  ASSERT_EQ(::SSL_set_fd(clientSsl.get(), tcp.clientFd.fd()), 1);
  int serverRc = 0;
  std::thread serverThread([&] { serverRc = ::SSL_accept(serverSsl.get()); });
  const int clientRc = ::SSL_connect(clientSsl.get());
  serverThread.join();
  ASSERT_EQ(serverRc, 1);
  ASSERT_EQ(clientRc, 1);

  TlsTransport transport(std::move(serverSsl));
  ASSERT_EQ(transport.write(std::string_view{}).want, TransportHint::None);  // marks the handshake done
  if (transport.enableKtlsSend() != KtlsEnableResult::Enabled) {
    GTEST_SKIP() << "kTLS send is not available on this host";
  }
  EXPECT_EQ(transport.underlyingFd(), tcp.serverFd.fd());
  SetNonBlocking(tcp.serverFd.fd());
  SetNonBlocking(tcp.clientFd.fd());

  const H2LikeFragments fragments(20);
  std::size_t nbWouldBlock = 0;
  std::string received = WriteAllFragments(transport, clientSsl.get(), fragments.views, nbWouldBlock);
  EXPECT_EQ(received, Concatenate(fragments.views));

  auto res = transport.write("head", "body");
  EXPECT_EQ(res.bytesProcessed, 8U);
  res = transport.write("single");
  EXPECT_EQ(res.bytesProcessed, 6U);
  received += ReceiveAtLeast(clientSsl.get(), tcp.clientFd.fd(), 14);
  EXPECT_EQ(received, Concatenate(fragments.views) + "headbodysingle");
}

namespace {

using SessionPtr = std::unique_ptr<SSL_SESSION, decltype(&::SSL_SESSION_free)>;

struct HandshakeAttempt {
  bool handshakeOk{false};
  bool resumed{false};
  bool serverHasPeerCertificate{false};
  std::string serverPeerSubject;
  SessionPtr session{nullptr, &::SSL_SESSION_free};
};

// Handshakes a new client connection with `context` (resuming `session` when not null, presenting `clientCert` when
// not null), then receives a byte of application data, so that the client processed the tickets of the server.
HandshakeAttempt HandshakeWithSession(TlsContext& context, SSL_SESSION* session,
                                      const std::pair<std::string, std::string>* clientCert, int maxVersion = 0) {
  SslCtxPtr clientCtx(::SSL_CTX_new(TLS_client_method()), &::SSL_CTX_free);
  EXPECT_NE(clientCtx, nullptr);
  ::SSL_CTX_set_verify(clientCtx.get(), SSL_VERIFY_NONE, nullptr);
  if (maxVersion != 0) {
    EXPECT_EQ(::SSL_CTX_set_max_proto_version(clientCtx.get(), maxVersion), 1);
  }
  SslPtr clientSsl(::SSL_new(clientCtx.get()), &::SSL_free);
  SslPtr serverSsl(::SSL_new(reinterpret_cast<SSL_CTX*>(context.raw())), &::SSL_free);
  if (clientCert != nullptr) {
    auto certBio = MakeMemBio(clientCert->first.data(), static_cast<int>(clientCert->first.size()));
    auto certificate = MakeX509(::PEM_read_bio_X509(certBio.get(), nullptr, nullptr, nullptr));
    auto keyBio = MakeMemBio(clientCert->second.data(), static_cast<int>(clientCert->second.size()));
    auto key = MakePKey(::PEM_read_bio_PrivateKey(keyBio.get(), nullptr, nullptr, nullptr));
    EXPECT_EQ(::SSL_use_certificate(clientSsl.get(), certificate.get()), 1);
    EXPECT_EQ(::SSL_use_PrivateKey(clientSsl.get(), key.get()), 1);
  }
  if (session != nullptr) {
    EXPECT_EQ(::SSL_set_session(clientSsl.get(), session), 1);
  }
  int fds[2]{};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  BaseFd serverFd(fds[0]);
  BaseFd clientFd(fds[1]);
  ::SSL_set_fd(serverSsl.get(), serverFd.fd());
  ::SSL_set_fd(clientSsl.get(), clientFd.fd());
  ::SSL_set_accept_state(serverSsl.get());
  ::SSL_set_connect_state(clientSsl.get());

  bool serverOk = false;
  std::thread serverThread(
      [&] { serverOk = ::SSL_accept(serverSsl.get()) == 1 && ::SSL_write(serverSsl.get(), "x", 1) == 1; });
  char byte{};
  const bool clientOk = ::SSL_connect(clientSsl.get()) == 1 && ::SSL_read(clientSsl.get(), &byte, 1) == 1;
  if (clientOk) {
    // OpenSSL marks the session of a connection freed without close_notify as not resumable.
    (void)::SSL_shutdown(clientSsl.get());
  }
  // Unblocks the server if the client gave up.
  ::shutdown(clientFd.fd(), SHUT_RDWR);
  serverThread.join();
  ::ERR_clear_error();

  HandshakeAttempt attempt;
  attempt.handshakeOk = clientOk && serverOk;
  attempt.resumed = ::SSL_session_reused(serverSsl.get()) == 1;
  if (X509* peer = ::SSL_get0_peer_certificate(serverSsl.get())) {
    attempt.serverHasPeerCertificate = true;
    char subject[256]{};
    ::X509_NAME_oneline(::X509_get_subject_name(peer), subject, sizeof(subject));
    attempt.serverPeerSubject = subject;
  }
  attempt.session.reset(::SSL_get1_session(clientSsl.get()));
  return attempt;
}

TLSConfig MakeMtlsTicketsConfig(std::initializer_list<std::string_view> trustedCerts) {
  TLSConfig cfg = MakeTlsConfig({}, false);
  cfg.requestClientCert = true;
  for (std::string_view trusted : trustedCerts) {
    cfg.withTlsTrustedClientCert(trusted);
  }
  cfg.withTlsSessionTickets(true);
  return cfg;
}

bool HandshakeWithServerName(const char* serverName, std::string& peerCommonName) {
  const auto& certificates = CertKeyCache::Get();
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certificates.localhost.first)
      .withKeyPem(certificates.localhost.second)
      .withTlsSniCertificateMemory("api.example.com", certificates.serverA.first, certificates.serverA.second);
  SslTestPair pair(std::move(cfg), {});
  if (::SSL_set_tlsext_host_name(pair.clientSsl.get(), serverName) != 1 || !PerformHandshake(pair)) {
    return false;
  }
  peerCommonName = PeerCommonName(pair.clientSsl.get());
  return true;
}

}  // namespace

TEST(TlsContextTest, ServesTheIntermediateCertificatesOfAnInMemoryChain) {
  const auto chain = test::MakeCertificateChain("localhost");
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(chain.fullChainPem()).withKeyPem(chain.leafKeyPem);
  SslTestPair pair(std::move(cfg), {});

  // The client only trusts the root: it needs the intermediate certificate sent by the server.
  auto rootBio = MakeMemBio(chain.rootCertPem.data(), static_cast<int>(chain.rootCertPem.size()));
  auto root = MakeX509(::PEM_read_bio_X509(rootBio.get(), nullptr, nullptr, nullptr));
  ASSERT_EQ(::X509_STORE_add_cert(::SSL_CTX_get_cert_store(pair.clientCtx.get()), root.get()), 1);
  ::SSL_set_verify(pair.clientSsl.get(), SSL_VERIFY_PEER, nullptr);

  ASSERT_TRUE(PerformHandshake(pair));
  EXPECT_EQ(::SSL_get_verify_result(pair.clientSsl.get()), X509_V_OK);
  const STACK_OF(X509)* peerChain = ::SSL_get_peer_cert_chain(pair.clientSsl.get());
  ASSERT_NE(peerChain, nullptr);
  EXPECT_EQ(sk_X509_num(peerChain), 2);
}

TEST(TlsContextTest, ServesTheIntermediateCertificatesOfAChainFile) {
  const auto chain = test::MakeCertificateChain("localhost");
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile certFile(tmpDir, chain.fullChainPem());
  test::ScopedTempFile keyFile(tmpDir, chain.leafKeyPem);
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertFile(certFile.filePath().string()).withKeyFile(keyFile.filePath().string());
  SslTestPair pair(std::move(cfg), {});

  auto rootBio = MakeMemBio(chain.rootCertPem.data(), static_cast<int>(chain.rootCertPem.size()));
  auto root = MakeX509(::PEM_read_bio_X509(rootBio.get(), nullptr, nullptr, nullptr));
  ASSERT_EQ(::X509_STORE_add_cert(::SSL_CTX_get_cert_store(pair.clientCtx.get()), root.get()), 1);
  ::SSL_set_verify(pair.clientSsl.get(), SSL_VERIFY_PEER, nullptr);

  ASSERT_TRUE(PerformHandshake(pair));
  EXPECT_EQ(::SSL_get_verify_result(pair.clientSsl.get()), X509_V_OK);
  EXPECT_EQ(sk_X509_num(::SSL_get_peer_cert_chain(pair.clientSsl.get())), 2);
}

TEST(TlsContextTest, InMemoryChainWithMalformedIntermediateCertificateThrows) {
  const auto chain = test::MakeCertificateChain("localhost");
  std::string corrupted = chain.intermediateCertPem;
  corrupted.insert(corrupted.find('\n') + 1, "!!");
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(chain.leafCertPem + corrupted).withKeyPem(chain.leafKeyPem);
  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
  EXPECT_EQ(::ERR_peek_error(), 0U);
}

TEST(TlsContextTest, KeyOfAnotherAlgorithmThanTheCertificateIsRejected) {
  // An ECDSA key for an RSA certificate: SSL_CTX_use_PrivateKey() accepts it (another key slot).
  const auto& rsaCertKey = CertKeyCache::Get().localhost;
  const auto ecdsaKeyPem = test::MakeEphemeralCertKey("other", 3600, test::KeyAlgorithm::EcdsaP256).second;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(rsaCertKey.first).withKeyPem(ecdsaKeyPem);
  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);
  EXPECT_EQ(::ERR_peek_error(), 0U);

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile certFile(tmpDir, rsaCertKey.first);
  test::ScopedTempFile keyFile(tmpDir, ecdsaKeyPem);
  TLSConfig fileCfg;
  fileCfg.enabled = true;
  fileCfg.withCertFile(certFile.filePath().string()).withKeyFile(keyFile.filePath().string());
  try {
    TlsContext ctx(fileCfg);
    ADD_FAILURE() << "TlsContext construction should fail";
  } catch (const std::runtime_error& ex) {
    EXPECT_TRUE(std::string_view(ex.what()).starts_with("Failed to load TLS private key file '")) << ex.what();
  }
  EXPECT_EQ(::ERR_peek_error(), 0U);
}

TEST(TlsContextTest, EncryptedPrivateKeyIsRejectedWithoutPrompting) {
  const auto& certKey = CertKeyCache::Get().localhost;
  const std::string encryptedKey = test::EncryptPrivateKeyPem(certKey.second, "passphrase");
  ASSERT_TRUE(encryptedKey.contains("ENCRYPTED PRIVATE KEY"));

  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(encryptedKey);
  EXPECT_THROW(TlsContext{cfg}, std::runtime_error);

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile certFile(tmpDir, certKey.first);
  test::ScopedTempFile keyFile(tmpDir, encryptedKey);
  TLSConfig fileCfg;
  fileCfg.enabled = true;
  fileCfg.withCertFile(certFile.filePath().string()).withKeyFile(keyFile.filePath().string());
  EXPECT_THROW(TlsContext{fileCfg}, std::runtime_error);
  EXPECT_EQ(::ERR_peek_error(), 0U);
}

TEST(TlsContextTest, TrustedCertificateBundleTrustsAndAdvertisesEveryCertificate) {
  const auto& certificates = CertKeyCache::Get();
  TLSConfig cfg = MakeTlsConfig({}, false);
  cfg.requireClientCert = true;
  // One entry holding two certificates.
  cfg.withTlsTrustedClientCert(certificates.serverA.first + certificates.client.first);
  TlsContext context(cfg);

  const STACK_OF(X509_NAME)* caNames = ::SSL_CTX_get_client_CA_list(reinterpret_cast<SSL_CTX*>(context.raw()));
  ASSERT_NE(caNames, nullptr);
  EXPECT_EQ(sk_X509_NAME_num(caNames), 2);

  // The second certificate of the bundle is trusted too.
  const auto attempt = HandshakeWithSession(context, nullptr, &certificates.client);
  EXPECT_TRUE(attempt.handshakeOk);
  EXPECT_TRUE(attempt.serverHasPeerCertificate);
}

TEST(TlsContextTest, ResumesVerifiedClientCertificateSessions) {
  const auto& certificates = CertKeyCache::Get();
  for (int maxVersion : {TLS1_2_VERSION, TLS1_3_VERSION}) {
    TlsContext context(MakeMtlsTicketsConfig({certificates.client.first}));

    auto first = HandshakeWithSession(context, nullptr, &certificates.client, maxVersion);
    ASSERT_TRUE(first.handshakeOk) << maxVersion;
    EXPECT_FALSE(first.resumed);
    ASSERT_NE(first.session, nullptr);

    // Without a session id context, OpenSSL fails the resumption of a session with a verified client certificate.
    auto second = HandshakeWithSession(context, first.session.get(), &certificates.client, maxVersion);
    EXPECT_TRUE(second.handshakeOk) << maxVersion;
    EXPECT_TRUE(second.resumed) << maxVersion;
    // The client certificate is part of the resumed session.
    EXPECT_TRUE(second.serverHasPeerCertificate) << maxVersion;
    EXPECT_EQ(second.serverPeerSubject, first.serverPeerSubject) << maxVersion;
  }
}

TEST(TlsContextTest, SessionsDoNotResumeUnderOtherClientVerificationSettings) {
  const auto& certificates = CertKeyCache::Get();
  // The same ticket keys for all the contexts: only the session id context can prevent the resumption.
  auto ticketKeyStore = std::make_shared<TlsTicketKeyStore>();

  TlsContext initial(MakeMtlsTicketsConfig({certificates.client.first}), ticketKeyStore);
  auto first = HandshakeWithSession(initial, nullptr, &certificates.client);
  ASSERT_TRUE(first.handshakeOk);
  ASSERT_NE(first.session, nullptr);

  TlsContext sameSettings(MakeMtlsTicketsConfig({certificates.client.first}), ticketKeyStore);
  EXPECT_TRUE(HandshakeWithSession(sameSettings, first.session.get(), &certificates.client).resumed);

  // Another trust store (the client certificate would no longer be trusted, for instance): full handshake.
  TlsContext otherTrust(MakeMtlsTicketsConfig({certificates.client.first, certificates.serverA.first}), ticketKeyStore);
  auto otherTrustAttempt = HandshakeWithSession(otherTrust, first.session.get(), &certificates.client);
  EXPECT_TRUE(otherTrustAttempt.handshakeOk);
  EXPECT_FALSE(otherTrustAttempt.resumed);

  // A required client certificate instead of a requested one.
  TLSConfig requiredCfg = MakeMtlsTicketsConfig({certificates.client.first});
  requiredCfg.requireClientCert = true;
  TlsContext required(requiredCfg, ticketKeyStore);
  EXPECT_FALSE(HandshakeWithSession(required, first.session.get(), &certificates.client).resumed);
}

TEST(TlsContextTest, ContextFailingToBuildKeepsTheTicketKeysOfTheOthers) {
  const auto& certificates = CertKeyCache::Get();
  auto ticketKeyStore = std::make_shared<TlsTicketKeyStore>();
  TLSConfig cfg = MakeMtlsTicketsConfig({certificates.client.first});
  TlsContext context(cfg, ticketKeyStore);
  auto first = HandshakeWithSession(context, nullptr, &certificates.client);
  ASSERT_NE(first.session, nullptr);

  // Other ticket settings, and the certificate of an SNI route (loaded last) that does not match its key.
  cfg.withTlsSessionTicketKey({});
  cfg.withTlsSniCertificateMemory("sni.example.com", certificates.serverA.first, certificates.client.second);
  EXPECT_THROW(TlsContext(cfg, ticketKeyStore), std::runtime_error);
  EXPECT_TRUE(HandshakeWithSession(context, first.session.get(), &certificates.client).resumed);
}

TEST(TlsContextTest, SessionsDoNotResumeAfterTheCrlFileChanged) {
  const auto& certificates = CertKeyCache::Get();
  auto ticketKeyStore = std::make_shared<TlsTicketKeyStore>();
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile crlFile(tmpDir, MakeCrlPem(certificates.client));

  TLSConfig cfg = MakeMtlsTicketsConfig({certificates.client.first});
  cfg.withTlsCrlFile(crlFile.filePath().string());
  TlsContext initial(cfg, ticketKeyStore);
  auto first = HandshakeWithSession(initial, nullptr, &certificates.client);
  ASSERT_TRUE(first.handshakeOk);

  TlsContext sameCrl(cfg, ticketKeyStore);
  EXPECT_TRUE(HandshakeWithSession(sameCrl, first.session.get(), &certificates.client).resumed);

  // A CRL rewritten at the same path: the sessions established before must verify the certificate again.
  std::this_thread::sleep_for(std::chrono::milliseconds{10});
  {
    std::ofstream out(crlFile.filePath(), std::ios::binary | std::ios::trunc);
    out << MakeCrlPem(certificates.client) << '\n';
  }
  TlsContext rotatedCrl(cfg, ticketKeyStore);
  auto afterRotation = HandshakeWithSession(rotatedCrl, first.session.get(), &certificates.client);
  EXPECT_TRUE(afterRotation.handshakeOk);
  EXPECT_FALSE(afterRotation.resumed);
}

TEST(TlsContextTest, SessionsDoNotResumeWhenTicketsAreDisabled) {
  for (int maxVersion : {TLS1_2_VERSION, TLS1_3_VERSION}) {
    TlsContext context(MakeTlsConfig({}, false));
    auto* rawCtx = reinterpret_cast<SSL_CTX*>(context.raw());
    // No server-side session cache: the stateful tickets TLS 1.3 still sends never resume.
    EXPECT_EQ(::SSL_CTX_get_session_cache_mode(rawCtx), SSL_SESS_CACHE_OFF);

    auto first = HandshakeWithSession(context, nullptr, nullptr, maxVersion);
    ASSERT_TRUE(first.handshakeOk) << maxVersion;
    ASSERT_NE(first.session, nullptr);
    auto second = HandshakeWithSession(context, first.session.get(), nullptr, maxVersion);
    EXPECT_TRUE(second.handshakeOk) << maxVersion;
    EXPECT_FALSE(second.resumed) << maxVersion;
  }
}

TEST(TlsContextTest, SessionTimeoutIsTheTicketLifetime) {
  TLSConfig cfg = MakeTlsConfig({}, false);
  cfg.withTlsSessionTickets(true).withTlsSessionTicketLifetime(std::chrono::minutes{30});
  TlsContext context(cfg);
  EXPECT_EQ(::SSL_CTX_get_timeout(reinterpret_cast<SSL_CTX*>(context.raw())), 1800);
  EXPECT_EQ(::SSL_CTX_get_session_cache_mode(reinterpret_cast<SSL_CTX*>(context.raw())), SSL_SESS_CACHE_OFF);

  // A zero lifetime (keys never rotated) keeps the OpenSSL default.
  cfg.withTlsSessionTicketLifetime(std::chrono::seconds{0});
  TlsContext noRotation(cfg);
  EXPECT_GT(::SSL_CTX_get_timeout(reinterpret_cast<SSL_CTX*>(noRotation.raw())), 0);
}

TEST(TlsContextTest, VeryLongTicketLifetimesSaturate) {
  static constexpr std::chrono::seconds kLifetimes[]{
      std::chrono::years{300},            // beyond the nanoseconds of the clock
      std::chrono::seconds{18446744074},  // beyond the nanoseconds of OpenSSL 3.2+ (0.29 s modulo 2^64)
      std::chrono::seconds{(std::chrono::milliseconds::max().count() / 1000) + 1},
      std::chrono::seconds{2066035336255469781},  // 8 ms modulo 2^64
      std::chrono::seconds::max(),
  };
  for (const std::chrono::seconds lifetime : kLifetimes) {
    TLSConfig cfg = MakeTlsConfig({}, false);
    cfg.withTlsSessionTickets(true).withTlsSessionTicketLifetime(lifetime).withTlsSessionTicketMaxKeys(1);
    EXPECT_NO_THROW(cfg.validate());
    TlsContext context(cfg);
    EXPECT_EQ(::SSL_CTX_get_timeout(reinterpret_cast<SSL_CTX*>(context.raw())),
              std::numeric_limits<std::int32_t>::max());

    const auto first = HandshakeWithSession(context, nullptr, nullptr);
    ASSERT_TRUE(first.handshakeOk) << lifetime.count();
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    // Other tickets are issued: rotating the only key would drop the one of the first session.
    EXPECT_TRUE(HandshakeWithSession(context, nullptr, nullptr).handshakeOk);
    EXPECT_TRUE(HandshakeWithSession(context, first.session.get(), nullptr).resumed) << lifetime.count();
  }
}

TEST(TlsContextTest, StrictAlpnRejectsAClientOfferingNoProtocol) {
  SslTestPair pair({"h2", "http/1.1"}, {}, true);
  TlsHandshakeObserver observer;
  ASSERT_EQ(SetTlsHandshakeObserver(pair.serverSsl.get(), &observer), 1);
  EXPECT_FALSE(PerformHandshake(pair));
  ::ERR_clear_error();
  EXPECT_TRUE(observer.alpnStrictMismatch);

  // Without strict mode, a client offering no protocol is served.
  SslTestPair lenient({"h2", "http/1.1"}, {}, false);
  TlsHandshakeObserver lenientObserver;
  ASSERT_EQ(SetTlsHandshakeObserver(lenient.serverSsl.get(), &lenientObserver), 1);
  EXPECT_TRUE(PerformHandshake(lenient));
  EXPECT_FALSE(lenientObserver.alpnStrictMismatch);
}

TEST(TlsContextTest, SniNameWithTrailingDotSelectsItsRoute) {
  std::string commonName;
  ASSERT_TRUE(HandshakeWithServerName("api.example.com.", commonName));
  EXPECT_EQ(commonName, "server-a");
  ASSERT_TRUE(HandshakeWithServerName("API.example.com", commonName));
  EXPECT_EQ(commonName, "server-a");
  ASSERT_TRUE(HandshakeWithServerName("api.example.com..", commonName));
  EXPECT_EQ(commonName, "localhost");
}

namespace {

// 'cfg', with an "api.example.com" route serving the "server-a" certificate.
TLSConfig WithSniRoute(TLSConfig cfg) {
  const auto& serverA = CertKeyCache::Get().serverA;
  cfg.withTlsSniCertificateMemory("api.example.com", serverA.first, serverA.second);
  return cfg;
}

}  // namespace

TEST(TlsContextTest, SniRouteHasTheSettingsOfTheDefaultContext) {
  TLSConfig cfg = WithSniRoute(MakeTlsConfig({"h2", "http/1.1"}, false));
  cfg.requestClientCert = true;
  cfg.withTlsTrustedClientCert(CertKeyCache::Get().client.first);
  cfg.withTlsMinVersion("TLS1.2").withTlsMaxVersion("TLS1.2");
  cfg.withTlsSessionTickets(true).withTlsSessionTicketLifetime(std::chrono::minutes{30});
  SslTestPair pair(std::move(cfg), {"http/1.1"});
  ASSERT_EQ(::SSL_set_tlsext_host_name(pair.clientSsl.get(), "api.example.com"), 1);
  ASSERT_TRUE(PerformHandshake(pair));
  EXPECT_EQ(PeerCommonName(pair.clientSsl.get()), "server-a");

  const unsigned char* alpn = nullptr;
  unsigned int alpnSize = 0;
  ::SSL_get0_alpn_selected(pair.clientSsl.get(), &alpn, &alpnSize);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(alpn), alpnSize), "http/1.1");

  auto* defaultCtx = reinterpret_cast<SSL_CTX*>(pair.context.raw());
  SSL_CTX* routeCtx = ::SSL_get_SSL_CTX(pair.serverSsl.get());
  ASSERT_NE(routeCtx, defaultCtx);
  EXPECT_EQ(::SSL_CTX_get_options(routeCtx), ::SSL_CTX_get_options(defaultCtx));
  EXPECT_EQ(::SSL_CTX_get_min_proto_version(routeCtx), TLS1_2_VERSION);
  EXPECT_EQ(::SSL_CTX_get_max_proto_version(routeCtx), TLS1_2_VERSION);
  EXPECT_EQ(::SSL_CTX_get_verify_mode(routeCtx), ::SSL_CTX_get_verify_mode(defaultCtx));
  EXPECT_EQ(sk_X509_NAME_num(::SSL_CTX_get_client_CA_list(routeCtx)), 1);
  EXPECT_EQ(::SSL_CTX_get_session_cache_mode(routeCtx), SSL_SESS_CACHE_OFF);
  EXPECT_EQ(::SSL_CTX_get_timeout(routeCtx), 1800);
}

TEST(TlsContextTest, SniRouteAppliesTheStrictAlpnMode) {
  SslTestPair pair(WithSniRoute(MakeTlsConfig({"h2"}, true)), {"http/1.1"});
  ASSERT_EQ(::SSL_set_tlsext_host_name(pair.clientSsl.get(), "api.example.com"), 1);
  TlsHandshakeObserver observer;
  ASSERT_EQ(SetTlsHandshakeObserver(pair.serverSsl.get(), &observer), 1);
  EXPECT_FALSE(PerformHandshake(pair));
  ::ERR_clear_error();
  EXPECT_TRUE(observer.alpnStrictMismatch);
}

TEST(TlsContextTest, SniRouteCallsTheRevocationCallback) {
  const auto& clientCert = CertKeyCache::Get().client;
  for (const TlsRevocationStatus status : {TlsRevocationStatus::Good, TlsRevocationStatus::Revoked}) {
    RevocationDecision decision{status};
    TLSConfig cfg = WithSniRoute(MakeTlsConfig({}, false));
    cfg.requireClientCert = true;
    cfg.withTlsTrustedClientCert(clientCert.first).withTlsRevocationCallback(&DecideCertificateStatus, &decision);
    SslTestPair pair(std::move(cfg), {});
    ASSERT_EQ(::SSL_set_tlsext_host_name(pair.clientSsl.get(), "api.example.com"), 1);
    InstallClientCertificate(pair, clientCert);

    EXPECT_EQ(PerformHandshake(pair), status == TlsRevocationStatus::Good);
    EXPECT_GT(decision.calls, 0);
    ::ERR_clear_error();
  }
}

#ifndef NDEBUG
TEST(TlsContextTest, SniRouteLogsItsSessionKeys) {
  test::ScopedTempDir tmpDir;
  const std::filesystem::path keyLogPath = tmpDir.dirPath() / "tls.keys";
  TLSConfig cfg = WithSniRoute(MakeTlsConfig({}, false));
  cfg.withTlsKeyLogFile(keyLogPath.string());
  SslTestPair pair(std::move(cfg), {});
  ASSERT_EQ(::SSL_set_tlsext_host_name(pair.clientSsl.get(), "api.example.com"), 1);
  ASSERT_TRUE(PerformHandshake(pair));
  EXPECT_EQ(PeerCommonName(pair.clientSsl.get()), "server-a");

  std::ifstream keyLog(keyLogPath);
  const std::string contents{std::istreambuf_iterator<char>(keyLog), std::istreambuf_iterator<char>()};
  EXPECT_TRUE(contents.contains("SERVER_HANDSHAKE_TRAFFIC_SECRET"));
}
#else
TEST(TlsContextTest, KeyLogFileIsRejectedInReleaseBuilds) {
  test::ScopedTempDir tmpDir;
  const std::filesystem::path keyLogPath = tmpDir.dirPath() / "tls.keys";
  TLSConfig cfg = MakeTlsConfig({}, false);
  cfg.withTlsKeyLogFile(keyLogPath.string());
  EXPECT_THROW(TlsContext{cfg}, std::invalid_argument);
  EXPECT_FALSE(std::filesystem::exists(keyLogPath));
}
#endif

namespace {

// A default certificate for "localhost" with an "api.example.com" route, in strict SNI mode.
TLSConfig MakeStrictSniConfig() {
  const auto& certificates = CertKeyCache::Get();
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certificates.localhost.first)
      .withKeyPem(certificates.localhost.second)
      .withTlsSniCertificateMemory("api.example.com", certificates.serverA.first, certificates.serverA.second)
      .withTlsSniMustMatch();
  return cfg;
}

struct SniHandshakeResult {
  std::string peerCommonName;
  int clientErrorReason{0};  // reason of the first error of the client, the alert it received on failure
  bool ok{false};
  bool strictMismatch{false};  // flagged on the handshake observer of the server
};

// Handshakes with a client sending 'serverName', or no server name when it is null.
SniHandshakeResult HandshakeWithSni(TLSConfig cfg, const char* serverName, int maxVersion = TLS1_3_VERSION) {
  SslTestPair pair(std::move(cfg), {});
  TlsHandshakeObserver observer;
  EXPECT_EQ(SetTlsHandshakeObserver(pair.serverSsl.get(), &observer), 1);
  EXPECT_EQ(::SSL_set_max_proto_version(pair.clientSsl.get(), maxVersion), 1);
  if (serverName != nullptr) {
    EXPECT_EQ(::SSL_set_tlsext_host_name(pair.clientSsl.get(), serverName), 1);
  }
  SniHandshakeResult result;
  result.ok = PerformHandshake(pair);
  result.strictMismatch = observer.sniStrictMismatch;
  result.clientErrorReason = ERR_GET_REASON(::ERR_peek_error());
  ::ERR_clear_error();
  if (result.ok) {
    result.peerCommonName = PeerCommonName(pair.clientSsl.get());
  }
  return result;
}

}  // namespace

TEST(TlsContextTest, StrictSniServesTheNamesOfTheRoutesAndOfTheDefaultCertificate) {
  for (int maxVersion : {TLS1_2_VERSION, TLS1_3_VERSION}) {
    for (const auto& [serverName, commonName] : {
             std::pair{"api.example.com", "server-a"},
             std::pair{"API.example.com.", "server-a"},
             std::pair{"localhost", "localhost"},
             std::pair{"LOCALHOST.", "localhost"},
         }) {
      const auto result = HandshakeWithSni(MakeStrictSniConfig(), serverName, maxVersion);
      EXPECT_TRUE(result.ok) << serverName << ' ' << maxVersion;
      EXPECT_FALSE(result.strictMismatch) << serverName;
      EXPECT_EQ(result.peerCommonName, commonName) << serverName;
    }
  }
}

TEST(TlsContextTest, StrictSniRejectsAnUnknownNameWithAnUnrecognizedNameAlert) {
  // "server-a" is a name of the certificate of the route, not its pattern. "." is empty without its trailing dot.
  for (int maxVersion : {TLS1_2_VERSION, TLS1_3_VERSION}) {
    for (const char* serverName : {"unknown.example.com", "example.com", "deep.api.example.com", "server-a", "."}) {
      const auto result = HandshakeWithSni(MakeStrictSniConfig(), serverName, maxVersion);
      EXPECT_FALSE(result.ok) << serverName << ' ' << maxVersion;
      EXPECT_TRUE(result.strictMismatch) << serverName;
      EXPECT_EQ(result.clientErrorReason, SSL_R_TLSV1_UNRECOGNIZED_NAME) << serverName << ' ' << maxVersion;
    }
  }

  // Without strict mode, the default certificate is served.
  TLSConfig lenient = MakeStrictSniConfig();
  lenient.withTlsSniMustMatch(false);
  const auto result = HandshakeWithSni(std::move(lenient), "unknown.example.com");
  EXPECT_TRUE(result.ok);
  EXPECT_FALSE(result.strictMismatch);
  EXPECT_EQ(result.peerCommonName, "localhost");
}

TEST(TlsContextTest, StrictSniRejectsAClientSendingNoServerName) {
  // missing_extension only exists in TLS 1.3: OpenSSL sends handshake_failure below (RFC 8446 §9.2).
  for (const auto& [maxVersion, alertReason] : {
           std::pair{TLS1_3_VERSION, SSL_R_TLSV13_ALERT_MISSING_EXTENSION},
           std::pair{TLS1_2_VERSION, SSL_R_SSLV3_ALERT_HANDSHAKE_FAILURE},
       }) {
    const auto result = HandshakeWithSni(MakeStrictSniConfig(), nullptr, maxVersion);
    EXPECT_FALSE(result.ok) << maxVersion;
    EXPECT_TRUE(result.strictMismatch) << maxVersion;
    EXPECT_EQ(result.clientErrorReason, alertReason) << maxVersion;
  }

  TLSConfig lenient = MakeStrictSniConfig();
  lenient.withTlsSniMustMatch(false);
  const auto result = HandshakeWithSni(std::move(lenient), nullptr);
  EXPECT_TRUE(result.ok);
  EXPECT_FALSE(result.strictMismatch);
  EXPECT_EQ(result.peerCommonName, "localhost");
}

TEST(TlsContextTest, StrictSniWithoutRoutesOnlyServesTheNamesOfTheDefaultCertificate) {
  const auto& certificates = CertKeyCache::Get();
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certificates.localhost.first).withKeyPem(certificates.localhost.second).withTlsSniMustMatch();

  EXPECT_TRUE(HandshakeWithSni(cfg, "localhost").ok);
  for (const char* serverName : {"other.example.com", static_cast<const char*>(nullptr)}) {
    const auto result = HandshakeWithSni(cfg, serverName);
    EXPECT_FALSE(result.ok);
    EXPECT_TRUE(result.strictMismatch);
  }

  // An SSL object without a handshake observer is rejected all the same.
  SslTestPair unobserved(cfg, {});
  ASSERT_EQ(::SSL_set_tlsext_host_name(unobserved.clientSsl.get(), "other.example.com"), 1);
  EXPECT_FALSE(PerformHandshake(unobserved));
  ::ERR_clear_error();
}

TEST(TlsContextTest, StrictSniMatchesAWildcardDefaultCertificateOnOneLabel) {
  const auto certKey = test::MakeEphemeralCertKey("*.example.com", 3600, test::KeyAlgorithm::EcdsaP256);
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second).withTlsSniMustMatch();

  EXPECT_TRUE(HandshakeWithSni(cfg, "api.example.com").ok);
  EXPECT_TRUE(HandshakeWithSni(cfg, "API.EXAMPLE.COM.").ok);
  for (const char* serverName : {"example.com", "deep.api.example.com", "api.example.org"}) {
    const auto result = HandshakeWithSni(cfg, serverName);
    EXPECT_FALSE(result.ok) << serverName;
    EXPECT_EQ(result.clientErrorReason, SSL_R_TLSV1_UNRECOGNIZED_NAME) << serverName;
  }
}

TEST(TlsContextTest, StrictSniServesEveryDnsNameOfTheDefaultCertificateAndNothingElse) {
  const auto certKey = test::MakeEphemeralCertKey(
      "localhost", 3600, test::KeyAlgorithm::EcdsaP256,
      "IP:127.0.0.1,DNS:example.com,email:admin@example.com,DNS:*.api.example.com,DNS:*.org");
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second).withTlsSniMustMatch();

  for (const char* serverName : {"example.com", "EXAMPLE.com.", "v1.api.example.com"}) {
    EXPECT_TRUE(HandshakeWithSni(cfg, serverName).ok) << serverName;
  }
  // Neither the subject CN, an IP address, an e-mail address, nor a wildcard followed by a single label.
  for (const char* serverName : {"localhost", "127.0.0.1", "admin@example.com", "example.org", "api.example.com"}) {
    const auto result = HandshakeWithSni(cfg, serverName);
    EXPECT_FALSE(result.ok) << serverName;
    EXPECT_TRUE(result.strictMismatch) << serverName;
  }
}

TEST(TlsContextTest, StrictSniWithADefaultCertificateWithoutSubjectAltNamesOnlyServesTheRoutes) {
  const auto& certificates = CertKeyCache::Get();
  const auto certKey = test::MakeEphemeralCertKey("localhost", 3600, test::KeyAlgorithm::EcdsaP256, "");
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second).withTlsSniMustMatch();
  EXPECT_FALSE(HandshakeWithSni(cfg, "localhost").ok);

  cfg.withTlsSniCertificateMemory("api.example.com", certificates.serverA.first, certificates.serverA.second);
  EXPECT_TRUE(HandshakeWithSni(cfg, "api.example.com").ok);
  EXPECT_FALSE(HandshakeWithSni(cfg, "localhost").ok);
}

TEST(TlsContextTest, CipherPoliciesServeEcdsaCertificatesOverTls12) {
  const auto ecdsaCertKey = test::MakeEphemeralCertKey("localhost", 3600, test::KeyAlgorithm::EcdsaP256);
  for (auto policy :
       {TLSConfig::CipherPolicy::Modern, TLSConfig::CipherPolicy::Compatibility, TLSConfig::CipherPolicy::Legacy}) {
    TLSConfig cfg;
    cfg.enabled = true;
    cfg.withCertPem(ecdsaCertKey.first).withKeyPem(ecdsaCertKey.second).withTlsCipherPolicy(policy);
    SslTestPair pair(std::move(cfg), {});
    ASSERT_EQ(::SSL_set_max_proto_version(pair.clientSsl.get(), TLS1_2_VERSION), 1);
    EXPECT_TRUE(PerformHandshake(pair)) << static_cast<int>(policy);
    ::ERR_clear_error();
  }
}

TEST(TlsContextTest, LegacyCipherPolicyAcceptsCbcSuitesForEcdsaAndRsaCertificates) {
  const auto ecdsaCertKey = test::MakeEphemeralCertKey("localhost", 3600, test::KeyAlgorithm::EcdsaP256);
  const auto& rsaCertKey = CertKeyCache::Get().localhost;
  for (const auto& [certKey, cipher] :
       {std::pair{&ecdsaCertKey, "ECDHE-ECDSA-AES128-SHA"}, std::pair{&rsaCertKey, "ECDHE-RSA-AES128-SHA"}}) {
    TLSConfig cfg;
    cfg.enabled = true;
    cfg.withCertPem(certKey->first).withKeyPem(certKey->second).withTlsCipherPolicy(TLSConfig::CipherPolicy::Legacy);
    SslTestPair pair(std::move(cfg), {});
    ASSERT_EQ(::SSL_set_max_proto_version(pair.clientSsl.get(), TLS1_2_VERSION), 1);
    ASSERT_EQ(::SSL_set_cipher_list(pair.clientSsl.get(), cipher), 1);
    EXPECT_TRUE(PerformHandshake(pair)) << cipher;
    ::ERR_clear_error();
  }
}

TEST(TlsTransportTest, StaleErrorOfAnotherOpenSslUserDoesNotFailTheHandshake) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  // Left by unrelated code of the same thread (a JWT signature check, say).
  ERR_raise(ERR_LIB_RSA, ERR_R_INTERNAL_ERROR);
  char buf[16];
  // No ClientHello yet: the handshake would block.
  const auto res = transport.read(buf, sizeof(buf));
  EXPECT_EQ(res.want, TransportHint::ReadReady);
  EXPECT_EQ(::ERR_peek_error(), 0U);
}

TEST(TlsTransportTest, StaleErrorOfAnotherOpenSslUserDoesNotFailReadsAndWrites) {
  SslTestPair pair({"http/1.1"}, {"http/1.1"});
  ASSERT_TRUE(PerformHandshake(pair));
  SetNonBlocking(pair.serverFd.fd());
  TlsTransport transport(std::move(pair.serverSsl));

  ERR_raise(ERR_LIB_RSA, ERR_R_INTERNAL_ERROR);
  char buf[16];
  // No data: the read would block, which must not look like a failure.
  auto res = transport.read(buf, sizeof(buf));
  EXPECT_EQ(res.want, TransportHint::ReadReady);
  EXPECT_EQ(res.bytesProcessed, 0U);

  ERR_raise(ERR_LIB_RSA, ERR_R_INTERNAL_ERROR);
  res = transport.write("hello");
  EXPECT_EQ(res.want, TransportHint::None);
  EXPECT_EQ(res.bytesProcessed, 5U);
  EXPECT_EQ(::ERR_peek_error(), 0U);
}

namespace {

// A self-signed certificate with a 512-bit RSA key: too weak for any OpenSSL security level above 0.
std::pair<std::string, std::string> MakeWeakRsaCertKey() {
  PKeyPtr key(::EVP_RSA_gen(512), &::EVP_PKEY_free);
  EXPECT_NE(key, nullptr);
  X509Ptr cert(::X509_new(), &::X509_free);
  ::ASN1_INTEGER_set(::X509_get_serialNumber(cert.get()), 1);
  ::X509_gmtime_adj(::X509_getm_notBefore(cert.get()), 0);
  ::X509_gmtime_adj(::X509_getm_notAfter(cert.get()), 3600);
  ::X509_set_pubkey(cert.get(), key.get());
  test::SetSelfIssuedName(cert.get(), "weak");
  EXPECT_GT(::X509_sign(cert.get(), key.get(), ::EVP_sha256()), 0);
  auto certBio = MakeMemoryBio();
  auto keyBio = MakeMemoryBio();
  EXPECT_EQ(::PEM_write_bio_X509(certBio.get(), cert.get()), 1);
  EXPECT_EQ(::PEM_write_bio_PrivateKey(keyBio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr), 1);
  const auto content = [](BIO* bio) {
    char* data = nullptr;
    const long size = ::BIO_get_mem_data(bio, &data);
    return std::string(data, static_cast<std::size_t>(size));
  };
  return {content(certBio.get()), content(keyBio.get())};
}

}  // namespace

TEST(TlsContextTest, CertificatesRejectedByTheSecurityLevelThrow) {
  const auto weak = MakeWeakRsaCertKey();
  ASSERT_FALSE(weak.first.empty());
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(weak.first).withKeyPem(weak.second);
  try {
    TlsContext ctx(cfg);
    ADD_FAILURE() << "TlsContext construction should fail";
  } catch (const std::runtime_error& ex) {
    EXPECT_TRUE(std::string_view(ex.what()).starts_with("Failed to use the in-memory TLS certificate: ")) << ex.what();
  }
  EXPECT_EQ(::ERR_peek_error(), 0U);

  // A valid leaf certificate followed by a weak intermediate one.
  const auto chain = test::MakeCertificateChain("localhost");
  cfg.withCertPem(chain.leafCertPem + weak.first).withKeyPem(chain.leafKeyPem);
  try {
    TlsContext ctx(cfg);
    ADD_FAILURE() << "TlsContext construction should fail";
  } catch (const std::runtime_error& ex) {
    EXPECT_TRUE(std::string_view(ex.what()).starts_with("Failed to add an intermediate certificate")) << ex.what();
  }
  EXPECT_EQ(::ERR_peek_error(), 0U);
}

#if AERONET_WANT_MALLOC_OVERRIDES
namespace {

// The caller of OpenSSL of each allocation recorded, null for the allocations made without OpenSSL (for all of them
// when OpenSSL is linked statically, its frames being those of the executable).
vector<const void*> gOpenSslCallers;

struct AddressRange {
  [[nodiscard]] bool contains(uintptr_t address) const { return address >= begin && address < end; }

  uintptr_t begin{0};
  uintptr_t end{0};
};

// The addresses of the library, or of the executable, that 'address' belongs to.
AddressRange LibraryAt(uintptr_t address) {
  struct Search {
    uintptr_t address;
    AddressRange library;
  };
  Search search{.address = address, .library = {}};
  ::dl_iterate_phdr(
      [](dl_phdr_info* pInfo, std::size_t, void* pArg) {
        auto& found = *static_cast<Search*>(pArg);
        AddressRange library{.begin = std::numeric_limits<uintptr_t>::max(), .end = 0};
        for (const auto& header : std::span(pInfo->dlpi_phdr, pInfo->dlpi_phnum)) {
          if (header.p_type == PT_LOAD) {
            const uintptr_t begin = pInfo->dlpi_addr + header.p_vaddr;
            library.begin = std::min(library.begin, begin);
            library.end = std::max(library.end, begin + header.p_memsz);
          }
        }
        if (!library.contains(found.address)) {
          return 0;
        }
        found.library = library;
        return 1;
      },
      &search);
  return search.library;
}

// Called by malloc() and calloc().
void RecordOpenSslCaller() {
  struct Search {
    int depth;
    const void* pCaller;
  };
  Search search{.depth = 0, .pCaller = nullptr};
  ::_Unwind_Backtrace(
      [](_Unwind_Context* pContext, void* pArg) {
        static const AddressRange kExecutable = LibraryAt(reinterpret_cast<uintptr_t>(&RecordOpenSslCaller));
        static const AddressRange kLibSsl = LibraryAt(reinterpret_cast<uintptr_t>(&::SSL_CTX_new));
        static const AddressRange kLibCrypto = LibraryAt(reinterpret_cast<uintptr_t>(&::ERR_peek_error));
        auto& found = *static_cast<Search*>(pArg);
        const uintptr_t address = ::_Unwind_GetIP(pContext);
        // The first two frames: this function, and malloc().
        if (++found.depth <= 2) {
          return _URC_NO_REASON;
        }
        if (!kExecutable.contains(address) && (kLibSsl.contains(address) || kLibCrypto.contains(address))) {
          return _URC_NO_REASON;
        }
        if (found.depth > 3) {
          found.pCaller = reinterpret_cast<const void*>(address);
        }
        return _URC_END_OF_STACK;
      },
      &search);
  gOpenSslCallers.push_back(search.pCaller);
}

// Whether to fail the allocation 'idx' of the ones recorded: all the allocations made without OpenSSL, but only the
// ones at 0, 1, 2, 4, 8... allocations from the first or the last one of each call of OpenSSL. Decoding a key makes
// about 900 of them, most of whose failures are tolerated.
bool IsFailureTested(uint32_t idx) {
  const void* pCaller = gOpenSslCallers[idx];
  if (pCaller == nullptr) {
    return true;
  }
  const auto isOtherCall = [pCaller](const void* pOther) { return pOther != pCaller; };
  const auto it = gOpenSslCallers.begin() + idx;
  const auto isTestedDistance = [](std::ptrdiff_t distance) {
    return distance == 0 || std::has_single_bit(static_cast<std::size_t>(distance));
  };
  return isTestedDistance(std::find_if(it, gOpenSslCallers.end(), isOtherCall) - it - 1) ||
         isTestedDistance(std::find_if(std::reverse_iterator(it), gOpenSslCallers.rend(), isOtherCall) -
                          std::reverse_iterator(it));
}

}  // namespace

TEST(TlsContextTest, AllocationFailuresDuringConstructionThrowCleanly) {
  // A certificate chain, a trusted certificate bundle, session tickets and the names of the certificate for strict SNI:
  // the allocations of aeronet's own code. ECDSA certificates only: their parsing allocates much less than RSA ones.
  const auto chain = test::MakeCertificateChain("localhost");
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(chain.fullChainPem()).withKeyPem(chain.leafKeyPem);
  cfg.requestClientCert = true;
  cfg.withTlsTrustedClientCert(chain.rootCertPem + chain.intermediateCertPem);
  cfg.withTlsSessionTickets(true);
  cfg.withTlsSniMustMatch();
  {
    // Lazy global initialization of OpenSSL (it would stay failed for the whole process).
    TlsContext warmUp(cfg);
  }

  static constexpr uint32_t kMaxAllocs = 1U << 20U;
  gOpenSslCallers.reserve(kMaxAllocs);  // the recording cannot allocate
  test::g_on_thread_allocation = &RecordOpenSslCaller;
  {
    TlsContext ctx(cfg);
    test::g_on_thread_allocation = nullptr;
  }
  ASSERT_LT(gOpenSslCallers.size(), kMaxAllocs);

  int nbFailedConstructions = 0;
  // Beyond the allocations recorded, until the construction completes without failure.
  for (uint32_t allocIdx = 0;; ++allocIdx) {
    if (allocIdx < gOpenSslCallers.size() && !IsFailureTested(allocIdx)) {
      continue;
    }
    test::FailNextMalloc(static_cast<int>(allocIdx), 1);
    bool constructed = false;
    try {
      TlsContext ctx(cfg);
      constructed = true;
    } catch (const std::exception&) {
      ++nbFailedConstructions;
    }
    const bool failureInjected = __atomic_load_n(&test::g_malloc_failure_counter, __ATOMIC_RELAXED) == 0;
    test::ResetToSysMalloc();
    if (!constructed) {
      // A failed construction leaves the OpenSSL error queue of the thread empty.
      ASSERT_EQ(::ERR_peek_error(), 0U) << allocIdx;
    } else if (!failureInjected) {
      break;
    }
    // OpenSSL may tolerate a failed allocation, leaving an error behind (that TLS I/O ignores).
    ::ERR_clear_error();
  }
  EXPECT_GT(nbFailedConstructions, 0);
  gOpenSslCallers = {};
}
#endif

TEST(TlsContextTest, ContextOptionsPrioritizeChachaForClientsPreferringIt) {
  TlsContext context(MakeTlsConfig({}, false));
  EXPECT_NE(::SSL_CTX_get_options(reinterpret_cast<SSL_CTX*>(context.raw())) & SSL_OP_PRIORITIZE_CHACHA, 0U);
}

#if AERONET_WANT_MALLOC_OVERRIDES

TEST(TlsSocketBioTest, AllocationFailureThrows) {
  SslTestPair pair({}, {});
  {
    test::FailAllAllocationsGuard guard;
    EXPECT_THROW(SetNoSignalFd(pair.serverSsl.get(), pair.serverFd.fd()), std::bad_alloc);
  }
  // The connection keeps its BIOs.
  EXPECT_TRUE(PerformHandshake(pair));
}

TEST(TlsContextTest, TlsContextBadAlloc) {
  auto certKey = CertKeyCache::Get().localhost;
  TLSConfig cfg;
  cfg.enabled = true;
  cfg.withCertPem(certKey.first).withKeyPem(certKey.second);

  test::FailAllAllocationsGuard guard;
  EXPECT_THROW(
      {
        TlsContext ctx(cfg);
        (void)ctx;
      },
      std::bad_alloc);
}

#endif

}  // namespace tls_test
