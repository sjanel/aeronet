#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/event.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/test_util.hpp"

using namespace std::chrono_literals;
using namespace aeronet;

// The HTTP/1.1 CONNECT tunnels with an endpoint that ended its input, on every platform: the other tests of these
// tunnels (http-connect_test.cpp) need POSIX syscall overrides.

namespace {

constexpr std::chrono::milliseconds kPollInterval{20};
constexpr int kSmallBufferSize = 64 * 1024;
// The last bytes sent to an endpoint that does not read: more than what the socket buffers take (up to 4 MiB for a send
// buffer on Linux), and less than what the server holds for it before it stops reading the other endpoint.
constexpr std::size_t kLastBytesSize = 8UL << 20U;
constexpr uint32_t kMaxOutboundBufferBytes = 2 * kLastBytesSize;
// What a poll reads of a socket, unless it holds less.
constexpr std::size_t kMaxPerEventReadBytes = 128UL << 10U;
// Twice the polls that reading the last bytes needs.
constexpr uint32_t kNbPollsReadingTheLastBytes = 2 * kLastBytesSize / kMaxPerEventReadBytes;

struct TunnelOptions {
  // When positive, the sizes of the receive buffer of the client, and of the buffers of the target.
  int clientBufferSize{0};
  int targetBufferSize{0};
  std::chrono::milliseconds keepAliveTimeout{5000};
};

// An HTTP/1.1 tunnel of a server whose polls are counted.
class TunnelWithCountedPolls {
 public:
  explicit TunnelWithCountedPolls(TunnelOptions options = {})
      : _target(std::make_unique<test::LoopbackPeer>(options.targetBufferSize)),
        _server(HttpServerConfig{}
                    .withPollInterval(kPollInterval)
                    .withKeepAliveTimeout(options.keepAliveTimeout)
                    .withMaxOutboundBufferBytes(kMaxOutboundBufferBytes)
                    .withMaxPerEventReadBytes(kMaxPerEventReadBytes)
                    .withConnectAllowlist({"127.0.0.1"})),
        _loop([this] {
          auto lastPoll = std::chrono::steady_clock::now();
          _server.runUntil([this, &lastPoll] {
            const auto now = std::chrono::steady_clock::now();
            const bool waited = now - lastPoll >= kPollInterval / 2;
            lastPoll = now;
            _nbPolls.fetch_add(1, std::memory_order_relaxed);
            _nbIdlePolls.store(waited ? _nbIdlePolls.load(std::memory_order_relaxed) + 1 : 0,
                               std::memory_order_relaxed);
            return _stop.load(std::memory_order_relaxed);
          });
        }),
        _client(std::make_unique<test::ClientConnection>(_server.port(), 5000ms, options.clientBufferSize)) {}

  TunnelWithCountedPolls(const TunnelWithCountedPolls&) = delete;
  TunnelWithCountedPolls(TunnelWithCountedPolls&&) = delete;
  TunnelWithCountedPolls& operator=(const TunnelWithCountedPolls&) = delete;
  TunnelWithCountedPolls& operator=(TunnelWithCountedPolls&&) = delete;

  ~TunnelWithCountedPolls() { _stop.store(true, std::memory_order_relaxed); }

  void open() {
    test::sendAll(clientFd(),
                  "CONNECT 127.0.0.1:" + std::to_string(_target->port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    ASSERT_TRUE(recvConnectResponseHead().starts_with("HTTP/1.1 200"));
    _targetFd = _target->accept();
  }

  [[nodiscard]] NativeHandle clientFd() const { return _client->fd(); }
  [[nodiscard]] NativeHandle targetFd() const { return _targetFd; }

  void closeClient() { _client.reset(); }
  void closeTarget() { _target.reset(); }

  // Waits until the server read all it was sent, the last bytes at most: its event loop then waits at each poll. That
  // alone does not tell it, as a busy machine also slows down the polls that do not wait: it first does all the polls
  // that these bytes may need.
  void waitUntilIdle() {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    const uint32_t firstPoll = _nbPolls.load(std::memory_order_relaxed);
    for (uint32_t poll = firstPoll; poll - firstPoll < kNbPollsReadingTheLastBytes;) {
      _server.postRouterUpdate([](Router&) {});  // ends the current poll, which may wait
      const uint32_t previousPoll = poll;
      while ((poll = _nbPolls.load(std::memory_order_relaxed)) == previousPoll) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        std::this_thread::yield();
      }
    }
    _nbIdlePolls.store(0, std::memory_order_relaxed);
    while (_nbIdlePolls.load(std::memory_order_relaxed) < 4) {
      ASSERT_LT(std::chrono::steady_clock::now(), deadline);
      std::this_thread::sleep_for(1ms);
    }
  }

  // The number of polls of the event loop during 'duration'.
  [[nodiscard]] uint32_t countPolls(std::chrono::milliseconds duration) const {
    const uint32_t nbPollsBefore = _nbPolls.load(std::memory_order_relaxed);
    std::this_thread::sleep_for(duration);
    return _nbPolls.load(std::memory_order_relaxed) - nbPollsBefore;
  }

  // Tells whether the server closes both ends of the tunnel within 'timeout': its drain waits for them.
  [[nodiscard]] bool waitUntilClosed(std::chrono::milliseconds timeout) {
    _server.beginDrain();
    for (const auto deadline = std::chrono::steady_clock::now() + timeout; _server.isDraining();) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }

 private:
  // Byte per byte, so that no tunnel byte is consumed: they directly follow the head.
  [[nodiscard]] std::string recvConnectResponseHead() const {
    std::string head;
    while (!head.ends_with(http::DoubleCRLF)) {
      const std::string byte = test::recvWithTimeout(clientFd(), 5000ms, 1);
      if (byte.empty()) {
        break;
      }
      head += byte;
    }
    return head;
  }

  std::unique_ptr<test::LoopbackPeer> _target;
  SingleHttpServer _server;
  std::atomic<uint32_t> _nbPolls{0};
  std::atomic<uint32_t> _nbIdlePolls{0};  // the last ones, in a row
  std::atomic<bool> _stop{false};
  std::jthread _loop;
  std::unique_ptr<test::ClientConnection> _client;
  NativeHandle _targetFd{kInvalidHandle};
};

// Waits for the end of the input of a socket, non-blocking (the target) or not (the client).
bool WaitForEnd(NativeHandle fd, std::chrono::milliseconds timeout) {
  return test::PollSocket(fd, EventIn, timeout) != 0 && test::WaitForPeerClose(fd, timeout);
}

// Receives from a socket, non-blocking (the target) or not (the client), until the end of its input.
test::ReceivedUntilEnd ReceiveUntilEnd(NativeHandle fd) {
  test::ReceivedUntilEnd received;
  for (;;) {
    if (test::PollSocket(fd, EventIn, 10s) == 0) {
      received.end = test::ReceivedUntilEnd::End::TimedOut;
      return received;
    }
    const int64_t nbReceived = test::RecvAppend(fd, received.data, 64UL << 10U);
    if (nbReceived == 0) {
      return received;
    }
    if (nbReceived < 0 && !test::IsTransientRecvError(LastSystemError())) {
      received.end = test::ReceivedUntilEnd::End::Reset;
      return received;
    }
  }
}

// Far above the polls of an idle event loop during 50 ms (one per poll interval of 20 ms), and far below the ones of a
// busy one (tens of thousands). A loaded machine may sleep much longer than asked: up to 4 s here.
constexpr uint32_t kMaxIdlePolls = 200;

}  // namespace

// The end of the input of an endpoint is not reported anymore once relayed: a level-triggered poller (Windows) reported
// it at each poll, which kept the event loop busy until the tunnel closed.
TEST(HttpConnectHalfClosedTunnel, DoesNotKeepTheEventLoopBusy) {
  for (const bool clientEndsFirst : {true, false}) {
    SCOPED_TRACE(clientEndsFirst ? "the client ends first" : "the target ends first");
    TunnelWithCountedPolls tunnel;
    ASSERT_NO_FATAL_FAILURE(tunnel.open());
    const NativeHandle endedFd = clientEndsFirst ? tunnel.clientFd() : tunnel.targetFd();
    const NativeHandle otherFd = clientEndsFirst ? tunnel.targetFd() : tunnel.clientFd();
    ASSERT_TRUE(ShutdownWrite(endedFd));
    EXPECT_TRUE(WaitForEnd(otherFd, 2s));
    EXPECT_LT(tunnel.countPolls(50ms), kMaxIdlePolls);

    // The other side still sends.
    constexpr std::string_view kLate = "sent-after-the-end-of-the-other-side";
    test::sendAll(otherFd, kLate);
    EXPECT_EQ(test::recvWithTimeout(endedFd, 2000ms, kLate.size()), kLate);
    EXPECT_LT(tunnel.countPolls(50ms), kMaxIdlePolls);

    // Both sides ended: the tunnel closes, without waiting for them to close their connections.
    ASSERT_TRUE(ShutdownWrite(otherFd));
    EXPECT_TRUE(WaitForEnd(endedFd, 2s));
    EXPECT_TRUE(tunnel.waitUntilClosed(2s));
  }
}

// A target ending its side after the client did, while its last bytes wait for a slow client: the tunnel only closes
// once they are written, and does not keep the event loop busy meanwhile.
TEST(HttpConnectHalfClosedTunnel, EndingOnBothSidesWritesTheLastBytesOfTheTarget) {
  TunnelWithCountedPolls tunnel({.clientBufferSize = kSmallBufferSize});
  ASSERT_NO_FATAL_FAILURE(tunnel.open());
  ASSERT_TRUE(ShutdownWrite(tunnel.clientFd()));
  EXPECT_TRUE(WaitForEnd(tunnel.targetFd(), 2s));
  const std::string reply(kLastBytesSize, 'r');
  test::sendAll(tunnel.targetFd(), reply, 5s);
  ASSERT_TRUE(ShutdownWrite(tunnel.targetFd()));
  std::this_thread::sleep_for(50ms);
  EXPECT_LT(tunnel.countPolls(50ms), kMaxIdlePolls);

  const test::ReceivedUntilEnd received = test::RecvUntilEnd(tunnel.clientFd(), 10s);
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
  EXPECT_EQ(received.data.size(), reply.size());
  EXPECT_TRUE(tunnel.waitUntilClosed(2s));
}

// A client closing its connection only half-closes the tunnel, as its end is all that the server reads. The first bytes
// of the target then fail its connection: the tunnel closes, without waiting for the next ones.
TEST(HttpConnectHalfClosedTunnel, FailureOfTheEndedSideClosesTheTunnel) {
  TunnelWithCountedPolls tunnel;
  ASSERT_NO_FATAL_FAILURE(tunnel.open());
  tunnel.closeClient();
  EXPECT_TRUE(WaitForEnd(tunnel.targetFd(), 2s));
  EXPECT_LT(tunnel.countPolls(50ms), kMaxIdlePolls);
  test::sendAll(tunnel.targetFd(), "for-a-client-that-left");
  EXPECT_TRUE(tunnel.waitUntilClosed(2s));
}

// The connection of an endpoint that closed fails with the bytes sent to it since. What it sent before is still written
// to the other side, however slowly it reads (RFC 9110 §9.3.6), then the tunnel closes.
TEST(HttpConnectHalfClosedTunnel, FailureOfTheEndedSideWritesItsLastBytes) {
  for (const bool targetCloses : {true, false}) {
    // A single byte fails the connection once it is written. More than what is read at once (128 KiB): the write of the
    // next ones fails.
    for (const std::size_t lateSize : {std::size_t{1}, std::size_t{160UL << 10U}}) {
      SCOPED_TRACE(std::string(targetCloses ? "the target" : "the client") +
                   " closes, late bytes: " + std::to_string(lateSize));
      TunnelWithCountedPolls tunnel({.clientBufferSize = kSmallBufferSize, .targetBufferSize = kSmallBufferSize});
      ASSERT_NO_FATAL_FAILURE(tunnel.open());
      const NativeHandle otherFd = targetCloses ? tunnel.clientFd() : tunnel.targetFd();
      const std::string lastBytes(kLastBytesSize, 'l');
      test::sendAll(targetCloses ? tunnel.targetFd() : tunnel.clientFd(), lastBytes, 5s);
      if (targetCloses) {
        tunnel.closeTarget();
      } else {
        tunnel.closeClient();
      }
      // The kernel drops the bytes that the server did not read when the connection fails.
      ASSERT_NO_FATAL_FAILURE(tunnel.waitUntilIdle());
      test::sendAll(otherFd, std::string(lateSize, 'x'), 5s);
      ASSERT_NO_FATAL_FAILURE(tunnel.waitUntilIdle());
      // Not read anymore, nor reported at each poll by a level-triggered poller (Windows). When the send buffer is full
      // (64 KiB on Windows), late bytes that the server left unread already wait in its socket.
      if (test::PollSocket(otherFd, EventOut, 0ms) != 0) {
        test::sendAll(otherFd, "y");
      }
      EXPECT_LT(tunnel.countPolls(50ms), kMaxIdlePolls);

      const test::ReceivedUntilEnd received = ReceiveUntilEnd(otherFd);
      EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
      EXPECT_EQ(received.data.size(), lastBytes.size());
      if (targetCloses) {
        tunnel.closeClient();
      } else {
        tunnel.closeTarget();
      }
      EXPECT_TRUE(tunnel.waitUntilClosed(2s));
    }
  }
}

// The last bytes of a tunnel that ended wait for an endpoint that stopped reading for keepAliveTimeout, like a
// response: a client could keep them forever otherwise.
TEST(HttpConnectHalfClosedTunnel, LastBytesNotReadAreDroppedAfterKeepAliveTimeout) {
  for (const bool clientEnds : {true, false}) {
    SCOPED_TRACE(clientEnds ? "both sides end" : "the target closes, the client still sends");
    TunnelWithCountedPolls tunnel({.clientBufferSize = kSmallBufferSize, .keepAliveTimeout = 200ms});
    ASSERT_NO_FATAL_FAILURE(tunnel.open());
    if (clientEnds) {
      ASSERT_TRUE(ShutdownWrite(tunnel.clientFd()));
      EXPECT_TRUE(WaitForEnd(tunnel.targetFd(), 2s));
    }
    test::sendAll(tunnel.targetFd(), std::string(kLastBytesSize, 'r'), 5s);
    tunnel.closeTarget();
    if (!clientEnds) {
      ASSERT_NO_FATAL_FAILURE(tunnel.waitUntilIdle());
      test::sendAll(tunnel.clientFd(), "x");
    }
    EXPECT_TRUE(tunnel.waitUntilClosed(3s));
  }
}
