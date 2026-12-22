#include "aeronet/test_tls_client.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/tls1.h>
#include <openssl/types.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>

#ifdef AERONET_POSIX
#include <fcntl.h>
#elifdef AERONET_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/event.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header.hpp"
#include "aeronet/log.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/sigpipe-blocker.hpp"
#include "aeronet/test-tls-helper.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/tls-raii.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::test {

namespace {
RawBytes BuildAlpnWire(std::span<const std::string> protos) {
  RawBytes wire;
  for (const auto& protoStr : protos) {
    wire.push_back(static_cast<std::byte>(protoStr.size()));
    wire.append(reinterpret_cast<const std::byte*>(protoStr.data()), protoStr.size());
  }
  return wire;
}

// OpenSSL writes on the socket itself, without MSG_NOSIGNAL: once the server has left, such a write raises SIGPIPE,
// which terminates the test process by default. Keep it pending in the calling thread meanwhile, the write still
// failing with EPIPE (macOS sockets carry SO_NOSIGPIPE, and Windows has no SIGPIPE).
#ifdef AERONET_LINUX
using SigpipeGuard = SigpipeBlocker;
#else
struct SigpipeGuard {};
#endif
}  // namespace

TlsClient::~TlsClient() {
  // Ensure orderly shutdown if possible
  if (_handshakeOk && _ssl) {
    [[maybe_unused]] const SigpipeGuard sigpipeGuard;
    ::SSL_shutdown(_ssl.get());
  }
}

bool TlsClient::writeAll(std::string_view data) {
  if (!_handshakeOk) {
    return false;
  }
  [[maybe_unused]] const SigpipeGuard sigpipeGuard;
  const char* cursor = data.data();
  auto remaining = data.size();

  // A single shared deadline for ALL WANT_WRITE waits within this writeAll()
  // call.  Giving each SSL_ERROR_WANT_WRITE a fresh deadline independently
  // causes an infinite loop when select() incorrectly reports write-readiness
  // on Windows loopback (a known platform bug similar to the WSAPoll one) but
  // SSL_write still returns WANT_WRITE: we retry immediately with a brand-new 5 s
  // budget, so we never actually give up.  Using one shared deadline guarantees
  // that the function eventually returns false if the write truly cannot make
  // progress.
  using Clock = std::chrono::steady_clock;
  const auto wantWriteDeadline = Clock::now() + std::chrono::seconds(8);

  while (remaining > 0) {
    int written = ::SSL_write(_ssl.get(), cursor, static_cast<int>(remaining));
    if (written > 0) {
      cursor += written;
      remaining -= static_cast<std::size_t>(written);
      continue;
    }

    int err = ::SSL_get_error(_ssl.get(), written);
    if (err == SSL_ERROR_WANT_READ) {
      // SSL needs to read before it can write.  This can happen when OpenSSL
      // has already read TLS data off the socket into its internal buffer
      // during a previous operation (e.g., after the TLS handshake, the peer
      // sends its initial frames before we send ours).  In that case the
      // kernel socket buffer is empty so select/poll reports not-readable even
      // though data is available via SSL_read.  Always attempt SSL_read first
      // to drain any OpenSSL-buffered bytes; only block on the socket if
      // SSL_pending is zero (i.e., no data in OpenSSL's internal buffer).
      if (SslReadAppend(_ssl.get(), _drainedDuringWrite) != 0) {
        continue;  // retry SSL_write
      }
      if (::SSL_get_error(_ssl.get(), 0) == SSL_ERROR_WANT_READ) {
        // Nothing buffered in OpenSSL; wait for kernel socket to become readable.
        if (!waitForSslWant(SSL_ERROR_WANT_READ)) {
          return false;
        }
      }
      // For any other error (WANT_WRITE etc.), just retry SSL_write.
      continue;
    }
    if (err == SSL_ERROR_WANT_WRITE) {
      // SSL cannot flush to the socket yet. Wait for both EventIn and EventOut:
      // if the peer is also blocked writing because our TCP receive buffer is
      // full, reading from the socket frees window and eventually unblocks our
      // send (breaking a bidirectional TCP deadlock).
      // SSL_read here is safe in TLS 1.3 — read/write paths are independent
      // and we always retry SSL_write with the same cursor/remaining below.
      //
      // Eagerly drain all available incoming data before polling.  Draining
      // frees TCP receive-window space so the peer can flush its send buffer,
      // which in turn lets the peer read our blocked bytes and free our TCP
      // send buffer.
      while (SslReadAppend(_ssl.get(), _drainedDuringWrite) != 0) {
      }
      // Check the shared deadline AFTER draining so that as long as data
      // keeps flowing (drain succeeds) we don't give up prematurely.
      const auto timeLeft = std::chrono::ceil<std::chrono::milliseconds>(wantWriteDeadline - Clock::now());
      if (timeLeft <= std::chrono::milliseconds{0}) {
        return false;
      }
      // Wait for readability OR writability with a short timeout.
      // On Windows loopback, select() may spuriously report write-readiness;
      // we therefore do not exit the wait immediately on EventOut alone - we
      // always at least drain readable bytes first to help the peer make
      // progress before we try the write again.
      const EventBmp ready =
          PollSocket(_cnx.fd(), EventIn | EventOut, std::min(timeLeft, std::chrono::milliseconds{100}));
      if ((ready & EventIn) != 0) {
        // Drain the newly arrived data to further free TCP receive window.
        while (SslReadAppend(_ssl.get(), _drainedDuringWrite) != 0) {
        }
      }
      // Fall through to retry SSL_write regardless of whether PollSocket() reported
      // EventOut.  On platforms where its reporting is reliable this avoids
      // an unnecessary extra 100 ms wait; on Windows loopback the retry is
      // harmless because another WANT_WRITE will simply bring us back here.
      continue;
    }
    // Fatal error
    char errBuf[256];
    ERR_error_string_n(ERR_get_error(), errBuf, sizeof(errBuf));
    log::error("SSL_write fatal error: {}, err={}", errBuf, err);
    return false;
  }
  return true;
}

std::string TlsClient::readAll() {
  std::string out;
  if (!_handshakeOk) {
    return out;
  }
  [[maybe_unused]] const SigpipeGuard sigpipeGuard;
  static constexpr std::size_t kChunkSize = 4096;
  // Maximum number of consecutive SSL_ERROR_SYSCALL+errno=0 retries before treating as EOF.
  // Keep this budget fairly large to tolerate slow CI workers while reading large TLS bodies.
  static constexpr int kMaxSyscallRetries = 50;
  int syscallRetries = 0;
  out.reserve(kChunkSize);

  for (;;) {
    const auto oldSize = out.size();
    if (out.capacity() < out.size() + kChunkSize) {
      // ensure exponential growth
      out.reserve(out.capacity() * 2UL);
    }

    int readRet = 0;
    out.resize_and_overwrite(out.size() + kChunkSize,
                             [this, oldSize, &readRet](char* data, [[maybe_unused]] std::size_t newCap) {
                               readRet = ::SSL_read(_ssl.get(), data + oldSize, kChunkSize);
                               if (readRet > 0) {
                                 return oldSize + static_cast<std::size_t>(readRet);
                               }
                               return oldSize;
                             });

    if (readRet > 0) {
      syscallRetries = 0;  // Reset retry counter on successful read

      // Return as soon as the whole response is received, instead of waiting for connection close.
      if (IsHttp1ResponseComplete(out)) {
        return out;
      }
      continue;  // Successfully read data, try to read more
    }

    // readRet <= 0: check SSL error
    int err = ::SSL_get_error(_ssl.get(), readRet);
    if (err == SSL_ERROR_ZERO_RETURN) {
      // Clean SSL shutdown
      break;
    }
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
      // SSL_read may have to write first (e.g., renegotiation)
      if (!waitForSslWant(err)) {
        break;  // Timeout
      }
      continue;
    }
    if (err == SSL_ERROR_SYSCALL) {
      // On Windows, the server may close the connection without sending a TLS close_notify
      // (e.g., non-blocking SSL_shutdown could not flush). In that case SSL_read returns
      // SSL_ERROR_SYSCALL with no queued OpenSSL error and errno/WSAGetLastError() == 0.
      // Additionally, Windows non-blocking TLS can transiently produce this condition mid-
      // transfer before all data has been delivered. Retry a few times with a brief wait
      // (mirroring the server-side tls-transport.cpp::read() behaviour) before treating it
      // as a graceful EOF and returning the accumulated data.
      if (ERR_peek_error() == 0) {
        if (++syscallRetries <= kMaxSyscallRetries &&
            PollSocket(_cnx.fd(), EventIn, std::chrono::milliseconds{100}) != 0) {
          continue;
        }

        // Timed out or exceeded retries — treat as graceful EOF.
        break;
      }
      log::error("SSL_read SSL_ERROR_SYSCALL, OpenSSL error queue not empty");
    }
    // Fatal error
    break;
  }
  return out;
}

std::string TlsClient::peerCommonName() const {
  if (!_handshakeOk || !_ssl) {
    return {};
  }

  const X509* cert = ::SSL_get0_peer_certificate(_ssl.get());
  if (cert == nullptr) {
    return {};
  }
  return SubjectCommonName(cert);
}

std::string_view TlsClient::readSome(std::span<char> buffer) {
  if (!_handshakeOk || buffer.empty()) {
    return {};
  }

  [[maybe_unused]] const SigpipeGuard sigpipeGuard;
  int readRet = ::SSL_read(_ssl.get(), buffer.data(), static_cast<int>(buffer.size()));
  if (readRet > 0) {
    return {buffer.data(), static_cast<std::size_t>(readRet)};
  }

  int err = ::SSL_get_error(_ssl.get(), readRet);
  if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
    // No data available right now
    return {};
  }

  // Error or shutdown
  return {};
}

std::size_t TlsClient::readSomeInto(std::string& out, std::size_t maxBytes) {
  if (!_handshakeOk) {
    return 0;
  }
  [[maybe_unused]] const SigpipeGuard sigpipeGuard;
  return SslReadAppend(_ssl.get(), out, maxBytes);
}

int TlsClient::fd() const noexcept {
  if (!_ssl) {
    return -1;
  }
  return ::SSL_get_fd(_ssl.get());
}

bool TlsClient::waitForSslWant(int sslError) const {
  return PollSocket(_cnx.fd(), sslError == SSL_ERROR_WANT_READ ? EventIn : EventOut, std::chrono::seconds{30}) != 0;
}

// Convenience: perform a GET request and read entire response.
std::string TlsClient::get(std::string_view target, const vector<http::Header>& extraHeaders) {
  if (!_handshakeOk) {
    return {};
  }
  std::string request = "GET " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n";
  for (const auto& header : extraHeaders) {
    request.append(header.name()).append(http::HeaderSep).append(header.value()).append(http::CRLF);
  }
  request += http::CRLF;
  if (!writeAll(request)) {
    return {};
  }
  return readAll();
}

void TlsClient::init() {
  [[maybe_unused]] const SigpipeGuard sigpipeGuard;

  ::SSL_library_init();
  ::SSL_load_error_strings();
  SSL_CTXUniquePtr localCtx(::SSL_CTX_new(TLS_client_method()), ::SSL_CTX_free);
  if (!localCtx) {
    return;
  }

  // Ensure TLS session resumption works consistently across OpenSSL builds.
  // Some libssl configurations default to a disabled/limited client-side session cache,
  // which prevents TLS 1.3 NewSessionTicket from being retained for later reuse.
  ::SSL_CTX_set_session_cache_mode(localCtx.get(), SSL_SESS_CACHE_CLIENT);

  if (_opts.verifyPeer) {
    ::SSL_CTX_set_verify(localCtx.get(), SSL_VERIFY_PEER, nullptr);
    if (!_opts.trustedServerCertPem.empty()) {
      loadTrustedServerCert(localCtx.get());
    }
  } else {
    ::SSL_CTX_set_verify(localCtx.get(), SSL_VERIFY_NONE, nullptr);
  }
  if (!_opts.clientCertPem.empty() && !_opts.clientKeyPem.empty()) {
    loadClientCertKey(localCtx.get());
  }
  if (!_opts.alpn.empty()) {
    auto wire = BuildAlpnWire(_opts.alpn);
    if (!wire.empty()) {
      ::SSL_CTX_set_alpn_protos(localCtx.get(), reinterpret_cast<const unsigned char*>(wire.data()),
                                static_cast<unsigned int>(wire.size()));
    }
  }

  // Set socket to non-blocking mode for poll()-based I/O
  auto fd = _cnx.fd();
#ifdef AERONET_WINDOWS
  u_long nonBlock = 1;
  ::ioctlsocket(fd, FIONBIO, &nonBlock);
#else
  int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    // NOLINTNEXTLINE(bugprone-signed-bitwise)
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
#endif

  SSLUniquePtr localSsl(::SSL_new(localCtx.get()), ::SSL_free);
  if (!localSsl) {
    throw std::runtime_error("Unable to allocate SSL");
  }
  // OpenSSL's SSL_set_fd takes int; on Windows NativeHandle is SOCKET (UINT_PTR) but the
  // value round-trips safely through int for sockets allocated by the OS.
  ::SSL_set_fd(localSsl.get(), static_cast<int>(fd));
  if (!_opts.serverName.empty()) {
    ::SSL_set_tlsext_host_name(localSsl.get(), _opts.serverName.c_str());
  }
  if (_opts.reuseSession != nullptr) {
    // Best-effort: if it fails, handshake will proceed as full.
    (void)::SSL_set_session(localSsl.get(), _opts.reuseSession);
  }

  _ctx = std::move(localCtx);
  _ssl = std::move(localSsl);

  // Perform SSL handshake with non-blocking socket
  for (;;) {
    int rc = ::SSL_connect(_ssl.get());
    if (rc == 1) {
      // Handshake successful
      break;
    }

    int err = ::SSL_get_error(_ssl.get(), rc);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
      if (!waitForSslWant(err)) {
        _handshakeOk = false;
        return;
      }
      continue;
    }
    // Fatal error
    // Log OpenSSL error queue for diagnostics
    auto err2 = ERR_get_error();
    if (err2 != 0) {
      char buf[256];
      ERR_error_string_n(err2, buf, sizeof(buf));
      log::error("Client TLS handshake fatal error: {}", buf);
      while ((err2 = ERR_get_error()) != 0) {
        ERR_error_string_n(err2, buf, sizeof(buf));
        log::error("Client TLS handshake fatal error: {}", buf);
      }
    }
    _handshakeOk = false;
    return;
  }
  const unsigned char* proto = nullptr;
  unsigned int protoLen = 0;
  ::SSL_get0_alpn_selected(_ssl.get(), &proto, &protoLen);
  if (proto != nullptr) {
    _negotiatedAlpn.assign(reinterpret_cast<const char*>(proto), protoLen);
  }
  _handshakeOk = true;
  // Log negotiated values for debugging
  {
    const char* ver = ::SSL_get_version(_ssl.get());
    const char* cipher = ::SSL_get_cipher_name(_ssl.get());
    log::info("Client negotiated TLS ver={} cipher={} alpn={}", (ver != nullptr) ? ver : "?",
              (cipher != nullptr) ? cipher : "?", _negotiatedAlpn.empty() ? "-" : _negotiatedAlpn);
  }
}

TlsClient::SessionUniquePtr TlsClient::get1Session() const {
  if (!_handshakeOk || !_ssl) {
    return {nullptr, ::SSL_SESSION_free};
  }
  SSL_SESSION* sess = ::SSL_get1_session(_ssl.get());
  return {sess, ::SSL_SESSION_free};
}

void TlsClient::loadClientCertKey(SSL_CTX* ctx) {
  BioPtr certBio(BIO_new_mem_buf(_opts.clientCertPem.data(), static_cast<int>(_opts.clientCertPem.size())), ::BIO_free);
  BioPtr keyBio(BIO_new_mem_buf(_opts.clientKeyPem.data(), static_cast<int>(_opts.clientKeyPem.size())), ::BIO_free);
  if (!certBio || !keyBio) {
    return;  // allocation failure
  }
  X509Ptr cert(PEM_read_bio_X509(certBio.get(), nullptr, nullptr, nullptr), ::X509_free);
  PKeyPtr pkey(PEM_read_bio_PrivateKey(keyBio.get(), nullptr, nullptr, nullptr), ::EVP_PKEY_free);
  if (cert != nullptr && pkey != nullptr) {
    ::SSL_CTX_use_certificate(ctx, cert.get());
    ::SSL_CTX_use_PrivateKey(ctx, pkey.get());
  }
}

void TlsClient::loadTrustedServerCert(SSL_CTX* ctx) {
  BioPtr caBio(BIO_new_mem_buf(_opts.trustedServerCertPem.data(), static_cast<int>(_opts.trustedServerCertPem.size())),
               ::BIO_free);
  if (!caBio) {
    return;
  }
  X509Ptr ca(PEM_read_bio_X509(caBio.get(), nullptr, nullptr, nullptr), ::X509_free);
  if (!ca) {
    return;
  }
  auto* store = ::SSL_CTX_get_cert_store(ctx);
  if (store == nullptr) {
    return;
  }
  // Ignore duplicate insertion errors (multiple tests may reuse same PEM)
  ::X509_STORE_add_cert(store, ca.get());
}

}  // namespace aeronet::test
