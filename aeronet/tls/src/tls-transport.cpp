#include "aeronet/tls-transport.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/sslerr.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <span>
#include <string_view>
#include <utility>

#include "aeronet/log.hpp"
#include "aeronet/memory-utils.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/tls-ktls.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"

namespace aeronet {

namespace {
// SSL_get_error() reports any error of the per-thread OpenSSL error queue as a failure of the last I/O operation, so
// the queue must be empty before each of them. Other OpenSSL users of the thread may leave errors behind - a request
// handler verifying a forged signature (JWT), application code - which would otherwise make the next read that would
// block look fatal, closing a healthy connection. Checking the queue is a thread-local lookup: clear it only when
// needed.
inline void ClearStaleOpenSslErrors() noexcept {
  if (::ERR_peek_error() != 0) [[unlikely]] {
    ::ERR_clear_error();
  }
}

// Callback of the socket BIO of a read-ahead SSL object, called around each of its operations: records whether the last
// socket read returned less than OpenSSL asked for (TlsTransport::_socketDrained, the callback argument).
// NOLINTNEXTLINE(readability-non-const-parameter): the signature of BIO_callback_fn_ex
long RecordShortSocketReads(BIO* bio, int oper, const char* /*argp*/, std::size_t len, int /*argi*/, long /*argl*/,
                            int ret, std::size_t* processed) {  // NOLINT(readability-non-const-parameter)
  if (oper == (BIO_CB_READ | BIO_CB_RETURN)) {
    assert(processed != nullptr);
    *reinterpret_cast<bool*>(::BIO_get_callback_arg(bio)) = ret > 0 && *processed < len;
  }
  return ret;
}
}  // namespace

TlsTransport::TlsTransport(SslPtr sslPtr)
    : _ssl(std::move(sslPtr)), _readUntilDrained(_ssl && ::SSL_get_read_ahead(_ssl.get()) != 0) {
  if (_ssl) {
    ::SSL_set_mode(_ssl.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  }
}

bool TlsTransport::hasPendingReadData() const noexcept {
  switch (_readStop) {
    case ReadStop::Drained:
      return false;
    case ReadStop::Pending:
      [[fallthrough]];
    case ReadStop::Failed:
      return true;
    default:
      return _handshakeDone && _ssl && (::SSL_has_pending(_ssl.get()) != 0);
  }
}

bool TlsTransport::holdsInput() const noexcept {
  // SSL_has_pending() misses a record whose header was read, but nothing of its body: OpenSSL is then no longer between
  // two records ("RH": reading the header of the next one).
  const SSL* ssl = _ssl.get();
  return ::SSL_has_pending(ssl) != 0 || std::string_view(::SSL_rstate_string(ssl)) != "RH";
}

TransportResult TlsTransport::read(char* buf, std::size_t len) {
  if (_readStop == ReadStop::Failed) [[unlikely]] {
    return {0, TransportHint::Error};
  }
  _readStop = ReadStop::None;

  TransportResult ret{0, handshake(TransportHint::ReadReady)};
  if (ret.want != TransportHint::None) {
    return ret;  // indicate would-block during handshake
  }

  ClearStaleOpenSslErrors();
  if (::SSL_read_ex(_ssl.get(), buf, len, &ret.bytesProcessed) != 1) [[unlikely]] {
    ret.bytesProcessed = 0;
    ret.want = readFailureHint();
    if (ret.want == TransportHint::Error) {
      _readStop = ReadStop::Failed;
    } else if (_readUntilDrained && ret.want == TransportHint::ReadReady) {
      _readStop = ReadStop::Drained;
    }
    return ret;
  }

  if (_readUntilDrained) {
    // Read-ahead buffered the following records (as much as the socket had): decrypting them costs no syscall, and
    // handing them in one go to the caller lets it process the input in larger batches.
    std::size_t nbRead;
    while (ret.bytesProcessed < len) {
      if (_socketDrained && ::SSL_has_pending(_ssl.get()) == 0) {
        // The last socket read emptied the socket, and every record it brought is decrypted: the next one would only
        // fail with EAGAIN. Valid across calls: any byte arriving after that read raises a new event.
        _readStop = ReadStop::Drained;
        break;
      }
      if (::SSL_read_ex(_ssl.get(), buf + ret.bytesProcessed, len - ret.bytesProcessed, &nbRead) != 1) {
        // Return the data read so far. What stopped the reads is reported by the next one, unless the socket would
        // block. A fatal error is logged now, to leave the per-thread OpenSSL error queue empty.
        switch (readFailureHint()) {
          case TransportHint::ReadReady:
            _readStop = ReadStop::Drained;
            break;
          case TransportHint::Error:
            _readStop = ReadStop::Failed;
            break;
          default:
            _readStop = ReadStop::Pending;
            break;
        }
        break;
      }
      ret.bytesProcessed += nbRead;
    }
  }
  return ret;
}

TransportHint TlsTransport::readFailureHint() const {
  const int sslError = ::SSL_get_error(_ssl.get(), 0);
  if (sslError == SSL_ERROR_ZERO_RETURN) {
    // Clean shutdown from the peer.
    return TransportHint::None;
  }
  return classifyOpenSslError(sslError, TransportHint::ReadReady);
}

TransportHint TlsTransport::classifyOpenSslError(int sslError, TransportHint wouldBlockHint) const {
  switch (sslError) {
    case SSL_ERROR_WANT_READ:
      return TransportHint::ReadReady;
    case SSL_ERROR_WANT_WRITE:
      return TransportHint::WriteReady;
    case SSL_ERROR_SYSCALL: {
      // Some platforms may present SSL_ERROR_SYSCALL without any system nor OpenSSL error during non-blocking
      // operations (spurious wakeup): not fatal, to avoid closing the connection prematurely.
      const int sysErr = LastSystemError();
      if (sysErr == error::kWouldBlock || (sysErr == 0 && ::ERR_peek_error() == 0)) {
        return wouldBlockHint;
      }
      break;
    }
    default:
      break;
  }
  // Fatal error: drain and log the queued errors, so that they never linger on the per-thread OpenSSL error queue,
  // where they would corrupt SSL_get_error() for the next I/O operation of any connection of this event-loop thread.
  logErrorIfAny();
  return TransportHint::Error;
}

TransportResult TlsTransport::write(std::string_view data) {
  if (isKtlsSendEnabled()) {
    // The kernel encrypts: write the data in clear on the socket. Never with MSG_ZEROCOPY, which kTLS sockets reject.
    return socketWrite(data);
  }

  TransportResult ret{0, handshake(TransportHint::WriteReady)};
  if (ret.want != TransportHint::None) {
    // indicate would-block during handshake
    return ret;
  }

  // SSL_write_ex returns once a record is written (partial writes): the following ones are written until the socket
  // would block. Never with a zero-length buffer, which some OpenSSL builds reject ('bad length').
  while (ret.bytesProcessed < data.size()) {
    const auto [nbWritten, want] = sslWrite(data.substr(ret.bytesProcessed));
    ret.bytesProcessed += nbWritten;
    if (want != TransportHint::None) {
      ret.want = want;
      break;
    }
  }
  return ret;
}

TransportResult TlsTransport::write(std::string_view firstBuf, std::string_view secondBuf) {
  if (isKtlsSendEnabled()) {
    return socketWrite(firstBuf, secondBuf);
  }
  // A single buffer is the common case (head and small body stored contiguously): written in place, as a small first
  // buffer followed by another one is copied with its start into a record.
  if (secondBuf.empty()) {
    return write(firstBuf);
  }
  const std::string_view buffers[]{firstBuf, secondBuf};
  return write(std::span<const std::string_view>(buffers));
}

TransportResult TlsTransport::write(std::span<const std::string_view> buffers) {
  if (isKtlsSendEnabled()) {
    // The kernel builds full records across the buffers: one gather write, without any copy.
    return socketWrite(buffers);
  }

  TransportResult result{0, handshake(TransportHint::WriteReady)};
  if (result.want != TransportHint::None) {
    return result;
  }

  // The last buffer with data is encrypted in place: do not take it for one followed by others, which may be copied.
  while (!buffers.empty() && buffers.back().empty()) {
    buffers = buffers.first(buffers.size() - 1);
  }

  // OpenSSL encrypts the data of each SSL_write_ex call into its own records. A buffer that fills whole records, or the
  // last one, is encrypted in place. A smaller one is copied with the start of the following ones into a full record.
  // Retrying a write that would block rebuilds the same record from the same pending data (OpenSSL accepts its moving
  // buffer, as long as it starts with the same bytes).
  char record[kMaxRecordPlainSize];
  auto bufIt = buffers.begin();
  std::size_t bufOffset = 0;  // already written bytes of *bufIt
  while (bufIt != buffers.end()) {
    const std::string_view head = bufIt->substr(bufOffset);
    if (head.empty()) {
      ++bufIt;
      bufOffset = 0;
      continue;
    }
    std::string_view chunk = head;
    if (head.size() < kMaxRecordPlainSize && bufIt + 1 != buffers.end()) {
      char* out = Append(head.data(), head.size(), record);
      for (auto nextIt = bufIt + 1; nextIt != buffers.end() && out != record + kMaxRecordPlainSize; ++nextIt) {
        const std::string_view part = nextIt->substr(0, static_cast<std::size_t>(record + kMaxRecordPlainSize - out));
        out = Append(part.data(), part.size(), out);
      }
      chunk = std::string_view(record, static_cast<std::size_t>(out - record));
    }

    const auto [nbWritten, want] = sslWrite(chunk);
    result.bytesProcessed += nbWritten;
    result.want = want;
    if (want != TransportHint::None) {
      break;
    }
    // Partial writes: OpenSSL returns once a record is written. Move forward the written bytes.
    for (std::size_t remaining = nbWritten; remaining != 0;) {
      const std::size_t consumed = std::min(remaining, bufIt->size() - bufOffset);
      remaining -= consumed;
      bufOffset += consumed;
      if (bufOffset == bufIt->size()) {
        ++bufIt;
        bufOffset = 0;
      }
    }
  }
  return result;
}

TransportResult TlsTransport::sslWrite(std::string_view data) {
  TransportResult ret{0, TransportHint::None};
  ClearStaleOpenSslErrors();
  if (::SSL_write_ex(_ssl.get(), data.data(), data.size(), &ret.bytesProcessed) == 1) {
    return ret;
  }

  ret.want = classifyOpenSslError(::SSL_get_error(_ssl.get(), 0), TransportHint::WriteReady);
  ret.bytesProcessed = 0;  // return 0 so caller retries with same data!
  return ret;
}

void TlsTransport::shutdown() noexcept {
  auto* ssl = _ssl.get();
  if (ssl == nullptr) {
    return;
  }
  if (!_handshakeDone) {
    // Connection closed before TLS handshake completed (e.g., plain TCP probe).
    // SSL_shutdown on a non-handshaked SSL is undefined — just clear stale errors.
    ::ERR_clear_error();
    return;
  }
  // Best-effort graceful close only. A second immediate SSL_shutdown() call can
  // re-enter OpenSSL's shutdown state machine while the connection is already
  // being force-closed by the server, which has shown up as rare stop-time
  // stalls on Windows after large TLS transfers. One call is enough to emit a
  // close_notify when possible; the outer layer will close the socket either way.
  (void)::SSL_shutdown(ssl);
  // Clear any errors left on the per-thread OpenSSL error queue by the shutdown.
  // Without this, stale errors can pollute subsequent SSL_read_ex/SSL_write_ex calls
  // on other SSL connections sharing the same thread (the error queue is per-thread,
  // not per-SSL object), causing ERR_peek_error() checks to misclassify transient
  // conditions as fatal errors.
  ::ERR_clear_error();
}

bool TlsTransport::releaseBuffers() noexcept {
  SSL* ssl = _ssl.get();
  // Only between two records. OpenSSL before 3.0.14, 3.1.6, 3.2.2 and 3.3.1 frees the read buffer of a record whose
  // header was read but not its body, as nothing is left to read in it (CVE-2024-4741, a use after free on the next
  // read).
  if (!_handshakeDone || holdsInput()) {
    return false;
  }
  return ::SSL_free_buffers(ssl) == 1;
}

void TlsTransport::logErrorIfAny() const {
  for (auto errVal = ::ERR_get_error(); errVal != 0; errVal = ::ERR_get_error()) {
    char errBuf[256];
    ::ERR_error_string_n(errVal, errBuf, sizeof(errBuf));
    log::level::level_enum lvl = log::level::err;
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
    // A peer closing without close_notify, or a TCP probe on a TLS port: common, and caused by the peer only.
    if (ERR_GET_LIB(errVal) == ERR_LIB_SSL && ERR_GET_REASON(errVal) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
      lvl = log::level::debug;
    }
#endif
    log::log(lvl, "TLS transport OpenSSL error: {} (handshake done={})", std::string_view(errBuf), _handshakeDone);
  }
}

TransportHint TlsTransport::handshake(TransportHint want) {
  if (!_handshakeDone) {
    ClearStaleOpenSslErrors();
    const int handshakeRet = ::SSL_do_handshake(_ssl.get());
    if (handshakeRet != 1) {
      return classifyOpenSslError(::SSL_get_error(_ssl.get(), handshakeRet), want);
    }
    _handshakeDone = true;
    trackShortSocketReads();
  }
  return TransportHint::None;
}

void TlsTransport::trackShortSocketReads() {
  if (!_readUntilDrained) {
    return;
  }
  BIO* rbio = ::SSL_get_rbio(_ssl.get());
  assert(rbio != nullptr);
  // Not with kTLS receive (TLS 1.2, and TLS 1.3 from OpenSSL 3.2): the kernel decrypts the records, and a read of it
  // also stops before a record of another type (an alert, a key update) that no new event would report. The reads
  // then continue until EAGAIN.
  if (BIO_get_ktls_recv(rbio) != 0) {
    return;
  }
  ::BIO_set_callback_arg(rbio, reinterpret_cast<char*>(&_socketDrained));
  ::BIO_set_callback_ex(rbio, &RecordShortSocketReads);
}

KtlsEnableResult TlsTransport::enableKtlsSend() {
  if (_ktlsResult != KtlsEnableResult::Unknown) {
    return _ktlsResult;
  }
#ifdef BIO_CTRL_GET_KTLS_SEND
  _ktlsResult = KtlsEnableResult::Disabled;

  auto* wbio = ::SSL_get_wbio(_ssl.get());
  if (wbio == nullptr) [[unlikely]] {
    log::error("enableKtlsSend: writeBio == nullptr -> fail");
    return _ktlsResult;
  }

  const auto getRes = ::BIO_ctrl(wbio, BIO_CTRL_GET_KTLS_SEND, 0, nullptr);
  log::debug("enableKtlsSend: BIO_CTRL_GET_KTLS_SEND -> {}", getRes);
  if (getRes == 1) {
    // Application data is now written directly on the socket (see write()).
    _fd = static_cast<NativeHandle>(::SSL_get_wfd(_ssl.get()));
    _ktlsResult = KtlsEnableResult::Enabled;
  }
#else
  _ktlsResult = KtlsEnableResult::Unsupported;
#endif
  return _ktlsResult;
}

}  // namespace aeronet
