#include <gtest/gtest.h>

#ifdef AERONET_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#define AERONET_WANT_SOCKET_OVERRIDES
#define AERONET_WANT_READ_WRITE_OVERRIDES

#include "aeronet/chrono-lite.hpp"
#include "aeronet/clock-test-support.hpp"
#include "aeronet/event.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/tcp-connector.hpp"
#include "aeronet/test_echo_server.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/zerocopy-mode.hpp"
#ifdef AERONET_ENABLE_TEST_HOOKS
#include "aeronet/transport-test-hook.hpp"
#endif

using namespace std::chrono_literals;
using namespace aeronet;

namespace {

std::atomic<bool> gPauseNextAcceptedWrite{false};
std::atomic<bool> gAcceptedWriteCompleted{false};
std::atomic<bool> gResumeAcceptedWrite{false};
std::atomic<NativeHandle> gAcceptedFd{kInvalidHandle};

class AcceptedWriteResumeGuard {
 public:
  AcceptedWriteResumeGuard() = default;

  AcceptedWriteResumeGuard(const AcceptedWriteResumeGuard&) = delete;
  AcceptedWriteResumeGuard(AcceptedWriteResumeGuard&&) = delete;
  AcceptedWriteResumeGuard& operator=(const AcceptedWriteResumeGuard&) = delete;
  AcceptedWriteResumeGuard& operator=(AcceptedWriteResumeGuard&&) = delete;

  ~AcceptedWriteResumeGuard() { Resume(); }

  void Resume() noexcept {
    if (_armed) {
      _armed = false;
      gResumeAcceptedWrite.store(true, std::memory_order_release);
      gResumeAcceptedWrite.notify_all();
    }
  }

 private:
  bool _armed{true};
};

class PausingWriteTransport final : public TransportBackend<PausingWriteTransport> {
 public:
  PausingWriteTransport(Transport inner, NativeHandle fd) : _inner(std::move(inner)), _fd(fd) {}

  TransportResult read(char* buf, std::size_t len) {
    TransportResult result = _inner.read(buf, len);
    // Only the connection carrying the CONNECT request publishes its fd: any other accepted connection (e.g. the
    // TestServer readiness probe) must not overwrite it.
    if (std::string_view(buf, result.bytesProcessed).starts_with("CONNECT ")) {
      gAcceptedFd.store(_fd, std::memory_order_release);
    }
    return result;
  }

  TransportResult write(std::string_view data) { return PauseAfterCompletedWrite(_inner.write(data), data.size()); }

  TransportResult write(std::string_view first, std::string_view second) {
    return PauseAfterCompletedWrite(_inner.write(first, second), first.size() + second.size());
  }

  [[nodiscard]] bool handshakeDone() const noexcept { return _inner.handshakeDone(); }
  [[nodiscard]] bool hasPendingReadData() const noexcept { return _inner.hasPendingReadData(); }

 private:
  static TransportResult PauseAfterCompletedWrite(TransportResult result, std::size_t requestedBytes) {
    if (result.want == TransportHint::None && result.bytesProcessed == requestedBytes &&
        gPauseNextAcceptedWrite.exchange(false, std::memory_order_acq_rel)) {
      gAcceptedWriteCompleted.store(true, std::memory_order_release);
      gAcceptedWriteCompleted.notify_all();
      gResumeAcceptedWrite.wait(false, std::memory_order_acquire);
    }
    return result;
  }

  Transport _inner;
  NativeHandle _fd;
};

// Receives the head of the response to a CONNECT request, byte per byte so that no tunnel byte is consumed: a 2xx
// response has no content, the tunnel bytes directly follow its head.
std::string RecvConnectResponseHead(NativeHandle fd, std::chrono::milliseconds timeout) {
  test::setRecvTimeout(fd, timeout);
  std::string head;
  while (!head.ends_with(http::DoubleCRLF)) {
    char ch;
    if (::recv(fd, &ch, 1, 0) != 1) {
      break;
    }
    head.push_back(ch);
  }
  return head;
}

void AllowConnectHost(test::TestServer& server, std::string_view host) {
  server.postConfigUpdate([host](HttpServerConfig& cfg) { cfg.withConnectAllowlist({host}); });
}

class HttpConnectDefaultConfig : public ::testing::Test {
 protected:
  test::TestServer ts;
  test::ClientConnection client{ts.port()};
  NativeHandle fd{client.fd()};
};

}  // namespace

#ifdef AERONET_ENABLE_TEST_HOOKS

namespace {

bool WaitForSocketData(NativeHandle fd, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    char byte;
#ifdef AERONET_WINDOWS
    const auto received = ::recv(fd, &byte, 1, MSG_PEEK);
#else
    const auto received = ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
#endif
    if (received > 0) {
      return true;
    }
    std::this_thread::sleep_for(1ms);
  }
  return false;
}

bool WaitForFlag(const std::atomic<bool>& flag, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (flag.load(std::memory_order_acquire)) {
      return true;
    }
    std::this_thread::sleep_for(1ms);
  }
  return false;
}

// Runs on the server thread right after accept4() (accept() on macOS), so the last accepted fd is this connection's fd.
// Sampling it later (e.g. on the first read) is racy: another accept() can update the process-wide value in between.
Transport PauseAcceptedWriteCompletion(Transport transport) {
  const NativeHandle fd = test::g_last_accepted_fd.load(std::memory_order_acquire);
  return Transport(std::make_unique<PausingWriteTransport>(std::move(transport), fd));
}

}  // namespace

TEST(HttpConnectTunnelScheduling, ForwardsDataArrivingAsConnectResponseCompletes) {
  gPauseNextAcceptedWrite.store(true, std::memory_order_release);
  gAcceptedWriteCompleted.store(false, std::memory_order_release);
  gResumeAcceptedWrite.store(false, std::memory_order_release);
  gAcceptedFd.store(kInvalidHandle, std::memory_order_release);
  test::ScopedTransportDecorator decorator(&PauseAcceptedWriteCompletion);

  test::TestServer server(HttpServerConfig(), RouterConfig(), 1s);
  // Destroy this before the server so an assertion cannot leave its event loop
  // paused while TestServer waits for the server thread to stop.
  AcceptedWriteResumeGuard resumeGuard;
  AllowConnectHost(server, "127.0.0.1");
  auto echoSrv = test::startEchoServer();
  test::ClientConnection tunnelClient(server.port());

  const std::string request =
      "CONNECT 127.0.0.1:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
  constexpr std::string_view payload = "data-arriving-as-200-completes";
  test::sendAll(tunnelClient.fd(), request, 1s);
  if (!WaitForFlag(gAcceptedWriteCompleted, 1s)) {
    resumeGuard.Resume();
    FAIL() << "CONNECT response write did not reach the completion pause";
    return;
  }

  const std::string response = RecvConnectResponseHead(tunnelClient.fd(), 1s);
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  test::sendAll(tunnelClient.fd(), payload, 1s);
  const NativeHandle acceptedFd = gAcceptedFd.load(std::memory_order_acquire);
  EXPECT_NE(acceptedFd, kInvalidHandle);
  EXPECT_TRUE(WaitForSocketData(acceptedFd, 1s));
  resumeGuard.Resume();

  EXPECT_EQ(test::recvWithTimeout(tunnelClient.fd(), 1s, payload.size()), payload);
}

TEST(HttpConnectTunnelCleanup, ClientTransportReadErrorClosesTunnel) {
  test::QueueResetGuard readActionsGuard(test::g_read_actions);
  gPauseNextAcceptedWrite.store(false, std::memory_order_release);
  gAcceptedFd.store(kInvalidHandle, std::memory_order_release);
  test::ScopedTransportDecorator decorator(&PauseAcceptedWriteCompletion);
  test::TestServer server;
  AllowConnectHost(server, "127.0.0.1");
  auto echoSrv = test::startEchoServer();
  test::ClientConnection tunnelClient(server.port());

  const std::string request =
      "CONNECT 127.0.0.1:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
  test::sendAll(tunnelClient.fd(), request, 1s);
  const std::string response = RecvConnectResponseHead(tunnelClient.fd(), 1s);
  ASSERT_TRUE(response.starts_with("HTTP/1.1 200")) << response;

  const NativeHandle serverClientFd = gAcceptedFd.load(std::memory_order_acquire);
  ASSERT_NE(serverClientFd, kInvalidHandle);
  test::SetReadActions(serverClientFd, {{-1, ECONNRESET}});
  test::sendAll(tunnelClient.fd(), "trigger-read-error", 1s);

  EXPECT_TRUE(test::WaitForPeerClose(tunnelClient.fd(), 2s));
}

#endif  // AERONET_ENABLE_TEST_HOOKS

TEST_F(HttpConnectDefaultConfig, ForwardsTunnelDataCoalescedWithConnectHead) {
  auto echoSrv = test::startEchoServer();
  AllowConnectHost(ts, "127.0.0.1");

  constexpr std::string_view payload = "coalesced-first-tunnel-payload";
  const std::string request = "CONNECT 127.0.0.1:" + std::to_string(echoSrv.port) +
                              " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n" + std::string(payload);
  test::sendAll(fd, request, 1s);

  std::string received = RecvConnectResponseHead(fd, 1s);
  EXPECT_TRUE(received.starts_with("HTTP/1.1 200")) << received;
  if (!received.contains(payload)) {
    received += test::recvWithTimeout(fd, 1s, payload.size());
  }
  EXPECT_TRUE(received.ends_with(payload)) << received;
}

TEST(HttpConnectHeaderReadTimeout, TunnelOutlivesHeaderReadTimeout) {
  // The header read timeout bounds the reception of a request head: the tunnel bytes, read by the relay on both ends of
  // the tunnel, do not start it.
  static constexpr auto kHeaderReadTimeout = 50ms;
  test::TestServer server(HttpServerConfig{}.withHeaderReadTimeout(kHeaderReadTimeout).withPollInterval(5ms));
  AllowConnectHost(server, "127.0.0.1");
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("alive"); });
  auto echoSrv = test::startEchoServer();

  {
    test::ClientConnection tunnelClient(server.port());
    const std::string request =
        "CONNECT 127.0.0.1:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    test::sendAll(tunnelClient.fd(), request, 1s);
    const std::string head = RecvConnectResponseHead(tunnelClient.fd(), 1s);
    ASSERT_TRUE(head.starts_with("HTTP/1.1 200")) << head;

    for (const std::string_view payload : {"before-the-header-timeout", "after-the-header-timeout"}) {
      test::sendAll(tunnelClient.fd(), payload, 1s);
      EXPECT_EQ(test::recvWithTimeout(tunnelClient.fd(), 1s, payload.size()), payload);
      std::this_thread::sleep_for(kHeaderReadTimeout * 3);
    }
  }

  // Closing the tunnel left the server consistent.
  EXPECT_TRUE(test::simpleGet(server.port(), "/").starts_with("HTTP/1.1 200"));
}

TEST_F(HttpConnectDefaultConfig, CoalescedDataWriteErrorClosesTunnel) {
  test::QueueResetGuard connectActionsGuard(test::g_connect_actions);
  AllowConnectHost(ts, "127.0.0.1");

  // Report a successful upstream connect without actually connecting the socket. The coalesced tunnel payload then
  // reaches the direct forwarding path and deterministically fails with ENOTCONN.
  test::PushConnectAction({0, 0});
  const std::string request = "CONNECT 127.0.0.1:9 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\ncoalesced-write-error";
  test::sendAll(fd, request, 1s);

  const std::string response = RecvConnectResponseHead(fd, 1s);
  EXPECT_TRUE(response.empty() || response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(test::WaitForPeerClose(fd, 2s));
}

// A large tunnel payload creates natural upstream backpressure and partial writes.
// The server must buffer every unwritten suffix, request writable events, and
// eventually forward the complete payload.
TEST_F(HttpConnectDefaultConfig, PartialWriteForwardsRemainingBytes) {
  // Use the test helper to start an echo server on loopback (returns ephemeral port).
  auto echoSrv = test::startEchoServer();
  AllowConnectHost(ts, "127.0.0.1");

  // Build CONNECT request to our upstream
  std::string req = "CONNECT 127.0.0.1:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
  ASSERT_GT(fd, 0);
  test::sendAll(fd, req, std::chrono::milliseconds{10000});
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{20000});
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));

  // Now send data through the tunnel and expect echo
  std::string_view simpleHello = "hello-tunnel";
  test::sendAll(fd, simpleHello, std::chrono::milliseconds{10000});
  auto echoedHello = test::recvWithTimeout(fd, std::chrono::milliseconds{20000}, simpleHello.size());
  EXPECT_EQ(echoedHello, simpleHello);

  // Send payload that upstream will partially echo
#ifdef AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS
  // We need a much smaller payload here otherwise the tests takes too long with additional memory checks
  std::string payload(1UL << 20U, 'a');
#else
  std::string payload(16UL << 20U, 'a');
#endif
  // The payload is received while it is sent: a client sending everything first would need every buffer on the way to
  // hold it (sockets, and the tunnel buffers of the server bounded by maxOutboundBufferBytes), which the smaller socket
  // buffers of macOS do not: the echo server gives up on a peer that does not read it for a while.
  std::atomic<bool> payloadSent{false};
  std::jthread sender([this, &payload, &payloadSent] {
    try {
      test::sendAll(fd, payload, std::chrono::milliseconds{10000});
      payloadSent.store(true, std::memory_order_release);
    } catch (const std::exception& ex) {
      log::error("Failed to send the payload through the tunnel: {}", ex.what());
    }
  });

  // Wait to receive the full payload (some arrives quickly, remainder after upstream sleeps)
  auto echoed = test::recvWithTimeout(fd, std::chrono::milliseconds{20000}, payload.size());
  sender.join();
  EXPECT_TRUE(payloadSent.load(std::memory_order_acquire));
  EXPECT_TRUE(echoed.starts_with("aaaaaaaaaaaaaaaaaa"));
  EXPECT_TRUE(echoed.ends_with("aaaaaaaaaaaaaaaaaa"));
  EXPECT_EQ(echoed.size(), payload.size());
  EXPECT_TRUE(echoed.contains(payload));

#if AERONET_WANT_SYS_OVERRIDES
  // now simulate some epoll mod failures, server should be able to recover from these
  test::EventLoopHookGuard guard;
  test::FailAllEpollCtlMod(EACCES);
  try {
    // Backpressure, hence the failing epoll_ctl MOD, is reached well before this timeout: it only ends the send once
    // the server stopped reading.
    test::sendAll(fd, payload, 500ms);
    // Get out of the recv as soon as we receive some data to decrease the unit test time, but don't assert anything
    // here
    test::recvWithTimeout(fd, 100ms, 16UL);
  } catch (const std::exception& ex) {
    // The server may close the tunnel when epoll_ctl MOD fails (requestDrainAndClose),
    // causing sendAll to hit ECONNRESET/timeout. This is acceptable degradation behavior;
    // the test verifies the server stays alive (subsequent tests still pass), not that
    // tunneled data survives fault injection.
    log::error("Caught exception during send/recv with epoll_ctl MOD failures: {}", ex.what());
  }
#endif
}

// A write to a target that closed its connection fails (EPIPE) rather than raising SIGPIPE, which would terminate the
// server: the upstream sockets of the tunnels carry SO_NOSIGPIPE on macOS, MSG_NOSIGNAL being used elsewhere.
TEST(HttpConnectUpstreamSocket, WriteToAClosedTargetFailsWithoutSigpipe) {
  ConnectResult upstream;
  {
    const auto target = test::startEchoServer();
    char host[] = "127.0.0.1";
    upstream = ConnectTCP(std::span<char>(host, sizeof(host) - 1U), target.port, AF_INET, 5000);
  }  // the target closed its connection
  ASSERT_EQ(upstream.status, ConnectResult::Status::Connected);
  Transport transport(upstream.cnx.fd());
  // The first writes may succeed: the target answers them with a reset.
  TransportResult result;
  for (const auto deadline = std::chrono::steady_clock::now() + 5s;
       result.want != TransportHint::Error && std::chrono::steady_clock::now() < deadline;
       std::this_thread::sleep_for(1ms)) {
    result = transport.write("x");
  }
  EXPECT_EQ(result.want, TransportHint::Error);
}

namespace {

// A tunnel endpoint that does not read makes the server stop reading the other endpoint, which then waits in the
// kernel socket buffers (slowing its sender down) instead of being buffered by the server, here up to the whole flow.
constexpr std::size_t kTunnelFloodBytes = 256UL << 20U;
// The bytes a stalled tunnel holds: the server ends of the connections have socket buffers up to the tcp_rmem /
// tcp_wmem maxima, whatever the size of the test ends.
constexpr std::size_t kTunnelBufferedBound = 96UL << 20U;
constexpr int kTestEndBufferSize = 256 * 1024;

}  // namespace

TEST_F(HttpConnectDefaultConfig, ClientNotReadingStopsReadingTheUpstream) {
  test::LoopbackPeer upstream(kTestEndBufferSize);
  AllowConnectHost(ts, "127.0.0.1");
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.maxOutboundBufferBytes = 256UL << 10U; });

  test::ClientConnection slowClient(ts.port(), 500ms, kTestEndBufferSize);
  test::sendAll(slowClient.fd(),
                "CONNECT 127.0.0.1:" + std::to_string(upstream.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  ASSERT_TRUE(RecvConnectResponseHead(slowClient.fd(), 5000ms).starts_with("HTTP/1.1 200"));

  const NativeHandle upstreamFd = upstream.accept();
  const std::size_t written = test::WriteUntilStalled(upstreamFd, kTunnelFloodBytes);
  log::info("Upstream wrote {} bytes before stalling", written);
  EXPECT_LT(written, kTunnelBufferedBound);

  // Once the client reads, the relay resumes until every byte reached it.
  EXPECT_EQ(test::ReceiveAndDiscard(slowClient.fd(), written, 30s), written);
}

// A target ending its side (TCP FIN) after its last bytes half-closes the connection of the client: the client reads
// these bytes, then the end of its input, and may still send to the target.
TEST_F(HttpConnectDefaultConfig, TargetEndingItsSideHalfClosesTheClient) {
  test::LoopbackPeer upstream;
  AllowConnectHost(ts, "127.0.0.1");
  test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(upstream.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  ASSERT_TRUE(RecvConnectResponseHead(fd, 5000ms).starts_with("HTTP/1.1 200"));
  const NativeHandle upstreamFd = upstream.accept();

  constexpr std::string_view kReply = "sent-before-the-end-of-the-target";
  test::sendAll(upstreamFd, kReply);
  ASSERT_TRUE(ShutdownWrite(upstreamFd));
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(fd, 5s);
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
  EXPECT_EQ(received.data, kReply);

  constexpr std::string_view kLate = "sent-after-the-end-of-the-target";
  test::sendAll(fd, kLate);
  EXPECT_EQ(test::recvWithTimeout(upstreamFd, 2000ms, kLate.size()), kLate);
}

TEST_F(HttpConnectDefaultConfig, UpstreamNotReadingStopsReadingTheClient) {
  test::LoopbackPeer upstream(kTestEndBufferSize);
  AllowConnectHost(ts, "127.0.0.1");
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.maxOutboundBufferBytes = 256UL << 10U; });

  test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(upstream.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  ASSERT_TRUE(RecvConnectResponseHead(fd, 5000ms).starts_with("HTTP/1.1 200"));

  const NativeHandle upstreamFd = upstream.accept();
  ASSERT_TRUE(SetNonBlocking(fd));
  const std::size_t written = test::WriteUntilStalled(fd, kTunnelFloodBytes);
  log::info("Client wrote {} bytes before stalling", written);
  EXPECT_LT(written, kTunnelBufferedBound);

  // Once the upstream reads, the relay resumes until every byte reached it.
  EXPECT_EQ(test::ReceiveAndDiscard(upstreamFd, written, 30s), written);
}

// The connection to the target failing when it takes bytes again closes the tunnel: the ones buffered for it are lost.
TEST_F(HttpConnectDefaultConfig, FailureToWriteTheBufferedBytesClosesTheTunnel) {
  test::QueueResetGuard writeActionsGuard(test::g_write_actions);
  test::LoopbackPeer upstream(kTestEndBufferSize);
  AllowConnectHost(ts, "127.0.0.1");
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.maxOutboundBufferBytes = 256UL << 10U; });

  test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(upstream.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  ASSERT_TRUE(RecvConnectResponseHead(fd, 5000ms).starts_with("HTTP/1.1 200"));
  const int serverFd = test::g_last_connect_fd.load(std::memory_order_acquire);
  const NativeHandle upstreamFd = upstream.accept();
  ASSERT_TRUE(SetNonBlocking(fd));
  const std::size_t written = test::WriteUntilStalled(fd, kTunnelFloodBytes);

  test::SetWriteActions(serverFd, {{-1, EPIPE}});
  EXPECT_LT(test::ReceiveAndDiscard(upstreamFd, written, 30s), written);
  ASSERT_NE(test::PollSocket(fd, EventIn, 5s), 0U);
  EXPECT_TRUE(test::WaitForPeerClose(fd, 2s));
}

// A relay reads at most maxOutboundBufferBytes before forwarding them. Below the read budget of an event, it reads
// again until its socket is drained: no event reports the bytes left in it, their sender waiting for them to be
// relayed.
TEST_F(HttpConnectDefaultConfig, BurstAboveTheOutboundLimitIsRelayedWhole) {
  test::LoopbackPeer upstream(kTestEndBufferSize);
  AllowConnectHost(ts, "127.0.0.1");
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.maxOutboundBufferBytes = 16UL << 10U;
    cfg.maxPerEventReadBytes = 128UL << 10U;
  });

  test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(upstream.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  ASSERT_TRUE(RecvConnectResponseHead(fd, 5000ms).starts_with("HTTP/1.1 200"));
  const NativeHandle upstreamFd = upstream.accept();

  // One loopback segment on Linux: the whole burst is in the socket when the relay reads it.
  const std::string burst(48UL << 10U, 'b');
  test::sendAll(fd, burst);
  EXPECT_EQ(test::ReceiveAndDiscard(upstreamFd, burst.size(), 2s), burst.size());
  test::sendAll(upstreamFd, burst);
  EXPECT_EQ(test::ReceiveAndDiscard(fd, burst.size(), 2s), burst.size());
}

TEST_F(HttpConnectDefaultConfig, ConnectResponseHasNoContent) {
  auto echoSrv = test::startEchoServer();
  AllowConnectHost(ts, "127.0.0.1");

  test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(head.starts_with("HTTP/1.1 200")) << head;
  // RFC 9110 §9.3.6: no Content-Length (nor content) in a 2xx response to CONNECT.
  EXPECT_FALSE(head.contains("content-length")) << head;
  EXPECT_FALSE(head.contains("content-type")) << head;

  // The first bytes received after the head are the tunneled ones.
  constexpr std::string_view payload = "first-tunnel-bytes";
  test::sendAll(fd, payload);
  EXPECT_EQ(test::recvWithTimeout(fd, 2000ms, payload.size()), payload);
}

TEST_F(HttpConnectDefaultConfig, HostNameTargetIsResolvedInBackground) {
  auto echoSrv = test::startLocalhostEchoServer();
  AllowConnectHost(ts, "localhost");

  // Tunnel bytes coalesced with the CONNECT head wait in the input buffer while the host name is resolved.
  constexpr std::string_view payload = "sent-with-the-connect-head";
  test::sendAll(fd, "CONNECT localhost:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: localhost\r\n\r\n" +
                        std::string(payload));
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(head.starts_with("HTTP/1.1 200")) << head;
  EXPECT_EQ(test::recvWithTimeout(fd, 2000ms, payload.size()), payload);

  constexpr std::string_view secondPayload = "sent-after-the-response";
  test::sendAll(fd, secondPayload);
  EXPECT_EQ(test::recvWithTimeout(fd, 2000ms, secondPayload.size()), secondPayload);
}

// A CONNECT request pipelined behind a served request, from the same input: the tunnel bytes coalesced with it are
// forwarded once its target is resolved, the served request not being forwarded nor answered again.
TEST_F(HttpConnectDefaultConfig, PipelinedHostNameTargetIsResolvedInBackground) {
  auto echoSrv = test::startLocalhostEchoServer();
  AllowConnectHost(ts, "localhost");
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeNoContent); });

  constexpr std::string_view payload = "sent-with-the-connect-head";
  test::sendAll(fd, "GET /served HTTP/1.1\r\nHost: localhost\r\n\r\nCONNECT localhost:" + std::to_string(echoSrv.port) +
                        " HTTP/1.1\r\nHost: localhost\r\n\r\n" + std::string(payload));
  const std::string servedHead = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(servedHead.starts_with("HTTP/1.1 204")) << servedHead;
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(head.starts_with("HTTP/1.1 200")) << head;
  EXPECT_EQ(test::recvWithTimeout(fd, 2000ms, payload.size()), payload);

  constexpr std::string_view secondPayload = "sent-after-the-response";
  test::sendAll(fd, secondPayload);
  EXPECT_EQ(test::recvWithTimeout(fd, 2000ms, secondPayload.size()), secondPayload);
}

TEST_F(HttpConnectDefaultConfig, PipelinedUnresolvedTargetIsRefused) {
  AllowConnectHost(ts, "no-such-host.example.invalid");
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeNoContent); });

  test::sendAll(fd,
                "GET /served HTTP/1.1\r\nHost: localhost\r\n\r\n"
                "CONNECT no-such-host.example.invalid:80 HTTP/1.1\r\nHost: no-such-host.example.invalid\r\n\r\n");
  const std::string servedHead = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(servedHead.starts_with("HTTP/1.1 204")) << servedHead;
  // 502 once the resolution failed (504 if it did not complete in the keep-alive timeout).
  const std::string resp = test::recvUntilClosed(fd);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 50")) << resp;
  EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
}

TEST_F(HttpConnectDefaultConfig, Ipv6TargetInBrackets) {
  AllowConnectHost(ts, "::1");
  // Whether the connection succeeds depends on the IPv6 support of the host, but the target is valid and allowed.
  test::sendAll(fd, "CONNECT [::1]:9 HTTP/1.1\r\nHost: [::1]:9\r\n\r\n");
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  EXPECT_TRUE(head.starts_with("HTTP/1.1 200") || head.starts_with("HTTP/1.1 502")) << head;
}

#if AERONET_WANT_SYS_OVERRIDES
TEST_F(HttpConnectDefaultConfig, SlowResolutionDoesNotBlockTheEventLoop) {
  auto echoSrv = test::startLocalhostEchoServer();
  AllowConnectHost(ts, "localhost");
  // The keep-alive timeout bounds the resolution.
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withKeepAliveTimeout(3s); });
  ts.router().setPath(http::Method::GET, "/hello",
                      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, "world"); });

  // The resolution lasts until the test lets it complete: a blocked event loop would not serve the other connection
  // meanwhile.
  const test::GetAddrInfoHold getAddrInfoHold;
  test::sendAll(fd, "CONNECT localhost:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
  ASSERT_TRUE(test::WaitForHeldGetAddrInfoCalls(1));

  // Another connection is served while the CONNECT target is being resolved.
  const std::string hello = test::simpleGet(ts.port(), "/hello");
  EXPECT_TRUE(hello.starts_with("HTTP/1.1 200 ")) << hello;
  // The CONNECT request, read before, is answered once its target is resolved, not before.
  EXPECT_EQ(test::PollSocket(fd, EventIn, 0ms), 0);

  test::ReleaseGetAddrInfoCalls();
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  EXPECT_TRUE(head.starts_with("HTTP/1.1 200 ")) << head;
}

TEST_F(HttpConnectDefaultConfig, UnresolvedTargetIsAnswered504AfterKeepAliveTimeout) {
  AllowConnectHost(ts, "localhost");
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withKeepAliveTimeout(300ms); });
  // The connection of the fixture, idle since its accept, may have exceeded the new keep-alive timeout already.
  test::ClientConnection cnx(ts.port());
  const NativeHandle cnxFd = cnx.fd();

  test::GetAddrInfoDelayGuard getAddrInfoDelayGuard(3000);
  const auto start = std::chrono::steady_clock::now();
  test::sendAll(cnxFd, "CONNECT localhost:9 HTTP/1.1\r\nHost: localhost\r\n\r\n");
  const std::string head = RecvConnectResponseHead(cnxFd, 5000ms);
  EXPECT_TRUE(head.starts_with("HTTP/1.1 504 ")) << head;
  EXPECT_LT(std::chrono::steady_clock::now() - start, 2500ms);
  EXPECT_TRUE(test::WaitForPeerClose(cnxFd, 2s));
}

// The keep-alive timeout bounds the resolution from the CONNECT request, not from before the handler it waited for.
TEST_F(HttpConnectDefaultConfig, SlowSynchronousHandlerDoesNotShortenTheResolution) {
  static constexpr std::chrono::milliseconds kKeepAliveTimeout{200};
  static constexpr std::chrono::milliseconds kHandlerDuration{250};
  const test::TimeSkip timeSkip;
  AllowConnectHost(ts, "localhost");
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withKeepAliveTimeout(kKeepAliveTimeout); });
  ts.router().setDefault([](const HttpRequestView&) {
    test::TimeSkip::Advance(kHandlerDuration);
    return HttpResponse(http::StatusCodeNoContent);
  });

  // The resolution never completes: only the keep-alive timeout can answer the CONNECT request.
  const test::GetAddrInfoHold getAddrInfoHold;
  test::ClientConnection cnx(ts.port());
  const auto sendTp = std::chrono::steady_clock::now();
  test::sendAll(cnx.fd(),
                "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\nCONNECT localhost:9 HTTP/1.1\r\nHost: localhost\r\n\r\n");
  const std::string slowHead = RecvConnectResponseHead(cnx.fd(), 5000ms);
  ASSERT_TRUE(slowHead.starts_with("HTTP/1.1 204 ")) << slowHead;
  const std::string head = RecvConnectResponseHead(cnx.fd(), 5000ms);
  EXPECT_TRUE(head.starts_with("HTTP/1.1 504 ")) << head;
  EXPECT_GE(std::chrono::steady_clock::now() - sendTp, kHandlerDuration + kKeepAliveTimeout);
}

#ifdef AERONET_LINUX
TEST_F(HttpConnectDefaultConfig, TooManyUnresolvedTargetsAreAnswered503) {
  // A server thread lets at most 256 CONNECT requests wait for the resolution of their target (see
  // TunnelManager::kMaxPendingTunnels): the next ones are refused right away.
  static constexpr std::size_t kMaxPendingTunnels = 256;
  AllowConnectHost(ts, "localhost");
  // A late server has them all to accept, and waitForReceivedInput() only waits for one accept batch.
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxAcceptBatchSize(kMaxPendingTunnels); });
  const std::string request = "CONNECT localhost:9 HTTP/1.1\r\nHost: localhost\r\n\r\n";

  const test::GetAddrInfoHold getAddrInfoHold;
  std::vector<test::ClientConnection> waitingClients;
  waitingClients.reserve(kMaxPendingTunnels);
  for (std::size_t idx = 0; idx < kMaxPendingTunnels; ++idx) {
    test::sendAll(waitingClients.emplace_back(ts.port()).fd(), request);
  }
  ts.waitForReceivedInput();

  test::sendAll(fd, request);
  const std::string head = RecvConnectResponseHead(fd, 1500ms);  // well before the keep-alive timeout of the others
  EXPECT_TRUE(head.starts_with("HTTP/1.1 503 ")) << head;
}
#endif

TEST_F(HttpConnectDefaultConfig, ClientClosingDuringResolutionCancelsTheTunnel) {
  auto echoSrv = test::startLocalhostEchoServer();
  AllowConnectHost(ts, "localhost");
  std::atomic<int> nbTunnels{0};
  ts.server.setMetricsCallback([&nbTunnels](const RequestMetrics& metrics) {
    if (metrics.method == http::Method::CONNECT) {
      nbTunnels.fetch_add(1);
    }
  });

  const std::string request =
      "CONNECT localhost:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
  const test::GetAddrInfoHold getAddrInfoHold;
  {
    test::ClientConnection leaving(ts.port());
    test::sendAll(leaving.fd(), request);
    ASSERT_TRUE(test::WaitForHeldGetAddrInfoCalls(1));
  }
  ts.waitForReceivedInput();  // the server noticed the client leaving

  // The resolution completes for a closed connection, and is ignored: only the next client gets a tunnel, its target
  // resolved after the one of the client that left.
  test::ReleaseGetAddrInfoCalls();
  test::sendAll(fd, request);
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  EXPECT_TRUE(head.starts_with("HTTP/1.1 200")) << head;
  ts.server.setMetricsCallback({});
  ts.waitForReceivedInput();  // the callback is not called anymore
  EXPECT_EQ(nbTunnels.load(), 1);
}

// A client closing its connection with its request, both read in the same event: its target is not even resolved.
TEST_F(HttpConnectDefaultConfig, ClientClosingWithItsRequestIsClosedRightAway) {
  AllowConnectHost(ts, "localhost");
  test::EventLoopBlocker blocker;
  ts.router().setPath(http::Method::GET, "/block-loop", blocker.handler());
  const test::GetAddrInfoHold getAddrInfoHold;
  test::ClientConnection blockerCnx(ts.port());
  test::sendAll(blockerCnx.fd(), "GET /block-loop HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  blocker.runWhileBlocked([this] {
    test::sendAll(fd, "CONNECT localhost:9 HTTP/1.1\r\nHost: localhost\r\n\r\n");
    ASSERT_EQ(::shutdown(fd, SHUT_WR), 0);
  });
  EXPECT_TRUE(test::recvUntilClosed(blockerCnx.fd()).ends_with("blocked"));
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(fd, 2s);
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
  EXPECT_EQ(received.data, "");
  EXPECT_FALSE(test::WaitForHeldGetAddrInfoCalls(1, 0ms));
}

// A client half-closing while the event loop is busy, the resolution of its CONNECT target completing meanwhile. The
// tunnel started with the end of its input, while the connection to the target (refusing it) was failing: relaying
// that end closed both connections, the closed client connection being used next (a crash).
TEST_F(HttpConnectDefaultConfig, ClientHalfClosingWhileItsTargetIsResolvedAndRefused) {
  const test::RefusingPort target;
  AllowConnectHost(ts, "localhost");
  test::EventLoopBlocker blocker;
  ts.router().setPath(http::Method::GET, "/block-loop", blocker.handler());
  ts.router().setPath(http::Method::GET, "/hello",
                      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, "world"); });

  const test::GetAddrInfoHold getAddrInfoHold;
  test::sendAll(fd, "CONNECT localhost:" + std::to_string(target.port()) + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
  ASSERT_TRUE(test::WaitForHeldGetAddrInfoCalls(1));
  test::ClientConnection blockerCnx(ts.port());
  test::sendAll(blockerCnx.fd(), "GET /block-loop HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  blocker.runWhileBlocked([this] {
    test::ReleaseGetAddrInfoCalls();
    std::this_thread::sleep_for(50ms);  // the resolution completes meanwhile
    ASSERT_EQ(::shutdown(fd, SHUT_WR), 0);
  });
  EXPECT_TRUE(test::recvUntilClosed(blockerCnx.fd()).ends_with("blocked"));
  // Closed (the client leaving while its tunnel is pending), or answered 502: never 200.
  const std::string resp = test::recvUntilClosed(fd, 5s);
  EXPECT_TRUE(resp.empty() || resp.starts_with("HTTP/1.1 502")) << resp;
  EXPECT_TRUE(test::simpleGet(ts.port(), "/hello").starts_with("HTTP/1.1 200"));
}
#endif

TEST_F(HttpConnectDefaultConfig, NumericTargetConnectFailureReturns502) {
  test::QueueResetGuard connectActionsGuard(test::g_connect_actions);
  AllowConnectHost(ts, "127.0.0.1");
  test::PushConnectAction({-1, ECONNREFUSED});
  test::sendAll(fd, "CONNECT 127.0.0.1:9 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  const std::string resp = RecvConnectResponseHead(fd, 1000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 502")) << resp;
}

// A target refusing the connection in progress is answered 502, its address numeric or a host name: the 200 response
// waits for the connection to succeed. It was sent first, the 502 following it as tunnel bytes.
TEST_F(HttpConnectDefaultConfig, RefusingTargetIsOnlyAnswered502) {
  const test::RefusingPort target;
  AllowConnectHost(ts, "*");
  for (const std::string host : {"127.0.0.1", "localhost"}) {
    SCOPED_TRACE(host);
    test::ClientConnection cnx(ts.port());
    test::sendAll(cnx.fd(), Format("CONNECT {}:{} HTTP/1.1\r\nHost: {} \r\n\r\n", host, target.port(), host));
    const std::string resp = test::recvUntilClosed(cnx.fd(), 5s);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 502")) << resp;
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  }
}

// The connection to a resolved target may complete right away: the tunnel is then established at once.
TEST_F(HttpConnectDefaultConfig, ResolvedTargetConnectedRightAway) {
  test::QueueResetGuard connectActionsGuard(test::g_connect_actions);
  AllowConnectHost(ts, "localhost");
  // Report a successful connect without connecting the socket: the tunnel bytes, forwarded, fail with ENOTCONN.
  test::PushConnectAction({0, 0});
  test::sendAll(fd, "CONNECT localhost:9 HTTP/1.1\r\nHost: localhost\r\n\r\ncoalesced-write-error");
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  EXPECT_TRUE(head.empty() || head.starts_with("HTTP/1.1 200")) << head;
  EXPECT_TRUE(test::WaitForPeerClose(fd, 2s));
}

#ifdef AERONET_LINUX
// The CONNECT request is answered once the connection to its target is established, its connection reading nothing
// meanwhile: the tunnel bytes sent with the request are forwarded then.
TEST_F(HttpConnectDefaultConfig, ConnectResponseWaitsForTheConnectionToTheTarget) {
  test::StalledListener target;
  AllowConnectHost(ts, "127.0.0.1");
  constexpr std::string_view payload = "sent-with-the-connect-head";
  test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(target.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n" +
                        std::string(payload));
  ASSERT_TRUE(test::WaitForConnectionInProgress(target.port(), true, 5s));
  ts.waitForReceivedInput();
  EXPECT_EQ(test::recvWithTimeout(fd, 1ms), "");
  const NativeHandle upstream = target.release(5s);
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(head.starts_with("HTTP/1.1 200")) << head;
  EXPECT_EQ(test::recvWithTimeout(upstream, 2000ms, payload.size()), payload);
  constexpr std::string_view reply = "sent-by-the-target";
  test::sendAll(upstream, reply);
  EXPECT_EQ(test::recvWithTimeout(fd, 2000ms, reply.size()), reply);
}

// A client leaving while the connection to its target is in progress closes that connection: no tunnel is
// established, nor reported to the metrics.
TEST_F(HttpConnectDefaultConfig, ClientClosingWhileItsTargetConnectsCancelsTheTunnel) {
  test::StalledListener target;
  AllowConnectHost(ts, "127.0.0.1");
  ts.router().setPath(http::Method::GET, "/hello",
                      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, "world"); });
  std::atomic<int> nbTunnels{0};
  ts.server.setMetricsCallback([&nbTunnels](const RequestMetrics& metrics) {
    if (metrics.method == http::Method::CONNECT) {
      nbTunnels.fetch_add(1);
    }
  });

  {
    test::ClientConnection leaving(ts.port());
    test::sendAll(leaving.fd(),
                  "CONNECT 127.0.0.1:" + std::to_string(target.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    ASSERT_TRUE(test::WaitForConnectionInProgress(target.port(), true, 5s));
  }
  EXPECT_TRUE(test::simpleGet(ts.port(), "/hello").starts_with("HTTP/1.1 200"));
  // The connection in progress was closed with the client: it never comes, not even once its SYN would have been
  // retransmitted (the kernel retransmits the SYN of a socket in progress only).
  EXPECT_TRUE(test::WaitForConnectionInProgress(target.port(), false, 5s));
  ts.server.setMetricsCallback({});
  EXPECT_EQ(nbTunnels.load(), 0);
}

// Same for a client closing its connection with its request, both read in the same event: its target numeric, the
// connection to it was kept in progress (until the connect timeout of the system), no later event reporting the close.
TEST_F(HttpConnectDefaultConfig, ClientClosingWithItsRequestToAConnectingTargetIsClosedRightAway) {
  test::StalledListener target;
  AllowConnectHost(ts, "127.0.0.1");
  test::EventLoopBlocker blocker;
  ts.router().setPath(http::Method::GET, "/block-loop", blocker.handler());
  test::ClientConnection blockerCnx(ts.port());
  test::sendAll(blockerCnx.fd(), "GET /block-loop HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  blocker.runWhileBlocked([this, &target] {
    test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(target.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    ASSERT_EQ(::shutdown(fd, SHUT_WR), 0);
  });
  EXPECT_TRUE(test::recvUntilClosed(blockerCnx.fd()).ends_with("blocked"));
  EXPECT_TRUE(test::WaitForPeerClose(fd, 500ms));
  EXPECT_TRUE(test::WaitForConnectionInProgress(target.port(), false, 2s));
}

namespace {

// Sends the CONNECT request of 'fd' to 'target', and returns the socket of the connection of 'server' to it (in
// progress), once registered by the server.
int SendConnectToStalledTarget(test::TestServer& server, NativeHandle fd, const test::StalledListener& target) {
  test::g_last_connect_fd.store(-1, std::memory_order_release);
  test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(target.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  int upstreamFd = -1;
  for (const auto deadline = std::chrono::steady_clock::now() + 2s;
       upstreamFd == -1 && std::chrono::steady_clock::now() < deadline; std::this_thread::sleep_for(1ms)) {
    upstreamFd = test::g_last_connect_fd.load(std::memory_order_acquire);
  }
  server.waitForReceivedInput();  // the request, processed, waits for the connection
  return upstreamFd;
}

}  // namespace

// A poller may report the readability of a connection in progress before its writability, which tells that it
// completed: kqueue reports each filter on its own (the read one first for a refused connection). The connection is
// not read until it completed. Reading it took the end of its input (here injected) for the end of the tunnel: its
// client was closed without any response, as for a refused connection. The bytes of the target could also come before
// the 200 response.
TEST_F(HttpConnectDefaultConfig, TargetReadableBeforeItsConnectionCompletesIsNotReadUntilThen) {
  test::EventLoopHookGuard hookGuard;
  test::QueueResetGuard readActionsGuard(test::g_read_actions);
  test::StalledListener target;
  AllowConnectHost(ts, "127.0.0.1");
  const int upstreamFd = SendConnectToStalledTarget(ts, fd, target);
  ASSERT_NE(upstreamFd, -1);

  test::SetReadActions(upstreamFd, {{0, 0}});  // the end of its input, if read
  test::PushEpollWaitAction(test::WaitReturn(1, {test::MakeEvent(upstreamFd, EPOLLIN | EPOLLRDHUP)}));
  ts.waitForReceivedInput();  // the event injected is processed
  EXPECT_FALSE(test::WaitForPeerClose(fd, 1ms));

  test::g_read_actions.reset();
  const NativeHandle upstream = target.release(5s);
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(head.starts_with("HTTP/1.1 200")) << head;
  constexpr std::string_view reply = "sent-by-the-target";
  test::sendAll(upstream, reply);
  EXPECT_EQ(test::recvWithTimeout(fd, 2000ms, reply.size()), reply);
}

// A connection in progress may get the writable event of a closed socket that had its descriptor, still held by a child
// process. SO_ERROR tells no error then: its CONNECT request is only answered once it is established.
TEST_F(HttpConnectDefaultConfig, WritableEventOfAClosedSocketDoesNotCompleteTheConnection) {
  test::EventLoopHookGuard hookGuard;
  test::StalledListener target;
  AllowConnectHost(ts, "127.0.0.1");
  const int upstreamFd = SendConnectToStalledTarget(ts, fd, target);
  ASSERT_NE(upstreamFd, -1);

  test::PushEpollWaitAction(test::WaitReturn(1, {test::MakeEvent(upstreamFd, EPOLLOUT)}));
  ts.waitForReceivedInput();  // the event injected is processed
  EXPECT_EQ(test::recvWithTimeout(fd, 1ms), "");

  const NativeHandle upstream = target.release(5s);
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(head.starts_with("HTTP/1.1 200")) << head;
  constexpr std::string_view reply = "sent-by-the-target";
  test::sendAll(upstream, reply);
  EXPECT_EQ(test::recvWithTimeout(fd, 2000ms, reply.size()), reply);
}

// A CONNECT request sent with the connection changes its interests before its registration in the event loop.
TEST_F(HttpConnectDefaultConfig, RequestSentWithTheConnection) {
  test::LoopbackPeer target;
  AllowConnectHost(ts, "127.0.0.1");
  const test::ClientConnection cnx = test::SendWithConnection(
      ts, "CONNECT 127.0.0.1:" + std::to_string(target.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  const NativeHandle upstream = target.accept();
  ASSERT_TRUE(RecvConnectResponseHead(cnx.fd(), 5000ms).starts_with("HTTP/1.1 200"));
  test::sendAll(cnx.fd(), "to-target");
  EXPECT_EQ(test::recvWithTimeout(upstream, 2000ms, 9), "to-target");
  test::sendAll(upstream, "to-client");
  EXPECT_EQ(test::recvWithTimeout(cnx.fd(), 2000ms, 9), "to-client");
}

// The connection of a pending tunnel is not watched for its input. A failure to change its interests closes it (once
// its output is written, none here): its input would not be reported. Its connection to the target is closed with it.
TEST_F(HttpConnectDefaultConfig, FailureToStopWatchingThePendingClientClosesIt) {
  test::EventLoopHookGuard hookGuard;
  test::QueueResetGuard epollCtlGuard(test::g_epoll_ctl_actions);
  test::StalledListener target;
  AllowConnectHost(ts, "127.0.0.1");
  ts.waitForReceivedInput();  // the client is registered: its interests are changed by epoll_ctl(MOD)
  test::g_epoll_ctl_actions.push({-1, ENOMEM});
  ASSERT_NE(SendConnectToStalledTarget(ts, fd, target), -1);
  EXPECT_EQ(test::recvUntilClosed(fd, 2s), "");
  EXPECT_TRUE(test::WaitForConnectionInProgress(target.port(), false, 2s));
}

// A connection to a target that cannot be watched closes, its client being answered.
TEST_F(HttpConnectDefaultConfig, FailureToWatchTheTargetReturns502) {
  test::EventLoopHookGuard hookGuard;
  test::QueueResetGuard epollCtlGuard(test::g_epoll_ctl_add_actions);
  test::StalledListener target;
  AllowConnectHost(ts, "127.0.0.1");
  ts.waitForReceivedInput();  // the client is accepted
  test::PushEpollCtlAddAction({-1, ENOMEM});
  ASSERT_NE(SendConnectToStalledTarget(ts, fd, target), -1);
  EXPECT_TRUE(test::recvUntilClosed(fd, 2s).starts_with("HTTP/1.1 502"));
  EXPECT_TRUE(test::WaitForConnectionInProgress(target.port(), false, 2s));
}

// Once connected, the connection to the target is only watched for its writability while bytes wait for it. A failure
// to change its interests closes the tunnel.
TEST_F(HttpConnectDefaultConfig, FailureToStopWatchingTheConnectedTargetClosesTheTunnel) {
  test::EventLoopHookGuard hookGuard;
  test::QueueResetGuard epollCtlGuard(test::g_epoll_ctl_actions);
  test::StalledListener target;
  AllowConnectHost(ts, "127.0.0.1");
  ASSERT_NE(SendConnectToStalledTarget(ts, fd, target), -1);
  // The client watched for its input again, then the target.
  test::g_epoll_ctl_actions.push({0, 0});
  test::g_epoll_ctl_actions.push({-1, ENOMEM});
  (void)target.release(5s);
  EXPECT_TRUE(test::WaitForPeerClose(fd, 2s));
}

// The endpoint of an established tunnel is not watched for its input anymore once it ended. A failure to change its
// interests closes the tunnel.
TEST_F(HttpConnectDefaultConfig, FailureToStopWatchingTheEndedClientClosesTheTunnel) {
  test::EventLoopHookGuard hookGuard;
  test::QueueResetGuard epollCtlGuard(test::g_epoll_ctl_actions);
  test::LoopbackPeer target;
  AllowConnectHost(ts, "127.0.0.1");
  test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(target.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  ASSERT_TRUE(RecvConnectResponseHead(fd, 5000ms).starts_with("HTTP/1.1 200"));
  (void)target.accept();
  ts.waitForReceivedInput();  // the changes of interests of the establishment are done
  test::g_epoll_ctl_actions.push({-1, ENOMEM});
  ASSERT_TRUE(ShutdownWrite(fd));
  EXPECT_TRUE(test::WaitForPeerClose(fd, 2s));
}

// The last bytes of a target wait for a slow client, whose connection is then only watched for its writability. A
// failure to change its interests closes it without them, instead of leaving it open until its timeout.
TEST_F(HttpConnectDefaultConfig, FailureToWatchTheClientOfTheLastBytesClosesIt) {
  test::EventLoopHookGuard hookGuard;
  test::LoopbackPeer target;
  AllowConnectHost(ts, "127.0.0.1");
  // More than what the socket buffers take (up to 4 MiB for a send buffer), and less than what the server holds.
  const std::string lastBytes(8UL << 20U, 'l');
  ts.postConfigUpdate([&lastBytes](HttpServerConfig& cfg) {
    cfg.maxOutboundBufferBytes = static_cast<uint32_t>(2 * lastBytes.size());
  });
  test::ClientConnection slowClient(ts.port(), 500ms, 64 * 1024);
  test::sendAll(slowClient.fd(),
                "CONNECT 127.0.0.1:" + std::to_string(target.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  ASSERT_TRUE(RecvConnectResponseHead(slowClient.fd(), 5000ms).starts_with("HTTP/1.1 200"));
  const NativeHandle targetFd = target.accept();
  test::sendAll(targetFd, lastBytes, 5s);
  // Each iteration of the event loop reads up to maxPerEventReadBytes of them: twice the ones that they need.
  for (std::size_t nbRead = 0; nbRead < lastBytes.size(); nbRead += HttpServerConfig{}.maxPerEventReadBytes) {
    ts.waitForReceivedInput();
  }

  test::FailAllEpollCtlMod(ENOMEM);
  ASSERT_TRUE(ShutdownWrite(targetFd));
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(slowClient.fd(), 5s);
  EXPECT_NE(received.end, test::ReceivedUntilEnd::End::TimedOut);
  EXPECT_LT(received.data.size(), lastBytes.size());
}

// A CONNECT request refused while the responses before it wait for a client that stopped reading them: keepAliveTimeout
// bounds that wait, as for any response (see HttpKeepAlive.StalledReaderIsClosedAfterKeepAliveTimeout). The keep-alive
// deadline, removed while the tunnel was pending, was not armed again: the connection stayed open as long as its client
// did not read. Linux only, as that test: the minimal receive buffer of the client keeps the response waiting for the
// socket there only.
TEST(HttpConnectStalledReader, RefusedTunnelIsClosedAfterKeepAliveTimeout) {
  static constexpr std::chrono::milliseconds kKeepAliveTimeout{200};
  HttpServerConfig cfg;
  cfg.withZerocopyMode(ZerocopyMode::Disabled).withKeepAliveTimeout(kKeepAliveTimeout).withSocketSendBufferBytes(4096);
  test::TestServer server(std::move(cfg));
  AllowConnectHost(server, "*");
  // Batched (at most 64 KiB): the CONNECT request is served before the batch waits for the socket.
  const std::string body(60000, 'b');
  server.router().setPath(http::Method::GET, "/body",
                          [&body](const HttpRequestView& req) { return req.makeResponse(body); });
  const test::RefusingPort target;
  for (const std::string host : {"127.0.0.1", "localhost"}) {
    SCOPED_TRACE(host);
    // The minimal receive buffer keeps the response waiting for the socket.
    test::ClientConnection cnx(server.port(), 500ms, 1);

    test::sendAll(cnx.fd(), Format("GET /body HTTP/1.1\r\nHost: x\r\n\r\nCONNECT {}:{} HTTP/1.1\r\nHost: {}\r\n\r\n",
                                   host, target.port(), host));
    // Reading nothing meanwhile: the server closes the connection once keepAliveTimeout elapsed, long before the bound.
    EXPECT_TRUE(test::WaitForPeerToLeaveEstablished(cnx.fd(), 10 * kKeepAliveTimeout));
    test::SetReceiveBufferSize(cnx.fd(), 65536);
    const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), 1s);
    // Closed during the stall: the rest of the output, the 502 response included, was dropped.
    EXPECT_FALSE(received.data.contains("HTTP/1.1 502"))
        << "connection kept through 10 keepAliveTimeouts without reading: the whole output came afterwards";
    EXPECT_NE(received.end, test::ReceivedUntilEnd::End::TimedOut);
  }
}
#endif

// The bytes the target sends first come after the responses to the requests pipelined before the CONNECT request, and
// after its 200 response, while they wait for the client. They were written first, inside the response before them.
TEST(HttpConnectStalledReader, TargetBytesFollowTheResponsesBeforeTheTunnel) {
  HttpServerConfig cfg;
  cfg.withZerocopyMode(ZerocopyMode::Disabled).withSocketSendBufferBytes(4096);
  test::TestServer server(std::move(cfg));
  AllowConnectHost(server, "127.0.0.1");
  // Batched (at most 64 KiB): the CONNECT request is served before the batch waits for the socket.
  const std::string body(60000, 'b');
  server.router().setPath(http::Method::GET, "/body",
                          [&body](const HttpRequestView& req) { return req.makeResponse(body); });
  test::LoopbackPeer target;
  // The minimal receive buffer keeps the response waiting for the socket.
  test::ClientConnection cnx(server.port(), 500ms, 1);
  test::sendAll(cnx.fd(), "GET /body HTTP/1.1\r\nHost: x\r\n\r\nCONNECT 127.0.0.1:" + std::to_string(target.port()) +
                              " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  const NativeHandle upstream = target.accept(5s);
  constexpr std::string_view kGreeting = "sent-by-the-target-first";
  test::sendAll(upstream, kGreeting);
  server.waitForReceivedInput();  // its output waiting for the client

  test::SetReceiveBufferSize(cnx.fd(), 65536);
  std::string received;
  for (const auto deadline = std::chrono::steady_clock::now() + 5s;
       !received.ends_with(kGreeting) && std::chrono::steady_clock::now() < deadline;) {
    received += test::recvWithTimeout(cnx.fd(), 100ms, 1);
  }
  EXPECT_TRUE(received.ends_with(kGreeting)) << "received " << received.size() << " bytes";
  EXPECT_EQ(test::countOccurrences(received, kGreeting), 1);
  EXPECT_TRUE(received.contains(body + "HTTP/1.1 200")) << "received " << received.size() << " bytes";
}

TEST_F(HttpConnectDefaultConfig, EstablishedTunnelIsReportedToMetrics) {
  auto echoSrv = test::startLocalhostEchoServer();
  AllowConnectHost(ts, "localhost");
  std::atomic<int> status{0};
  std::atomic<http::Method> method{http::Method::GET};
  std::atomic<std::size_t> bytesOut{1};
  ts.server.setMetricsCallback([&](const RequestMetrics& metrics) {
    method.store(metrics.method);
    bytesOut.store(metrics.bytesOut);
    status.store(metrics.status);
  });

  test::sendAll(fd, "CONNECT localhost:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  ts.server.setMetricsCallback({});
  ASSERT_TRUE(head.starts_with("HTTP/1.1 200")) << head;
  EXPECT_EQ(status.load(), http::StatusCodeOK);
  EXPECT_EQ(method.load(), http::Method::CONNECT);
  EXPECT_EQ(bytesOut.load(), 0U);
}

TEST_F(HttpConnectDefaultConfig, DnsFailureReturns502) {
  AllowConnectHost(ts, "no-such-host.example.invalid");

  test::sendAll(fd, "CONNECT no-such-host.example.invalid:80 HTTP/1.1\r\nHost: no-such-host.example.invalid\r\n\r\n");
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{500});
  // Expect 502 Bad Gateway or connection close
  ASSERT_TRUE(resp.contains("502") || resp.empty());
}

TEST_F(HttpConnectDefaultConfig, EmptyAllowlistRejectsTarget) {
  test::sendAll(fd, "CONNECT 127.0.0.1:80 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{500});
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 403") || resp.contains("CONNECT target not allowed"));
}

TEST_F(HttpConnectDefaultConfig, WildcardAllowlistAllowsTarget) {
  AllowConnectHost(ts, "*");
  auto echoSrv = test::startEchoServer();

  const std::string req = "CONNECT 127.0.0.1:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
  test::sendAll(fd, req, 5000ms);
  const auto resp = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));

  constexpr std::string_view payload = "wildcard-connect";
  test::sendAll(fd, payload, 2000ms);
  EXPECT_EQ(test::recvWithTimeout(fd, 2000ms, payload.size()), payload);
}

TEST_F(HttpConnectDefaultConfig, ExplicitAllowlistRejectsTarget) {
  // only allow example.com
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withConnectAllowlist({"example.com"}); });

  test::sendAll(fd, "CONNECT 127.0.0.1:80 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{500});
  ASSERT_TRUE(resp.contains("403") || resp.contains("CONNECT target not allowed"));
}

TEST_F(HttpConnectDefaultConfig, MalformedConnectTargetReturns400) {
  // Missing ':' in authority form -> should return 400 Bad Request
  std::string_view req = "CONNECT malformed-target HTTP/1.1\r\nHost: malformed-target\r\n\r\n";
  ASSERT_GT(fd, 0);
  test::sendAll(fd, req);
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{500});
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400") || resp.contains("Malformed CONNECT target"));
}

TEST_F(HttpConnectDefaultConfig, NonNumericConnectPortReturns400) {
  // authority-form requires a numeric port; a service name is rejected up front with 400 (not handed to
  // the resolver, which would otherwise map it via /etc/services).
  ASSERT_GT(fd, 0);
  test::sendAll(fd, "CONNECT example.com:https HTTP/1.1\r\nHost: example.com\r\n\r\n");
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{500});
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400") || resp.contains("Malformed CONNECT target"));
}

TEST_F(HttpConnectDefaultConfig, PortZeroIsInvalid) {
  // authority-form requires a numeric port; a service name is rejected up front with 400 (not handed to
  // the resolver, which would otherwise map it via /etc/services).
  ASSERT_GT(fd, 0);
  test::sendAll(fd, "CONNECT example.com:0 HTTP/1.1\r\nHost: example.com\r\n\r\n");
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{500});
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400") || resp.contains("Malformed CONNECT target"));
}

TEST_F(HttpConnectDefaultConfig, PartialNumericPortIsInvalid) {
  // authority-form requires a numeric port; a service name is rejected up front with 400 (not handed to
  // the resolver, which would otherwise map it via /etc/services).
  ASSERT_GT(fd, 0);
  test::sendAll(fd, "CONNECT example.com:509a HTTP/1.1\r\nHost: example.com\r\n\r\n");
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{500});
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400") || resp.contains("Malformed CONNECT target"));
}

TEST_F(HttpConnectDefaultConfig, OutOfRangeConnectPortReturns400) {
  // Port > 65535 does not fit in a uint16_t -> 400 Bad Request.
  ASSERT_GT(fd, 0);
  test::sendAll(fd, "CONNECT example.com:99999 HTTP/1.1\r\nHost: example.com\r\n\r\n");
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{500});
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400") || resp.contains("Malformed CONNECT target"));
}

TEST_F(HttpConnectDefaultConfig, EmptyConnectPortReturns400) {
  // Trailing ':' with no digits -> 400 Bad Request.
  ASSERT_GT(fd, 0);
  test::sendAll(fd, "CONNECT example.com: HTTP/1.1\r\nHost: example.com\r\n\r\n");
  auto resp = RecvConnectResponseHead(fd, std::chrono::milliseconds{500});
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400") || resp.contains("Malformed CONNECT target"));
}

// Test that closing a tunnel connection also cleans up the peer connection.
// This exercises the close path of a tunnel endpoint (TunnelManager::closeTunnelsOf()), where peerFd != -1
// triggers peer lookup and cleanup.
TEST(HttpConnectTunnelCleanup, TunnelPeerCleanupOnClientClose) {
  test::TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");

  // Start an echo server to act as upstream
  auto echoSrv = test::startEchoServer();

  {
    test::ClientConnection client(ts.port());
    NativeHandle fd = client.fd();

    // Establish the CONNECT tunnel
    std::string req = "CONNECT 127.0.0.1:" + std::to_string(echoSrv.port) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    ASSERT_GT(fd, 0);
    test::sendAll(fd, req, 5000ms);
    auto resp = RecvConnectResponseHead(fd, 5000ms);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));

    // Verify tunnel works by sending and receiving data
    std::string_view testData = "tunnel-peer-test";
    test::sendAll(fd, testData, 2000ms);
    auto echoed = test::recvWithTimeout(fd, 2000ms, testData.size());
    EXPECT_TRUE(echoed.contains(testData));

    // Client goes out of scope here, closing the fd and triggering
    // closeConnection() with peerFd != -1. The server detects the
    // client close and cleans up both connection states.
  }

  ts.waitForReceivedInput();  // the server processed the close

  // Server should still be operational after tunnel cleanup
  test::ClientConnection client2(ts.port());
  std::string req2 = "GET / HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
  test::sendAll(client2.fd(), req2, 1000ms);
  auto resp2 = RecvConnectResponseHead(client2.fd(), 1000ms);
  // 404 is fine - we just need to verify server is still responsive
  EXPECT_TRUE(resp2.starts_with("HTTP/1.1")) << resp2;
}

// A fatal error of the write to the target closes both sides of an established tunnel. The connection to the target
// stays healthy: only the injected error tells the server to close it.
TEST(HttpConnectTunnelCleanup, TunnelForwardWriteErrorClosesConnection) {
  test::QueueResetGuard writeActionsGuard(test::g_write_actions);
  test::TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  test::LoopbackPeer target;
  test::ClientConnection client(ts.port());
  const NativeHandle fd = client.fd();

  test::sendAll(fd, "CONNECT 127.0.0.1:" + std::to_string(target.port()) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
  const std::string head = RecvConnectResponseHead(fd, 5000ms);
  ASSERT_TRUE(head.starts_with("HTTP/1.1 200")) << head;
  const int upstreamFd = test::g_last_connect_fd.load(std::memory_order_acquire);
  const NativeHandle targetFd = target.accept();

  constexpr std::string_view kForwarded = "before-the-write-error";
  test::sendAll(fd, kForwarded);
  ASSERT_EQ(test::recvWithTimeout(targetFd, 2000ms, kForwarded.size()), kForwarded);

  test::SetWriteActions(upstreamFd, {{-1, EPIPE}});
  test::sendAll(fd, "not-forwarded");
  EXPECT_TRUE(test::WaitForPeerClose(fd, 2s));
  ASSERT_EQ(test::PollSocket(targetFd, EventIn, 2000ms), EventIn);
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(targetFd, 2s);
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
  EXPECT_EQ(received.data, "");

  // The server still serves the other clients.
  const std::string resp = test::simpleGet(ts.port(), "/");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 404")) << resp;
}
