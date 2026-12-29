#pragma once

#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/system-error.hpp"

namespace aeronet {

/// RAII guard that corks a TCP socket on construction and uncorks on destruction.
/// Corking coalesces small writes into full TCP segments, avoiding partial sends
/// when TCP_NODELAY is active. Linux-only (TCP_CORK); no-op on macOS and Windows.
/// The guard is a no-op when fd is kInvalidHandle.
/// A failure is only logged. Not corked, the data goes out in more segments; not uncorked, the kernel holds its last
/// partial segment for up to 200 ms.
class TcpCorkGuard {
 public:
  explicit TcpCorkGuard(NativeHandle fd) noexcept : _fd(fd) {
    if (_fd != kInvalidHandle) {
      setCork(true);
    }
  }

  /// Corks the socket from now on, unless it already is.
  void cork(NativeHandle fd) noexcept {
    if (_fd == kInvalidHandle) {
      _fd = fd;
      setCork(true);
    }
  }

  ~TcpCorkGuard() {
    if (_fd != kInvalidHandle) {
      setCork(false);
    }
  }

  TcpCorkGuard(const TcpCorkGuard&) = delete;
  TcpCorkGuard& operator=(const TcpCorkGuard&) = delete;
  TcpCorkGuard(TcpCorkGuard&&) = delete;
  TcpCorkGuard& operator=(TcpCorkGuard&&) = delete;

 private:
  void setCork(bool enable) const noexcept {
    if (!SetTcpCork(_fd, enable)) [[unlikely]] {
      log::error("setsockopt(TCP_CORK, {}) failed for fd # {} err={}", enable ? 1 : 0, _fd, LastSystemError());
    }
  }

  NativeHandle _fd;
};

}  // namespace aeronet
