#include "aeronet/transport.hpp"

#ifdef AERONET_POSIX
#include <sys/socket.h>
#include <sys/uio.h>  // NOLINT(misc-include-cleaner) used by iovec
#elifdef AERONET_WINDOWS
#include <ws2tcpip.h>

#include <algorithm>
#endif

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

#include "aeronet/file.hpp"
#include "aeronet/native-handle.hpp"
#ifdef AERONET_WINDOWS
#include "aeronet/saturate-cast.hpp"
#include "aeronet/socket-ops.hpp"
#endif
#include "aeronet/sendfile.hpp"
#ifdef AERONET_LINUX
#include "aeronet/sigpipe-blocker.hpp"
#endif
#include "aeronet/system-error.hpp"
#include "aeronet/transport-result.hpp"

namespace aeronet {

namespace {

// Plain transports always operate on sockets: recv() / send() / sendmsg() go straight to the socket layer, skipping
// the file layer checks of read() / write() / writev() (about 100 to 250 cycles per call on Linux).
#ifdef AERONET_LINUX
// Report EPIPE instead of raising SIGPIPE when the peer is gone (macOS sockets carry SO_NOSIGPIPE instead).
constexpr int kSendFlags = MSG_NOSIGNAL;
// The write is followed at once by another one, completing its last partial segment.
constexpr int kSendMoreFlags = MSG_NOSIGNAL | MSG_MORE;
#else
constexpr int kSendFlags = 0;
constexpr int kSendMoreFlags = 0;
#endif

// Sends 'data' until it is fully written or the socket would block / fails.
TransportResult SendAll(NativeHandle fd, std::string_view data, int flags = kSendFlags) {
  TransportResult ret;
  while (ret.bytesProcessed < data.size()) {
#ifdef AERONET_POSIX
    const auto nbWritten = ::send(fd, data.data() + ret.bytesProcessed, data.size() - ret.bytesProcessed, flags);
#elifdef AERONET_WINDOWS
    const auto nbWritten = ::send(fd, data.data() + ret.bytesProcessed,
                                  static_cast<int>(std::min(data.size() - ret.bytesProcessed, kMaxSendSize)), flags);
#endif
    if (nbWritten == -1) {
      const int err = LastSystemError();
      if (err == error::kInterrupted) {
        // Interrupted by signal, retry immediately
        continue;
      }
      if (err == error::kWouldBlock) {
        // Kernel send buffer full - caller should wait for writable event
        ret.want = TransportHint::WriteReady;
      } else {
        // Fatal error (error::kConnectionReset, error::kBrokenPipe, etc.)
        ret.want = TransportHint::Error;
      }
      break;
    }
    if (nbWritten == 0) [[unlikely]] {
      break;
    }

    ret.bytesProcessed += static_cast<std::size_t>(nbWritten);
  }
  return ret;
}

// IoVec: one buffer of a gather write, in the form of the system call. It holds at most kMaxIoVecSize bytes.
#ifdef AERONET_POSIX

using IoVec = iovec;  // NOLINT(misc-include-cleaner)

constexpr std::size_t kMaxIoVecSize = std::numeric_limits<std::size_t>::max();

inline IoVec MakeIoVec(std::string_view buffer) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
  return {const_cast<char*>(buffer.data()), buffer.size()};
}

inline std::size_t IoVecSize(const IoVec& ioVec) { return ioVec.iov_len; }

inline void RemovePrefix(IoVec& ioVec, std::size_t nbBytes) {
  ioVec.iov_base = static_cast<char*>(ioVec.iov_base) + nbBytes;
  ioVec.iov_len -= nbBytes;
}

// Returns the number of bytes written, or -1 on error.
inline int64_t SendIoVecs(NativeHandle fd, std::span<IoVec> ioVecs, int flags) {
  if (ioVecs.size() == 1) {
    // A single remaining buffer (for instance a WebSocket handler's contiguous output): send() is cheaper.
    return ::send(fd, ioVecs.front().iov_base, ioVecs.front().iov_len, flags);
  }
  msghdr msg{};
  msg.msg_iov = ioVecs.data();
  msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(ioVecs.size());
  return ::sendmsg(fd, &msg, flags);
}

#elifdef AERONET_WINDOWS

using IoVec = WSABUF;

constexpr std::size_t kMaxIoVecSize = std::numeric_limits<ULONG>::max();

inline IoVec MakeIoVec(std::string_view buffer) {
  return {static_cast<ULONG>(buffer.size()), const_cast<char*>(buffer.data())};
}

inline std::size_t IoVecSize(const IoVec& ioVec) { return ioVec.len; }

inline void RemovePrefix(IoVec& ioVec, std::size_t nbBytes) {
  ioVec.buf += nbBytes;
  ioVec.len -= static_cast<ULONG>(nbBytes);
}

// Writes the first kMaxSendSize bytes of 'ioVecs' (not empty). Returns the number of bytes written, or -1 on error.
inline int64_t SendIoVecs(NativeHandle fd, std::span<IoVec> ioVecs, [[maybe_unused]] int flags) {
  std::size_t nbBytes = 0;
  std::size_t nbIoVecs = 0;
  do {
    nbBytes += ioVecs[nbIoVecs].len;
    ++nbIoVecs;
  } while (nbIoVecs < ioVecs.size() && nbBytes < kMaxSendSize);
  // The last buffer is cut during the call.
  ULONG& lastLen = ioVecs[nbIoVecs - 1].len;
  const ULONG nbCutBytes = nbBytes > kMaxSendSize ? static_cast<ULONG>(nbBytes - kMaxSendSize) : 0;
  lastLen -= nbCutBytes;
  DWORD bytesSent = 0;
  const int result = ::WSASend(fd, ioVecs.data(), static_cast<DWORD>(nbIoVecs), &bytesSent, 0, nullptr, nullptr);
  lastLen += nbCutBytes;
  return result == 0 ? static_cast<int64_t>(bytesSent) : -1;
}

#endif

// Sends 'ioVecs' in order until they are fully written or the socket would block / fails, adding to 'result'.
// Returns true when they are fully written.
bool SendAllIoVecs(NativeHandle fd, std::span<IoVec> ioVecs, int flags, TransportResult& result) {
  while (!ioVecs.empty()) {
    const int64_t nbWritten = SendIoVecs(fd, ioVecs, flags);
    if (nbWritten == -1) {
      const int err = LastSystemError();
      if (err == error::kInterrupted) {
        continue;
      }
      result.want = err == error::kWouldBlock ? TransportHint::WriteReady : TransportHint::Error;
      return false;
    }
    if (nbWritten == 0) [[unlikely]] {
      return false;
    }

    std::size_t remaining = static_cast<std::size_t>(nbWritten);
    result.bytesProcessed += remaining;
    while (!ioVecs.empty() && remaining >= IoVecSize(ioVecs.front())) {
      remaining -= IoVecSize(ioVecs.front());
      ioVecs = ioVecs.subspan(1);
    }
    if (!ioVecs.empty()) {
      RemovePrefix(ioVecs.front(), remaining);
    }
  }
  return true;
}

}  // namespace

TransportResult PlainTransport::read(char* buf, std::size_t len) {
#ifdef AERONET_POSIX
  const auto nbRead = ::recv(_fd, buf, len, 0);
#elifdef AERONET_WINDOWS
  // recv() takes an int length: a longer one (for instance a maxPerEventReadBytes above 2 GiB) is clamped, making a
  // partial read, instead of turning negative and failing the read.
  const auto nbRead = ::recv(_fd, buf, SaturateCast<int>(len), 0);
#endif
  TransportResult ret{static_cast<std::size_t>(nbRead), TransportHint::None};
  if (nbRead == -1) {
    ret.bytesProcessed = 0;

    const int err = LastSystemError();
    if (err == error::kInterrupted || err == error::kWouldBlock) {
      ret.want = TransportHint::ReadReady;
    } else {
      ret.want = TransportHint::Error;
    }
  }
  return ret;
}

TransportResult SocketTransportState::socketWrite(std::string_view data) const { return SendAll(_fd, data); }

TransportResult SocketTransportState::socketWrite(std::string_view firstBuf, std::string_view secondBuf) {
  // A single buffer is the common case (head and small body stored contiguously): send() is cheaper than sendmsg().
  if (secondBuf.empty()) {
    return SendAll(_fd, firstBuf);
  }
  const std::string_view buffers[]{firstBuf, secondBuf};
  return socketWrite(std::span<const std::string_view>(buffers));
}

TransportResult SocketTransportState::socketWrite(std::span<const std::string_view> buffers, bool moreFollows) const {
  static constexpr std::size_t kMaxGatherBuffers = 64;

  IoVec ioVecs[kMaxGatherBuffers];
  TransportResult result;
  std::size_t bufIdx = 0;  // next buffer to consider
  const int flags = moreFollows ? kSendMoreFlags : kSendFlags;

  // The kernel copies the buffers, released right after the write (see PlainTransport::writeZerocopy() otherwise).
  while (bufIdx < buffers.size()) {
    // Build a batch of at most kMaxGatherBuffers non empty buffers.
    std::size_t nbIoVecs = 0;
    for (; bufIdx < buffers.size() && nbIoVecs < kMaxGatherBuffers; ++bufIdx) {
      const std::string_view buffer = buffers[bufIdx];
      if (buffer.empty()) {
        continue;
      }
      if constexpr (kMaxIoVecSize < std::numeric_limits<std::size_t>::max()) {
        if (buffer.size() > kMaxIoVecSize) [[unlikely]] {
          // This buffer is sent on its own, after the buffers of the batch built so far.
          if (nbIoVecs != 0) {
            break;  // keeps bufIdx on this buffer, for the next batch
          }
          const TransportResult bufferResult = SendAll(_fd, buffer, flags);
          result.bytesProcessed += bufferResult.bytesProcessed;
          if (bufferResult.bytesProcessed != buffer.size()) {
            result.want = bufferResult.want;
            return result;
          }
          continue;
        }
      }
      ioVecs[nbIoVecs++] = MakeIoVec(buffer);
    }

    if (!SendAllIoVecs(_fd, std::span<IoVec>(ioVecs, nbIoVecs), flags, result)) {
      break;  // the next batches cannot be sent before the rest of this one
    }
  }

  return result;
}

TransportResult SocketTransportState::socketSendFile(const File& file, std::size_t& offset, std::size_t count) const {
#ifdef AERONET_LINUX
  // sendfile() has no MSG_NOSIGNAL. No system call if the thread already has a blocker, as the event loops.
  const SigpipeBlocker sigpipeBlocker;
#endif
  TransportResult ret{0, TransportHint::None};
  for (;;) {
    // Sendfile advances `offset` by the number of bytes sent (0 on error / would-block).
    const int64_t nbSent = Sendfile(_fd, static_cast<int>(file.fd()), offset, count);
    if (nbSent > 0) {
      ret.bytesProcessed = static_cast<std::size_t>(nbSent);
      break;
    }
    if (nbSent == 0) {
      // sendfile() returns 0 at end-of-input: the file was truncated below the region we promised to send
      // (its length was validated against the file size when the payload was set). The declared
      // Content-Length can no longer be honored, so surface a fatal error rather than spin.
      ret.want = TransportHint::Error;
      break;
    }
    const int err = LastSystemError();
    if (err == error::kInterrupted) {
      continue;  // interrupted before any byte was sent: retry immediately
    }
    // Kernel send buffer full => wait for writable; anything else is fatal (peer reset, broken pipe, ...).
    ret.want = (err == error::kWouldBlock) ? TransportHint::WriteReady : TransportHint::Error;
    break;
  }
  return ret;
}

TransportKind Transport::kind() const noexcept {
  if (_storage.index() == kEmptyIndex) {
    return TransportKind::Empty;
  }
  if (_storage.index() == kPlainIndex) {
    return TransportKind::Plain;
  }
  return operations().kind;
}

}  // namespace aeronet
