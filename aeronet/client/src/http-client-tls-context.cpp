#include "aeronet/http-client-tls-context.hpp"

#ifdef AERONET_WINDOWS
// wincrypt.h needs windows.h first, and both must precede the OpenSSL headers, which undefine the wincrypt.h macros
// clashing with OpenSSL type names (X509_NAME, OCSP_REQUEST...).
#include <windows.h>
// (separate include block so that wincrypt.h is not sorted before windows.h)
#include <wincrypt.h>
#endif

#include <openssl/prov_ssl.h>
#include <openssl/ssl.h>
#include <openssl/tls1.h>
#include <openssl/types.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "aeronet/client-protocol.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-exception.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/tcp-connector.hpp"
#include "aeronet/tls-config.hpp"
#include "aeronet/tls-pem.hpp"
#include "aeronet/tls-raii.hpp"
#include "aeronet/tls-transport.hpp"
#include "aeronet/transport.hpp"
#include "transport-io.hpp"

#ifdef AERONET_WINDOWS
#include "aeronet/log.hpp"
#endif

#ifdef AERONET_LINUX
#include "aeronet/sigpipe-blocker.hpp"
#endif

namespace aeronet::internal {

namespace {

// ALPN "http/1.1" in the wire format of OpenSSL (length-prefixed).
constexpr unsigned char kAlpnHttp11[]{8, 'h', 't', 't', 'p', '/', '1', '.', '1'};

// Map an aeronet TLSConfig::Version onto the OpenSSL protocol constant (0 == unset / unsupported).
constexpr int ToOpenSslTlsVersion(TLSConfig::Version ver) {
  if (ver == TLSConfig::TLS_1_2) {
    return TLS1_2_VERSION;
  }
#ifdef TLS1_3_VERSION
  if (ver == TLSConfig::TLS_1_3) {
    return TLS1_3_VERSION;
  }
#endif
  return 0;
}

// Load a client certificate chain + private key (mutual TLS) into the context, from in-memory PEM if
// provided, otherwise from file paths. No-op when neither is configured.
void LoadClientCertificate(SSL_CTX* pCTX, const HttpClientConfig& cfg) {
  const std::string_view certPem = cfg.tlsClientCertPem();
  const std::string_view keyPem = cfg.tlsClientKeyPem();
  try {
    if (!certPem.empty() && !keyPem.empty()) {
      UseCertificateChainPem(pCTX, certPem, keyPem);
    } else if (!cfg.tlsClientCertFile().empty() && !cfg.tlsClientKeyFile().empty()) {
      UseCertificateChainFiles(pCTX, cfg.tlsClientCertFileCStr(), cfg.tlsClientKeyFileCStr());
    }
  } catch (const std::runtime_error& ex) {
    // Surfaces as the documented exception type, with the OpenSSL reason.
    throw HttpClientException(std::string("Failed to load the TLS client certificate: ") + ex.what());
  }
}

#ifndef AERONET_WINDOWS
// Well-known Linux system CA bundle files probed (in priority order) when the caller configures no explicit trust
// store and the environment does not already point OpenSSL at one. This is the same set curl / Go / Python
// fall back to. OpenSSL's own SSL_CTX_set_default_verify_paths() only consults its compiled-in directory
// (often /usr/lib/ssl) plus the SSL_CERT_FILE / SSL_CERT_DIR env vars, and that directory is frequently
// absent from minimal container images that ship just /etc/ssl/certs/ca-certificates.crt -- leaving the
// store empty and every verification failing with "certificate verify failed".
constexpr const char* const kDefaultCaBundleFiles[]{
    "/etc/ssl/certs/ca-certificates.crt",  // Debian, Ubuntu, Gentoo, Arch, Alpine
    "/etc/pki/tls/certs/ca-bundle.crt",    // Fedora, RHEL, CentOS
    "/etc/ssl/ca-bundle.pem",              // openSUSE
    "/etc/pki/tls/cacert.pem",             // OpenELEC / old RHEL
    "/etc/ssl/cert.pem",                   // Alpine, FreeBSD, macOS (LibreSSL)
};

// Well-known hashed-cert directories probed as a fallback in the same situation.
constexpr const char* const kDefaultCaBundleDirs[]{
    "/etc/ssl/certs",                // Debian, Ubuntu, SUSE
    "/etc/pki/tls/certs",            // Fedora, RHEL
    "/system/etc/security/cacerts",  // Android
};
#endif

// True when the environment already points OpenSSL at a trust store through SSL_CERT_FILE / SSL_CERT_DIR
// (the env var names are queried from OpenSSL itself). In that case SSL_CTX_set_default_verify_paths()
// honours it, so aeronet must not widen that (possibly deliberately restricted) trust set by loading the
// well-known system bundles on top of it.
bool SystemTrustStoreConfiguredViaEnv() {
  const char* pEnvNames[]{::X509_get_default_cert_file_env(), ::X509_get_default_cert_dir_env()};
  return std::ranges::any_of(pEnvNames, [](const char* pEnvName) {
    const char* pEnv = std::getenv(pEnvName);
    return pEnv != nullptr && *pEnv != '\0';
  });
}

}  // namespace

bool LoadExistingCaBundles(void* sslCtx, std::span<const char* const> caFiles, std::span<const char* const> caDirs) {
  SSL_CTX* pCTX = static_cast<SSL_CTX*>(sslCtx);
  std::error_code ec;
  bool loaded = false;
  for (const char* caFile : caFiles) {
    if (std::filesystem::is_regular_file(caFile, ec) && ::SSL_CTX_load_verify_locations(pCTX, caFile, nullptr) == 1) {
      loaded = true;
    }
  }
  for (const char* caDir : caDirs) {
    if (std::filesystem::is_directory(caDir, ec) && ::SSL_CTX_load_verify_locations(pCTX, nullptr, caDir) == 1) {
      loaded = true;
    }
  }
  return loaded;
}

#ifdef AERONET_WINDOWS
bool LoadWindowsSystemRootStore(void* sslCtx) {
  HCERTSTORE systemStore = ::CertOpenSystemStoreW(0, L"ROOT");
  if (systemStore == nullptr) {
    log::error("Failed to open the Windows ROOT system certificate store (error {})", ::GetLastError());
    return false;
  }
  X509_STORE* x509Store = ::SSL_CTX_get_cert_store(static_cast<SSL_CTX*>(sslCtx));
  bool loaded = false;
  // CertEnumCertificatesInStore frees the context it is given: enumerating up to the end frees all of them.
  for (PCCERT_CONTEXT pCert = ::CertEnumCertificatesInStore(systemStore, nullptr); pCert != nullptr;
       pCert = ::CertEnumCertificatesInStore(systemStore, pCert)) {
    if ((pCert->dwCertEncodingType & X509_ASN_ENCODING) == 0) {
      continue;
    }
    const unsigned char* pEncoded = pCert->pbCertEncoded;
    X509Ptr x509(::d2i_X509(nullptr, &pEncoded, static_cast<long>(pCert->cbCertEncoded)), ::X509_free);
    // X509_STORE_add_cert succeeds for a certificate already in the store.
    if (x509 && ::X509_STORE_add_cert(x509Store, x509.get()) == 1) {
      loaded = true;
    }
  }
  ::CertCloseStore(systemStore, 0);
  if (!loaded) {
    log::error("No certificate could be loaded from the Windows ROOT system certificate store");
  }
  return loaded;
}
#endif

HttpClientTlsContext::HttpClientTlsContext(const HttpClientConfig& cfg) {
  cfg.validate();
  // Own the SSL_CTX through an RAII guard for the whole setup: any step below may throw (bad cipher list,
  // unusable cert/key, ...) and the guard frees the context on the way out. Ownership is transferred to
  // pCtx only once every step has succeeded, so a failed build never leaks the SSL_CTX.
  SslCtxPtr ctx(::SSL_CTX_new(::TLS_client_method()), &::SSL_CTX_free);
  if (!ctx) {
    throw HttpClientException("SSL_CTX_new(TLS_client_method) failed");
  }
  SSL_CTX* pSSL = ctx.get();
  // An unset minimum is TLS 1.2, like the server's.
  const int minVersion =
      cfg.tlsMinVersion == TLSConfig::Version{} ? TLS1_2_VERSION : ToOpenSslTlsVersion(cfg.tlsMinVersion);
  if (minVersion == 0 || ::SSL_CTX_set_min_proto_version(pSSL, minVersion) != 1) {
    throw HttpClientException("Failed to set minimum TLS version");
  }
  if (cfg.tlsMaxVersion != TLSConfig::Version{}) {
    const int maxVersion = ToOpenSslTlsVersion(cfg.tlsMaxVersion);
    if (maxVersion == 0 || ::SSL_CTX_set_max_proto_version(pSSL, maxVersion) != 1) {
      throw HttpClientException("Failed to set maximum TLS version");
    }
  }
  if (!cfg.tlsCipherList().empty() && ::SSL_CTX_set_cipher_list(pSSL, cfg.tlsCipherListCStr()) != 1) {
    throw HttpClientException("Failed to set TLS cipher list");
  }
  LoadClientCertificate(pSSL, cfg);
  ::SSL_CTX_set_mode(pSSL, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  // Advertise the application protocols we can actually speak via ALPN (OpenSSL's length-prefixed wire
  // format), driven by cfg.httpVersion: "h2" is offered first (preferred) in Auto, alone in Http2, and
  // not at all in Http1_1 or a build without HTTP/2 support. The negotiated protocol is read back from
  // SSL_get0_alpn_selected() in finishConnect(). SSL_CTX_set_alpn_protos returns 0 on success.
#ifdef AERONET_ENABLE_HTTP2
  static constexpr unsigned char kAlpnH2Http11[]{2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
  static constexpr unsigned char kAlpnH2[]{2, 'h', '2'};
  std::span<const unsigned char> alpnWire(kAlpnHttp11);
  if (cfg.httpVersion == HttpVersionMode::Auto) {
    alpnWire = kAlpnH2Http11;
  } else if (cfg.httpVersion == HttpVersionMode::Http2) {
    alpnWire = kAlpnH2;
  }
#else
  const std::span<const unsigned char> alpnWire(kAlpnHttp11);
#endif
  if (::SSL_CTX_set_alpn_protos(pSSL, alpnWire.data(), static_cast<unsigned int>(alpnWire.size())) != 0) {
    throw HttpClientException("Failed to set TLS ALPN protocols");
  }
  if (cfg.tlsVerifyPeer) {
    ::SSL_CTX_set_verify(pSSL, SSL_VERIFY_PEER, nullptr);
    bool trustLoaded = false;
    // A forward proxy that intercepts TLS re-signs origin certificates with its own CA: verify against
    // that CA (proxyCaFile) in preference to the general tlsCaFile / default trust store.
    const char* caFile = nullptr;
    if (!cfg.proxyCaFile().empty()) {
      caFile = cfg.proxyCaFileCStr();
    } else if (!cfg.tlsCaFile().empty()) {
      caFile = cfg.tlsCaFileCStr();
    }
    const char* caPath = cfg.tlsCaPath().empty() ? nullptr : cfg.tlsCaPathCStr();
    std::error_code caPathError;
    if (caPath != nullptr && !std::filesystem::is_directory(caPath, caPathError)) {
      throw HttpClientException("TLS CA path does not exist or is not a directory");
    }
    if (caFile != nullptr || caPath != nullptr) {
      trustLoaded = ::SSL_CTX_load_verify_locations(pSSL, caFile, caPath) == 1;
      if (!trustLoaded) {
        throw HttpClientException("Failed to load TLS CA trust store");
      }
    } else {
      // No explicit trust store configured: fall back to the system's. OpenSSL's default resolution
      // honours the SSL_CERT_FILE / SSL_CERT_DIR environment variables and its compiled-in default paths.
      trustLoaded = ::SSL_CTX_set_default_verify_paths(pSSL) == 1;
      // OpenSSL's compiled-in default directory (often /usr/lib/ssl) is frequently absent from minimal
      // container images that ship only a bundle such as /etc/ssl/certs/ca-certificates.crt, and Windows has
      // no CA bundle file at all (its trusted roots live in the system certificate store), which would
      // otherwise leave the store empty and fail every verification. Unless the environment already points
      // OpenSSL at a store, augment it with the system's trusted roots (best effort).
      if (!SystemTrustStoreConfiguredViaEnv()) {
#ifdef AERONET_WINDOWS
        trustLoaded = LoadWindowsSystemRootStore(pSSL) || trustLoaded;
#else
        trustLoaded = LoadExistingCaBundles(pSSL, kDefaultCaBundleFiles, kDefaultCaBundleDirs) || trustLoaded;
#endif
      }
      if (!trustLoaded) {
        throw HttpClientException("Failed to load default TLS trust store");
      }
    }
  } else {
    ::SSL_CTX_set_verify(pSSL, SSL_VERIFY_NONE, nullptr);
  }
  // All setup succeeded: take ownership of the fully-built context.
  pCtx = ctx.release();
}

// Build a TLS transport in client connect state, with SNI and (optionally) hostname verification.
[[nodiscard]] Transport HttpClientTlsContext::makeTransport(NativeHandle fd, const char* pHost, bool verify,
                                                            bool http1Only) const {
  TlsTransport::SslPtr ssl(::SSL_new(static_cast<SSL_CTX*>(pCtx)), &::SSL_free);
  if (!ssl) {
    throw HttpClientException("SSL_new failed");
  }
  // An upgrade (WebSocket) needs an HTTP/1.1 connection: offering "h2" would let the server select it (RFC 8441 would
  // then be needed). SSL_set_alpn_protos returns 0 on success.
  if (http1Only && ::SSL_set_alpn_protos(ssl.get(), kAlpnHttp11, sizeof(kAlpnHttp11)) != 0) {
    throw HttpClientException("Failed to set TLS ALPN protocols");
  }
  if (::SSL_set_fd(ssl.get(), static_cast<int>(fd)) != 1) {
    throw HttpClientException("SSL_set_fd failed");
  }
  // OpenSSL SNI / verification APIs need a null-terminated host string.
  // SNI only carries host names: RFC 6066 §3 forbids IP addresses (OpenSSL would send them as is).
  const bool isNumericHost = IsNumericHost(pHost);
  if (!isNumericHost && ::SSL_set_tlsext_host_name(ssl.get(), pHost) != 1) {
    throw HttpClientException("SSL_set_tlsext_host_name failed");
  }
  if (verify) {
    // An IP address is checked against the IP address entries of the certificate, a host name against its DNS names.
    // The X509_VERIFY_PARAM setters work with OpenSSL 3 and 4 alike (SSL_set1_host() is deprecated since 4.0, and its
    // replacements SSL_set1_ipaddr() / SSL_set1_dnsname() do not exist in 3.x).
    X509_VERIFY_PARAM* pParam = ::SSL_get0_param(ssl.get());
    ::X509_VERIFY_PARAM_set_hostflags(pParam, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    const int ret = isNumericHost ? ::X509_VERIFY_PARAM_set1_ip_asc(pParam, pHost)
                                  : ::X509_VERIFY_PARAM_set1_host(pParam, pHost, 0);
    if (ret != 1) {
      throw HttpClientException("Failed to set the expected peer host for TLS verification");
    }
  }
  ::SSL_set_connect_state(ssl.get());
  // Since OpenSSL 3.2, it re-creates the record layers of the connection and ignores an allocation failure there, which
  // leaves the connection in error (out of the 'before' state) without record layer: SSL_set_mode() would crash.
  if (::SSL_in_before(ssl.get()) != 1) {
    throw HttpClientException("SSL_set_connect_state failed");
  }
  auto backend = std::make_unique<TlsTransport>(std::move(ssl));
  backend->setUnderlyingFd(fd);
  return Transport(std::move(backend));
}

void SendCloseNotify(Transport& transport) noexcept {
  TlsTransport* pTlsTransport = transport.get<TlsTransport>();
  if (pTlsTransport != nullptr && pTlsTransport->handshakeDone()) {
#ifdef AERONET_LINUX
    // OpenSSL writes the alert on the socket itself, which raises SIGPIPE once the server reset the connection.
    const SigpipeBlocker sigpipeBlocker;
#endif
    pTlsTransport->shutdown();
  }
}

HttpClientTlsContext::HttpClientTlsContext(HttpClientTlsContext&& rhs) noexcept
    : pCtx(std::exchange(rhs.pCtx, nullptr)) {}

HttpClientTlsContext& HttpClientTlsContext::operator=(HttpClientTlsContext&& rhs) noexcept {
  if (this != &rhs) [[likely]] {
    ::SSL_CTX_free(static_cast<SSL_CTX*>(pCtx));
    pCtx = std::exchange(rhs.pCtx, nullptr);
  }
  return *this;
}

HttpClientTlsContext::~HttpClientTlsContext() { ::SSL_CTX_free(static_cast<SSL_CTX*>(pCtx)); }

}  // namespace aeronet::internal
