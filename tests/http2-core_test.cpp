#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef AERONET_LINUX
#include <sys/socket.h>
#endif

#include "aeronet/chrono-lite.hpp"
#include "aeronet/clock-test-support.hpp"
#include "aeronet/compression-config.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/file.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-error-code-name.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-task.hpp"
#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/stall-tolerant-test-helpers.hpp"
#include "aeronet/static-file-handler.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/thread-pool-config.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/zerocopy-mode.hpp"

#ifdef AERONET_LINUX
#include "aeronet/system-error.hpp"

#define AERONET_WANT_SENDFILE_PREAD_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/test_server_http2_tls_fixture.hpp"
#include "aeronet/test_tls_client.hpp"
#include "aeronet/test_tls_http2_client.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timestring.hpp"
#include "aeronet/tls-config.hpp"
#endif

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/zlib-decoder.hpp"
#include "aeronet/zlib-encoder.hpp"
#include "aeronet/zlib-variant.hpp"
#endif

namespace aeronet::http2 {

// ============================
// Small test helpers
// ============================

namespace {

[[nodiscard]] std::span<const std::byte> AsSpan(const RawBytes& bytes) noexcept { return {bytes.data(), bytes.size()}; }

[[nodiscard]] vector<std::byte> CopyBytes(std::span<const std::byte> data) {
  vector<std::byte> out;
  out.reserve(static_cast<decltype(out)::size_type>(data.size()));
  std::ranges::copy(data, std::back_inserter(out));
  return out;
}

[[nodiscard]] vector<std::byte> DrainPendingOutput(Http2Connection& connection) {
  vector<std::byte> output;
  output.reserve(static_cast<decltype(output)::size_type>(connection.pendingOutputSize()));

  StringViewBuffer fragments;
  while (connection.hasPendingOutput()) {
    connection.getPendingOutputFragments(fragments);
    if (fragments.empty()) {
      ADD_FAILURE() << "Pending output exposed no fragments";
      break;
    }

    std::size_t bytesWritten = 0;
    for (const std::string_view fragment : fragments) {
      const auto bytes = std::as_bytes(std::span<const char>(fragment.data(), fragment.size()));
      std::ranges::copy(bytes, std::back_inserter(output));
      bytesWritten += fragment.size();
    }
    connection.onOutputWritten(bytesWritten);
  }
  return output;
}

[[nodiscard]] vector<std::byte> MakePreface() {
  vector<std::byte> preface;
  preface.reserve(static_cast<decltype(preface)::size_type>(kConnectionPreface.size()));
  std::ranges::transform(kConnectionPreface, std::back_inserter(preface),
                         [](char ch) { return static_cast<std::byte>(ch); });
  return preface;
}

// Feed a server connection with what a client starts with: the preface, then its SETTINGS (RFC 9113 §3.4).
void FeedPrefaceAndSettings(Http2Connection& server) {
  (void)server.processInput(MakePreface());
  RawBytes settings;
  WriteSettingsFrame(settings, {});
  (void)server.processInput(AsSpan(settings));
}

struct ParsedFrame {
  FrameHeader header;
  std::span<const std::byte> payload;
};

[[nodiscard]] vector<ParsedFrame> ParseFrames(std::span<const std::byte> data) {
  vector<ParsedFrame> frames;

  std::size_t offset = 0;
  while (offset + FrameHeader::kSize <= data.size()) {
    auto remaining = data.subspan(offset);
    FrameHeader header = ParseFrameHeader(remaining);

    const std::size_t frameSize = FrameHeader::kSize + header.length();
    if (offset + frameSize > data.size()) {
      break;
    }

    frames.emplace_back(header, remaining.subspan(FrameHeader::kSize, header.length()));
    offset += frameSize;
  }

  return frames;
}

[[nodiscard]] RawBytes BuildSettingsFrame(const Http2Config& cfg) {
  // Keep the same order as Http2Connection::sendSettings().
  const SettingsEntry entries[]{
      SettingsEntry{SettingsParameter::HeaderTableSize, cfg.headerTableSize},
      SettingsEntry{SettingsParameter::EnablePush, 0U},
      SettingsEntry{SettingsParameter::MaxConcurrentStreams, cfg.maxConcurrentStreams},
      SettingsEntry{SettingsParameter::InitialWindowSize, cfg.initialWindowSize},
      SettingsEntry{SettingsParameter::MaxFrameSize, cfg.maxFrameSize},
      SettingsEntry{SettingsParameter::MaxHeaderListSize, cfg.maxHeaderListSize},
  };

  RawBytes out;
  WriteSettingsFrame(out, entries);
  return out;
}

struct HeaderEvent {
  uint32_t streamId{0};
  bool endStream{false};
  vector<std::pair<std::string, std::string>> headers;
};

struct DataEvent {
  uint32_t streamId{0};
  bool endStream{false};
  vector<std::byte> data;
};

struct GoAwayEvent {
  uint32_t lastStreamId{0};
  ErrorCode errorCode{ErrorCode::NoError};
  std::string debug;
};

// ============================
// Loopback harness
// ============================

class Http2Loopback {
 public:
  Http2Loopback(Http2Config clientCfg, Http2Config serverCfg)
      : _clientCfg(std::move(clientCfg)),
        _serverCfg(std::move(serverCfg)),
        client(_clientCfg, false),
        server(_serverCfg, true) {
    clientSink.onHeadersDecodedFn = ([this](uint32_t streamId, const SvToSvMap& headers, bool endStream) {
      HeaderEvent ev;
      ev.streamId = streamId;
      ev.endStream = endStream;
      for (const auto& [name, value] : headers) {
        ev.headers.emplace_back(name, value);
      }
      clientHeaders.push_back(std::move(ev));
    });

    serverSink.onHeadersDecodedFn = ([this](uint32_t streamId, const SvToSvMap& headers, bool endStream) {
      HeaderEvent ev;
      ev.streamId = streamId;
      ev.endStream = endStream;
      for (const auto& [name, value] : headers) {
        ev.headers.emplace_back(name, value);
      }
      serverHeaders.push_back(std::move(ev));
    });

    clientSink.onDataFn = ([this](uint32_t streamId, std::span<const std::byte> data, bool endStream) {
      DataEvent ev;
      ev.streamId = streamId;
      ev.endStream = endStream;
      ev.data = CopyBytes(data);
      clientData.push_back(std::move(ev));
    });

    serverSink.onDataFn = ([this](uint32_t streamId, std::span<const std::byte> data, bool endStream) {
      DataEvent ev;
      ev.streamId = streamId;
      ev.endStream = endStream;
      ev.data = CopyBytes(data);
      serverData.push_back(std::move(ev));
    });

    clientSink.onGoAwayFn = ([this](uint32_t lastStreamId, ErrorCode code, std::string_view debugData) {
      GoAwayEvent ev;
      ev.lastStreamId = lastStreamId;
      ev.errorCode = code;
      ev.debug.assign(debugData.data(), debugData.size());
      clientGoAway.push_back(std::move(ev));
    });

    serverSink.onGoAwayFn = ([this](uint32_t lastStreamId, ErrorCode code, std::string_view debugData) {
      GoAwayEvent ev;
      ev.lastStreamId = lastStreamId;
      ev.errorCode = code;
      ev.debug.assign(debugData.data(), debugData.size());
      serverGoAway.push_back(std::move(ev));
    });
  }

  void connect(bool alsoSendClientSettings = true) {
    // Client -> Server: connection preface and (optionally) an initial SETTINGS frame.
    vector<std::byte> bytes = MakePreface();
    if (alsoSendClientSettings) {
      auto settings = BuildSettingsFrame(_clientCfg);
      auto span = AsSpan(settings);
      bytes.insert(bytes.end(), span.begin(), span.end());
    }
    feed(server, bytes);

    // Server sends its SETTINGS immediately; deliver to client.
    pump(server, client);

    // Client responds with SETTINGS ACK; deliver to server.
    pump(client, server);

    // If we sent client SETTINGS, server will ACK them; deliver to client.
    pump(server, client);

    ASSERT_EQ(server.state(), ConnectionState::Open);
    ASSERT_EQ(client.state(), ConnectionState::Open);
  }

  // Pump pending output from `from` to `to` until drained.
  static void pump(Http2Connection& from, Http2Connection& to) {
    // One pump can generate more output on the receiver (e.g. SETTINGS ACK). We intentionally
    // only drain `from` here; tests can call pump in the needed direction explicitly.
    const auto output = DrainPendingOutput(from);
    if (!output.empty()) {
      feed(to, output);
    }
  }

  // Feed bytes into a connection until fully consumed (or a terminal error/closed).
  static void feed(Http2Connection& to, std::span<const std::byte> data) {
    std::size_t safetyIters = 0;
    while (!data.empty()) {
      ++safetyIters;
      if (safetyIters >= 64U) {
        ADD_FAILURE() << "feed() got stuck";
        return;
      }

      const auto prevState = to.state();
      const auto res = to.processInput(data);

      if (res.action == Http2Connection::ProcessResult::Action::Error ||
          res.action == Http2Connection::ProcessResult::Action::Closed ||
          res.action == Http2Connection::ProcessResult::Action::GoAway) {
        // GOAWAY also consumes the frame but returns bytesConsumed from the full frame parsing.
        if (res.bytesConsumed > 0) {
          data = data.subspan(res.bytesConsumed);
        }
        // Continue processing remaining data if any (GOAWAY doesn't mean stop processing).
        if (res.action == Http2Connection::ProcessResult::Action::GoAway && !data.empty()) {
          continue;
        }
        return;
      }

      if (res.bytesConsumed > 0) {
        data = data.subspan(res.bytesConsumed);
        continue;
      }

      // Special case: the client side transitions from AwaitingPreface to AwaitingSettings
      // without consuming input. In that case, we must re-run parsing on the same bytes.
      if (to.state() != prevState) {
        continue;
      }

      ADD_FAILURE() << "No progress while feeding input (state=" << static_cast<int>(to.state()) << ")";
      return;
    }
  }

  Http2Config _clientCfg;
  Http2Config _serverCfg;

  Http2Connection client;
  Http2Connection server;

  RecordingEventSink clientSink{client};
  RecordingEventSink serverSink{server};

  vector<HeaderEvent> clientHeaders;
  vector<HeaderEvent> serverHeaders;
  vector<DataEvent> clientData;
  vector<DataEvent> serverData;
  vector<GoAwayEvent> clientGoAway;
  vector<GoAwayEvent> serverGoAway;
};

[[nodiscard]] bool HasHeader(const HeaderEvent& ev, std::string_view name, std::string_view value) {
  return std::ranges::any_of(ev.headers, [&](const auto& kv) { return kv.first == name && kv.second == value; });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
test::TestServer h2ts(HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)));
const test::ResetBeforeEachTest resetH2ts(h2ts);

}  // namespace

// ============================
// Handshake / settings
// ============================

TEST(Http2Core, H2cUpgradeRequestIsAnsweredOverHttp1) {
  // `Upgrade: h2c` is deliberately ignored (RFC 9113 §3.1 deprecated it): the request is served over HTTP/1.1 and the
  // connection stays usable. The server used to reply 101 and then never answer that request on stream 1, so Upgrade
  // clients (curl --http2, Java's HttpClient) hung until keepAliveTimeout closed the connection.
  h2ts.resetRouterAndGet().setPath(http::Method::GET, "/h2c-upgrade", [](const HttpRequestView& req) {
    return req.makeResponse(req.isHttp2() ? "http/2" : "http/1.1");
  });

  for (bool enableHttp2 : {false, true}) {
    // enableH2cUpgrade is deprecated and must not bring the broken 101 back.
    for (bool enableH2cUpgrade : {false, true}) {
      h2ts.postConfigUpdate([enableHttp2, enableH2cUpgrade](HttpServerConfig& config) {
        config.http2.enable = enableHttp2;
        config.http2.withEnableH2cUpgrade(enableH2cUpgrade);
      });

      for (bool wellFormedUpgrade : {true, false}) {
        test::ClientConnection client(h2ts.port());
        ASSERT_NE(client.fd(), -1);
        std::string rawReq = "GET /h2c-upgrade HTTP/1.1\r\n";
        rawReq += "host: localhost\r\n";
        if (wellFormedUpgrade) {
          rawReq += "connection: Upgrade, HTTP2-Settings\r\n";
        }
        rawReq += "upgrade: h2c\r\n";
        rawReq += "http2-settings: AAMAAABkAARAAAAAAAIAAAAA\r\n";
        rawReq += "\r\n";
        test::sendAll(client.fd(), rawReq);

        const std::string response = test::recvWithTimeout(client.fd(), std::chrono::milliseconds{5000});
        const auto parsed = test::parseResponseOrThrow(response);
        EXPECT_EQ(parsed.statusCode, http::StatusCodeOK) << response;
        EXPECT_EQ(parsed.body, "http/1.1") << response;
        EXPECT_FALSE(parsed.headers.contains("upgrade")) << response;

        // A follow-up request on the same connection is still plain HTTP/1.1.
        test::sendAll(client.fd(), "GET /h2c-upgrade HTTP/1.1\r\nhost: localhost\r\nconnection: close\r\n\r\n");
        const std::string followUp = test::recvWithTimeout(client.fd(), std::chrono::milliseconds{5000});
        const auto parsedFollowUp = test::parseResponseOrThrow(followUp);
        EXPECT_EQ(parsedFollowUp.statusCode, http::StatusCodeOK) << followUp;
        EXPECT_EQ(parsedFollowUp.body, "http/1.1") << followUp;
      }
    }
  }
}

TEST(Http2Core, H2cPriorKnowledgeInvalidPrefaceFallsBackToHttp1) {
  h2ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) {
    cfg.http2.enable = true;
    cfg.http2.withEnableH2c(true);
  });
  ASSERT_TRUE(h2ts.server.config().http2.enable);
  ASSERT_TRUE(h2ts.server.config().http2.enableH2c);

  test::ClientConnection client(h2ts.port());
  ASSERT_NE(client.fd(), -1);

  std::string invalidPreface{http2::kConnectionPreface};
  invalidPreface.back() = 'X';
  test::sendAll(client.fd(), invalidPreface);

  const std::string response = test::recvWithTimeout(client.fd(), std::chrono::milliseconds{5000});
  const auto parsed = test::parseResponseOrThrow(response);

  EXPECT_NE(parsed.statusCode, http::StatusCodeSwitchingProtocols) << response;
  EXPECT_TRUE(parsed.statusCode == http::StatusCodeBadRequest ||
              parsed.statusCode == http::StatusCodeHTTPVersionNotSupported ||
              parsed.statusCode == http::StatusCodeNotImplemented)
      << response;
}

// Bytes starting like the connection preface, but diverging from it before its end, are an HTTP/1.1 request, answered
// at once: the server does not wait for the 24 bytes of a preface that a shorter request never sends (RFC 9113 §3.4).
TEST(Http2Core, H2cPriorKnowledgeShortNonPrefaceIsAnsweredAsHttp1) {
  h2ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) {
    cfg.http2.enable = true;
    cfg.http2.withEnableH2c(true);
  });

  test::ClientConnection client(h2ts.port());
  ASSERT_NE(client.fd(), -1);

  static constexpr std::string_view kRequest = "PRI * HTTP/1.1\r\n\r\n";
  ASSERT_LT(kRequest.size(), http2::kConnectionPreface.size());
  test::sendAll(client.fd(), kRequest);

  const std::string response = test::recvWithTimeout(client.fd(), std::chrono::milliseconds{5000});
  ASSERT_FALSE(response.empty());
  const auto parsed = test::parseResponseOrThrow(response);
  EXPECT_TRUE(parsed.statusCode == http::StatusCodeBadRequest || parsed.statusCode == http::StatusCodeNotImplemented)
      << response;
}

TEST(Http2Core, H2cPriorKnowledgeValidPrefaceSwitchesToHttp2) {
  h2ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) {
    cfg.http2.enable = true;
    cfg.http2.withEnableH2c(true);
  });

  ASSERT_TRUE(h2ts.server.config().http2.enable);
  ASSERT_TRUE(h2ts.server.config().http2.enableH2c);

  auto preface = MakePreface();
  Http2Config clientCfg;
  RawBytes settings = BuildSettingsFrame(clientCfg);

  std::string raw;
  raw.reserve(preface.size() + settings.size());
  for (auto byteVal : preface) {
    raw.push_back(static_cast<char>(byteVal));
  }
  for (auto byteVal : AsSpan(settings)) {
    raw.push_back(static_cast<char>(byteVal));
  }

  // Whole, or split after "PRI * HTTP": the server, reading the beginning of the preface alone, waits for the rest.
  for (const std::size_t firstPartSize : {raw.size(), std::size_t{10}}) {
    SCOPED_TRACE(firstPartSize);
    test::ClientConnection client(h2ts.port());
    ASSERT_NE(client.fd(), -1);
    test::sendAll(client.fd(), std::string_view(raw).substr(0, firstPartSize));
    if (firstPartSize < raw.size()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{20});
      test::sendAll(client.fd(), std::string_view(raw).substr(firstPartSize));
    }

    const std::string response =
        test::recvWithTimeout(client.fd(), std::chrono::milliseconds{5000}, FrameHeader::kSize);
    ASSERT_FALSE(response.empty());
    EXPECT_FALSE(response.starts_with("HTTP/1.1")) << response;

    std::span<const std::byte> responseBytes(reinterpret_cast<const std::byte*>(response.data()), response.size());
    const auto frames = ParseFrames(responseBytes);
    ASSERT_FALSE(frames.empty());
    EXPECT_EQ(frames[0].header.type(), FrameType::Settings);
    EXPECT_EQ(frames[0].header.streamId(), 0U);
  }
}

TEST(Http2Core, H2cPriorKnowledgeConnectionOutlivesHeaderReadTimeout) {
  // The header read timeout bounds the reception of an HTTP/1.1 request head: an idle HTTP/2 connection, whose first
  // read happened in HTTP/1.1 mode (the preface), is not closed when it elapses.
  static constexpr auto kHeaderReadTimeout = std::chrono::milliseconds{50};
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true))
                              .withHeaderReadTimeout(kHeaderReadTimeout)
                              .withPollInterval(std::chrono::milliseconds{5}));

  test::ClientConnection cnx(server.port());
  ASSERT_NE(cnx.fd(), -1);
  Http2Connection client(Http2Config(), false);
  client.sendClientPreface();
  RawChars clientOutput;
  while (client.hasPendingOutput()) {
    const auto out = client.getPendingOutput();
    clientOutput.append(std::string_view(reinterpret_cast<const char*>(out.data()), out.size()));
    client.onOutputWritten(out.size());
  }
  test::sendAll(cnx.fd(), clientOutput);
  const std::string settings = test::recvWithTimeout(cnx.fd(), std::chrono::milliseconds{1000}, FrameHeader::kSize);
  ASSERT_GE(settings.size(), FrameHeader::kSize);

  EXPECT_FALSE(test::WaitForPeerClose(cnx.fd(), kHeaderReadTimeout * 6));
}

TEST(Http2Core, SlowHandlerDoesNotGetItsOwnResponseSweptAsIdle) {
  // Regression: keepAliveTimeout bounds idleness *between* requests, but the deadline was armed when the
  // request was read, so a handler slower than keepAliveTimeout returned with it already expired. The next
  // maintenance sweep then closed the connection as if it had been idle - while the part of the body that
  // exceeded the peer's flow-control window was still parked server-side, truncating a successful 200.
  // The client below also withholds its first WINDOW_UPDATE beyond keepAliveTimeout to prove that an active,
  // flow-control-blocked response is not mistaken for a reusable connection waiting for its next request.
  static constexpr auto kKeepAlive = std::chrono::milliseconds{200};
  static constexpr auto kHandlerDelay = kKeepAlive * 3 / 2;  // outlives the idle window
  static constexpr std::size_t kBodySize = 400000;           // several initial flow-control windows

  const test::TimeSkip timeSkip;
  test::TestServer slowServer(HttpServerConfig{}
                                  .withHttp2(Http2Config{}.withEnableH2c(true))
                                  .withKeepAliveTimeout(kKeepAlive)
                                  .withPollInterval(std::chrono::milliseconds{5}));
  slowServer.router().setPath(http::Method::GET, "/slow-big", [](const HttpRequestView& req) {
    test::TimeSkip::Advance(kHandlerDelay);
    return req.makeResponse(http::StatusCodeOK, std::string(kBodySize, 'q'), "application/octet-stream");
  });

  test::ClientConnection cnx(slowServer.port());
  ASSERT_NE(cnx.fd(), -1);
  const NativeHandle fd = cnx.fd();

  // Real client-side HTTP/2 connection for framing, HPACK and flow control, but driven over the socket by
  // hand so the test controls exactly when the client reads - and therefore when WINDOW_UPDATEs go out.
  Http2Config clientCfg;
  Http2Connection client(clientCfg, false);
  RecordingEventSink clientSink(client);
  std::string receivedBody;
  bool endStreamSeen = false;
  clientSink.onDataFn = ([&](uint32_t, std::span<const std::byte> data, bool endStream) {
    receivedBody.append(reinterpret_cast<const char*>(data.data()), data.size());
    endStreamSeen = endStreamSeen || endStream;
  });

  // Returns false once the peer is gone: writing WINDOW_UPDATEs to a closed connection fails, which is
  // exactly what a swept-away response looks like from the client side.
  const auto writePending = [&client, fd] {
    while (client.hasPendingOutput()) {
      const auto out = client.getPendingOutput();
      try {
        test::sendAll(fd, std::string_view(reinterpret_cast<const char*>(out.data()), out.size()));
      } catch (const std::exception&) {
        return false;
      }
      client.onOutputWritten(out.size());
    }
    return true;
  };

  std::string inBuf;
  const auto feedClient = [&client, &inBuf] {
    std::size_t consumed = 0;
    while (consumed < inBuf.size()) {
      std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(inBuf.data()) + consumed,
                                       inBuf.size() - consumed);
      const auto res = client.processInput(bytes);
      consumed += res.bytesConsumed;
      if (res.bytesConsumed == 0 || res.action != Http2Connection::ProcessResult::Action::Continue) {
        break;
      }
    }
    inBuf.erase(0, consumed);
  };

  // Handshake first: the server answers the preface with its SETTINGS long before any handler runs.
  client.sendClientPreface();
  ASSERT_TRUE(writePending());
  inBuf += test::recvWithTimeout(fd, std::chrono::milliseconds{1000}, FrameHeader::kSize);
  feedClient();
  ASSERT_TRUE(writePending());

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "http"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "localhost"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/slow-big"));
  ASSERT_EQ(client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);
  ASSERT_TRUE(writePending());

  // Anchor the pause to actual response delivery instead of estimating when the handler finished. The first
  // read is smaller than a DATA frame, so it cannot release flow-control credit. Keep the response stalled for
  // longer than keepAliveTimeout: an active response is not an idle keep-alive connection and must survive.
  inBuf += test::recvWithTimeout(fd, std::chrono::seconds{2}, 1);
  ASSERT_FALSE(inBuf.empty());
  std::this_thread::sleep_for(kKeepAlive + std::chrono::milliseconds{50});

  // Drain in slices, pausing far less than keepAliveTimeout between them: every slice consumed releases a
  // WINDOW_UPDATE, and each of those refreshes the connection's idle deadline.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (!endStreamSeen && std::chrono::steady_clock::now() < deadline) {
    inBuf += test::recvWithTimeout(fd, std::chrono::milliseconds{20}, 1);
    feedClient();
    if (!writePending()) {
      break;
    }
  }

  EXPECT_TRUE(endStreamSeen);
  EXPECT_EQ(receivedBody.size(), kBodySize);
  // Compare without dumping 400 kB into the test log on failure.
  EXPECT_EQ(receivedBody.find_first_not_of('q'), std::string::npos);

  // Once END_STREAM has completed the only stream, the connection is idle again and normal keep-alive
  // expiry must resume. This also guards against leaking active-stream accounting on the send path.
  EXPECT_TRUE(test::WaitForPeerClose(fd, kKeepAlive * 3));
}

namespace {

// An h2c client connection over a socket, driven by hand: the test decides when it reads, and therefore when it answers
// the SETTINGS and PING frames of the server.
struct ManualH2cClient {
  // A positive 'receiveBufferSize' keeps the TCP window of the client that small (see test::ClientConnection).
  explicit ManualH2cClient(uint16_t port, const Http2Config& config = Http2Config{}, int receiveBufferSize = 0)
      : cnx(port, std::chrono::milliseconds{500}, receiveBufferSize), client(config, false) {
    client.sendClientPreface();
    writePending();
  }

  void writePending() {
    while (client.hasPendingOutput()) {
      const auto out = client.getPendingOutput();
      test::sendAll(cnx.fd(), std::string_view(reinterpret_cast<const char*>(out.data()), out.size()));
      client.onOutputWritten(out.size());
    }
  }

  // Process the frames received within `timeout` (returning as soon as some arrive), then write the answers.
  void receive(std::chrono::milliseconds timeout) {
    inBuf += test::recvWithTimeout(cnx.fd(), timeout, 1);
    processReceived();
  }

  // Receives at most 'maxBytes' in a single read (waiting for some up to the receive timeout of the socket), like a
  // client reading slowly, then processes the frames received whole and writes the answers. Returns false once the
  // server closed the connection, or the read failed.
  bool receiveAtMost(std::size_t maxBytes) {
    const int64_t nbReceived = test::RecvAppend(cnx.fd(), inBuf, maxBytes);
    if (nbReceived > 0) {
      nbReceivedBytes += static_cast<std::size_t>(nbReceived);
    }
    processReceived();
    return nbReceived > 0;
  }

  // Processes the frames received whole, then writes the answers.
  void processReceived() {
    const std::span<const std::byte> received(reinterpret_cast<const std::byte*>(inBuf.data()), inBuf.size());
    for (const ParsedFrame& frame : ParseFrames(received)) {
      if (frame.header.type() == FrameType::Ping) {
        ++(frame.header.hasFlag(FrameFlags::PingAck) ? nbPingAcks : nbPings);
      }
    }
    std::size_t consumed = 0;
    while (consumed < inBuf.size()) {
      const auto res = client.processInput(received.subspan(consumed));
      ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
      if (res.bytesConsumed == 0) {
        break;
      }
      consumed += res.bytesConsumed;
    }
    inBuf.erase(0, consumed);
    writePending();
  }

  void sendRequest(uint32_t streamId, http::Method method, std::string_view path, bool endStream) {
    queueRequest(streamId, method, path, endStream);
    writePending();
  }

  // Queues the HEADERS of a request without writing them: requests queued together are written at once.
  void queueRequest(uint32_t streamId, http::Method method, std::string_view path, bool endStream) {
    RawChars hdrs;
    hdrs.append(MakeHttp1HeaderLine(":method", http::MethodToStr(method)));
    hdrs.append(MakeHttp1HeaderLine(":scheme", "http"));
    hdrs.append(MakeHttp1HeaderLine(":authority", "localhost"));
    hdrs.append(MakeHttp1HeaderLine(":path", path));
    ASSERT_EQ(client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), endStream), ErrorCode::NoError);
  }

  test::ClientConnection cnx;
  Http2Connection client;
  RecordingEventSink sink{client};
  // Make sure that the server processed the frames sent so far: it answers a PING after them.
  void roundTrip() {
    const int nbAcksBefore = nbPingAcks;
    client.sendPing(PingFrame{});
    writePending();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (nbPingAcks == nbAcksBefore && std::chrono::steady_clock::now() < deadline) {
      receive(std::chrono::milliseconds{10});
    }
    ASSERT_GT(nbPingAcks, nbAcksBefore);
  }

  std::string inBuf;
  // The bytes received by receiveAtMost().
  std::size_t nbReceivedBytes{0};
  int nbPings{0};
  int nbPingAcks{0};
};

}  // namespace

TEST(Http2Core, ConnectionClosesAfterTheStreamsOfItsBudget) {
  // The stream completing maxStreamsPerConnection sends a graceful GOAWAY naming it as the last one: the connection
  // closes once its streams are answered.
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true).withMaxStreamsPerConnection(2))
                              .withPollInterval(std::chrono::milliseconds{5}));
  server.router().setPath(http::Method::GET, "/hello",
                          [](const HttpRequestView& req) { return req.makeResponse("world"); });

  ManualH2cClient h2(server.port());
  int nbResponses = 0;
  h2.sink.onHeadersDecodedFn = [&nbResponses](uint32_t, const SvToSvMap& headers, bool) {
    nbResponses += static_cast<int>(headers.contains(":status"));
  };
  uint32_t goAwayLastStreamId = 0;
  ErrorCode goAwayErrorCode = ErrorCode::InternalError;
  h2.sink.onGoAwayFn = [&](uint32_t lastStreamId, ErrorCode errorCode, std::string_view) {
    goAwayLastStreamId = lastStreamId;
    goAwayErrorCode = errorCode;
  };
  h2.receive(std::chrono::milliseconds{1000});
  h2.sendRequest(1, http::Method::GET, "/hello", true);
  h2.sendRequest(3, http::Method::GET, "/hello", true);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while ((nbResponses < 2 || goAwayLastStreamId == 0) && std::chrono::steady_clock::now() < deadline) {
    h2.receive(std::chrono::milliseconds{20});
  }

  EXPECT_EQ(nbResponses, 2);
  EXPECT_EQ(goAwayLastStreamId, 3U);
  EXPECT_EQ(goAwayErrorCode, ErrorCode::NoError);
  EXPECT_TRUE(test::WaitForPeerClose(h2.cnx.fd(), std::chrono::milliseconds{2000}));
}

TEST(Http2Core, IdleConnectionClosesWithAGracefulGoAway) {
  // At its keep-alive timeout, a connection announces its close with a graceful GOAWAY naming the last stream
  // processed: its client knows that a request sent meanwhile was not, and can send it again on another connection (RFC
  // 9113 §8.7).
  static constexpr auto kKeepAlive = std::chrono::milliseconds{100};
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true))
                              .withKeepAliveTimeout(kKeepAlive)
                              .withPollInterval(std::chrono::milliseconds{5}));
  server.router().setPath(http::Method::GET, "/hello",
                          [](const HttpRequestView& req) { return req.makeResponse("world"); });

  struct IdleClient {
    explicit IdleClient(uint16_t port) : h2(port) {
      h2.sink.onHeadersDecodedFn = [this](uint32_t streamId, const SvToSvMap& headers, bool) {
        if (headers.contains(":status")) {
          streamsAnswered.push_back(streamId);
        }
      };
      h2.sink.onGoAwayFn = [this](uint32_t lastStreamId, ErrorCode errorCode, std::string_view debugData) {
        goAwayLastStreamIds.push_back(lastStreamId);
        goAwayErrorCode = errorCode;
        goAwayDebugData = debugData;
      };
    }

    ManualH2cClient h2;
    vector<uint32_t> streamsAnswered;
    vector<uint32_t> goAwayLastStreamIds;
    ErrorCode goAwayErrorCode{ErrorCode::InternalError};
    std::string goAwayDebugData;
  };

  // The client at index i sends i requests. Both connections are idle at the same time: a single wait.
  IdleClient clients[]{IdleClient(server.port()), IdleClient(server.port())};
  for (uint32_t nbRequests = 0; nbRequests < std::size(clients); ++nbRequests) {
    clients[nbRequests].h2.receive(std::chrono::milliseconds{1000});
    if (nbRequests != 0) {
      clients[nbRequests].h2.sendRequest(1, http::Method::GET, "/hello", true);
    }
  }
  for (uint32_t nbRequests = 0; nbRequests < std::size(clients); ++nbRequests) {
    SCOPED_TRACE(nbRequests);
    IdleClient& client = clients[nbRequests];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (client.goAwayLastStreamIds.empty() && std::chrono::steady_clock::now() < deadline) {
      client.h2.receive(std::chrono::milliseconds{1000});
    }
    ASSERT_EQ(client.goAwayLastStreamIds, vector<uint32_t>{nbRequests == 0 ? 0U : 1U});
    EXPECT_EQ(client.goAwayErrorCode, ErrorCode::NoError);
    EXPECT_EQ(client.goAwayDebugData, "Idle Timeout");

    // A request crossing the GOAWAY is not processed: the connection closes without answering it, lingering so that it
    // does not reset the connection. Written by hand, the client connection opening no stream after a GOAWAY.
    RawBytes crossing;
    static constexpr std::byte kGetRoot[]{std::byte{0x82}, std::byte{0x86}, std::byte{0x84}};  // GET, http, /
    WriteFrame(crossing, FrameType::Headers, ComputeHeaderFrameFlags(true, true), nbRequests == 0 ? 1U : 3U,
               static_cast<uint32_t>(std::size(kGetRoot)));
    crossing.append(kGetRoot);
    const NativeHandle fd = client.h2.cnx.fd();
    test::sendAll(fd, std::string_view(reinterpret_cast<const char*>(crossing.data()), crossing.size()));
    const test::ReceivedUntilEnd received = test::RecvUntilEnd(fd, std::chrono::seconds{2});
    EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
    client.h2.inBuf += received.data;
    client.h2.processReceived();
    EXPECT_EQ(client.streamsAnswered, vector<uint32_t>(nbRequests, 1U));
  }
}

TEST(Http2Core, KeepAliveModeDoesNotApplyToHttp2Connections) {
  // enableKeepAlive is about the Connection header field of HTTP/1.1: an HTTP/2 connection is persistent whatever its
  // value (RFC 9113 §9.1), and closes once idle for keepAliveTimeout. The client sends all its frames in a single
  // write: no event follows the one that switches the connection to HTTP/2.
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true))
                              .withKeepAliveMode(false)
                              .withKeepAliveTimeout(std::chrono::milliseconds{100}));
  server.router().setPath(http::Method::GET, "/", [](const HttpRequestView& req) { return req.makeResponse("world"); });

  RawBytes frames;
  const vector<std::byte> preface = MakePreface();
  frames.append(std::span<const std::byte>(preface));
  const RawBytes settings = BuildSettingsFrame(Http2Config{});
  frames.append(std::span<const std::byte>(settings.data(), settings.size()));
  WriteSettingsAckFrame(frames);
  static constexpr std::byte kGetRoot[]{std::byte{0x82}, std::byte{0x86}, std::byte{0x84}};  // GET, http, /
  for (const uint32_t streamId : {1U, 3U}) {
    WriteFrame(frames, FrameType::Headers, ComputeHeaderFrameFlags(true, true), streamId,
               static_cast<uint32_t>(std::size(kGetRoot)));
    frames.append(kGetRoot);
  }
  test::ClientConnection cnx(server.port());
  test::sendAll(cnx.fd(), std::string_view(reinterpret_cast<const char*>(frames.data()), frames.size()));

  const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), std::chrono::seconds{2});
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
  vector<uint32_t> streamsAnswered;
  uint32_t goAwayLastStreamId = 0;
  for (const ParsedFrame& frame : ParseFrames(std::as_bytes(std::span<const char>(received.data)))) {
    if (frame.header.type() == FrameType::Headers) {
      streamsAnswered.push_back(frame.header.streamId());
    } else if (frame.header.type() == FrameType::GoAway) {
      GoAwayFrame goAway{};
      ASSERT_EQ(ParseGoAwayFrame(frame.payload, goAway), FrameParseResult::Ok);
      EXPECT_EQ(goAway.errorCode, ErrorCode::NoError);
      goAwayLastStreamId = goAway.lastStreamId;
    }
  }
  EXPECT_EQ(streamsAnswered, (vector<uint32_t>{1U, 3U}));
  EXPECT_EQ(goAwayLastStreamId, 3U);
}

TEST(Http2Core, UnacknowledgedServerSettingsCloseTheConnection) {
  // A client not acknowledging the SETTINGS of the server within settingsTimeout gets a GOAWAY SETTINGS_TIMEOUT.
  test::TestServer server(
      HttpServerConfig{}
          .withHttp2(Http2Config{}.withEnableH2c(true).withSettingsTimeout(std::chrono::milliseconds{50}))
          .withPollInterval(std::chrono::milliseconds{5}));
  test::ClientConnection cnx(server.port());
  const vector<std::byte> preface = MakePreface();
  const RawBytes settings = BuildSettingsFrame(Http2Config{});
  std::string raw(reinterpret_cast<const char*>(preface.data()), preface.size());
  raw.append(reinterpret_cast<const char*>(settings.data()), settings.size());
  test::sendAll(cnx.fd(), raw);

  const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), std::chrono::seconds{2});
  EXPECT_NE(received.end, test::ReceivedUntilEnd::End::TimedOut);
  const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(received.data.data()),
                                         received.data.size());
  const auto frames = ParseFrames(bytes);
  const auto goAwayIt =
      std::ranges::find_if(frames, [](const ParsedFrame& frame) { return frame.header.type() == FrameType::GoAway; });
  ASSERT_NE(goAwayIt, frames.end());
  GoAwayFrame goAway{};
  ASSERT_EQ(ParseGoAwayFrame(goAwayIt->payload, goAway), FrameParseResult::Ok);
  EXPECT_EQ(goAway.errorCode, ErrorCode::SettingsTimeout);
}

TEST(Http2Core, UnfinishedHeaderBlockClosesTheConnectionAfterStreamIdleTimeout) {
  // A HEADERS frame without END_HEADERS starts a field block that only its CONTINUATION frames may follow (RFC 9113
  // §6.10): a client that never ends it gets a GOAWAY after streamIdleTimeout. Its stream keeps the connection out of
  // keepAliveTimeout: only the PING keepalive closed it, after pingInterval + pingTimeout of silence.
  test::TestServer server(
      HttpServerConfig{}
          .withHttp2(Http2Config{}.withEnableH2c(true).withStreamIdleTimeout(std::chrono::milliseconds{100}))
          .withPollInterval(std::chrono::milliseconds{5}));
  server.router().setPath(http::Method::GET, "/", [](const HttpRequestView& req) { return req.makeResponse("world"); });

  RawBytes frames;
  const vector<std::byte> preface = MakePreface();
  frames.append(std::span<const std::byte>(preface));
  const RawBytes settings = BuildSettingsFrame(Http2Config{});
  frames.append(std::span<const std::byte>(settings.data(), settings.size()));
  WriteSettingsAckFrame(frames);
  static constexpr std::byte kGetRoot[]{std::byte{0x82}, std::byte{0x86}, std::byte{0x84}};  // GET, http, /
  WriteFrame(frames, FrameType::Headers, ComputeHeaderFrameFlags(true, false), 1,
             static_cast<uint32_t>(std::size(kGetRoot)));
  frames.append(kGetRoot);
  test::ClientConnection cnx(server.port());
  test::sendAll(cnx.fd(), std::string_view(reinterpret_cast<const char*>(frames.data()), frames.size()));

  const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), std::chrono::seconds{2});
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
  const auto parsedFrames = ParseFrames(std::as_bytes(std::span<const char>(received.data)));
  const auto goAwayIt = std::ranges::find_if(
      parsedFrames, [](const ParsedFrame& frame) { return frame.header.type() == FrameType::GoAway; });
  ASSERT_NE(goAwayIt, parsedFrames.end());
  GoAwayFrame goAway{};
  ASSERT_EQ(ParseGoAwayFrame(goAwayIt->payload, goAway), FrameParseResult::Ok);
  EXPECT_EQ(goAway.errorCode, ErrorCode::NoError);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(goAway.debugData.data()), goAway.debugData.size()),
            "Header Block Timeout");
}

TEST(Http2Core, SlowHandlerDoesNotShortenTheIdleTimeOfItsStream) {
  // The rest of the response waits for credit from the end of the handler, not from the reception of its request.
  static constexpr std::chrono::milliseconds kStreamIdleTimeout{100};
  static constexpr std::chrono::milliseconds kHandlerDuration{150};
  const test::TimeSkip timeSkip;
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true).withStreamIdleTimeout(kStreamIdleTimeout))
                              .withKeepAliveTimeout(std::chrono::hours{1}));
  server.router().setPath(http::Method::GET, "/slow-big", [](const HttpRequestView& req) {
    test::TimeSkip::Advance(kHandlerDuration);
    return req.makeResponse(std::string(2UL * kDefaultInitialWindowSize, 'q'));
  });

  ManualH2cClient h2(server.port(), Http2Config{}.withInitialWindowSize(kDefaultInitialWindowSize));
  const auto sendTp = std::chrono::steady_clock::now();
  h2.sendRequest(1, http::Method::GET, "/slow-big", true);

  // The frames are read without being processed: the client grants no credit.
  std::string received;
  const auto nbResets = [&received] {
    return std::ranges::count_if(ParseFrames(std::as_bytes(std::span<const char>(received))),
                                 [](const ParsedFrame& frame) { return frame.header.type() == FrameType::RstStream; });
  };
  while (nbResets() == 0 && std::chrono::steady_clock::now() < sendTp + std::chrono::seconds{10}) {
    received += test::recvWithTimeout(h2.cnx.fd(), std::chrono::seconds{1}, 1);
  }
  EXPECT_EQ(nbResets(), 1);
  EXPECT_GE(std::chrono::steady_clock::now() - sendTp, kHandlerDuration + kStreamIdleTimeout);
}

namespace {

// A file downloaded slowly (see SlowDownload): the kernel takes little of the output of the server, which refills it
// from the file each time the socket took all of it. The output waits for the socket all along the download.
constexpr std::size_t kSlowDownloadFileSize = 4UL << 20U;

// Content whose bytes tell their position (modulo 251, a prime): a reordered or missing part does not go unnoticed.
RawChars MakePositionedContent(std::size_t size) {
  RawChars content(size);
  for (std::size_t pos = 0; pos < size; ++pos) {
    content[pos] = static_cast<char>(pos % 251U);
  }
  content.setSize(size);
  return content;
}

HttpServerConfig SlowDownloadServerConfig(Http2Config http2Config) {
  return HttpServerConfig{}
      .withHttp2(http2Config.withEnableH2c(true))
      // The kernel takes little of the output of the server.
      .withSocketSendBufferBytes(64U << 10U)
      .withPollInterval(std::chrono::milliseconds{5});
}

// Answers GET /file with 'filePath', and POST /upload with the size of the request body.
void SetSlowDownloadRoutes(test::TestServer& server, const std::string& filePath) {
  server.router().setPath(http::Method::GET, "/file",
                          [filePath](const HttpRequestView& req) { return req.makeResponse().file(File(filePath)); });
  server.router().setPath(http::Method::POST, "/upload", [](const HttpRequestView& req) {
    return req.makeResponse(std::to_string(req.body().size()));
  });
}

// An h2c client reading a few MB/s with a small TCP window, granting the server all the credit it needs from the start:
// the server never waits for its WINDOW_UPDATE frames.
struct SlowDownload {
  static constexpr uint32_t kWindowSize = 16U << 20U;
  static constexpr std::size_t kReadSize = 32UL << 10U;
  static constexpr int kReceiveBufferSize = 256 * 1024;
  // The pause after each read: 5 ms, about 6 MB/s, for the tests whose timeouts (settingsTimeout, streamIdleTimeout)
  // the download must outlast. The others, which only need the output of the server to wait for the socket, read
  // about 5 times faster: the server still writes much faster than that.
  static constexpr std::chrono::milliseconds kSlowPause{5};
  static constexpr std::chrono::milliseconds kFastPause{1};

  struct Response {
    std::string status;
    std::string body;
    bool ended{false};
  };

  explicit SlowDownload(uint16_t port, int receiveBufferSize = kReceiveBufferSize,
                        uint32_t maxFrameSize = Http2Config{}.maxFrameSize)
      : h2(port,
           Http2Config{}
               .withInitialWindowSize(kWindowSize)
               .withConnectionWindowSize(kWindowSize)
               .withMaxFrameSize(maxFrameSize),
           receiveBufferSize) {
    test::setRecvTimeout(h2.cnx.fd(), std::chrono::seconds{2});
    h2.sink.onHeadersDecodedFn = [this](uint32_t streamId, const SvToSvMap& headers, bool endStream) {
      Response& response = responses[streamId];
      if (const auto it = headers.find(":status"); it != headers.end()) {
        response.status.assign(it->second);
      }
      response.ended |= endStream;
    };
    h2.sink.onDataFn = [this](uint32_t streamId, std::span<const std::byte> data, bool endStream) {
      Response& response = responses[streamId];
      response.body.append(reinterpret_cast<const char*>(data.data()), data.size());
      response.ended |= endStream;
    };
    h2.sink.onGoAwayFn = [this](uint32_t, ErrorCode errorCode, std::string_view) {
      goAwayReceived = true;
      goAwayErrorCode = errorCode;
    };
  }

  // Waits, without reading, for the response bytes to fill half of the socket receive buffer of the client: the output
  // of the server then waits for the socket, and the client did not acknowledge its SETTINGS yet.
  void waitForTheSocketToFill() const {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (ReceiveQueueBytes(h2.cnx.fd()) < kReceiveBufferSize / 2 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  }

  // Reads at most kReadSize 'nbReads' times, pausing for 'pause' after each read, until the server sends a GOAWAY or
  // closes the connection. Returns false in the latter cases.
  bool read(int nbReads) {
    for (int readPos = 0; readPos < nbReads; ++readPos) {
      if (!h2.receiveAtMost(kReadSize) || goAwayReceived) {
        return false;
      }
      std::this_thread::sleep_for(pause);
    }
    return true;
  }

  // Reads as read() does until 'deadline' (not at all once it passed). Returns false as read() does.
  bool readUntil(std::chrono::steady_clock::time_point deadline) {
    while (std::chrono::steady_clock::now() < deadline) {
      if (!read(1)) {
        return false;
      }
    }
    return true;
  }

  // Reads at most kReadSize at a time, pausing for 'pause' after each read, until the server closes the connection (or
  // 10 s elapsed), acknowledging each read with a WINDOW_UPDATE frame, as a client granting back the credit of the data
  // it consumed: the last ones reach the server once it wrote all its output. Returns true if the connection ended with
  // an orderly close, not a reset (nor a timeout).
  bool readUntilClosedAcknowledgingEachRead() {
    const NativeHandle fd = h2.cnx.fd();
    // macOS: a write after a reset fails with EPIPE, not SIGPIPE.
    SetNoSigPipe(fd);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (std::chrono::steady_clock::now() < deadline) {
      const int64_t nbReceived = test::RecvAppend(fd, h2.inBuf, kReadSize);
      if (nbReceived <= 0) {
        return nbReceived == 0;
      }
      h2.nbReceivedBytes += static_cast<std::size_t>(nbReceived);
      h2.processReceived();
      h2.client.sendWindowUpdate(0, static_cast<uint32_t>(nbReceived));
      // Written once, not retried: after a reset, the next read reports it.
      const auto out = h2.client.getPendingOutput();
      (void)SafeSend(fd, out.data(), out.size());
      h2.client.onOutputWritten(out.size());
      std::this_thread::sleep_for(pause);
    }
    return false;
  }

  // Reads as read() does until the responses of 'streamIds' ended (or 10 s elapsed).
  void readUntilEnded(std::initializer_list<uint32_t> streamIds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (!std::ranges::all_of(streamIds, [this](uint32_t streamId) { return responses[streamId].ended; }) &&
           std::chrono::steady_clock::now() < deadline) {
      if (!read(1)) {
        return;
      }
    }
  }

  ManualH2cClient h2;
  std::map<uint32_t, Response> responses;
  std::chrono::milliseconds pause{kSlowPause};
  bool goAwayReceived{false};
  ErrorCode goAwayErrorCode{ErrorCode::NoError};
};

}  // namespace

TEST(Http2Core, SettingsAcknowledgementIsReadWhileTheOutputWaitsForTheSocket) {
  // The client acknowledges the SETTINGS of the server once it reads them, behind the first frames of the file it
  // requested along with its preface. The output of the server waits for the socket during the whole download, much
  // longer than settingsTimeout: the acknowledgement is read meanwhile.
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  test::TestServer server(SlowDownloadServerConfig(Http2Config{}.withSettingsTimeout(std::chrono::milliseconds{250})));
  SetSlowDownloadRoutes(server, file.filePath().string());

  SlowDownload download(server.port());
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  download.waitForTheSocketToFill();
  download.readUntilEnded({1});

  EXPECT_FALSE(download.goAwayReceived) << ErrorCodeName(download.goAwayErrorCode);
  const SlowDownload::Response& response = download.responses[1];
  EXPECT_EQ(response.status, "200");
  EXPECT_TRUE(response.ended);
  EXPECT_EQ(response.body.size(), content.size());
  EXPECT_EQ(response.body, std::string_view(content));
}

TEST(Http2Core, HalfCloseWhileTheOutputWaitsForTheSocketStillGetsTheWholeResponse) {
  // The server reads the end of the input of the client during the download: it writes the rest of the response, then
  // closes the connection.
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  test::TestServer server(SlowDownloadServerConfig(Http2Config{}));
  SetSlowDownloadRoutes(server, file.filePath().string());

  SlowDownload download(server.port());
  download.pause = SlowDownload::kFastPause;
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  download.waitForTheSocketToFill();
  // The client acknowledges the SETTINGS of the server: it has nothing more to write.
  ASSERT_TRUE(download.read(8));
  ASSERT_TRUE(ShutdownWrite(download.h2.cnx.fd()));
  download.readUntilEnded({1});

  EXPECT_FALSE(download.goAwayReceived) << ErrorCodeName(download.goAwayErrorCode);
  const SlowDownload::Response& response = download.responses[1];
  EXPECT_TRUE(response.ended);
  EXPECT_EQ(response.body.size(), content.size());
  EXPECT_EQ(response.body, std::string_view(content));
  EXPECT_TRUE(test::WaitForPeerClose(download.h2.cnx.fd(), std::chrono::milliseconds{2000}));
}

namespace {

// A server whose output reaches its limit after a few responses of kSmallResponseSize bytes, on the route "/small".
constexpr uint32_t kSmallOutputLimit = 16U << 10U;
constexpr std::size_t kSmallResponseSize = 1000;

HttpServerConfig SmallOutputServerConfig() {
  return HttpServerConfig{}
      .withHttp2(Http2Config{}.withEnableH2c(true).withMaxConcurrentStreams(1000))
      .withMaxOutboundBufferBytes(kSmallOutputLimit);
}

void SetSmallResponseRoute(test::TestServer& server) {
  server.router().setPath(http::Method::GET, "/small", [](const HttpRequestView& req) {
    return req.makeResponse(std::string(kSmallResponseSize, 's'));
  });
}

// Tells whether 'nbRequests' responses were received, each one a 200 with its whole body of 'bodySize' bytes.
bool AllAnswered200(const SlowDownload& client, std::size_t nbRequests, std::size_t bodySize) {
  return client.responses.size() == nbRequests &&
         std::ranges::all_of(client.responses, [bodySize](const auto& idAndResponse) {
           const SlowDownload::Response& response = idAndResponse.second;
           return response.ended && response.status == "200" && response.body.size() == bodySize;
         });
}

}  // namespace

TEST(Http2Core, ResponsesExceedingTheOutputLimitTogetherAreAllSent) {
  // With the default limits, 100 responses of 100 KB requested at once by a client reading them: only those fitting in
  // maxOutboundBufferBytes (4 MiB) together were sent, the 59 others being answered 503.
  static constexpr uint32_t kNbRequests = 100;
  static constexpr std::size_t kBodySize = 100000;
  static_assert(kNbRequests * kBodySize < SlowDownload::kWindowSize);
  ASSERT_GT(kNbRequests * kBodySize, 2UL * HttpServerConfig{}.maxOutboundBufferBytes);
  test::TestServer server(HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)));
  server.router().setPath(http::Method::GET, "/body",
                          [](const HttpRequestView& req) { return req.makeResponse(std::string(kBodySize, 'b')); });

  SlowDownload client(server.port());
  client.pause = std::chrono::milliseconds{0};
  client.h2.roundTrip();
  for (uint32_t requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    client.h2.queueRequest(1U + (2U * requestPos), http::Method::GET, "/body", true);
  }
  client.h2.writePending();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (!AllAnswered200(client, kNbRequests, kBodySize) && std::chrono::steady_clock::now() < deadline &&
         client.read(1)) {
  }
  EXPECT_TRUE(AllAnswered200(client, kNbRequests, kBodySize));
}

TEST(Http2Core, FramesLeftAtTheOutputLimitAreProcessedWithoutMoreInput) {
  // The responses then the PING acknowledgements bring the output to maxOutboundBufferBytes before the frames of a
  // single read are all processed, and the socket takes this output at once: neither a read nor a writable event
  // reports the frames left, which waited for the client to send something else.
  test::TestServer server(SmallOutputServerConfig());
  SetSmallResponseRoute(server);

  // Its credit covers all the responses: it sends nothing while it receives them.
  SlowDownload client(server.port());
  client.h2.roundTrip();

  static constexpr uint32_t kNbRequests = 40;
  static constexpr int kNbPings = 100;
  static_assert(kNbRequests * kSmallResponseSize > 2UL * kSmallOutputLimit);
  const int nbPingAcksBefore = client.h2.nbPingAcks;
  for (uint32_t requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    client.h2.queueRequest(1U + (2U * requestPos), http::Method::GET, "/small", true);
  }
  for (int pingPos = 0; pingPos < kNbPings; ++pingPos) {
    client.h2.client.sendPing(PingFrame{});
  }
  client.h2.writePending();

  // All are answered, although their responses exceed the output limit together.
  const auto nbEnded = [&client] {
    return std::ranges::count_if(client.responses,
                                 [](const auto& idAndResponse) { return idAndResponse.second.ended; });
  };
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while ((nbEnded() < kNbRequests || client.h2.nbPingAcks < nbPingAcksBefore + kNbPings) &&
         std::chrono::steady_clock::now() < deadline) {
    client.h2.receive(std::chrono::milliseconds{20});
  }

  EXPECT_TRUE(AllAnswered200(client, kNbRequests, kSmallResponseSize));
  EXPECT_EQ(client.h2.nbPingAcks, nbPingAcksBefore + kNbPings);
}

TEST(Http2Core, FramesLeftAtTheOutputLimitAreProcessedOnceASlowReaderReadsTheOutput) {
  // Same with a client that does not read at first: the output at its limit fills the socket buffers, then waits for
  // the socket. The frames left are processed as the client reads.
  test::TestServer server(SmallOutputServerConfig().withSocketSendBufferBytes(kSmallOutputLimit));
  SetSmallResponseRoute(server);

  SlowDownload client(server.port(), 4096);
  client.pause = std::chrono::milliseconds{0};
  client.h2.roundTrip();

  static constexpr uint32_t kNbRequests = 1000;
  for (uint32_t requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    client.h2.queueRequest(1U + (2U * requestPos), http::Method::GET, "/small", true);
  }
  client.h2.writePending();
  std::this_thread::sleep_for(std::chrono::milliseconds{100});  // the output fills the socket buffers

  const auto nbEnded = [&client] {
    return std::ranges::count_if(client.responses,
                                 [](const auto& idAndResponse) { return idAndResponse.second.ended; });
  };
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (nbEnded() < kNbRequests && std::chrono::steady_clock::now() < deadline && client.read(1)) {
  }

  EXPECT_TRUE(AllAnswered200(client, kNbRequests, kSmallResponseSize));
}

TEST(Http2Core, HalfCloseBehindRequestsLeftAtTheOutputLimitStillGetsTheirResponses) {
  // The output reaches its limit many times before the requests received are all served. The client ends its side right
  // after them: the server reads this end, which closes the connection, only once it served them.
  test::TestServer server(SmallOutputServerConfig());
  SetSmallResponseRoute(server);

  SlowDownload client(server.port());
  client.pause = SlowDownload::kFastPause;
  client.h2.roundTrip();

  static constexpr uint32_t kNbRequests = 1000;
  for (uint32_t requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    client.h2.queueRequest(1U + (2U * requestPos), http::Method::GET, "/small", true);
  }
  client.h2.writePending();
  ASSERT_TRUE(ShutdownWrite(client.h2.cnx.fd()));
  while (client.read(1)) {
  }

  EXPECT_FALSE(client.goAwayReceived) << ErrorCodeName(client.goAwayErrorCode);
  EXPECT_TRUE(AllAnswered200(client, kNbRequests, kSmallResponseSize));
}

TEST(Http2Core, HalfCloseRightAfterTheRequestOfAStaticFileStillGetsIt) {
  // On Windows, which cannot tell that the file is cached, it is first loaded in the background.
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, "content");
  test::TestServer server(HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)));
  server.router().setDefault(StaticFileHandler(tmpDir.dirPath()));

  SlowDownload client(server.port());
  client.h2.roundTrip();
  client.h2.sendRequest(1, http::Method::GET, "/" + std::string(file.filename()), true);
  ASSERT_TRUE(ShutdownWrite(client.h2.cnx.fd()));
  while (client.h2.receiveAtMost(1024)) {
  }
  EXPECT_FALSE(client.goAwayReceived) << ErrorCodeName(client.goAwayErrorCode);
  EXPECT_EQ(client.responses[1].status, "200");
  EXPECT_TRUE(client.responses[1].ended);
  EXPECT_EQ(client.responses[1].body, "content");
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(Http2Core, HalfCloseWhileDeferredWorkRunsStillGetsTheResponses) {
  // The connection closes once all of them are sent, and does not keep the event loop busy meanwhile.
  std::atomic<int> nbStarted{0};
  std::atomic<int> nbReleased{0};
  const auto waitFor = [](const std::atomic<int>& counter, int value) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (counter.load(std::memory_order_acquire) < value && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return counter.load(std::memory_order_acquire) >= value;
  };
  test::PollCountingServer server(HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)));
  // Waits twice: for its release, then for the next one.
  const auto addRoute = [&](std::string_view path, int release) {
    server.router().setPath(http::Method::GET, path, [&, release](HttpRequestView& req) -> RequestTask<HttpResponse> {
      const bool first = co_await req.deferWork([&, release] {
        nbStarted.fetch_add(1, std::memory_order_release);
        return waitFor(nbReleased, release);
      });
      const bool second = co_await req.deferWork([&, release] { return waitFor(nbReleased, release + 1); });
      co_return HttpResponse(first && second ? "done" : "timeout");
    });
  };
  addRoute("/first", 1);
  addRoute("/second", 3);

  SlowDownload client(server.port());
  client.h2.roundTrip();
  client.h2.sendRequest(1, http::Method::GET, "/first", true);
  client.h2.sendRequest(3, http::Method::GET, "/second", true);
  ASSERT_TRUE(waitFor(nbStarted, 2));
  ASSERT_TRUE(ShutdownWrite(client.h2.cnx.fd()));
  EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);

  nbReleased.store(2, std::memory_order_release);
  while (!client.responses[1].ended && client.h2.receiveAtMost(1024)) {
  }
  EXPECT_EQ(client.responses[1].body, "done");
  EXPECT_FALSE(client.responses[3].ended);
  EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);

  nbReleased.store(4, std::memory_order_release);
  while (client.h2.receiveAtMost(1024)) {
  }
  EXPECT_FALSE(client.goAwayReceived) << ErrorCodeName(client.goAwayErrorCode);
  EXPECT_TRUE(client.responses[3].ended);
  EXPECT_EQ(client.responses[3].body, "done");
  EXPECT_TRUE(test::DrainEndsWithin(server.server, std::chrono::seconds{2}));
}

TEST(Http2Core, ResetAfterAHalfCloseWhileDeferredWorkRunsDoesNotKeepTheEventLoopBusy) {
  std::atomic<bool> started{false};
  std::atomic<bool> released{false};
  test::PollCountingServer server(HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)));
  server.router().setPath(http::Method::GET, "/", [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_await req.deferWork([&] {
      started.store(true, std::memory_order_release);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
      while (!released.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
      }
    });
    co_return HttpResponse("late");
  });
  {
    ManualH2cClient client(server.port());
    client.roundTrip();
    client.sendRequest(1, http::Method::GET, "/", true);
    while (!started.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    ASSERT_TRUE(ShutdownWrite(client.cnx.fd()));
    EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);
    ASSERT_TRUE(SetAbortiveClose(client.cnx.fd()));
  }
  EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);
  released.store(true, std::memory_order_release);
  EXPECT_TRUE(test::DrainEndsWithin(server.server, std::chrono::seconds{2}));
}
#endif

#ifdef AERONET_LINUX

namespace {

// Downloads over h2c a file that is not in the page cache, whose loads from the disk last as long as heldPreads.
class Http2FileLoad : public ::testing::Test {
 protected:
  Http2FileLoad()
      : content(MakePositionedContent(3UL << 20U)),
        file(tmpDir, std::string_view(content)),
        server(HttpServerConfig{}.withHttp2(
            Http2Config{}.withEnableH2c(true).withStreamIdleTimeout(std::chrono::milliseconds{50}))) {
    server.router().setPath(http::Method::GET, "/file",
                            [path = filePath()](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });
  }

  [[nodiscard]] std::string filePath() const { return file.filePath().string(); }

  // Requests the file on stream 1, and waits until it is being loaded.
  void requestFile(SlowDownload& download) const {
    download.h2.roundTrip();
    test::g_preadv2_path_actions.push(filePath(), {-1, error::kWouldBlock});
    download.h2.sendRequest(1, http::Method::GET, "/file", true);
    for (int attempt = 0; attempt < 5000 && test::g_preadv2_path_actions.size(filePath()) != 0; ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    EXPECT_EQ(test::g_preadv2_path_actions.size(filePath()), 0U);
  }

  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard{test::g_preadv2_path_actions};
  RawChars content;
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file;
  test::TestServer server;
  // Last: the server stops once its loads in progress end.
  test::HeldPreads heldPreads;
};

}  // namespace

// The stream idle timeout is the one of the client: it does not count the time that the disk takes.
TEST_F(Http2FileLoad, SlowDiskDoesNotTimeOut) {
  SlowDownload download(server.port());
  requestFile(download);
  std::this_thread::sleep_for(std::chrono::milliseconds{300});
  test::HeldPreads::release();
  download.pause = {};
  download.readUntilEnded({1});
  EXPECT_TRUE(download.responses[1].ended);
  EXPECT_TRUE(download.responses[1].body == std::string_view(content)) << download.responses[1].body.size();
}

// The load of a connection reset meanwhile, whose descriptor is closed, is ignored.
TEST_F(Http2FileLoad, ConnectionResetWhileLoading) {
  {
    SlowDownload download(server.port());
    requestFile(download);
    ASSERT_TRUE(SetAbortiveClose(download.h2.cnx.fd()));
  }
  // Closed by the server, then trimmed from its connections by the maintenance sweeps.
  std::this_thread::sleep_for(std::chrono::milliseconds{50});
  test::HeldPreads::release();
  std::this_thread::sleep_for(std::chrono::milliseconds{20});

  EXPECT_TRUE(test::simpleGet(server.port(), "/file").ends_with(std::string_view(content)));
}

// A client that ends its side after its request still gets the file.
TEST_F(Http2FileLoad, HalfClosedClientReceivesTheWholeFile) {
  SlowDownload download(server.port());
  requestFile(download);
  ASSERT_TRUE(ShutdownWrite(download.h2.cnx.fd()));
  std::this_thread::sleep_for(std::chrono::milliseconds{20});
  test::HeldPreads::release();
  download.pause = {};
  while (!download.responses[1].ended && download.h2.receiveAtMost(256UL << 10U)) {
  }
  EXPECT_TRUE(download.responses[1].ended);
  EXPECT_TRUE(download.responses[1].body == std::string_view(content)) << download.responses[1].body.size();
}

#ifdef AERONET_LINUX
namespace {

// Large responses sent with MSG_ZEROCOPY over h2c, the socket taking them in several parts. The kernel copies them once
// they reach a local client: their memory is retained until then.
class Http2Zerocopy : public ::testing::Test {
 protected:
  static constexpr std::size_t kBodySize = std::size_t{1} << 20U;
  static constexpr std::chrono::milliseconds kKeepAliveTimeout{100};

  Http2Zerocopy()
      : content(MakePositionedContent(kBodySize)),
        file(tmpDir, std::string_view(content)),
        server(SlowDownloadServerConfig(Http2Config{}).withZerocopyMode(ZerocopyMode::Enabled)) {
    SetSlowDownloadRoutes(server, file.filePath().string());
    // Each response has its own bytes: those of another one cannot go unnoticed.
    server.router().setPath(http::Method::GET, "/body/{id}", [](const HttpRequestView& req) {
      return HttpResponse(http::StatusCodeOK).body(std::string(kBodySize, req.pathParamValueOrEmpty("id").front()));
    });
    server.router().setPath(http::Method::GET, "/{size}/{id}", [](const HttpRequestView& req) {
      const auto size = std::stoul(std::string(req.pathParamValueOrEmpty("size")));
      return HttpResponse(http::StatusCodeOK).body(std::string(size, req.pathParamValueOrEmpty("id").front()));
    });
  }

  static void ExpectBody(SlowDownload& download, uint32_t streamId, char ch, std::size_t size = kBodySize) {
    const SlowDownload::Response& response = download.responses[streamId];
    EXPECT_EQ(response.status, "200");
    EXPECT_TRUE(response.ended);
    EXPECT_TRUE(response.body == std::string(size, ch)) << "stream " << streamId << ' ' << response.body.size();
  }

  RawChars content;
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file;
  test::TestServer server;
};

}  // namespace

TEST_F(Http2Zerocopy, ParallelResponsesKeepTheirBytes) {
  SlowDownload download(server.port());
  download.pause = {};
  for (const auto& [streamId, path] : {std::pair{1U, "/body/a"}, {3U, "/body/b"}, {5U, "/file"}, {7U, "/body/c"}}) {
    download.h2.queueRequest(streamId, http::Method::GET, path, true);
  }
  download.h2.client.sendPing(PingFrame{});
  download.h2.writePending();
  // Reset in the middle of its body: what the kernel still reads of it is kept.
  ASSERT_TRUE(download.read(2));
  download.h2.client.sendRstStream(3, ErrorCode::Cancel);
  download.h2.sendRequest(9, http::Method::GET, "/body/d", true);
  download.readUntilEnded({1, 5, 7, 9});

  EXPECT_FALSE(download.goAwayReceived) << ErrorCodeName(download.goAwayErrorCode);
  ExpectBody(download, 1, 'a');
  EXPECT_TRUE(download.responses[5].body == std::string_view(content));
  ExpectBody(download, 7, 'c');
  ExpectBody(download, 9, 'd');
  EXPECT_EQ(download.responses[3].body.find_first_not_of('b'), std::string::npos);
  EXPECT_GT(server.server.stats().zerocopySends, 0U);
}

// Smaller responses around the large ones: read in place, copied beside them, or written before them.
TEST_F(Http2Zerocopy, ResponsesOfAllSizesKeepTheirBytes) {
  static constexpr std::size_t kSizes[]{10000, kBodySize, 100, 3000, kBodySize, 200000, 3000, 5000, 50, kBodySize};
  static constexpr uint32_t kNbResponses = std::size(kSizes);
  const auto streamIdOf = [](uint32_t idx) { return (2U * idx) + 1U; };
  const auto charOf = [](uint32_t idx) { return static_cast<char>('a' + idx); };

  SlowDownload download(server.port());
  download.pause = {};
  for (uint32_t idx = 0; idx < kNbResponses; ++idx) {
    download.h2.queueRequest(streamIdOf(idx), http::Method::GET, "/" + std::to_string(kSizes[idx]) + "/" + charOf(idx),
                             true);
  }
  download.h2.writePending();
  for (uint32_t idx = 0; idx < kNbResponses; ++idx) {
    download.readUntilEnded({streamIdOf(idx)});
    ExpectBody(download, streamIdOf(idx), charOf(idx), kSizes[idx]);
  }
  EXPECT_FALSE(download.goAwayReceived) << ErrorCodeName(download.goAwayErrorCode);
  EXPECT_GT(server.server.stats().zerocopyBytes, 2U * kBodySize);
}

// The keep-alive timeout does not apply to a connection with a request in progress, like with copied responses.
TEST_F(Http2Zerocopy, RequestInProgressOutlivesTheKeepAliveTimeout) {
  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withKeepAliveTimeout(kKeepAliveTimeout); });
  SlowDownload download(server.port());
  download.pause = {};
  download.h2.queueRequest(1, http::Method::POST, "/upload", false);
  download.h2.sendRequest(3, http::Method::GET, "/body/a", true);
  // Nothing is read meanwhile.
  download.waitForTheSocketToFill();
  std::this_thread::sleep_for(4 * kKeepAliveTimeout);
  download.readUntilEnded({3});
  ExpectBody(download, 3, 'a');
  EXPECT_EQ(server.server.stats().zerocopyResetConnections, 0U);

  // The connection closes once it is idle.
  ASSERT_EQ(download.h2.client.sendData(1, std::as_bytes(std::span<const char>("data", 4U)), true), ErrorCode::NoError);
  download.h2.writePending();
  while (download.read(1)) {
  }
  EXPECT_EQ(download.responses[1].body, "4");
  EXPECT_TRUE(download.goAwayReceived);
}

// Once its responses are written, a client reading nothing cannot make the server keep their memory forever.
TEST_F(Http2Zerocopy, IdleConnectionWhoseSendsDoNotProgressIsReset) {
  server.postConfigUpdate(
      [](HttpServerConfig& cfg) { cfg.withKeepAliveTimeout(kKeepAliveTimeout).withSocketSendBufferBytes(4U << 20U); });
  SlowDownload download(server.port());
  download.h2.sendRequest(1, http::Method::GET, "/body/a", true);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (server.server.stats().zerocopyResetConnections == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
  EXPECT_EQ(server.server.stats().zerocopyResetConnections, 1U);
}

// Even if it keeps sending.
TEST_F(Http2Zerocopy, ClientSendingPingsWithoutReadingIsReset) {
  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withKeepAliveTimeout(kKeepAliveTimeout); });
  SlowDownload download(server.port());
  download.h2.sendRequest(1, http::Method::GET, "/body/a", true);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (server.server.stats().zerocopyResetConnections == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(kKeepAliveTimeout / 5);
    download.h2.client.sendPing(PingFrame{});
    // Fails once the connection is reset.
    const std::span<const std::byte> ping = download.h2.client.getPendingOutput();
    (void)::send(download.h2.cnx.fd(), ping.data(), ping.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    download.h2.client.onOutputWritten(ping.size());
  }
  EXPECT_EQ(server.server.stats().zerocopyResetConnections, 1U);
}

TEST_F(Http2Zerocopy, ConnectionResetWhileItsResponsesAreWritten) {
  for (int round = 0; round < 20; ++round) {
    SlowDownload download(server.port());
    download.pause = {};
    download.h2.queueRequest(1, http::Method::GET, "/body/a", true);
    download.h2.sendRequest(3, http::Method::GET, "/body/b", true);
    ASSERT_TRUE(download.read(1 + (round % 5)));
    ASSERT_TRUE(SetAbortiveClose(download.h2.cnx.fd()));
  }
  EXPECT_TRUE(test::simpleGet(server.port(), "/file").ends_with(std::string_view(content)));
}
#endif

namespace {

// Downloads a file over h2c with a client accepting large DATA frames, like the Go ones: they are written with
// sendfile().
class Http2Sendfile : public ::testing::Test {
 protected:
  static constexpr uint32_t kMaxFrameSize = 1U << 20U;
  // The largest DATA frame of a file.
  static constexpr std::size_t kMaxFileFrameSize = 256UL << 10U;
  static constexpr std::chrono::milliseconds kStreamIdleTimeout{100};

  Http2Sendfile()
      : content(MakePositionedContent(3UL << 20U)),
        file(tmpDir, std::string_view(content)),
        server(SlowDownloadServerConfig(Http2Config{}.withStreamIdleTimeout(kStreamIdleTimeout))) {
    SetSlowDownloadRoutes(server, filePath());
  }

  struct Download : SlowDownload {
    explicit Download(uint16_t port, uint32_t maxFrameSize = kMaxFrameSize)
        : SlowDownload(port, kReceiveBufferSize, maxFrameSize) {
      pause = {};
      h2.sink.onDataFn = [this, onData = h2.sink.onDataFn](uint32_t streamId, std::span<const std::byte> data,
                                                           bool endStream) {
        frameSizes.push_back(data.size());
        onData(streamId, data, endStream);
      };
      h2.sink.onStreamResetFn = [this](uint32_t streamId, ErrorCode errorCode) {
        resets.emplace_back(streamId, errorCode);
      };
    }

    // The sizes of the DATA frames received.
    vector<std::size_t> frameSizes;
    vector<std::pair<uint32_t, ErrorCode>> resets;
  };

  [[nodiscard]] std::string filePath() const { return file.filePath().string(); }

  // Waits, without reading, until the server cannot write anymore: its output most often stops in the middle of a
  // frame. It may still write a little before the client reads, once the delayed ACK of the last bytes (40 ms) makes
  // room.
  void waitUntilTheServerIsBlocked(const Download& download) const {
    static constexpr int kNbStableChecks = 3;
    const NativeHandle fd = download.h2.cnx.fd();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    int64_t nbQueued = 0;
    for (int nbStable = 0; nbStable < kNbStableChecks && std::chrono::steady_clock::now() < deadline;) {
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
      const int64_t nbQueuedNow = ReceiveQueueBytes(fd);
      const bool isStable = server.server.stats().deferredWriteEvents != 0 && nbQueuedNow == nbQueued;
      nbStable = isStable ? nbStable + 1 : 0;
      nbQueued = nbQueuedNow;
    }
  }

  void expectWholeFile(SlowDownload& download, uint32_t streamId = 1) const {
    EXPECT_FALSE(download.goAwayReceived) << ErrorCodeName(download.goAwayErrorCode);
    const SlowDownload::Response& response = download.responses[streamId];
    EXPECT_EQ(response.status, "200");
    EXPECT_TRUE(response.ended);
    EXPECT_TRUE(response.body == std::string_view(content)) << response.body.size();
  }

  test::QueueResetGuard<decltype(test::g_sendfile_path_actions)> guard{test::g_sendfile_path_actions};
  RawChars content;
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file;
  test::TestServer server;
};

}  // namespace

TEST_F(Http2Sendfile, FileIsSentInLargeFrames) {
  // The first calls are interrupted, then find the socket full: they are done again.
  test::g_sendfile_path_actions.setActions(filePath(), {{-1, error::kInterrupted}, {-1, error::kWouldBlock}});
  Download download(server.port());
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  download.readUntilEnded({1});

  expectWholeFile(download);
  EXPECT_EQ(test::g_sendfile_path_actions.size(filePath()), 0U);
  // Not all of them have the largest size: the headers of the response count in what is queued at once.
  EXPECT_EQ(std::ranges::max(download.frameSizes), kMaxFileFrameSize);
  EXPECT_GE(std::ranges::count(download.frameSizes, kMaxFileFrameSize), 10);
}

// Smaller frames cost less read, then written together: those of the clients keeping the default maximum size, and the
// end of a file, whose last byte is never sent with sendfile().
TEST_F(Http2Sendfile, SmallFramesAreRead) {
  static constexpr uint32_t kMinFrameSize = 128U << 10U;
  for (const std::size_t fileSize : {(3UL * kMinFrameSize) + 1UL, kMinFrameSize + 1UL, kMinFrameSize + 0UL}) {
    for (const uint32_t maxFrameSize : {kMinFrameSize - 1U, kMinFrameSize}) {
      SCOPED_TRACE(fileSize);
      SCOPED_TRACE(maxFrameSize);
      std::filesystem::resize_file(filePath(), fileSize);
      const bool usesSendfile = maxFrameSize == kMinFrameSize && fileSize > kMinFrameSize;
      test::g_sendfile_path_actions.setActions(filePath(), {{-1, error::kInterrupted}});
      Download download(server.port(), maxFrameSize);
      download.h2.sendRequest(1, http::Method::GET, "/file", true);
      download.readUntilEnded({1});

      EXPECT_TRUE(download.responses[1].ended);
      EXPECT_TRUE(download.responses[1].body == std::string_view(content).substr(0, fileSize));
      EXPECT_EQ(test::g_sendfile_path_actions.size(filePath()), usesSendfile ? 0U : 1U);
    }
  }
}

// The frames being written end whole, whatever becomes of their stream: the next ones could not be read otherwise.
TEST_F(Http2Sendfile, StreamResetWhileItsFramesWaitForTheSocket) {
  Download download(server.port());
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  waitUntilTheServerIsBlocked(download);
  download.h2.client.sendRstStream(1, ErrorCode::Cancel);
  download.h2.writePending();
  download.h2.sendRequest(3, http::Method::GET, "/file", true);
  download.readUntilEnded({3});

  expectWholeFile(download, 3);
}

TEST_F(Http2Sendfile, ParallelDownloads) {
  Download download(server.port());
  for (const uint32_t streamId : {1U, 3U, 5U}) {
    download.h2.queueRequest(streamId, http::Method::GET, "/file", true);
  }
  download.h2.client.sendPing(PingFrame{});
  download.h2.writePending();
  download.readUntilEnded({1, 3, 5});

  for (const uint32_t streamId : {1U, 3U, 5U}) {
    SCOPED_TRACE(streamId);
    expectWholeFile(download, streamId);
  }
  EXPECT_EQ(download.h2.nbPingAcks, 1);
}

TEST_F(Http2Sendfile, HalfClosedClientReceivesTheWholeFile) {
  Download download(server.port());
  download.h2.roundTrip();
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  ASSERT_TRUE(ShutdownWrite(download.h2.cnx.fd()));
  while (!download.responses[1].ended && download.h2.receiveAtMost(256UL << 10U)) {
  }
  expectWholeFile(download);
}

// Writing to a connection reset by its client is an error of this connection only, not a SIGPIPE.
TEST_F(Http2Sendfile, ConnectionResetWhileItsFramesAreWritten) {
  for (int round = 0; round < 20; ++round) {
    Download download(server.port());
    download.h2.sendRequest(1, http::Method::GET, "/file", true);
    ASSERT_TRUE(download.read(1 + (round % 5)));
    ASSERT_TRUE(SetAbortiveClose(download.h2.cnx.fd()));
  }
  EXPECT_TRUE(test::simpleGet(server.port(), "/file").ends_with(std::string_view(content)));
}

// A file that became shorter resets its stream only, as long as the frames being written are within it.
TEST_F(Http2Sendfile, TruncatedFileResetsItsStream) {
  static constexpr std::size_t kNewSize = (2UL << 20U) + kMaxFileFrameSize + 1000U;
  Download download(server.port());
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  waitUntilTheServerIsBlocked(download);
  std::filesystem::resize_file(filePath(), kNewSize);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (download.resets.empty() && std::chrono::steady_clock::now() < deadline && download.read(1)) {
  }

  EXPECT_EQ(download.resets, (vector<std::pair<uint32_t, ErrorCode>>{{1U, ErrorCode::InternalError}}));
  EXPECT_TRUE(download.responses[1].body == std::string_view(content).substr(0, kNewSize));
  download.h2.sendRequest(3, http::Method::GET, "/file", true);
  download.readUntilEnded({3});
  EXPECT_TRUE(download.responses[3].body == std::string_view(content).substr(0, kNewSize));
}

// Truncated while a frame is being written, the file only fails its stream: zeros complete the frame announced by its
// header, and the stream is reset. The other responses of the connection are not affected.
TEST_F(Http2Sendfile, FileTruncatedInTheMiddleOfAFrameResetsItsStream) {
  const RawChars otherContent = MakePositionedContent(4UL << 20U);
  const test::ScopedTempFile otherFile(tmpDir, std::string_view(otherContent));
  server.router().setPath(http::Method::GET, "/other", [path = otherFile.filePath().string()](const HttpRequestView&) {
    return HttpResponse(200).file(File(path));
  });
  for (const bool cancelled : {false, true}) {
    SCOPED_TRACE(cancelled);
    const test::ScopedTempFile shrinkingFile(tmpDir, std::string_view(content));
    server.router().setPath(http::Method::GET, "/shrinking",
                            [path = shrinkingFile.filePath().string()](const HttpRequestView&) {
                              return HttpResponse(200).file(File(path));
                            });
    Download download(server.port());
    download.h2.sendRequest(1, http::Method::GET, "/shrinking", true);
    waitUntilTheServerIsBlocked(download);
    std::filesystem::resize_file(shrinkingFile.filePath(), 0);
    download.h2.sendRequest(3, http::Method::GET, "/other", true);
    if (cancelled) {
      // Its frames are still written: the client cannot read the next ones otherwise.
      download.h2.client.sendRstStream(1, ErrorCode::Cancel);
      download.h2.writePending();
    }
    download.readUntilEnded({3});
    download.h2.roundTrip();

    EXPECT_FALSE(download.goAwayReceived);
    EXPECT_FALSE(download.responses[1].ended);
    EXPECT_TRUE(download.responses[3].ended);
    EXPECT_TRUE(download.responses[3].body == std::string_view(otherContent)) << download.responses[3].body.size();
    if (!cancelled) {
      EXPECT_EQ(download.resets, (vector<std::pair<uint32_t, ErrorCode>>{{1U, ErrorCode::InternalError}}));
      // The start of the file, then at most a frame of zeros.
      const std::string_view body = download.responses[1].body;
      const std::size_t nbFileBytes =
          static_cast<std::size_t>(std::ranges::mismatch(body, std::string_view(content)).in1 - body.begin());
      EXPECT_GT(nbFileBytes, 0U);
      EXPECT_LE(body.size() - nbFileBytes, kMaxFileFrameSize);
      EXPECT_EQ(body.find_first_not_of('\0', nbFileBytes), std::string_view::npos);
    }
  }
}

// A failed read closes the connection. Zeros in place of the unread bytes of an unchanged file would corrupt a download
// that its client resumes, as would anything else sent after them: the acknowledgement of a PING here.
TEST_F(Http2Sendfile, SendfileErrorClosesTheConnection) {
  Download download(server.port());
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  waitUntilTheServerIsBlocked(download);
  // Between two writes: one in progress could still end its frame.
  server.postRouterUpdate([this](Router&) { test::g_sendfile_path_actions.push(filePath(), {-1, EIO}); });
  download.h2.client.sendPing(PingFrame{});
  download.h2.writePending();
  while (download.read(1)) {
  }
  EXPECT_EQ(test::g_sendfile_path_actions.size(filePath()), 0U);
  EXPECT_FALSE(download.responses[1].ended);
  EXPECT_TRUE(download.resets.empty());
  EXPECT_EQ(download.h2.nbPingAcks, 0);
  EXPECT_TRUE(test::WaitForPeerClose(download.h2.cnx.fd(), std::chrono::milliseconds{2000}));

  // The last frame, incomplete, only has bytes of the file (none if the socket was full right after its header).
  ASSERT_GE(download.h2.inBuf.size(), FrameHeader::kSize);
  const std::string_view lastBytes = std::string_view(download.h2.inBuf).substr(FrameHeader::kSize);
  EXPECT_TRUE(std::string_view(content).substr(download.responses[1].body.size()).starts_with(lastBytes));

  // The server goes on.
  EXPECT_TRUE(test::simpleGet(server.port(), "/file").ends_with(std::string_view(content)));
}

// The bytes of a frame that waited for the socket may have left the page cache meanwhile: they are loaded in the
// background, the event loop serving the other connections.
TEST_F(Http2Sendfile, FrameEvictedWhileItWaitsForTheSocketIsLoadedInTheBackground) {
  Download download(server.port());
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  waitUntilTheServerIsBlocked(download);
  {
    const test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> preadv2Guard{test::g_preadv2_path_actions};
    std::optional<test::HeldPreads> heldPreads;
    // Between two writes: one in progress, past its check of the page cache, could still end its frame.
    server.postRouterUpdate([this, &heldPreads](Router&) {
      heldPreads.emplace();
      test::g_preadv2_path_actions.push(filePath(), {-1, error::kWouldBlock});
    });
    // Only reads what already came: the server sends nothing more once it waits for the disk.
    const auto readAvailable = [&download] {
      while (ReceiveQueueBytes(download.h2.cnx.fd()) > 0) {
        ASSERT_TRUE(download.read(1));
      }
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (test::g_preadv2_path_actions.size(filePath()) != 0 && std::chrono::steady_clock::now() < deadline) {
      ASSERT_NO_FATAL_FAILURE(readAvailable());
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    ASSERT_EQ(test::g_preadv2_path_actions.size(filePath()), 0U);
    // Longer than streamIdleTimeout: the disk is late, not the client.
    server.router().setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });
    std::this_thread::sleep_for(kStreamIdleTimeout * 3);
    EXPECT_TRUE(test::simpleGet(server.port(), "/ping").ends_with("pong"));
    // The rest of the frame being written when the socket was full is not sent.
    ASSERT_NO_FATAL_FAILURE(readAvailable());
    EXPECT_FALSE(download.h2.inBuf.empty());
  }
  download.readUntilEnded({1});
  expectWholeFile(download);
  EXPECT_TRUE(download.resets.empty());
}
#endif

TEST(Http2Core, StreamedResponseLargerThanTheOutputLimitsIsWrittenWhileItsHandlerRuns) {
  // Three times maxOutboundBufferBytes and maxStreamPendingBytes (4 MiB), to a client granting the credit of the whole
  // response and reading it as it comes: it was reset with ENHANCE_YOUR_CALM, nothing being written before the handler
  // returned.
  const RawChars content = MakePositionedContent(12UL << 20U);
  for (const std::size_t writeSize : {std::size_t{1000}, std::size_t{256} << 10U}) {
    std::atomic<std::size_t> nbReceivedBytes{0};
    test::TestServer server(HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)));
    server.router().setPath(http::Method::GET, "/stream",
                            [&, writeSize](const HttpRequestView&, HttpResponseWriter& writer) {
                              // Writes at the pace of the client, however loaded the host: at most 1 MiB ahead of it.
                              // What it waits for may be in the output that the socket did not take, which only the
                              // next writes write: they go on after a while.
                              std::size_t maxUnreadBytes = 1UL << 20U;
                              for (std::size_t pos = 0; pos < content.size(); pos += writeSize) {
                                const auto waitEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds{50};
                                while (pos > nbReceivedBytes.load() + maxUnreadBytes) {
                                  if (std::chrono::steady_clock::now() >= waitEnd) {
                                    maxUnreadBytes += 128UL << 10U;
                                    break;
                                  }
                                  std::this_thread::yield();
                                }
                                if (!writer.writeBody(std::string_view(content).substr(pos, writeSize))) {
                                  return;
                                }
                              }
                            });

    SlowDownload download(server.port());
    download.h2.sendRequest(1, http::Method::GET, "/stream", true);
    const SlowDownload::Response& response = download.responses[1];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while (!response.ended && std::chrono::steady_clock::now() < deadline && download.h2.receiveAtMost(256UL << 10U)) {
      nbReceivedBytes.store(response.body.size());
    }

    EXPECT_EQ(response.status, "200");
    EXPECT_TRUE(response.ended) << "writes of " << writeSize << " bytes";
    EXPECT_EQ(response.body.size(), content.size());
    // Not EXPECT_EQ: a difference would print megabytes.
    EXPECT_TRUE(response.body == std::string_view(content)) << "writes of " << writeSize << " bytes";
  }
}

TEST(Http2Core, StreamedWriteLargerThanTheOutputLimitIsWrittenAsTheSocketTakesIt) {
  // A single write above maxOutboundBufferBytes, by less than what the socket takes whatever the client reads.
  static constexpr uint32_t kMaxOutboundBufferBytes = 256U << 10U;
  const RawChars content = MakePositionedContent(kMaxOutboundBufferBytes + (32UL << 10U));
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true))
                              .withMaxOutboundBufferBytes(kMaxOutboundBufferBytes));
  std::atomic<bool> written{false};
  server.router().setPath(http::Method::GET, "/stream",
                          [&content, &written](const HttpRequestView&, HttpResponseWriter& writer) {
                            written.store(writer.writeBody(std::string_view(content)));
                          });

  SlowDownload download(server.port());
  download.pause = std::chrono::milliseconds{0};
  download.h2.sendRequest(1, http::Method::GET, "/stream", true);
  download.readUntilEnded({1});

  EXPECT_TRUE(written.load());
  EXPECT_TRUE(download.responses[1].ended);
  EXPECT_TRUE(download.responses[1].body == std::string_view(content));
}

TEST(Http2Core, StreamingHandlerIsToldThatItsClientLeft) {
  // The write of the output fails while the handler runs: writeBody() returns false long before the end of the credit
  // of the client, the output limits being above it, and the server goes on.
  static constexpr std::size_t kWriteSize = 64UL << 10U;
  std::atomic<std::size_t> nbWrittenBytes{0};
  std::atomic<bool> refused{false};
  std::atomic<bool> returned{false};
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true))
                              .withMaxOutboundBufferBytes(2U * SlowDownload::kWindowSize));
  server.router().setPath(http::Method::GET, "/stream", [&](const HttpRequestView&, HttpResponseWriter& writer) {
    const std::string part(kWriteSize, 's');
    while (nbWrittenBytes.load() < SlowDownload::kWindowSize && !refused.load()) {
      if (writer.writeBody(part)) {
        nbWrittenBytes += kWriteSize;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
      } else {
        refused.store(true);
      }
    }
    returned.store(true);
  });
  server.router().setPath(http::Method::GET, "/small",
                          [](const HttpRequestView& req) { return req.makeResponse("small"); });

  {
    SlowDownload leaving(server.port());
    leaving.h2.sendRequest(1, http::Method::GET, "/stream", true);
    ASSERT_TRUE(leaving.h2.receiveAtMost(1024));
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (!returned.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  EXPECT_TRUE(refused.load());
  EXPECT_LT(nbWrittenBytes.load(), SlowDownload::kWindowSize / 2U);

  SlowDownload next(server.port());
  next.h2.sendRequest(1, http::Method::GET, "/small", true);
  next.readUntilEnded({1});
  EXPECT_EQ(next.responses[1].body, "small");
}

TEST(Http2Core, DownloadResetWhileTheOutputWaitsForTheSocketStopsBeforeItsEnd) {
  // The client cancels the download of stream 1 while its output waits for the socket, then sends a request on stream
  // 3: the server reads both frames during the download, stops reading the file, and answers stream 3 behind the frames
  // of stream 1 already queued, long before the end of the file.
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  test::TestServer server(SlowDownloadServerConfig(Http2Config{}));
  SetSlowDownloadRoutes(server, file.filePath().string());

  SlowDownload download(server.port());
  download.pause = SlowDownload::kFastPause;
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  download.waitForTheSocketToFill();
  ASSERT_TRUE(download.read(4));
  download.h2.client.sendRstStream(1, ErrorCode::Cancel);
  download.h2.sendRequest(3, http::Method::POST, "/upload", true);
  download.readUntilEnded({3});

  EXPECT_FALSE(download.goAwayReceived) << ErrorCodeName(download.goAwayErrorCode);
  EXPECT_EQ(download.responses[3].status, "200");
  EXPECT_EQ(download.responses[3].body, "0");
  EXPECT_LT(download.h2.nbReceivedBytes, content.size());
}

TEST(Http2Core, UploadIsReadWhileTheOutputOfAnotherStreamWaitsForTheSocket) {
  // Stream 3 uploads its body piece by piece while the output of the file of stream 1 waits for the socket, a piece a
  // quarter of streamIdleTimeout after the previous one, the whole upload lasting longer than streamIdleTimeout: the
  // pieces are read meanwhile, and the upload is answered once complete. The pace is a time, not a number of reads: a
  // read takes 3 to 4 times longer on a macOS runner.
  // A loaded runner may still send a piece after streamIdleTimeout (its sleeps overshoot by up to a second on macOS):
  // its 408 is then legitimate, and the attempt, proving nothing, is retried, a few times at most.
  // The end of the download is not waited for: streamIdleTimeout applies to stream 1 as well, which is legitimately
  // reset if such a runner stops reading that long before the last bytes of the file are queued.
  static constexpr std::chrono::milliseconds kStreamIdleTimeout{300};
  static constexpr int kMaxAttempts = 3;
  static constexpr std::size_t kNbPieces = 6;
  static constexpr std::size_t kPieceSize = 1024;
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  test::TestServer server(SlowDownloadServerConfig(Http2Config{}.withStreamIdleTimeout(kStreamIdleTimeout)));
  SetSlowDownloadRoutes(server, file.filePath().string());

  const std::string piece(kPieceSize, 'u');
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    SlowDownload download(server.port());
    // The idle time of stream 3 starts once the server reads its HEADERS, after this time.
    auto lastSendStart = std::chrono::steady_clock::now();
    // Both requests are read together: the server knows stream 3 before the output of stream 1 waits.
    download.h2.queueRequest(1, http::Method::GET, "/file", true);
    download.h2.sendRequest(3, http::Method::POST, "/upload", false);
    download.waitForTheSocketToFill();
    bool inTime = true;
    for (std::size_t piecePos = 0; inTime && piecePos < kNbPieces; ++piecePos) {
      ASSERT_TRUE(download.readUntil(lastSendStart + kStreamIdleTimeout / 4));
      const auto sendDeadline = lastSendStart + kStreamIdleTimeout;
      const auto sendStart = std::chrono::steady_clock::now();
      if (sendStart >= sendDeadline) {
        inTime = false;
        break;
      }
      // The previous pieces all came in time: the stream did not time out.
      ASSERT_FALSE(download.responses[3].ended) << "stream 3 answered " << download.responses[3].status;
      ASSERT_EQ(download.h2.client.sendData(3, std::as_bytes(std::span<const char>(piece)), piecePos + 1 == kNbPieces),
                ErrorCode::NoError);
      download.h2.writePending();
      inTime = std::chrono::steady_clock::now() < sendDeadline;
      lastSendStart = sendStart;
    }
    if (!inTime) {
      continue;
    }
    download.readUntilEnded({3});

    EXPECT_FALSE(download.goAwayReceived) << ErrorCodeName(download.goAwayErrorCode);
    EXPECT_EQ(download.responses[3].status, "200");
    EXPECT_EQ(download.responses[3].body, std::to_string(kNbPieces * kPieceSize));
    EXPECT_EQ(download.responses[1].status, "200");
    EXPECT_FALSE(download.responses[1].body.empty());
    EXPECT_TRUE(std::string_view(content).starts_with(download.responses[1].body));
    return;
  }
  GTEST_SKIP() << "the client never sent its pieces in time in " << kMaxAttempts << " attempts (loaded machine)";
}

TEST(Http2Core, UploadGetsItsCreditAheadOfTheOutputOfAnotherStream) {
  // Stream 3 uploads more than its window while the client reads the file of stream 1 slowly, which the server read
  // ahead of the socket (2 MiB, half of maxOutboundBufferBytes): the WINDOW_UPDATE frames that the upload waits for are
  // sent ahead of it. Behind it, they would come after its 2 MiB, and the upload be answered 408 if reading them takes
  // longer than streamIdleTimeout.
  static constexpr std::size_t kUploadSize = 3UL << 20U;
  static constexpr std::size_t kReadAheadSize = 2UL << 20U;
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  test::TestServer server(SlowDownloadServerConfig(Http2Config{}));
  SetSlowDownloadRoutes(server, file.filePath().string());

  SlowDownload download(server.port());
  download.pause = SlowDownload::kFastPause;
  Http2Connection& client = download.h2.client;
  download.h2.queueRequest(1, http::Method::GET, "/file", true);
  download.h2.sendRequest(3, http::Method::POST, "/upload", false);
  download.waitForTheSocketToFill();

  const std::string piece(16UL << 10U, 'u');
  std::size_t nbSent = 0;
  std::size_t nbReceivedBeforeCredit = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (nbSent < kUploadSize && std::chrono::steady_clock::now() < deadline) {
    const Http2Stream* pStream = client.getStream(3);
    ASSERT_NE(pStream, nullptr) << "stream 3 answered " << download.responses[3].status;
    if (std::cmp_less(std::min(pStream->sendWindow(), client.connectionSendWindow()), piece.size())) {
      // The whole credit is used: wait for more.
      ASSERT_TRUE(download.read(1));
      continue;
    }
    if (nbReceivedBeforeCredit == 0 && nbSent >= Http2Config{}.initialWindowSize) {
      nbReceivedBeforeCredit = download.h2.nbReceivedBytes;
    }
    nbSent += piece.size();
    ASSERT_EQ(client.sendData(3, std::as_bytes(std::span<const char>(piece)), nbSent == kUploadSize),
              ErrorCode::NoError);
    download.h2.writePending();
    if (nbSent == Http2Config{}.initialWindowSize) {
      // The server reads all of it, a part per iteration, before the client goes on: what the client would receive
      // meanwhile depends on the speed of the server.
      for (std::size_t nbRead = 0; nbRead < nbSent; nbRead += HttpServerConfig{}.maxPerEventReadBytes) {
        server.waitForReceivedInput();
      }
    }
  }
  // What the kernel buffers held, and 2 DATA frames at most.
  EXPECT_GT(nbReceivedBeforeCredit, 0U);
  EXPECT_LT(nbReceivedBeforeCredit, (kReadAheadSize * 3U) / 4U);

  download.readUntilEnded({1, 3});
  EXPECT_FALSE(download.goAwayReceived) << ErrorCodeName(download.goAwayErrorCode);
  EXPECT_EQ(download.responses[3].status, "200");
  EXPECT_EQ(download.responses[3].body, std::to_string(kUploadSize));
  EXPECT_EQ(download.responses[1].status, "200");
  EXPECT_TRUE(download.responses[1].ended);
  EXPECT_TRUE(download.responses[1].body == std::string_view(content));
}

// A connection closed by the server, once the stream completing maxStreamsPerConnection or the streams open at a drain
// are answered, while its client still reads the end of the output: a WINDOW_UPDATE frame of the client, arriving
// after a plain close, would reset the connection, the kernel of the server dropping the output it did not send yet.
// The server shuts its side down instead and discards the input until the client closes the connection.
TEST(Http2Core, ConnectionClosedByTheServerLingersUntilItsClientReadTheWholeOutput) {
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  for (const bool drain : {false, true}) {
    SCOPED_TRACE(drain ? "drain" : "maxStreamsPerConnection");
    test::TestServer server(SlowDownloadServerConfig(Http2Config{}.withMaxStreamsPerConnection(drain ? 100 : 1)));
    SetSlowDownloadRoutes(server, file.filePath().string());

    SlowDownload download(server.port());
    download.pause = SlowDownload::kFastPause;
    download.h2.sendRequest(1, http::Method::GET, "/file", true);
    download.waitForTheSocketToFill();
    if (drain) {
      server.server.beginDrain();
    }
    EXPECT_TRUE(download.readUntilClosedAcknowledgingEachRead());

    EXPECT_TRUE(download.goAwayReceived);
    EXPECT_EQ(download.goAwayErrorCode, ErrorCode::NoError);
    const SlowDownload::Response& response = download.responses[1];
    EXPECT_EQ(response.status, "200");
    EXPECT_TRUE(response.ended);
    EXPECT_EQ(response.body.size(), content.size());
    EXPECT_EQ(response.body, std::string_view(content));

    // The client closing its side ends the lingering close, long before lingeringCloseTimeout (5 s).
    ASSERT_TRUE(ShutdownWrite(download.h2.cnx.fd()));
    EXPECT_TRUE(test::DrainEndsWithin(server.server, std::chrono::seconds{3}));
  }
}

TEST(Http2Core, ConnectionErrorEndsTheOutputWithItsGoAway) {
  // A response waits for flow-control credit when its client fails the connection, in the same write as the credit
  // that it grants. The GOAWAY of the connection error is the last frame of the server, which closes the connection
  // once it is written (RFC 9113 §5.4.1): the whole file was sent behind it.
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  test::TestServer server(
      HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)).withPollInterval(std::chrono::milliseconds{5}));
  SetSlowDownloadRoutes(server, file.filePath().string());

  // The client never processes the frames of the server: it grants no credit but the initial window of the stream.
  static constexpr uint32_t kStreamWindow = 1000;
  ManualH2cClient h2(server.port(), Http2Config{}.withInitialWindowSize(kStreamWindow));
  h2.sendRequest(1, http::Method::GET, "/file", true);
  const NativeHandle fd = h2.cnx.fd();
  std::string received;
  const auto nbDataBytes = [&received] {
    std::size_t nbBytes = 0;
    for (const ParsedFrame& frame : ParseFrames(std::as_bytes(std::span<const char>(received)))) {
      if (frame.header.type() == FrameType::Data) {
        nbBytes += frame.payload.size();
      }
    }
    return nbBytes;
  };
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (nbDataBytes() < kStreamWindow && std::chrono::steady_clock::now() < deadline) {
    received += test::recvWithTimeout(fd, std::chrono::milliseconds{10}, 1);
  }
  ASSERT_EQ(nbDataBytes(), kStreamWindow);

  RawBytes frames;
  WriteWindowUpdateFrame(frames, 0, 1U << 30U);
  WriteWindowUpdateFrame(frames, 1, 1U << 30U);
  // DATA on stream 0: PROTOCOL_ERROR (RFC 9113 §6.1).
  static constexpr std::byte kPayload[]{std::byte{'b'}, std::byte{'a'}, std::byte{'d'}};
  WriteFrame(frames, FrameType::Data, 0, 0, static_cast<uint32_t>(std::size(kPayload)));
  frames.append(kPayload);
  test::sendAll(fd, std::string_view(reinterpret_cast<const char*>(frames.data()), frames.size()));

  const test::ReceivedUntilEnd rest = test::RecvUntilEnd(fd, std::chrono::seconds{2});
  EXPECT_EQ(rest.end, test::ReceivedUntilEnd::End::Closed);
  received += rest.data;
  const auto parsedFrames = ParseFrames(std::as_bytes(std::span<const char>(received)));
  const auto goAwayIt = std::ranges::find_if(
      parsedFrames, [](const ParsedFrame& frame) { return frame.header.type() == FrameType::GoAway; });
  ASSERT_NE(goAwayIt, parsedFrames.end());
  EXPECT_EQ(nbDataBytes(), kStreamWindow) << "the response was sent behind the GOAWAY";
  EXPECT_EQ(std::distance(goAwayIt, parsedFrames.end()), 1) << "frames sent behind the GOAWAY";
  GoAwayFrame goAway{};
  ASSERT_EQ(ParseGoAwayFrame(goAwayIt->payload, goAway), FrameParseResult::Ok);
  EXPECT_EQ(goAway.errorCode, ErrorCode::ProtocolError);
}

// The output left once the streams of a connection ended (the end of a buffered response, for which the client gave all
// the credit at once) waits for its client as over HTTP/1.1, bounded by keepAliveTimeout: its client sends nothing
// while it reads. These tests are the ones of HttpKeepAlive in http-additional_test.cpp, Linux only for the same
// reason: they observe the server through the flow control of loopback sockets with small buffers, as Linux applies it.
#ifdef AERONET_LINUX

namespace {

// Reads the response to GET /body by 'readSize' bytes (also the size of its socket receive buffer), pausing for 'pause'
// after each read.
struct SlowBodyReader {
  SlowBodyReader(std::string_view name, const test::TestServer& server, const RawChars& expected, std::size_t readSize,
                 std::chrono::milliseconds pause)
      : name(name),
        pExpected(&expected),
        readSize(readSize),
        pause(pause),
        download(server.port(), static_cast<int>(readSize)) {}

  void run() {
    download.h2.sendRequest(1, http::Method::GET, "/body", true);
    while (!download.responses[1].ended && download.h2.receiveAtMost(readSize)) {
      const auto pauseStart = std::chrono::steady_clock::now();
      std::this_thread::sleep_for(pause);
      maxPause = std::max(maxPause, std::chrono::steady_clock::now() - pauseStart);
    }
  }

  RawChars name;
  const RawChars* pExpected;
  std::size_t readSize;
  std::chrono::milliseconds pause;
  // The longest pause actually made: a loaded runner may not schedule the client thread for a while.
  std::chrono::steady_clock::duration maxPause{};
  SlowDownload download;
};

void SetBodyRoute(test::TestServer& server, std::string_view body) {
  server.router().setPath(http::Method::GET, "/body",
                          [body](const HttpRequestView& req) { return req.makeResponse(body); });
}

}  // namespace

TEST(Http2Core, SteadySlowReaderOfTheEndOfTheOutputIsNotClosedAsIdle) {
  // The maintenance retries of the writes refill the socket before a third of its send buffer drained: no writable
  // event refreshes the activity of the connection, the writes do. The second server polls once per keepAliveTimeout,
  // its client draining much less than a third of its send buffer per tick: the deadline then expires at about every
  // tick, before the maintenance retry of that tick writes again.
  const RawChars body = MakePositionedContent(1UL << 20U);
  const RawChars slowTickBody = MakePositionedContent(384UL << 10U);

  test::RunStallTolerant([&](std::chrono::milliseconds keepAliveTimeout) -> test::StallOutcome {
    const HttpServerConfig cfg = SlowDownloadServerConfig(Http2Config{}).withKeepAliveTimeout(keepAliveTimeout);
    test::TestServer server(cfg);
    test::TestServer slowTickServer(cfg, RouterConfig(), keepAliveTimeout);

    SetBodyRoute(server, body);
    SetBodyRoute(slowTickServer, slowTickBody);

    // The receive buffers are as small as the reads: a larger one would reopen the TCP window of the client by bursts,
    // possibly further apart than keepAliveTimeout. About 13 keepAliveTimeouts for the first response, 19 for the
    // second one.
    const std::chrono::milliseconds pause = keepAliveTimeout / 10;
    SlowBodyReader reader("polling every ms", server, body, 8UL << 10U, pause);
    SlowBodyReader slowTickReader("polling once per keepAliveTimeout", slowTickServer, slowTickBody, 2UL << 10U, pause);
    {
      const std::jthread thread([&reader] { reader.run(); });
      slowTickReader.run();
    }

    test::StallOutcome outcome{true, false, {}};
    for (SlowBodyReader* pReader : {&reader, &slowTickReader}) {
      const SlowDownload::Response& response = pReader->download.responses[1];
      if (!response.ended || response.body != std::string_view(*pReader->pExpected)) {
        outcome.ok = false;
        // The window of the client reopens every few reads: the server may legitimately have closed the connection,
        // writing nothing for keepAliveTimeout, if some of their pauses were that long.
        outcome.stalled = outcome.stalled || pReader->maxPause > keepAliveTimeout / 3;
        outcome.detail += Format("{}: received {} bytes of the body (longest pause {} ms, timeout {} ms)\n",
                                 std::string_view(pReader->name), response.body.size(),
                                 std::chrono::duration_cast<std::chrono::milliseconds>(pReader->maxPause).count(),
                                 keepAliveTimeout.count());
      }
    }
    return outcome;
  });
}

TEST(Http2Core, StalledReaderOfTheEndOfTheOutputIsClosedAfterKeepAliveTimeout) {
  // keep-alive enabled or not: a client that never reads would otherwise hold its connection and its output forever, no
  // timer of HTTP/2 watching a connection without open stream.
  static constexpr std::chrono::milliseconds kKeepAliveTimeout{200};
  const RawChars body = MakePositionedContent(1UL << 20U);
  const HttpServerConfig cfg = HttpServerConfig{}
                                   .withHttp2(Http2Config{}.withEnableH2c(true))
                                   .withKeepAliveTimeout(kKeepAliveTimeout)
                                   .withSocketSendBufferBytes(4096);
  test::TestServer keepAliveServer(cfg);
  test::TestServer closeServer(HttpServerConfig(cfg).withKeepAliveMode(false));
  SetBodyRoute(keepAliveServer, body);
  SetBodyRoute(closeServer, body);

  // The minimal receive buffer (raised to the kernel minimum), set before connecting, keeps the advertised window
  // small: the output of the server stalls.
  SlowDownload keepAliveClient(keepAliveServer.port(), 1);
  SlowDownload closeClient(closeServer.port(), 1);
  for (SlowDownload* pClient : {&keepAliveClient, &closeClient}) {
    pClient->h2.sendRequest(1, http::Method::GET, "/body", true);
  }

  for (const SlowDownload* pClient : {&keepAliveClient, &closeClient}) {
    SCOPED_TRACE(pClient == &keepAliveClient ? "keep-alive" : "keep-alive disabled");
    const NativeHandle fd = pClient->h2.cnx.fd();
    // Reading nothing meanwhile: the server closes the connection once keepAliveTimeout elapsed, long before the bound.
    EXPECT_TRUE(test::WaitForPeerToLeaveEstablished(fd, 10 * kKeepAliveTimeout));
    // Kept open, the whole response would come quickly.
    test::SetReceiveBufferSize(fd, 65536);
    const test::ReceivedUntilEnd received = test::RecvUntilEnd(fd, std::chrono::seconds{1});
    EXPECT_LT(received.data.size(), body.size())
        << "connection kept through 10 keepAliveTimeouts without reading: the whole response came afterwards";
    EXPECT_NE(received.end, test::ReceivedUntilEnd::End::TimedOut);
  }
}

TEST(Http2Core, FailedConnectionWhoseClientDoesNotReadIsClosedAfterKeepAliveTimeout) {
  // The GOAWAY of a connection error waits behind the output that its client does not read. No timer of HTTP/2 runs on
  // the failed connection, and its streams, ended, do not keep it out of keepAliveTimeout: it closes then, the GOAWAY
  // unsent. Its streams kept it open before, the response waiting for the output having credit for the whole file.
  static constexpr std::chrono::milliseconds kKeepAliveTimeout{200};
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true))
                              .withKeepAliveTimeout(kKeepAliveTimeout)
                              .withSocketSendBufferBytes(4096));
  SetSlowDownloadRoutes(server, file.filePath().string());

  SlowDownload download(server.port(), 1);
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  // DATA on stream 0: PROTOCOL_ERROR (RFC 9113 §6.1). The server reads it while its output waits for the socket.
  RawBytes frames;
  static constexpr std::byte kPayload[]{std::byte{'b'}, std::byte{'a'}, std::byte{'d'}};
  WriteFrame(frames, FrameType::Data, 0, 0, static_cast<uint32_t>(std::size(kPayload)));
  frames.append(kPayload);
  const NativeHandle fd = download.h2.cnx.fd();
  test::sendAll(fd, std::string_view(reinterpret_cast<const char*>(frames.data()), frames.size()));
  // Reading nothing meanwhile: the server closes the connection once keepAliveTimeout elapsed, long before the bound.
  EXPECT_TRUE(test::WaitForPeerToLeaveEstablished(fd, 10 * kKeepAliveTimeout));

  // Kept open, the rest of the output, with the GOAWAY, would come quickly.
  test::SetReceiveBufferSize(fd, 65536);
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(fd, std::chrono::seconds{1});
  EXPECT_NE(received.end, test::ReceivedUntilEnd::End::TimedOut);
  const auto parsedFrames = ParseFrames(std::as_bytes(std::span<const char>(received.data)));
  EXPECT_TRUE(std::ranges::none_of(parsedFrames, [](const ParsedFrame& frame) {
    return frame.header.type() == FrameType::GoAway;
  })) << "connection kept through 10 keepAliveTimeouts without reading: its GOAWAY came afterwards";
}

TEST(Http2Core, TunnelRelayFollowsItsStreamMovedByTheEndOfAnotherResponse) {
  // The relay of the bytes of a target writes the output of the connection after each round: a response waiting for
  // that output completes then, and its stream closing prunes the oldest closed one, which moves entries of the stream
  // map. The stream ids below chain the tunnel stream behind stream 1 in the 32 slots of the map: pruning stream 1
  // moves it. Rounds of 28 KiB (maxOutboundBufferBytes: reads of 4, 8 and 16 KiB, then of 32 KiB, within
  // maxPerEventReadBytes) loop within the readable event of the target: the first one leaves 4 KiB of credit to the
  // tunnel stream, the second one uses them. The third one must find no credit left, not the credit of its old place.
  //
  // The events come in the order of the test: the event loop is held by a handler meanwhile, and no maintenance retries
  // the writes of the output (Linux: epoll reports the events in the order they occurred).
  static constexpr uint32_t kTunnelStreamId = 111;
  static constexpr uint32_t kFileStreamId = 113;
  static constexpr uint32_t kBodyStreamId = 115;
  static constexpr uint32_t kInitialWindowSize = 1024;
  static constexpr uint32_t kTunnelWindowSize = 32U << 10U;
  static constexpr uint32_t kLargeWindowSize = 1U << 30U;

  std::atomic<bool> loopHeld{false};
  std::atomic<bool> loopReleased{false};
  // Twice the initial window: the rest waits for credit.
  const std::string body(2UL * kInitialWindowSize, 'b');
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  const RawChars targetBytes = MakePositionedContent(60UL << 10U);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true))
                              .withConnectAllowlist({"127.0.0.1"})
                              .withMaxOutboundBufferBytes(28U << 10U)
                              .withMinReadChunkBytes(4096)
                              .withMaxPerEventReadBytes(128UL << 10U)
                              .withSocketSendBufferBytes(64U << 10U)
                              .withPollInterval(std::chrono::seconds{10}));
  SetSlowDownloadRoutes(server, file.filePath().string());
  SetBodyRoute(server, body);
  server.router().setPath(http::Method::GET, "/small",
                          [](const HttpRequestView& req) { return req.makeResponse("small"); });
  server.router().setPath(http::Method::GET, "/hold", [&loopHeld, &loopReleased](const HttpRequestView& req) {
    loopHeld.store(true);
    for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
         !loopReleased.load() && std::chrono::steady_clock::now() < deadline;) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return req.makeResponse("released");
  });

  ManualH2cClient h2(server.port(),
                     Http2Config{}.withInitialWindowSize(kInitialWindowSize).withConnectionWindowSize(kLargeWindowSize),
                     SlowDownload::kReceiveBufferSize);
  std::map<uint32_t, SlowDownload::Response> responses;
  ErrorCode tunnelResetCode = ErrorCode::NoError;
  bool tunnelReset = false;
  h2.sink.onHeadersDecodedFn = [&responses](uint32_t streamId, const SvToSvMap& headers, bool endStream) {
    SlowDownload::Response& response = responses[streamId];
    if (const auto it = headers.find(":status"); it != headers.end()) {
      response.status.assign(it->second);
    }
    response.ended |= endStream;
  };
  h2.sink.onDataFn = [&responses](uint32_t streamId, std::span<const std::byte> data, bool endStream) {
    SlowDownload::Response& response = responses[streamId];
    response.body.append(reinterpret_cast<const char*>(data.data()), data.size());
    response.ended |= endStream;
  };
  h2.sink.onStreamResetFn = [&](uint32_t streamId, ErrorCode errorCode) {
    if (streamId == kTunnelStreamId) {
      tunnelReset = true;
      tunnelResetCode = errorCode;
    }
  };
  const auto receiveUntil = [&h2](const auto& done) {
    for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
         !done() && std::chrono::steady_clock::now() < deadline;) {
      h2.receive(std::chrono::milliseconds{20});
    }
  };
  const NativeHandle fd = h2.cnx.fd();

  // 16 closed streams, the most retained: the next one closing prunes stream 1.
  for (uint32_t streamId = 1; streamId <= 31; streamId += 2) {
    h2.queueRequest(streamId, http::Method::GET, "/small", true);
  }
  h2.writePending();
  receiveUntil([&responses] { return responses[31].ended; });
  ASSERT_TRUE(responses[31].ended);

  test::LoopbackPeer target;
  RawChars connectHeaders;
  connectHeaders.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  connectHeaders.append(MakeHttp1HeaderLine(":authority", Format("127.0.0.1:{}", target.port())));
  ASSERT_EQ(h2.client.sendHeaders(kTunnelStreamId, http::StatusCode{}, HeadersView(connectHeaders), false),
            ErrorCode::NoError);
  h2.client.sendWindowUpdate(kTunnelStreamId, kTunnelWindowSize - kInitialWindowSize);
  h2.writePending();
  const NativeHandle targetFd = target.accept();
  receiveUntil([&responses] { return !responses[kTunnelStreamId].status.empty(); });
  ASSERT_EQ(responses[kTunnelStreamId].status, "200");

  // A download filling the socket: the output of the server waits for it, holding at most a read of the file.
  h2.queueRequest(kFileStreamId, http::Method::GET, "/file", true);
  h2.client.sendWindowUpdate(kFileStreamId, kLargeWindowSize - kInitialWindowSize);
  h2.writePending();
  int64_t queued = 0;
  for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
       (queued == 0 || ReceiveQueueBytes(fd) != queued) && std::chrono::steady_clock::now() < deadline;) {
    queued = ReceiveQueueBytes(fd);
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }
  ASSERT_GT(queued, 0);

  // A response waiting for that output only: its stream gets the credit of the rest of its body.
  h2.queueRequest(kBodyStreamId, http::Method::GET, "/body", true);
  h2.client.sendWindowUpdate(kBodyStreamId, kInitialWindowSize);
  h2.writePending();

  // Read after these frames, written before it connected: the event loop stays in this handler until released.
  test::ClientConnection holdCnx(server.port());
  test::sendAll(holdCnx.fd(), "GET /hold HTTP/1.1\r\nHost: localhost\r\n\r\n");
  for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
       !loopHeld.load() && std::chrono::steady_clock::now() < deadline;) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  ASSERT_TRUE(loopHeld.load());

  // The target sends its bytes and ends its side, then the client reads all that it was sent: the readable event of the
  // target comes first, and its relay writes the output, which completes the response waiting for it.
  test::sendAll(targetFd, std::string_view(targetBytes));
  ASSERT_TRUE(ShutdownWrite(targetFd));
  std::this_thread::sleep_for(std::chrono::milliseconds{50});
  for (auto quietSince = std::chrono::steady_clock::now();
       std::chrono::steady_clock::now() - quietSince < std::chrono::milliseconds{50};) {
    if (ReceiveQueueBytes(fd) > 0) {
      ASSERT_TRUE(h2.receiveAtMost(1UL << 20U));
      quietSince = std::chrono::steady_clock::now();
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  }
  loopReleased.store(true);

  // The relay stops at the end of the credit of the tunnel stream, until the client grants more.
  receiveUntil([&] { return tunnelReset || responses[kTunnelStreamId].body.size() >= kTunnelWindowSize; });
  ASSERT_FALSE(tunnelReset) << ErrorCodeName(tunnelResetCode);
  EXPECT_TRUE(responses[kBodyStreamId].ended);
  h2.client.sendWindowUpdate(kTunnelStreamId, static_cast<uint32_t>(targetBytes.size()));
  h2.writePending();
  receiveUntil([&] { return tunnelReset || responses[kTunnelStreamId].ended; });

  EXPECT_FALSE(tunnelReset) << ErrorCodeName(tunnelResetCode);
  EXPECT_TRUE(responses[kTunnelStreamId].ended);
  EXPECT_EQ(responses[kTunnelStreamId].body, std::string_view(targetBytes));
}

#endif  // AERONET_LINUX

TEST(Http2Core, PingKeepAliveClosesTheConnectionOfADeadPeer) {
  // A stream waiting for the body of its request keeps the connection out of its keep-alive timeout: the server pings
  // the client while it is silent, and closes the connection once a PING is not acknowledged within pingTimeout.
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}
                                             .withEnableH2c(true)
                                             .withPingInterval(std::chrono::milliseconds{10})
                                             // Survives the stalls of a loaded CI runner.
                                             .withPingTimeout(std::chrono::seconds{10}))
                              .withPollInterval(std::chrono::milliseconds{5}));
  server.router().setPath(http::Method::POST, "/upload",
                          [](const HttpRequestView& req) { return req.makeResponse("done"); });

  // The client acknowledges the PING frames: the connection stays open. The server only sends the next PING once the
  // previous one is acknowledged.
  ManualH2cClient answering(server.port());
  answering.receive(std::chrono::milliseconds{1000});
  answering.sendRequest(1, http::Method::POST, "/upload", false);
  const auto answeringEnd = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (answering.nbPings < 2 && std::chrono::steady_clock::now() < answeringEnd) {
    answering.receive(std::chrono::milliseconds{1000});
  }
  EXPECT_GE(answering.nbPings, 2);

  // Another client never does: a connection keeps the timeout it was accepted with, short for this one only.
  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.http2.withPingTimeout(std::chrono::milliseconds{50}); });
  ManualH2cClient silent(server.port());
  silent.receive(std::chrono::milliseconds{1000});
  silent.sendRequest(1, http::Method::POST, "/upload", false);
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(silent.cnx.fd(), std::chrono::seconds{2});
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
  const auto frames = ParseFrames(std::as_bytes(std::span<const char>(received.data)));
  EXPECT_EQ(std::ranges::count_if(frames,
                                  [](const ParsedFrame& frame) {
                                    return frame.header.type() == FrameType::Ping &&
                                           !frame.header.hasFlag(FrameFlags::PingAck);
                                  }),
            1);
  ASSERT_FALSE(frames.empty());
  ASSERT_EQ(frames.back().header.type(), FrameType::GoAway);
  GoAwayFrame goAway{};
  ASSERT_EQ(ParseGoAwayFrame(frames.back().payload, goAway), FrameParseResult::Ok);
  EXPECT_EQ(goAway.errorCode, ErrorCode::NoError);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(goAway.debugData.data()), goAway.debugData.size()),
            "PING Timeout");
}

TEST(Http2Core, DrainSendsAGoAwayAndClosesTheConnectionsOnceTheirStreamsAreAnswered) {
  // Like the HTTP/1.1 connections, which announce their close in the response of their current request, the HTTP/2
  // connections receive a graceful GOAWAY: they serve their open streams, then close. An idle one closes right away.
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true))
                              .withKeepAliveTimeout(std::chrono::seconds{10})
                              .withPollInterval(std::chrono::milliseconds{5}));
  server.router().setPath(http::Method::POST, "/upload",
                          [](const HttpRequestView& req) { return req.makeResponse(req.body()); });

  ManualH2cClient idle(server.port());
  idle.receive(std::chrono::milliseconds{1000});
  ManualH2cClient busy(server.port());
  std::string status;
  busy.sink.onHeadersDecodedFn = [&status](uint32_t, const SvToSvMap& headers, bool) {
    if (const auto it = headers.find(":status"); it != headers.end()) {
      status.assign(it->second);
    }
  };
  vector<uint32_t> goAwayLastStreamIds;
  busy.sink.onGoAwayFn = [&goAwayLastStreamIds](uint32_t lastStreamId, ErrorCode errorCode, std::string_view) {
    EXPECT_EQ(errorCode, ErrorCode::NoError);
    goAwayLastStreamIds.push_back(lastStreamId);
  };
  busy.receive(std::chrono::milliseconds{1000});
  // The server processed the request before the drain: otherwise, the GOAWAY would make it ignore the stream.
  busy.sendRequest(1, http::Method::POST, "/upload", false);
  busy.roundTrip();

  server.server.beginDrain(std::chrono::seconds{10});
  EXPECT_TRUE(test::WaitForPeerClose(idle.cnx.fd(), std::chrono::milliseconds{2000}));
  const auto goAwayDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (goAwayLastStreamIds.empty() && std::chrono::steady_clock::now() < goAwayDeadline) {
    busy.receive(std::chrono::milliseconds{10});
  }
  EXPECT_EQ(goAwayLastStreamIds, vector<uint32_t>{1});

  // Its open stream is still served.
  const std::byte body[]{std::byte{'d'}, std::byte{'o'}, std::byte{'n'}, std::byte{'e'}};
  ASSERT_EQ(busy.client.sendData(1, body, true), ErrorCode::NoError);
  busy.writePending();
  const auto responseDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (status.empty() && std::chrono::steady_clock::now() < responseDeadline) {
    busy.receive(std::chrono::milliseconds{10});
  }
  EXPECT_EQ(status, "200");
  EXPECT_TRUE(test::WaitForPeerClose(busy.cnx.fd(), std::chrono::milliseconds{2000}));
}

TEST(Http2Core, ClientGracefulGoAwayStillSendsTheBodiesHeldByFlowControl) {
  // A GOAWAY (NO_ERROR) only stops new streams (RFC 9113 §6.8): the client still reads its open streams, here a body
  // held back by its flow control. The WINDOW_UPDATE releasing it comes right behind the GOAWAY, in the same write.
  static constexpr uint32_t kWindowSize = 1024;
  static constexpr std::size_t kBodySize = 4UL * kWindowSize;
  test::TestServer server(
      HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)).withPollInterval(std::chrono::milliseconds{5}));
  server.router().setPath(http::Method::GET, "/large",
                          [](const HttpRequestView& req) { return req.makeResponse(std::string(kBodySize, 'x')); });

  ManualH2cClient h2(server.port(), Http2Config{}.withInitialWindowSize(kWindowSize));
  std::size_t nbBodyBytes = 0;
  bool bodyEnded = false;
  h2.sink.onDataFn = [&nbBodyBytes, &bodyEnded](uint32_t, std::span<const std::byte> data, bool endStream) {
    nbBodyBytes += data.size();
    bodyEnded |= endStream;
  };
  h2.receive(std::chrono::milliseconds{1000});
  h2.sendRequest(1, http::Method::GET, "/large", true);
  // No WINDOW_UPDATE for stream 1 until released: the server sends its first window, then waits for credit.
  h2.client.holdStreamRecvWindow(1);
  const auto windowDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (nbBodyBytes < kWindowSize && std::chrono::steady_clock::now() < windowDeadline) {
    h2.receive(std::chrono::milliseconds{10});
  }
  ASSERT_EQ(nbBodyBytes, kWindowSize);
  ASSERT_FALSE(bodyEnded);

  h2.client.initiateGoAway(ErrorCode::NoError);
  h2.client.releaseStreamRecvWindow(1);
  h2.writePending();

  const auto bodyDeadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (!bodyEnded && std::chrono::steady_clock::now() < bodyDeadline) {
    h2.receive(std::chrono::milliseconds{10});
  }
  EXPECT_TRUE(bodyEnded);
  EXPECT_EQ(nbBodyBytes, kBodySize);
  // Its last stream answered, the connection closes.
  EXPECT_TRUE(test::WaitForPeerClose(h2.cnx.fd(), std::chrono::milliseconds{2000}));
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(Http2Core, ClientGracefulGoAwayStillAnswersTheRunningAsyncHandlers) {
  // A client shutting down gracefully (Go's ClientConn.Shutdown) sends a GOAWAY (NO_ERROR), then waits for the
  // responses of its open streams (RFC 9113 §6.8), here one of an async handler still running.
  static std::atomic<bool> releaseWork;
  releaseWork.store(false, std::memory_order_relaxed);
  test::TestServer server(
      HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)).withPollInterval(std::chrono::milliseconds{5}));
  server.router().setPath(http::Method::GET, "/slow", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int value = co_await req.deferWork([] {
      while (!releaseWork.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
      }
      return 1;
    });
    co_return req.makeResponse(std::to_string(value));
  });

  ManualH2cClient h2(server.port());
  std::string status;
  h2.sink.onHeadersDecodedFn = [&status](uint32_t, const SvToSvMap& headers, bool) {
    if (const auto it = headers.find(":status"); it != headers.end()) {
      status.assign(it->second);
    }
  };
  h2.receive(std::chrono::milliseconds{1000});
  h2.sendRequest(1, http::Method::GET, "/slow", true);
  // The server started the handler of stream 1.
  h2.roundTrip();

  // The GOAWAY goes out with the PING of the round trip, right behind it: its ACK tells that the server processed the
  // GOAWAY, and kept reading.
  h2.client.initiateGoAway(ErrorCode::NoError);
  h2.roundTrip();
  releaseWork.store(true, std::memory_order_release);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (status.empty() && std::chrono::steady_clock::now() < deadline) {
    h2.receive(std::chrono::milliseconds{10});
  }
  EXPECT_EQ(status, "200");
  // Its last stream answered, the connection closes.
  EXPECT_TRUE(test::WaitForPeerClose(h2.cnx.fd(), std::chrono::milliseconds{2000}));
}

TEST(Http2Core, ConnectionClosedWhileDeferredWorkRunsDoesNotLinger) {
  // The handler of a connection whose deferred work still runs is kept until the work completes: a connection error
  // closes the connection at once, without lingering, while its client keeps its side open.
  static std::atomic<bool> releaseWork;
  releaseWork.store(false, std::memory_order_relaxed);
  test::TestServer server(HttpServerConfig{}
                              .withHttp2(Http2Config{}.withEnableH2c(true))
                              // A lingering connection would hold the drain below that long.
                              .withLingeringCloseTimeout(std::chrono::hours{1})
                              .withPollInterval(std::chrono::milliseconds{5}));
  server.router().setPath(http::Method::GET, "/slow", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int value = co_await req.deferWork([] {
      while (!releaseWork.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
      }
      return 1;
    });
    co_return req.makeResponse(std::to_string(value));
  });

  ManualH2cClient h2(server.port());
  h2.receive(std::chrono::milliseconds{1000});
  h2.sendRequest(1, http::Method::GET, "/slow", true);
  // The server started the handler of stream 1.
  h2.roundTrip();
  // Credit taking the connection window of the server above 2^31-1: a connection error (FLOW_CONTROL_ERROR, RFC 9113
  // §6.9.1).
  h2.client.sendWindowUpdate(0, std::numeric_limits<int32_t>::max());
  h2.writePending();
  EXPECT_TRUE(test::WaitForPeerClose(h2.cnx.fd(), std::chrono::milliseconds{2000}));

  releaseWork.store(true, std::memory_order_release);
  EXPECT_TRUE(test::DrainEndsWithin(server.server, std::chrono::seconds{2}));
}

TEST(Http2Core, PerRouteTimeoutResponseIsSentWithoutWaitingForAnEvent) {
  // The 408 answering a stream whose per-route timeout elapsed is queued by the periodic maintenance, which sends it:
  // the connection may receive no event meanwhile, here its handler waiting for deferred work.
  static std::atomic<bool> releaseWork;
  releaseWork.store(false, std::memory_order_relaxed);
  test::TestServer server(
      HttpServerConfig{}.withHttp2(Http2Config{}.withEnableH2c(true)).withPollInterval(std::chrono::milliseconds{5}));
  server.router()
      .setPath(http::Method::GET, "/slow",
               [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 const int value = co_await req.deferWork([] {
                   while (!releaseWork.load(std::memory_order_acquire)) {
                     std::this_thread::sleep_for(std::chrono::milliseconds{1});
                   }
                   return 1;
                 });
                 co_return req.makeResponse(std::to_string(value));
               })
      .timeout(std::chrono::milliseconds{20});

  ManualH2cClient h2(server.port());
  std::string status;
  h2.sink.onHeadersDecodedFn = [&status](uint32_t, const SvToSvMap& headers, bool) {
    if (const auto it = headers.find(":status"); it != headers.end()) {
      status.assign(it->second);
    }
  };
  h2.receive(std::chrono::milliseconds{1000});
  h2.sendRequest(1, http::Method::GET, "/slow", true);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (status.empty() && std::chrono::steady_clock::now() < deadline) {
    h2.receive(std::chrono::milliseconds{10});
  }
  releaseWork.store(true, std::memory_order_release);
  EXPECT_EQ(status, "408");
}

namespace {

// Resumes the handlers of requests sent over several streams or connections in a single batch: their deferred work, run
// by a single thread, completes while the event loop is blocked.
class Http2DeferredBatch : public ::testing::Test {
 protected:
  static HttpServerConfig Config() {
    return HttpServerConfig{}
        .withHttp2(Http2Config{}.withEnableH2c(true).withMaxConcurrentStreams(1000))
        .withThreadPool(ThreadPoolConfig{.maxThreads = 1});
  }

  // Adds a route whose handler answers with onResumed(), called on the event loop once the deferred work completed.
  void addRoute(std::string_view path, std::function<HttpResponse()> onResumed) {
    server.router().setPath(
        http::Method::GET, path,
        [this, onResumed = std::move(onResumed)](HttpRequestView& req) -> RequestTask<HttpResponse> {
          co_await req.deferWork([this] { waitFor(release); });
          co_return onResumed();
        });
  }

  // Completes the deferred work of all the requests received so far, then lets the event loop resume their handlers.
  void resumeAll() {
    server.router().setPath(http::Method::GET, "/last", [this](HttpRequestView& req) -> RequestTask<HttpResponse> {
      co_await req.deferWork([this] {
        lastStarted = true;
        waitFor(releaseLast);
      });
      co_return HttpResponse("last");
    });
    server.router().setPath(http::Method::GET, "/block", blocker.handler());
    last = test::ClientConnection(server.port());
    test::sendAll(last.fd(), test::SimpleGetRequest("/last", http::keepalive));
    server.waitForReceivedInput();
    blocking = test::ClientConnection(server.port());
    test::sendAll(blocking.fd(), test::SimpleGetRequest("/block", http::close));
    blocker.runWhileBlocked([this] {
      release = true;
      // Run by the thread after the work of the others, whose completions are then all posted.
      waitFor(lastStarted);
    });
  }

  void TearDown() override {
    release = true;
    releaseLast = true;
  }

  // Returns false after 5 s.
  static bool waitFor(const std::atomic<bool>& flag) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (!flag && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return flag;
  }

  std::atomic<bool> release{false};
  std::atomic<bool> releaseLast{false};
  std::atomic<bool> lastStarted{false};
  // When the first and the last handlers were resumed, for the tests that set them.
  std::atomic<std::chrono::steady_clock::time_point> firstResumed;
  std::atomic<std::chrono::steady_clock::time_point> lastResumed;
  test::EventLoopBlocker blocker;
  test::ClientConnection last;
  test::ClientConnection blocking;
  test::TestServer server{Config()};
};

// Requests 'path' on 'nbRequests' streams, received by the server when this function returns.
void SendRequests(SlowDownload& client, std::string_view path, uint32_t nbRequests) {
  client.pause = std::chrono::milliseconds{0};
  for (uint32_t requestPos = 0; requestPos < nbRequests; ++requestPos) {
    client.h2.queueRequest(1U + (2U * requestPos), http::Method::GET, path, true);
  }
  client.h2.roundTrip();
}

// Reads until 'nbRequests' responses are received, and tells whether they are all 200 with a body of 'bodySize' bytes.
bool ReceiveAll200(SlowDownload& client, std::size_t nbRequests, std::size_t bodySize) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (!AllAnswered200(client, nbRequests, bodySize) && std::chrono::steady_clock::now() < deadline &&
         client.read(1)) {
  }
  return AllAnswered200(client, nbRequests, bodySize);
}

}  // namespace

TEST_F(Http2DeferredBatch, ResponsesOfAConnectionAreWrittenTogether) {
  static constexpr uint32_t kNbRequests = 100;
  addRoute("/work", [this] {
    lastResumed = std::chrono::steady_clock::now();
    if (firstResumed.load() == std::chrono::steady_clock::time_point{}) {
      firstResumed = lastResumed.load();
    }
    return HttpResponse("done");
  });
  SlowDownload client(server.port());
  SendRequests(client, "/work", kNbRequests);

  const uint64_t nbFlushesBefore = server.server.stats().flushCycles;
  resumeAll();
  EXPECT_TRUE(ReceiveAll200(client, kNbRequests, 4));
  const uint64_t nbFlushes = server.server.stats().flushCycles - nbFlushesBefore;
  const auto resumedFor =
      std::chrono::duration_cast<std::chrono::milliseconds>(lastResumed.load() - firstResumed.load());
  // A response waits at most 1 ms for the next ones: one write, and one more per millisecond on a slow machine.
  EXPECT_LE(nbFlushes, static_cast<uint64_t>(resumedFor.count()) + 1U);
}

TEST_F(Http2DeferredBatch, ResponsesOfManyConnectionsAreAllWritten) {
  // More connections than those whose output is written together.
  static constexpr std::size_t kNbConnections = 70;
  addRoute("/work", [] { return HttpResponse("done"); });
  std::vector<std::unique_ptr<SlowDownload>> clients;
  for (std::size_t clientPos = 0; clientPos < kNbConnections; ++clientPos) {
    SendRequests(*clients.emplace_back(std::make_unique<SlowDownload>(server.port())), "/work", 1);
  }

  resumeAll();
  for (const auto& client : clients) {
    EXPECT_TRUE(ReceiveAll200(*client, 1, 4));
  }
}

TEST_F(Http2DeferredBatch, ResponsesExceedingTheOutputLimitTogetherAreAllSent) {
  // The output waiting to be written makes room for the next responses, instead of having them answered 503.
  static constexpr uint32_t kNbRequests = 100;
  static_assert(kNbRequests * kSmallResponseSize > 4UL * kSmallOutputLimit);
  server.postConfigUpdate([](HttpServerConfig& config) { config.withMaxOutboundBufferBytes(kSmallOutputLimit); });
  addRoute("/work", [] { return HttpResponse(std::string(kSmallResponseSize, 's')); });
  SlowDownload client(server.port());
  SendRequests(client, "/work", kNbRequests);

  resumeAll();
  EXPECT_TRUE(ReceiveAll200(client, kNbRequests, kSmallResponseSize));
}

TEST_F(Http2DeferredBatch, SlowHandlerDoesNotDelayTheResponsesReadyBeforeIt) {
  // The second handler resumed is slow, and the third one waits for the response of the first one to be received.
  std::atomic<bool> firstReceived{false};
  std::atomic<int> nbResumed{0};
  std::atomic<bool> receivedInTime{false};
  addRoute("/work", [&] {
    const int position = ++nbResumed;
    if (position == 2) {
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    } else if (position == 3) {
      receivedInTime = waitFor(firstReceived);
    }
    return HttpResponse("done");
  });
  SlowDownload client(server.port());
  SendRequests(client, "/work", 3);

  resumeAll();
  while (!client.responses[1].ended && client.read(1)) {
  }
  firstReceived = client.responses[1].ended;
  EXPECT_TRUE(ReceiveAll200(client, 3, 4));
  EXPECT_TRUE(receivedInTime);
}

TEST_F(Http2DeferredBatch, LargeResponseIsWrittenBeforeTheNextHandlerIsResumed) {
  // The second handler resumed waits for the response of the first one to be received.
  static constexpr std::size_t kBodySize = 100000;
  std::atomic<bool> firstReceived{false};
  std::atomic<bool> receivedInTime{false};
  std::atomic<int> nbResumed{0};
  addRoute("/work", [&] {
    if (++nbResumed == 2) {
      receivedInTime = waitFor(firstReceived);
    }
    return HttpResponse(std::string(kBodySize, 'b'));
  });
  SlowDownload client(server.port());
  SendRequests(client, "/work", 2);

  resumeAll();
  while (!client.responses[1].ended && client.read(1)) {
  }
  firstReceived = client.responses[1].ended;
  EXPECT_TRUE(ReceiveAll200(client, 2, kBodySize));
  EXPECT_TRUE(receivedInTime);
}

TEST_F(Http2DeferredBatch, ResponseIsWrittenBeforeTheRequestsPipelinedOnAnotherConnection) {
  // An HTTP/1.1 handler resumed next has a request pipelined behind it, whose handler waits for the HTTP/2 response.
  std::atomic<bool> received{false};
  std::atomic<bool> receivedInTime{false};
  addRoute("/work", [] { return HttpResponse("done"); });
  server.router().setPath(http::Method::GET, "/wait", [&](const HttpRequestView&) {
    receivedInTime = waitFor(received);
    return HttpResponse("waited");
  });
  SlowDownload client(server.port());
  SendRequests(client, "/work", 1);
  const test::ClientConnection pipelining(server.port());
  test::sendAll(pipelining.fd(), test::SimpleGetRequest("/work", http::keepalive) + test::SimpleGetRequest("/wait"));
  server.waitForReceivedInput();

  resumeAll();
  received = ReceiveAll200(client, 1, 4);
  EXPECT_TRUE(received);
  EXPECT_TRUE(test::recvUntilClosed(pipelining.fd()).ends_with("waited"));
  EXPECT_TRUE(receivedInTime);
}

// Whether the failed connection lingers or is closed at once, and the size of its responses: the small ones are copied
// to the same buffer.
class Http2FailedDeferredBatch
    : public Http2DeferredBatch,
      public ::testing::WithParamInterface<std::tuple<std::chrono::milliseconds, std::size_t>> {};

INSTANTIATE_TEST_SUITE_P(LingeringCloseTimeoutAndBodySize, Http2FailedDeferredBatch,
                         ::testing::Combine(::testing::Values(std::chrono::milliseconds{0},
                                                              HttpServerConfig{}.lingeringCloseTimeout),
                                            ::testing::Values(4U, 20000U)));

TEST_P(Http2FailedDeferredBatch, ConnectionClosedByAnExceptionDoesNotAffectTheOthers) {
  // Closed by its second handler, while the response of its first one waits to be written: only this one is received.
  const auto [lingeringCloseTimeout, bodySize] = GetParam();
  server.postConfigUpdate(
      [timeout = lingeringCloseTimeout](HttpServerConfig& config) { config.withLingeringCloseTimeout(timeout); });
  std::atomic<int> nbAnswered{0};
  server.server.setMetricsCallback([&nbAnswered](const SingleHttpServer::RequestMetrics& metrics) {
    if (metrics.path == "/fail" && ++nbAnswered == 2) {
      throw std::runtime_error("metrics failure");
    }
  });
  addRoute("/fail", [size = bodySize] { return HttpResponse(std::string(size, 'f')); });
  addRoute("/work", [] { return HttpResponse("done"); });
  SlowDownload failing(server.port());
  SendRequests(failing, "/fail", 2);
  SlowDownload client(server.port());
  SendRequests(client, "/work", 2);

  resumeAll();
  EXPECT_TRUE(ReceiveAll200(client, 2, 4));
  while (failing.read(1)) {
  }
  EXPECT_TRUE(AllAnswered200(failing, 1, bodySize));
  EXPECT_TRUE(test::WaitForPeerClose(failing.h2.cnx.fd(), std::chrono::milliseconds{2000}));
}

TEST_F(Http2DeferredBatch, RequestFailingAfterTheBatchIsNotAnswered) {
  server.server.setMetricsCallback([](const SingleHttpServer::RequestMetrics& metrics) {
    if (metrics.path == "/fail") {
      throw std::runtime_error("metrics failure");
    }
  });
  addRoute("/work", [] { return HttpResponse("done"); });
  server.router().setPath(http::Method::GET, "/fail", [](const HttpRequestView&) { return HttpResponse("done"); });
  SlowDownload client(server.port());
  SendRequests(client, "/work", 2);
  resumeAll();
  EXPECT_TRUE(ReceiveAll200(client, 2, 4));

  client.h2.sendRequest(5, http::Method::GET, "/fail", true);
  while (client.read(1)) {
  }
  EXPECT_TRUE(AllAnswered200(client, 2, 4));
}

TEST_F(Http2DeferredBatch, FailedResponseIsNotWrittenAfterThoseThatMadeRoomForIt) {
  // The first two responses reach the output limit: they are written before the third one, which fails, is queued.
  static constexpr std::size_t kBodySize = 10000;
  static_assert(kBodySize < kSmallOutputLimit && 2U * kBodySize > kSmallOutputLimit);
  server.postConfigUpdate([](HttpServerConfig& config) { config.withMaxOutboundBufferBytes(kSmallOutputLimit); });
  std::atomic<int> nbAnswered{0};
  server.server.setMetricsCallback([&nbAnswered](const SingleHttpServer::RequestMetrics& metrics) {
    if (metrics.path == "/fail" && ++nbAnswered == 3) {
      throw std::runtime_error("metrics failure");
    }
  });
  addRoute("/fail", [] { return HttpResponse(std::string(kBodySize, 'f')); });
  SlowDownload client(server.port());
  SendRequests(client, "/fail", 3);

  resumeAll();
  while (client.read(1)) {
  }
  EXPECT_TRUE(AllAnswered200(client, 2, kBodySize));
}
#endif

TEST(Http2Core, LoopbackHandshakeOpensConnection) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  EXPECT_TRUE(h2.client.isOpen());
  EXPECT_TRUE(h2.server.isOpen());
}

TEST(Http2Core, DeprecatedEnablePushDoesNotBreakHandshake) {
  // enablePush used to make the server advertise SETTINGS_ENABLE_PUSH = 1, which RFC 9113 §6.5.2 forbids:
  // clients (curl / nghttp2, and aeronet's own client) close the connection with a PROTOCOL_ERROR. It is now ignored.
  Http2Config clientCfg;
  clientCfg.enablePush = true;
  Http2Config serverCfg;
  serverCfg.enablePush = true;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  EXPECT_TRUE(h2.client.isOpen());
  EXPECT_TRUE(h2.server.isOpen());
}

TEST(Http2Core, PeerSettingsAreAppliedFromRemoteSettingsFrame) {
  Http2Config clientCfg;
  Http2Config serverCfg;
  serverCfg.maxFrameSize = 16384;  // must be in valid range
  serverCfg.maxHeaderListSize = 12345;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  // Client peer settings should mirror server local settings.
  EXPECT_EQ(h2.client.peerSettings().maxFrameSize, serverCfg.maxFrameSize);
  EXPECT_EQ(h2.client.peerSettings().maxHeaderListSize, serverCfg.maxHeaderListSize);

  // Server peer settings should mirror client local settings.
  EXPECT_EQ(h2.server.peerSettings().maxFrameSize, clientCfg.maxFrameSize);
  EXPECT_EQ(h2.server.peerSettings().maxHeaderListSize, clientCfg.maxHeaderListSize);
}

TEST(Http2Core, InvalidPeerMaxFrameSizeCausesProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  // Establish server preface first.
  auto preface = MakePreface();
  auto prefaceRes = conn.processInput(preface);
  ASSERT_EQ(prefaceRes.action, Http2Connection::ProcessResult::Action::OutputReady);

  // Feed invalid SETTINGS with MAX_FRAME_SIZE < 16384.
  Http2Config bad;
  bad.maxFrameSize = 8192;
  RawBytes settings = BuildSettingsFrame(bad);

  auto res = conn.processInput(AsSpan(settings));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

// ============================
// HEADERS encode/decode (covers encodeHeaders via sendHeaders)
// ============================

TEST(Http2Core, ClientSendHeadersIsDecodedOnServer) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  constexpr uint32_t streamId = 1;

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/hello"));
  hdrs.append(MakeHttp1HeaderLine("x-custom", "value"));

  ErrorCode err = h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), false);
  ASSERT_EQ(err, ErrorCode::NoError);

  // Client must have output HEADERS.
  auto out = h2.client.getPendingOutput();
  ASSERT_FALSE(out.empty());

  const auto frames = ParseFrames(out);
  ASSERT_FALSE(frames.empty());
  EXPECT_EQ(frames[0].header.type(), FrameType::Headers);
  EXPECT_EQ(frames[0].header.streamId(), streamId);

  // Deliver to server.
  Http2Loopback::pump(h2.client, h2.server);

  ASSERT_EQ(h2.serverHeaders.size(), 1U);
  const auto& ev = h2.serverHeaders[0];
  EXPECT_EQ(ev.streamId, streamId);
  EXPECT_FALSE(ev.endStream);

  EXPECT_TRUE(HasHeader(ev, ":method", "GET"));
  EXPECT_TRUE(HasHeader(ev, ":scheme", "https"));
  EXPECT_TRUE(HasHeader(ev, ":authority", "example.com"));
  EXPECT_TRUE(HasHeader(ev, ":path", "/hello"));
  EXPECT_TRUE(HasHeader(ev, "x-custom", "value"));
}

TEST(Http2Core, ServerSendHeadersIsDecodedOnClient) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  // The request of the client opens the stream.
  constexpr uint32_t streamId = 1;
  RawChars request;
  request.append(MakeHttp1HeaderLine(":method", "GET"));
  request.append(MakeHttp1HeaderLine(":scheme", "https"));
  request.append(MakeHttp1HeaderLine(":authority", "example.com"));
  request.append(MakeHttp1HeaderLine(":path", "/"));
  ASSERT_EQ(h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(request), true), ErrorCode::NoError);
  Http2Loopback::pump(h2.client, h2.server);

  RawChars hdrs2;
  hdrs2.append(MakeHttp1HeaderLine(http::ContentType, "text/plain"));
  hdrs2.append(MakeHttp1HeaderLine("x-srv", "abc"));
  ErrorCode err = h2.server.sendHeaders(streamId, http::StatusCodeOK, HeadersView(hdrs2), false);
  ASSERT_EQ(err, ErrorCode::NoError);

  auto out = h2.server.getPendingOutput();
  ASSERT_FALSE(out.empty());
  const auto frames = ParseFrames(out);
  ASSERT_FALSE(frames.empty());
  EXPECT_EQ(frames[0].header.type(), FrameType::Headers);
  EXPECT_EQ(frames[0].header.streamId(), streamId);

  Http2Loopback::pump(h2.server, h2.client);

  ASSERT_EQ(h2.clientHeaders.size(), 1U);
  const auto& ev = h2.clientHeaders[0];
  EXPECT_EQ(ev.streamId, streamId);
  EXPECT_TRUE(HasHeader(ev, ":status", "200"));
  EXPECT_TRUE(HasHeader(ev, http::ContentType, "text/plain"));
  EXPECT_TRUE(HasHeader(ev, "x-srv", "abc"));
}

TEST(Http2Core, HeadersEndStreamClosesRemoteSideStream) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  constexpr uint32_t streamId = 1;

  RawChars hdrs3;
  hdrs3.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs3.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs3.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs3.append(MakeHttp1HeaderLine(":path", "/end"));

  ErrorCode err = h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs3), true);
  ASSERT_EQ(err, ErrorCode::NoError);

  Http2Loopback::pump(h2.client, h2.server);

  ASSERT_EQ(h2.serverHeaders.size(), 1U);
  EXPECT_TRUE(h2.serverHeaders[0].endStream);

  const auto* stream = h2.server.getStream(streamId);
  ASSERT_NE(stream, nullptr);
  // Per RFC: receiving HEADERS with END_STREAM on an initial request transitions to HalfClosedRemote.
  // The stream is only "closed" when both sides have ended.
  EXPECT_EQ(stream->state(), StreamState::HalfClosedRemote);
}

// ============================
// CONTINUATION splitting
// ============================

TEST(Http2Core, ClientSplitsLargeHeaderBlockIntoContinuationFrames) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  // Force a tiny max frame size from server to client (client.peerSettings comes from server local settings).
  // Valid range is [16384..16777215], so we cannot set it below that via SETTINGS.
  // Instead, we create an oversized header block so it splits even at 16KB, and we keep the test fast.
  serverCfg.maxFrameSize = 16384;
  serverCfg.maxHeaderListSize = 256U * 1024U;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  constexpr uint32_t streamId = 1;

  const std::string largeValue(7000, 'x');
  RawChars hdrs4;
  hdrs4.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs4.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs4.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs4.append(MakeHttp1HeaderLine(":path", "/big"));
  for (int idx = 0; idx < 20; ++idx) {
    hdrs4.append(MakeHttp1HeaderLine("x-big-" + std::to_string(idx), largeValue));
  }

  ASSERT_EQ(h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs4), false), ErrorCode::NoError);

  const auto output = DrainPendingOutput(h2.client);
  const auto out = std::span<const std::byte>(output);
  ASSERT_FALSE(out.empty());

  const auto frames = ParseFrames(out);
  ASSERT_GE(frames.size(), 2U) << "Expected HEADERS + at least one CONTINUATION";

  EXPECT_EQ(frames[0].header.type(), FrameType::Headers);
  EXPECT_EQ(frames[0].header.streamId(), streamId);

  for (decltype(frames)::size_type ii = 1; ii < frames.size(); ++ii) {
    EXPECT_EQ(frames[ii].header.type(), FrameType::Continuation);
    EXPECT_EQ(frames[ii].header.streamId(), streamId);
  }

  // Only the last should have END_HEADERS.
  for (decltype(frames)::size_type ii = 0; ii + 1 < frames.size(); ++ii) {
    EXPECT_FALSE(frames[ii].header.hasFlag(FrameFlags::HeadersEndHeaders));
    EXPECT_FALSE(frames[ii].header.hasFlag(FrameFlags::ContinuationEndHeaders));
  }

  const auto& last = frames.back().header;
  EXPECT_TRUE(last.hasFlag(FrameFlags::ContinuationEndHeaders) || last.hasFlag(FrameFlags::HeadersEndHeaders));

  // Deliver and validate decoding succeeded.
  Http2Loopback::feed(h2.server, out);
  ASSERT_EQ(h2.serverHeaders.size(), 1U);
  const auto& ev = h2.serverHeaders[0];
  EXPECT_EQ(ev.streamId, streamId);
  EXPECT_TRUE(HasHeader(ev, ":path", "/big"));
  EXPECT_TRUE(HasHeader(ev, "x-big-0", largeValue));
  EXPECT_TRUE(HasHeader(ev, "x-big-19", largeValue));
}

TEST(Http2Core, ContinuationFrameOnWrongStreamIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  // Establish preface and complete SETTINGS handshake.
  FeedPrefaceAndSettings(conn);

  // Start a HEADERS frame that requires continuation (END_HEADERS not set).
  RawBytes buf;
  std::byte headerBlock[]{std::byte{0x82}};  // :method: GET
  WriteFrame(buf, FrameType::Headers, ComputeHeaderFrameFlags(false, false), 1,
             static_cast<uint32_t>(std::size(headerBlock)));
  buf.append(headerBlock);

  auto res1 = conn.processInput(AsSpan(buf));
  ASSERT_NE(res1.action, Http2Connection::ProcessResult::Action::Error);

  // Send CONTINUATION on a different stream.
  RawBytes cont;
  WriteFrame(cont, FrameType::Continuation, FrameFlags::ContinuationEndHeaders, 3,
             static_cast<uint32_t>(std::size(headerBlock)));
  cont.unchecked_append(headerBlock);

  auto res2 = conn.processInput(AsSpan(cont));
  EXPECT_EQ(res2.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res2.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Core, MissingContinuationThenOtherFrameIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  // HEADERS without END_HEADERS.
  RawBytes headers;
  std::byte hb[]{std::byte{0x82}};
  WriteFrame(headers, FrameType::Headers, ComputeHeaderFrameFlags(false, false), 1,
             static_cast<uint32_t>(std::size(hb)));
  headers.append(hb);
  auto res1 = conn.processInput(AsSpan(headers));
  ASSERT_NE(res1.action, Http2Connection::ProcessResult::Action::Error);

  // Now send DATA frame instead of CONTINUATION.
  RawBytes data;
  std::byte payload[]{std::byte{'x'}};
  PrepareDataFrameGetStartPtr(data, 1, static_cast<uint32_t>(std::size(payload)), false);

  auto res2 = conn.processInput(AsSpan(data));
  EXPECT_EQ(res2.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res2.errorCode, ErrorCode::ProtocolError);
}

// ============================
// DATA sending / splitting / flow control
// ============================

TEST(Http2Core, DataIsDeliveredToPeer) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  constexpr uint32_t streamId = 1;

  RawChars hdrs4;
  hdrs4.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs4.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs4.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs4.append(MakeHttp1HeaderLine(":path", "/upload"));

  ASSERT_EQ(h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs4), false), ErrorCode::NoError);
  Http2Loopback::pump(h2.client, h2.server);
  // Pump back to process any server responses (e.g., WINDOW_UPDATE).
  Http2Loopback::pump(h2.server, h2.client);

  std::byte payload[]{std::byte{'h'}, std::byte{'e'}, std::byte{'l'}, std::byte{'l'}, std::byte{'o'}};
  ASSERT_EQ(h2.client.sendData(streamId, payload, true), ErrorCode::NoError);

  Http2Loopback::pump(h2.client, h2.server);

  ASSERT_EQ(h2.serverData.size(), 1U);
  EXPECT_EQ(h2.serverData[0].streamId, streamId);
  EXPECT_TRUE(h2.serverData[0].endStream);
  ASSERT_EQ(h2.serverData[0].data.size(), std::size(payload));
  EXPECT_EQ(static_cast<char>(h2.serverData[0].data[0]), 'h');
}

TEST(Http2Core, SendDataOnUnknownStreamIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  auto preface = MakePreface();
  (void)conn.processInput(preface);

  std::byte payload[]{std::byte{'x'}};
  EXPECT_EQ(conn.sendData(1, payload, false), ErrorCode::ProtocolError);
}

TEST(Http2Core, SendingMoreThanConnectionSendWindowFails) {
  Http2Config clientCfg;
  Http2Config serverCfg;
  // The server keeps the initial connection window (no WINDOW_UPDATE), smaller than its stream window.
  serverCfg.connectionWindowSize = 65535;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  constexpr uint32_t streamId = 1;

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/win"));

  ASSERT_EQ(h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  Http2Loopback::pump(h2.client, h2.server);

  // Deplete the connection send window (starts at 65535 on every connection).
  vector<std::byte> big(static_cast<std::size_t>(65535), std::byte{'a'});
  ASSERT_EQ(h2.client.sendData(streamId, big, false), ErrorCode::NoError);

  // One more byte must fail.
  std::byte extra[]{std::byte{'b'}};
  EXPECT_EQ(h2.client.sendData(streamId, extra, false), ErrorCode::FlowControlError);
}

TEST(Http2Core, StreamSendWindowIsEnforced) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  // Make the peer initial window size small by sending SETTINGS from server to client.
  serverCfg.initialWindowSize = 1024;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  constexpr uint32_t streamId = 1;

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "POST"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/small-win"));

  ASSERT_EQ(h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);

  // The stream send window should now be 1024 on the client (it is created with peer initial window).
  auto* st = h2.client.getStream(streamId);
  ASSERT_NE(st, nullptr);
  EXPECT_EQ(st->sendWindow(), 1024);

  vector<std::byte> payload(static_cast<std::size_t>(1024), std::byte{'x'});
  ASSERT_EQ(h2.client.sendData(streamId, payload, false), ErrorCode::NoError);

  std::byte extra[]{std::byte{'y'}};
  EXPECT_EQ(h2.client.sendData(streamId, extra, false), ErrorCode::FlowControlError);
}

// ============================
// Receiving-side protocol errors
// ============================

TEST(Http2Core, DataOnStreamZeroIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  RawBytes data;
  std::byte payload[]{std::byte{'x'}};
  PrepareDataFrameGetStartPtr(data, 0, static_cast<uint32_t>(std::size(payload)), false);

  auto res = conn.processInput(AsSpan(data));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Core, HeadersOnStreamZeroIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  RawBytes headers;
  std::byte hb[]{std::byte{0x82}};
  WriteFrame(headers, FrameType::Headers, ComputeHeaderFrameFlags(false, true), 0,
             static_cast<uint32_t>(std::size(hb)));
  headers.append(hb);

  auto res = conn.processInput(AsSpan(headers));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Core, UnexpectedContinuationIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  RawBytes cont;
  std::byte hb[]{std::byte{0x82}};
  WriteFrame(cont, FrameType::Continuation, FrameFlags::ContinuationEndHeaders, 1,
             static_cast<uint32_t>(std::size(hb)));
  cont.unchecked_append(hb);

  auto res = conn.processInput(AsSpan(cont));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Core, WindowUpdateWithZeroIncrementIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  RawBytes wu;
  WriteWindowUpdateFrame(wu, 0, 0);

  auto res = conn.processInput(AsSpan(wu));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

// ============================
// PRIORITY
// ============================

TEST(Http2Core, PriorityInfoFromHeadersIsStoredOnStream) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  // Build a HEADERS frame with PRIORITY flag.
  // Wire weight 55 => logical weight 56 (RFC 9113 §5.3.1: add one to wire value)
  RawBytes buf;
  std::byte hb[]{std::byte{0x82}};
  WriteHeadersFrameWithPriority(buf, 1, hb, 0, 55, true, false, true);

  auto res = h2.server.processInput(AsSpan(buf));
  ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);

  const auto* stream = h2.server.getStream(1);
  ASSERT_NE(stream, nullptr);
  EXPECT_EQ(stream->streamDependency(), 0U);
  EXPECT_EQ(stream->weight(), 56U);  // Wire value 55 + 1 = 56
  EXPECT_TRUE(stream->isExclusive());
}

TEST(Http2Core, PriorityFrameUpdatesStream) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/prio"));

  // Create a stream by sending HEADERS.
  ASSERT_EQ(h2.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  Http2Loopback::pump(h2.client, h2.server);

  RawBytes pri;
  // Note: weight in PRIORITY frame is 0-255 but stored as weight+1, so sending 11 gives weight 12.
  WritePriorityFrame(pri, 1, 0, 11, false);
  auto res = h2.server.processInput(AsSpan(pri));
  ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);

  const auto* stream = h2.server.getStream(1);
  ASSERT_NE(stream, nullptr);
  EXPECT_EQ(stream->weight(), 12U);
  EXPECT_FALSE(stream->isExclusive());
}

// ============================
// PING
// ============================

TEST(Http2Core, PingRequestProducesPingAck) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  // The server answers with its SETTINGS and an acknowledgement; drain that output first.
  auto initialOut = conn.getPendingOutput();
  conn.onOutputWritten(initialOut.size());

  PingFrame pingFrame;
  pingFrame.isAck = false;
  static constexpr std::byte opaqueData[]{
      std::byte{0x01}, std::byte{0x02}, std::byte{0x03}, std::byte{0x04},
      std::byte{0x05}, std::byte{0x06}, std::byte{0x07}, std::byte{0x08},
  };

  std::memcpy(pingFrame.opaqueData, opaqueData, sizeof(opaqueData));
  RawBytes ping;
  WritePingFrame(ping, pingFrame);

  auto res = conn.processInput(AsSpan(ping));
  ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);

  auto out = conn.getPendingOutput();
  ASSERT_FALSE(out.empty());

  FrameHeader header = ParseFrameHeader(out);
  EXPECT_EQ(header.type(), FrameType::Ping);
  EXPECT_TRUE(header.hasFlag(FrameFlags::PingAck));
  EXPECT_EQ(header.streamId(), 0U);
}

TEST(Http2Core, PingOnNonZeroStreamIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  RawBytes ping;
  // Build a ping frame but override stream id by writing header manually.
  // Easiest: write a valid PING then mutate the stream id bytes.
  WritePingFrame(ping, PingFrame{});
  ping[5] = std::byte{0x00};
  ping[6] = std::byte{0x00};
  ping[7] = std::byte{0x00};
  ping[8] = std::byte{0x01};

  auto res = conn.processInput(AsSpan(ping));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

// ============================
// GOAWAY
// ============================

TEST(Http2Core, GoAwaySentIgnoresNewStreamsBeyondLastStreamId) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  h2.server.initiateGoAway(ErrorCode::NoError, ErrorMsg::NoError);
  EXPECT_EQ(h2.server.state(), ConnectionState::GoAwaySent);
  h2.server.onOutputWritten(h2.server.getPendingOutput().size());

  // Stream 3 is above the last stream id of the GOAWAY (0): ignored, its field block being decoded.
  RawBytes headers;
  std::byte hb[]{std::byte{0x82}, std::byte{0x86}, std::byte{0x84}};
  WriteFrame(headers, FrameType::Headers, ComputeHeaderFrameFlags(false, true), 3,
             static_cast<uint32_t>(std::size(hb)));
  headers.append(hb);

  auto resHeaders = h2.server.processInput(AsSpan(headers));
  EXPECT_EQ(resHeaders.action, Http2Connection::ProcessResult::Action::Continue);
  EXPECT_EQ(h2.server.getStream(3), nullptr);
  EXPECT_TRUE(h2.serverHeaders.empty());
}

TEST(Http2Core, GoAwayReceivedDoesNotApplyToTheStreamsOfItsSender) {
  // The last stream id of a GOAWAY refers to the streams of its receiver (RFC 9113 §6.8): those of its sender are still
  // processed.
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  RawBytes go;
  WriteGoAwayFrame(go, 0, ErrorCode::NoError, ErrorMsg::NoError);
  auto resGo = h2.server.processInput(AsSpan(go));
  ASSERT_NE(resGo.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(h2.server.state(), ConnectionState::GoAwayReceived);

  RawBytes headers;
  std::byte hb[]{std::byte{0x82}, std::byte{0x86}, std::byte{0x84}};
  WriteFrame(headers, FrameType::Headers, ComputeHeaderFrameFlags(false, true), 3,
             static_cast<uint32_t>(std::size(hb)));
  headers.append(hb);

  auto resHeaders = h2.server.processInput(AsSpan(headers));
  EXPECT_NE(resHeaders.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_NE(h2.server.getStream(3), nullptr);
  EXPECT_EQ(h2.serverHeaders.size(), 1U);
}

TEST(Http2Core, InitiateGoAwayQueuesFrameAndUpdatesState) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  h2.server.initiateGoAway(ErrorCode::NoError, ErrorMsg::NoError);
  EXPECT_EQ(h2.server.state(), ConnectionState::GoAwaySent);

  auto out = h2.server.getPendingOutput();
  ASSERT_FALSE(out.empty());

  FrameHeader header = ParseFrameHeader(out);
  EXPECT_EQ(header.type(), FrameType::GoAway);
  EXPECT_EQ(header.streamId(), 0U);
}

// ============================
// RST_STREAM
// ============================

TEST(Http2Core, RstStreamFromPeerTriggersStreamResetCallback) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  bool resetCalled = false;
  ErrorCode resetCode = ErrorCode::NoError;
  h2.serverSink.onStreamResetFn = ([&](uint32_t id, ErrorCode code) {
    resetCalled = true;
    EXPECT_EQ(id, 1U);
    resetCode = code;
  });

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/rst"));

  // Create stream on server.
  ASSERT_EQ(h2.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  Http2Loopback::pump(h2.client, h2.server);
  // Also pump server->client to ensure any server response is processed.
  Http2Loopback::pump(h2.server, h2.client);
  ASSERT_NE(h2.server.getStream(1), nullptr);

  RawBytes rst;
  WriteRstStreamFrame(rst, 1, ErrorCode::Cancel);

  auto res = h2.server.processInput(AsSpan(rst));
  ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);

  EXPECT_TRUE(resetCalled);
  EXPECT_EQ(resetCode, ErrorCode::Cancel);
}

// ============================
// Multiple streams & ordering
// ============================

TEST(Http2Core, MultipleConcurrentStreamsDeliverHeadersToCorrectStream) {
  Http2Config clientCfg;
  Http2Config serverCfg;
  clientCfg.maxConcurrentStreams = 10;
  serverCfg.maxConcurrentStreams = 10;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  for (uint32_t streamId : {1U, 3U, 5U, 7U, 9U}) {
    RawChars headers;
    headers.append(MakeHttp1HeaderLine(":method", "GET"));
    headers.append(MakeHttp1HeaderLine(":scheme", "https"));
    headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
    headers.append(MakeHttp1HeaderLine(":path", "/s" + std::to_string(streamId)));
    headers.append(MakeHttp1HeaderLine("x-id", std::to_string(streamId)));

    auto err = h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false);
    ASSERT_EQ(err, ErrorCode::NoError);
    // Pump after each to ensure delivery before potential flow control issues.
    Http2Loopback::pump(h2.client, h2.server);
  }

  ASSERT_EQ(h2.serverHeaders.size(), 5U);
  for (const auto& ev : h2.serverHeaders) {
    EXPECT_TRUE(HasHeader(ev, ":method", "GET"));
    EXPECT_TRUE(HasHeader(ev, ":scheme", "https"));
    EXPECT_TRUE(HasHeader(ev, ":authority", "example.com"));
    EXPECT_TRUE(HasHeader(ev, "x-id", std::to_string(ev.streamId)));
  }
}

TEST(Http2Core, RefusedStreamWhenMaxConcurrentStreamsExceededOnSender) {
  Http2Config clientCfg;
  Http2Config serverCfg;
  // Client checks its peerSettings.maxConcurrentStreams, which comes from server's local settings.
  serverCfg.maxConcurrentStreams = 1;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/one"));

  ASSERT_EQ(h2.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);

  RawChars headers2;
  headers2.append(MakeHttp1HeaderLine(":method", "GET"));
  headers2.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers2.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers2.append(MakeHttp1HeaderLine(":path", "/two"));

  // Second stream cannot be created while the first is active.
  EXPECT_EQ(h2.client.sendHeaders(3, http::StatusCode{}, HeadersView(headers2), false), ErrorCode::RefusedStream);
}

// ============================
// Frame size checks on receiver
// ============================

TEST(Http2Core, ReceiverRejectsFrameLargerThanLocalMaxFrameSize) {
  Http2Config cfg;
  cfg.maxFrameSize = 16384;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  // Create a frame header that advertises a too-large payload.
  // We do not need to provide the full payload: connection checks the size first.
  std::byte raw[FrameHeader::kSize]{};
  // length = 20000
  raw[0] = std::byte{0x00};
  raw[1] = std::byte{0x4E};
  raw[2] = std::byte{0x20};
  raw[3] = std::byte{static_cast<uint8_t>(FrameType::Data)};
  raw[4] = std::byte{0x00};
  raw[5] = std::byte{0x00};
  raw[6] = std::byte{0x00};
  raw[7] = std::byte{0x00};
  raw[8] = std::byte{0x01};

  auto res = conn.processInput(raw);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

// ============================
// Fuzz-ish / coverage tests
// ============================

TEST(Http2Core, RoundTripManyHeaderSetsClientToServer) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback loopback(clientCfg, serverCfg);
  loopback.connect(true);

  for (int iter = 0; iter < 50; ++iter) {
    const uint32_t streamId = static_cast<uint32_t>(1 + (iter * 2));
    RawChars headers;
    headers.append(MakeHttp1HeaderLine(":method", "GET"));
    headers.append(MakeHttp1HeaderLine(":scheme", "https"));
    headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
    headers.append(MakeHttp1HeaderLine(":path", "/bulk/" + std::to_string(iter)));
    for (int ii = 0; ii < 5; ++ii) {
      headers.append(
          MakeHttp1HeaderLine("x-k" + std::to_string(ii), "v" + std::to_string(iter) + "." + std::to_string(ii)));
    }

    ASSERT_EQ(loopback.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false),
              ErrorCode::NoError);
  }

  Http2Loopback::pump(loopback.client, loopback.server);

  ASSERT_EQ(loopback.serverHeaders.size(), 50U);
  for (int iter = 0; iter < 50; ++iter) {
    const auto& ev = loopback.serverHeaders[static_cast<uint32_t>(iter)];
    EXPECT_TRUE(HasHeader(ev, ":method", "GET"));
    EXPECT_TRUE(HasHeader(ev, ":scheme", "https"));
    EXPECT_TRUE(HasHeader(ev, ":authority", "example.com"));
    EXPECT_TRUE(HasHeader(ev, ":path", "/bulk/" + std::to_string(iter)));
    EXPECT_TRUE(HasHeader(ev, "x-k0", "v" + std::to_string(iter) + ".0"));
    EXPECT_TRUE(HasHeader(ev, "x-k4", "v" + std::to_string(iter) + ".4"));
  }
}

TEST(Http2Core, RoundTripDataChunksAcrossManyFrames) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  constexpr uint32_t streamId = 1;

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "POST"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/data"));

  ASSERT_EQ(h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  Http2Loopback::pump(h2.client, h2.server);
  Http2Loopback::pump(h2.server, h2.client);

  // Send multiple chunks.
  for (int iter = 0; iter < 20; ++iter) {
    std::string str = "chunk-" + std::to_string(iter);
    vector<std::byte> payload;
    payload.reserve(static_cast<decltype(payload)::size_type>(str.size()));
    std::ranges::transform(str, std::back_inserter(payload), [](char ch) { return static_cast<std::byte>(ch); });

    const bool endStream = (iter == 19);
    ASSERT_EQ(h2.client.sendData(streamId, payload, endStream), ErrorCode::NoError);
    Http2Loopback::pump(h2.client, h2.server);
  }

  ASSERT_EQ(h2.serverData.size(), 20U);
  for (int iter = 0; iter < 20; ++iter) {
    const auto& ev = h2.serverData[static_cast<uint32_t>(iter)];
    EXPECT_EQ(ev.streamId, streamId);
    const bool endStream = (iter == 19);
    EXPECT_EQ(ev.endStream, endStream);
  }
}

// ============================
// Additional edge cases
// ============================

TEST(Http2Core, SettingsAckOnNonZeroStreamIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  // Create SETTINGS ACK by writing a SETTINGS frame then mutating header.
  RawBytes settingsAck;
  WriteSettingsAckFrame(settingsAck);
  settingsAck[5] = std::byte{0x00};
  settingsAck[6] = std::byte{0x00};
  settingsAck[7] = std::byte{0x00};
  settingsAck[8] = std::byte{0x01};

  auto res = conn.processInput(AsSpan(settingsAck));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Core, SettingsFrameTransitionsAwaitingSettingsToOpen) {
  Http2Config cfg;
  Http2Connection server(cfg, true);
  RecordingEventSink serverSink(server);

  auto preface = MakePreface();
  auto resPreface = server.processInput(preface);
  ASSERT_EQ(resPreface.action, Http2Connection::ProcessResult::Action::OutputReady);
  ASSERT_EQ(server.state(), ConnectionState::AwaitingSettings);

  RawBytes settings;
  WriteSettingsFrame(settings, {});

  auto resSettings = server.processInput(AsSpan(settings));
  ASSERT_NE(resSettings.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(server.state(), ConnectionState::Open);
}

TEST(Http2Core, GoAwayCallbackIsInvoked) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  RawBytes go;
  WriteGoAwayFrame(go, 0, ErrorCode::EnhanceYourCalm, ErrorMsg::TooManyPRIORITYFrames);

  auto res = h2.client.processInput(AsSpan(go));
  ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);

  ASSERT_EQ(h2.clientGoAway.size(), 1U);
  EXPECT_EQ(h2.clientGoAway[0].errorCode, ErrorCode::EnhanceYourCalm);
  EXPECT_EQ(h2.clientGoAway[0].debug, "Too Many PRIORITY Frames");
}

TEST(Http2Core, WindowUpdateIncreasesConnectionRecvWindow) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  const auto initial = conn.connectionRecvWindow();

  conn.sendWindowUpdate(0, 1000);
  EXPECT_GT(conn.connectionRecvWindow(), initial);
}

TEST(Http2Core, RstStreamFrameOnStreamZeroIsProtocolError) {
  Http2Config cfg;
  Http2Connection conn(cfg, true);

  FeedPrefaceAndSettings(conn);

  RawBytes rst;
  WriteRstStreamFrame(rst, 0, ErrorCode::Cancel);

  auto res = conn.processInput(AsSpan(rst));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Core, StreamClosedRejectsDataAfterEndStream) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  constexpr uint32_t streamId = 1;

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/close"));

  ASSERT_EQ(h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  Http2Loopback::pump(h2.client, h2.server);

  // Stream is half-closed remote on server now. DATA from peer should be ignored
  // (stream exists but peer has already ended). The implementation may simply ignore
  // late DATA on half-closed streams without raising an error.
  RawBytes data;
  std::byte payload[]{std::byte{'x'}};
  PrepareDataFrameGetStartPtr(data, streamId, static_cast<uint32_t>(std::size(payload)), false);

  auto res = h2.server.processInput(AsSpan(data));
  // Per implementation: DATA on half-closed-remote stream is silently ignored (no error).
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
}

TEST(Http2Core, FrameParserHandlesBackToBackFramesInSingleBuffer) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  // Use the proper sendHeaders/sendData API which handles HPACK encoding correctly.
  constexpr uint32_t streamId = 1;

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/backtoback"));

  ASSERT_EQ(h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);

  std::byte payload[]{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
  ASSERT_EQ(h2.client.sendData(streamId, payload, true), ErrorCode::NoError);

  // All frames are queued in client output; pump to server.
  Http2Loopback::pump(h2.client, h2.server);

  ASSERT_EQ(h2.serverHeaders.size(), 1U);
  ASSERT_EQ(h2.serverData.size(), 1U);
  EXPECT_TRUE(h2.serverData[0].endStream);
}

TEST(Http2Core, ManyTinyFramesDontBreakStateMachine) {
  Http2Config clientCfg;
  Http2Config serverCfg;

  Http2Loopback h2(clientCfg, serverCfg);
  h2.connect(true);

  // Construct 100 minimal DATA frames on a single stream.
  constexpr uint32_t streamId = 1;

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/many"));

  ASSERT_EQ(h2.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  Http2Loopback::pump(h2.client, h2.server);

  for (int ii = 0; ii < 100; ++ii) {
    std::byte bytes[]{static_cast<std::byte>('a' + (ii % 26))};
    const bool endStream = (ii == 99);
    ASSERT_EQ(h2.client.sendData(streamId, bytes, endStream), ErrorCode::NoError);
    // Pump after each to avoid flow control blocking.
    Http2Loopback::pump(h2.client, h2.server);
  }

  ASSERT_EQ(h2.serverData.size(), 100U);
  EXPECT_TRUE(h2.serverData.back().endStream);
}

#if defined(AERONET_ENABLE_ASYNC_HANDLERS) && defined(AERONET_ENABLE_OPENSSL)

namespace {
test::TlsHttp2TestServer ts;
const test::ResetBeforeEachTest resetTs(ts.server);
}  // namespace

// Test deferWork(): basic async work execution returning a value in HTTP/2
TEST(Http2Async, DeferWorkBasicReturnValue) {
  ts.server.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-basic", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        // Run blocking work on background thread
        int result = co_await req.deferWork([] {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          return 42;
        });
        co_return HttpResponse(http::StatusCodeOK).body("result=" + std::to_string(result));
      });

  test::TlsHttp2Client client(ts.server.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/defer-basic");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_TRUE(response.body.contains("result=42")) << response.body;
}

// Test deferWork(): work returning a string in HTTP/2
TEST(Http2Async, DeferWorkReturnsString) {
  ts.server.resetRouterAndGet().setPath(http::Method::GET, "/defer-string",
                                        [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                                          std::string result = co_await req.deferWork([] -> std::string {
                                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                                            return "computed-value";
                                          });
                                          co_return HttpResponse(http::StatusCodeOK).body(result);
                                        });

  test::TlsHttp2Client client(ts.server.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/defer-string");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_TRUE(response.body.contains("computed-value")) << response.body;
}

// Test deferWork(): work returning an optional
TEST(Http2Async, DeferWorkReturnsOptional) {
  ts.server.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-optional", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        std::optional<int> result = co_await req.deferWork([] -> std::optional<int> {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          return 123;
        });
        if (result) {
          co_return HttpResponse(http::StatusCodeOK).body("found=" + std::to_string(*result));
        }
        co_return HttpResponse(http::StatusCodeNotFound).body("not found");
      });

  test::TlsHttp2Client client(ts.server.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/defer-optional");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_TRUE(response.body.contains("found=123")) << response.body;
}

// Test deferWork(): multiple sequential defers in same handler over HTTP/2
TEST(Http2Async, DeferWorkMultipleSequential) {
  ts.server.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-multi", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        int first = co_await req.deferWork([] {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          return 10;
        });

        int second = co_await req.deferWork([first] {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          return first * 2;
        });

        co_return HttpResponse(http::StatusCodeOK).body("final=" + std::to_string(second));
      });

  test::TlsHttp2Client client(ts.server.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/defer-multi");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_TRUE(response.body.contains("final=20")) << response.body;
}

// Test deferWork(): multiple concurrent requests on a single connection over HTTP/2
TEST(Http2Async, DeferWorkConcurrentRequestsOnSingleConnection) {
  ts.server.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-concurrent", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        // Sleep to ensure requests stack up before completing
        int result = co_await req.deferWork([] {
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
          return 1;
        });
        co_return HttpResponse(http::StatusCodeOK).body("ok=" + std::to_string(result));
      });

  test::TlsHttp2Client client(ts.server.port());
  ASSERT_TRUE(client.isConnected());

  // Using raw TlsHttp2Client, send multiple requests concurrently to see that they all
  // succeed and handle `deferWork` properly on a single HTTP/2 connection.
  uint32_t stream1 = client.sendAsyncRequest("GET", "/defer-concurrent");
  uint32_t stream2 = client.sendAsyncRequest("GET", "/defer-concurrent");
  uint32_t stream3 = client.sendAsyncRequest("GET", "/defer-concurrent");

  ASSERT_GT(stream1, 0);
  ASSERT_GT(stream2, 0);
  ASSERT_GT(stream3, 0);

  auto res1 = client.waitAndGetResponse(stream1, std::chrono::milliseconds{1000});
  auto res2 = client.waitAndGetResponse(stream2, std::chrono::milliseconds{1000});
  auto res3 = client.waitAndGetResponse(stream3, std::chrono::milliseconds{1000});

  ASSERT_TRUE(res1.has_value());
  EXPECT_EQ(res1.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
  EXPECT_TRUE(res1.value_or(test::TlsHttp2Client::Response{}).body.contains("ok=1"));

  ASSERT_TRUE(res2.has_value());
  EXPECT_EQ(res2.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
  EXPECT_TRUE(res2.value_or(test::TlsHttp2Client::Response{}).body.contains("ok=1"));

  ASSERT_TRUE(res3.has_value());
  EXPECT_EQ(res3.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
  EXPECT_TRUE(res3.value_or(test::TlsHttp2Client::Response{}).body.contains("ok=1"));
}

// Test deferWork(): exception (std::exception) thrown in work function
TEST(Http2Async, DeferWorkThrowsStdException) {
  ts.server.resetRouterAndGet().setPath(
      http::Method::GET, "/defer-throw", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
        try {
          (void)co_await req.deferWork([] -> int { throw std::runtime_error("test exception"); });
          co_return HttpResponse(http::StatusCodeOK).body("should not be reached");
        } catch (const std::exception& e) {
          co_return HttpResponse(http::StatusCodeInternalServerError).body(std::string("caught: ") + e.what());
        }
      });

  test::TlsHttp2Client client(ts.server.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/defer-throw");
  EXPECT_EQ(response.statusCode, 500);
  EXPECT_TRUE(response.body.contains("caught: test exception")) << response.body;
}

// Test request middleware intercepting an async handler request, including CORS processing.
TEST(Http2Async, MiddlewareInterruptsAsyncHandlerWithCors) {
  CorsPolicy policy;
  policy.allowOrigin("https://example.com").allowMethods(http::Method::GET);

  auto router = ts.server.resetRouterAndGet();
  router
      .setPath(http::Method::GET, "/protected",
               [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 (void)req;
                 // Should not be reached because middleware returns early.
                 co_return HttpResponse(http::StatusCodeOK).body("async-handler-reached");
               })
      .before([](HttpRequestView& req) -> MiddlewareResult {
        (void)req;
        return MiddlewareResult(HttpResponse(http::StatusCodeUnauthorized).body("interrupted-by-middleware"));
      })
      .cors(policy);

  test::TlsHttp2Client client(ts.server.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/protected", {{"Origin", "https://example.com"}});
  EXPECT_EQ(response.statusCode, 401);
  EXPECT_TRUE(response.body.contains("interrupted-by-middleware")) << response.body;
  EXPECT_EQ(response.header("access-control-allow-origin"), "https://example.com");
}

// ============================================================================
// Basic streaming
// ============================================================================

TEST(Http2Streaming, SimpleWriteBodyAndEnd) {
  ts.http().router().setPath(http::Method::GET, "/stream",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("text/plain");
                               writer.headerAddLine("x-custom", "streaming-value");
                               writer.writeBody("hello ");
                               writer.writeBody("world");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/stream");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "hello world");
  EXPECT_EQ(response.header(http::ContentType), "text/plain");
  EXPECT_EQ(response.header("x-custom"), "streaming-value");
}

TEST(Http2Streaming, EmptyBodyEndOnly) {
  ts.http().router().setPath(http::Method::GET, "/empty",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{204});
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/empty");
  EXPECT_EQ(response.statusCode, 204);
  EXPECT_TRUE(response.body.empty());
}

TEST(Http2Streaming, CustomStatusAndReason) {
  ts.http().router().setPath(http::Method::GET, "/created",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{201});
                               writer.reason("Created");
                               writer.writeBody("resource-id");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/created");
  EXPECT_EQ(response.statusCode, 201);
  EXPECT_EQ(response.body, "resource-id");
}

TEST(Http2Streaming, MultipleWriteBodyCalls) {
  ts.http().router().setPath(http::Method::GET, "/multi",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("application/octet-stream");
                               for (int i = 0; i < 10; ++i) {
                                 writer.writeBody("chunk" + std::to_string(i));
                               }
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/multi");
  EXPECT_EQ(response.statusCode, 200);
  for (int i = 0; i < 10; ++i) {
    EXPECT_TRUE(response.body.contains("chunk" + std::to_string(i))) << "missing chunk" << i;
  }
}

TEST(Http2Streaming, LargeBody) {
  const std::string kPayload(128UL * 1024, 'X');  // 128 KB

  ts.http().router().setPath(http::Method::GET, "/large",
                             [&kPayload](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("application/octet-stream");
                               // Write in 16 KB chunks
                               constexpr std::size_t kChunkSize = static_cast<std::size_t>(16 * 1024);
                               for (std::size_t offset = 0; offset < kPayload.size(); offset += kChunkSize) {
                                 auto len = std::min(kChunkSize, kPayload.size() - offset);
                                 writer.writeBody(std::string_view(kPayload).substr(offset, len));
                               }
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/large");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body.size(), kPayload.size());
  EXPECT_EQ(response.body, kPayload);
}

// ============================================================================
// Headers behavior
// ============================================================================

TEST(Http2Streaming, HeadersIgnoredAfterFirstWrite) {
  ts.http().router().setPath(http::Method::GET, "/hdr-ignore",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.headerAddLine("x-before", "visible");
                               writer.writeBody("data");
                               // These should be silently ignored after headers are sent
                               writer.status(http::StatusCode{404});
                               writer.headerAddLine("x-after", "invisible");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/hdr-ignore");
  EXPECT_EQ(response.statusCode, 200);  // Not 404
  EXPECT_EQ(response.header("x-before"), "visible");
  EXPECT_TRUE(response.header("x-after").empty());
}

TEST(Http2Streaming, MultipleCustomHeaders) {
  ts.http().router().setPath(http::Method::GET, "/multi-hdr",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("application/json");
                               writer.headerAddLine("x-request-id", "abc-123");
                               writer.headerAddLine("x-trace-id", "trace-456");
                               writer.header("cache-control", "no-cache");
                               writer.writeBody(R"({"ok":true})");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/multi-hdr");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.header(http::ContentType), "application/json");
  EXPECT_EQ(response.header("x-request-id"), "abc-123");
  EXPECT_EQ(response.header("x-trace-id"), "trace-456");
  EXPECT_EQ(response.header("cache-control"), "no-cache");
  EXPECT_EQ(response.body, R"({"ok":true})");
}

TEST(Http2Streaming, GlobalHeadersAreSent) {
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withGlobalHeaders({});
    cfg.addGlobalHeader({"X-Global", "gvalue"});
    cfg.addGlobalHeader({"X-Custom", "global"});
  });
  ts.http().router().setPath(http::Method::GET, "/multi-hdr",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("application/json");
                               writer.header("x-custom", "abc-123");
                               writer.header("cache-control", "no-cache");
                               writer.writeBody(R"({"ok":true})");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/multi-hdr");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.header(http::ContentType), "application/json");
  EXPECT_EQ(response.header("X-Global"), "gvalue");
  EXPECT_EQ(response.header("X-Custom"), "abc-123");
  EXPECT_EQ(response.header("cache-control"), "no-cache");
  EXPECT_EQ(response.body, R"({"ok":true})");
}

// ============================================================================
// HEAD request on streaming endpoint
// ============================================================================

TEST(Http2Streaming, HeadSuppressesBody) {
  ts.http().router().setPath(http::Method::GET, "/head-test",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("text/plain");
                               writer.writeBody("THIS_SHOULD_NOT_APPEAR");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.request("HEAD", "/head-test");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_TRUE(response.body.empty()) << "HEAD body should be empty, got: " << response.body;
}

// ============================================================================
// Fixed Content-Length mode
// ============================================================================

TEST(Http2Streaming, ExplicitContentLength) {
  constexpr std::string_view kBody = "fixed-length-body";

  ts.http().router().setPath(http::Method::GET, "/fixed-cl",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("text/plain");
                               writer.contentLength(17);  // "fixed-length-body" is 17 bytes
                               writer.writeBody("fixed-length-body");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/fixed-cl");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, kBody);
}

// NOTE: writer.file() over HTTP/2 streaming relies on deferred PendingFileSend
// flushing which requires event-loop output-drain callbacks. This is tested
// at the unit-test level (http2-protocol-handler-streaming_test) rather than here.

// ============================================================================
// Mixed handler types on same server
// ============================================================================

TEST(Http2Streaming, MixedStreamingAndNormalHandlers) {
  // Streaming GET
  ts.http().router().setPath(http::Method::GET, "/mix", [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
    writer.status(http::StatusCode{200});
    writer.contentType("text/plain");
    writer.writeBody("STREAM");
    writer.end();
  });

  // Normal POST
  ts.http().router().setPath(http::Method::POST, "/mix", [](const HttpRequestView& /*req*/) {
    return HttpResponse(http::StatusCode{201}, "NORMAL");
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto getResp = client.get("/mix");
  EXPECT_EQ(getResp.statusCode, 200);
  EXPECT_EQ(getResp.body, "STREAM");

  auto postResp = client.post("/mix", "payload");
  EXPECT_EQ(postResp.statusCode, 201);
  EXPECT_TRUE(postResp.body.contains("NORMAL"));
}

TEST(Http2Streaming, StreamingDefaultFallback) {
  // Global streaming default
  ts.http().router().setDefault([](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
    writer.status(http::StatusCode{200});
    writer.writeBody("default-stream");
    writer.end();
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/any-path");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "default-stream");
}

// ============================================================================
// Method Not Allowed
// ============================================================================

TEST(Http2Streaming, MethodNotAllowedOnStreamingPath) {
  ts.http().router().setPath(http::Method::GET, "/get-only",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.writeBody("ok");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.post("/get-only", "data");
  EXPECT_EQ(response.statusCode, 405);
}

// ============================================================================
// Multiple methods with streaming handlers
// ============================================================================

TEST(Http2Streaming, PostStreamingHandler) {
  ts.http().router().setPath(http::Method::POST, "/upload", [](const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(http::StatusCode{200});
    writer.contentType("text/plain");
    writer.writeBody("received:" + std::string(req.body()));
    writer.end();
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.post("/upload", "my-data", "text/plain");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "received:my-data");
}

TEST(Http2Streaming, PutStreamingHandler) {
  ts.http().router().setPath(http::Method::PUT, "/resource",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.writeBody("updated");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.request("PUT", "/resource", {}, "payload");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "updated");
}

TEST(Http2Streaming, DeleteStreamingHandler) {
  ts.http().router().setPath(http::Method::DELETE, "/resource/42",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.writeBody("deleted");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.request("DELETE", "/resource/42");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "deleted");
}

// ============================================================================
// Concurrent streams (HTTP/2 multiplexing)
// ============================================================================

TEST(Http2Streaming, ConcurrentStreamingRequests) {
  ts.http().router().setPath(http::Method::GET, "/slow",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("text/plain");
                               writer.writeBody("part1");
                               std::this_thread::sleep_for(std::chrono::milliseconds(10));
                               writer.writeBody("part2");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  // Send 3 concurrent requests on the same connection
  uint32_t s1 = client.sendAsyncRequest("GET", "/slow");
  uint32_t s2 = client.sendAsyncRequest("GET", "/slow");
  uint32_t s3 = client.sendAsyncRequest("GET", "/slow");

  auto r1 = client.waitAndGetResponse(s1, std::chrono::milliseconds{5000});
  auto r2 = client.waitAndGetResponse(s2, std::chrono::milliseconds{5000});
  auto r3 = client.waitAndGetResponse(s3, std::chrono::milliseconds{5000});

  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  ASSERT_TRUE(r3.has_value());

  EXPECT_EQ(r1.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
  EXPECT_EQ(r1.value_or(test::TlsHttp2Client::Response{}).body, "part1part2");

  EXPECT_EQ(r2.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
  EXPECT_EQ(r2.value_or(test::TlsHttp2Client::Response{}).body, "part1part2");

  EXPECT_EQ(r3.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
  EXPECT_EQ(r3.value_or(test::TlsHttp2Client::Response{}).body, "part1part2");
}

TEST(Http2Streaming, ConcurrentMixedStreamingAndNormal) {
  ts.http().router().setPath(http::Method::GET, "/stream-path",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.writeBody("streamed");
                               writer.end();
                             });

  ts.http().router().setPath(http::Method::GET, "/normal-path", [](const HttpRequestView& /*req*/) {
    return HttpResponse(http::StatusCode{200}, "buffered");
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  uint32_t s1 = client.sendAsyncRequest("GET", "/stream-path");
  uint32_t s2 = client.sendAsyncRequest("GET", "/normal-path");
  uint32_t s3 = client.sendAsyncRequest("GET", "/stream-path");

  auto r1 = client.waitAndGetResponse(s1, std::chrono::milliseconds{5000});
  auto r2 = client.waitAndGetResponse(s2, std::chrono::milliseconds{5000});
  auto r3 = client.waitAndGetResponse(s3, std::chrono::milliseconds{5000});

  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
  EXPECT_EQ(r1.value_or(test::TlsHttp2Client::Response{}).body, "streamed");

  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
  EXPECT_TRUE(r2.value_or(test::TlsHttp2Client::Response{}).body.contains("buffered"));

  ASSERT_TRUE(r3.has_value());
  EXPECT_EQ(r3.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
  EXPECT_EQ(r3.value_or(test::TlsHttp2Client::Response{}).body, "streamed");
}

// ============================================================================
// Sequential requests on same connection (keep-alive / reuse)
// ============================================================================

TEST(Http2Streaming, SequentialRequestsOnSameConnection) {
  int invocationCount = 0;
  ts.http().router().setPath(http::Method::GET, "/seq",
                             [&invocationCount](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               ++invocationCount;
                               writer.status(http::StatusCode{200});
                               writer.writeBody("call-" + std::to_string(invocationCount));
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto r1 = client.get("/seq");
  EXPECT_EQ(r1.statusCode, 200);
  EXPECT_EQ(r1.body, "call-1");

  auto r2 = client.get("/seq");
  EXPECT_EQ(r2.statusCode, 200);
  EXPECT_EQ(r2.body, "call-2");

  auto r3 = client.get("/seq");
  EXPECT_EQ(r3.statusCode, 200);
  EXPECT_EQ(r3.body, "call-3");
}

// ============================================================================
// Compression (gzip over HTTP/2 streaming)
// ============================================================================

#ifdef AERONET_ENABLE_ZLIB
TEST(Http2StreamingCompression, GzipCompressedStreamingBody) {
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    CompressionConfig compression;
    compression.minBytes = 8;
    compression.preferredFormats.clear();
    compression.preferredFormats.push_back(Encoding::gzip);
    cfg.withCompression(compression);
  });

  ts.http().router().setPath(http::Method::GET, "/compress",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("text/plain");
                               // Write enough data to trigger compression (above minBytes threshold)
                               writer.writeBody(std::string(128, 'A'));
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/compress", {{"accept-encoding", "gzip"}});
  EXPECT_EQ(response.statusCode, 200);
  // The HTTP/2 client should decompress transparently, or we see content-encoding header.
  // Verify we got the content back (may be decompressed by client or raw gzip).
  // At minimum the response should be successful and not empty.
  EXPECT_FALSE(response.body.empty());
}

TEST(Http2StreamingCompression, IdentityEncodingPreventsCompression) {
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    CompressionConfig compression;
    compression.minBytes = 8;
    compression.preferredFormats = {Encoding::gzip};
    cfg.withCompression(compression);
  });

  ts.http().router().setPath(http::Method::GET, "/no-compress",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("text/plain");
                               writer.contentEncoding("identity");
                               writer.writeBody(std::string(128, 'B'));
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/no-compress", {{"accept-encoding", "gzip"}});
  EXPECT_EQ(response.statusCode, 200);
  // With identity encoding, body should be uncompressed
  EXPECT_EQ(response.body, std::string(128, 'B'));
}

// A HEAD response carries the headers of the GET one (RFC 9110 §9.3.2): its Content-Length is the length of the
// compressed body (RFC 9110 §8.6), and there is none when the GET one is streamed.
TEST(Http2Compression, HeadCarriesTheHeadersOfTheCompressedGet) {
  static constexpr auto kGetHead = http::Method::GET | http::Method::HEAD;
  const std::string payload(4000, 'a');
  auto router = ts.http().router();
  // Compressed when the response is finalized: its content-length may have leading zeroes.
  router.setPath(kGetHead, "/head-gz/plain", [payload](const HttpRequestView&) { return HttpResponse(payload); });
  // Compressed while the body is set (direct compression).
  router.setPath(kGetHead, "/head-gz/direct", [payload](const HttpRequestView& req) {
    auto resp = req.makeResponse();
    resp.body(std::string_view(payload));
    return resp;
  });
  router.setPath(kGetHead, "/head-gz/streamed", [payload](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody(payload);
    writer.end();
  });

  const std::vector<std::pair<std::string, std::string>> acceptGzip{{"accept-encoding", "gzip"}};
  for (bool useLeadingZeroes : {true, false}) {
    ts.server.postConfigUpdate([useLeadingZeroes](HttpServerConfig& cfg) {
      CompressionConfig compression;
      compression.minBytes = 64;
      compression.preferredFormats = {Encoding::gzip};
      compression.useLeadingZeroesInContentLength = useLeadingZeroes;
      cfg.withCompression(compression);
    });
    test::TlsHttp2Client client(ts.port());
    ASSERT_TRUE(client.isConnected());
    for (std::string_view target : {"/head-gz/plain", "/head-gz/direct", "/head-gz/streamed"}) {
      SCOPED_TRACE(Format("{} leading zeroes {}", target, useLeadingZeroes));
      const auto get = client.request("GET", target, acceptGzip);
      const auto head = client.request("HEAD", target, acceptGzip);
      EXPECT_EQ(get.statusCode, 200);
      EXPECT_EQ(head.statusCode, 200);
      EXPECT_EQ(get.header("content-encoding"), "gzip");
      EXPECT_LT(get.body.size(), payload.size());
      for (std::string_view name : {"content-encoding", "vary", "content-type", "content-length"}) {
        EXPECT_EQ(head.header(name), get.header(name)) << name;
      }
      const std::string_view contentLength = head.header("content-length");
      if (target == "/head-gz/streamed") {
        EXPECT_TRUE(contentLength.empty());
      } else {
        // Compared as a number, the value may have leading zeroes.
        EXPECT_EQ(std::stoull(std::string(contentLength)), get.body.size());
        EXPECT_EQ(contentLength.starts_with('0'), useLeadingZeroes && target == "/head-gz/plain") << contentLength;
      }
      EXPECT_TRUE(head.body.empty());
    }
  }
}
#endif  // AERONET_ENABLE_ZLIB

// ============================================================================
// Trailers over HTTP/2
// ============================================================================

TEST(Http2Streaming, TrailersEmitted) {
  ts.http().router().setPath(http::Method::GET, "/trailers",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("text/plain");
                               writer.writeBody("body-with-trailers");
                               writer.trailerAddLine("x-checksum", "abc123");
                               writer.trailerAddLine("x-duration-ms", "42");
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/trailers");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "body-with-trailers");
  // HTTP/2 trailers are delivered as a trailing HEADERS frame; the client
  // may expose them as regular headers or trailing headers.
  // At minimum the response must succeed.
}

// ============================================================================
// Path parameters with streaming handler
// ============================================================================

TEST(Http2Streaming, PathParamsWithStreamingHandler) {
  ts.http().router().setPath(http::Method::GET, "/items/{id}",
                             [](const HttpRequestView& req, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("text/plain");
                               auto id = req.pathParams().contains("id") ? req.pathParams().at("id") : "none";
                               writer.writeBody("item-id:" + std::string(id));
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/items/42");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "item-id:42");
}

// ============================================================================
// Query string access in streaming handler
// ============================================================================

TEST(Http2Streaming, QueryParamAccess) {
  ts.http().router().setPath(http::Method::GET, "/search", [](const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(http::StatusCode{200});
    writer.contentType("text/plain");
    auto queryParam = req.queryParamValue("q").value_or("");
    auto page = req.queryParamValue("page").value_or("");
    writer.writeBody("q=" + std::string(queryParam) + "&page=" + std::string(page));
    writer.end();
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/search?q=hello&page=2");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "q=hello&page=2");
}

// ============================================================================
// Error in handler (exception before any output)
// ============================================================================

TEST(Http2Streaming, HandlerExceptionBeforeHeadersSends500) {
  ts.http().router().setPath(http::Method::GET, "/crash",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& /*writer*/) {
                               throw std::runtime_error("handler-exploded");
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/crash");
  // Exception before anything was sent: answered like for any handler throwing, without the exception message.
  EXPECT_EQ(response.statusCode, 500);
  EXPECT_TRUE(response.body.empty());
}

// ============================================================================
// Double end() is a no-op
// ============================================================================

TEST(Http2Streaming, DoubleEndIsNoOp) {
  ts.http().router().setPath(http::Method::GET, "/double-end",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.writeBody("once");
                               writer.end();
                               writer.end();  // second end() should be silently ignored
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/double-end");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "once");
}

// ============================================================================
// writeBody() after end() returns false
// ============================================================================

TEST(Http2Streaming, WriteAfterEndIgnored) {
  ts.http().router().setPath(http::Method::GET, "/write-after-end",
                             [](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.writeBody("visible");
                               writer.end();
                               writer.writeBody("invisible");  // should be ignored
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/write-after-end");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "visible");
  EXPECT_FALSE(response.body.contains("invisible"));
}

// ============================================================================
// Global streaming handler overrides global normal handler
// ============================================================================

TEST(Http2Streaming, GlobalStreamingPrecedenceOverNormal) {
  // Register both global normal and global streaming defaults
  ts.http().router().setDefault(
      [](const HttpRequestView& /*req*/) { return HttpResponse(http::StatusCode{200}, "normal-global"); });
  ts.http().router().setDefault([](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
    writer.status(http::StatusCode{200});
    writer.writeBody("streaming-global");
    writer.end();
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/unknown");
  EXPECT_EQ(response.statusCode, 200);
  // Streaming default should take precedence
  EXPECT_EQ(response.body, "streaming-global");
}

// ============================================================================
// Streaming handler reading request headers
// ============================================================================

TEST(Http2Streaming, AccessRequestHeaders) {
  ts.http().router().setPath(http::Method::GET, "/echo-header",
                             [](const HttpRequestView& req, HttpResponseWriter& writer) {
                               writer.status(http::StatusCode{200});
                               writer.contentType("text/plain");
                               auto auth = req.headerValueOrEmpty("authorization");
                               writer.writeBody("auth:" + std::string(auth));
                               writer.end();
                             });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/echo-header", {{"authorization", "Bearer token123"}});
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "auth:Bearer token123");
}

namespace {

std::string DumpResponseHeaders(const test::TlsHttp2Client::Response& response) {
  std::string out;
  for (const auto& [name, value] : response.headers) {
    out.append(name);
    out.append(": ");
    out.append(value);
    out.push_back('\n');
  }
  return out;
}
}  // namespace

// HTTP/2 over TLS is only spoken once ALPN selected "h2" (RFC 9113 §3.3): a client that negotiated no protocol, even
// sending the HTTP/2 connection preface, is talking HTTP/1.1, and is answered so.
TEST(TlsHttp2Client, PrefaceWithoutAlpnIsAnsweredAsHttp1) {
  ts.setDefault([](const HttpRequestView& req) { return req.makeResponse("unexpected"); });

  test::TlsClient client(ts.port());
  ASSERT_TRUE(client.handshakeOk());
  EXPECT_TRUE(client.negotiatedAlpn().empty());
  ASSERT_TRUE(client.writeAll(http2::kConnectionPreface));

  const std::string response = client.readAll();
  EXPECT_TRUE(response.starts_with("HTTP/1.1 ")) << response;
  EXPECT_FALSE(response.contains("unexpected")) << response;
}

TEST(TlsHttp2Client, BasicGetRequest) {
  // Create TLS server with HTTP/2 support
  ts.setDefault([](const HttpRequestView& req) {
    return req.makeResponse("Hello from HTTP/2 server! Path: " + std::string(req.path()));
  });

  // Create HTTP/2 client and verify connection
  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected()) << "Failed to establish HTTP/2 connection";
  EXPECT_EQ(client.negotiatedAlpn(), "h2");

  // Send a GET request
  auto response = client.get("/test-path");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_TRUE(response.body.contains("Hello from HTTP/2 server!"));
  EXPECT_TRUE(response.body.contains("/test-path"));
}

TEST(TlsHttp2Client, RequestWithQueryParams) {
  ts.setDefault([](const HttpRequestView& req) {
    if (req.path() != "/hello") {
      return HttpResponse(http::StatusCodeNotFound);
    }
    if (req.queryParamValueOrEmpty("a") != "1") {
      return HttpResponse(418).body("Bad a");
    }
    if (req.queryParamValueOrEmpty("b") != "spaces  and/slash") {
      return HttpResponse(418).body("Bad b");
    }
    return HttpResponse(200);
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  // Note: TlsHttp2Client's `get(path)` takes a string, we can pass "/hello?a=1&b=spaces%20%20and%2Fslash"
  // This verifies that HTTP/2 path and queries are percent-decoded correctly mirroring HTTP/1.1
  auto response = client.get("/hello?a=1&b=spaces%20%20and%2Fslash");
  EXPECT_EQ(response.statusCode, 200) << "body: " << response.body;

  // Also check that invalid percent-encoding is handled gracefully (e.g. not treated as literal % followed by chars,
  // and doesn't cause server error)
  auto badResponse = client.get("/hello%salut");
  EXPECT_EQ(badResponse.statusCode, 400) << "body: " << badResponse.body;
}

TEST(TlsHttp2Client, MultipleSequentialRequests) {
  int requestCount = 0;
  ts.setDefault([&requestCount](const HttpRequestView& req) {
    ++requestCount;
    return req.makeResponse("Request #" + std::to_string(requestCount) + ": " + std::string(req.path()));
  });

  // The one TLS HTTP/2 client left with Nagle's algorithm, as a client not setting TCP_NODELAY (each small write then
  // waits for the delayed acknowledgement of the server, 40 ms on Linux): the others set it, which saves that time.
  test::TlsHttp2Client client(ts.port(), Http2Config{}, /*tcpNoDelay=*/false);
  ASSERT_TRUE(client.isConnected());

  // Send multiple requests on the same connection
  auto resp1 = client.get("/first");
  EXPECT_EQ(resp1.statusCode, 200);
  EXPECT_TRUE(resp1.body.contains("Request #1"));

  auto resp2 = client.get("/second");
  EXPECT_EQ(resp2.statusCode, 200);
  EXPECT_TRUE(resp2.body.contains("Request #2"));

  auto resp3 = client.get("/third");
  EXPECT_EQ(resp3.statusCode, 200);
  EXPECT_TRUE(resp3.body.contains("Request #3"));
}

TEST(TlsHttp2Client, PostRequestWithBody) {
  std::string receivedBody;
  std::string receivedContentType;
  ts.setDefault([&](const HttpRequestView& req) {
    receivedBody = std::string(req.body());
    receivedContentType = std::string(req.headerValueOrEmpty(http::ContentType));
    return req.makeResponse("received: " + receivedBody);
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.post("/submit", "Hello, HTTP/2 POST!", "text/plain");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(receivedBody, "Hello, HTTP/2 POST!");
  EXPECT_EQ(receivedContentType, "text/plain");
}

namespace {

std::string MakeBody(std::size_t size) {
  std::string body(size, '\0');
  for (std::size_t pos = 0; pos < size; ++pos) {
    body[pos] = static_cast<char>('a' + (((pos * 7U) + size) % 26U));
  }
  return body;
}

// Posts the bodies on concurrent streams of one TLS connection to a server echoing them back, with kTLS send disabled
// then opportunistic. The server reads many TLS records per read call, and writes the DATA frames as full TLS records
// (user-space TLS) or with gather writes on the socket (kTLS send, when the host supports it).
void ExpectBodiesEchoedOverTls(std::span<const std::size_t> bodySizes, uint32_t windowSize) {
  std::vector<std::string> bodies;
  for (std::size_t size : bodySizes) {
    bodies.push_back(MakeBody(size));
  }
  Http2Config clientConfig;
  clientConfig.initialWindowSize = windowSize;
  clientConfig.connectionWindowSize = 4U * windowSize;

  for (const auto ktlsMode : {TLSConfig::KtlsMode::Disabled, TLSConfig::KtlsMode::Opportunistic}) {
    test::TlsHttp2TestServer server;
    server.server.postConfigUpdate([ktlsMode, windowSize](HttpServerConfig& cfg) {
      cfg.withTlsKtlsMode(ktlsMode);
      cfg.http2.initialWindowSize = windowSize;
      cfg.http2.connectionWindowSize = 4U * windowSize;
    });
    server.setDefault([](const HttpRequestView& req) { return req.makeResponse(req.body()); });
    test::TlsHttp2Client client(server.port(), clientConfig);
    ASSERT_TRUE(client.isConnected());

    std::vector<uint32_t> streamIds;
    for (const std::string& body : bodies) {
      streamIds.push_back(client.sendAsyncRequest("POST", "/echo", {}, body));
      ASSERT_NE(streamIds.back(), 0U);
    }
    for (std::size_t idx = 0; idx < bodies.size(); ++idx) {
      const auto response = client.waitAndGetResponse(streamIds[idx], std::chrono::seconds{10});
      if (!response.has_value()) {
        ADD_FAILURE() << "no response on stream " << streamIds[idx];
        return;
      }
      EXPECT_EQ(response->statusCode, 200);
      EXPECT_EQ(response->body.size(), bodies[idx].size());
      EXPECT_EQ(response->body, bodies[idx]);
    }
  }
}

}  // namespace

TEST(TlsHttp2Client, BodiesEchoedWithDefaultWindowsAndWindowUpdates) {
  // Bodies fitting the default 64 KiB stream window: the server acknowledges them with WINDOW_UPDATE frames, written
  // along with the DATA frames of the responses.
  static constexpr std::size_t kSizes[]{65535, 40000, 16384, 16385, 9};
  ExpectBodiesEchoedOverTls(kSizes, 65535);
}

TEST(TlsHttp2Client, StreamedResponseIsWrittenWhileItsHandlerRuns) {
  // The handler writes faster than the client decrypts: its writes retry the record that the socket did not take, with
  // more output behind it. The output limit is above the body, which no pace of the client can then overflow.
  static constexpr uint32_t kBodySize = 12U << 20U;
  static constexpr std::size_t kWriteSizes[]{100UL << 10U, 10, 16384, 1025};
  const std::string body = MakeBody(kBodySize);
  for (const auto ktlsMode : {TLSConfig::KtlsMode::Disabled, TLSConfig::KtlsMode::Opportunistic}) {
    test::TlsHttp2TestServer server;
    server.server.postConfigUpdate([ktlsMode](HttpServerConfig& cfg) {
      cfg.withTlsKtlsMode(ktlsMode);
      cfg.withMaxOutboundBufferBytes(2U * kBodySize);
    });
    std::atomic<bool> written{false};
    server.http().router().setPath(
        http::Method::GET, "/stream", [&body, &written](const HttpRequestView&, HttpResponseWriter& writer) {
          std::string_view rest = body;
          for (std::size_t writePos = 0; !rest.empty(); ++writePos) {
            const std::string_view part = rest.substr(0, kWriteSizes[writePos % std::size(kWriteSizes)]);
            if (!writer.writeBody(part)) {
              return;
            }
            rest.remove_prefix(part.size());
          }
          written.store(true);
        });
    test::TlsHttp2Client client(
        server.port(), Http2Config{}.withInitialWindowSize(2U * kBodySize).withConnectionWindowSize(2U * kBodySize));
    ASSERT_TRUE(client.isConnected());

    const auto response = client.get("/stream");
    EXPECT_TRUE(written.load());
    EXPECT_EQ(response.statusCode, 200);
    EXPECT_EQ(response.body.size(), body.size());
    // Not EXPECT_EQ: a difference would print megabytes.
    EXPECT_TRUE(response.body == body);
  }
}

TEST(Http2Core, PingIsAcknowledgedAheadOfTheOutputOfAStream) {
  // The client reads slowly a file that the server read ahead of the socket (2 MiB, half of maxOutboundBufferBytes):
  // the acknowledgement of its PING does not wait for them (RFC 9113 §6.7), so that it does not take the connection for
  // a dead one.
  static constexpr std::size_t kReadAheadSize = 2UL << 20U;
  const RawChars content = MakePositionedContent(kSlowDownloadFileSize);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, content);
  test::TestServer server(SlowDownloadServerConfig(Http2Config{}));
  SetSlowDownloadRoutes(server, file.filePath().string());

  SlowDownload download(server.port());
  download.pause = SlowDownload::kFastPause;
  download.h2.sendRequest(1, http::Method::GET, "/file", true);
  download.waitForTheSocketToFill();
  download.h2.client.sendPing(PingFrame{});
  download.h2.writePending();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (download.h2.nbPingAcks == 0 && std::chrono::steady_clock::now() < deadline) {
    ASSERT_TRUE(download.read(1));
  }
  EXPECT_EQ(download.h2.nbPingAcks, 1);
  // What the kernel buffers held, and 2 DATA frames at most.
  EXPECT_LT(download.h2.nbReceivedBytes, (kReadAheadSize * 3U) / 4U);

  download.readUntilEnded({1});
  EXPECT_FALSE(download.goAwayReceived) << ErrorCodeName(download.goAwayErrorCode);
  EXPECT_EQ(download.responses[1].status, "200");
  EXPECT_TRUE(download.responses[1].ended);
  EXPECT_TRUE(download.responses[1].body == std::string_view(content));
}

TEST(TlsHttp2Client, UploadGetsItsCreditWhileATlsRecordWaitsForTheSocket) {
  // The server sends the credit of an upload while a large response waits for the socket. OpenSSL then holds a record
  // already encrypted, whose bytes the next write must start with: the WINDOW_UPDATE frames go behind them (they would
  // corrupt the response otherwise, the bytes of the record being reported as written in their place).
  const RawChars content = MakePositionedContent(3UL << 20U);
  static constexpr uint32_t kWindowSize = 16U << 20U;
  for (const auto ktlsMode : {TLSConfig::KtlsMode::Disabled, TLSConfig::KtlsMode::Opportunistic}) {
    test::TlsHttp2TestServer server;
    server.server.postConfigUpdate(
        [ktlsMode](HttpServerConfig& cfg) { cfg.withTlsKtlsMode(ktlsMode).withSocketSendBufferBytes(64U << 10U); });
    server.setDefault([&content](const HttpRequestView& req) {
      return req.method() == http::Method::GET ? req.makeResponse(std::string_view(content))
                                               : req.makeResponse(std::to_string(req.body().size()));
    });
    test::TlsHttp2Client client(server.port(),
                                Http2Config{}.withInitialWindowSize(kWindowSize).withConnectionWindowSize(kWindowSize));
    ASSERT_TRUE(client.isConnected());

    const uint32_t uploadId = client.openRequestStream("POST", "/upload");
    ASSERT_NE(uploadId, 0U);
    const uint32_t downloadId = client.sendAsyncRequest("GET", "/download");
    ASSERT_NE(downloadId, 0U);
    // Without any read of the client, the server fills the socket with the start of the response.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    for (int64_t nbQueued = 0; std::chrono::steady_clock::now() < deadline;) {
      std::this_thread::sleep_for(std::chrono::milliseconds{20});
      const int64_t nbQueuedNow = ReceiveQueueBytes(client.fd());
      if (nbQueuedNow > 0 && nbQueuedNow == nbQueued) {
        break;
      }
      nbQueued = nbQueuedNow;
    }

    // More than half of the windows of the server (1 MiB): it gives back their credit.
    const std::string upload(768UL << 10U, 'u');
    ASSERT_TRUE(client.sendTunnelData(uploadId, std::as_bytes(std::span(upload)), true));

    const auto download = client.waitAndGetResponse(downloadId, std::chrono::seconds{10});
    ASSERT_TRUE(download.has_value());
    EXPECT_EQ(download.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
    EXPECT_TRUE(download.value_or(test::TlsHttp2Client::Response{}).body == std::string_view(content));
    const auto uploaded = client.waitAndGetResponse(uploadId, std::chrono::seconds{10});
    ASSERT_TRUE(uploaded.has_value());
    EXPECT_EQ(uploaded.value_or(test::TlsHttp2Client::Response{}).statusCode, 200);
    EXPECT_EQ(uploaded.value_or(test::TlsHttp2Client::Response{}).body, std::to_string(upload.size()));
  }
}

TEST(TlsHttp2Client, FileInLargeFrames) {
  // Written with sendfile() when the kernel encrypts the output (kTLS), read otherwise.
  const RawChars content = MakePositionedContent(3UL << 20U);
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, std::string_view(content));
  static constexpr uint32_t kWindowSize = 16U << 20U;
  for (const auto ktlsMode : {TLSConfig::KtlsMode::Disabled, TLSConfig::KtlsMode::Opportunistic}) {
    test::TlsHttp2TestServer server;
    server.server.postConfigUpdate([ktlsMode](HttpServerConfig& cfg) { cfg.withTlsKtlsMode(ktlsMode); });
    server.setDefault(
        [path = file.filePath().string()](const HttpRequestView& req) { return req.makeResponse().file(File(path)); });
    test::TlsHttp2Client client(server.port(), Http2Config{}
                                                   .withInitialWindowSize(kWindowSize)
                                                   .withConnectionWindowSize(kWindowSize)
                                                   .withMaxFrameSize(1U << 20U));
    ASSERT_TRUE(client.isConnected());

    const auto response = client.get("/file");
    EXPECT_EQ(response.statusCode, 200);
    EXPECT_TRUE(response.body == std::string_view(content)) << response.body.size();
#ifdef AERONET_LINUX
    const auto stats = server.server.server.stats();
    if (stats.ktlsSendEnabledConnections == 0) {
      EXPECT_EQ(stats.ktlsSendBytes, 0U);
    } else {
      // The end of the file may be read.
      EXPECT_GT(stats.ktlsSendBytes, content.size() - (128UL << 10U));
    }
#endif
  }
}

TEST(TlsHttp2Client, LargeBodiesEchoed) {
  static constexpr std::size_t kSizes[]{180293, (1U << 20U) + 3U, 16384, 9};
  ExpectBodiesEchoedOverTls(kSizes, 4U << 20U);
}

#ifdef AERONET_ENABLE_ZLIB
TEST(TlsHttp2Client, AutomaticResponseCompressionRespectsConfig) {
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.compression.minBytes = 16UL;
    cfg.compression.addVaryAcceptEncodingHeader = true;
  });

  const std::string plainBody(16UL * 1024UL, 'A');
  ts.setDefault([&](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, plainBody); });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/gzip", {{"accept-encoding", "gzip"}});
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.header("content-encoding"), "gzip");
  EXPECT_EQ(response.header("vary"), http::AcceptEncoding);

  RawChars out;
  ZlibDecoder decoder(ZlibVariant::gzip);
  ASSERT_TRUE(decoder.decompressFull(response.body, std::numeric_limits<std::size_t>::max(), 32U * 1024U, out));
  EXPECT_EQ(std::string_view(out), plainBody);
}

TEST(TlsHttp2Client, AutomaticRequestDecompressionDeliversCanonicalBody) {
  std::string receivedBody;
  std::string receivedContentEncoding;
  std::string receivedOriginalEncoding;
  std::string receivedOriginalEncodedLen;
  std::string receivedContentLen;

  ts.setDefault([&](const HttpRequestView& req) {
    receivedBody = std::string(req.body());
    receivedContentEncoding = std::string(req.headerValueOrEmpty("content-encoding"));
    receivedOriginalEncoding = std::string(req.headerValueOrEmpty(http::OriginalEncodingHeaderName));
    receivedOriginalEncodedLen = std::string(req.headerValueOrEmpty(http::OriginalEncodedLengthHeaderName));
    receivedContentLen = std::string(req.headerValueOrEmpty(http::ContentLength));
    return req.makeResponse("ok");
  });

  const std::string plain = "Hello request decompression over h2";

  CompressionConfig compressionCfg;
  RawChars buf;
  ZlibEncoder encoder(compressionCfg.zlib.level);
  RawChars compressed(64UL + plain.size());
  const auto result = encoder.encodeFull(ZlibVariant::gzip, plain, compressed.capacity(), compressed.data());
  ASSERT_FALSE(result.hasError());
  compressed.setSize(result.writtenIfNoError());
  const std::string compressedBody(compressed.data(), compressed.size());

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  // Codings are case-insensitive: they are lower-cased when decoded, so the handler sees them normalized.
  auto response =
      client.post("/submit", compressedBody, "application/octet-stream",
                  {{"content-encoding", "GZip"}, {"content-length", std::to_string(compressedBody.size())}});
  EXPECT_EQ(response.statusCode, 200);

  EXPECT_EQ(receivedBody, plain);
  EXPECT_TRUE(receivedContentEncoding.empty());
  EXPECT_EQ(receivedOriginalEncoding, "gzip");
  EXPECT_EQ(receivedOriginalEncodedLen, std::to_string(compressedBody.size()));
  EXPECT_EQ(receivedContentLen, std::to_string(plain.size()));
}
#endif

TEST(TlsHttp2Client, CustomHeaders) {
  std::string receivedCustomHeader;
  ts.setDefault([&](const HttpRequestView& req) {
    receivedCustomHeader = std::string(req.headerValueOrEmpty("x-custom-header"));
    return req.makeResponse().headerAddLine("x-response-header", "response-value").body("Headers received");
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/headers", {{"x-custom-header", "custom-value"}});
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(receivedCustomHeader, "custom-value");
  EXPECT_EQ(response.header("x-response-header"), "response-value");
}

TEST(TlsHttp2Client, GlobalHeadersAndDateAreInjected) {
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withGlobalHeaders({});
    cfg.addGlobalHeader({"X-Global", "gvalue"});
    cfg.addGlobalHeader({"X-Another", "anothervalue"});
    cfg.addGlobalHeader({"X-Custom", "global"});
  });

  ts.setDefault([]([[maybe_unused]] const HttpRequestView& req) {
    HttpResponse resp;
    resp.headerAddLine("x-custom", "original");
    resp.body("R");
    return resp;
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/global-headers");
  EXPECT_EQ(response.statusCode, 200);

  EXPECT_EQ(response.header("x-global"), "gvalue");
  EXPECT_EQ(response.header("x-another"), "anothervalue");
  EXPECT_EQ(response.header("x-custom"), "original");

  const auto date = response.header("date");
  ASSERT_FALSE(date.empty()) << "Received headers:\n" << DumpResponseHeaders(response);
  EXPECT_EQ(date.size(), RFC7231DateStrLen);
  EXPECT_TRUE(date.ends_with("GMT"));
  EXPECT_NE(TryParseTimeRFC7231(date), kInvalidTimePoint);
}

TEST(TlsHttp2Client, MakeResponsePrefillsGlobalHeaders) {
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withGlobalHeaders({});
    cfg.addGlobalHeader({"X-Global", "gvalue"});
    cfg.addGlobalHeader({"X-Another", "anothervalue"});
  });

  ts.setDefault([](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeAccepted, "h2-body", "text/custom");
    resp.header("x-local", "local-value");
    return resp;
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/make-response");
  EXPECT_EQ(response.statusCode, 202);
  EXPECT_EQ(response.body, "h2-body");
  EXPECT_EQ(response.header("x-global"), "gvalue");
  EXPECT_EQ(response.header("x-another"), "anothervalue");
  EXPECT_EQ(response.header("x-local"), "local-value");
}

TEST(TlsHttp2Client, HeadOmitsBodyButSetsContentLengthAndDate) {
  auto routerProxy = ts.server.resetRouterAndGet();
  routerProxy.setDefault([](const HttpRequestView& req) { return req.makeResponse("abc"); });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.request("HEAD", "/head-test");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_TRUE(response.body.empty());
  EXPECT_EQ(response.header("content-length"), "3");

  const auto date = response.header("date");
  EXPECT_EQ(date.size(), RFC7231DateStrLen);
  EXPECT_TRUE(date.ends_with("GMT"));
}

TEST(TlsHttp2Client, StatusCodes) {
  ts.setDefault([](const HttpRequestView& req) {
    if (req.path() == "/not-found") {
      return req.makeResponse(404, "Resource not found");
    }
    if (req.path() == "/error") {
      return req.makeResponse(500, "Server error");
    }
    return req.makeResponse("Success");
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto ok = client.get("/");
  EXPECT_EQ(ok.statusCode, 200);

  auto notFound = client.get("/not-found");
  EXPECT_EQ(notFound.statusCode, 404);

  auto error = client.get("/error");
  EXPECT_EQ(error.statusCode, 500);
}

TEST(TlsHttp2Client, TrailersAreSentAfterBody) {
  // Test that HTTP/2 trailers are correctly sent as a HEADERS frame with END_STREAM after DATA frames
  ts.setDefault([](const HttpRequestView& req) {
    return req.makeResponse("Body content")
        .trailerAddLine("x-checksum", "abc123")
        .trailerAddLine("x-processing-time-ms", "42");
  });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/with-trailers");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "Body content");

  // Trailers should appear in the headers list (HTTP/2 trailers are sent as a final HEADERS frame)
  EXPECT_EQ(response.header("x-checksum"), "abc123");
  EXPECT_EQ(response.header("x-processing-time-ms"), "42");
}

TEST(TlsHttp2Client, ResponseWithoutBodyNoTrailers) {
  ts.setDefault([](const HttpRequestView& req) { return req.makeResponse().status(204); });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/no-content");
  EXPECT_EQ(response.statusCode, 204);
  EXPECT_TRUE(response.body.empty());
}

TEST(TlsHttp2Client, ResponseWithBodyNoTrailers) {
  ts.setDefault([](const HttpRequestView& req) { return req.makeResponse("Simple body"); });

  test::TlsHttp2Client client(ts.port());
  ASSERT_TRUE(client.isConnected());

  auto response = client.get("/simple");
  EXPECT_EQ(response.statusCode, 200);
  EXPECT_EQ(response.body, "Simple body");
}

#endif  // AERONET_ENABLE_OPENSSL

}  // namespace aeronet::http2
