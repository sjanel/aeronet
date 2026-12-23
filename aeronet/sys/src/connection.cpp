
#include "aeronet/connection.hpp"

#ifdef AERONET_WINDOWS
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <cstdint>
#include <string_view>
#include <utility>

#include "aeronet/base-fd.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/socket.hpp"
#include "aeronet/system-error-message.hpp"
#include "aeronet/system-error.hpp"

namespace aeronet {

namespace {
NativeHandle ComputeConnectionFd(NativeHandle socketFd, sockaddr_storage& peerAddress) {
  socklen_t in_len = sizeof(peerAddress);  // NOLINT(misc-include-cleaner)

  peerAddress = {};

#ifdef AERONET_LINUX
  const NativeHandle fd =
      ::accept4(socketFd, reinterpret_cast<sockaddr*>(&peerAddress), &in_len, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
  const NativeHandle fd = ::accept(socketFd, reinterpret_cast<sockaddr*>(&peerAddress), &in_len);
#endif

  if (fd == kInvalidHandle) [[unlikely]] {
    const auto savedErr = LastSystemError();
    if (savedErr == error::kWouldBlock) {
      log::trace("Connection accept would block: {} - this is expected if no pending connections",
                 SystemErrorMessage(savedErr));
    } else {
      log::error("Connection accept failed for socket fd # {}: {}", static_cast<intptr_t>(socketFd),
                 SystemErrorMessage(savedErr));
    }
    return kInvalidHandle;
  }

#ifndef AERONET_LINUX
  // Only Linux has accept4(), which sets the options of the socket atomically.
  if (!SetNonBlockingSocketOptions(fd)) [[unlikely]] {
    // Not a warning: macOS refuses SO_NOSIGPIPE on a connection that its peer already reset.
    log::debug("Unable to set the options of connection fd # {}: {}", static_cast<intptr_t>(fd),
               SystemErrorMessage(LastSystemError()));
  }
#endif

  if (log::get_level() <= log::level::debug) {
    char peerAddressBuffer[kFormattedAddressCapacity];
    const auto peerAddressLength =
        FormatAddress(peerAddress, peerAddressBuffer, static_cast<uint8_t>(sizeof(peerAddressBuffer)));
    log::debug("Connection fd # {} opened (peer={})", static_cast<intptr_t>(fd),
               std::string_view(peerAddressBuffer, peerAddressLength));
  }
  return fd;
}

}  // namespace

Connection::Connection(const Socket& socket, sockaddr_storage& peerAddress)
    : _baseFd(ComputeConnectionFd(socket.fd(), peerAddress)) {}

Connection::Connection(BaseFd&& bd) noexcept : _baseFd(std::move(bd)) {}

}  // namespace aeronet
