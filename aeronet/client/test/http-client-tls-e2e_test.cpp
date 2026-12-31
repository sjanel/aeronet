#include <gtest/gtest.h>
#ifdef AERONET_LINUX
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/prov_ssl.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/tls1.h>
#include <openssl/types.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/base-fd.hpp"
#include "aeronet/char-hexadecimal-converter.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/client-connection.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client-exception.hpp"
#include "aeronet/http-client-tls-context.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/router.hpp"
#include "aeronet/scoped-env-var.hpp"
#include "aeronet/sigpipe-test-helpers.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test-tls-helper.hpp"
#include "aeronet/tls-config.hpp"
#include "aeronet/tls-raii.hpp"
#include "aeronet/tls-transport.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/upgraded-connection.hpp"
#include "collecting-body-sink.hpp"
#include "http-client-test-access.hpp"

#ifdef AERONET_LINUX
#include "aeronet/sigpipe-blocker.hpp"
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-client.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-upgrade.hpp"
#endif

namespace aeronet {
namespace {

// Write PEM text to a unique temp file in a RAII wrapper.
struct TempPemWriter {
  TempPemWriter(std::string_view pem, std::string_view tag) {
    static int counter = 0;
    path = std::filesystem::temp_directory_path() /
           ("aeronet-client-test-" + std::string(tag) + "-" + std::to_string(++counter) + ".pem");
    std::ofstream(path) << pem;
  }

  TempPemWriter(const TempPemWriter&) = delete;
  TempPemWriter& operator=(const TempPemWriter&) = delete;
  TempPemWriter(TempPemWriter&&) = delete;
  TempPemWriter& operator=(TempPemWriter&&) = delete;

  ~TempPemWriter() { std::filesystem::remove(path); }

  [[nodiscard]] std::string string() const { return path.string(); }

  std::filesystem::path path;
};

// A certificate and key named "test-client", unrelated to test::SharedEphemeralCertKey(), generated once: the
// generation of an RSA key takes 50 to 200 ms.
const std::pair<std::string, std::string>& ClientCertKey() {
  static const auto kCertKey = test::MakeEphemeralCertKey("test-client");
  return kCertKey;
}

// Returns the response of a successful request. A failed one throws an exception naming the HttpClientErrc, which
// gtest reports as the test failure: a bare std::expected::value() would only say "Bad expected access".
HttpResponse Unwrap(HttpClientResult result) {
  if (!result) {
    throw std::runtime_error("HttpClient request failed: " + std::string(ErrcToStr(result.error())));
  }
  return std::move(*result);
}

// HTTPS end-to-end: an aeronet TLS server with an ephemeral self-signed cert, hit by HttpClient.
class HttpClientTlsE2ETest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto& [certPem, keyPem] = test::SharedEphemeralCertKey();
    _certPem = certPem;

    TLSConfig tls;
    tls.enabled = true;
    tls.withCertPem(certPem).withKeyPem(keyPem);

    Router router;
    router.setPath(http::Method::GET, "/secure",
                   [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, "secret", "text/plain"); });
    router.setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) {
      return req.makeResponse(http::StatusCodeOK, req.body(), "application/test");
    });
    router.setPath(http::Method::GET, "/to-cleartext", [](const HttpRequestView& req) {
      auto resp = req.makeResponse(http::StatusCodeFound);
      resp.location("http://localhost:1/secure");
      return resp;
    });
    router.setPath(http::Method::GET, "/to-cleartext-with-body", [](const HttpRequestView& req) {
      auto resp = req.makeResponse(http::StatusCodeFound, "moved to cleartext", "text/plain");
      resp.location("http://localhost:1/secure");
      return resp;
    });

    HttpServerConfig cfg;
    // Keep-alive must stay comfortably longer than a TLS handshake can take on a loaded CI runner: above the 10 s
    // default handshakeTimeout, the dedicated bound for a handshake. The keep-alive sweep reaps a connection whose
    // deadline elapses, and a connection still completing its handshake is not exempt. A shorter value made the
    // server reap a legitimate handshake of a starved test process (Windows Debug CI: ~6 s fixture setup, then
    // the 5 s keep-alive elapsed), surfacing as a flaky failed request on the client. These tests never assert on
    // idle-reaping, so there is no reason to tighten it.
    cfg.withPort(0).withKeepAliveTimeout(std::chrono::seconds{15}).withPollInterval(std::chrono::milliseconds{20});
    cfg.tls = std::move(tls);

    _server = std::make_unique<SingleHttpServer>(std::move(cfg), std::move(router));
    _port = _server->port();
    _server->start();
  }

  void TearDown() override { _server.reset(); }

  [[nodiscard]] std::string url(std::string_view path) const {
    return "https://localhost:" + std::to_string(_port) + std::string(path);
  }

  std::unique_ptr<SingleHttpServer> _server;
  std::string _certPem;
  uint16_t _port{0};
};

std::string MakeMismatchedAlgorithmKeyPem(std::string_view certPem) {
  auto certBio = MakeBio(::BIO_new_mem_buf(certPem.data(), static_cast<int>(certPem.size())));
  auto cert = MakeX509(::PEM_read_bio_X509(certBio.get(), nullptr, nullptr, nullptr));

  auto* pub = ::X509_get0_pubkey(cert.get());
  const int certKeyType = ::EVP_PKEY_get_base_id(pub);

  auto newKey = MakePKey((certKeyType == EVP_PKEY_RSA) ? ::EVP_EC_gen("P-256") : ::EVP_RSA_gen(2048));
  auto outBio = MakeBio(::BIO_new(::BIO_s_mem()));
  ::PEM_write_bio_PrivateKey(outBio.get(), newKey.get(), nullptr, nullptr, 0, nullptr, nullptr);
  char* data = nullptr;
  const long len = ::BIO_get_mem_data(outBio.get(), &data);
  return {data, static_cast<std::size_t>(len)};
}

}  // namespace

TEST_F(HttpClientTlsE2ETest, GetOverTlsWithoutVerification) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed cert, not in any trust store
  HttpClient client(cfg);
  auto resp = Unwrap(client.get(url("/secure")));
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "secret");
}

TEST_F(HttpClientTlsE2ETest, RedirectToCleartextIsNotFollowed) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed cert, not in any trust store
  HttpClient client(cfg);
  // The redirect response is returned as is: following it would send the request in clear.
  auto resp = Unwrap(client.get(url("/to-cleartext")));
  EXPECT_EQ(resp.status(), http::StatusCodeFound);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Location), "http://localhost:1/secure");
}

// A redirect to follow is received whole for a sink request: when it turns out not to be followed, it is the final
// response, delivered to the sink from the receive buffer, without copy.
TEST_F(HttpClientTlsE2ETest, RedirectToCleartextIsDeliveredToTheSinkWithoutCopy) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed cert, not in any trust store
  HttpClient client(cfg);
  test::CollectingBodySink sink;
  auto result = client.get(url("/to-cleartext-with-body"), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->status(), http::StatusCodeFound);
  EXPECT_TRUE(result->bodyInMemory().empty());
  EXPECT_EQ(sink.headCalls, 1U);
  EXPECT_EQ(sink.status, http::StatusCodeFound);
  EXPECT_EQ(sink.contentType, "text/plain");
  EXPECT_EQ(sink.bodySize, sink.body.size());
  EXPECT_EQ(sink.body, "moved to cleartext");
  EXPECT_EQ(sink.bodyCalls, 1U);
  EXPECT_TRUE(HttpClientTest::InScratch(client, sink.firstChunkData));
}

TEST_F(HttpClientTlsE2ETest, VerificationFailsForUntrustedCert) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;  // default trust store does not contain our ephemeral CA
  HttpClient client(cfg);
  // The handshake completes the TCP connect but the peer certificate is rejected: a runtime TLS error.
  auto result = client.get(url("/secure"));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::tlsError);
}

TEST_F(HttpClientTlsE2ETest, TrustsServerViaCaFile) {
  // Trust the server's self-signed cert by pointing the client at it as a CA file: exercises the
  // SSL_CTX_load_verify_locations (CA-file) trust-store branch with a successful verification.
  const TempPemWriter caPath(_certPem, "ca");
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;
  cfg.withTlsCaFile(caPath.string());
  HttpClient client(cfg);
  auto resp = Unwrap(client.get(url("/secure")));
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "secret");
}

#ifdef AERONET_POSIX
TEST_F(HttpClientTlsE2ETest, TrustsServerViaSslCertFileEnvWithoutExplicitCa) {
  // With no explicit CA configured, the client falls back to the system trust store, which honours the
  // SSL_CERT_FILE environment variable (and therefore skips the well-known-location augmentation). Point it
  // at the server's self-signed cert and verification passes without any withTlsCaFile call.
  const TempPemWriter caPath(_certPem, "envca");
  const std::string caPathStr = caPath.string();

  test::ScopedEnvVar sslCertFile("SSL_CERT_FILE", caPathStr.c_str());

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;  // no explicit CA file/path -> system store, which includes SSL_CERT_FILE
  HttpClient client(cfg);
  auto resp = Unwrap(client.get(url("/secure")));
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "secret");
}
#endif  // AERONET_POSIX

TEST_F(HttpClientTlsE2ETest, BadCaFileThrows) {
  // A non-existent CA file makes SSL_CTX_load_verify_locations fail at context build time.
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;
  cfg.withTlsCaFile("/nonexistent/aeronet-no-such-ca.pem");
  HttpClient client(cfg);
  EXPECT_THROW({ [[maybe_unused]] auto res = client.get(url("/secure")); }, HttpClientException);
}

// Over TLS a file body cannot use sendfile(2) (the bytes must be encrypted in user space), so the client
// falls back to reading the file in bounded chunks and writing them through the TLS transport. A large,
// multi-chunk file must still be echoed back byte-for-byte.
TEST_F(HttpClientTlsE2ETest, PostFileBodyOverTlsUsesReadWriteFallback) {
  std::string payload((256UL * 1024) + 77, '\0');  // > 64 KiB chunk, non-aligned tail
  for (std::size_t idx = 0; idx < payload.size(); ++idx) {
    payload[idx] = static_cast<char>('A' + (idx % 61));
  }
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withDecompression(false);  // the echoed body crosses the wire whole
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::POST, url("/echo")).file(std::move(file), "application/octet-stream");
  auto resp = Unwrap(client.request(std::move(req)));
  EXPECT_EQ(resp.status(), 200);
  ASSERT_EQ(resp.bodyInMemory().size(), payload.size());
  EXPECT_EQ(resp.bodyInMemory(), payload);
}

// With keep-alive disabled, the wire head carrying the spliced 'Connection: close' header is built in the scratch
// buffer that the TLS file fallback then reuses to stage the file chunks: the whole file must still be echoed back.
TEST_F(HttpClientTlsE2ETest, PostFileBodyOverTlsWithKeepAliveOff) {
  std::string payload((128UL * 1024) + 5, '\0');  // > 64 KiB chunk
  for (std::size_t idx = 0; idx < payload.size(); ++idx) {
    payload[idx] = static_cast<char>('a' + (idx % 23));
  }
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.keepAlive = false;
  cfg.withDecompression(false);  // the echoed body crosses the wire whole
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::POST, url("/echo")).file(std::move(file), "application/octet-stream");
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto resp = Unwrap(client.request(req));
    EXPECT_EQ(resp.status(), 200);
    EXPECT_EQ(resp.headerValueOrEmpty(http::Connection), http::close);
    ASSERT_EQ(resp.bodyInMemory().size(), payload.size());
    EXPECT_EQ(resp.bodyInMemory(), payload);
  }
}

TEST_F(HttpClientTlsE2ETest, KeepAliveOverTls) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  HttpClient client(cfg);
  for (int i = 0; i < 3; ++i) {
    auto resp = Unwrap(client.get(url("/secure")));
    EXPECT_EQ(resp.status(), 200);
    EXPECT_EQ(resp.bodyInMemory(), "secret");
    EXPECT_EQ(HttpClientTest::IdleConnections(client), 1U);  // nothing left in the TLS layer after the response
  }
}

// Bodies of many records, whose limits match neither the reads of the client nor the read buffer of OpenSSL.
TEST_F(HttpClientTlsE2ETest, BodiesOfManyRecordsAreReadWhole) {
  std::string body(3UL << 20U, '\0');
  for (std::size_t pos = 0; pos < body.size(); ++pos) {
    body[pos] = static_cast<char>('a' + ((pos / 7U) % 26U));
  }
  for (const auto version : {TLSConfig::TLS_1_2, TLSConfig::TLS_1_3}) {
    for (const uint32_t readChunkBytes : {5000U, 16384U, 100000U}) {
      HttpClientConfig cfg;
      cfg.tlsVerifyPeer = false;
      cfg.tlsMinVersion = version;
      cfg.tlsMaxVersion = version;
      cfg.minReadChunkBytes = readChunkBytes;
      cfg.withDecompression(false);  // a compressed body would fit in one record
      HttpClient client(cfg);
      for (int requestIdx = 0; requestIdx < 2; ++requestIdx) {
        const HttpResponse resp = Unwrap(client.post(url("/echo"), body, "application/test"));
        EXPECT_TRUE(resp.bodyInMemory() == body) << readChunkBytes << ' ' << requestIdx;
        EXPECT_EQ(HttpClientTest::IdleConnections(client), 1U) << readChunkBytes << ' ' << requestIdx;
      }
    }
  }
}

TEST_F(HttpClientTlsE2ETest, HonoursCipherListAndVersionBounds) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  // Exercises the cipher-list + min/max protocol-version branches of the client TLS context setup.
  cfg.withTlsCipherList("HIGH").withTlsMinVersion(TLSConfig::TLS_1_2).withTlsMaxVersion(TLSConfig::TLS_1_3);
  HttpClient client(cfg);
  auto resp = Unwrap(client.get(url("/secure")));
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "secret");
}

TEST_F(HttpClientTlsE2ETest, UnsetMinVersionUsesLibraryDefault) {
  // An unset (default-constructed) min version is TLS 1.2, like the server's.
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.tlsMinVersion = TLSConfig::Version{};
  HttpClient client(cfg);
  auto resp = Unwrap(client.get(url("/secure")));
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "secret");
}

// --- TLS context build failures (all surface as HttpClientException at first-request time) ---

TEST(HttpClientTlsErrorTest, InvalidMinVersionThrows) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsMinVersion(TLSConfig::Version{1, 1});
  HttpClient client(cfg);
  EXPECT_THROW({ [[maybe_unused]] auto res = client.get("https://localhost:9/"); }, HttpClientException);
}

TEST(HttpClientTlsErrorTest, InvalidMaxVersionThrows) {
  // TLS 1.1 is unsupported, so ConfigureTlsProtocolBounds rejects it and the context build wraps it in
  // HttpClientException.
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsMaxVersion(TLSConfig::Version{1, 1});
  HttpClient client(cfg);
  EXPECT_THROW({ [[maybe_unused]] auto res = client.get("https://localhost:9/"); }, HttpClientException);
}

TEST(HttpClientTlsErrorTest, InvalidCipherListThrows) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsCipherList("THIS-IS-NOT-A-REAL-CIPHER");  // matches no cipher -> SSL_CTX_set_cipher_list fails
  HttpClient client(cfg);
  EXPECT_THROW({ [[maybe_unused]] auto res = client.get("https://localhost:9/"); }, HttpClientException);
}

TEST(HttpClientTlsErrorTest, GarbageInMemoryClientCertThrows) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsClientCertKeyMemory("not-a-pem-cert", "not-a-pem-key");  // PEM parse fails
  HttpClient client(cfg);
  EXPECT_THROW({ [[maybe_unused]] auto res = client.get("https://localhost:9/"); }, HttpClientException);
}

#if AERONET_WANT_MALLOC_OVERRIDES

TEST(HttpClientTlsErrorTest, SSLCtxAllocationFailureThrows) {
  // Simulate an SSL_CTX allocation failure by providing an invalid configuration that triggers the failure.
  HttpClientConfig cfg;

  test::FailNextMalloc(1);
  EXPECT_THROW(internal::HttpClientTlsContext{cfg}, HttpClientException);
}

#endif

TEST(HttpClientTlsErrorTest, ValidCertificateWithGarbageInMemoryKeyThrows) {
  const auto& [cert, key] = ClientCertKey();
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsClientCertKeyMemory(cert, "not-a-pem-key");

  EXPECT_THROW(internal::HttpClientTlsContext context(cfg), HttpClientException);
}

TEST(HttpClientTlsErrorTest, MismatchedClientCertKeyThrows) {
  // A valid certificate paired with a valid but unrelated private key: parse + install succeed, then
  // SSL_CTX_check_private_key rejects the pair.
  const auto& [certA, keyA] = ClientCertKey();
  const auto& [certB, keyB] = test::SharedEphemeralCertKey();
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsClientCertKeyMemory(certA, keyB);  // cert of A, key of B
  HttpClient client(cfg);
  EXPECT_THROW({ [[maybe_unused]] auto res = client.get("https://localhost:9/"); }, HttpClientException);
}

TEST(HttpClientTlsErrorTest, MissingClientCertFileThrows) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsClientCertKeyFile("/nonexistent/aeronet-no-cert.pem", "/nonexistent/aeronet-no-key.pem");
  HttpClient client(cfg);
  EXPECT_THROW({ [[maybe_unused]] auto res = client.get("https://localhost:9/"); }, HttpClientException);
}

TEST(HttpClientTlsErrorTest, ValidCertFileWithBadKeyFileThrows) {
  // A real certificate file but a missing key file: the certificate loads, then the key load fails.
  const auto& [cert, key] = test::SharedEphemeralCertKey();
  const TempPemWriter certPath(cert, "okcert");
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsClientCertKeyFile(certPath.string(), "/nonexistent/aeronet-no-key.pem");
  HttpClient client(cfg);
  EXPECT_THROW({ [[maybe_unused]] auto res = client.get("https://localhost:9/"); }, HttpClientException);
}

TEST(HttpClientTlsErrorTest, MismatchedClientCertKeyFilesThrow) {
  const auto& [certA, keyA] = test::SharedEphemeralCertKey();
  const auto& [certB, keyB] = ClientCertKey();
  const TempPemWriter certPath(certA, "mismatched-cert");
  const TempPemWriter keyPath(keyB, "mismatched-key");
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsClientCertKeyFile(certPath.string(), keyPath.string());

  EXPECT_THROW(internal::HttpClientTlsContext context(cfg), HttpClientException);
}

TEST(HttpClientTlsErrorTest, PartialClientCertificateFileConfigurationIsIgnored) {
  const auto& [cert, key] = test::SharedEphemeralCertKey();
  const TempPemWriter certPath(cert, "cert-only");
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsClientCertKeyFile(certPath.string(), "");

  internal::HttpClientTlsContext context(cfg);

  EXPECT_FALSE(context.empty());
}

TEST(HttpClientTlsErrorTest, DefaultCaDirectoryCanBeLoadedExplicitly) {
  const char* defaultCaDir = X509_get_default_cert_dir();
  ASSERT_NE(defaultCaDir, nullptr);

  if (!std::filesystem::is_directory(defaultCaDir)) {
    GTEST_SKIP() << "OpenSSL default CA directory does not exist on this platform.";
  }

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;
  cfg.withTlsCaPath(defaultCaDir);

  internal::HttpClientTlsContext context(cfg);

  EXPECT_FALSE(context.empty());
}

TEST(HttpClientTlsErrorTest, MissingCaDirectoryThrows) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;
  cfg.withTlsCaPath("/nonexistent/aeronet-no-such-ca-directory");

  EXPECT_THROW(internal::HttpClientTlsContext context(cfg), HttpClientException);
}

TEST(HttpClientTlsErrorTest, CaPathMustBeDirectory) {
  const auto& [cert, key] = test::SharedEphemeralCertKey();
  const TempPemWriter certPath(cert, "ca-path-file");
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;
  cfg.withTlsCaPath(certPath.string());

  EXPECT_THROW(internal::HttpClientTlsContext context(cfg), HttpClientException);
}

TEST(HttpClientTlsErrorTest, MismatchedKeyAlgorithmCaughtByExplicitCheck) {
  const auto& [cert, unusedKey] = ClientCertKey();
  const std::string mismatchedKey = MakeMismatchedAlgorithmKeyPem(cert);

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsClientCertKeyMemory(cert, mismatchedKey);

  // Both SSL_CTX_use_certificate and SSL_CTX_use_PrivateKey succeed here (different algorithm slots),
  // so only SSL_CTX_check_private_key() catches the mismatch.
  EXPECT_THROW(internal::HttpClientTlsContext context(cfg), HttpClientException);
}

TEST(HttpClientTlsErrorTest, DefaultTrustStoreAugmentedWhenEnvNotConfigured) {
  // Force SystemTrustStoreConfiguredViaEnv() to false regardless of the ambient environment, so
  // construction takes the well-known-bundle augmentation branch (LoadExistingCaBundles) instead of
  // relying solely on SSL_CTX_set_default_verify_paths().
  test::ScopedEnvVar noCertFileEnv(::X509_get_default_cert_file_env(), "");
  test::ScopedEnvVar noCertDirEnv(::X509_get_default_cert_dir_env(), "");

#ifndef AERONET_WINDOWS
  // Skip on a machine with no CA material anywhere aeronet knows to look — nothing to augment with,
  // and the assertion below would legitimately fail through no fault of the code under test.
  // (Windows always has its system certificate store.)
  if (!std::filesystem::exists("/etc/ssl/certs/ca-certificates.crt") &&
      !std::filesystem::is_directory("/etc/ssl/certs")) {
    GTEST_SKIP() << "No well-known CA bundle location present on this platform.";
  }
#endif

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;  // no explicit CA file/path/proxy CA -> system-trust-store branch

  internal::HttpClientTlsContext context(cfg);
  EXPECT_FALSE(context.empty());
}

TEST(HttpClientTlsTrustStoreTest, LoadExistingCaBundlesLoadsExistingLocationsAndSkipsMissing) {
  // Injected-path unit test of the well-known-CA loader used to augment the default trust store: an
  // existing bundle file and an existing directory each load, while non-existent paths are skipped.
  const auto& [cert, key] = test::SharedEphemeralCertKey();
  const TempPemWriter caPath(cert, "wellknown-ca");
  const std::string caPathStr = caPath.string();
  test::ScopedTempDir caDir("castore");
  const std::string caDirStr = caDir.dirPath().string();

  SslCtxPtr ctx(::SSL_CTX_new(TLS_method()), ::SSL_CTX_free);
  ASSERT_NE(ctx, nullptr);

  const char* existingFile[]{caPathStr.c_str()};
  const char* existingDir[]{caDirStr.c_str()};
  const char* missing[]{"/nonexistent/aeronet-no-such-ca.pem"};

  EXPECT_TRUE(internal::LoadExistingCaBundles(ctx.get(), existingFile, {}));   // existing bundle file loads
  EXPECT_TRUE(internal::LoadExistingCaBundles(ctx.get(), {}, existingDir));    // existing directory loads
  EXPECT_FALSE(internal::LoadExistingCaBundles(ctx.get(), missing, missing));  // nothing exists -> nothing loaded
}

TEST(HttpClientTlsTrustStoreTest, LoadExistingCaBundlesSkipsFileThatExistsButHasNoValidCerts) {
  const TempPemWriter garbagePath("this is not a certificate", "garbage-ca");
  const std::string garbagePathStr = garbagePath.string();

  SslCtxPtr ctx(::SSL_CTX_new(TLS_method()), ::SSL_CTX_free);
  ASSERT_NE(ctx.get(), nullptr);

  const char* garbageFile[]{garbagePathStr.c_str()};
  EXPECT_FALSE(internal::LoadExistingCaBundles(ctx.get(), garbageFile, {}));  // file exists, but nothing loads
}

#ifdef AERONET_WINDOWS
TEST(HttpClientTlsTrustStoreTest, LoadWindowsSystemRootStoreLoadsSystemRoots) {
  SslCtxPtr ctx(::SSL_CTX_new(TLS_method()), ::SSL_CTX_free);
  ASSERT_NE(ctx.get(), nullptr);

  // A fresh SSL_CTX has an empty store: certificates found afterwards come from the Windows ROOT store.
  X509_STORE* store = ::SSL_CTX_get_cert_store(ctx.get());
  ASSERT_EQ(sk_X509_OBJECT_num(::X509_STORE_get0_objects(store)), 0);

  EXPECT_TRUE(internal::LoadWindowsSystemRootStore(ctx.get()));
  EXPECT_GT(sk_X509_OBJECT_num(::X509_STORE_get0_objects(store)), 0);

  // Loading again is harmless: certificates already in the store are accepted.
  EXPECT_TRUE(internal::LoadWindowsSystemRootStore(ctx.get()));
}
#endif

TEST(HttpClientTlsContextTest, MoveConstructionAssignmentAndSelfMovePreserveOwnership) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  internal::HttpClientTlsContext source(cfg);

  internal::HttpClientTlsContext moved(std::move(source));
  EXPECT_FALSE(moved.empty());

  internal::HttpClientTlsContext* pMoved = &moved;
  moved = std::move(*pMoved);
  EXPECT_FALSE(moved.empty());

  internal::HttpClientTlsContext assigned;
  assigned = std::move(moved);
  EXPECT_FALSE(assigned.empty());
}

// Mutual TLS: the server requires (and trusts) a client certificate; the client presents one.
namespace {
std::unique_ptr<SingleHttpServer> MakeMtlsServer(std::string_view serverCert, std::string_view serverKey,
                                                 std::string_view trustedClientCert, uint16_t& port) {
  Router router;
  router.setPath(http::Method::GET, "/secure",
                 [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, "secret", "text/plain"); });

  // Configure everything through the cfg builders: withTlsCertKeyMemory / withTlsRequireClientCert all
  // operate on cfg.tls in place. Assigning cfg.tls afterwards would wipe the mTLS settings.
  HttpServerConfig cfg;
  cfg.withPort(0)
      .withPollInterval(std::chrono::milliseconds{20})
      .withTlsCertKeyMemory(serverCert, serverKey)
      .withTlsRequireClientCert(true)
      .withTlsTrustedClientCert(trustedClientCert);

  auto server = std::make_unique<SingleHttpServer>(std::move(cfg), std::move(router));
  port = server->port();
  server->start();
  return server;
}
}  // namespace

TEST(HttpClientMtlsTest, MutualTlsRoundTrip) {
  const auto& [serverCert, serverKey] = test::SharedEphemeralCertKey();
  const auto& [clientCert, clientKey] = ClientCertKey();
  uint16_t port{0};
  auto server = MakeMtlsServer(serverCert, serverKey, clientCert, port);
  const std::string url = "https://localhost:" + std::to_string(port) + "/secure";

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed server cert
  for (std::string_view clientCertSv : {std::string_view(), std::string_view(clientCert)}) {
    for (std::string_view clientKeySv : {std::string_view(), std::string_view(clientKey)}) {
      cfg.withTlsClientCertKeyMemory(clientCertSv, clientKeySv);

      HttpClient client(cfg);
      auto httpClientResult = client.get(url);
      if (clientCertSv.empty() || clientKeySv.empty()) {
        EXPECT_FALSE(httpClientResult);
      } else {
        const auto resp = Unwrap(std::move(httpClientResult));
        EXPECT_EQ(resp.status(), 200);
        EXPECT_EQ(resp.bodyInMemory(), "secret");
      }
    }
  }
}

TEST(HttpClientMtlsTest, IntermediateCertificatesAreSentInBothDirections) {
  // Both sides only trust the root of the other's chain: each needs the intermediate certificate sent by its peer.
  const auto serverChain = test::MakeCertificateChain("localhost");
  const auto clientChain = test::MakeCertificateChain("chain-client");
  uint16_t port{0};
  auto server = MakeMtlsServer(serverChain.fullChainPem(), serverChain.leafKeyPem, clientChain.rootCertPem, port);
  const std::string url = "https://localhost:" + std::to_string(port) + "/secure";
  const TempPemWriter serverRootPath(serverChain.rootCertPem, "server-root");

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;
  cfg.withTlsCaFile(serverRootPath.string());
  cfg.withTlsClientCertKeyMemory(clientChain.fullChainPem(), clientChain.leafKeyPem);
  {
    HttpClient client(cfg);
    auto resp = Unwrap(client.get(url));
    EXPECT_EQ(resp.status(), 200);
    EXPECT_EQ(resp.bodyInMemory(), "secret");
  }

  const TempPemWriter chainPath(clientChain.fullChainPem(), "client-chain");
  const TempPemWriter keyPath(clientChain.leafKeyPem, "client-chain-key");
  cfg.withTlsClientCertKeyMemory({}, {});
  cfg.withTlsClientCertKeyFile(chainPath.string(), keyPath.string());
  {
    HttpClient client(cfg);
    auto resp = Unwrap(client.get(url));
    EXPECT_EQ(resp.status(), 200);
  }

  // Without its intermediate certificate, the client certificate does not verify.
  cfg.withTlsClientCertKeyFile({}, {});
  cfg.withTlsClientCertKeyMemory(clientChain.leafCertPem, clientChain.leafKeyPem);
  HttpClient client(cfg);
  EXPECT_FALSE(client.get(url));
}

// makeTransport() performs no I/O (the socket is not closed either): any socket handle will do.
constexpr NativeHandle kUnusedSocket{};

TEST(HttpClientTlsContextTest, ServerNameIndicationOnlyCarriesHostNames) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.tlsMinVersion = TLSConfig::Version{};
  const internal::HttpClientTlsContext context(cfg);

  struct Expectation {
    const char* pHost;
    const char* pExpectedIpAddress;  // as printed by OpenSSL, nullptr for a host name
  };
  // RFC 6066 forbids IP addresses in the server name extension. The peer certificate is expected to match a host name
  // with one of its DNS names, an IP address with one of its IP addresses.
  for (const auto [host, pExpectedIpAddress] : {
           Expectation{"localhost", nullptr},
           Expectation{"example.com", nullptr},
           Expectation{"127.0.0.1", "127.0.0.1"},
           Expectation{"::1", "0:0:0:0:0:0:0:1"},
       }) {
    auto transport = context.makeTransport(kUnusedSocket, host, true);
    auto* tlsTransport = transport.get<TlsTransport>();
    ASSERT_NE(tlsTransport, nullptr);
    const char* serverName = ::SSL_get_servername(tlsTransport->rawSsl(), TLSEXT_NAMETYPE_host_name);
    X509_VERIFY_PARAM* param = ::SSL_get0_param(tlsTransport->rawSsl());
    EXPECT_EQ(::X509_VERIFY_PARAM_get_hostflags(param),
              static_cast<unsigned int>(X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS));
    auto freeString = [](char* ptr) { ::OPENSSL_free(ptr); };
    const std::unique_ptr<char, decltype(freeString)> ipAddress(::X509_VERIFY_PARAM_get1_ip_asc(param), freeString);
    if (pExpectedIpAddress == nullptr) {
      EXPECT_STREQ(serverName, host);
      EXPECT_STREQ(::X509_VERIFY_PARAM_get0_host(param, 0), host);
      EXPECT_EQ(ipAddress, nullptr) << host;
    } else {
      EXPECT_EQ(serverName, nullptr) << host;
      EXPECT_EQ(::X509_VERIFY_PARAM_get0_host(param, 0), nullptr) << host;
      EXPECT_STREQ(ipAddress.get(), pExpectedIpAddress);
    }
    // An unset minimum version is TLS 1.2.
    EXPECT_EQ(::SSL_get_min_proto_version(tlsTransport->rawSsl()), TLS1_2_VERSION);
  }
}

// One read syscall takes several records, or at least the header and the body of one (see TlsTransport::read()).
TEST(HttpClientTlsContextTest, ConnectionsReadAhead) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  const internal::HttpClientTlsContext context(cfg);
  auto transport = context.makeTransport(kUnusedSocket, "localhost", false);
  EXPECT_EQ(::SSL_get_read_ahead(transport.get<TlsTransport>()->rawSsl()), 1);
}

#if AERONET_WANT_MALLOC_OVERRIDES
TEST(HttpClientTlsContextTest, EveryAllocationFailureOfMakeTransportThrows) {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  const internal::HttpClientTlsContext context(cfg);

  // Fails the first allocation, then the second one, and so on until a transport is made without failure.
  int nbFailures = 0;
  for (int nbSuccessfulAllocs = 0;; ++nbSuccessfulAllocs) {
    test::FailNextMalloc(nbSuccessfulAllocs, 1);
    bool made = false;
    try {
      auto transport = context.makeTransport(kUnusedSocket, "localhost", true);
      made = true;
    } catch (const std::exception&) {
      ++nbFailures;
    }
    const bool failureInjected = __atomic_load_n(&test::g_malloc_failure_counter, __ATOMIC_RELAXED) == 0;
    test::ResetToSysMalloc();
    ::ERR_clear_error();
    if (made && !failureInjected) {
      break;
    }
  }
  EXPECT_GT(nbFailures, 0);
}
#endif

TEST(HttpClientMtlsTest, MutualTlsRoundTripFromFiles) {
  const auto& [serverCert, serverKey] = test::SharedEphemeralCertKey();
  const auto& [clientCert, clientKey] = ClientCertKey();
  uint16_t port{0};
  auto server = MakeMtlsServer(serverCert, serverKey, clientCert, port);
  const std::string url = "https://localhost:" + std::to_string(port) + "/secure";

  // Present the client certificate from PEM files (exercises the file-based mTLS load path).
  const TempPemWriter certPath(clientCert, "clicert");
  const TempPemWriter keyPath(clientKey, "clikey");

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withTlsClientCertKeyFile(certPath.string(), keyPath.string());
  HttpClient client(cfg);
  auto resp = Unwrap(client.get(url));
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "secret");
}

// A server that requires a client certificate must reject the TLS handshake when the client presents
// none. This is the server-side mTLS enforcement guarantee (regression test for the case where the
// server requested but did not actually require, letting certificate-less clients through).
TEST(HttpClientMtlsTest, RejectsClientWithoutCert) {
  const auto& [serverCert, serverKey] = test::SharedEphemeralCertKey();
  const auto& [clientCert, clientKey] = ClientCertKey();
  uint16_t port{0};
  auto server = MakeMtlsServer(serverCert, serverKey, clientCert, port);
  const std::string url = "https://localhost:" + std::to_string(port) + "/secure";

  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed server cert; the client presents NO certificate
  HttpClient client(cfg);
  // The server aborts the connection because no client certificate is presented. With TLS 1.3 the client
  // can finish its half of the handshake and start sending before the server's alert arrives, so the
  // failure surfaces non-deterministically as a TLS handshake, write or read error -- assert only that the
  // request did not succeed (it never yields a response).
  auto result = client.get(url);
  ASSERT_FALSE(result);
}

#ifdef AERONET_LINUX
namespace {

// TLS server serving its connections one after the other: `handler` runs on each connection whose handshake succeeded,
// then the connection is closed, without close_notify. A non-zero `maxProtoVersion` caps the TLS version, a non-zero
// `handshakeDelay` delays the handshake of each connection (the answer to its ClientHello).
class RawTlsServer {
 public:
  using Handler = std::function<void(SSL*)>;

  explicit RawTlsServer(Handler handler, int maxProtoVersion = 0,
                        std::chrono::milliseconds handshakeDelay = std::chrono::milliseconds{0})
      : _handler(std::move(handler)), _handshakeDelay(handshakeDelay) {
    const auto& [certPem, keyPem] = test::SharedEphemeralCertKey();
    auto certBio = MakeMemBio(certPem.data(), static_cast<int>(certPem.size()));
    auto keyBio = MakeMemBio(keyPem.data(), static_cast<int>(keyPem.size()));
    auto cert = MakeX509(::PEM_read_bio_X509(certBio.get(), nullptr, nullptr, nullptr));
    auto key = MakePKey(::PEM_read_bio_PrivateKey(keyBio.get(), nullptr, nullptr, nullptr));
    EXPECT_EQ(::SSL_CTX_use_certificate(_ctx.get(), cert.get()), 1);
    EXPECT_EQ(::SSL_CTX_use_PrivateKey(_ctx.get(), key.get()), 1);
    if (maxProtoVersion != 0) {
      EXPECT_EQ(::SSL_CTX_set_max_proto_version(_ctx.get(), maxProtoVersion), 1);
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::bind(_listenFd.fd(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
    EXPECT_EQ(::listen(_listenFd.fd(), 8), 0);
    socklen_t len = sizeof(addr);  // NOLINT(misc-include-cleaner)
    EXPECT_EQ(::getsockname(_listenFd.fd(), reinterpret_cast<sockaddr*>(&addr), &len), 0);
    _port = ntohs(addr.sin_port);
    _thread = std::jthread([this](const std::stop_token& stopToken) { run(stopToken); });
  }

  [[nodiscard]] uint16_t port() const noexcept { return _port; }

 private:
  void run(const std::stop_token& stopToken) {
    const SigpipeBlocker sigpipeBlocker;  // the writes of this test server must not interfere with the client's
    while (!stopToken.stop_requested()) {
      pollfd pfd{.fd = _listenFd.fd(), .events = POLLIN, .revents = 0};  // NOLINT(misc-include-cleaner)
      if (::poll(&pfd, 1, 20) <= 0) {                                    // NOLINT(misc-include-cleaner)
        continue;
      }
      BaseFd cnx(::accept4(_listenFd.fd(), nullptr, nullptr, SOCK_CLOEXEC));
      if (!cnx) {
        continue;
      }
      // Never hang the test on a stalled connection.
      const timeval timeout{.tv_sec = 5, .tv_usec = 0};                            // NOLINT(misc-include-cleaner)
      ::setsockopt(cnx.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));  // NOLINT(misc-include-cleaner)
      ::setsockopt(cnx.fd(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));  // NOLINT(misc-include-cleaner)
      SslPtr ssl(::SSL_new(_ctx.get()), ::SSL_free);
      ::SSL_set_fd(ssl.get(), cnx.fd());
      std::this_thread::sleep_for(_handshakeDelay);
      if (::SSL_accept(ssl.get()) == 1) {
        _handler(ssl.get());
      }
      // The connection is closed here, without close_notify.
    }
  }

  Handler _handler;
  std::chrono::milliseconds _handshakeDelay;
  SslCtxPtr _ctx{::SSL_CTX_new(::TLS_server_method()), ::SSL_CTX_free};
  BaseFd _listenFd{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  uint16_t _port{0};
  std::jthread _thread;  // last: stopped and joined before the other members are destroyed
};

// Reads the head of the request sent on `ssl`, returned.
std::string RecvTlsHead(SSL* ssl) {
  std::string request;
  char buf[1024];
  for (std::size_t nbRead = 0; !request.contains(http::DoubleCRLF);) {
    if (::SSL_read_ex(ssl, buf, sizeof(buf), &nbRead) != 1) {
      ADD_FAILURE() << "the connection ended before the end of the request head";
      break;
    }
    request.append(buf, nbRead);
  }
  return request;
}

// Writes `data` on `ssl`, returning whether it was written whole.
bool TlsWrite(SSL* ssl, std::string_view data) {
  std::size_t nbWritten = 0;
  return ::SSL_write_ex(ssl, data.data(), data.size(), &nbWritten) == 1;
}

// Server answering 200 from the head, then sending back each piece of the request body of `bodySize` bytes as a chunk
// before reading the next one: it reads the request only while the client reads the response.
void TlsChunkedEcho(SSL* ssl, std::size_t bodySize) {
  // Not SO_RCVBUF: once a fixed receive buffer overflows, Linux may stall both directions of the connection.
  const int bufferSize = 256 * 1024;
  ::setsockopt(::SSL_get_fd(ssl), SOL_SOCKET, SO_SNDBUF, &bufferSize,  // NOLINT(misc-include-cleaner)
               sizeof(bufferSize));
  std::string piece(64UL * 1024, '\0');
  std::string head;
  std::size_t nbRead = 0;
  while (!head.contains(http::DoubleCRLF) && ::SSL_read_ex(ssl, piece.data(), piece.size(), &nbRead) == 1) {
    head.append(piece.data(), nbRead);
  }
  const std::size_t bodyStart = head.find(http::DoubleCRLF) + http::DoubleCRLF.size();
  ASSERT_TRUE(TlsWrite(ssl, "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n"));
  piece.assign(head, bodyStart);
  for (std::size_t received = piece.size();;) {
    if (!piece.empty()) {
      char chunkSize[2 * sizeof(std::size_t)];
      std::string chunk(chunkSize, ToLowerHex(piece.size(), chunkSize));
      if (!TlsWrite(ssl, chunk.append(http::CRLF).append(piece).append(http::CRLF))) {
        return;
      }
    }
    piece.resize(64UL * 1024);
    if (received >= bodySize || ::SSL_read_ex(ssl, piece.data(), piece.size(), &nbRead) != 1) {
      break;
    }
    piece.resize(nbRead);
    received += nbRead;
  }
  ASSERT_TRUE(TlsWrite(ssl, "0\r\n\r\n"));
  while (::SSL_read_ex(ssl, piece.data(), piece.size(), &nbRead) == 1) {  // until the client closes the connection
  }
}

}  // namespace

// The socket BIO of OpenSSL raises SIGPIPE, which terminates the process by default, when the server closes the
// connection while the request body is still being sent. The client must report an error instead.
TEST(HttpClientTlsSigpipeTest, ServerClosingDuringTheRequestDoesNotRaiseSigpipe) {
  // TLS 1.2 server closing each connection right after its handshake. Its Finished message ends the handshake, so the
  // connection is closed before the client sends its request: the first write of the client meets a closed socket,
  // which its kernel answers with a reset, and the next one fails with EPIPE.
  RawTlsServer server([](SSL*) {}, TLS1_2_VERSION);
  test::DefaultSigpipeScope sigpipeScope;  // a SIGPIPE reaching the process terminates the test
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed server cert
  cfg.requestTimeout = std::chrono::seconds{10};
  HttpClient client(cfg);
  const std::string body(4UL << 20U, 'b');  // several TLS records: several writes
  const auto result =
      client.post("https://127.0.0.1:" + std::to_string(server.port()) + "/upload", body, "application/octet-stream");
  ASSERT_FALSE(result);
  // The broken connection fails the request at once.
  EXPECT_NE(result.error(), HttpClientErrc::timeout) << ErrcToStr(result.error());
}

// Same for the next write of the user on the connection of an upgrade, and for the close_notify ending it.
TEST(HttpClientTlsSigpipeTest, UpgradedConnectionClosedByTheServerDoesNotRaiseSigpipe) {
  RawTlsServer server([](SSL* ssl) {
    RecvTlsHead(ssl);
    EXPECT_TRUE(TlsWrite(ssl, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: tcp\r\nConnection: Upgrade\r\n\r\n"));
    char byte;
    std::size_t nbRead = 0;
    EXPECT_EQ(::SSL_read_ex(ssl, &byte, 1, &nbRead), 1);  // then closes the connection
  });
  test::DefaultSigpipeScope sigpipeScope;  // a SIGPIPE reaching the process terminates the test
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed server cert
  HttpClient client(cfg);
  for (const bool writeAgain : {true, false}) {
    auto result =
        client.upgrade(client.makeUpgradeRequest("https://127.0.0.1:" + std::to_string(server.port()) + "/up", "tcp"));
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    ASSERT_TRUE(result->connection.valid());
    Transport& transport = result->connection.transport;
    // The kernel of the server answers the write following its close with a reset.
    for (const int event : {POLLRDHUP, POLLHUP}) {  // NOLINT(misc-include-cleaner)
      ASSERT_EQ(transport.write("x").want, TransportHint::None);
      pollfd pfd{.fd = result->connection.cnx.fd(),  // NOLINT(misc-include-cleaner)
                 .events = static_cast<short>(event),
                 .revents = 0};
      ASSERT_EQ(::poll(&pfd, 1, 10000), 1);  // NOLINT(misc-include-cleaner)
    }
    if (writeAgain) {
      EXPECT_EQ(transport.write("x").want, TransportHint::Error);
    }
  }
}

// RFC 9112 §6.3: bytes received after the end of a response are never taken for the response to the next request. Here,
// they come in the TLS record of the response, the read of which ends with the response: they are left decrypted in the
// TLS layer, invisible to the probe of the idle connection. The connection is not reused.
TEST(HttpClientTlsRawServerTest, BytesAfterTheResponseEndInItsRecordPreventReuse) {
  static constexpr std::string_view kResponse = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nhe";
  static constexpr std::string_view kResponseAndExtra = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nhello";
  RawTlsServer server([](SSL* ssl) {
    RecvTlsHead(ssl);
    std::size_t nbWritten = 0;
    ASSERT_EQ(::SSL_write_ex(ssl, kResponseAndExtra.data(), kResponseAndExtra.size(), &nbWritten), 1);  // one record
    // The connection stays open until the client closes it: the client must not send it another request.
    char buf[1024];
    std::size_t nbRead = 0;
    EXPECT_NE(::SSL_read_ex(ssl, buf, sizeof(buf), &nbRead), 1) << std::string_view(buf, nbRead);
  });
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed server cert
  cfg.minReadChunkBytes = static_cast<uint32_t>(kResponse.size());
  HttpClient client(cfg);
  for (int requestIdx = 0; requestIdx < 2; ++requestIdx) {
    auto result = client.get("https://127.0.0.1:" + std::to_string(server.port()) + "/");
    ASSERT_TRUE(result) << requestIdx << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "he") << requestIdx;
    EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U) << requestIdx;
  }
}

namespace {

// Writes a response on `ssl`, then what `writeNext` writes, sent together: the client receives them in the same read.
void TlsWriteResponseAnd(SSL* ssl, const std::function<void()>& writeNext) {
  const int fd = ::SSL_get_fd(ssl);
  int cork = 1;
  ASSERT_EQ(::setsockopt(fd, IPPROTO_TCP, TCP_CORK, &cork, sizeof(cork)), 0);
  ASSERT_TRUE(TlsWrite(ssl, "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nhe"));
  writeNext();
  cork = 0;
  ASSERT_EQ(::setsockopt(fd, IPPROTO_TCP, TCP_CORK, &cork, sizeof(cork)), 0);
}

HttpClientConfig RawTlsServerClientConfig() {
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed server cert
  return cfg;
}

}  // namespace

// The TLS 1.3 session tickets received behind a response are read with it: they are not bytes following the response,
// nor input waiting in the socket, either of which would prevent the reuse of the connection.
TEST(HttpClientTlsRawServerTest, SessionTicketBehindTheResponseKeepsTheConnection) {
  std::atomic<int> nbConnections{0};
  RawTlsServer server([&nbConnections](SSL* ssl) {
    ++nbConnections;
    for (int requestIdx = 0; requestIdx < 3; ++requestIdx) {
      RecvTlsHead(ssl);
      TlsWriteResponseAnd(ssl, [ssl] {
        ASSERT_EQ(::SSL_new_session_ticket(ssl), 1);
        ASSERT_EQ(::SSL_do_handshake(ssl), 1);  // sends the ticket
      });
    }
    // The client closes the connection first: its end would be received with the last response otherwise.
    char buf[1024];
    std::size_t nbRead = 0;
    EXPECT_NE(::SSL_read_ex(ssl, buf, sizeof(buf), &nbRead), 1);
  });
  HttpClient client(RawTlsServerClientConfig());
  for (int requestIdx = 0; requestIdx < 3; ++requestIdx) {
    auto result = client.get("https://127.0.0.1:" + std::to_string(server.port()) + "/");
    ASSERT_TRUE(result) << requestIdx << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "he") << requestIdx;
    EXPECT_EQ(HttpClientTest::IdleConnections(client), 1U) << requestIdx;
  }
  EXPECT_EQ(nbConnections, 1);
}

// What else is received behind a response, in a record of its own, prevents the reuse of the connection at once: bytes
// that no request asked for (RFC 9112 §6.3), or the end of the TLS stream.
TEST(HttpClientTlsRawServerTest, RecordsBehindTheResponsePreventReuse) {
  for (const bool closeNotify : {false, true}) {
    RawTlsServer server([closeNotify](SSL* ssl) {
      RecvTlsHead(ssl);
      TlsWriteResponseAnd(ssl, [ssl, closeNotify] {
        if (closeNotify) {
          EXPECT_EQ(::SSL_shutdown(ssl), 0);  // sent, the one of the client is not received yet
        } else {
          EXPECT_TRUE(TlsWrite(ssl, "llo"));
        }
      });
      // The connection stays open until the client closes it: the client must not send it another request.
      char buf[1024];
      std::size_t nbRead = 0;
      EXPECT_NE(::SSL_read_ex(ssl, buf, sizeof(buf), &nbRead), 1) << std::string_view(buf, nbRead);
    });
    HttpClient client(RawTlsServerClientConfig());
    for (int requestIdx = 0; requestIdx < 2; ++requestIdx) {
      auto result = client.get("https://127.0.0.1:" + std::to_string(server.port()) + "/");
      ASSERT_TRUE(result) << closeNotify << ' ' << requestIdx << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "he") << closeNotify << ' ' << requestIdx;
      EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U) << closeNotify << ' ' << requestIdx;
    }
  }
}

// Same for the beginning of a record received behind the response: TLS holds it, so that the probe of the idle
// connection finds an empty socket. Once its end arrives, it would be taken for the response to the next request.
TEST(HttpClientTlsRawServerTest, BeginningOfARecordBehindTheResponsePreventsReuse) {
  static constexpr std::size_t kRecordHeaderSize = 5;
  // A part of the header of the record, its header only, and a part of its body.
  for (const std::size_t nbBytes : {kRecordHeaderSize - 2, kRecordHeaderSize, kRecordHeaderSize + 10}) {
    RawTlsServer server([nbBytes](SSL* ssl) {
      RecvTlsHead(ssl);
      const int fd = ::SSL_get_fd(ssl);
      auto records = MakeMemoryBio();
      BIO* pRecords = records.get();
      ASSERT_NE(pRecords, nullptr);
      ::BIO_up_ref(pRecords);
      ::SSL_set0_wbio(ssl, pRecords);
      ASSERT_TRUE(TlsWrite(ssl, "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nhe"));
      const std::size_t responseSize = ::BIO_ctrl_pending(pRecords);
      ASSERT_TRUE(TlsWrite(ssl, "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nstale"));
      char* pData = nullptr;
      ASSERT_GT(::BIO_get_mem_data(pRecords, &pData), 0);
      ASSERT_EQ(::send(fd, pData, responseSize + nbBytes, MSG_NOSIGNAL), static_cast<ssize_t>(responseSize + nbBytes));
      // The client closes the connection instead of sending its next request on it.
      char buf[1024];
      std::size_t nbRead = 0;
      EXPECT_NE(::SSL_read_ex(ssl, buf, sizeof(buf), &nbRead), 1) << std::string_view(buf, nbRead);
    });
    HttpClient client(RawTlsServerClientConfig());
    for (int requestIdx = 0; requestIdx < 2; ++requestIdx) {
      auto result = client.get("https://127.0.0.1:" + std::to_string(server.port()) + "/");
      ASSERT_TRUE(result) << nbBytes << ' ' << requestIdx << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "he") << nbBytes << ' ' << requestIdx;
      EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U) << nbBytes << ' ' << requestIdx;
    }
  }
}

// RFC 9112 §9.5 over TLS: the response of a server rejecting the request before its end (here holding the connection
// without reading it) is read while the body is written, from memory or from a file, which stops the upload.
TEST(HttpClientTlsRawServerTest, EarlyRejectionStopsTheUpload) {
  const std::string body(8UL << 20U, 'b');  // more than the socket buffers hold
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, body);
  for (const bool fileBody : {false, true}) {
    std::atomic<bool> clientDone{false};
    RawTlsServer server([&clientDone](SSL* ssl) {
      const int receiveBufferSize = 256 * 1024;
      ::setsockopt(::SSL_get_fd(ssl), SOL_SOCKET, SO_RCVBUF, &receiveBufferSize,  // NOLINT(misc-include-cleaner)
                   sizeof(receiveBufferSize));
      RecvTlsHead(ssl);
      static constexpr std::string_view kRejection = "HTTP/1.1 413 Content Too Large\r\ncontent-length: 0\r\n\r\n";
      std::size_t nbWritten = 0;
      ASSERT_EQ(::SSL_write_ex(ssl, kRejection.data(), kRejection.size(), &nbWritten), 1);
      // Neither read nor closed meanwhile: the client cannot write more than the buffers hold.
      for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
           !clientDone.load() && std::chrono::steady_clock::now() < deadline;) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
      }
    });
    HttpClientConfig cfg;
    cfg.tlsVerifyPeer = false;  // self-signed server cert
    cfg.requestTimeout = std::chrono::seconds{10};
    HttpClient client(cfg);
    auto req = client.makeRequest(http::Method::POST, "https://127.0.0.1:" + std::to_string(server.port()) + "/upload");
    if (fileBody) {
      req.file(File(tmp.filePath().string()), "application/octet-stream");
    } else {
      req.bodyStatic(body, "application/octet-stream");
    }
    const auto result = client.request(std::move(req));
    clientDone = true;
    ASSERT_TRUE(result) << fileBody << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(result->status(), http::StatusCodePayloadTooLarge);
    EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U);
  }
}

#if AERONET_WANT_MALLOC_OVERRIDES
// A request given as a const reference is sent from its own buffers: no allocation has room for a copy of its body.
TEST(HttpClientTlsRawServerTest, ReusedRequestIsSentWithoutCopy) {
  static constexpr std::size_t kBodySize = 2UL << 20U;
  for (const bool captured : {false, true}) {
    RawTlsServer server([](SSL* ssl) {
      const std::string received = RecvTlsHead(ssl);
      std::size_t bodySize = received.size() - received.find(http::DoubleCRLF) - http::DoubleCRLF.size();
      char buf[16384];
      std::size_t nbRead = 0;
      while (bodySize < kBodySize && ::SSL_read_ex(ssl, buf, sizeof(buf), &nbRead) == 1) {
        bodySize += nbRead;
      }
      EXPECT_EQ(bodySize, kBodySize);
      EXPECT_TRUE(TlsWrite(ssl, "HTTP/1.1 200 OK\r\ncontent-length: 2\r\nconnection: close\r\n\r\nok"));
    });
    HttpClientConfig cfg;
    cfg.tlsVerifyPeer = false;  // self-signed server cert
    HttpClient client(cfg);
    const std::string url = "https://localhost:" + std::to_string(server.port()) + "/upload";
    std::string body(kBodySize, 'b');
    const HttpRequest req = captured ? client.makeRequest(http::Method::POST, url, std::move(body))
                                     : client.makeRequest(http::Method::POST, url, std::string_view(body));
    for (int idx = 0; idx < 2; ++idx) {
      test::FailMallocsOfAtLeast(kBodySize);
      const auto result = client.request(req);
      test::ResetToSysMalloc();
      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "ok");
    }
  }
}
#endif

// Over TLS, a 2xx response sent while the server reads the request (full duplex), here an echo of its body, is read
// during the upload, buffered or streamed to a sink, in reads smaller than a record for the latter. A file body is
// staged in the scratch buffer that the response parser takes.
TEST(HttpClientTlsRawServerTest, SuccessSentDuringTheUploadIsReadAsItArrives) {
  std::string body(8UL << 20U, '\0');  // more than the socket buffers hold
  for (std::size_t pos = 0; pos < body.size(); ++pos) {
    body[pos] = static_cast<char>('a' + (pos % 23));
  }
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, body);
  for (const bool fileBody : {false, true}) {
    for (const bool toSink : {false, true}) {
      RawTlsServer server([bodySize = body.size()](SSL* ssl) { TlsChunkedEcho(ssl, bodySize); });
      HttpClientConfig cfg;
      cfg.tlsVerifyPeer = false;  // self-signed server cert
      cfg.requestTimeout = std::chrono::seconds{10};
      if (toSink) {
        cfg.minReadChunkBytes = 4096;  // the rest of a record stays in TLS, read before the next wait
      }
      HttpClient client(cfg);
      auto req = client.makeRequest(http::Method::POST, "https://127.0.0.1:" + std::to_string(server.port()) + "/echo");
      if (fileBody) {
        req.file(File(tmp.filePath().string()), "application/octet-stream");
      } else {
        req.bodyStatic(body, "application/octet-stream");
      }
      test::CollectingBodySink sink;
      const auto result = toSink ? client.request(std::move(req), sink) : client.request(std::move(req));
      ASSERT_TRUE(result) << fileBody << ' ' << toSink << ' ' << ErrcToStr(result.error());
      const std::string_view received = toSink ? std::string_view(sink.body) : result->bodyInMemory();
      EXPECT_TRUE(received == body) << fileBody << ' ' << toSink << ' ' << received.size();  // never print 8 MiB
    }
  }
}

// A server closing the connection, without close_notify, while the client awaits its answer to 'Expect: 100-continue'
// fails the request at once. The read of the close fails the TLS session, that the following read finds failed: a read
// that would block, for OpenSSL, which made the client wait for the hung-up socket to become readable until its
// deadline.
TEST(HttpClientTlsRawServerTest, CloseWhileAwaitingContinueFailsTheRequestAtOnce) {
  RawTlsServer server(RecvTlsHead);
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed server cert
  cfg.expectContinueTimeout = std::chrono::seconds{20};
  cfg.requestTimeout = std::chrono::seconds{10};
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::PUT, "https://127.0.0.1:" + std::to_string(server.port()) + "/file");
  req.headerAddLine(http::Expect, http::h100_continue)
      .body(std::string(64UL * 1024UL, 'b'), "application/octet-stream");
  const auto result = client.request(std::move(req));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed) << ErrcToStr(result.error());
}

// RFC 9112 §9.8: over TLS, a body delimited by the close of the connection is complete after a close_notify only. A
// close without it may be a truncation attack: the request fails.
TEST(HttpClientTlsRawServerTest, CloseWithoutCloseNotifyEndsNoBodyDelimitedByTheClose) {
  static constexpr std::string_view kBody = "body delimited by the close";
  for (const bool closeNotify : {true, false}) {
    RawTlsServer server([closeNotify](SSL* ssl) {
      RecvTlsHead(ssl);
      const std::string response = "HTTP/1.1 200 OK\r\nconnection: close\r\n\r\n" + std::string(kBody);
      std::size_t nbWritten = 0;
      ASSERT_EQ(::SSL_write_ex(ssl, response.data(), response.size(), &nbWritten), 1);
      if (closeNotify) {
        EXPECT_GE(::SSL_shutdown(ssl), 0);
      }
    });
    HttpClientConfig cfg;
    cfg.tlsVerifyPeer = false;  // self-signed server cert
    HttpClient client(cfg);
    const auto result = client.get("https://127.0.0.1:" + std::to_string(server.port()) + "/");
    if (closeNotify) {
      ASSERT_TRUE(result) << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), kBody);
    } else {
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed) << ErrcToStr(result.error());
    }
  }
}

namespace {
// A RawTlsServer answering the head of the request of each connection with what `answer` returns from it, then
// reporting whether the client ends the connection with a close_notify alert (RFC 8446 §6.1): its read then fails with
// SSL_ERROR_ZERO_RETURN instead of an unexpected EOF. For a single connection.
class CloseNotifyServer {
 public:
  using Answer = std::function<std::string(std::string_view head)>;

  explicit CloseNotifyServer(Answer answer)
      : _server([closeNotify = _closeNotify, answer = std::move(answer)](SSL* ssl) {
          EXPECT_TRUE(TlsWrite(ssl, answer(RecvTlsHead(ssl))));
          char buf[1024];
          std::size_t nbRead = 0;
          while (::SSL_read_ex(ssl, buf, sizeof(buf), &nbRead) == 1) {
          }
          closeNotify->set_value(::SSL_get_error(ssl, 0) == SSL_ERROR_ZERO_RETURN);
          ::ERR_clear_error();
        }) {}

  explicit CloseNotifyServer(std::string_view response)
      : CloseNotifyServer([response = std::string(response)](std::string_view) { return response; }) {}

  [[nodiscard]] std::string url(std::string_view scheme = "https") const {
    return std::string(scheme) + "://127.0.0.1:" + std::to_string(_server.port()) + "/";
  }

  // Whether the client closed the connection.
  [[nodiscard]] bool closed() const { return _future.wait_for(std::chrono::seconds{0}) == std::future_status::ready; }

  // Whether the client closed the connection after a close_notify alert, waiting for its close.
  [[nodiscard]] bool closedWithCloseNotify() {
    if (_future.wait_for(std::chrono::seconds{10}) != std::future_status::ready) {
      ADD_FAILURE() << "the client did not close the connection";
      return false;
    }
    return _future.get();
  }

 private:
  std::shared_ptr<std::promise<bool>> _closeNotify{std::make_shared<std::promise<bool>>()};
  std::future<bool> _future{_closeNotify->get_future()};
  RawTlsServer _server;  // last: stopped before the promise is destroyed
};
}  // namespace

// The client ends its TLS connections with a close_notify alert, closed after their response (connection: close) or
// dropped from the pool.
TEST(HttpClientTlsRawServerTest, ClosedConnectionsEndWithCloseNotify) {
  for (const bool keepAlive : {true, false}) {
    SCOPED_TRACE(keepAlive);
    CloseNotifyServer server(keepAlive ? "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok"
                                       : "HTTP/1.1 200 OK\r\nconnection: close\r\ncontent-length: 2\r\n\r\nok");
    HttpClientConfig cfg;
    cfg.tlsVerifyPeer = false;  // self-signed server cert
    HttpClient client(cfg);
    const auto result = client.get(server.url());
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "ok");
    if (keepAlive) {
      EXPECT_FALSE(server.closed());  // pooled
    }
    client.clearIdleConnections();
    EXPECT_TRUE(server.closedWithCloseNotify());
  }
}

// The connection of an upgrade too: refused, closed by the handshake, or switched to the new protocol, closed by its
// UpgradedConnection, destroyed or given another connection.
TEST(HttpClientTlsRawServerTest, UpgradeConnectionsEndWithCloseNotify) {
  static constexpr std::string_view kSwitching =
      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: tcp\r\nConnection: Upgrade\r\n\r\n";
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed server cert
  HttpClient client(cfg);
  {
    CloseNotifyServer server("HTTP/1.1 403 Forbidden\r\ncontent-length: 0\r\n\r\n");
    const auto result = client.upgrade(client.makeUpgradeRequest(server.url(), "tcp"));
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->response.status(), http::StatusCodeForbidden);
    EXPECT_FALSE(result->connection.valid());
    EXPECT_TRUE(server.closedWithCloseNotify());
  }
  CloseNotifyServer first(kSwitching);
  CloseNotifyServer second(kSwitching);
  {
    auto firstResult = client.upgrade(client.makeUpgradeRequest(first.url(), "tcp"));
    auto secondResult = client.upgrade(client.makeUpgradeRequest(second.url(), "tcp"));
    ASSERT_TRUE(firstResult) << ErrcToStr(firstResult.error());
    ASSERT_TRUE(secondResult) << ErrcToStr(secondResult.error());
    UpgradedConnection connection = std::move(firstResult->connection);
    ASSERT_TRUE(connection.valid());
    connection = std::move(secondResult->connection);
    ASSERT_TRUE(connection.valid());
    EXPECT_TRUE(first.closedWithCloseNotify());
    EXPECT_FALSE(second.closed());
  }
  EXPECT_TRUE(second.closedWithCloseNotify());
}

#ifdef AERONET_ENABLE_WEBSOCKET

namespace {

// The 101 response accepting the WebSocket upgrade request 'head'.
std::string WebSocketAccept(std::string_view head) {
  static constexpr std::string_view kKeyLine = "sec-websocket-key: ";
  const std::size_t keyPos = head.find(kKeyLine);
  EXPECT_NE(keyPos, std::string_view::npos) << head;
  const B64EncodedSha1 accept = ComputeWebSocketAccept(head.substr(keyPos + kKeyLine.size(), 24));
  return "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
         std::string(accept.view()) + "\r\n\r\n";
}

}  // namespace

// And the connection of a WebSocket session, ended by a closing handshake or by the destruction of its client.
TEST(HttpClientTlsRawServerTest, WebSocketConnectionsEndWithCloseNotify) {
  websocket::WebSocketConfig config;
  config.closeTimeout = std::chrono::milliseconds{20};  // the server does not answer the Close frame
  HttpClientConfig httpConfig;
  httpConfig.tlsVerifyPeer = false;  // self-signed server cert
  for (const bool closingHandshake : {true, false}) {
    SCOPED_TRACE(closingHandshake);
    CloseNotifyServer server(WebSocketAccept);
    {
      WebSocketClient client(config, httpConfig);
      const WebSocketConnectResult result = client.connect(server.url("wss"), {});
      ASSERT_TRUE(result) << result.pErrorMessage;
      if (closingHandshake) {
        EXPECT_TRUE(result.pConnection->close());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (client.nbConnections() != 0 && std::chrono::steady_clock::now() < deadline) {
          client.poll(std::chrono::milliseconds{10});
        }
        EXPECT_EQ(client.nbConnections(), 0U);
      } else {
        EXPECT_FALSE(server.closed());
      }
    }
    EXPECT_TRUE(server.closedWithCloseNotify());
  }
}
#endif

// The TLS handshake of an upgrade is bounded by connectTimeout, then requestTimeout bounds the exchange from its end: a
// handshake slower than requestTimeout leaves the exchange its whole time.
TEST(HttpClientTlsRawServerTest, SlowTlsHandshakeOfAnUpgradeLeavesTheRequestTimeoutToTheExchange) {
  static constexpr std::string_view kSwitching =
      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: tcp\r\nConnection: Upgrade\r\n\r\n";
  RawTlsServer server(
      [](SSL* ssl) {
        RecvTlsHead(ssl);
        std::size_t nbWritten = 0;
        ASSERT_EQ(::SSL_write_ex(ssl, kSwitching.data(), kSwitching.size(), &nbWritten), 1);
      },
      0, std::chrono::milliseconds{400});
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed server cert
  cfg.connectTimeout = std::chrono::seconds{10};
  cfg.requestTimeout = std::chrono::milliseconds{200};
  HttpClient client(cfg);
  auto result =
      client.upgrade(client.makeUpgradeRequest("https://127.0.0.1:" + std::to_string(server.port()) + "/up", "tcp"));
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->response.status(), http::StatusCodeSwitchingProtocols);
  EXPECT_TRUE(result->connection.valid());
}
#endif

}  // namespace aeronet
