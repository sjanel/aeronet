#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/clock-test-support.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/test-tls-helper.hpp"
#include "aeronet/test_echo_server.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_server_http2_tls_fixture.hpp"
#include "aeronet/test_tls_http2_client.hpp"
#include "aeronet/test_util.hpp"

#ifdef AERONET_POSIX
// Its getaddrinfo override delays the resolutions, the other ones fail the connections to the targets.
#define AERONET_WANT_SOCKET_OVERRIDES
#define AERONET_WANT_READ_WRITE_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

using namespace std::chrono_literals;
using namespace aeronet;

namespace {

void AllowConnectHost(test::TlsHttp2TestServer& testServer, std::string_view host) {
  testServer.server.postConfigUpdate([host](HttpServerConfig& cfg) { cfg.withConnectAllowlist({host}); });
}

// A tunnel endpoint that does not read makes the server stop taking the bytes of the other endpoint, which then wait in
// the kernel socket buffers (or in the client, without flow-control credit), instead of being buffered by the server.
constexpr std::size_t kTunnelFloodBytes = 64UL << 20U;
// The bytes a stalled tunnel holds: the server ends of the connections have socket buffers up to the tcp_rmem /
// tcp_wmem maxima.
constexpr std::size_t kTunnelBufferedBound = 48UL << 20U;
constexpr int kTestEndBufferSize = 256 * 1024;

// Allows CONNECT to 127.0.0.1, with a small output limit, and a stream window of 1 MiB (fewer round trips).
void SetupTunnelBackpressureServer(test::TlsHttp2TestServer& testServer) {
  testServer.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withConnectAllowlist({"127.0.0.1"});
    cfg.maxOutboundBufferBytes = 256UL << 10U;
    cfg.http2.initialWindowSize = 1U << 20U;
    cfg.http2.connectionWindowSize = 4U << 20U;
  });
}

// How the input of a socket ended (see ReadUntilEnd()).
enum class InputEnd : uint8_t { Timeout, Eof, Reset };

// Reads the non-blocking socket 'fd' into 'input' until the end of its input, for at most 'timeout'.
InputEnd ReadUntilEnd(NativeHandle fd, std::string& input, std::chrono::milliseconds timeout) {
  for (const auto deadline = std::chrono::steady_clock::now() + timeout; std::chrono::steady_clock::now() < deadline;) {
    const int64_t nbReceived = test::RecvAppend(fd, input, 64UL << 10U);
    if (nbReceived == 0) {
      return InputEnd::Eof;
    }
    if (nbReceived < 0) {
      const int err = LastSystemError();
      if (err == error::kConnectionReset || err == error::kConnectionAborted) {
        return InputEnd::Reset;
      }
      std::this_thread::sleep_for(1ms);
    }
  }
  return InputEnd::Timeout;
}

// Sends up to 'nbBytes' on the tunnel stream 'streamId', as the server grants credit, until it grants none for
// 'stallTime'. Returns the number of bytes sent, all 'c'.
std::size_t SendWhileGranted(test::TlsHttp2Client& client, uint32_t streamId, std::size_t nbBytes,
                             std::chrono::milliseconds stallTime = 300ms) {
  const std::string chunk(16UL << 10U, 'c');
  std::size_t sent = 0;
  auto lastProgress = std::chrono::steady_clock::now();
  while (sent < nbBytes && std::chrono::steady_clock::now() - lastProgress < stallTime) {
    const http2::Http2Stream* pStream = client.connection().getStream(streamId);
    if (pStream == nullptr || !pStream->canSend()) {
      ADD_FAILURE() << "Stream " << streamId << " cannot send anymore";
      break;
    }
    const int32_t window = std::min(pStream->sendWindow(), client.connection().connectionSendWindow());
    if (window <= 0) {
      client.processFrames(1ms);  // WINDOW_UPDATE frames
      continue;
    }
    const std::size_t size = std::min({chunk.size(), static_cast<std::size_t>(window), nbBytes - sent});
    if (!client.sendTunnelData(streamId, std::as_bytes(std::span<const char>(chunk.data(), size)))) {
      ADD_FAILURE() << "Failed to send on stream " << streamId;
      break;
    }
    sent += size;
    lastProgress = std::chrono::steady_clock::now();
  }
  return sent;
}

// Processes the frames of the server until the stream 'streamId' closed, for at most 'timeout'. Returns it (nullptr
// once forgotten).
const http2::Http2Stream* WaitForStreamClosed(test::TlsHttp2Client& client, uint32_t streamId,
                                              std::chrono::milliseconds timeout) {
  for (const auto deadline = std::chrono::steady_clock::now() + timeout;;) {
    const http2::Http2Stream* pStream = client.connection().getStream(streamId);
    if (pStream == nullptr || pStream->isClosed() || std::chrono::steady_clock::now() >= deadline) {
      return pStream;
    }
    client.processFrames(10ms);
  }
}

// Changes the credit of each stream of the client, with settings that its HTTP/2 connection does not know: its streams
// keep their receive window, so that it grants no credit of its own.
bool WriteInitialWindowSize(test::TlsHttp2Client& client, uint32_t initialWindowSize) {
  RawBytes settings;
  const http2::SettingsEntry entries[]{{http2::SettingsParameter::InitialWindowSize, initialWindowSize}};
  http2::WriteSettingsFrame(settings, entries);
  return client.writeAll(settings);
}

}  // namespace

TEST(Http2ConnectTest, BasicTunneling) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto echoSrv = test::startEchoServer();
  std::string authority = "127.0.0.1:" + std::to_string(echoSrv.port);

  uint32_t streamId = client.connect(authority);
  ASSERT_GT(streamId, 0);

  std::string_view payload = "hello-http2-tunnel";
  std::span<const std::byte> data(reinterpret_cast<const std::byte*>(payload.data()), payload.size());
  ASSERT_TRUE(client.sendTunnelData(streamId, data));

  RawChars received;
  client.receiveTunnelData(received, streamId);
  std::string_view receivedStr(received.data(), received.size());
  EXPECT_EQ(receivedStr, payload);
}

// A client with nothing to send ends the stream with its CONNECT HEADERS (RFC 9113 §8.5: END_STREAM is the TCP FIN):
// the target reads the end of its input, and may still answer.
TEST(Http2ConnectTest, ConnectEndingTheStreamHalfClosesTheTarget) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  constexpr std::string_view kReply = "sent-after-the-end-of-the-client";
  uint32_t streamId = 0;
  {
    test::LoopbackPeer upstream;
    streamId = client.sendConnect("127.0.0.1:" + std::to_string(upstream.port()), {}, /*endStream=*/true);
    ASSERT_GT(streamId, 0U);
    const NativeHandle upstreamFd = upstream.accept();
    std::string upstreamInput;
    EXPECT_EQ(ReadUntilEnd(upstreamFd, upstreamInput, 3s), InputEnd::Eof);
    EXPECT_TRUE(upstreamInput.empty());
    test::sendAll(upstreamFd, kReply);
  }  // the target closes: the stream ends

  const auto response = client.waitAndGetResponse(streamId, 5s).value_or(test::TlsHttp2Client::Response{});
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, kReply);
}

// An increase of SETTINGS_INITIAL_WINDOW_SIZE is credit for every stream (RFC 9113 §6.9.2): the bytes of the target
// that waited for credit on the stream of their tunnel are relayed.
TEST(Http2ConnectTest, InitialWindowSizeIncreaseResumesTheTunnel) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  // The tunnel opened next has no credit.
  ASSERT_TRUE(WriteInitialWindowSize(client, 0));

  test::LoopbackPeer upstream;
  const uint32_t streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
  ASSERT_GT(streamId, 0U);
  const NativeHandle upstreamFd = upstream.accept();
  constexpr std::string_view kReply = "sent-without-credit";
  test::sendAll(upstreamFd, kReply);
  ts.server.waitForReceivedInput();

  // The response of a later request, without content (its stream has no credit either), would follow them.
  EXPECT_EQ(client.request("HEAD", "/").statusCode, 404);
  RawChars received;
  client.receiveTunnelData(received, streamId, 0ms);
  EXPECT_TRUE(received.empty());

  ASSERT_TRUE(WriteInitialWindowSize(client, http2::kDefaultInitialWindowSize));
  for (const auto deadline = std::chrono::steady_clock::now() + 5s;
       received.size() < kReply.size() && std::chrono::steady_clock::now() < deadline;) {
    client.receiveTunnelData(received, streamId, 100ms);
  }
  EXPECT_EQ(std::string_view(received.data(), received.size()), kReply);
}

// A target resetting its connection fails its tunnel: the stream is reset with CONNECT_ERROR (RFC 9113 §8.5), instead
// of being ended as by the close of the target (END_STREAM), which would leave the client sending into a closed tunnel.
TEST(Http2ConnectTest, TargetResetResetsTheStreamWithConnectError) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  uint32_t streamId = 0;
  {
    test::LoopbackPeer upstream;
    streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
    ASSERT_GT(streamId, 0U);
    ASSERT_TRUE(SetAbortiveClose(upstream.accept()));
  }  // the target resets its connection

  const http2::Http2Stream* pStream = WaitForStreamClosed(client, streamId, 5s);
  ASSERT_NE(pStream, nullptr);
  EXPECT_TRUE(pStream->isClosed());
  EXPECT_EQ(pStream->errorCode(), http2::ErrorCode::ConnectError);
}

// The end of its last tunnel, by the target, closes a connection whose client sent a GOAWAY, without waiting for the
// next event nor the next timeout of the connection.
TEST(Http2ConnectTest, EndOfTheLastTunnelAfterAGoAwayClosesTheConnection) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withPollInterval(5ms).withKeepAliveTimeout(1h);
    cfg.tls.idleBufferReleaseDelay = 1h;
  });
  // The barrier of the maintenance timer, which follows the new poll interval after the update.
  ts.server.postConfigUpdate([](HttpServerConfig&) {});
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());
  std::optional<test::LoopbackPeer> upstream(std::in_place);
  const uint32_t streamId = client.connect("127.0.0.1:" + std::to_string(upstream->port()));
  ASSERT_GT(streamId, 0U);
  const NativeHandle upstreamFd = upstream->accept();

  // The target receives what follows the GOAWAY, then resets its connection.
  RawBytes goAway;
  http2::WriteGoAwayFrame(goAway, 0, http2::ErrorCode::NoError, http2::ErrorMsg::NoError);
  ASSERT_TRUE(client.writeAll(goAway));
  constexpr std::string_view kLastBytes = "after the GOAWAY";
  ASSERT_TRUE(client.sendTunnelData(streamId, std::as_bytes(std::span<const char>(kLastBytes))));
  ASSERT_EQ(test::recvWithTimeout(upstreamFd, 5s, kLastBytes.size()), kLastBytes);
  ASSERT_TRUE(SetAbortiveClose(upstreamFd));
  upstream.reset();

  // The socket of the client is non-blocking.
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  bool closed = false;
  while (!closed && std::chrono::steady_clock::now() < deadline) {
    closed = test::WaitForPeerClose(client.fd(), 10ms);
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_TRUE(closed);
}

// A target ending its side (TCP FIN) ends the stream (RFC 9113 §8.5: END_STREAM is the TCP FIN), the other direction
// staying open: the client still sends, past the window it had then, and its end reaches the target.
TEST(Http2ConnectTest, TargetEndingItsSideStillReceivesTheClient) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  test::LoopbackPeer upstream;
  const uint32_t streamId = client.sendConnect("127.0.0.1:" + std::to_string(upstream.port()));
  ASSERT_GT(streamId, 0U);
  const NativeHandle upstreamFd = upstream.accept();
  constexpr std::string_view kReply = "sent-before-the-end-of-the-target";
  test::sendAll(upstreamFd, kReply);
  ASSERT_TRUE(ShutdownWrite(upstreamFd));

  const auto response = client.waitAndGetResponse(streamId, 5s).value_or(test::TlsHttp2Client::Response{});
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, kReply);

  std::string upstreamInput;
  InputEnd upstreamEnd = InputEnd::Timeout;
  std::thread reader([&] { upstreamEnd = ReadUntilEnd(upstreamFd, upstreamInput, 10s); });
  constexpr std::size_t kSize = 4UL * http2::kDefaultInitialWindowSize;
  const std::size_t sent = SendWhileGranted(client, streamId, kSize, 5s);
  const bool ended = client.sendTunnelData(streamId, {}, /*endStream=*/true);
  reader.join();
  EXPECT_EQ(sent, kSize);
  EXPECT_TRUE(ended);
  EXPECT_EQ(upstreamEnd, InputEnd::Eof);
  EXPECT_EQ(upstreamInput.size(), sent);
  EXPECT_EQ(upstreamInput.find_first_not_of('c'), std::string::npos);
}

// The end of the input of a target is not reported anymore once relayed: a level-triggered poller (Windows) would
// report it at each poll, keeping the event loop busy until the client ends its side.
TEST(Http2ConnectTest, TargetEndingItsSideDoesNotKeepTheEventLoopBusy) {
  const auto& [certPem, keyPem] = test::SharedEphemeralCertKey();
  HttpServerConfig cfg;
  cfg.withPollInterval(20ms).withConnectAllowlist({"127.0.0.1"});
  cfg.withTlsCertKeyMemory(certPem, keyPem).withTlsAlpnProtocols({"h2"}).withHttp2(Http2Config{.enable = true});
  SingleHttpServer server(std::move(cfg));
  std::atomic<uint32_t> nbPolls{0};
  std::jthread loop([&](const std::stop_token& token) {
    server.runUntil([&] {
      nbPolls.fetch_add(1, std::memory_order_relaxed);
      return token.stop_requested();
    });
  });
  test::TlsHttp2Client client(server.port());
  ASSERT_TRUE(client.isConnected());

  test::LoopbackPeer upstream;
  const uint32_t streamId = client.sendConnect("127.0.0.1:" + std::to_string(upstream.port()));
  ASSERT_GT(streamId, 0U);
  const NativeHandle upstreamFd = upstream.accept();
  ASSERT_TRUE(ShutdownWrite(upstreamFd));
  ASSERT_TRUE(client.waitAndGetResponse(streamId, 5s).has_value());  // its END_STREAM

  const uint32_t nbPollsBefore = nbPolls.load(std::memory_order_relaxed);
  std::this_thread::sleep_for(50ms);
  // About one per poll interval, tens of thousands for a busy event loop. The sleep may last much longer than asked.
  EXPECT_LT(nbPolls.load(std::memory_order_relaxed) - nbPollsBefore, 200U);
}

// The bytes of a target that closed wait for credit when the ones that the client still sends fail its connection. They
// are relayed all the same, with the end of its side, before the failure resets the stream (RFC 9113 §8.5).
TEST(Http2ConnectTest, FailureOfTheEndedTargetRelaysItsLastBytes) {
  for (const bool clientEnds : {false, true}) {
    SCOPED_TRACE(clientEnds ? "the client ends its side" : "the client does not end its side");
    test::TlsHttp2TestServer ts;
    AllowConnectHost(ts, "127.0.0.1");
    test::TlsHttp2Client client(ts.port());
    ASSERT_TRUE(client.isConnected());
    ASSERT_TRUE(WriteInitialWindowSize(client, 0));

    constexpr std::string_view kReply = "sent-without-credit";
    uint32_t streamId = 0;
    {
      test::LoopbackPeer upstream;
      streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
      ASSERT_GT(streamId, 0U);
      test::sendAll(upstream.accept(), kReply);
    }  // the target closes its connection
    ts.server.waitForReceivedInput();

    // The first bytes fail the connection, the next ones cannot be written.
    for (int nbSent = 0; nbSent < 2; ++nbSent) {
      ASSERT_TRUE(client.sendTunnelData(streamId, std::as_bytes(std::span<const char>("late", 4))));
      std::this_thread::sleep_for(20ms);
      EXPECT_EQ(client.request("HEAD", "/").statusCode, 404);  // a later request: they are processed
    }
    if (clientEnds) {
      ASSERT_TRUE(client.sendTunnelData(streamId, {}, /*endStream=*/true));
    }

    ASSERT_TRUE(WriteInitialWindowSize(client, http2::kDefaultInitialWindowSize));
    const http2::Http2Stream* pStream = WaitForStreamClosed(client, streamId, 5s);
    RawChars received;
    client.receiveTunnelData(received, streamId, 0ms);
    EXPECT_EQ(std::string_view(received.data(), received.size()), kReply);
    ASSERT_NE(pStream, nullptr);
    EXPECT_TRUE(pStream->isClosed());
    EXPECT_EQ(pStream->errorCode(), clientEnds ? http2::ErrorCode::NoError : http2::ErrorCode::ConnectError);
    EXPECT_EQ(client.request("HEAD", "/").statusCode, 404);  // the connection still serves its other streams
  }
}

// Same with a client that waits for credit, its last bytes not read by the target: they are dropped with the next ones,
// and the stream gets credit again.
TEST(Http2ConnectTest, FailureOfTheEndedTargetGrantsCreditToItsClient) {
  test::TlsHttp2TestServer ts;
  SetupTunnelBackpressureServer(ts);
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());
  ASSERT_TRUE(WriteInitialWindowSize(client, 0));

  constexpr std::string_view kReply = "sent-without-credit";
  uint32_t streamId = 0;
  {
    test::LoopbackPeer upstream(kTestEndBufferSize);
    streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
    ASSERT_GT(streamId, 0U);
    const NativeHandle upstreamFd = upstream.accept();
    test::sendAll(upstreamFd, kReply);
    ASSERT_TRUE(ShutdownWrite(upstreamFd));
    ts.server.waitForReceivedInput();
    EXPECT_LT(SendWhileGranted(client, streamId, kTunnelFloodBytes), kTunnelBufferedBound);
    ASSERT_LE(client.connection().getStream(streamId)->sendWindow(), 0);
  }  // the target closes with bytes left to read, which resets its connection

  for (const auto deadline = std::chrono::steady_clock::now() + 5s;
       client.connection().getStream(streamId)->sendWindow() <= 0 && std::chrono::steady_clock::now() < deadline;) {
    client.processFrames(10ms);
  }
  EXPECT_GT(client.connection().getStream(streamId)->sendWindow(), 0);

  ASSERT_TRUE(WriteInitialWindowSize(client, http2::kDefaultInitialWindowSize));
  const http2::Http2Stream* pStream = WaitForStreamClosed(client, streamId, 5s);
  RawChars received;
  client.receiveTunnelData(received, streamId, 0ms);
  EXPECT_EQ(std::string_view(received.data(), received.size()), kReply);
  ASSERT_NE(pStream, nullptr);
  EXPECT_TRUE(pStream->isClosed());
  EXPECT_EQ(pStream->errorCode(), http2::ErrorCode::ConnectError);
}

#ifdef AERONET_POSIX
// The connection to a target failing when the server writes to it, or tells it that its client ended its side, resets
// the stream with CONNECT_ERROR: its client would otherwise send to nobody. The last bytes of a target that ended its
// side are relayed first, even if they wait for credit.
TEST(Http2ConnectTest, FailureToWriteToTheTargetResetsTheStream) {
  enum class Target : uint8_t { StillSends, Ended, EndedWithBytesWaitingForCredit };
  constexpr std::string_view kReply = "sent-without-credit";
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  for (const bool clientEnds : {false, true}) {
    for (const Target target : {Target::StillSends, Target::Ended, Target::EndedWithBytesWaitingForCredit}) {
      if (clientEnds && target == Target::Ended) {
        continue;  // both sides ended: the tunnel is over, nothing fails
      }
      SCOPED_TRACE(std::string(clientEnds ? "the client ends" : "the client sends") + ", target state " +
                   std::to_string(static_cast<int>(target)));
      const bool waitsForCredit = target == Target::EndedWithBytesWaitingForCredit;
      test::QueueResetGuard writeActionsGuard(test::g_write_actions);
      test::QueueResetGuard shutdownActionsGuard(test::g_shutdown_actions);
      test::TlsHttp2Client client(ts.port());
      ASSERT_TRUE(client.isConnected());
      if (waitsForCredit) {
        ASSERT_TRUE(WriteInitialWindowSize(client, 0));
      }
      test::LoopbackPeer upstream;
      const uint32_t streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
      ASSERT_GT(streamId, 0U);
      const int serverFd = test::g_last_connect_fd.load(std::memory_order_acquire);
      const NativeHandle upstreamFd = upstream.accept();
      if (waitsForCredit) {
        test::sendAll(upstreamFd, kReply);
      }
      if (target != Target::StillSends) {
        ASSERT_TRUE(ShutdownWrite(upstreamFd));
        ts.server.waitForReceivedInput();
      }
      if (target == Target::Ended) {
        ASSERT_TRUE(client.waitAndGetResponse(streamId, 5s).has_value());  // its END_STREAM
      }

      if (clientEnds) {
        test::PushShutdownAction({-1, ENOBUFS});
        ASSERT_TRUE(client.sendTunnelData(streamId, {}, /*endStream=*/true));
      } else {
        test::SetWriteActions(serverFd, {{-1, EPIPE}});
        ASSERT_TRUE(client.sendTunnelData(streamId, std::as_bytes(std::span<const char>("lost", 4))));
      }
      if (waitsForCredit) {
        EXPECT_EQ(client.request("HEAD", "/").statusCode, 404);  // a later request: the failure is processed
        ASSERT_FALSE(client.connection().getStream(streamId)->isClosed());
        ASSERT_TRUE(WriteInitialWindowSize(client, http2::kDefaultInitialWindowSize));
      }
      const http2::Http2Stream* pStream = WaitForStreamClosed(client, streamId, 5s);
      RawChars received;
      client.receiveTunnelData(received, streamId, 0ms);
      EXPECT_EQ(std::string_view(received.data(), received.size()), waitsForCredit ? kReply : "");
      ASSERT_NE(pStream, nullptr);
      EXPECT_TRUE(pStream->isClosed());
      EXPECT_TRUE(test::g_shutdown_actions.empty());
      // Both sides ended once the last bytes are relayed to a client that ended its side.
      EXPECT_EQ(pStream->errorCode(),
                clientEnds && waitsForCredit ? http2::ErrorCode::NoError : http2::ErrorCode::ConnectError);
      std::string upstreamInput;
      EXPECT_EQ(ReadUntilEnd(upstreamFd, upstreamInput, 3s), InputEnd::Eof);
      EXPECT_EQ(upstreamInput, "");
    }
  }
}
#endif

// A tunnel ends once both sides ended, whichever first: the bytes of the client that its target did not read yet are
// written, then the end of its input, before the connection to the target closes.
TEST(Http2ConnectTest, TunnelEndingOnBothSidesWritesTheLastBytesOfTheClient) {
  for (const bool targetEndsFirst : {true, false}) {
    SCOPED_TRACE(targetEndsFirst ? "the target ends first" : "the client ends first");
    test::TlsHttp2TestServer ts;
    SetupTunnelBackpressureServer(ts);
    test::LoopbackPeer upstream(kTestEndBufferSize);
    test::TlsHttp2Client client(ts.port());
    ASSERT_TRUE(client.isConnected());

    const uint32_t streamId = client.sendConnect("127.0.0.1:" + std::to_string(upstream.port()));
    ASSERT_GT(streamId, 0U);
    const NativeHandle upstreamFd = upstream.accept();
    ASSERT_TRUE(client.waitForResponseHeaders(streamId, 5s).has_value());
    if (targetEndsFirst) {
      ASSERT_TRUE(ShutdownWrite(upstreamFd));
      ASSERT_TRUE(client.waitAndGetResponse(streamId, 5s).has_value());  // its END_STREAM
    }

    // The target reads nothing yet: the last bytes of the client wait in the server, which grants no more credit.
    const std::size_t sent = SendWhileGranted(client, streamId, kTunnelFloodBytes);
    ASSERT_TRUE(client.sendTunnelData(streamId, {}, /*endStream=*/true));
    if (!targetEndsFirst) {
      ASSERT_TRUE(ShutdownWrite(upstreamFd));
    }
    const http2::Http2Stream* pStream = WaitForStreamClosed(client, streamId, 5s);
    ASSERT_NE(pStream, nullptr);
    EXPECT_TRUE(pStream->isClosed());
    EXPECT_EQ(pStream->errorCode(), http2::ErrorCode::NoError);

    std::string upstreamInput;
    EXPECT_EQ(ReadUntilEnd(upstreamFd, upstreamInput, 30s), InputEnd::Eof);
    EXPECT_EQ(upstreamInput.size(), sent);
  }
}

// A client resetting the stream of its tunnel fails it: the connection to the target is reset (RFC 9113 §8.5), so that
// the target does not take the bytes it received for the whole of them.
TEST(Http2ConnectTest, StreamResetResetsTheTarget) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  test::LoopbackPeer upstream;
  const uint32_t streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
  ASSERT_GT(streamId, 0U);
  const NativeHandle upstreamFd = upstream.accept();
  constexpr std::string_view kPayload = "sent-before-the-reset";
  ASSERT_TRUE(client.sendTunnelData(streamId, std::as_bytes(std::span<const char>(kPayload.data(), kPayload.size()))));
  ASSERT_TRUE(client.resetStream(streamId));

  std::string upstreamInput;
  EXPECT_EQ(ReadUntilEnd(upstreamFd, upstreamInput, 3s), InputEnd::Reset);
}

#ifdef AERONET_LINUX
// A connection to the target whose reset cannot be prepared (setsockopt(SO_LINGER) failing) is closed all the same, the
// target seeing the end of its input instead: when the stream is reset, and when its client connection closes.
TEST(Http2ConnectTest, TargetThatCannotBeResetIsClosed) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  for (const bool closeClient : {false, true}) {
    SCOPED_TRACE(closeClient ? "client closed" : "stream reset");
    test::QueueResetGuard<decltype(test::g_setsockopt_actions)> guard(test::g_setsockopt_actions);
    test::LoopbackPeer upstream;
    auto client = std::make_unique<test::TlsHttp2Client>(ts.port());
    ASSERT_TRUE(client->isConnected());
    const uint32_t streamId = client->connect("127.0.0.1:" + std::to_string(upstream.port()));
    ASSERT_GT(streamId, 0U);
    const NativeHandle upstreamFd = upstream.accept();

    // The server is idle: its next setsockopt() is the one preparing the reset of the connection to the target.
    test::PushSetsockoptAction({-1, ENOBUFS});
    if (closeClient) {
      client.reset();
    } else {
      ASSERT_TRUE(client->resetStream(streamId));
    }

    std::string upstreamInput;
    EXPECT_EQ(ReadUntilEnd(upstreamFd, upstreamInput, 3s), InputEnd::Eof);
    EXPECT_TRUE(test::g_setsockopt_actions.empty());
  }
}
#endif

TEST(Http2ConnectTest, DnsFailureReturns502) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "no-such-host.example.invalid");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  uint32_t streamId = client.connect("no-such-host.example.invalid:80");
  EXPECT_EQ(streamId, 0);  // connect() returns 0 on failure (non-200 status)
}

TEST(Http2ConnectTest, DefaultConfigRejectsTarget) {
  test::TlsHttp2TestServer ts;
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  uint32_t streamId = client.connect("127.0.0.1:80");
  EXPECT_EQ(streamId, 0);
}

TEST(Http2ConnectTest, WildcardAllowlistAllowsTarget) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "*");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto echoSrv = test::startEchoServer();
  const std::string authority = "127.0.0.1:" + std::to_string(echoSrv.port);
  const uint32_t streamId = client.connect(authority);
  ASSERT_GT(streamId, 0);

  constexpr std::string_view payload = "wildcard-http2-connect";
  const std::span<const std::byte> data(reinterpret_cast<const std::byte*>(payload.data()), payload.size());
  ASSERT_TRUE(client.sendTunnelData(streamId, data));

  RawChars received;
  client.receiveTunnelData(received, streamId);
  EXPECT_EQ(std::string_view(received.data(), received.size()), payload);
}

TEST(Http2ConnectTest, HostNameTargetIsResolvedInBackground) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "localhost");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto echoSrv = test::startLocalhostEchoServer();
  const uint32_t streamId = client.connect("localhost:" + std::to_string(echoSrv.port));
  ASSERT_GT(streamId, 0);

  constexpr std::string_view payload = "resolved-http2-connect";
  const std::span<const std::byte> data(reinterpret_cast<const std::byte*>(payload.data()), payload.size());
  ASSERT_TRUE(client.sendTunnelData(streamId, data));

  RawChars received;
  client.receiveTunnelData(received, streamId);
  EXPECT_EQ(std::string_view(received.data(), received.size()), payload);
}

// The 200 response waits for the connection to the target: a target refusing it is answered 502, its address numeric
// or a host name. The stream got its 200, then a RST_STREAM CONNECT_ERROR once the connection failed.
TEST(Http2ConnectTest, RefusingTargetIsAnswered502) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "*");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  // Nothing listens on the port of a stopped echo server anymore: the connection to the target is refused.
  uint16_t closedPort = 0;
  {
    auto echoSrv = test::startEchoServer();
    closedPort = echoSrv.port;
  }
  for (const std::string_view host : {"127.0.0.1", "localhost"}) {
    SCOPED_TRACE(host);
    const uint32_t streamId = client.sendConnect(std::string(host) + ":" + std::to_string(closedPort));
    ASSERT_GT(streamId, 0U);
    const auto response = client.waitAndGetResponse(streamId, 5s).value_or(test::TlsHttp2Client::Response{});
    EXPECT_EQ(response.statusCode, 502);
  }

  // The connection survives the refused tunnels.
  auto echoSrv = test::startEchoServer();
  const uint32_t streamId = client.connect("127.0.0.1:" + std::to_string(echoSrv.port));
  ASSERT_GT(streamId, 0U);
  constexpr std::string_view payload = "after-refused-tunnels";
  const std::span<const std::byte> data(reinterpret_cast<const std::byte*>(payload.data()), payload.size());
  ASSERT_TRUE(client.sendTunnelData(streamId, data));
  RawChars received;
  client.receiveTunnelData(received, streamId);
  EXPECT_EQ(std::string_view(received.data(), received.size()), payload);
}

TEST(Http2ConnectTest, AllowlistRejectsTarget) {
  test::TlsHttp2TestServer ts;

  ts.server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withConnectAllowlist({"example.com"}); });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto echoSrv = test::startEchoServer();
  std::string authority = "127.0.0.1:" + std::to_string(echoSrv.port);

  uint32_t streamId = client.connect(authority);
  EXPECT_EQ(streamId, 0);  // Should be rejected (403 Forbidden)
}

TEST(Http2ConnectTest, LargePayloadTunneling) {
  // Use large flow-control windows to minimise WINDOW_UPDATE round-trips.
  static constexpr uint32_t kLargeWindow = 1U << 20U;  // 1 MB

  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");

  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.http2.initialWindowSize = kLargeWindow;
    cfg.http2.connectionWindowSize = kLargeWindow * 2;
  });

  {
    Http2Config clientCfg;
    clientCfg.initialWindowSize = kLargeWindow;
    clientCfg.connectionWindowSize = kLargeWindow * 2;
    test::TlsHttp2Client client(ts.port(), clientCfg);
    ASSERT_TRUE(client.isConnected());

    auto echoSrv = test::startEchoServer();
    std::string authority = "127.0.0.1:" + std::to_string(echoSrv.port);

    uint32_t streamId = client.connect(authority);
    ASSERT_GT(streamId, 0);

#ifdef AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS
    std::string payload(1024UL * 1024, 'a');
#else
    std::string payload(16UL << 20U, 'a');
#endif

    std::span<const std::byte> data(reinterpret_cast<const std::byte*>(payload.data()), payload.size());

    RawChars received;
    std::size_t offset = 0;

    // Overall safety deadline. Even if the tunnel is torn down mid-transfer (e.g. the
    // upstream echo server trips its send timeout under CI load and half-closes the
    // stream), the loop below must never spin forever: once the server has sent
    // END_STREAM, receiveTunnelData() returns immediately, so a naive "wait for
    // WINDOW_UPDATE" branch would busy-loop until the CTest timeout kills the whole
    // binary. The deadline + the canReceive() check below turn any such stall into a
    // fast, explicit failure instead of a ~100 s hang.
    const auto sendDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};

    // Cap the amount of sent-but-not-yet-echoed ("in-flight") data. If the client
    // races ahead by its full flow-control window, the echo server's socket buffers
    // fill faster than the round-trip can drain them and it trips its send timeout,
    // tearing the tunnel down. Keeping the backlog small (well under a socket buffer)
    // prevents that regardless of how heavily loaded the runner is.
    static constexpr std::size_t kMaxInFlight = 128UL << 10U;                   // 128 KB
    static constexpr int32_t kMaxSendChunk = static_cast<int32_t>(16U << 10U);  // 16 KB

    while (offset < data.size()) {
      ASSERT_LT(std::chrono::steady_clock::now(), sendDeadline) << "tunnel send loop stalled";

      auto* stream = client.connection().getStream(streamId);
      ASSERT_NE(stream, nullptr);

      // The server half-closed its side (upstream gone): no more DATA/WINDOW_UPDATE
      // frames will arrive, so stop instead of spinning on an already-complete stream.
      if (!stream->canReceive()) {
        break;
      }

      int32_t win = std::min(stream->sendWindow(), client.connection().connectionSendWindow());
      const bool inFlightFull = (offset - received.size()) >= kMaxInFlight;

      if (win <= 0 || inFlightFull) {
        // Blocked on flow control or throttled: drain incoming echo data, which also
        // processes WINDOW_UPDATE frames and reopens our send window. Note: `stream`
        // may be invalidated here, so it must be re-fetched at the top of the loop.
        client.receiveTunnelData(received, streamId, std::chrono::milliseconds{100});
        continue;
      }

      int32_t sendWin = std::min(win, kMaxSendChunk);
      std::size_t chunkSize = std::min(data.size() - offset, static_cast<std::size_t>(sendWin));
      ASSERT_TRUE(client.sendTunnelData(streamId, data.subspan(offset, chunkSize), false));
      offset += chunkSize;

      // Drain everything immediately available so our advertised receive window stays
      // open and the server keeps reading from (and writing to) the echo upstream.
      for (std::size_t before = received.size();; before = received.size()) {
        client.receiveTunnelData(received, streamId, std::chrono::milliseconds{0});
        if (received.size() == before) {
          break;
        }
      }
    }

    // Send empty END_STREAM
    ASSERT_TRUE(client.sendTunnelData(streamId, {}, true));

    while (received.size() < payload.size()) {
      const std::size_t oldSize = received.size();
      client.receiveTunnelData(received, streamId, std::chrono::milliseconds{10000});
      if (received.size() == oldSize) {
        break;
      }
    }

    std::string_view receivedSv(received.data(), received.size());

    EXPECT_EQ(receivedSv.size(), payload.size());
    EXPECT_TRUE(receivedSv.starts_with("aaaaaaaaaaaaaaaaaa"));
    EXPECT_TRUE(receivedSv.ends_with("aaaaaaaaaaaaaaaaaa"));
  }
}

TEST(Http2ConnectTest, UpstreamNotReadingStopsGrantingCreditToTheStream) {
  test::TlsHttp2TestServer ts;
  SetupTunnelBackpressureServer(ts);
  test::LoopbackPeer upstream(kTestEndBufferSize);
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  const uint32_t streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
  ASSERT_GT(streamId, 0);
  const NativeHandle upstreamFd = upstream.accept();

  // Send whatever credit the server grants, until it grants no more.
  const std::size_t sent = SendWhileGranted(client, streamId, kTunnelFloodBytes);
  log::info("Client sent {} bytes before running out of credit", sent);
  EXPECT_LT(sent, kTunnelBufferedBound);

  // Once the upstream reads, the stream gets credit again.
  EXPECT_EQ(test::ReceiveAndDiscard(upstreamFd, sent, 30s), sent);
  for (const auto deadline = std::chrono::steady_clock::now() + 5s;
       client.connection().getStream(streamId)->sendWindow() <= 0 && std::chrono::steady_clock::now() < deadline;) {
    client.processFrames(10ms);
  }
  EXPECT_GT(client.connection().getStream(streamId)->sendWindow(), 0);
}

TEST(Http2ConnectTest, ClientGrantingCreditWithoutReadingStopsReadingTheUpstream) {
  test::TlsHttp2TestServer ts;
  SetupTunnelBackpressureServer(ts);
  test::LoopbackPeer upstream(kTestEndBufferSize);
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  const uint32_t streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
  ASSERT_GT(streamId, 0);
  const NativeHandle upstreamFd = upstream.accept();

  // Flow control does not bound what the server holds for a client granting credit without reading its socket: the
  // server must stop reading the upstream once its output for the client is full.
  static constexpr uint32_t kHugeCredit = 1U << 30U;
  client.connection().sendWindowUpdate(0, kHugeCredit);
  client.connection().sendWindowUpdate(streamId, kHugeCredit);
  ASSERT_TRUE(client.sendTunnelData(streamId, {}));  // flushes the WINDOW_UPDATE frames

  const std::size_t written = test::WriteUntilStalled(upstreamFd, kTunnelFloodBytes);
  log::info("Upstream wrote {} bytes before stalling", written);
  EXPECT_LT(written, kTunnelBufferedBound);

  // Once the client reads, the relay resumes until every byte reached it.
  RawChars received;
  for (const auto deadline = std::chrono::steady_clock::now() + 30s;
       received.size() < written && std::chrono::steady_clock::now() < deadline;) {
    client.receiveTunnelData(received, streamId, 1s);
  }
  EXPECT_EQ(received.size(), written);
}

// A connection error closes the connection of the client with a lingering close: its tunnels close when it starts, the
// connection waiting for its client to close it.
TEST(Http2ConnectTest, LingeringCloseClosesTheTunnelsOfTheConnection) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  test::LoopbackPeer upstream;
  {
    test::TlsHttp2Client client(ts.port());
    ASSERT_TRUE(client.isConnected());
    const uint32_t streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
    ASSERT_GT(streamId, 0);
    const NativeHandle upstreamFd = upstream.accept();

    // Credit taking the connection window of the server above 2^31-1: a connection error (FLOW_CONTROL_ERROR, RFC 9113
    // §6.9.1).
    client.connection().sendWindowUpdate(0, std::numeric_limits<int32_t>::max());
    ASSERT_TRUE(client.sendTunnelData(streamId, {}));  // flushes the WINDOW_UPDATE frame

    // The client keeps its connection open: the upstream is reset all the same, its tunnel failing (RFC 9113 §8.5).
    std::string upstreamInput;
    EXPECT_EQ(ReadUntilEnd(upstreamFd, upstreamInput, 3s), InputEnd::Reset);
    EXPECT_TRUE(upstreamInput.empty());
  }
  // The client closed its connection: the lingering close ends.
  EXPECT_TRUE(test::DrainEndsWithin(ts.server.server, 3s));
}

// A connection failing on a timer fails the tunnels of its streams too (RFC 9113 §8.5): here its client stops
// acknowledging the PING frames of the server. The connections to their targets are reset, released by the maintenance
// of the server while it walks the connections.
TEST(Http2ConnectTest, ConnectionTimeoutResetsTheTargetsOfItsTunnels) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withPollInterval(5ms);
    cfg.http2.withPingInterval(50ms).withPingTimeout(200ms);
  });
  // The barrier of the maintenance timer, which follows the new poll interval after the update.
  ts.server.postConfigUpdate([](HttpServerConfig&) {});
  test::LoopbackPeer upstream;
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());
  const uint32_t streamId = client.connect("127.0.0.1:" + std::to_string(upstream.port()));
  ASSERT_GT(streamId, 0U);
  const NativeHandle upstreamFd = upstream.accept();

  // The client reads nothing more: the PING of the server is never acknowledged.
  std::string upstreamInput;
  EXPECT_EQ(ReadUntilEnd(upstreamFd, upstreamInput, 3s), InputEnd::Reset);
  EXPECT_TRUE(upstreamInput.empty());
}

#ifdef AERONET_POSIX
TEST(Http2ConnectTest, UnresolvedTargetIsAnswered504AfterKeepAliveTimeout) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "localhost");
  // The keep-alive timeout also bounds the idleness of the connection setup, which can exceed 300 ms on a loaded
  // machine (a client stalled within its TLS handshake): the connection is set up with the default one, and kept busy
  // by a request waiting for its body while the timeout is short.
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());
  const uint32_t openStreamId = client.openRequestStream("POST", "/");
  ASSERT_GT(openStreamId, 0U);
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withKeepAliveTimeout(100ms); });

  // The resolutions never complete: only the keep-alive timeout can answer the CONNECT stream.
  const test::GetAddrInfoHold getAddrInfoHold;
  // A stream reset while its target is resolved is not answered (its RST_STREAM is sent with the next request).
  const uint32_t resetStreamId = client.sendConnect("localhost:9");
  ASSERT_GT(resetStreamId, 0U);
  client.connection().sendRstStream(resetStreamId, http2::ErrorCode::Cancel);
  const uint32_t streamId = client.sendConnect("localhost:9");
  ASSERT_GT(streamId, 0U);
  const auto response = client.waitAndGetResponse(streamId, 5s).value_or(test::TlsHttp2Client::Response{});
  EXPECT_EQ(response.statusCode, 504);

  // The connection still serves the other streams.
  EXPECT_EQ(client.get("/").statusCode, 404);
  ASSERT_TRUE(client.sendTunnelData(openStreamId, {}, true));
  EXPECT_EQ(client.waitAndGetResponse(openStreamId).value_or(test::TlsHttp2Client::Response{}).statusCode, 404);
}

// The keep-alive timeout bounds the resolution from the CONNECT request, not from before the handler it waited for.
TEST(Http2ConnectTest, SlowSynchronousHandlerDoesNotShortenTheResolution) {
  static constexpr std::chrono::milliseconds kKeepAliveTimeout{100};
  static constexpr std::chrono::milliseconds kHandlerDuration{150};
  const test::TimeSkip timeSkip;
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "localhost");
  ts.setDefault([](const HttpRequestView&) {
    test::TimeSkip::Advance(kHandlerDuration);
    return HttpResponse("slow");
  });
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());
  // Its open stream keeps the connection busy while the timeout is short.
  const uint32_t slowStreamId = client.openRequestStream("POST", "/slow");
  ASSERT_GT(slowStreamId, 0U);
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withKeepAliveTimeout(kKeepAliveTimeout); });

  // The resolution never completes: only the keep-alive timeout can answer the CONNECT stream.
  const test::GetAddrInfoHold getAddrInfoHold;
  const auto sendTp = std::chrono::steady_clock::now();
  // The end of the slow request is sent with the CONNECT request: the server reads both at once.
  ASSERT_EQ(client.connection().sendData(slowStreamId, {}, true), http2::ErrorCode::NoError);
  const uint32_t streamId = client.sendConnect("localhost:9");
  ASSERT_GT(streamId, 0U);
  const auto response = client.waitAndGetResponse(streamId, 5s).value_or(test::TlsHttp2Client::Response{});
  EXPECT_EQ(response.statusCode, 504);
  EXPECT_GE(std::chrono::steady_clock::now() - sendTp, kHandlerDuration + kKeepAliveTimeout);
  EXPECT_EQ(client.waitAndGetResponse(slowStreamId).value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
}

TEST(Http2ConnectTest, TooManyUnresolvedTargetsAreAnswered503) {
  // A server thread lets at most 256 CONNECT requests wait for the resolution of their target (see
  // TunnelManager::kMaxPendingTunnels): the next ones are refused right away.
  static constexpr uint32_t kMaxPendingTunnels = 256;
  test::TlsHttp2TestServer ts;
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withConnectAllowlist({"localhost"});
    cfg.http2.maxConcurrentStreams = 2 * kMaxPendingTunnels;
  });
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  test::GetAddrInfoDelayGuard getAddrInfoDelayGuard(2000);
  for (uint32_t idx = 0; idx < kMaxPendingTunnels; ++idx) {
    ASSERT_GT(client.sendConnect("localhost:9"), 0U);
  }
  const auto start = std::chrono::steady_clock::now();
  const uint32_t streamId = client.sendConnect("localhost:9");
  ASSERT_GT(streamId, 0U);
  const auto response = client.waitAndGetResponse(streamId, 1500ms).value_or(test::TlsHttp2Client::Response{});
  EXPECT_EQ(response.statusCode, 503);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1000ms);
}

// A stream reset while its target is resolved forgets its resolution: it no longer takes one of the 256 places. A
// client resetting its CONNECT streams kept them, the next CONNECT requests (of any client) being answered 503.
TEST(Http2ConnectTest, StreamsResetWhileTheirTargetIsResolvedFreeTheirPlace) {
  static constexpr uint32_t kMaxPendingTunnels = 256;
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "localhost");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  const test::GetAddrInfoHold getAddrInfoHold;
  for (uint32_t idx = 0; idx <= kMaxPendingTunnels; ++idx) {
    const uint32_t resetStreamId = client.sendConnect("localhost:9");
    ASSERT_GT(resetStreamId, 0U);
    ASSERT_TRUE(client.resetStream(resetStreamId));
  }
  const uint32_t streamId = client.sendConnect("localhost:9");
  ASSERT_GT(streamId, 0U);
  // Answered once the server processed the frames sent before: the CONNECT stream waits for its resolution, or got its
  // 503 right away.
  EXPECT_EQ(client.get("/").statusCode, 404);
  test::ReleaseGetAddrInfoCalls();
  // Resolved after the resolutions in progress (not interrupted), then refused: nothing listens on the discard port.
  const auto response = client.waitAndGetResponse(streamId, 5s).value_or(test::TlsHttp2Client::Response{});
  EXPECT_EQ(response.statusCode, 502);
}
#endif

#ifdef AERONET_LINUX
// The 200 response of a CONNECT stream waits for the connection to its target, as over HTTP/1.1: its client may only
// send the credit it has left meanwhile, forwarded once connected.
TEST(Http2ConnectTest, ConnectResponseWaitsForTheConnectionToTheTarget) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());
  test::StalledListener target;

  const uint32_t streamId = client.sendConnect("127.0.0.1:" + std::to_string(target.port()));
  ASSERT_GT(streamId, 0U);
  ASSERT_TRUE(test::WaitForConnectionInProgress(target.port(), true, 5s));
  EXPECT_EQ(client.get("/").statusCode, 404);  // answered after what the server sent before
  EXPECT_FALSE(client.waitForResponseHeaders(streamId, 1ms).has_value());
  constexpr std::string_view kEarly = "sent-before-the-200";
  ASSERT_TRUE(client.sendTunnelData(streamId, std::as_bytes(std::span(kEarly))));

  const NativeHandle upstream = target.release(5s);
  const auto response = client.waitForResponseHeaders(streamId, 5s).value_or(test::TlsHttp2Client::Response{});
  ASSERT_EQ(response.statusCode, 200);
  EXPECT_EQ(test::recvWithTimeout(upstream, 2s, kEarly.size()), kEarly);
  constexpr std::string_view kReply = "sent-by-the-target";
  test::sendAll(upstream, kReply);
  RawChars received;
  client.receiveTunnelData(received, streamId);
  EXPECT_EQ(std::string_view(received.data(), received.size()), kReply);
}

// A stream reset while the connection to its target is in progress closes it, and so does the close of its client
// connection: it never comes, even once its SYN would be retransmitted (the kernel retransmits the SYN of a socket in
// progress only).
TEST(Http2ConnectTest, ConnectionInProgressClosesWithItsStreamOrItsClient) {
  test::TlsHttp2TestServer ts;
  AllowConnectHost(ts, "127.0.0.1");
  for (const bool closeClient : {false, true}) {
    SCOPED_TRACE(closeClient ? "client closed" : "stream reset");
    test::StalledListener target;
    {
      test::TlsHttp2Client client(ts.port());
      ASSERT_TRUE(client.isConnected());
      const uint32_t streamId = client.sendConnect("127.0.0.1:" + std::to_string(target.port()));
      ASSERT_GT(streamId, 0U);
      ASSERT_TRUE(test::WaitForConnectionInProgress(target.port(), true, 5s));
      if (!closeClient) {
        ASSERT_TRUE(client.resetStream(streamId));
        // The connection survives its stream.
        EXPECT_EQ(client.get("/").statusCode, 404);
      }
    }
    EXPECT_TRUE(test::WaitForConnectionInProgress(target.port(), false, 5s));
  }
}
#endif
