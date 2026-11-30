#include "aeronet/test_echo_server.hpp"

#ifdef AERONET_POSIX
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#elifdef AERONET_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/errno-throw.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/tcp-connector.hpp"
#include "aeronet/test_util.hpp"

namespace aeronet::test {

namespace {

// How often the echo thread looks at its stop flag: the upper bound of the time spent destroying an EchoServer.
constexpr auto kStopCheckPeriod = std::chrono::milliseconds{10};

// The echo server gives up on a peer that neither sends nor takes any byte for this long.
constexpr auto kMaxIdle = std::chrono::seconds{3};

// Writes 'data' back to the peer of 'fd', whose send timeout is kStopCheckPeriod. Backpressure is not idleness: it
// gives up only once the peer took no byte for kMaxIdle, like the receive side, or when the server stops. A total
// budget (sendAll() gives 500 ms) would lose the tunnels of a test process that a loaded CI runner starves of CPU for a
// while.
bool EchoBack(NativeHandle fd, std::string_view data, const std::atomic<bool>& stopFlag) {
  auto idleDeadline = std::chrono::steady_clock::now() + kMaxIdle;
  while (!data.empty()) {
    const int64_t sent = SafeSend(fd, data.data(), data.size());
    if (sent > 0) {
      data.remove_prefix(static_cast<std::size_t>(sent));
      idleDeadline = std::chrono::steady_clock::now() + kMaxIdle;
      continue;
    }
    const int err = LastSystemError();
    // The send timeout elapsed (WSAETIMEDOUT on Windows), or the blocking send was interrupted.
    if (sent == -1 && (err == error::kWouldBlock || err == error::kTimedOut || err == error::kInterrupted)) {
      if (stopFlag.load(std::memory_order_acquire)) {
        return false;
      }
      if (std::chrono::steady_clock::now() >= idleDeadline) {
        log::error("Echo server peer took no byte for {} s", kMaxIdle.count());
        return false;
      }
      continue;
    }
    log::error("Echo server send failed with error {}", err);
    return false;
  }
  return true;
}

}  // namespace

EchoServer::EchoServer(BaseFd sock, uint16_t pt, std::shared_ptr<std::atomic<bool>> sf, std::thread thr)
    : listenSocket(std::move(sock)), port(pt), stopFlag(std::move(sf)), echoThread(std::move(thr)) {}

EchoServer::~EchoServer() {
  if (stopFlag) {
    stopFlag->store(true, std::memory_order_release);
  }
  // Do NOT close listenSocket here - the raw fd captured by the echo thread could be
  // reused by the OS after close, causing accept() on a wrong socket. The echo thread checks
  // the stop flag every kStopCheckPeriod. The listenSocket destructor runs after the thread
  // is joined, so the fd stays valid until then.
  if (echoThread.joinable()) {
    echoThread.join();
  }
}

namespace {

EchoServer StartEchoServer(int family) {
  // Bind to the loopback address of the family (127.0.0.1 or ::1), on an ephemeral port.
#ifdef AERONET_WINDOWS
  EnsureWinsockInitialized();
#endif
  BaseFd listenSock(::socket(family, SOCK_STREAM, 0));
  if (!listenSock) {
    ThrowSystemError("Error from ::socket");
  }
  sockaddr_storage addr{};
  socklen_t alen;  // NOLINT(misc-include-cleaner)
  if (family == AF_INET6) {
    auto& addr6 = reinterpret_cast<sockaddr_in6&>(addr);
    addr6.sin6_family = AF_INET6;
    addr6.sin6_addr = in6addr_loopback;
    alen = sizeof(sockaddr_in6);
  } else {
    auto& addr4 = reinterpret_cast<sockaddr_in&>(addr);
    addr4.sin_family = AF_INET;
    addr4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    alen = sizeof(sockaddr_in);
  }
  if (::bind(listenSock.fd(), reinterpret_cast<sockaddr*>(&addr), alen) != 0) {
    ThrowSystemError("Error from ::bind");
  }
  if (::listen(listenSock.fd(), 1) == -1) {
    ThrowSystemError("Error from ::listen");
  }
  if (::getsockname(listenSock.fd(), reinterpret_cast<sockaddr*>(&addr), &alen) != 0) {
    ThrowSystemError("Error from ::getsockname");
  }

  const uint16_t port = ntohs(family == AF_INET6 ? reinterpret_cast<const sockaddr_in6&>(addr).sin6_port
                                                 : reinterpret_cast<const sockaddr_in&>(addr).sin_port);

  // Set a timeout on the listening socket so accept() doesn't block indefinitely.
  // This allows the echo thread to check the stop flag periodically.
  setRecvTimeout(listenSock.fd(), kStopCheckPeriod);

  auto stopFlag = std::make_shared<std::atomic<bool>>(false);

  std::thread echoThread([fd = listenSock.fd(), stopFlag] {
    try {
      BaseFd clientFd;
      while (true) {
        if (stopFlag->load(std::memory_order_acquire)) {
          return;
        }

        bool readable = false;
#ifdef AERONET_WINDOWS
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(static_cast<SOCKET>(fd), &readSet);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>(std::chrono::microseconds{kStopCheckPeriod}.count());
        int ret = ::select(0, &readSet, nullptr, nullptr, &tv);
        if (ret > 0) {
          readable = true;
        } else if (ret == 0) {
          continue;
        } else {
          log::debug("Echo server select() error: {}", LastSystemError());
          return;
        }
#else
        struct pollfd pfd{};  // NOLINT(misc-include-cleaner)
        pfd.fd = fd;
        pfd.events = POLLIN;  // NOLINT(misc-include-cleaner)
        // NOLINTNEXTLINE(misc-include-cleaner)
        int ret = ::poll(&pfd, 1, static_cast<int>(kStopCheckPeriod.count()));
        if (ret > 0) {
          readable = true;
        } else if (ret == 0) {
          continue;
        } else {
          auto err = LastSystemError();
          if (err == error::kInterrupted) {
            continue;
          }
          if (err == EBADF || err == EINVAL) {
            return;
          }
          return;
        }
#endif

        if (!readable) {
          continue;
        }

        clientFd = BaseFd(::accept(fd, nullptr, nullptr));
        if (clientFd.fd() != kInvalidHandle) {
          break;
        }
        const auto err = LastSystemError();
        if (stopFlag->load(std::memory_order_acquire)) {
          return;
        }
#ifdef AERONET_POSIX
        // EBADF / EINVAL: socket was closed before accept (normal shutdown).
        if (err == EBADF || err == EINVAL) {
          return;
        }
#elifdef AERONET_WINDOWS
        // On Windows, closesocket() on the listen socket while accept() is blocked wakes
        // accept() with WSAEINTR (interrupted), WSAEINVAL (invalid socket), or WSAENOTSOCK
        // (socket already closed). Treat all of these as a clean server shutdown.
        if (err == WSAEINTR || err == WSAEINVAL || err == WSAENOTSOCK) {
          return;
        }
#endif
        // ECONNABORTED: connection was reset before accept
        // (can occur on macOS/Windows under load or during test teardown).
        if (err == error::kConnectionAborted || err == error::kWouldBlock || err == error::kTimedOut) {
          continue;
        }
        return;  // unexpected error — exit gracefully instead of throwing
      }
      // macOS: a send to a peer that closed (the tunnel under test) must fail with EPIPE, not kill the test process.
      SetNoSigPipe(clientFd.fd());
      // Break out after a bounded idle period with no traffic, looking at the stop flag meanwhile.
      setRecvTimeout(clientFd.fd(), kStopCheckPeriod);
      setSendTimeout(clientFd.fd(), kStopCheckPeriod);
      auto idleDeadline = std::chrono::steady_clock::now() + kMaxIdle;
      char buf[16384];

      while (true) {
        const auto recvBytes = ::recv(clientFd.fd(), buf, static_cast<int>(sizeof(buf)), 0);
        if (recvBytes == -1) {
          const auto err = LastSystemError();
#ifdef AERONET_WINDOWS
          if (err == error::kTimedOut) {
            if (stopFlag->load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= idleDeadline) {
              break;
            }
            continue;
          }
          if (err == error::kConnectionReset || err == WSAENOTCONN) {
            break;
          }
#else
          if (err == error::kInterrupted) {
            continue;
          }
          if (err == error::kTimedOut || err == error::kWouldBlock) {
            if (stopFlag->load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= idleDeadline) {
              break;
            }
            continue;
          }
          if (err == error::kConnectionReset || err == ENOTCONN || err == EBADF) {
            break;
          }
#endif
          break;  // unexpected error — exit gracefully instead of throwing
        }
        if (recvBytes == 0) {
          break;
        }
        if (!EchoBack(clientFd.fd(), std::string_view(buf, static_cast<std::size_t>(recvBytes)), *stopFlag)) {
          break;
        }
        // The time spent waiting for the peer to take the echo is not idle time either.
        idleDeadline = std::chrono::steady_clock::now() + kMaxIdle;
      }
    } catch (const std::exception& ex) {
      log::error("Exception in echo server thread: {}", ex.what());
    }
  });

  return EchoServer{std::move(listenSock), port, stopFlag, std::move(echoThread)};
}

}  // namespace

EchoServer startEchoServer() { return StartEchoServer(AF_INET); }

EchoServer startLocalhostEchoServer() {
  char host[] = "localhost";
  const AddrInfoPtr addresses = ResolveTCP(std::span<char>(host, sizeof(host) - 1U), 0);
  return StartEchoServer(addresses ? addresses->ai_family : AF_INET);
}

}  // namespace aeronet::test