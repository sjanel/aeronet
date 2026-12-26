#include "aeronet/socket.hpp"

#include "aeronet/system-error-message.hpp"
#include "aeronet/system-error.hpp"

#ifdef AERONET_WINDOWS
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <cstdint>
#include <stdexcept>

#include "aeronet/base-fd.hpp"
#include "aeronet/errno-throw.hpp"
#include "aeronet/log.hpp"
#include "aeronet/socket-ops.hpp"

namespace aeronet {

namespace {

BaseFd CreateSocket(Socket::Type type, int protocol) {
  switch (type) {
    case Socket::Type::Stream: {
#ifdef AERONET_WINDOWS
      EnsureWinsockInitialized();
#endif
      BaseFd sock(::socket(AF_INET, SOCK_STREAM, protocol));
      if (sock) {
        // Orthogonal to the blocking mode: without it, writing to a peer that already closed the connection raises on
        // macOS an unblockable SIGPIPE that kills the process, instead of send() returning EPIPE.
        SetNoSigPipe(sock.fd());
      }
      return sock;
    }
    case Socket::Type::StreamNonBlock:
      return CreateNonBlockingSocket(AF_INET, SOCK_STREAM, protocol);
    default:
      throw std::invalid_argument("Invalid Socket::Type");
  }
}

}  // namespace

Socket::Socket(Type type, int protocol) : _baseFd(CreateSocket(type, protocol)) {
  if (!_baseFd) {
    ThrowSystemError("Unable to create a new socket");
  }
  log::debug("Socket fd # {} opened", static_cast<intptr_t>(_baseFd.fd()));
}

[[nodiscard]] bool Socket::tryBind([[maybe_unused]] bool reusePort, uint16_t port) const {
  const auto fd = _baseFd.fd();

  static constexpr int enable = 1;
#ifdef AERONET_WINDOWS
  const char* optPtr = reinterpret_cast<const char*>(&enable);
#else
  const int* optPtr = &enable;
#endif

  // NOLINTNEXTLINE(misc-include-cleaner) sys/socket.h is the correct header for SOL_SOCKET and SO_REUSEADDR
  if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, optPtr, sizeof(enable)) == -1) {
    ThrowSystemError("setsockopt(SO_REUSEADDR) failed");
  }
  // SO_REUSEPORT not available on Windows
#ifdef AERONET_POSIX
  // SO_REUSEPORT: kernel load-balancing across listeners (Linux 3.9+, macOS 12+).
  // NOLINTNEXTLINE(misc-include-cleaner) sys/socket.h is the correct header for SOL_SOCKET and SO_REUSEPORT
  if (reusePort && ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, optPtr, sizeof(enable)) == -1) {
    ThrowSystemError("setsockopt(SO_REUSEPORT) failed");
  }
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == -1) {
    const int err = LastSystemError();
    log::warn("Socket fd # {} bind to port {} failed: {}", fd, port, SystemErrorMessage(err));
    SetLastSystemError(err);  // logging may have changed it
    return false;
  }
  return true;
}

void Socket::bindAndListen(bool reusePort, uint16_t& port) {
  const auto fd = _baseFd.fd();

  if (!tryBind(reusePort, port)) {
    ThrowSystemError("bind failed");
  }
  if (::listen(fd, SOMAXCONN) == -1) {
    ThrowSystemError("listen failed");
  }
  if (port == 0) {
    sockaddr_in actual{};
    socklen_t alen = sizeof(actual);  // NOLINT(misc-include-cleaner)
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&actual), &alen) == -1) {
      ThrowSystemError("getsockname failed");
    }
    port = ntohs(actual.sin_port);
  }
}

}  // namespace aeronet
