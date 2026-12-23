#include "aeronet/base-fd.hpp"

#include <cstdint>

#include "aeronet/log.hpp"
#include "aeronet/system-error-message.hpp"
#include "aeronet/system-error.hpp"

#ifdef AERONET_POSIX
#include <unistd.h>
#endif
#ifdef AERONET_WINDOWS
#include <io.h>
#endif

namespace aeronet {

BaseFd& BaseFd::operator=(BaseFd&& other) noexcept {
  if (this != &other) [[likely]] {
    close();
    _fd = other.release();
#ifdef AERONET_MACOS
    _owns = other._owns;
#endif
#ifdef AERONET_WINDOWS
    _kind = other._kind;
#endif
  }
  return *this;
}

void BaseFd::close() noexcept {
  if (_fd == kClosedFd) {
    return;
  }
#ifdef AERONET_MACOS
  if (!_owns) {
    // Non-owning (borrowed) fd - do not close, just forget.
    log::debug("fd # {} released (borrowed, not closed)", static_cast<intptr_t>(_fd));
    _fd = kClosedFd;
    return;
  }
#endif
#ifdef AERONET_WINDOWS
  switch (_kind) {
    case HandleKind::CrtFd:
      if (::_close(static_cast<int>(_fd)) != 0) {
        log::error("_close crt fd {} failed: error {}: {}", static_cast<int>(_fd), errno, SystemErrorMessage(errno));
      }
      break;
    case HandleKind::Win32Handle:
      // Win32 kernel objects (Event, WaitableTimer) must use CloseHandle.
      if (::CloseHandle(reinterpret_cast<HANDLE>(_fd)) == 0) {
        log::error("CloseHandle {} failed: error {}", static_cast<uintptr_t>(_fd), ::GetLastError());
      }
      break;
    case HandleKind::Socket:
      if (::closesocket(_fd) != 0) {
        log::error("closesocket handle {} failed: error {}", static_cast<uintptr_t>(_fd), LastSystemError());
      }
      break;
  }
#else
  // Never retried, not even after EINTR: Linux and macOS release the fd before reporting an error, so that a second
  // close() could close the fd that another thread just opened with the same number.
  if (::close(_fd) != 0) {
    const int err = LastSystemError();
    log::error("close fd # {} failed: error {}: {}", _fd, err, SystemErrorMessage(err));
  }
#endif
  log::debug("fd # {} closed", static_cast<intptr_t>(_fd));
  _fd = kClosedFd;
}

}  // namespace aeronet
