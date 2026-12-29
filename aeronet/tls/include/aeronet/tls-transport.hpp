#pragma once

#include <openssl/ssl.h>
#include <openssl/ssl3.h>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "aeronet/file.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/tls-ktls.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"

namespace aeronet {

// TLS transport (OpenSSL). Implementation will live in tls-transport.cpp.
// NOLINTNEXTLINE(misc-multiple-inheritance): both bases are data holders, not interfaces
class TlsTransport final : public TransportBackend<TlsTransport, TransportKind::Tls>, public SocketTransportState {
 public:
  using SslPtr = std::unique_ptr<SSL, void (*)(SSL*)>;

  /// Largest plaintext of a TLS record: what a single SSL_write_ex call encrypts at most (with partial writes). Without
  /// kTLS send, each record of the output is written on its own.
  static constexpr std::size_t kMaxRecordPlainSize = SSL3_RT_MAX_PLAIN_LENGTH;

  /// Sets the write modes of the SSL object that the transport relies on: SSL_write_ex returns once a record is
  /// written (partial writes), and a write that would block can be retried from another buffer with the same bytes
  /// (the gather write rebuilds its records in a stack buffer).
  explicit TlsTransport(SslPtr sslPtr);

  // Not movable: the read BIO of the SSL object points to the transport (see read()).
  TlsTransport(const TlsTransport&) = delete;
  TlsTransport(TlsTransport&&) = delete;
  TlsTransport& operator=(const TlsTransport&) = delete;
  TlsTransport& operator=(TlsTransport&&) = delete;

  ~TlsTransport() = default;

  /// Non-blocking read of decrypted data.
  /// When the SSL object reads ahead (contexts of the server and of HttpClient), records are decrypted until `len`
  /// bytes are read or the socket is drained, like a plain socket read: a short read then drained the socket, unless
  /// hasPendingReadData() tells otherwise. The socket is known to be drained without a read failing with EAGAIN once a
  /// socket read returned less than OpenSSL asked for and every buffered record is decrypted (not with kTLS receive,
  /// whose reads also stop before a record of another type). Without read-ahead, a read returns the data of one TLS
  /// record at most.
  TransportResult read(char* buf, std::size_t len);

  /// Write `data` until it is written whole, the socket would block or the write fails, like a socket write. Without
  /// kTLS send, record by record.
  TransportResult write(std::string_view data);

  /// Ordered write of two buffers (see the gather write below).
  TransportResult write(std::string_view firstBuf, std::string_view secondBuf);

  /// Ordered gather write.
  /// With kTLS send, the buffers are sent in a single gather write (the kernel builds full records across them).
  /// Otherwise, small buffers are copied with the start of the following ones into full TLS records instead of being
  /// encrypted one by one, which would make a record (and a syscall) of each of them - like the 9-byte header of each
  /// HTTP/2 frame.
  TransportResult write(std::span<const std::string_view> buffers);

  /// Whether sendFile() can be used: only with kTLS send, the kernel encrypting the file.
  [[nodiscard]] bool supportsSendfile() const noexcept { return isKtlsSendEnabled(); }

  /// Zero-copy sendfile(2) of a file region, when supportsSendfile() is true.
  TransportResult sendFile(const File& file, std::size_t& offset, std::size_t count) {
    assert(isKtlsSendEnabled());
    return socketSendFile(file, offset, count);
  }

  [[nodiscard]] bool handshakeDone() const noexcept { return _handshakeDone; }

  /// Check if a read may return data, or report a condition, without the socket becoming readable again.
  /// Critical for edge-triggered epoll: after SSL_read_ex, OpenSSL may have read more ciphertext from the kernel than
  /// it returned as plaintext. The kernel won't re-trigger EPOLLIN for data already consumed from the socket buffer,
  /// so callers must poll this before returning to epoll_wait.
  [[nodiscard]] bool hasPendingReadData() const noexcept;

  /// Whether the SSL object holds received bytes that no read returned, the beginning of a record included:
  /// hasPendingReadData() does not report the latter, that only new bytes of the socket can complete.
  [[nodiscard]] bool holdsInput() const noexcept;

  // Perform best-effort bidirectional TLS shutdown (non-blocking). Safe to call multiple times.
  void shutdown() noexcept;

  /// Frees the read and write buffers of the SSL object of an idle established connection (about 17 KB each, the write
  /// buffer being already freed with kTLS send). OpenSSL allocates them again for the next read or write. Returns
  /// false, keeping them, when they hold data: a record partially received or not decrypted yet, decrypted data not
  /// read yet, or a record partially written.
  bool releaseBuffers() noexcept;

  [[nodiscard]] SSL* rawSsl() const noexcept { return _ssl.get(); }

  void logErrorIfAny() const;

  /// Attempt to enable kTLS send offload. Call once after handshake completion.
  /// Once enabled, application data bypasses OpenSSL: it is written in clear on the socket, which the kernel encrypts.
  KtlsEnableResult enableKtlsSend();

  /// Returns true if kTLS send was successfully enabled (kernel handles encryption for sendfile).
  [[nodiscard]] bool isKtlsSendEnabled() const noexcept { return _ktlsResult == KtlsEnableResult::Enabled; }

  /// Store the underlying socket fd, used by the writes once kTLS send is enabled.
  /// enableKtlsSend() also stores it, from the SSL object, once kTLS send is enabled.
  void setUnderlyingFd(NativeHandle fd) noexcept { _fd = fd; }

  /// Get the underlying socket fd.
  [[nodiscard]] NativeHandle underlyingFd() const noexcept { return _fd; }

 private:
  // What stopped the last read decrypting records until its buffer was full (read-ahead SSL objects only), or a fatal
  // read error (any SSL object).
  enum class ReadStop : std::uint8_t {
    None,     // the buffer was filled, or no read yet: OpenSSL's buffered data tells if more is pending
    Drained,  // the socket would block: OpenSSL holds at most an incomplete record, that only new bytes can complete
    Pending,  // a condition the next SSL_read_ex reports again (peer close_notify, write needed)
    // A fatal error, already logged: every later read reports it. OpenSSL reports it once: in its error state, a later
    // SSL_read_ex fails without queuing any error, which SSL_get_error() takes for a read that would block.
    Failed,
  };

  TransportHint handshake(TransportHint want);

  // Once the handshake completed, makes the read BIO record in _socketDrained whether its socket reads drain the
  // socket (read-ahead SSL objects without kTLS receive only).
  void trackShortSocketReads();

  // Maps a failed SSL_read_ex to the hint of a read returning no data (None for an orderly close).
  [[nodiscard]] TransportHint readFailureHint() const;

  // Maps the SSL_get_error() code of a failed operation to its hint, wouldBlockHint when OpenSSL does not tell what the
  // operation waits for. Any code that is not a retry is an Error, logged: the OpenSSL error queue is then empty.
  [[nodiscard]] TransportHint classifyOpenSslError(int sslError, TransportHint wouldBlockHint) const;

  // SSL_write_ex of data, mapped to a transport result.
  TransportResult sslWrite(std::string_view data);

  SslPtr _ssl;
  bool _handshakeDone{false};
  bool _readUntilDrained;
  // Whether the last socket read of the SSL object returned less than requested, emptying the socket receive queue:
  // edge-triggered polling reports any byte arriving after it. Set by the read BIO callback (see
  // trackShortSocketReads()), false without it.
  bool _socketDrained{false};
  ReadStop _readStop{ReadStop::None};
  KtlsEnableResult _ktlsResult{KtlsEnableResult::Unknown};
};

}  // namespace aeronet
