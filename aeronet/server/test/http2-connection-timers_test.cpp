// The timers of an HTTP/2 connection, checked by the maintenance of the server (internal::ConnectionMaintenance) at the
// deadline of the connection only, on a connection served in memory (test::ConnectionLoopback).

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-protocol-handler.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/vector.hpp"
#include "connection-loopback.hpp"

namespace aeronet::test {
namespace {

using namespace std::chrono_literals;

// The period of the maintenance of the server.
constexpr auto kTick = 100ms;

// The configuration of a server whose timeouts are 'http2', keepAliveTimeout not elapsing.
HttpServerConfig MakeConfig(const Http2Config& http2) {
  return HttpServerConfig{}.withKeepAliveTimeout(1h).withHttp2(http2);
}

Router MakeRouter() {
  Router router;
  router.setPath(http::Method::GET | http::Method::POST, "/",
                 [](const HttpRequestView&) { return HttpResponse(std::string(1000, 'x')); });
  return router;
}

// A connection of a server and its HTTP/2 client. The time only moves with advance().
struct Http2Timers {
  explicit Http2Timers(HttpServerConfig config) : loop(std::move(config), MakeRouter()) {
    clientSink.onGoAwayFn = [this](uint32_t, http2::ErrorCode errorCode, std::string_view debugData) {
      ++nbGoAways;
      goAwayError = errorCode;
      goAwayReason = debugData;
    };
    clientSink.onHeadersDecodedFn = [this](uint32_t, const SvToSvMap& headers, bool) {
      if (const auto it = headers.find(":status"); it != headers.end()) {
        statuses.emplace_back(it->second);
      }
    };
  }

  // Exchanges the prefaces and the SETTINGS frames.
  void connect() {
    client.sendClientPreface();
    exchange();
    ASSERT_TRUE(client.isOpen());
  }

  // Delivers 'bytes' to the server, as by an event of the connection.
  void feed(std::string_view bytes) {
    ConnectionState& state = loop.state();
    state.lastActivity = loop.ctx.connections.now;
    loop.ctx.maintenance.refreshKeepAliveDeadline(loop.ctx.connections.iterator(loop.fd()));
    loop.feed(bytes);
  }

  // Delivers the output of the client to the server, which it only reads with receive().
  void send() {
    std::string bytes;
    while (client.hasPendingOutput()) {
      const auto output = client.getPendingOutput();
      bytes.append(reinterpret_cast<const char*>(output.data()), output.size());
      client.onOutputWritten(output.size());
    }
    feed(bytes);
  }

  void receive() {
    const std::string output = loop.takeOutput();
    for (auto bytes = std::as_bytes(std::span<const char>(output)); !bytes.empty();) {
      const std::size_t nbConsumed = client.processInput(bytes).bytesConsumed;
      if (nbConsumed == 0) {
        break;
      }
      bytes = bytes.subspan(nbConsumed);
    }
  }

  void exchange() {
    do {
      send();
      receive();
    } while (client.hasPendingOutput());
  }

  // Sends a request without body, or its head only.
  void request(std::string_view method, bool endStream) {
    const std::string headers = ":method: " + std::string(method) + "\r\n:scheme: http\r\n:path: /\r\n";
    ASSERT_EQ(client.sendHeaders(nextStreamId, http::StatusCode{}, HeadersView(std::string_view(headers)), endStream),
              http2::ErrorCode::NoError);
    nextStreamId += 2U;
  }

  // Runs the maintenance of the server at 'time', without any before.
  void advanceTo(std::chrono::steady_clock::time_point time) {
    loop.ctx.connections.now = time;
    loop.ctx.maintenance.sweepIdleConnections();
  }

  // Same, 'duration' later.
  void advance(std::chrono::steady_clock::duration duration) { advanceTo(loop.ctx.connections.now + duration); }

  [[nodiscard]] bool isServed() { return !loop.closed() && !loop.state().isLingering(); }

  [[nodiscard]] const http2::Http2Connection& server() {
    return static_cast<http2::Http2ProtocolHandler&>(*loop.state().protocolHandler).connection();
  }

  ConnectionLoopback loop;
  http2::Http2Connection client{Http2Config{}, false};
  http2::RecordingEventSink clientSink{client};
  uint32_t nextStreamId{1};
  int nbGoAways{0};
  http2::ErrorCode goAwayError{http2::ErrorCode::NoError};
  std::string goAwayReason;
  vector<std::string> statuses;
};

}  // namespace

// From their sending: after the preface of the client, or right after a TLS handshake, the client then sending nothing.
TEST(Http2ConnectionTimersTest, SettingsAcknowledgementIsAwaitedFromTheirSending) {
  for (const bool sentFirst : {false, true}) {
    SCOPED_TRACE(sentFirst);
    Http2Timers cnx(MakeConfig(Http2Config{}.withSettingsTimeout(2s)));
    // The wait starts at the time of the clock, however long the test is stalled.
    const auto minStart = std::chrono::steady_clock::now();
    if (sentFirst) {
      cnx.loop.ctx.dispatch.installHttp2Handler(cnx.loop.fd(), cnx.loop.state(), true);
      cnx.loop.flush();
    } else {
      cnx.client.sendClientPreface();
      cnx.send();
    }
    const auto maxStart = std::chrono::steady_clock::now();
    cnx.advanceTo(minStart + 2s - kTick);
    EXPECT_TRUE(cnx.isServed());
    cnx.advanceTo(maxStart + 2s);
    EXPECT_FALSE(cnx.isServed());
    cnx.client.sendClientPreface();
    cnx.receive();
    EXPECT_EQ(cnx.goAwayError, http2::ErrorCode::SettingsTimeout);
  }
}

// The time that the event loop spent in the handlers of other connections before serving the preface does not count.
TEST(Http2ConnectionTimersTest, BlockedEventLoopDoesNotShortenTheSettingsTimeout) {
  Http2Timers cnx(MakeConfig(Http2Config{}.withSettingsTimeout(2s)));
  // Longer than the timeout. Not much more: the clock may start with the machine, and must not become negative.
  static constexpr auto kBlockedTime = 5s;
  cnx.loop.ctx.connections.now -= kBlockedTime;
  cnx.client.sendClientPreface();
  cnx.send();
  // As the event loop, whose iteration was long.
  cnx.loop.ctx.maintenance.restartKeepAliveIdleWindow(cnx.loop.fd());
  cnx.advance(kBlockedTime + 2s - kTick);
  ASSERT_TRUE(cnx.isServed());
  cnx.receive();
  cnx.exchange();
  EXPECT_TRUE(cnx.client.isOpen());
  EXPECT_EQ(cnx.nbGoAways, 0);
}

TEST(Http2ConnectionTimersTest, UnfinishedFieldBlockClosesTheConnectionAfterStreamIdleTimeout) {
  Http2Timers cnx(MakeConfig(Http2Config{}.withStreamIdleTimeout(2s)));
  cnx.connect();
  RawBytes frame;
  static constexpr std::byte kGet[]{std::byte{0x82}};
  http2::WriteFrame(frame, http2::FrameType::Headers, http2::ComputeHeaderFrameFlags(true, false), 1,
                    static_cast<uint32_t>(std::size(kGet)));
  frame.append(kGet);
  const auto minStart = std::chrono::steady_clock::now();
  cnx.feed({reinterpret_cast<const char*>(frame.data()), frame.size()});
  const auto maxStart = std::chrono::steady_clock::now();
  cnx.advanceTo(minStart + 2s - kTick);
  EXPECT_TRUE(cnx.isServed());
  cnx.advanceTo(maxStart + 2s);
  EXPECT_FALSE(cnx.isServed());
  cnx.receive();
  EXPECT_EQ(cnx.goAwayReason, "Header Block Timeout");
}

// The other requests do not delay the check of the stalled one, nor do the checks before its deadline.
TEST(Http2ConnectionTimersTest, StalledUploadIsAnswered408AfterStreamIdleTimeout) {
  for (const bool updateConfig : {false, true}) {
    SCOPED_TRACE(updateConfig);
    Http2Timers cnx(MakeConfig(Http2Config{}.withStreamIdleTimeout(2s)));
    cnx.connect();
    cnx.advance(700ms);
    cnx.request("POST", false);
    cnx.exchange();
    for (int nbRequests = 0; nbRequests < 19; ++nbRequests) {
      cnx.advance(kTick);
      cnx.request("GET", true);
      cnx.exchange();
      if (updateConfig) {
        // As after a configuration update.
        cnx.loop.ctx.maintenance.rebuildKeepAliveDeadlines();
      }
    }
    EXPECT_EQ(cnx.statuses, vector<std::string>(19, "200"));
    cnx.advance(2 * kTick);
    cnx.receive();
    ASSERT_EQ(cnx.statuses.size(), 20U);
    EXPECT_EQ(cnx.statuses.back(), "408");
    EXPECT_TRUE(cnx.isServed());
    EXPECT_EQ(cnx.server().activeStreamCount(), 0U);
  }
}

// A client with a stream open is pinged once silent for pingInterval, then has pingTimeout to answer. One without
// stream is not.
TEST(Http2ConnectionTimersTest, SilentClientIsPingedThenClosed) {
  Http2Timers cnx(MakeConfig(Http2Config{}.withPingInterval(2s).withPingTimeout(1s)));
  cnx.connect();
  for (int nbChecks = 0; nbChecks < 10; ++nbChecks) {
    cnx.advance(1500ms);
    EXPECT_TRUE(cnx.loop.takeOutput().empty());
  }

  cnx.request("POST", false);
  cnx.exchange();
  cnx.advance(2s - kTick);
  EXPECT_TRUE(cnx.loop.takeOutput().empty());
  cnx.advance(kTick);
  cnx.receive();
  EXPECT_TRUE(cnx.client.hasPendingOutput());  // the acknowledgement of a PING
  cnx.send();

  cnx.advance(2s);
  EXPECT_EQ(cnx.loop.takeOutput().size(), http2::FrameHeader::kSize + 8U);
  cnx.advance(1s - kTick);
  EXPECT_TRUE(cnx.isServed());
  cnx.advance(kTick);
  EXPECT_FALSE(cnx.isServed());
  cnx.receive();
  EXPECT_EQ(cnx.nbGoAways, 1);
}

// Checked more often than keepAliveTimeout for its other timers, an idle connection is closed after it.
TEST(Http2ConnectionTimersTest, IdleConnectionIsClosedAfterKeepAliveTimeout) {
  Http2Timers cnx(MakeConfig(Http2Config{}.withPingInterval(300ms)).withKeepAliveTimeout(2s));
  cnx.connect();
  cnx.advance(1s);
  cnx.request("GET", true);
  cnx.exchange();
  for (auto idleTime = 0ms; idleTime < 2s - kTick; idleTime += kTick) {
    cnx.advance(kTick);
    ASSERT_TRUE(cnx.isServed());
  }
  EXPECT_EQ(cnx.nbGoAways, 0);
  cnx.advance(kTick);
  EXPECT_FALSE(cnx.isServed());
  cnx.receive();
  EXPECT_EQ(cnx.nbGoAways, 1);
  EXPECT_EQ(cnx.goAwayError, http2::ErrorCode::NoError);
}

// A connection writing nothing does not keep the output buffer of its largest batch of responses, whether a stream is
// open or not.
TEST(Http2ConnectionTimersTest, SilentConnectionReleasesItsOutputBuffer) {
  for (const bool streamOpen : {false, true}) {
    SCOPED_TRACE(streamOpen);
    Http2Timers cnx(MakeConfig(Http2Config{}));
    cnx.connect();
    if (streamOpen) {
      cnx.request("POST", false);
    }
    for (int nbRequests = 0; nbRequests < 90; ++nbRequests) {
      cnx.request("GET", true);
    }
    cnx.exchange();
    EXPECT_EQ(cnx.statuses.size(), 90U);
    ASSERT_TRUE(cnx.server().keepsLargeOutputBuffer());

    cnx.advance(Http2Config{}.pingInterval);
    cnx.exchange();  // the acknowledgement of a PING
    for (int nbChecks = 0; nbChecks < 5; ++nbChecks) {
      cnx.advance(1s);
    }
    EXPECT_TRUE(cnx.isServed());
    EXPECT_FALSE(cnx.server().keepsLargeOutputBuffer());
  }
}

}  // namespace aeronet::test
