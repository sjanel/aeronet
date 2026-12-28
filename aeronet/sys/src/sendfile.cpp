#include "aeronet/sendfile.hpp"

#include <cstddef>
#include <cstdint>

#ifdef AERONET_LINUX
#include <sys/sendfile.h>
#include <sys/types.h>
#elifdef AERONET_MACOS
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>

#include <cassert>
#elifdef AERONET_WINDOWS
#include <winsock2.h>

#include <algorithm>
#include <memory>
#include <new>

#include "aeronet/socket-ops.hpp"
#endif

#include "aeronet/native-handle.hpp"

namespace aeronet {

int64_t Sendfile(NativeHandle outFd, int fileFd, std::size_t& offset, std::size_t count) {
#ifdef AERONET_LINUX
  static_assert(sizeof(ssize_t) <= sizeof(int64_t), "ssize_t must fit in int64_t");
  off_t off = static_cast<off_t>(offset);
  const ssize_t result = ::sendfile(outFd, fileFd, &off, count);
  if (result > 0) {
    offset = static_cast<std::size_t>(off);
  }
  return static_cast<int64_t>(result);
#elifdef AERONET_MACOS
  auto len = static_cast<off_t>(count);

  const int rc = ::sendfile(fileFd, outFd, static_cast<off_t>(offset), &len, nullptr, 0);

  if (len > 0) {
    offset += static_cast<std::size_t>(len);
    return static_cast<int64_t>(len);
  }

  return (rc == 0) ? 0 : -1;
#elifdef AERONET_WINDOWS
  // Not TransmitFile: even on a non-blocking socket, it only completes once the peer read enough of the file. Waiting
  // for it blocked the event loop, hence all its connections, for as long as a client did not read. Reading the file,
  // then sending it as far as the socket takes it, never waits for the peer, and is not slower.
  static thread_local std::unique_ptr<char[]> buffer;
  if (!buffer) {
    buffer.reset(new (std::nothrow) char[kMaxSendSize]);
    if (!buffer) [[unlikely]] {
      ::WSASetLastError(WSAENOBUFS);
      return -1;
    }
  }
  const int64_t nbRead = ReadOffset(fileFd, buffer.get(), std::min(count, kMaxSendSize), offset);
  if (nbRead <= 0) {
    // The end of the file, which is an error for ReadFile, is not one for sendfile().
    return nbRead == -1 && ::GetLastError() != ERROR_HANDLE_EOF ? -1 : 0;
  }
  // The bytes that the socket does not take are read again by the next call.
  const int nbSent = ::send(outFd, buffer.get(), static_cast<int>(nbRead), 0);
  if (nbSent > 0) {
    offset += static_cast<std::size_t>(nbSent);
  }
  return nbSent;
#endif
}

}  // namespace aeronet
