#include "aeronet/unix-socket.hpp"

#ifdef AERONET_WINDOWS
// Unix domain sockets are not supported on Windows in this implementation.
#include <stdexcept>

namespace aeronet {

UnixSocket::UnixSocket(Type /*type*/) { throw std::runtime_error("Unix sockets are not supported on Windows"); }

int UnixSocket::connect(std::string_view /*path*/) noexcept { return -1; }

int64_t UnixSocket::send(const void* /*data*/, std::size_t /*len*/) noexcept { return -1; }

}  // namespace aeronet

#else  // POSIX

#include <sys/socket.h>
#include <sys/un.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>

#include "aeronet/errno-throw.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/socket-ops.hpp"

namespace aeronet {

namespace {
constexpr int ToNativeType(UnixSocket::Type type) {
  switch (type) {
    case UnixSocket::Type::Datagram:
      return SOCK_DGRAM;
    case UnixSocket::Type::Stream:
      return SOCK_STREAM;
    default:
      throw std::invalid_argument("Invalid UnixSocket::Type");
  }
}
}  // namespace

UnixSocket::UnixSocket(Type type) : _baseFd(CreateNonBlockingSocket(AF_UNIX, ToNativeType(type), 0)) {
  if (!_baseFd) {
    ThrowSystemError("UnixSocket: socket creation failed");
  }
}

int UnixSocket::connect(std::string_view path) noexcept {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  Copy(path, addr.sun_path);
  // NOLINTNEXTLINE(misc-include-cleaner)
  const auto addrlen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
  return ::connect(_baseFd.fd(), reinterpret_cast<sockaddr*>(&addr), addrlen);
}

int64_t UnixSocket::send(const void* data, std::size_t len) noexcept {
#ifdef AERONET_LINUX
  return static_cast<int64_t>(::send(_baseFd.fd(), data, len, MSG_DONTWAIT | MSG_NOSIGNAL));
#elifdef AERONET_MACOS
  // macOS: MSG_DONTWAIT is supported, MSG_NOSIGNAL is not — use SO_NOSIGPIPE on the socket instead.
  return ::send(_baseFd.fd(), data, len, MSG_DONTWAIT);
#else
  return ::send(_baseFd.fd(), data, len, MSG_DONTWAIT);
#endif
}

}  // namespace aeronet

#endif  // AERONET_WINDOWS