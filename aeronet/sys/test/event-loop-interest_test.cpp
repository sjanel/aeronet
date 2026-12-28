// Portable (Linux, macOS, Windows) checks of the interest set semantics of EventLoop over a real TCP connection:
// mod() replaces the previous interest set, as epoll_ctl(EPOLL_CTL_MOD) does, on every backend. Also the end of the
// connection of a peer, the closed descriptors, the errors of a failed registration, and the poll of an empty set.

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include "aeronet/adaptive-poll-timeout.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection.hpp"
#include "aeronet/event-loop.hpp"
#include "aeronet/event.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/socket.hpp"
#include "aeronet/tcp-connector.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_POSIX
#include <sys/socket.h>
#elifdef AERONET_WINDOWS
#include <winsock2.h>
#endif

namespace aeronet {

namespace {

// Polls once (20 ms timeout) and returns the union of the events reported for 'fd', 0 when none.
EventBmp PollOnce(EventLoop& loop, NativeHandle fd) {
  EventBmp bmp = 0;
  const auto events = loop.poll();
  EXPECT_NE(events.data(), nullptr);
  for (const auto& event : events) {
    if (event.fd == fd) {
      bmp |= event.eventBmp;
    }
  }
  return bmp;
}

// Polls until an event is reported for 'fd' (bytes sent over loopback may not be readable immediately), up to 5 s.
EventBmp PollUntilEvent(EventLoop& loop, NativeHandle fd) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  EventBmp bmp = 0;
  while (bmp == 0 && std::chrono::steady_clock::now() < deadline) {
    bmp = PollOnce(loop, fd);
  }
  return bmp;
}

void SendByte(const Connection& cnx) {
  const char byte = 'x';
  ASSERT_EQ(SafeSend(cnx.fd(), &byte, 1), 1);
}

// A connected TCP loopback pair: the client side is watched by the event loop, the server side feeds it.
class EventLoopInterestTest : public ::testing::Test {
 protected:
  void SetUp() override {
    _listener.bindAndListen(false, _port);
    ASSERT_NO_FATAL_FAILURE(connectPair(_client, _server));
  }

  void connectPair(ConnectResult& client, Connection& server) {
    char host[] = "127.0.0.1";
    client = ConnectTCP(std::span<char>(host, sizeof(host) - 1U), _port);
    ASSERT_FALSE(client.failed());
    // Waits for the connection: a connect() still in progress is then completed.
    sockaddr_storage peerAddress{};
    server = Connection(_listener, peerAddress);
    ASSERT_TRUE(client.cnx && server);
  }

  [[nodiscard]] NativeHandle clientFd() const noexcept { return _client.cnx.fd(); }

  void sendByteToClient() { SendByte(_server); }

  EventLoop _loop{
      PollTimeoutPolicy{.baseTimeout = std::chrono::milliseconds{20}, .minFactor = 1.0F, .maxFactor = 1.0F}};
  Socket _listener{Socket::Type::Stream};
  uint16_t _port{0};
  ConnectResult _client;
  Connection _server;
};

}  // namespace

// A write interest absent from the new mask stops being reported, although the socket stays writable.
TEST_F(EventLoopInterestTest, ModDropsWriteInterest) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn | EventOut}));
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventOut);  // writable, nothing to read

  ASSERT_TRUE(_loop.mod(EventLoop::EventFd{clientFd(), EventIn}));
  EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);

  sendByteToClient();
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventIn);
}

// A read interest absent from the new mask stops being reported, although unread input is pending.
TEST_F(EventLoopInterestTest, ModDropsReadInterest) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
  sendByteToClient();
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventIn);

  ASSERT_TRUE(_loop.mod(EventLoop::EventFd{clientFd(), EventOut}));
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventOut);

  ASSERT_TRUE(_loop.mod(EventLoop::EventFd{clientFd(), EventIn}));
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventIn);  // the byte is still unread
}

// Without EventEt, a condition is reported by each poll as long as it holds.
TEST_F(EventLoopInterestTest, UnreadInputIsReportedAgain) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
  sendByteToClient();
  for (int round = 0; round < 3; ++round) {
    EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventIn) << round;
  }
  char byte;
  ASSERT_EQ(::recv(clientFd(), &byte, 1, 0), 1);
  EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);
}

// An interest added after a poll without event, which on Windows leaves a request in the kernel for the previous ones.
TEST_F(EventLoopInterestTest, ModAddsAnInterestAfterAnEmptyPoll) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
  EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);
  ASSERT_TRUE(_loop.mod(EventLoop::EventFd{clientFd(), EventIn | EventOut}));
  const auto events = _loop.poll();
  ASSERT_EQ(events.size(), 1U);  // by the first poll
  EXPECT_EQ(events.front().fd, clientFd());
  EXPECT_EQ(events.front().eventBmp, EventOut);
}

TEST_F(EventLoopInterestTest, PollWithoutWaitingReportsTheReadyDescriptors) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn | EventOut}));
  EXPECT_EQ(_loop.poll(false).size(), 1U);
  ASSERT_TRUE(_loop.mod(EventLoop::EventFd{clientFd(), EventIn}));
  EXPECT_TRUE(_loop.poll(false).empty());
}

TEST_F(EventLoopInterestTest, ReportsTheEndOfTheInputOfThePeer) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn | EventRdHup}));
  EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);
  ASSERT_TRUE(ShutdownWrite(_server.fd()));
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()) & (EventIn | EventRdHup), EventIn | EventRdHup);
}

// A reset is reported whatever the interest set.
TEST_F(EventLoopInterestTest, ReportsTheResetOfThePeer) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
  EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);
  ASSERT_TRUE(SetAbortiveClose(_server.fd()));
  _server.close();
  EXPECT_NE(PollUntilEvent(_loop, clientFd()) & EventHup, 0U);
}

// Each event carries its own descriptor, with more of them than the initial capacity of the loop, also once some were
// replaced by others.
TEST_F(EventLoopInterestTest, ReportsTheReadyDescriptorsAmongMany) {
  static constexpr uint32_t kNbPairs = 100;
  EventLoop loop(PollTimeoutPolicy{.baseTimeout = std::chrono::milliseconds{20}}, 4);
  vector<ConnectResult> clients(kNbPairs);
  vector<Connection> servers(kNbPairs);
  for (uint32_t round = 0; round < 3; ++round) {
    for (uint32_t pos = round; pos < kNbPairs; pos += round + 1U) {
      if (clients[pos].cnx) {
        loop.delBeforeClose(clients[pos].cnx.fd());
      }
      ASSERT_NO_FATAL_FAILURE(connectPair(clients[pos], servers[pos]));
      ASSERT_TRUE(loop.add(EventLoop::EventFd{clients[pos].cnx.fd(), EventIn}));
    }
    EXPECT_TRUE(loop.poll().empty());

    vector<NativeHandle> expected;
    for (uint32_t pos = round; pos < kNbPairs; pos += 3U) {
      ASSERT_NO_FATAL_FAILURE(SendByte(servers[pos]));
      expected.push_back(clients[pos].cnx.fd());
    }
    vector<NativeHandle> reported;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (reported.size() < expected.size() && std::chrono::steady_clock::now() < deadline) {
      for (const EventLoop::EventFd event : loop.poll()) {
        EXPECT_EQ(event.eventBmp, EventIn);
        char byte;
        EXPECT_EQ(::recv(event.fd, &byte, 1, 0), 1);
        reported.push_back(event.fd);
      }
    }
    std::ranges::sort(expected);
    std::ranges::sort(reported);
    EXPECT_EQ(reported, expected);
    EXPECT_TRUE(loop.poll().empty());
  }
  EXPECT_GT(loop.capacity(), 4U);
}

// On Windows, the descriptors reported by a poll are polled together by the next one, including the ones closed since.
TEST_F(EventLoopInterestTest, UnreadInputOfSeveralDescriptorsIsReportedAgain) {
  static constexpr uint32_t kNbPairs = 4;
  vector<ConnectResult> clients(kNbPairs);
  vector<Connection> servers(kNbPairs);
  for (uint32_t pos = 0; pos < kNbPairs; ++pos) {
    ASSERT_NO_FATAL_FAILURE(connectPair(clients[pos], servers[pos]));
    ASSERT_TRUE(_loop.add(EventLoop::EventFd{clients[pos].cnx.fd(), EventIn}));
    ASSERT_NO_FATAL_FAILURE(SendByte(servers[pos]));
    EXPECT_EQ(PollUntilEvent(_loop, clients[pos].cnx.fd()), EventIn);
  }
  EXPECT_EQ(_loop.poll().size(), kNbPairs);
  EXPECT_EQ(_loop.poll().size(), kNbPairs);

  char byte;
  ASSERT_EQ(::recv(clients[1].cnx.fd(), &byte, 1, 0), 1);
  EXPECT_EQ(_loop.poll().size(), kNbPairs - 1U);

  clients[2].cnx.close();
  const auto events = _loop.poll();
  ASSERT_EQ(events.size(), 2U);
  for (const EventLoop::EventFd event : events) {
    EXPECT_TRUE(event.fd == clients[0].cnx.fd() || event.fd == clients[3].cnx.fd());
    EXPECT_EQ(event.eventBmp, EventIn);
  }

  ASSERT_NO_FATAL_FAILURE(SendByte(servers[1]));
  EXPECT_EQ(PollUntilEvent(_loop, clients[1].cnx.fd()), EventIn);
  EXPECT_EQ(_loop.poll().size(), 3U);
}

TEST_F(EventLoopInterestTest, MovedLoopKeepsItsDescriptors) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
  EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);
  EventLoop moved(std::move(_loop));
  sendByteToClient();
  EXPECT_EQ(PollUntilEvent(moved, clientFd()), EventIn);
  _loop = std::move(moved);
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventIn);
}

// A loop without any descriptor waits its timeout and reports nothing, also once its last descriptor is removed.
TEST_F(EventLoopInterestTest, PollWithoutDescriptorWaitsTheTimeout) {
  for (int round = 0; round < 2; ++round) {
    const auto before = std::chrono::steady_clock::now();
    const auto events = _loop.poll();
    EXPECT_GE(std::chrono::steady_clock::now() - before, std::chrono::milliseconds{20});
    EXPECT_NE(events.data(), nullptr);
    EXPECT_TRUE(events.empty());

    ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
    _loop.del(clientFd());
  }
}

// A closed descriptor is no longer reported, although its input was still unread.
TEST_F(EventLoopInterestTest, DelBeforeCloseDropsTheDescriptor) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
  sendByteToClient();
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventIn);

  _loop.delBeforeClose(clientFd());
  _client.cnx.close();
  EXPECT_TRUE(_loop.poll().empty());
}

// Closed without being removed first, as the listener of a stopping server on Windows, also when the next socket gets
// the same descriptor.
TEST_F(EventLoopInterestTest, ClosedDescriptorIsDropped) {
  for (int round = 0; round < 10; ++round) {
    ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
    if (round % 2 == 0) {
      EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);
    }
    const NativeHandle closedFd = clientFd();
    _client.cnx.close();
    if (round % 3 == 0) {
      // Only the closed descriptor: on Windows, one closed without any poll (odd rounds) stays registered, and the
      // server side of a next pair may get it. The end of its input is then reported.
      EXPECT_EQ(PollOnce(_loop, closedFd), 0U);
    }
    ASSERT_NO_FATAL_FAILURE(connectPair(_client, _server));
  }
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
  sendByteToClient();
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventIn);
}

#ifdef AERONET_WINDOWS
// recv() does not read the urgent data: reporting it would keep the event loop busy until the end of the connection.
TEST_F(EventLoopInterestTest, UrgentDataIsNotReported) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn}));
  const char byte = 'u';
  ASSERT_EQ(::send(_server.fd(), &byte, 1, MSG_OOB), 1);
  EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);
  sendByteToClient();
  EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventIn);
}
#else  // no edge-triggered mode on Windows
// The server waits for a full socket send buffer to drain by adding an edge-triggered write interest, and drops it
// once flushed: each new write interest must report a writable socket once, even after it was dropped.
TEST_F(EventLoopInterestTest, EdgeTriggeredWriteInterestReportsWritableSocketAtEachMod) {
  ASSERT_TRUE(_loop.add(EventLoop::EventFd{clientFd(), EventIn | EventEt}));
  EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);
  for (int round = 0; round < 2; ++round) {
    ASSERT_TRUE(_loop.mod(EventLoop::EventFd{clientFd(), EventIn | EventOut | EventEt}));
    EXPECT_EQ(PollUntilEvent(_loop, clientFd()), EventOut);
    EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);  // reported once only

    ASSERT_TRUE(_loop.mod(EventLoop::EventFd{clientFd(), EventIn | EventEt}));
    EXPECT_EQ(PollOnce(_loop, clientFd()), 0U);
  }
}

#endif

// The exception of a failed registration carries the error of the registration, whatever errno holds: kevent() reports
// the error of a filter in its receipt without setting errno (macOS).
TEST_F(EventLoopInterestTest, AddOrThrowCarriesTheRegistrationError) {
#ifdef AERONET_WINDOWS
  static constexpr int kExpectedError = WSAENOTSOCK;
#else
  static constexpr int kExpectedError = EBADF;
#endif
  errno = 0;
  try {
    _loop.addOrThrow(EventLoop::EventFd{kInvalidHandle, EventIn});
    FAIL() << "the registration of an invalid descriptor should throw";
  } catch (const std::system_error& ex) {
    EXPECT_EQ(ex.code().value(), kExpectedError);
    EXPECT_TRUE(std::string_view(ex.what()).starts_with("event loop registration failed")) << ex.what();
  }
}

}  // namespace aeronet
