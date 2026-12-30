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
#include "aeronet/internal/connection-maintenance.hpp"
#include "aeronet/internal/connection-storage.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/transport.hpp"
#include "message-data-test-helpers.hpp"

#define AERONET_WANT_SOCKET_OVERRIDES
#include "aeronet/sys-test-support.hpp"

#ifdef AERONET_ENABLE_HTTP2
#include <algorithm>
#include <cstdint>
#include <initializer_list>

#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sv-buffer.hpp"
#endif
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
      loop.ctx.io.lendRequest(state);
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

// The client only waits for the end of the connection: it does not wait for another keepAliveTimeout.
TEST(ConnectionIoTest, ConnectionClosesOnceItsExpirationWritesTheEndOfItsOutput) {
  ConnectionLoopback loop;
  const QueueResetGuard<decltype(g_write_actions)> guard(g_write_actions);
  QueueBlockedOutput(loop);
  loop.ctx.maintenance.stopHeaderReadTimer(loop.state());
  loop.state().requestDrainAndClose();

  g_write_actions.reset();
  loop.ctx.connections.now += loop.ctx.config.keepAliveTimeout;
  loop.ctx.maintenance.sweepIdleConnections();
  EXPECT_TRUE(loop.closed());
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

#ifdef AERONET_LINUX
namespace {

#if AERONET_WANT_MALLOC_OVERRIDES
using NoAllocationGuard = FailAllAllocationsGuard;
#else
// Not simulated with the sanitizers, which check that nothing is released too early.
struct NoAllocationGuard {
  NoAllocationGuard() noexcept {}
};
#endif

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

  SendBufferRoomGuard roomGuard{8U << 20U};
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
    const NoAllocationGuard guard;
    EXPECT_NO_THROW(loop.flush());
  }
  EXPECT_TRUE(state.outQueue.empty());
  EXPECT_FALSE(state.outQueueFrontZerocopySent);
  EXPECT_EQ(state.zerocopyBuffers.size(), 2U);
  expectResponsesKept();
}

TEST_F(ConnectionIoZerocopyTest, ResetDoesNotAllocate) {
  {
    const NoAllocationGuard guard;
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
    const NoAllocationGuard guard;
    EXPECT_NO_THROW(loop.ctx.io.closeConnectionNow(loop.ctx.connections.iterator(upstream.fd)));
  }
  EXPECT_TRUE(loop.closed());
  EXPECT_EQ(loop.ctx.stats.zerocopyResetConnections.load(), 1U);
  expectResponsesKept();
}

#ifdef AERONET_ENABLE_HTTP2
namespace {

// An HTTP/2 connection with the responses to three requests of 1 MiB, of 'a', 'b' and 'c', to send with MSG_ZEROCOPY
// (simulated).
class ConnectionIoHttp2ZerocopyTest : public ::testing::Test {
 protected:
  static constexpr std::size_t kBodySize = std::size_t{1} << 20U;
  // An output of a body with its frame headers.
  static constexpr std::size_t kBodyOutputSize = kBodySize + (64U * http2::FrameHeader::kSize);
  static constexpr uint32_t kWindowSize = std::uint32_t{1} << 20U;
  static constexpr std::size_t kDeferredSize = 100000;
  static constexpr std::size_t kSmallBodySize = 3000;
  // A write taken whole by the socket.
  static constexpr std::size_t kAll = 8U << 20U;
  static constexpr uint32_t kLargeRoom = 8U << 20U;

  // The keep-alive timeout is shorter than the other ones of the connection. The client never receives the SETTINGS
  // that it should acknowledge.
  ConnectionIoHttp2ZerocopyTest()
      : loop(HttpServerConfig().withKeepAliveTimeout(100ms).withHttp2(
                 Http2Config{}.withSettingsTimeout(std::chrono::milliseconds::max())),
             MakeRouter()) {
    loop.startHttp2();
    ConnectionState& state = loop.state();
    state.transport = Transport(loop.fd());

    client.sendClientPreface();
    feedClientOutput();
    write(state.protocolHandler->pendingOutputSize());
    for (const std::string_view path : {"/a", "/b", "/c"}) {
      request(path);
    }
    state.zerocopyEnabled = true;
    // No completion.
    g_recvmsg_actions.setActions(loop.fd(), {IoAction{-1, error::kWouldBlock}, IoAction{-1, error::kWouldBlock}});
    g_acked_bytes = 0;
  }

  ~ConnectionIoHttp2ZerocopyTest() override {
    g_acked_bytes = -1;
    g_sendmsg_actions.reset();
    g_recvmsg_actions.reset();
    g_errqueue_notifications.reset();
  }

  static Router MakeRouter() {
    Router router;
    for (const char ch : {'a', 'b', 'c'}) {
      router.setPath(http::Method::GET, std::string("/") + ch, [ch](const HttpRequestView&) {
        return HttpResponse(http::StatusCodeOK).body(std::string(kBodySize, ch));
      });
    }
    router.setPath(http::Method::GET, "/small", [](const HttpRequestView&) {
      return HttpResponse(http::StatusCodeOK).body(std::string(kSmallBodySize, 's'));
    });
    // Larger than the credit of a stream.
    router.setPath(http::Method::GET, "/deferred", [](const HttpRequestView&) {
      return HttpResponse(http::StatusCodeOK).body(std::string(kWindowSize + kDeferredSize, 'd'));
    });
    return router;
  }

  void request(std::string_view path, bool endStream = true) {
    const std::string headers = ":method: GET\r\n:scheme: http\r\n:path: " + std::string(path) + "\r\n";
    EXPECT_EQ(client.sendHeaders(nextStreamId, http::StatusCode{}, HeadersView(std::string_view(headers)), endStream),
              http2::ErrorCode::NoError);
    nextStreamId += 2U;
    feedClientOutput();
  }

  void feedClientOutput() {
    while (client.hasPendingOutput()) {
      const std::size_t nbBytes = loop.state().protocolHandler->processInput(client.getPendingOutput()).bytesConsumed;
      ASSERT_NE(nbBytes, 0U);
      client.onOutputWritten(nbBytes);
    }
  }

  // Whether the output holds a body of 'ch'.
  [[nodiscard]] bool hasPendingBody(char ch) {
    StringViewBuffer fragments;
    (void)loop.state().protocolHandler->getPendingOutputFragments(fragments);
    return std::ranges::any_of(
        fragments, [ch](std::string_view fragment) { return fragment.size() > 1000U && fragment.front() == ch; });
  }

  // The next writes send these sizes, then find the socket full.
  void setSocketRoom(std::initializer_list<std::size_t> sizes) {
    static constexpr int kNbBlockedWrites = 16;
    g_sendmsg_actions.reset();
    for (const std::size_t size : sizes) {
      PushSendmsgAction(loop.fd(), IoAction{static_cast<int64_t>(size), 0});
    }
    for (int idx = 0; idx < kNbBlockedWrites; ++idx) {
      PushSendmsgAction(loop.fd(), IoAction{-1, error::kWouldBlock});
    }
  }

  // Writes the output, the socket taking 'size' bytes of it.
  void write(std::size_t size) {
    setSocketRoom({size});
    loop.flush();
  }

  // Longer than the keep-alive timeout.
  static constexpr std::chrono::milliseconds kDeadlineStep{200};

  // Checks the connection once its deadline expired. Its client may have sent something just before.
  void expireDeadline(bool active = false) {
    loop.ctx.connections.now += kDeadlineStep;
    if (active) {
      loop.state().lastActivity = loop.ctx.connections.now;
    }
    loop.ctx.maintenance.sweepIdleConnections();
  }

  // The memory of the body of 'ch' in the output.
  [[nodiscard]] std::string_view nextBody(char ch) {
    StringViewBuffer fragments;
    (void)loop.state().protocolHandler->getPendingOutputFragments(fragments);
    const std::string_view* it = std::ranges::find_if(
        fragments, [ch](std::string_view fragment) { return fragment.size() > 1000U && fragment.front() == ch; });
    return {it->data(), kBodySize};
  }

  // The room of the socket that the server reads, what it takes being set by setSocketRoom().
  SendBufferRoomGuard roomGuard{kLargeRoom};
  ConnectionLoopback loop;
  http2::Http2Connection client{
      Http2Config{}.withInitialWindowSize(kWindowSize).withConnectionWindowSize(16U * kWindowSize), false};
  uint32_t nextStreamId{1};
};

}  // namespace

TEST_F(ConnectionIoHttp2ZerocopyTest, BodiesAreRetainedUntilTheirSendsComplete) {
  ConnectionState& state = loop.state();
  const std::size_t outputSize = state.protocolHandler->pendingOutputSize();
  const std::string_view first = nextBody('a');

  // A send takes at most ZeroCopyState::kMaxBuffers buffers: the first two bodies here.
  write(kBodyOutputSize + 1000U);
  EXPECT_EQ(loop.ctx.stats.zerocopySends.load(), 1U);
  EXPECT_EQ(loop.ctx.stats.zerocopyBytes.load(), kBodyOutputSize + 1000U);
  EXPECT_EQ(state.protocolHandler->pendingOutputSize(), outputSize - kBodyOutputSize - 1000U);
  EXPECT_TRUE(state.waitingWritable);
  // The first body, and the copy of the frame headers.
  EXPECT_EQ(state.zerocopyBuffers.size(), 2U);
  EXPECT_EQ(first, std::string(kBodySize, 'a'));

  // Not written at each read of the input meanwhile.
  setSocketRoom({1});
  const std::size_t nbActions = g_sendmsg_actions.size(loop.fd());
  loop.ctx.io.flushServedOutput(loop.ctx.connections.iterator(loop.fd()));
  EXPECT_EQ(g_sendmsg_actions.size(loop.fd()), nbActions);

  PushErrQueueNotification(loop.fd(), {.first = 0, .last = 0, .code = 0});
  g_recvmsg_actions.reset();
  EXPECT_EQ(loop.ctx.io.pollZerocopyCompletions(state).nbSends, 1U);
  EXPECT_TRUE(state.zerocopyBuffers.empty());

  // Written as usual without send in flight: the output may be copied although zerocopy is allowed.
  loop.ctx.io.flushServedOutput(loop.ctx.connections.iterator(loop.fd()));
  EXPECT_EQ(g_sendmsg_actions.size(loop.fd()), nbActions - 1U);
}

// The rest of a body sent in part, copied by the kernel, is written after a sweep.
TEST_F(ConnectionIoHttp2ZerocopyTest, BodySentInPartIsRetainedWithoutAllocating) {
  ConnectionState& state = loop.state();
  const std::string_view first = nextBody('a');
  write(1000);
  EXPECT_EQ(state.zerocopyBuffers.size(), 1U);
  state.reclaimMemoryFromOversizedBuffers();
  state.zerocopyEnabled = false;
  // Gathered writes of 64 buffers: 1.5 MiB.
  setSocketRoom({kAll, kAll, kAll});
  {
    const NoAllocationGuard guard;
    EXPECT_NO_THROW(loop.flush());
  }
  EXPECT_EQ(state.zerocopyBuffers.size(), 2U);
  EXPECT_EQ(first, std::string(kBodySize, 'a'));
}

// The first body is written whole, the second one in part.
TEST_F(ConnectionIoHttp2ZerocopyTest, ResetKeepsTheBodiesSentWithoutAllocating) {
  const std::string_view first = nextBody('a');
  const std::string_view second = nextBody('b');
  write(kBodyOutputSize + 1000U);
  {
    const NoAllocationGuard guard;
    EXPECT_NO_THROW(loop.ctx.io.closeConnectionNow(loop.ctx.connections.iterator(loop.fd())));
  }
  EXPECT_TRUE(loop.closed());
  EXPECT_EQ(loop.ctx.stats.zerocopyResetConnections.load(), 1U);
  // They would reuse their memory.
  [[maybe_unused]] const std::string others[]{std::string(kBodySize, 'x'), std::string(kBodySize, 'x'),
                                              std::string(kBodySize, 'x')};
  EXPECT_EQ(first, std::string(kBodySize, 'a'));
  EXPECT_EQ(second, std::string(kBodySize, 'b'));
  loop.ctx.io.releaseResetZerocopyBuffers(std::chrono::steady_clock::now() + 1h);
}

// The writes postponed until the socket is writable do not refuse the requests that they would have made room for.
TEST_F(ConnectionIoHttp2ZerocopyTest, PostponedOutputIsWrittenBeforeARequestIsRefused) {
  ConnectionState& state = loop.state();
  write(1000);
  ASSERT_TRUE(state.waitingWritable);

  // Without room for it in the socket, the response exceeds maxOutboundBufferBytes: a part of it waits for credit.
  setSocketRoom({});
  request("/deferred");
  EXPECT_FALSE(hasPendingBody('d'));

  setSocketRoom({kAll});
  request("/deferred");
  EXPECT_TRUE(hasPendingBody('d'));

  // The same for a request refused before its handler runs, the limit being reached.
  const std::size_t pendingSize = state.protocolHandler->pendingOutputSize();
  loop.ctx.config.maxOutboundBufferBytes = static_cast<uint32_t>(pendingSize + (kDeferredSize / 2U));
  setSocketRoom({});
  request("/a");
  EXPECT_FALSE(hasPendingBody('a'));
  setSocketRoom({kAll, kAll, kAll, kAll});
  loop.ctx.config.maxOutboundBufferBytes = static_cast<uint32_t>(state.protocolHandler->pendingOutputSize() + 10U);
  request("/a");
  EXPECT_TRUE(hasPendingBody('a'));
}

// The output written to answer a request that timed out does not end the other responses: the streams are iterated.
TEST_F(ConnectionIoHttp2ZerocopyTest, PostponedOutputWrittenByASweepResumesNoResponse) {
  ConnectionState& state = loop.state();
  IProtocolHandler& handler = *state.protocolHandler;
  HttpServerConfig& config = loop.ctx.config;
  config.maxOutboundBufferBytes = 16U << 20U;
  write(1000);
  ASSERT_TRUE(state.waitingWritable);

  // Its body never comes.
  request("/small", false);
  const auto deadline = loop.ctx.connections.now + config.http2.streamIdleTimeout;
  loop.ctx.connections.now += 1s;
  // The client then grants the credit of the end of this response.
  request("/deferred");
  client.sendWindowUpdate(nextStreamId - 2U, kDeferredSize);
  feedClientOutput();

  config.maxOutboundBufferBytes = static_cast<uint32_t>(handler.pendingOutputSize());
  setSocketRoom({kAll, kAll, kAll, kAll, kAll, kAll});
  loop.ctx.connections.now = deadline + 1ms;
  EXPECT_TRUE(handler.onSweep(loop.ctx.connections.now, false));
  // Only the 408 is left.
  EXPECT_GT(handler.pendingOutputSize(), 0U);
  EXPECT_LT(handler.pendingOutputSize(), 1000U);
  EXPECT_TRUE(handler.hasRequestsInProgress());

  loop.flush();
  EXPECT_FALSE(handler.hasPendingOutput());
  EXPECT_FALSE(handler.hasRequestsInProgress());
}

// As with copied output, a client still reading when its connection expires is kept.
TEST_F(ConnectionIoHttp2ZerocopyTest, ProgressingOutputOutlivesTheKeepAliveTimeout) {
  ConnectionState& state = loop.state();
  write(1000);
  ASSERT_FALSE(state.protocolHandler->hasRequestsInProgress());
  setSocketRoom({1000});
  expireDeadline();
  ASSERT_FALSE(loop.closed());
  EXPECT_FALSE(state.isDrainCloseRequested());

  // Its output does not progress anymore, only the sends.
  g_acked_bytes += 1000;
  setSocketRoom({});
  expireDeadline();
  ASSERT_FALSE(loop.closed());
  EXPECT_TRUE(state.isDrainCloseRequested());
  g_acked_bytes += 1000;
  expireDeadline();
  ASSERT_FALSE(loop.closed());

  // Neither do they.
  expireDeadline();
  EXPECT_TRUE(loop.closed());
  EXPECT_EQ(loop.ctx.stats.zerocopyResetConnections.load(), 1U);
}

// Its whole output is written, the GOAWAY included: only its sends are waited for, as long as they progress.
TEST_F(ConnectionIoHttp2ZerocopyTest, IdleConnectionWaitsForItsSlowSends) {
  ConnectionState& state = loop.state();
  loop.ctx.config.maxZerocopyPendingBytes = 64U << 20U;
  for (int nbChecks = 0; nbChecks < 5; ++nbChecks) {
    setSocketRoom({kAll, kAll, kAll, kAll});
    if (nbChecks == 0) {
      loop.flush();
    }
    ASSERT_FALSE(state.hasPendingOutput());
    ASSERT_TRUE(state.hasZerocopySendsInFlight());
    g_acked_bytes += 1000;
    g_recvmsg_actions.setActions(loop.fd(), {IoAction{-1, error::kWouldBlock}, IoAction{-1, error::kWouldBlock}});
    expireDeadline();
    ASSERT_FALSE(loop.closed());
    EXPECT_TRUE(state.isDrainCloseRequested());
  }
  expireDeadline();
  EXPECT_TRUE(loop.closed());
}

// Sending frames, PINGs for instance, does not tell that the client reads.
TEST_F(ConnectionIoHttp2ZerocopyTest, ActiveClientReadingNothingIsReset) {
  ConnectionState& state = loop.state();
  write(1000);
  setSocketRoom({});
  for (int nbChecks = 0; nbChecks < 3; ++nbChecks) {
    g_acked_bytes += 1;
    expireDeadline(true);
    ASSERT_FALSE(loop.closed());
    EXPECT_FALSE(state.isDrainCloseRequested());
  }
  expireDeadline(true);
  EXPECT_TRUE(loop.closed());
  EXPECT_EQ(loop.ctx.stats.zerocopyResetConnections.load(), 1U);
}

// Nothing is acknowledged between the end of its previous sends and the next ones.
TEST_F(ConnectionIoHttp2ZerocopyTest, StallCheckRestartsWithTheNextSends) {
  write(1000);
  expireDeadline(true);
  PushErrQueueNotification(loop.fd(), {.first = 0, .last = 0, .code = 0});
  g_recvmsg_actions.reset();
  EXPECT_EQ(loop.ctx.io.pollZerocopyCompletions(loop.state()).nbSends, 1U);
  write(1000);
  g_recvmsg_actions.setActions(loop.fd(), {IoAction{-1, error::kWouldBlock}, IoAction{-1, error::kWouldBlock}});
  setSocketRoom({});
  expireDeadline(true);
  EXPECT_FALSE(loop.closed());
}

// The timers of its HTTP/2 connection may check it several times during a keep-alive timeout.
TEST_F(ConnectionIoHttp2ZerocopyTest, FrequentChecksDoNotShortenTheStallTimeout) {
  loop.ctx.config.keepAliveTimeout = 5 * kDeadlineStep;
  loop.ctx.config.http2.streamIdleTimeout = kDeadlineStep;
  loop.ctx.maintenance.rebuildKeepAliveDeadlines();
  write(1000);
  setSocketRoom({});
  // The first check starts the wait.
  for (int nbChecks = 0; nbChecks < 5; ++nbChecks) {
    expireDeadline(true);
    ASSERT_FALSE(loop.closed()) << nbChecks;
  }
  expireDeadline(true);
  EXPECT_TRUE(loop.closed());
}

// The same with a request in progress, whose stream may wait for its client less than keepAliveTimeout.
TEST_F(ConnectionIoHttp2ZerocopyTest, FrequentChecksDoNotShortenTheStallTimeoutOfARequestInProgress) {
  loop.ctx.config.keepAliveTimeout = 5 * kDeadlineStep;
  loop.ctx.config.http2.streamIdleTimeout = kDeadlineStep;
  loop.ctx.maintenance.rebuildKeepAliveDeadlines();
  const uint32_t uploadStreamId = nextStreamId;
  request("/small", false);
  write(1000);
  setSocketRoom({});
  for (int nbChecks = 0; nbChecks < 6; ++nbChecks) {
    ASSERT_FALSE(loop.closed()) << nbChecks;
    ASSERT_TRUE(loop.state().protocolHandler->hasRequestsInProgress());
    EXPECT_EQ(client.sendData(uploadStreamId, std::as_bytes(std::span<const char>("x", 1U)), false),
              http2::ErrorCode::NoError);
    feedClientOutput();
    expireDeadline(true);
  }
  EXPECT_TRUE(loop.closed());
}

// The next check may come right after a configuration update.
TEST_F(ConnectionIoHttp2ZerocopyTest, ConfigurationUpdateRestartsTheStallCheck) {
  write(1000);
  setSocketRoom({});
  expireDeadline(true);
  loop.ctx.maintenance.rebuildKeepAliveDeadlines();
  expireDeadline(true);
  ASSERT_FALSE(loop.closed());
  expireDeadline(true);
  EXPECT_TRUE(loop.closed());
}

// Its sends in flight only retain the copies of its frame headers.
TEST_F(ConnectionIoHttp2ZerocopyTest, BodyLargerThanTheRetainLimitIsSentWhole) {
  ConnectionState& state = loop.state();
  loop.ctx.config.maxZerocopyPendingBytes = kBodySize / 2U;
  static constexpr std::size_t kNbSends = 8;
  for (std::size_t sendPos = 0; sendPos < kNbSends; ++sendPos) {
    write(kBodySize / kNbSends);
    EXPECT_EQ(loop.ctx.stats.zerocopySends.load(), sendPos + 1U);
  }
  EXPECT_EQ(state.zerocopyBuffers.size(), kNbSends);
  EXPECT_EQ(loop.ctx.stats.zerocopyBytes.load(), kBodySize);
  EXPECT_EQ(loop.ctx.stats.zerocopyRetainLimitFallbacks.load(), 0U);
}

// The small responses are written apart, before and between the large ones.
TEST_F(ConnectionIoHttp2ZerocopyTest, SmallResponsesDoNotPreventZerocopy) {
  ConnectionState& state = loop.state();
  setSocketRoom({kAll, kAll, kAll, kAll});
  loop.flush();
  ASSERT_FALSE(state.hasPendingOutput());
  const uint64_t nbBytes = loop.ctx.stats.zerocopyBytes.load();

  setSocketRoom({});
  for (const std::string_view path : {"/small", "/a", "/small", "/b"}) {
    request(path);
  }
  loop.ctx.config.maxZerocopyPendingBytes = 64U << 20U;
  setSocketRoom({kAll, kAll, kAll, kAll});
  loop.flush();
  EXPECT_FALSE(state.hasPendingOutput());
  EXPECT_GE(loop.ctx.stats.zerocopyBytes.load() - nbBytes, 2U * kBodySize);
}

// The output is cut in several sends, all numbered: their buffers are retained until the last one completes.
TEST_F(ConnectionIoHttp2ZerocopyTest, OutputLargerThanTheRoomOfTheSocketTakesSeveralSends) {
  ConnectionState& state = loop.state();
  const SendBufferRoomGuard smallRoomGuard(100000);
  setSocketRoom({kAll, kAll, 1000});
  loop.flush();
  EXPECT_EQ(loop.ctx.stats.zerocopySends.load(), 3U);
  EXPECT_EQ(loop.ctx.stats.zerocopyBytes.load(), (2U * (100000U + (128U << 10U))) + 1000U);
  EXPECT_TRUE(state.waitingWritable);
  const std::size_t nbRetained = state.zerocopyBuffers.size();
  EXPECT_NE(nbRetained, 0U);

  PushErrQueueNotification(loop.fd(), {.first = 0, .last = 1, .code = 0});
  g_recvmsg_actions.reset();
  EXPECT_EQ(loop.ctx.io.pollZerocopyCompletions(state).nbSends, 2U);
  EXPECT_EQ(state.zerocopyBuffers.size(), nbRetained);
}

// Locked memory exhausted after a first send: what it sent is retained, and the rest copied. The next completion gives
// memory back.
TEST_F(ConnectionIoHttp2ZerocopyTest, ExhaustedLockedMemoryIsTriedAgainOnceASendCompletes) {
  ConnectionState& state = loop.state();
  const SendBufferRoomGuard smallRoomGuard(100000);
  const std::string_view first = nextBody('a');
  SetSendmsgActions(loop.fd(), {IoAction{kAll, 0}, IoAction{-1, error::kNoBufferSpace}, IoAction{1000, 0},
                                IoAction{-1, error::kWouldBlock}, IoAction{-1, error::kWouldBlock}});
  loop.flush();
  EXPECT_EQ(loop.ctx.stats.zerocopySends.load(), 1U);
  EXPECT_EQ(loop.ctx.stats.zerocopyNoBufferSpaceFallbacks.load(), 1U);
  EXPECT_EQ(first, std::string(kBodySize, 'a'));

  // Copied until then.
  write(1000);
  EXPECT_EQ(loop.ctx.stats.zerocopySends.load(), 1U);
  PushErrQueueNotification(loop.fd(), {.first = 0, .last = 0, .code = 0});
  g_recvmsg_actions.reset();
  EXPECT_EQ(loop.ctx.io.pollZerocopyCompletions(state).nbSends, 1U);
  write(1000);
  EXPECT_EQ(loop.ctx.stats.zerocopySends.load(), 2U);
}

// A client may stop reading for as long as a stream may wait for it, longer than the keep-alive timeout.
TEST_F(ConnectionIoHttp2ZerocopyTest, StalledClientWithARequestInProgressIsReset) {
  ConnectionState& state = loop.state();
  loop.ctx.config.http2.streamIdleTimeout = 5 * kDeadlineStep;
  EXPECT_EQ(client.sendHeaders(nextStreamId, http::StatusCode{},
                               HeadersView(std::string_view(":method: POST\r\n:scheme: http\r\n:path: /a\r\n")), false),
            http2::ErrorCode::NoError);
  feedClientOutput();
  write(1000);
  ASSERT_TRUE(state.protocolHandler->hasRequestsInProgress());

  setSocketRoom({});
  // Its upload goes on meanwhile.
  const auto uploadAndCheck = [this] {
    EXPECT_EQ(client.sendData(nextStreamId, std::as_bytes(std::span<const char>("x", 1U)), false),
              http2::ErrorCode::NoError);
    feedClientOutput();
    expireDeadline(true);
  };
  for (int nbChecks = 0; nbChecks < 10; ++nbChecks) {
    if (nbChecks % 5 == 0) {
      g_acked_bytes += 1000;
    }
    uploadAndCheck();
    ASSERT_FALSE(loop.closed());
    EXPECT_FALSE(state.isDrainCloseRequested());
  }
  uploadAndCheck();
  EXPECT_TRUE(loop.closed());
  EXPECT_EQ(loop.ctx.stats.zerocopyResetConnections.load(), 1U);
}

// As over HTTP/1.1 (see ConnectionClosesOnceItsExpirationWritesTheEndOfItsOutput).
TEST_F(ConnectionIoHttp2ZerocopyTest, ConnectionClosesOnceItsExpirationWritesTheEndOfItsOutput) {
  ConnectionState& state = loop.state();
  state.zerocopyEnabled = false;
  write(1000);
  ASSERT_TRUE(state.waitingWritable);
  ASSERT_FALSE(state.protocolHandler->hasRequestsInProgress());
  state.requestDrainAndClose();
  setSocketRoom({kAll, kAll, kAll, kAll, kAll, kAll, kAll, kAll});
  expireDeadline();
  ASSERT_FALSE(loop.closed());
  EXPECT_TRUE(state.isLingering());
}

// Beyond maxZerocopyPendingBytes, or without memory for the send, the bodies are copied by the kernel.
TEST_F(ConnectionIoHttp2ZerocopyTest, BodiesBeyondTheRetainLimitAreCopied) {
  ConnectionState& state = loop.state();
  loop.ctx.config.maxZerocopyPendingBytes = (3U << 20U) / 2U;
  // A single body, whatever the socket takes, then a write of 64 buffers: half of the next one.
  setSocketRoom({kAll, kAll});
  loop.flush();
  EXPECT_EQ(loop.ctx.stats.zerocopySends.load(), 1U);
  EXPECT_LT(loop.ctx.stats.zerocopyBytes.load(), kBodyOutputSize + 1000U);
  EXPECT_EQ(loop.ctx.stats.zerocopyRetainLimitFallbacks.load(), 1U);
  EXPECT_EQ(state.zerocopyBuffers.size(), 2U);
  EXPECT_LT(state.protocolHandler->pendingOutputSize(), 2U * kBodyOutputSize);
  EXPECT_GT(state.protocolHandler->pendingOutputSize(), kBodyOutputSize);

  state.zerocopyBuffers.clear();
  SetSendmsgActions(loop.fd(), {IoAction{-1, error::kNoBufferSpace}, IoAction{-1, error::kWouldBlock}});
  loop.flush();
  EXPECT_EQ(loop.ctx.stats.zerocopyNoBufferSpaceFallbacks.load(), 1U);
  // Not tried again for a while.
  setSocketRoom({kAll, kAll, kAll, kAll});
  loop.flush();
  EXPECT_EQ(loop.ctx.stats.zerocopySends.load(), 1U);
  EXPECT_FALSE(state.hasPendingOutput());
  EXPECT_TRUE(state.zerocopyBuffers.empty());
}
#endif
#endif

}  // namespace aeronet::test
