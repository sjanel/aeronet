#include "aeronet/socket-ops.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>
#include <thread>

#define AERONET_WANT_SOCKET_OVERRIDES

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/close-native-handle.hpp"
#include "aeronet/event.hpp"
#include "aeronet/log-capture.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/tcp-cork-guard.hpp"

#ifdef AERONET_POSIX
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace aeronet {

namespace {

// Helper to create a real socket for testing
class SocketOpsTest : public ::testing::Test {
 protected:
  static NativeHandle CreateTestSocket() {
    const auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_GE(fd, 0) << "Failed to create test socket";
    return fd;
  }

  static void CloseSocket(NativeHandle fd) {
    if (fd >= 0) {
      CloseNativeHandle(fd);
    }
  }
};

sockaddr_storage MakeIpv4Address(uint32_t address) {
  sockaddr_storage addr{};
  auto* in = reinterpret_cast<sockaddr_in*>(&addr);
  addr.ss_family = AF_INET;
  in->sin_addr.s_addr = htonl(address);
  return addr;
}

sockaddr_storage MakeIpv6LoopbackAddress() {
  sockaddr_storage addr{};
  auto* in6 = reinterpret_cast<sockaddr_in6*>(&addr);
  addr.ss_family = AF_INET6;
  in6->sin6_addr = in6addr_loopback;
  return addr;
}

}  // namespace

TEST_F(SocketOpsTest, SetNonBlockingSucceeds) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  EXPECT_TRUE(SetNonBlocking(fd));
  CloseSocket(fd);
}

TEST_F(SocketOpsTest, SetNonBlockingFailsOnBadFd) { EXPECT_FALSE(SetNonBlocking(-1)); }

TEST_F(SocketOpsTest, SetCloseOnExecSucceeds) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  EXPECT_TRUE(SetCloseOnExec(fd));
  CloseSocket(fd);
}

TEST_F(SocketOpsTest, SetNoSigPipeSucceeds) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  EXPECT_TRUE(SetNoSigPipe(fd));
  CloseSocket(fd);
}

#ifdef AERONET_POSIX

TEST_F(SocketOpsTest, CreateNonBlockingSocketSetsItsOptions) {
  for (const int family : {AF_INET, AF_INET6, AF_UNIX}) {
    for (const int type : {SOCK_STREAM, SOCK_DGRAM}) {
      const BaseFd sock = CreateNonBlockingSocket(family, type, 0);
      ASSERT_TRUE(sock) << family << ' ' << type;
      EXPECT_TRUE(::fcntl(sock.fd(), F_GETFL, 0) & O_NONBLOCK);  // NOLINT(bugprone-signed-bitwise)
      EXPECT_TRUE(::fcntl(sock.fd(), F_GETFD, 0) & FD_CLOEXEC);  // NOLINT(bugprone-signed-bitwise)
      int actualType = 0;
      socklen_t len = sizeof(actualType);
      // NOLINTNEXTLINE(misc-include-cleaner)
      ASSERT_EQ(::getsockopt(sock.fd(), SOL_SOCKET, SO_TYPE, &actualType, &len), 0);
      EXPECT_EQ(actualType, type);
    }
  }
}

TEST_F(SocketOpsTest, CreateNonBlockingSocketReportsTheError) {
  errno = 0;
  EXPECT_FALSE(CreateNonBlockingSocket(-1, SOCK_STREAM, 0));
  EXPECT_EQ(LastSystemError(), EAFNOSUPPORT);
}

TEST_F(SocketOpsTest, SetNonBlockingSocketOptions) {
  const BaseFd sock(CreateTestSocket());
  ASSERT_TRUE(sock);
  EXPECT_FALSE(::fcntl(sock.fd(), F_GETFL, 0) & O_NONBLOCK);  // NOLINT(bugprone-signed-bitwise)
  EXPECT_FALSE(::fcntl(sock.fd(), F_GETFD, 0) & FD_CLOEXEC);  // NOLINT(bugprone-signed-bitwise)
  EXPECT_TRUE(SetNonBlockingSocketOptions(sock.fd()));
  EXPECT_TRUE(::fcntl(sock.fd(), F_GETFL, 0) & O_NONBLOCK);  // NOLINT(bugprone-signed-bitwise)
  EXPECT_TRUE(::fcntl(sock.fd(), F_GETFD, 0) & FD_CLOEXEC);  // NOLINT(bugprone-signed-bitwise)

  EXPECT_FALSE(SetNonBlockingSocketOptions(-1));
  EXPECT_EQ(LastSystemError(), EBADF);
}

TEST_F(SocketOpsTest, SetPipeNonBlockingCloExec) {
  NativeHandle fds[2];
  ASSERT_EQ(0, ::pipe(fds));
  SetPipeNonBlockingCloExec(fds[0], fds[1]);

  // Verify that both ends of the pipe are non-blocking and close-on-exec
  const auto flags0 = ::fcntl(fds[0], F_GETFL, 0);
  const auto flags1 = ::fcntl(fds[1], F_GETFL, 0);
  EXPECT_NE(flags0, -1);
  EXPECT_NE(flags1, -1);
  EXPECT_TRUE(flags0 & O_NONBLOCK);                       // NOLINT(bugprone-signed-bitwise)
  EXPECT_TRUE(flags1 & O_NONBLOCK);                       // NOLINT(bugprone-signed-bitwise)
  EXPECT_TRUE(::fcntl(fds[0], F_GETFD, 0) & FD_CLOEXEC);  // NOLINT(bugprone-signed-bitwise)
  EXPECT_TRUE(::fcntl(fds[1], F_GETFD, 0) & FD_CLOEXEC);  // NOLINT(bugprone-signed-bitwise)

  CloseSocket(fds[0]);
  CloseSocket(fds[1]);
}

#endif

TEST_F(SocketOpsTest, SetLastSystemError) {
  SetLastSystemError(error::kInProgress);
  EXPECT_EQ(LastSystemError(), error::kInProgress);
}

TEST_F(SocketOpsTest, SetCloseOnExecFailsOnBadFd) { EXPECT_FALSE(SetCloseOnExec(-1)); }

TEST_F(SocketOpsTest, SetTcpNoDelaySucceeds) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  EXPECT_TRUE(SetTcpNoDelay(fd));
  CloseSocket(fd);
}

TEST_F(SocketOpsTest, SetTcpNoDelayFailsOnBadFd) { EXPECT_FALSE(SetTcpNoDelay(-1)); }

namespace {
int TcpNoDelayOf(NativeHandle fd) {
  int value = -1;
  socklen_t len = sizeof(value);
  EXPECT_EQ(::getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, &len), 0);
  return value;
}
}  // namespace

TEST_F(SocketOpsTest, SetTcpNoDelayCanBeCleared) {
  BaseFd fd(CreateTestSocket());
  ASSERT_TRUE(SetTcpNoDelay(fd.fd()));
  EXPECT_NE(TcpNoDelayOf(fd.fd()), 0);
  ASSERT_TRUE(SetTcpNoDelay(fd.fd(), false));
  EXPECT_EQ(TcpNoDelayOf(fd.fd()), 0);
}

// The server relies on it to set TCP_NODELAY once on its listener rather than on each accepted socket (Linux).
TEST_F(SocketOpsTest, AcceptedSocketsInheritTcpNoDelayOfTheListener) {
  BaseFd listener(CreateTestSocket());
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(listener.fd(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
  ASSERT_EQ(::listen(listener.fd(), 4), 0);
  socklen_t addrLen = sizeof(addr);
  ASSERT_EQ(::getsockname(listener.fd(), reinterpret_cast<sockaddr*>(&addr), &addrLen), 0);

  const auto acceptedTcpNoDelay = [&listener, &addr] {
    BaseFd client(CreateTestSocket());
    EXPECT_EQ(::connect(client.fd(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
    BaseFd accepted(::accept(listener.fd(), nullptr, nullptr));
    EXPECT_GE(accepted.fd(), 0);
    return TcpNoDelayOf(accepted.fd());
  };

  EXPECT_EQ(acceptedTcpNoDelay(), 0);
  ASSERT_TRUE(SetTcpNoDelay(listener.fd()));
  EXPECT_NE(acceptedTcpNoDelay(), 0);
  ASSERT_TRUE(SetTcpNoDelay(listener.fd(), false));
  EXPECT_EQ(acceptedTcpNoDelay(), 0);
}

#ifdef AERONET_POSIX
TEST_F(SocketOpsTest, SetAbortiveCloseSetsZeroLinger) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  EXPECT_TRUE(SetAbortiveClose(fd));
  linger lingerOpt{};
  socklen_t len = sizeof(lingerOpt);  // NOLINT(misc-include-cleaner)
  // NOLINTNEXTLINE(misc-include-cleaner) sys/socket.h is the correct header for SOL_SOCKET and SO_LINGER
  ASSERT_EQ(::getsockopt(fd, SOL_SOCKET, SO_LINGER, &lingerOpt, &len), 0);
  EXPECT_NE(lingerOpt.l_onoff, 0);
  EXPECT_EQ(lingerOpt.l_linger, 0);
  CloseSocket(fd);
}
#endif

TEST_F(SocketOpsTest, SetAbortiveCloseFailsOnBadFd) { EXPECT_FALSE(SetAbortiveClose(-1)); }

#ifdef AERONET_LINUX
TEST_F(SocketOpsTest, SendQueueBytesOfIdleSocketIsZero) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  EXPECT_EQ(SendQueueBytes(fd), 0);
  CloseSocket(fd);
}

TEST_F(SocketOpsTest, SendQueueBytesFailsOnBadFd) { EXPECT_EQ(SendQueueBytes(-1), -1); }
#endif

TEST_F(SocketOpsTest, ReceiveQueueBytesOfIdleSocketIsZero) {
  BaseFd fd(CreateTestSocket());
  EXPECT_EQ(ReceiveQueueBytes(fd.fd()), 0);
}

TEST_F(SocketOpsTest, ReceiveQueueBytesCountsTheBytesNotReadYet) {
  BaseFd listener(CreateTestSocket());
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(listener.fd(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
  ASSERT_EQ(::listen(listener.fd(), 1), 0);
  socklen_t addrLen = sizeof(addr);
  ASSERT_EQ(::getsockname(listener.fd(), reinterpret_cast<sockaddr*>(&addr), &addrLen), 0);
  BaseFd client(CreateTestSocket());
  ASSERT_EQ(::connect(client.fd(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
  BaseFd accepted(::accept(listener.fd(), nullptr, nullptr));
  ASSERT_GE(accepted.fd(), 0);
  EXPECT_EQ(ReceiveQueueBytes(accepted.fd()), 0);

  static constexpr std::string_view kData = "12345";
  ASSERT_EQ(SafeSend(client.fd(), kData.data(), kData.size()), static_cast<int64_t>(kData.size()));
  // Loopback delivery may be asynchronous.
  for (int attempt = 0; attempt < 1000 && ReceiveQueueBytes(accepted.fd()) == 0; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  EXPECT_EQ(ReceiveQueueBytes(accepted.fd()), static_cast<int64_t>(kData.size()));

  char received[kData.size()]{};
  ASSERT_EQ(::recv(accepted.fd(), received, std::size(received), 0), static_cast<ssize_t>(std::size(received)));
  EXPECT_EQ(ReceiveQueueBytes(accepted.fd()), 0);
}

TEST_F(SocketOpsTest, ReceiveQueueBytesFailsOnBadFd) { EXPECT_EQ(ReceiveQueueBytes(kInvalidHandle), -1); }

TEST_F(SocketOpsTest, GetSocketErrorReturnsZeroForGoodSocket) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  // A freshly created socket should not have an error
  int err = GetSocketError(fd);
  EXPECT_EQ(0, err);
  CloseSocket(fd);
}

TEST_F(SocketOpsTest, GetSocketErrorReturnsErrnoOnGetsockoptFailure) {
  // Use an invalid fd to cause getsockopt to fail and return errno
  test::PushSocketAction({-1, EBADF});                  // one socket() override, then fallback to real socket
  NativeHandle fd = ::socket(AF_INET, SOCK_STREAM, 0);  // uses overridden socket() which returns -1
  if (fd == -1) {
    // Override worked; now test GetSocketError with bad fd
    NativeHandle err = GetSocketError(-1);
    EXPECT_EQ(EBADF, err);  // Should return errno from failed getsockopt
  } else {
    CloseSocket(fd);
    GTEST_SKIP() << "Socket override did not trigger";
  }
}

TEST_F(SocketOpsTest, GetLocalAddressSucceeds) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  // Bind to any available port on loopback
  struct sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ASSERT_EQ(0, ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));

  sockaddr_storage retrieved;
  EXPECT_TRUE(GetLocalAddress(fd, retrieved));
  EXPECT_EQ(AF_INET, retrieved.ss_family);
  CloseSocket(fd);
}

TEST_F(SocketOpsTest, GetLocalAddressFailsOnBadFd) {
  sockaddr_storage addr;
  EXPECT_FALSE(GetLocalAddress(-1, addr));
}

TEST_F(SocketOpsTest, GetPeerAddressFailsOnUnconnectedSocket) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  // Socket not connected; getpeername should fail
  sockaddr_storage addr;
  EXPECT_FALSE(GetPeerAddress(fd, addr));
  CloseSocket(fd);
}

TEST_F(SocketOpsTest, GetPeerAddressFailsOnBadFd) {
  sockaddr_storage addr;
  EXPECT_FALSE(GetPeerAddress(-1, addr));
}

TEST_F(SocketOpsTest, IsLoopbackDetectsIPv4Loopback) {
  sockaddr_storage addr;
  std::memset(&addr, 0, sizeof(addr));
  auto* in = reinterpret_cast<sockaddr_in*>(&addr);
  addr.ss_family = AF_INET;
  in->sin_addr.s_addr = htonl(0x7F000001U);  // 127.0.0.1
  EXPECT_TRUE(IsLoopback(addr));
}

TEST_F(SocketOpsTest, IsLoopbackDetectsIPv4LoopbackRange) {
  sockaddr_storage addr{};
  auto* in = reinterpret_cast<sockaddr_in*>(&addr);
  addr.ss_family = AF_INET;
  in->sin_addr.s_addr = htonl(0x7FFFFFFFU);  // 127.255.255.255
  EXPECT_TRUE(IsLoopback(addr));
}

TEST_F(SocketOpsTest, IsLoopbackRejectsNonLoopbackIPv4) {
  sockaddr_storage addr{};
  auto* in = reinterpret_cast<sockaddr_in*>(&addr);
  addr.ss_family = AF_INET;
  in->sin_addr.s_addr = htonl(0x08080808U);  // 8.8.8.8
  EXPECT_FALSE(IsLoopback(addr));
}

TEST_F(SocketOpsTest, IsLoopbackDetectsIPv6Loopback) {
  sockaddr_storage addr{};
  auto* in6 = reinterpret_cast<sockaddr_in6*>(&addr);
  addr.ss_family = AF_INET6;
  in6->sin6_addr = in6addr_loopback;  // ::1
  EXPECT_TRUE(IsLoopback(addr));
}

TEST_F(SocketOpsTest, IsLoopbackRejectsNonLoopbackIPv6) {
  sockaddr_storage addr{};
  auto* in6 = reinterpret_cast<sockaddr_in6*>(&addr);
  addr.ss_family = AF_INET6;
  // Use a non-loopback IPv6 address (all zeros is not loopback)
  std::memset(&in6->sin6_addr, 0, sizeof(in6->sin6_addr));
  in6->sin6_addr.s6_addr[0] = 0x20;  // 2000::
  EXPECT_FALSE(IsLoopback(addr));
}

TEST_F(SocketOpsTest, IsLoopbackRejectsUnsupportedAddressFamily) {
  sockaddr_storage addr{};
  addr.ss_family = AF_UNIX;
  EXPECT_FALSE(IsLoopback(addr));
}

TEST_F(SocketOpsTest, FormatAddressFormatsIPv4Address) {
  const auto addr = MakeIpv4Address(0x7F000001U);
  char buffer[kFormattedAddressCapacity]{};

  const auto len = FormatAddress(addr, buffer, std::size(buffer));
  std::string_view addrStr{buffer, len};

  EXPECT_EQ(9U, len);
  EXPECT_EQ(std::string_view{"127.0.0.1"}, addrStr);
}

TEST_F(SocketOpsTest, FormatAddressFormatsIPv6Address) {
  const auto addr = MakeIpv6LoopbackAddress();
  char buffer[kFormattedAddressCapacity]{};

  const auto len = FormatAddress(addr, buffer, std::size(buffer));
  std::string_view addrStr{buffer, len};

  EXPECT_EQ(3U, len);
  EXPECT_EQ(std::string_view{"::1"}, addrStr);
}

TEST_F(SocketOpsTest, FormatAddressReturnsDashForUnsupportedFamily) {
  sockaddr_storage addr{};
  addr.ss_family = AF_UNIX;
  char buffer[kFormattedAddressCapacity]{};

  const auto len = FormatAddress(addr, buffer, std::size(buffer));
  std::string_view addrStr{buffer, len};

  EXPECT_EQ(1U, len);
  EXPECT_EQ(std::string_view{"-"}, addrStr);
}

TEST_F(SocketOpsTest, FormatAddressReturnsDashWhenBufferTooSmall) {
  const auto addr = MakeIpv4Address(0x08080808U);
  char buffer[2]{};

  const auto len = FormatAddress(addr, buffer, std::size(buffer));
  std::string_view addrStr{buffer, len};

  EXPECT_EQ(1U, len);
  EXPECT_EQ(std::string_view{"-"}, addrStr);
}

TEST_F(SocketOpsTest, ParseAddressRoundTripsWithFormatAddress) {
  for (const std::string_view text :
       {"127.0.0.1", "0.0.0.0", "255.255.255.255", "::1", "::", "2001:db8::7", "::ffff:192.0.2.1"}) {
    sockaddr_storage addr{};
    ASSERT_TRUE(ParseAddress(text, addr)) << text;
    char buffer[kFormattedAddressCapacity]{};
    const auto len = FormatAddress(addr, buffer, std::size(buffer));
    EXPECT_EQ(std::string_view(buffer, len), text);
  }
  sockaddr_storage addr{};
  ASSERT_TRUE(ParseAddress("10.1.2.3", addr));
  EXPECT_EQ(addr.ss_family, AF_INET);
  EXPECT_EQ(ntohl(reinterpret_cast<const sockaddr_in&>(addr).sin_addr.s_addr), 0x0A010203U);
  ASSERT_TRUE(ParseAddress("fe80::1", addr));
  EXPECT_EQ(addr.ss_family, AF_INET6);
  EXPECT_EQ(reinterpret_cast<const sockaddr_in6&>(addr).sin6_addr.s6_addr[0], 0xFEU);
  // The longest text of an address.
  constexpr std::string_view kLongest = "ffff:ffff:ffff:ffff:ffff:ffff:255.255.255.254";
  static_assert(kLongest.size() + 1U == kFormattedAddressCapacity);
  ASSERT_TRUE(ParseAddress(kLongest, addr));
  EXPECT_EQ(reinterpret_cast<const sockaddr_in6&>(addr).sin6_addr.s6_addr[15], 0xFEU);
}

// Only the forms of inet_pton(): the dotted-decimal IPv4 addresses and the IPv6 ones, without brackets.
TEST_F(SocketOpsTest, ParseAddressRejectsOtherTexts) {
  for (const std::string_view text : std::initializer_list<std::string_view>{
           "",
           "localhost",
           "127.1",
           "0x7f.0.0.1",
           "2130706433",
           "127.0.0.1.",
           "256.0.0.1",
           "[::1]",
           "fe80::1%eth0",
           "1:2",
           std::string_view("127.0.0.1\0x", 11),
       }) {
    sockaddr_storage addr{};
    EXPECT_FALSE(ParseAddress(text, addr)) << text;
  }
  sockaddr_storage addr{};
  EXPECT_FALSE(ParseAddress(std::string(kFormattedAddressCapacity, '1'), addr));
}

TEST_F(SocketOpsTest, SafeSendSucceeds) {
  // Create a socket pair for IPC
  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd receiver(sockets[0]);
  BaseFd sender(sockets[1]);

  const char* data = "test";
  int64_t sent = SafeSend(sender.fd(), data, 4);
  // SafeSend should return the number of bytes sent, or -1 on error
  // socketpair creates connected sockets, so send should succeed
  EXPECT_GE(sent, 0);
  if (sent > 0) {
    EXPECT_EQ(4, sent);
  }
}

TEST_F(SocketOpsTest, SafeSendFailsOnBadFd) {
  const char* data = "test";
  int64_t sent = SafeSend(-1, data, 4);
  EXPECT_EQ(-1, sent);
}

TEST_F(SocketOpsTest, SafeSendStringViewOverload) {
  // Create a socket pair for IPC
  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd receiver(sockets[0]);
  BaseFd sender(sockets[1]);

  const std::string_view data = "hello";
  const int64_t sent = SafeSend(sender.fd(), data.data(), data.size());
  // SafeSend should return the number of bytes sent, or -1 on error
  // socketpair creates connected sockets, so send should succeed
  EXPECT_GE(sent, 0);
  if (sent > 0) {
    EXPECT_EQ(5, sent);
  }
}

TEST_F(SocketOpsTest, IsConnectionStaleReportsBadFdAsStale) { EXPECT_TRUE(IsConnectionStale(-1)); }

#ifdef AERONET_POSIX

TEST_F(SocketOpsTest, IsConnectionStaleFalseOnQuietConnectedSocket) {
  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd endA(sockets[0]);
  BaseFd endB(sockets[1]);
  // Connected, no pending data on either side => alive.
  EXPECT_FALSE(IsConnectionStale(endA.fd()));
}

TEST_F(SocketOpsTest, IsConnectionStaleTrueAfterPeerClose) {
  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd endA(sockets[0]);
  CloseNativeHandle(sockets[1]);  // peer closes => endA observes EOF
  EXPECT_TRUE(IsConnectionStale(endA.fd()));
}

TEST_F(SocketOpsTest, IsConnectionStaleTrueWithPendingData) {
  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd endA(sockets[0]);
  BaseFd endB(sockets[1]);
  const char byte = 'x';
  ASSERT_EQ(1, ::send(endB.fd(), &byte, 1, 0));
  // An idle keep-alive connection must be quiet: unexpected pending bytes (e.g. a TLS close_notify on
  // graceful close) mean "do not reuse". The data is only peeked (MSG_PEEK), never consumed.
  EXPECT_TRUE(IsConnectionStale(endA.fd()));
  char received = 0;
  EXPECT_EQ(1, ::recv(endA.fd(), &received, sizeof(received), 0));
  EXPECT_EQ(received, 'x');
}

TEST_F(SocketOpsTest, IsPeerClosedReportsBadFdAsClosed) { EXPECT_TRUE(IsPeerClosed(-1)); }

TEST_F(SocketOpsTest, IsPeerClosedFalseWhileConnected) {
  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd endA(sockets[0]);
  BaseFd endB(sockets[1]);
  EXPECT_FALSE(IsPeerClosed(endA.fd()));
  // Pending data is not a close, and is not consumed.
  const char byte = 'x';
  ASSERT_EQ(1, ::send(endB.fd(), &byte, 1, 0));
  EXPECT_FALSE(IsPeerClosed(endA.fd()));
  char received = 0;
  EXPECT_EQ(1, ::recv(endA.fd(), &received, sizeof(received), 0));
  EXPECT_EQ(received, 'x');
}

TEST_F(SocketOpsTest, IsPeerClosedTrueAfterPeerClose) {
  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd endA(sockets[0]);
  CloseNativeHandle(sockets[1]);
  EXPECT_TRUE(IsPeerClosed(endA.fd()));
}

TEST_F(SocketOpsTest, SetTcpCorkSucceedsOnValidSocket) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);
  // On Linux this sets TCP_CORK; on macOS/Windows it's a no-op returning true.
  EXPECT_TRUE(SetTcpCork(fd, true));
  EXPECT_TRUE(SetTcpCork(fd, false));
  CloseSocket(fd);
}

#ifdef AERONET_LINUX

TEST_F(SocketOpsTest, SetTcpCorkFailsOnBadFd) { EXPECT_FALSE(SetTcpCork(-1, true)); }

TEST_F(SocketOpsTest, SetTcpCorkVerifyKernelState) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);

  EXPECT_TRUE(SetTcpCork(fd, true));
  int val = 0;
  socklen_t len = sizeof(val);  // NOLINT(misc-include-cleaner)
  ASSERT_EQ(0, ::getsockopt(fd, IPPROTO_TCP, TCP_CORK, &val, &len));
  EXPECT_EQ(1, val);

  EXPECT_TRUE(SetTcpCork(fd, false));
  ASSERT_EQ(0, ::getsockopt(fd, IPPROTO_TCP, TCP_CORK, &val, &len));
  EXPECT_EQ(0, val);

  CloseSocket(fd);
}

TEST_F(SocketOpsTest, TcpCorkGuardCorksAndUncorks) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);

  {
    TcpCorkGuard guard(fd);
    int val = 0;
    socklen_t len = sizeof(val);  // NOLINT(misc-include-cleaner)
    ASSERT_EQ(0, ::getsockopt(fd, IPPROTO_TCP, TCP_CORK, &val, &len));
    EXPECT_EQ(1, val);
  }  // guard destroyed, socket should be uncorked

  int val = 0;
  socklen_t len = sizeof(val);  // NOLINT(misc-include-cleaner)
  ASSERT_EQ(0, ::getsockopt(fd, IPPROTO_TCP, TCP_CORK, &val, &len));
  EXPECT_EQ(0, val);

  CloseSocket(fd);
}

TEST_F(SocketOpsTest, TcpCorkGuardCorksOnceAskedTo) {
  NativeHandle fd = CreateTestSocket();
  ASSERT_GE(fd, 0);

  const auto isCorked = [fd] {
    int val = 0;
    socklen_t len = sizeof(val);  // NOLINT(misc-include-cleaner)
    EXPECT_EQ(0, ::getsockopt(fd, IPPROTO_TCP, TCP_CORK, &val, &len));
    return val != 0;
  };
  {
    TcpCorkGuard guard(kInvalidHandle);
    EXPECT_FALSE(isCorked());
    guard.cork(fd);
    guard.cork(fd);
    EXPECT_TRUE(isCorked());
  }
  EXPECT_FALSE(isCorked());

  CloseSocket(fd);
}

TEST_F(SocketOpsTest, IsConnectionStaleRetriesOnEintrThenQuiet) {
  test::g_recv_actions.reset();
  test::QueueResetGuard guard(test::g_recv_actions);

  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd endA(sockets[0]);
  BaseFd endB(sockets[1]);
  test::PushRecvAction(endA.fd(), {-1, EINTR});
  test::PushRecvAction(endA.fd(), {-1, EAGAIN});
  EXPECT_FALSE(IsConnectionStale(endA.fd()));
}

TEST_F(SocketOpsTest, IsConnectionStaleRetriesOnEintrThenDead) {
  test::g_recv_actions.reset();
  test::QueueResetGuard guard(test::g_recv_actions);

  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd endA(sockets[0]);
  BaseFd endB(sockets[1]);
  test::PushRecvAction(endA.fd(), {-1, EINTR});
  test::PushRecvAction(endA.fd(), {-1, EINTR});
  test::PushRecvAction(endA.fd(), {-1, ECONNRESET});
  EXPECT_TRUE(IsConnectionStale(endA.fd()));
}

TEST_F(SocketOpsTest, IsPeerClosedRetriesOnEintr) {
  test::g_recv_actions.reset();
  test::QueueResetGuard guard(test::g_recv_actions);

  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd endA(sockets[0]);
  BaseFd endB(sockets[1]);
  test::PushRecvAction(endA.fd(), {-1, EINTR});
  EXPECT_FALSE(IsPeerClosed(endA.fd()));
  test::PushRecvAction(endA.fd(), {-1, EINTR});
  test::PushRecvAction(endA.fd(), {-1, ECONNRESET});
  EXPECT_TRUE(IsPeerClosed(endA.fd()));
  EXPECT_EQ(test::g_recv_actions.size(endA.fd()), 0U);
}

#endif  // AERONET_LINUX

TEST_F(SocketOpsTest, PollSocketReportsTheReadyEvents) {
  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  BaseFd endA(sockets[0]);
  BaseFd endB(sockets[1]);
  const auto poll = [&endA](EventBmp interest, int timeoutMs) {
    return static_cast<EventBmp>(PollSocket(endA.fd(), interest, timeoutMs));
  };
  EXPECT_EQ(poll(EventIn, 0), 0U);
  EXPECT_EQ(poll(EventIn, 1), 0U);
  EXPECT_EQ(poll(EventOut, 1000), EventOut);
  EXPECT_EQ(poll(EventIn | EventOut, 1000), EventOut);
  ASSERT_EQ(SafeSend(endB.fd(), "x", 1), 1);
  EXPECT_EQ(poll(EventIn, 1000), EventIn);
  EXPECT_EQ(poll(EventIn | EventOut, 1000), EventIn | EventOut);
  // A hang-up is reported whatever the events waited for.
  endB.close();
  EXPECT_EQ(poll(EventOut, 1000) & EventHup, EventHup);
}

TEST_F(SocketOpsTest, PollSocketReportsAClosedDescriptorAsAnError) {
  const NativeHandle fd = CreateTestSocket();
  CloseSocket(fd);
  EXPECT_EQ(static_cast<EventBmp>(PollSocket(fd, EventIn, 1000)), EventErr);
}

TEST_F(SocketOpsTest, TcpCorkGuardNoOpOnInvalidHandle) {
  // Should not crash or fail
  TcpCorkGuard guard(kInvalidHandle);
}

#ifdef AERONET_LINUX
TEST_F(SocketOpsTest, TcpCorkGuardLogsItsFailures) {
  // Not a TCP socket.
  NativeHandle sockets[2];
  ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets));
  const BaseFd endA(sockets[0]);
  const BaseFd endB(sockets[1]);

  std::string logs;
  {
    test::LogCapture capture;
    {
      TcpCorkGuard guard(endA.fd());
    }
    logs = capture.take();
  }
  EXPECT_TRUE(logs.contains("setsockopt(TCP_CORK, 1) failed")) << logs;
  EXPECT_TRUE(logs.contains("setsockopt(TCP_CORK, 0) failed")) << logs;
}
#endif

#endif  // AERONET_POSIX

}  // namespace aeronet
