#pragma once

#include <openssl/ssl.h>
#include <openssl/types.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-header.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::test {

// Lightweight RAII TLS client used in tests to reduce duplication.
// Features:
//  * Automatic OpenSSL context + SSL object creation
//  * Optional ALPN protocol list (vector of protocol strings)
//  * Optional in-memory client certificate/key (PEM)
//  * Disable verification by default (tests use self-signed server certs)
//  * Simple helpers to GET a path and read full response
//  * Accessors for handshake success, negotiated ALPN
//
// Not intended for production usage; minimal error handling for brevity.
class TlsClient {
 public:
  struct Options {
    vector<std::string> alpn;          // e.g. {"http/1.1"}
    bool verifyPeer{false};            // off for self-signed tests
    std::string clientCertPem;         // optional client cert (mTLS)
    std::string clientKeyPem;          // optional client key (mTLS)
    std::string trustedServerCertPem;  // optional PEM added to trust store when verifyPeer=true
    std::string serverName;            // optional SNI/Host name override

    // Optional session to attempt TLS resumption.
    // Ownership is external; the session must outlive the client handshake.
    SSL_SESSION* reuseSession{nullptr};
  };

  // Constructor without custom options.
  explicit TlsClient(uint16_t port) : _port(port), _opts(), _cnx(_port) { init(); }

  // Constructor with explicit options.
  TlsClient(uint16_t port, Options options) : _port(port), _opts(std::move(options)), _cnx(_port) { init(); }

  TlsClient(const TlsClient&) = delete;
  TlsClient(TlsClient&&) noexcept = delete;
  TlsClient& operator=(const TlsClient&) = delete;
  TlsClient& operator=(TlsClient&&) noexcept = delete;

  ~TlsClient();

  [[nodiscard]] bool handshakeOk() const { return _handshakeOk; }

  /// Send arbitrary bytes (only if handshake succeeded).
  bool writeAll(std::string_view data);

  /// Read until close (or error). Returns accumulated data.
  std::string readAll();

  /// Read some data into buffer, returning a view of what was read.
  /// Non-blocking if no data immediately available.
  std::string_view readSome(std::span<char> buffer);

  /// Read some data (at most maxBytes), appending it to out. Returns the number of appended bytes.
  /// Non-blocking: returns 0 if no data immediately available (or on close / error).
  std::size_t readSomeInto(std::string& out, std::size_t maxBytes = 16384);

  /// Convenience: perform a GET request and read entire response.
  std::string get(std::string_view target, const vector<http::Header>& extraHeaders = {});

  [[nodiscard]] std::string_view negotiatedAlpn() const { return _negotiatedAlpn; }

  // Convenience: returns the peer certificate subject CN (empty if unavailable).
  [[nodiscard]] std::string peerCommonName() const;

  using SessionUniquePtr = std::unique_ptr<SSL_SESSION, void (*)(SSL_SESSION*)>;
  [[nodiscard]] SessionUniquePtr get1Session() const;

  /// Get the underlying socket file descriptor.
  [[nodiscard]] int fd() const noexcept;

  /// Get the raw SSL handle for advanced operations.
  [[nodiscard]] SSL* sslHandle() const noexcept { return _ssl.get(); }

  /// Data that was SSL_read'd while waiting for POLLOUT during writeAll (TCP
  /// deadlock prevention). TlsHttp2Client picks this up after writeAll returns
  /// and feeds it into its pending-input queue for HTTP/2 processing.
  std::string& drainedDuringWrite() noexcept { return _drainedDuringWrite; }

 private:
  using SSLUniquePtr = std::unique_ptr<SSL, void (*)(SSL*)>;
  using SSL_CTXUniquePtr = std::unique_ptr<SSL_CTX, void (*)(SSL_CTX*)>;

  void init();

  // The context of the options, null if its allocation fails.
  [[nodiscard]] SSL_CTXUniquePtr createContext() const;
  void loadClientCertKey(SSL_CTX* ctx) const;
  void loadTrustedServerCert(SSL_CTX* ctx) const;

  // The SSL object of the connected socket, ready for the handshake.
  [[nodiscard]] SSLUniquePtr createSsl() const;

  // Performs the handshake on the non-blocking socket. Returns false on error or timeout.
  [[nodiscard]] bool handshake();

  // Wait until SSL_write is worth a retry after an SSL_ERROR_WANT_READ, or an SSL_ERROR_WANT_WRITE (for a short time
  // only: the caller retries until 'deadline'). Return false on timeout.
  [[nodiscard]] bool waitWriteWantingRead();
  [[nodiscard]] bool waitWriteWantingWrite(std::chrono::steady_clock::time_point deadline);

  // Moves all the data available for reading into _drainedDuringWrite.
  void drainDuringWrite();

  // Waits until the socket is ready for what an SSL call failed with 'sslError' needs: SSL_ERROR_WANT_READ or
  // SSL_ERROR_WANT_WRITE. Returns false on timeout.
  [[nodiscard]] bool waitForSslWant(int sslError) const;

  uint16_t _port;
  Options _opts;
  bool _handshakeOk{false};
  std::string _negotiatedAlpn;
  // Bytes SSL_read'd while waiting for POLLOUT in writeAll; see drainedDuringWrite().
  std::string _drainedDuringWrite;
  aeronet::test::ClientConnection _cnx;
  // Initialize with valid deleter function pointers so default-constructed state is safe.
  SSL_CTXUniquePtr _ctx{nullptr, ::SSL_CTX_free};
  SSLUniquePtr _ssl{nullptr, ::SSL_free};
};

// Session of a new connection, after a request so that the client processed the TLS 1.3 NewSessionTicket messages.
// Null if the handshake or the request fails. A TLS 1.3 session resumes at most once.
[[nodiscard]] TlsClient::SessionUniquePtr NewTlsSession(uint16_t port);

// Whether a new connection offering the given session is resumed by the server.
[[nodiscard]] bool NewConnectionResumes(uint16_t port, SSL_SESSION* session);

}  // namespace aeronet::test
