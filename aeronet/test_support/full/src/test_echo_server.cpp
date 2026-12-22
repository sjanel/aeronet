#include "aeronet/test_echo_server.hpp"

#ifdef AERONET_POSIX
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#elifdef AERONET_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <atomic>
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
#include "aeronet/event.hpp"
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

struct LoopbackListener {
  BaseFd socket;
  uint16_t port;
};

// Listens on an ephemeral port of the loopback address of 'family' (127.0.0.1 or ::1).
LoopbackListener ListenOnLoopback(int family) {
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

  // So that accept() does not block if the connection reported by PollSocket() is gone.
  setRecvTimeout(listenSock.fd(), kStopCheckPeriod);

  return {std::move(listenSock), port};
}

// Waits for the client of the echo server. Returns an invalid descriptor if the server stops or fails before it comes.
BaseFd AcceptClient(NativeHandle listenFd, const std::atomic<bool>& stopFlag) {
  while (!stopFlag.load(std::memory_order_acquire)) {
    if (PollSocket(listenFd, EventIn, kStopCheckPeriod) == 0) {
      continue;
    }
    BaseFd client(::accept(listenFd, nullptr, nullptr));
    if (client) {
      return client;
    }
    // A connection may be reset before it is accepted (seen on macOS and Windows under load): wait for another one.
    const int err = LastSystemError();
    if (err != error::kConnectionAborted && !IsTransientRecvError(err)) {
      log::error("Echo server accept failed with error {}", err);
      break;
    }
  }
  return BaseFd{};
}

// Sends back what the peer of 'fd' sends, until it closes the connection, stays idle for kMaxIdle or the server stops.
void Echo(NativeHandle fd, const std::atomic<bool>& stopFlag) {
  // macOS: a send to a peer that closed (the tunnel under test) must fail with EPIPE, not kill the test process.
  SetNoSigPipe(fd);
  // To look at the stop flag meanwhile.
  setRecvTimeout(fd, kStopCheckPeriod);
  setSendTimeout(fd, kStopCheckPeriod);
  auto idleDeadline = std::chrono::steady_clock::now() + kMaxIdle;
  char buf[16384];

  for (;;) {
    const auto recvBytes = ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
    if (recvBytes > 0) {
      if (!EchoBack(fd, std::string_view(buf, static_cast<std::size_t>(recvBytes)), stopFlag)) {
        return;
      }
      // The time spent waiting for the peer to take the echo is not idle time either.
      idleDeadline = std::chrono::steady_clock::now() + kMaxIdle;
      continue;
    }
    if (recvBytes == 0 || !IsTransientRecvError(LastSystemError())) {
      return;  // closed or reset by the peer
    }
    if (stopFlag.load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= idleDeadline) {
      return;
    }
  }
}

EchoServer StartEchoServer(int family) {
  LoopbackListener listener = ListenOnLoopback(family);
  auto stopFlag = std::make_shared<std::atomic<bool>>(false);

  std::thread echoThread([listenFd = listener.socket.fd(), stopFlag] {
    try {
      const BaseFd client = AcceptClient(listenFd, *stopFlag);
      if (client) {
        Echo(client.fd(), *stopFlag);
      }
    } catch (const std::exception& ex) {
      log::error("Exception in echo server thread: {}", ex.what());
    }
  });

  return EchoServer{std::move(listener.socket), listener.port, std::move(stopFlag), std::move(echoThread)};
}

}  // namespace

EchoServer startEchoServer() { return StartEchoServer(AF_INET); }

EchoServer startLocalhostEchoServer() {
  char host[] = "localhost";
  const AddrInfoPtr addresses = ResolveTCP(std::span<char>(host, sizeof(host) - 1U), 0);
  return StartEchoServer(addresses ? addresses->ai_family : AF_INET);
}

}  // namespace aeronet::test