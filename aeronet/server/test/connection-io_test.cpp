// The close of the connections of a server (internal::ConnectionIo), after a failure in particular, on a connection
// served in memory (test::ConnectionLoopback).

#include "aeronet/internal/connection-io.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <new>
#include <span>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/protocol-handler.hpp"
#include "connection-loopback.hpp"

#ifdef AERONET_LINUX
#include <sys/socket.h>

#include <cerrno>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "../src/tunnel-manager.hpp"
#include "aeronet/base-fd.hpp"
#include "aeronet/connection.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/transport.hpp"
#include "message-data-test-helpers.hpp"

#define AERONET_WANT_SOCKET_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

namespace aeronet::test {
namespace {

using namespace std::chrono_literals;

// An event of the connection 'fd' whose processing throws.
void FailConnection(ConnectionLoopback& loop, NativeHandle fd) {
  loop.ctx.io.serveOrClose(fd, [] { throw std::bad_alloc(); });
}

// Fails each time its connection is idle. The file that it loads keeps this connection open.
class FailingIdleHandler final : public IProtocolHandler {
 public:
  explicit FailingIdleHandler(int& nbFailures) : _nbFailures(nbFailures) {}

  [[nodiscard]] ProtocolType type() const noexcept override { return ProtocolType::Http2; }

  [[nodiscard]] ProtocolProcessResult processInput(std::span<const std::byte> /*data*/) override { return {}; }

  [[nodiscard]] std::span<const std::byte> getPendingOutput() const noexcept override { return {}; }

  void onOutputWritten(std::size_t /*bytesWritten*/) override {}

  void onTransportClosing() override {}

  [[nodiscard]] bool isLoadingFile() const noexcept override { return true; }

  void onKeepAliveTimeout() override {
    ++_nbFailures;
    throw std::bad_alloc();
  }

 private:
  int& _nbFailures;
};

}  // namespace

// As when the start of its TLS handshake throws: there is nothing to read its input from.
TEST(ConnectionIoTest, FailedConnectionWithoutTransportDoesNotLinger) {
  ConnectionLoopback loop;
  loop.state().transport.reset();
  loop.state().inBuffer.append("ClientHello");
  FailConnection(loop, loop.fd());
  EXPECT_TRUE(loop.closed());
}

// Checked once per keepAliveTimeout: the sweep goes on with the other connections.
TEST(ConnectionIoTest, ConnectionFailingWhileItExpiresIsCheckedAgainLater) {
  ConnectionLoopback loop;
  int nbFailures = 0;
  loop.ctx.maintenance.stopHeaderReadTimer(loop.state());
  loop.state().protocolHandler = std::make_unique<FailingIdleHandler>(nbFailures);
  for (const int expected : {1, 2}) {
    loop.ctx.connections.now += loop.ctx.config.keepAliveTimeout;
    loop.ctx.maintenance.sweepIdleConnections();
    EXPECT_EQ(nbFailures, expected);
    loop.ctx.maintenance.sweepIdleConnections();
    EXPECT_EQ(nbFailures, expected);
    EXPECT_FALSE(loop.closed());
  }
}

#ifdef AERONET_LINUX
namespace {

constexpr std::size_t kOutputSize = 1000;

// The socket stays full for the next writes.
void BlockNextWrites(const ConnectionLoopback& loop) {
  static constexpr IoAction kBlocked{-1, error::kWouldBlock};
  SetWriteActions(loop.fd(), {kBlocked, kBlocked, kBlocked, kBlocked});
}

// Queues output that waits for the client.
void QueueBlockedOutput(ConnectionLoopback& loop) {
  BlockNextWrites(loop);
  loop.state().transport = Transport(loop.fd());
  loop.ctx.io.queueData(loop.ctx.connections.iterator(loop.fd()), MakeMessageData(kOutputSize, 'a'));
  ASSERT_TRUE(loop.state().waitingWritable);
}

// The upstream of a tunnel of the connection, and the end of its target.
struct Upstream {
  explicit Upstream(ConnectionLoopback& loop) {
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
      throw std::system_error(errno, std::generic_category(), "socketpair");
    }
    fd = fds[0];
    target = BaseFd(fds[1]);
    (void)internal::TunnelManager::Of(loop.ctx);
    ConnectionState& state = loop.ctx.connections.connectionState(loop.ctx.connections.emplace(Connection(BaseFd(fd))));
    state.transport = Transport(fd);
    state.peerFd = loop.fd();
    loop.state().peerFd = fd;
  }

  NativeHandle fd;
  BaseFd target;
};

}  // namespace

// The responses to the previous requests wait for the client until keepAliveTimeout.
TEST(ConnectionIoTest, TimeoutsOfTheFailedRequestDoNotDropTheOutputBeforeIt) {
  for (const bool headerRead : {true, false}) {
    SCOPED_TRACE(headerRead);
    HttpServerConfig config;
    config.withHeaderReadTimeout(10ms).withKeepAliveTimeout(10s);
    ConnectionLoopback loop(config);
    ConnectionState& state = loop.state();
    const QueueResetGuard<decltype(g_write_actions)> guard(g_write_actions);
    QueueBlockedOutput(loop);
    if (!headerRead) {
      loop.ctx.maintenance.stopHeaderReadTimer(state);
      loop.ctx.maintenance.trackRequestDeadline(state, 10ms);
    }

    FailConnection(loop, loop.fd());
    loop.ctx.connections.now += 1s;
    loop.ctx.maintenance.sweepIdleConnections();
    ASSERT_FALSE(loop.closed());
    EXPECT_EQ(state.bufferedOutputBytes(), kOutputSize);

    loop.flush();
    EXPECT_TRUE(state.canCloseConnectionForDrain());
  }
}

// As when a resumed coroutine blocks before its metrics callback throws.
TEST(ConnectionIoTest, TimeBlockedBeforeTheFailureIsNotCountedInTheKeepAliveTimeout) {
  ConnectionLoopback loop;
  const std::chrono::milliseconds keepAliveTimeout = loop.ctx.config.keepAliveTimeout;
  const QueueResetGuard<decltype(g_write_actions)> guard(g_write_actions);
  QueueBlockedOutput(loop);
  const auto handlerEnd = std::chrono::steady_clock::now();
  loop.ctx.connections.now = handlerEnd - (2 * keepAliveTimeout);
  loop.state().lastActivity = loop.ctx.connections.now;
  loop.ctx.maintenance.rebuildKeepAliveDeadlines();

  FailConnection(loop, loop.fd());
  loop.ctx.connections.now = handlerEnd + keepAliveTimeout - 1ms;
  loop.ctx.maintenance.sweepIdleConnections();
  ASSERT_FALSE(loop.closed());

  BlockNextWrites(loop);
  loop.ctx.connections.now = std::chrono::steady_clock::now() + keepAliveTimeout;
  loop.ctx.maintenance.sweepIdleConnections();
  EXPECT_TRUE(loop.closed());
}

// Both ends of an established tunnel close at once. Before, no tunneled byte is lost: the client gets the responses to
// the requests before the CONNECT one.
TEST(ConnectionIoTest, FailedUpstreamOfAPendingTunnelKeepsTheOutputOfItsClient) {
  for (const bool pending : {true, false}) {
    SCOPED_TRACE(pending);
    ConnectionLoopback loop;
    ConnectionState& state = loop.state();
    const QueueResetGuard<decltype(g_write_actions)> guard(g_write_actions);
    QueueBlockedOutput(loop);
    const Upstream upstream(loop);
    state.tunnelPending = pending;

    FailConnection(loop, upstream.fd);
    EXPECT_FALSE(IsValid(loop.ctx.connections, loop.ctx.connections.iterator(upstream.fd)));
    ASSERT_EQ(loop.closed(), !pending);
    if (pending) {
      EXPECT_FALSE(state.tunnelPending);
      EXPECT_FALSE(state.isTunneling());
      EXPECT_TRUE(state.isDrainCloseRequested());
      EXPECT_EQ(state.bufferedOutputBytes(), kOutputSize);
    }
  }
}
#endif

#if defined(AERONET_LINUX) && AERONET_WANT_MALLOC_OVERRIDES
namespace {

// A connection with two responses sent with MSG_ZEROCOPY (simulated), the second one in part.
class ConnectionIoZerocopyTest : public ::testing::Test {
 protected:
  // Large enough to be unmapped when freed.
  static constexpr std::size_t kResponseSize = std::size_t{1} << 20U;
  static constexpr std::size_t kSentSize = 100;

  ConnectionIoZerocopyTest() {
    ConnectionState& state = loop.state();
    state.transport = Transport(loop.fd());
    state.zerocopyEnabled = true;
    PushSendmsgAction(loop.fd(), IoAction{kResponseSize, 0});
    first = send('a');
    PushSendmsgAction(loop.fd(), IoAction{kSentSize, 0});
    PushSendmsgAction(loop.fd(), IoAction{-1, error::kWouldBlock});
    second = send('b');
    EXPECT_TRUE(state.outQueueFrontZerocopySent);
    // No completion.
    g_recvmsg_actions.setActions(loop.fd(), {IoAction{-1, error::kWouldBlock}, IoAction{-1, error::kWouldBlock}});
  }

  ~ConnectionIoZerocopyTest() override {
    g_write_actions.reset();
    g_sendmsg_actions.reset();
    g_recvmsg_actions.reset();
  }

  // Returns the bytes that the kernel reads.
  std::string_view send(char ch) {
    HttpMessageData data = MakeMessageData(kResponseSize, ch);
    const std::string_view bytes = data.firstBuffer();
    loop.ctx.io.queueData(loop.ctx.connections.iterator(loop.fd()), std::move(data));
    return bytes;
  }

  void expectResponsesKept() const {
    EXPECT_TRUE(first == std::string(kResponseSize, 'a'));
    EXPECT_TRUE(second == std::string(kResponseSize, 'b'));
  }

  ConnectionLoopback loop;
  std::string_view first;
  std::string_view second;
};

}  // namespace

// The rest of the response, too small for MSG_ZEROCOPY or copied, is written after a sweep.
TEST_F(ConnectionIoZerocopyTest, ResponseSentInPartIsRetainedWithoutAllocating) {
  ConnectionState& state = loop.state();
  state.reclaimMemoryFromOversizedBuffers();
  state.zerocopyEnabled = false;
  SetWriteActions(loop.fd(), {IoAction{kResponseSize - kSentSize, 0}});
  {
    const FailAllAllocationsGuard guard;
    EXPECT_NO_THROW(loop.flush());
  }
  EXPECT_TRUE(state.outQueue.empty());
  EXPECT_FALSE(state.outQueueFrontZerocopySent);
  EXPECT_EQ(state.zerocopyBuffers.size(), 2U);
  expectResponsesKept();
}

TEST_F(ConnectionIoZerocopyTest, ResetDoesNotAllocate) {
  {
    const FailAllAllocationsGuard guard;
    EXPECT_NO_THROW(loop.ctx.io.closeConnectionNow(loop.ctx.connections.iterator(loop.fd())));
  }
  EXPECT_TRUE(loop.closed());
  EXPECT_EQ(loop.ctx.stats.zerocopyResetConnections.load(), 1U);
  expectResponsesKept();
  loop.ctx.io.releaseResetZerocopyBuffers(std::chrono::steady_clock::now() + 1h);
}

// Closed by the other end of its tunnel.
TEST_F(ConnectionIoZerocopyTest, ResetByTheUpstreamOfATunnelDoesNotAllocate) {
  const Upstream upstream(loop);
  {
    const FailAllAllocationsGuard guard;
    EXPECT_NO_THROW(loop.ctx.io.closeConnectionNow(loop.ctx.connections.iterator(upstream.fd)));
  }
  EXPECT_TRUE(loop.closed());
  EXPECT_EQ(loop.ctx.stats.zerocopyResetConnections.load(), 1U);
  expectResponsesKept();
}
#endif

}  // namespace aeronet::test
