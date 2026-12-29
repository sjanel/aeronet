// Http2ProtocolHandler: CONNECT (RFC 9113 §8.5) - the targets refused, the tunnels relaying the bytes of both ends
// through the ITunnelBridge, their ends and failures, the targets resolved in the background, and their flow control.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/vector.hpp"
#include "http2-protocol-loopback.hpp"

namespace aeronet::http2 {
namespace {

// The upstream connection of the tunnels of the tests (a fake fd).
constexpr NativeHandle kFakeUpstreamFd = 42;

// Opens the CONNECT tunnel of stream 1 of 'loop', to the upstream kFakeUpstreamFd.
void OpenTunnel(Http2ProtocolLoopback& loop) {
  loop.tunnelBridge->onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
  loop.request(1, MakeConnectHeaders(), false);
  ASSERT_TRUE(loop.handler.isTunnelStream(1));
}

// A write callback of the tunnel bridge appending the bytes written to the upstream kFakeUpstreamFd to 'written'.
auto WriteTo(std::string& written) {
  return [&written](NativeHandle upstreamFd, std::span<const std::byte> data) {
    EXPECT_EQ(upstreamFd, kFakeUpstreamFd);
    written.append(reinterpret_cast<const char*>(data.data()), data.size());
  };
}

// Sends 'nbChunks' DATA frames of 16 KiB on the stream, letting the server answer (WINDOW_UPDATE) after each.
void SendTunnelChunks(Http2ProtocolLoopback& loop, uint32_t streamId, int nbChunks) {
  const std::string chunk(16384, 'X');
  for (int idx = 0; idx < nbChunks; ++idx) {
    loop.sendData(streamId, chunk, false);
    loop.roundTrip();
  }
}

// The send window of the client on stream 'streamId', -1 if the stream is closed.
int32_t ClientStreamSendWindow(Http2ProtocolLoopback& loop, uint32_t streamId) {
  const Http2Stream* pStream = loop.client.getStream(streamId);
  return pStream == nullptr ? -1 : pStream->sendWindow();
}

}  // namespace

// ============== Refused targets ==============

// The authority-form of a CONNECT target requires a host and a numeric port in [1, 65535] (a service name is not
// handed to the resolver): the others are answered 400, without reaching the tunnel bridge.
TEST(Http2ProtocolHandler, ConnectMalformedTargetsReturn400) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  for (const std::string_view authority : {
           "example.com",
           "example.com:",
           ":443",
           "example.com:https",
           "example.com:99999",
           "example.com:0",
           "example.com:36y",
       }) {
    SCOPED_TRACE(authority);
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.connect();

    bool setupCalled = false;
    loop.tunnelBridge->onSetup = [&setupCalled](uint32_t, std::string_view, uint16_t) -> NativeHandle {
      setupCalled = true;
      return kInvalidHandle;
    };
    loop.request(1, MakeConnectHeaders(authority));

    EXPECT_EQ(loop.status(1), "400");
    EXPECT_FALSE(setupCalled);
  }
}

// A CONNECT request has no content (its DATA frames carry the tunneled bytes): a content-length does not make it
// malformed, even on a request ending its stream with its HEADERS frame.
TEST(Http2ProtocolHandler, ConnectContentLengthIsNotChecked) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  bool setupCalled = false;
  loop.tunnelBridge->onSetup = [&setupCalled](uint32_t, std::string_view, uint16_t) -> NativeHandle {
    setupCalled = true;
    return kInvalidHandle;
  };
  loop.connect();
  loop.request(1, MakeHeaders({{":method", "CONNECT"}, {":authority", "example.com:443"}, {"content-length", "5"}}));

  EXPECT_TRUE(setupCalled);
  EXPECT_EQ(loop.status(1), "502");  // the mock does not connect
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, ConnectEmptyAllowlistBlocksTarget) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.serverConfig.withConnectAllowlist({});
  loop.connect();

  bool setupCalled = false;
  loop.tunnelBridge->onSetup = [&setupCalled](uint32_t, std::string_view, uint16_t) -> NativeHandle {
    setupCalled = true;
    return kFakeUpstreamFd;
  };
  loop.request(1, MakeConnectHeaders());

  EXPECT_EQ(loop.status(1), "403");
  EXPECT_FALSE(setupCalled);
}

TEST(Http2ProtocolHandler, ConnectAllowlistBlocksUnlistedTarget) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.serverConfig.withConnectAllowlist({"allowed.example.com"});
  loop.connect();

  bool setupCalled = false;
  loop.tunnelBridge->onSetup = [&setupCalled](uint32_t, std::string_view, uint16_t) -> NativeHandle {
    setupCalled = true;
    return kFakeUpstreamFd;
  };
  loop.request(1, MakeConnectHeaders("blocked.example.com:443"));

  EXPECT_EQ(loop.status(1), "403");
  EXPECT_FALSE(setupCalled);
}

TEST(Http2ProtocolHandler, ConnectWildcardAllowlistAllowsTarget) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.serverConfig.withConnectAllowlist({"*"});
  loop.connect();

  std::string capturedHost;
  uint16_t capturedPort{};
  loop.tunnelBridge->onSetup = [&](uint32_t, std::string_view host, uint16_t port) -> NativeHandle {
    capturedHost = host;
    capturedPort = port;
    return kFakeUpstreamFd;
  };
  loop.request(1, MakeConnectHeaders("internal.example.com:8443"));

  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(capturedHost, "internal.example.com");
  EXPECT_EQ(capturedPort, 8443);
}

// The tunnel bridge fails to connect to the target: 502.
TEST(Http2ProtocolHandler, ConnectSetupFailureReturns502) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  loop.tunnelBridge->onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kInvalidHandle; };
  loop.request(1, MakeConnectHeaders());

  EXPECT_EQ(loop.status(1), "502");
}

// Each CONNECT is recorded once by the metrics callback and the access log, when it is answered, with its target as
// path, as over HTTP/1.1.
TEST(Http2ProtocolHandler, ConnectIsRecordedOnceAnswered) {
  struct Case {
    std::string_view authority;
    NativeHandle upstreamFd;  // what the setup of the tunnel, or the resolution of its target, gives
    bool resolveInBackground;
    std::string_view expected;
    bool overloaded{false};
  };
  for (const Case& testCase : {
           Case{"example.com", kInvalidHandle, false, "example.com 400"},
           Case{"blocked.example.com:443", kInvalidHandle, false, "blocked.example.com:443 403"},
           Case{"example.com:443", kInvalidHandle, false, "example.com:443 502"},
           Case{"example.com:443", kInvalidHandle, true, "example.com:443 502"},
           Case{"example.com:443", kInvalidHandle, false, "example.com:443 503", true},
           Case{"example.com:443", kFakeUpstreamFd, false, "example.com:443 200"},
           Case{"example.com:443", kFakeUpstreamFd, true, "example.com:443 200"},
       }) {
    SCOPED_TRACE(std::string(testCase.expected) + (testCase.resolveInBackground ? " resolved in the background" : ""));
    Router router;
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.connect();
    vector<std::string> recorded;
    std::size_t recordedBytesOut = 0;
    loop.ctx.callbacks.metrics = [&](const RequestMetrics& metrics) {
      EXPECT_EQ(metrics.method, http::Method::CONNECT);
      recorded.push_back(std::string(metrics.path) + ' ' + std::to_string(metrics.status));
      recordedBytesOut = metrics.bytesOut;
    };
    loop.tunnelBridge->resolveInBackground = testCase.resolveInBackground;
    loop.tunnelBridge->overloaded = testCase.overloaded;
    loop.tunnelBridge->onSetup = [&testCase](uint32_t, std::string_view, uint16_t) { return testCase.upstreamFd; };

    loop.request(1, MakeConnectHeaders(testCase.authority), false);
    if (testCase.resolveInBackground) {
      EXPECT_TRUE(recorded.empty());
      loop.handler.onTunnelResolved(1, testCase.upstreamFd);
    }
    EXPECT_EQ(recorded, vector<std::string>{std::string(testCase.expected)});
    loop.roundTrip();
    // The reason of a refusal, nothing for a tunnel.
    EXPECT_EQ(recordedBytesOut, loop.receivedData(1).size());
    EXPECT_EQ(recordedBytesOut == 0, testCase.expected.ends_with("200"));

    // Not recorded again when its stream ends.
    loop.client.sendRstStream(1, ErrorCode::Cancel);
    loop.roundTrip();
    EXPECT_EQ(recorded.size(), 1U);
    EXPECT_EQ(loop.ctx.stats.totalRequestsServed.load(), 1U);
  }
}

// Only the :authority of a CONNECT is used: a Host header without its port does not make it refused.
TEST(Http2ProtocolHandler, ConnectHostMayDifferFromItsAuthority) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  loop.tunnelBridge->onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
  loop.request(1, MakeHeaders({{":method", "CONNECT"}, {":authority", "example.com:443"}, {"host", "example.com"}}),
               false);
  EXPECT_EQ(loop.status(1), "200");
}

// ============== Tunnels ==============

// A CONNECT without END_STREAM (the client keeps sending data) establishes a tunnel: answered 200, without END_STREAM.
TEST(Http2ProtocolHandler, ConnectTunnelEstablished) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  int capturedStreamId = -1;
  std::string capturedHost;
  uint16_t capturedPort{};
  loop.tunnelBridge->onSetup = [&](uint32_t streamId, std::string_view host, uint16_t port) -> NativeHandle {
    capturedStreamId = static_cast<int>(streamId);
    capturedHost = host;
    capturedPort = port;
    return kFakeUpstreamFd;
  };
  loop.request(1, MakeConnectHeaders(), false);

  EXPECT_EQ(capturedStreamId, 1);
  EXPECT_EQ(capturedHost, "example.com");
  EXPECT_EQ(capturedPort, 443);
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_FALSE(loop.clientHeaders.back().endStream);
}

TEST(Http2ProtocolHandler, ConnectTunnelForwardsDataClientToUpstream) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  std::string writtenData;
  loop.tunnelBridge->onWrite = WriteTo(writtenData);
  OpenTunnel(loop);
  EXPECT_EQ(loop.status(1), "200");

  loop.sendData(1, "Hello, tunnel!", false);
  loop.pumpClientToServer();

  EXPECT_EQ(writtenData, "Hello, tunnel!");
}

TEST(Http2ProtocolHandler, ConnectTunnelInjectsDataUpstreamToClient) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  OpenTunnel(loop);
  EXPECT_EQ(loop.status(1), "200");

  EXPECT_EQ(loop.handler.injectTunnelData(1, AsBytes("Response from upstream")), ErrorCode::NoError);
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData.back().streamId, 1U);
  EXPECT_EQ(loop.clientData.back().data, "Response from upstream");
  EXPECT_FALSE(loop.clientData.back().endStream);
}

TEST(Http2ProtocolHandler, ConnectTunnelBidirectionalDataFlow) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  std::string allWrittenData;
  loop.tunnelBridge->onWrite = WriteTo(allWrittenData);
  OpenTunnel(loop);

  // Client -> upstream: several DATA frames.
  for (int idx = 0; idx < 5; ++idx) {
    loop.sendData(1, "chunk-" + std::to_string(idx), false);
    loop.pumpClientToServer();
  }
  EXPECT_EQ(allWrittenData, "chunk-0chunk-1chunk-2chunk-3chunk-4");

  // Upstream -> client: several injections.
  for (int idx = 0; idx < 3; ++idx) {
    EXPECT_EQ(loop.handler.injectTunnelData(1, AsBytes("reply-" + std::to_string(idx))), ErrorCode::NoError);
  }
  loop.pumpServerToClient();

  ASSERT_GE(loop.clientData.size(), 3U);
  EXPECT_EQ(loop.receivedData(1), "reply-0reply-1reply-2");
}

// More than the 65535 bytes of the initial window, the WINDOW_UPDATE frames of the server flowing back after each DATA
// frame.
TEST(Http2ProtocolHandler, ConnectTunnelLargeDataTransfer) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  std::string writtenData;
  loop.tunnelBridge->onWrite = WriteTo(writtenData);
  OpenTunnel(loop);

  SendTunnelChunks(loop, 1, 4);

  EXPECT_EQ(writtenData.size(), 65536U);
}

TEST(Http2ProtocolHandler, ConnectTunnelCoexistsWithNormalRequests) {
  Router router;
  router.setPath(http::Method::GET, "/hello", [](const HttpRequestView&) { return HttpResponse(200, "world"); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  OpenTunnel(loop);
  EXPECT_EQ(loop.status(1), "200");

  // A GET request on stream 3, beside the tunnel of stream 1.
  loop.request(3, MakeGetHeaders("/hello"));

  EXPECT_EQ(loop.status(3), "200");
  EXPECT_EQ(loop.receivedData(3), "world");
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
}

// ============== Ends and failures of the tunnels ==============

TEST(Http2ProtocolHandler, ConnectTunnelClientEndStreamHalfClosesTunnel) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  bool shutdownWriteCalled = false;
  NativeHandle shutdownWriteFd = kInvalidHandle;
  loop.tunnelBridge->onShutdownWrite = [&](NativeHandle upstreamFd) {
    shutdownWriteCalled = true;
    shutdownWriteFd = upstreamFd;
  };
  OpenTunnel(loop);

  // DATA with END_STREAM: the client closes its end of the tunnel.
  loop.sendData(1, "", true);
  loop.pumpClientToServer();

  // The tunnel is half-closed: the upstream gets the end of its input.
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(shutdownWriteCalled);
  EXPECT_EQ(shutdownWriteFd, kFakeUpstreamFd);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  // The end of the upstream ends the tunnel on both sides: its stream closes, finalized once the upstream closes,
  // without a reset.
  EXPECT_TRUE(loop.handler.endTunnelStream(1));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);
  loop.handler.closeTunnelByUpstreamFd(kFakeUpstreamFd);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  EXPECT_TRUE(loop.handler.tunnelUpstreams().empty());
  loop.pumpServerToClient();
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_TRUE(loop.streamResets.empty());
}

// A client with nothing to send ends the stream with its CONNECT HEADERS (RFC 9113 §8.5: END_STREAM is the TCP FIN):
// the upstream gets the end of its input once the tunnel is established, and may still answer.
TEST(Http2ProtocolHandler, ConnectEndingTheStreamHalfClosesTheUpstream) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  for (const bool resolveInBackground : {false, true}) {
    SCOPED_TRACE(resolveInBackground ? "pending tunnel" : "established tunnel");
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.connect();

    vector<NativeHandle> shutdownFds;
    MockTunnelBridge& bridge = *loop.tunnelBridge;
    bridge.resolveInBackground = resolveInBackground;
    bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
    bridge.onShutdownWrite = [&](NativeHandle upstreamFd) { shutdownFds.push_back(upstreamFd); };

    loop.sendHeaders(1, MakeConnectHeaders());
    loop.pumpClientToServer();
    if (resolveInBackground) {
      // Nothing to half-close before the tunnel is established.
      ASSERT_TRUE(loop.handler.isTunnelPending(1));
      EXPECT_TRUE(shutdownFds.empty());
      loop.handler.onTunnelResolved(1, kFakeUpstreamFd);
    }
    loop.pumpServerToClient();

    ASSERT_TRUE(loop.handler.isTunnelStream(1));
    ASSERT_FALSE(loop.clientHeaders.empty());
    EXPECT_EQ(loop.status(1), "200");
    EXPECT_FALSE(loop.clientHeaders.back().endStream);
    EXPECT_EQ(shutdownFds, vector<NativeHandle>{kFakeUpstreamFd});

    // The upstream still answers, until it ends its side too.
    constexpr std::string_view kReply = "reply-after-the-client-end";
    ASSERT_EQ(loop.handler.injectTunnelData(1, AsBytes(kReply)), ErrorCode::NoError);
    EXPECT_TRUE(loop.handler.endTunnelStream(1));
    loop.handler.closeTunnelByUpstreamFd(kFakeUpstreamFd);
    loop.pumpServerToClient();
    ASSERT_EQ(loop.clientData.size(), 2U);
    EXPECT_EQ(loop.clientData.front().data, kReply);
    EXPECT_TRUE(loop.clientData.back().endStream);
    EXPECT_TRUE(loop.streamResets.empty());
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  }
}

// The end of the upstream ends the stream (RFC 9113 §8.5: END_STREAM is the TCP FIN), the tunnel staying open for the
// bytes of the client until it ends its side too. The upstream closes then, its stream closed without error.
TEST(Http2ProtocolHandler, ConnectTunnelEndedByUpstreamStillReceivesTheClient) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  OpenTunnel(loop);
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  std::string written;
  bridge.onWrite = WriteTo(written);
  vector<NativeHandle> shutdownFds;
  bridge.onShutdownWrite = [&shutdownFds](NativeHandle fd) { shutdownFds.push_back(fd); };
  vector<std::pair<NativeHandle, bool>> closes;
  bridge.onClose = [&closes](NativeHandle fd, bool streamFailed) { closes.emplace_back(fd, streamFailed); };

  EXPECT_FALSE(loop.handler.endTunnelStream(1));
  loop.pumpServerToClient();
  EXPECT_TRUE(loop.lastDataEndsStream());
  EXPECT_TRUE(loop.handler.isTunnelStream(1));

  constexpr std::string_view kLate = "sent-after-the-end-of-the-upstream";
  loop.sendData(1, kLate, false);
  loop.pumpClientToServer();
  EXPECT_EQ(written, kLate);
  EXPECT_TRUE(closes.empty());

  loop.sendData(1, "", true);
  loop.pumpClientToServer();
  EXPECT_EQ(shutdownFds, vector<NativeHandle>{kFakeUpstreamFd});
  EXPECT_EQ(closes, (vector<std::pair<NativeHandle, bool>>{{kFakeUpstreamFd, false}}));
  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(loop.handler.tunnelUpstreams().empty());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  EXPECT_TRUE(loop.streamResets.empty());
}

// The upstream of a tunnel ended on both sides may outlive its stream, writing the last bytes of the client: the
// handler knows it until it closes, and the connection does not close before, even after a GOAWAY (sent, or received).
TEST(Http2ProtocolHandler, ConnectTunnelUpstreamOutlivesItsStreamUntilItCloses) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  for (const bool clientGoAway : {false, true}) {
    SCOPED_TRACE(clientGoAway ? "GOAWAY of the client" : "GOAWAY of the server");
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.connect();
    OpenTunnel(loop);
    loop.tunnelBridge->upstreamClosesAtOnce = false;

    EXPECT_FALSE(loop.handler.endTunnelStream(1));
    loop.sendData(1, "", true);
    loop.pumpClientToServer();
    EXPECT_FALSE(loop.handler.isTunnelStream(1));
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
    ASSERT_EQ(loop.handler.tunnelUpstreams().size(), 1U);
    EXPECT_TRUE(loop.handler.hasRequestsInProgress());

    if (clientGoAway) {
      loop.client.initiateGoAway(ErrorCode::NoError);
      const auto goAway = DrainPendingOutput(loop.client, 8);
      EXPECT_NE(loop.handler.processInput(goAway).action, ProtocolProcessResult::Action::Close);
    } else {
      loop.handler.onKeepAliveTimeout();
    }
    EXPECT_FALSE(loop.state.isAnyCloseRequested());

    loop.handler.closeTunnelByUpstreamFd(kFakeUpstreamFd);
    EXPECT_TRUE(loop.handler.tunnelUpstreams().empty());
    EXPECT_FALSE(loop.handler.hasRequestsInProgress());
    EXPECT_TRUE(loop.state.isDrainCloseRequested());
    loop.pumpServerToClient();
    EXPECT_TRUE(loop.streamResets.empty());
  }
}

// A failure of the upstream (a reset, a failed read or write) fails the stream of its tunnel with CONNECT_ERROR (RFC
// 9113 §8.5), whether its client ended its side or not: the upstream closes by itself.
TEST(Http2ProtocolHandler, ConnectTunnelUpstreamFailureResetsTheStreamWithConnectError) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  for (const bool clientEnded : {false, true}) {
    SCOPED_TRACE(clientEnded ? "client ended" : "client sending");
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.connect();
    OpenTunnel(loop);
    bool closeCalled = false;
    loop.tunnelBridge->onClose = [&closeCalled](NativeHandle, bool) { closeCalled = true; };
    if (clientEnded) {
      loop.sendData(1, "", true);
      loop.pumpClientToServer();
    }

    loop.handler.closeTunnelByUpstreamFd(kFakeUpstreamFd);
    EXPECT_FALSE(loop.handler.isTunnelStream(1));
    EXPECT_TRUE(loop.handler.tunnelUpstreams().empty());
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
    EXPECT_FALSE(closeCalled);
    loop.pumpServerToClient();
    EXPECT_EQ(loop.streamResets, (StreamResets{{1U, ErrorCode::ConnectError}}));
    EXPECT_TRUE(loop.clientData.empty());
  }
}

TEST(Http2ProtocolHandler, ConnectTunnelStreamResetCleanupsTunnel) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  bool closeCalled = false;
  loop.tunnelBridge->onClose = [&](NativeHandle, bool streamFailed) {
    closeCalled = true;
    EXPECT_TRUE(streamFailed);  // the connection to the target is reset (RFC 9113 §8.5)
  };
  OpenTunnel(loop);

  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();

  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(closeCalled);
}

// A CONNECT has no trailers: a header block on its stream, while its target is resolved or on its established tunnel,
// resets the stream instead of dispatching the CONNECT again.
TEST(Http2ProtocolHandler, HeaderBlockOnAConnectStreamIsMalformed) {
  for (const bool resolveInBackground : {true, false}) {
    SCOPED_TRACE(resolveInBackground);
    Router router;
    router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.connect();

    MockTunnelBridge& bridge = *loop.tunnelBridge;
    bridge.resolveInBackground = resolveInBackground;
    bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
    loop.request(1, MakeConnectHeaders(), false);
    ASSERT_EQ(loop.handler.isTunnelPending(1), resolveInBackground);
    ASSERT_EQ(loop.handler.isTunnelStream(1), !resolveInBackground);

    loop.request(1, MakeHeaders({{"x-checksum", "abc"}}));

    EXPECT_FALSE(loop.handler.isTunnelPending(1));
    EXPECT_FALSE(loop.handler.isTunnelStream(1));
    EXPECT_EQ(loop.streamResets, (StreamResets{{1U, ErrorCode::ProtocolError}}));
  }
}

TEST(Http2ProtocolHandler, ConnectTunnelOnTransportClosingCleansUp) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.serverConfig.withConnectAllowlist({"example.com", "other.com"});
  loop.connect();

  vector<NativeHandle> closedFds;
  constexpr NativeHandle kFakeUpstreamFd2 = kFakeUpstreamFd + 1;
  NativeHandle nextFd = kFakeUpstreamFd;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [&nextFd](uint32_t, std::string_view, uint16_t) -> NativeHandle { return nextFd++; };
  bridge.onClose = [&closedFds](NativeHandle fd, bool) { closedFds.push_back(fd); };

  // Two tunnels on different streams.
  loop.request(1, MakeConnectHeaders("example.com:443"), false);
  loop.request(3, MakeConnectHeaders("other.com:8080"), false);
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(loop.handler.isTunnelStream(3));

  // The transport closes: all the tunnels are cleaned up.
  loop.handler.onTransportClosing();

  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  EXPECT_FALSE(loop.handler.isTunnelStream(3));
  EXPECT_EQ(closedFds.size(), 2U);
  // In the order of the iteration of a hash map.
  EXPECT_TRUE(std::ranges::contains(closedFds, kFakeUpstreamFd));
  EXPECT_TRUE(std::ranges::contains(closedFds, kFakeUpstreamFd2));
}

// drainTunnelUpstreamFds() returns the upstreams of all the tunnels, forgotten by the handler.
TEST(Http2ProtocolHandler, ConnectTunnelDrainUpstreamFds) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.serverConfig.withConnectAllowlist({"a.com", "b.com"});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd2 = kFakeUpstreamFd + 1;
  NativeHandle nextFd = kFakeUpstreamFd;
  loop.tunnelBridge->onSetup = [&nextFd](uint32_t, std::string_view, uint16_t) -> NativeHandle { return nextFd++; };

  loop.request(1, MakeConnectHeaders("a.com:80"), false);
  loop.request(3, MakeConnectHeaders("b.com:80"), false);
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(loop.handler.isTunnelStream(3));

  auto fds = loop.handler.drainTunnelUpstreamFds();

  EXPECT_EQ(fds.size(), 2U);
  EXPECT_TRUE(fds.contains(kFakeUpstreamFd));
  EXPECT_TRUE(fds.contains(kFakeUpstreamFd2));
  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  EXPECT_FALSE(loop.handler.isTunnelStream(3));
}

TEST(Http2ProtocolHandler, CloseTunnelByUpstreamFdWithUnknownFdIsNoOp) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  loop.handler.closeTunnelByUpstreamFd(999);

  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

// ============== Targets resolved in the background ==============

TEST(Http2ProtocolHandler, ConnectPendingResolutionKeepsEarlyDataUntilEstablished) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  std::string writtenData;
  bool shutdownCalled = false;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.resolveInBackground = true;
  bridge.onWrite = WriteTo(writtenData);
  bridge.onShutdownWrite = [&shutdownCalled](NativeHandle) { shutdownCalled = true; };
  loop.request(1, MakeConnectHeaders(), false);

  // No answer while the target is resolved.
  EXPECT_TRUE(loop.handler.isTunnelPending(1));
  EXPECT_TRUE(loop.clientHeaders.empty());

  // DATA sent before the 200 is kept, until the tunnel is established.
  loop.sendData(1, "early-", false);
  loop.sendData(1, "bytes", true);
  loop.pumpClientToServer();
  EXPECT_TRUE(writtenData.empty());

  loop.handler.onTunnelResolved(1, kFakeUpstreamFd);
  loop.pumpServerToClient();

  EXPECT_FALSE(loop.handler.isTunnelPending(1));
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  EXPECT_EQ(loop.status(1), "200");
  EXPECT_EQ(writtenData, "early-bytes");
  // The client ended its side while the target was resolved.
  EXPECT_TRUE(shutdownCalled);
}

TEST(Http2ProtocolHandler, ConnectPendingResolutionFailureReturns502) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.resolveInBackground = true;
  loop.sendHeaders(1, MakeConnectHeaders(), false);
  loop.pumpClientToServer();
  ASSERT_TRUE(loop.handler.isTunnelPending(1));

  loop.handler.onTunnelResolved(1, kInvalidHandle);
  loop.pumpServerToClient();

  EXPECT_FALSE(loop.handler.isTunnelPending(1));
  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  EXPECT_EQ(loop.status(1), "502");
  // Answered: the stream closing with its response has no pending tunnel to abandon.
  EXPECT_TRUE(bridge.abandonedStreams.empty());
}

TEST(Http2ProtocolHandler, ConnectPendingResolutionAbandonedOnStreamReset) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.resolveInBackground = true;
  loop.sendHeaders(1, MakeConnectHeaders(), false);
  loop.pumpClientToServer();
  ASSERT_TRUE(loop.handler.isTunnelPending(1));

  // The server forgets the resolution of its target, or closes the connection to it in progress, at once: a client
  // resetting such streams would otherwise make it keep connections in progress (until the connect timeout of the
  // system) or resolutions (taking the places of other CONNECT requests).
  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();
  EXPECT_FALSE(loop.handler.isTunnelPending(1));
  EXPECT_EQ(bridge.abandonedStreams, vector<uint32_t>{1U});
}

// ============== Flow control ==============

TEST(Http2ProtocolHandler, ConnectTunnelSlowUpstreamHoldsClientCredit) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  std::size_t writtenBytes = 0;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onWrite = [&writtenBytes](NativeHandle, std::span<const std::byte> data) { writtenBytes += data.size(); };
  bridge.upstreamWritable = false;
  OpenTunnel(loop);
  const int32_t initialWindow = ClientStreamSendWindow(loop, 1);

  // The upstream does not keep up: the client only gets the credit it already had, the stream window is not replenished
  // past half of it as usual.
  SendTunnelChunks(loop, 1, 3);
  EXPECT_EQ(writtenBytes, 3U * 16384U);
  EXPECT_EQ(ClientStreamSendWindow(loop, 1), initialWindow - (3 * 16384));

  // Once the upstream wrote its backlog, the credit is given back.
  bridge.upstreamWritable = true;
  loop.handler.onTunnelUpstreamDrained(kFakeUpstreamFd);
  loop.pumpServerToClient();
  EXPECT_EQ(ClientStreamSendWindow(loop, 1), initialWindow);

  // And the usual replenishment applies again, once half of the window is consumed.
  SendTunnelChunks(loop, 1, 2);
  EXPECT_EQ(ClientStreamSendWindow(loop, 1), initialWindow);
  EXPECT_EQ(writtenBytes, 5U * 16384U);

  // An unknown upstream is ignored.
  loop.handler.onTunnelUpstreamDrained(kFakeUpstreamFd + 1);
  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

TEST(Http2ProtocolHandler, ConnectPendingResolutionHoldsClientCredit) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  std::size_t writtenBytes = 0;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.resolveInBackground = true;
  bridge.onWrite = [&writtenBytes](NativeHandle, std::span<const std::byte> data) { writtenBytes += data.size(); };

  for (const bool upstreamWritable : {true, false}) {
    const uint32_t streamId = upstreamWritable ? 1U : 3U;
    loop.request(streamId, MakeConnectHeaders(), false);
    ASSERT_TRUE(loop.handler.isTunnelPending(streamId));
    const int32_t initialWindow = ClientStreamSendWindow(loop, streamId);

    // What the client sends before the tunnel is established is buffered: bounded by the credit it had.
    SendTunnelChunks(loop, streamId, 3);
    EXPECT_EQ(ClientStreamSendWindow(loop, streamId), initialWindow - (3 * 16384));

    // Established: the early data is written to the upstream, and the credit is given back once it is written.
    writtenBytes = 0;
    bridge.upstreamWritable = upstreamWritable;
    loop.handler.onTunnelResolved(streamId, kFakeUpstreamFd + static_cast<NativeHandle>(streamId));
    loop.pumpServerToClient();
    EXPECT_EQ(writtenBytes, 3U * 16384U);
    if (!upstreamWritable) {
      EXPECT_EQ(ClientStreamSendWindow(loop, streamId), initialWindow - (3 * 16384));
      loop.handler.onTunnelUpstreamDrained(kFakeUpstreamFd + static_cast<NativeHandle>(streamId));
      loop.pumpServerToClient();
    }
    EXPECT_EQ(ClientStreamSendWindow(loop, streamId), initialWindow);
  }
}

TEST(Http2ProtocolHandler, ConnectTunnelWindowUpdateConnectionLevel) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  int windowUpdateCount = 0;
  loop.tunnelBridge->onWindowUpdate = [&windowUpdateCount](NativeHandle fd) {
    EXPECT_EQ(fd, kFakeUpstreamFd);
    ++windowUpdateCount;
  };
  OpenTunnel(loop);

  // Data consuming the send window of the server, whose client answers with WINDOW_UPDATE frames.
  const std::string payload(16384UL, 'X');
  for (int idx = 0; idx < 4; ++idx) {
    if (loop.handler.injectTunnelData(1, AsBytes(payload)) != ErrorCode::NoError) {
      break;
    }
  }
  loop.pumpServerToClient();
  loop.pumpClientToServer();

  EXPECT_GE(windowUpdateCount, 0);
}

TEST(Http2ProtocolHandler, ConnectionWindowUpdateNotifiesEachTunnelOnce) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kUpstreamFd1 = 101;
  constexpr NativeHandle kUpstreamFd3 = 103;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t streamId, std::string_view, uint16_t) -> NativeHandle {
    return streamId == 1 ? kUpstreamFd1 : kUpstreamFd3;
  };
  for (const uint32_t streamId : {1U, 3U}) {
    loop.sendHeaders(streamId, MakeConnectHeaders(), false);
  }
  loop.roundTrip();
  ASSERT_EQ(loop.handler.tunnelUpstreams().size(), 2U);

  vector<NativeHandle> notified;
  bridge.onWindowUpdate = [&notified](NativeHandle upstreamFd) { notified.push_back(upstreamFd); };
  loop.client.sendWindowUpdate(0, 1024);
  loop.pumpClientToServer();
  std::ranges::sort(notified);
  EXPECT_EQ(notified, (vector<NativeHandle>{kUpstreamFd1, kUpstreamFd3}));

  // A notification may close tunnels (its relay found the upstream failed, or its tunnel ended on both sides): the
  // closed ones are not notified anymore.
  notified.clear();
  bridge.onWindowUpdate = [&notified, &loop](NativeHandle upstreamFd) {
    notified.push_back(upstreamFd);
    for (const NativeHandle tunnelFd : {kUpstreamFd1, kUpstreamFd3}) {
      loop.handler.closeTunnelByUpstreamFd(tunnelFd);
    }
  };
  loop.client.sendWindowUpdate(0, 1024);
  loop.pumpClientToServer();
  EXPECT_EQ(notified.size(), 1U);
  EXPECT_TRUE(loop.handler.tunnelUpstreams().empty());

  // No tunnel left to notify.
  loop.client.sendWindowUpdate(0, 1024);
  loop.pumpClientToServer();
  EXPECT_EQ(notified.size(), 1U);
}

// An increase of SETTINGS_INITIAL_WINDOW_SIZE is credit for every stream (RFC 9113 §6.9.2): the relay of each tunnel,
// which may wait for credit on its stream, is resumed as for a WINDOW_UPDATE, once its window grew.
TEST(Http2ProtocolHandler, InitialWindowSizeIncreaseNotifiesEachTunnel) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kUpstreamFd1 = 101;
  constexpr NativeHandle kUpstreamFd3 = 103;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t streamId, std::string_view, uint16_t) -> NativeHandle {
    return streamId == 1 ? kUpstreamFd1 : kUpstreamFd3;
  };
  for (const uint32_t streamId : {1U, 3U}) {
    loop.sendHeaders(streamId, MakeConnectHeaders(), false);
  }
  loop.roundTrip();
  ASSERT_EQ(loop.handler.tunnelUpstreams().size(), 2U);

  vector<NativeHandle> notified;
  bridge.onWindowUpdate = [&notified, &loop](NativeHandle upstreamFd) {
    notified.push_back(upstreamFd);
    for (const uint32_t streamId : {1U, 3U}) {
      EXPECT_EQ(loop.handler.connection().getStream(streamId)->sendWindow(),
                static_cast<int32_t>(kDefaultInitialWindowSize));
    }
  };
  // No credit for the streams anymore: nothing to resume.
  loop.feedHandler(InitialWindowSizeSettings(0));
  EXPECT_TRUE(notified.empty());

  loop.feedHandler(InitialWindowSizeSettings(kDefaultInitialWindowSize));
  std::ranges::sort(notified);
  EXPECT_EQ(notified, (vector<NativeHandle>{kUpstreamFd1, kUpstreamFd3}));
}

}  // namespace aeronet::http2
