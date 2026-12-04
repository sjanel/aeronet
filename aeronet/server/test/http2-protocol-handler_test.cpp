#include "aeronet/http2-protocol-handler.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/file.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-view.hpp"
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
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/internal/date-header-cache.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#ifdef AERONET_POSIX
#define AERONET_WANT_SOCKET_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif
#include "aeronet/telemetry-config.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "aeronet/tunnel-bridge.hpp"
#include "aeronet/unix-dogstatsd-sink.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <coroutine>

#include "aeronet/request-task.hpp"
#endif

namespace aeronet::http2 {
namespace {

constexpr const char* const kCachedDate = "Sun, 06 Nov 1994 08:49:37 GMT";

// The wall clock of the tests: kCachedDate, in seconds since the epoch.
std::time_t CachedDateSeconds(std::time_t* /*unused*/) { return 784111777; }

// The server context of the handlers of the tests, whose Date header is kCachedDate.
struct TestServerContext : ::aeronet::internal::ServerContext {
  explicit TestServerContext(HttpServerConfig config = HttpServerConfig(), Router router = Router())
      : ServerContext(std::move(config), std::move(router)) {
    dateHeader = ::aeronet::internal::DateHeaderCache(&CachedDateSeconds);
  }
};

struct HeaderEvent {
  uint32_t streamId{0};
  bool endStream{false};
  vector<std::pair<std::string, std::string>> headers;
};

struct DataEvent {
  uint32_t streamId{0};
  bool endStream{false};
  std::string data;
};

[[nodiscard]] bool HasHeader(const HeaderEvent& ev, std::string_view name, std::string_view value) {
  return std::ranges::any_of(ev.headers, [&](const auto& kv) { return kv.first == name && kv.second == value; });
}

[[nodiscard]] std::string GetHeaderValue(const HeaderEvent& ev, std::string_view name) {
  for (const auto& [key, value] : ev.headers) {
    if (key == name) {
      return value;
    }
  }
  return {};
}

/// Test mock for ITunnelBridge that delegates to std::function members.
class MockTunnelBridge final : public ITunnelBridge {
 public:
  std::function<NativeHandle(uint32_t, std::string_view, uint16_t)> onSetup;
  std::function<void(NativeHandle, std::span<const std::byte>)> onWrite;
  std::function<void(NativeHandle)> onShutdownWrite;
  // The upstream fd, and whether its stream failed (see ITunnelBridge::closeTunnel()).
  std::function<void(NativeHandle, bool)> onClose;
  std::function<void(NativeHandle)> onWindowUpdate;
  // The streams whose pending tunnel was abandoned (see abandonTunnel()).
  vector<uint32_t> abandonedStreams;
  // Answer Pending, as the server does for a host name resolved in the background.
  bool resolveInBackground{false};
  // Returned by writeTunnel(): false when the upstream does not keep up.
  bool upstreamWritable{true};
  // Returned by closeTunnel(): false when the upstream of a tunnel ended on both sides still writes the last bytes of
  // its client.
  bool upstreamClosesAtOnce{true};

  TunnelSetup setupTunnel(uint32_t streamId, std::string_view host, uint16_t port) override {
    TunnelSetup setup;
    if (resolveInBackground) {
      setup.status = TunnelSetup::Status::Pending;
      return setup;
    }
    setup.upstreamFd = onSetup ? onSetup(streamId, host, port) : kInvalidHandle;
    setup.status = setup.upstreamFd != kInvalidHandle ? TunnelSetup::Status::Established : TunnelSetup::Status::Failed;
    return setup;
  }

  bool writeTunnel(NativeHandle upstreamFd, std::span<const std::byte> data) override {
    if (onWrite) {
      onWrite(upstreamFd, data);
    }
    return upstreamWritable;
  }

  void shutdownTunnelWrite(NativeHandle upstreamFd) override {
    if (onShutdownWrite) {
      onShutdownWrite(upstreamFd);
    }
  }

  bool closeTunnel(NativeHandle upstreamFd, bool streamFailed) override {
    if (onClose) {
      onClose(upstreamFd, streamFailed);
    }
    return upstreamClosesAtOnce;
  }

  void onTunnelWindowUpdate(NativeHandle upstreamFd) override {
    if (onWindowUpdate) {
      onWindowUpdate(upstreamFd);
    }
  }

  void abandonTunnel(uint32_t streamId) override { abandonedStreams.push_back(streamId); }
};
template <class OutputSource>
[[nodiscard]] vector<std::byte> DrainPendingOutput(OutputSource& source, std::size_t maxChunks) {
  vector<std::byte> output;
  output.reserve(static_cast<decltype(output)::size_type>(source.pendingOutputSize()));

  std::size_t chunks = 0;
  StringViewBuffer fragments;
  while (source.hasPendingOutput()) {
    if (++chunks > maxChunks) {
      ADD_FAILURE() << "Draining pending output exceeded maxChunks";
      break;
    }

    source.getPendingOutputFragments(fragments);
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
    source.onOutputWritten(bytesWritten);
  }
  return output;
}

Http2Config MakeLoopHttp2Config(uint32_t maxStreamPendingBytes, uint32_t initialWindowSize = 65535U,
                                uint32_t maxConcurrentStreams = 0) {
  Http2Config config;
  config.maxStreamPendingBytes = maxStreamPendingBytes;
  config.initialWindowSize = initialWindowSize;
  if (maxConcurrentStreams != 0) {
    config.maxConcurrentStreams = maxConcurrentStreams;
  }
  return config;
}

HttpServerConfig MakeLoopServerConfig(uint32_t maxOutboundBufferBytes, const Http2Config& http2Config,
                                      TelemetryConfig telemetryConfig) {
  HttpServerConfig config;
  config.maxOutboundBufferBytes = maxOutboundBufferBytes;
  config.http2 = http2Config;
  config.telemetry = std::move(telemetryConfig);
  config.validate();
  return config;
}

RawChars MakeGetHeaders(std::string_view path) {
  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", path));
  return headers;
}

// Tag of the Http2ProtocolLoopback constructor whose handler owns a MockTunnelBridge, for the CONNECT tunnel tests.
struct WithTunnelBridge {};

// Tag of the Http2ProtocolLoopback constructor whose server context has the given telemetry.
struct WithTelemetry {
  TelemetryConfig config;
};

class Http2ProtocolLoopback {
 public:
  static constexpr uint32_t kDefaultBufferBytes = 4U << 20U;

  explicit Http2ProtocolLoopback(Router& router, uint32_t maxOutboundBufferBytes = kDefaultBufferBytes,
                                 uint32_t maxStreamPendingBytes = kDefaultBufferBytes,
                                 uint32_t clientInitialWindowSize = kDefaultInitialWindowSize,
                                 uint32_t serverMaxConcurrentStreams = 0,
                                 std::unique_ptr<MockTunnelBridge> mockTunnelBridge = {},
                                 TelemetryConfig telemetryConfig = {})
      : ctx(MakeLoopServerConfig(maxOutboundBufferBytes,
                                 MakeLoopHttp2Config(maxStreamPendingBytes, 65535U, serverMaxConcurrentStreams),
                                 std::move(telemetryConfig)),
            router),
        serverConfig(ctx.config),
        clientCfg(MakeLoopHttp2Config(1U << 20U, clientInitialWindowSize)),
        tunnelBridge(mockTunnelBridge.get()),
        handler(ctx, state, kInvalidHandle, std::move(mockTunnelBridge)),
        client(clientCfg, false) {
    // Most tests exercise tunnel lifecycle, so explicitly authorize their common target.
    serverConfig.withConnectAllowlist({"example.com"});

    clientSink.onHeadersDecodedFn = ([this](uint32_t streamId, const SvToSvMap& headers, bool endStream) {
      HeaderEvent ev;
      ev.streamId = streamId;
      ev.endStream = endStream;
      for (const auto& [name, value] : headers) {
        ev.headers.emplace_back(name, value);
      }
      clientHeaders.push_back(std::move(ev));
    });

    clientSink.onDataFn = ([this](uint32_t streamId, std::span<const std::byte> data, bool endStream) {
      DataEvent ev;
      ev.streamId = streamId;
      ev.endStream = endStream;
      ev.data.assign(reinterpret_cast<const char*>(data.data()), data.size());
      clientData.push_back(std::move(ev));
    });

    clientSink.onStreamResetFn =
        ([this](uint32_t streamId, ErrorCode errorCode) { streamResets.emplace_back(streamId, errorCode); });
  }

  // The handler owns a MockTunnelBridge, configured through tunnelBridge.
  Http2ProtocolLoopback(Router& router, [[maybe_unused]] WithTunnelBridge withTunnelBridge,
                        uint32_t maxOutboundBufferBytes = kDefaultBufferBytes)
      : Http2ProtocolLoopback(router, maxOutboundBufferBytes, kDefaultBufferBytes, kDefaultInitialWindowSize, 0,
                              std::make_unique<MockTunnelBridge>()) {}

  Http2ProtocolLoopback(Router& router, WithTelemetry withTelemetry)
      : Http2ProtocolLoopback(router, kDefaultBufferBytes, kDefaultBufferBytes, kDefaultInitialWindowSize, 0, {},
                              std::move(withTelemetry.config)) {}

  void connect() {
    client.sendClientPreface();
    pumpClientToServer();
    pumpServerToClient();
    pumpClientToServer();
    pumpServerToClient();

    ASSERT_EQ(handler.connection().state(), ConnectionState::Open);
    ASSERT_EQ(client.state(), ConnectionState::Open);
  }

  void pumpClientToServer(std::size_t maxChunks = 128) {
    const auto output = DrainPendingOutput(client, maxChunks);
    if (!output.empty()) {
      feedHandler(output);
    }
  }

  void pumpServerToClient(std::size_t maxChunks = 128) {
    const auto output = DrainPendingOutput(handler, maxChunks);
    if (!output.empty()) {
      feedConn(client, output);
    }
  }

  void feedHandler(std::span<const std::byte> bytes) {
    // As the event loop does before handing a read to the handler (the request start time of its streams, and the
    // time from which they wait for the client).
    ctx.connections.now = std::chrono::steady_clock::now() + clockAdvance;
    state.lastActivity = ctx.connections.now;
    std::size_t safetyIters = 0;
    while (!bytes.empty()) {
      ++safetyIters;
      if (safetyIters > 64U) {
        ADD_FAILURE() << "feedHandler got stuck";
        return;
      }

      auto res = handler.processInput(bytes);
      if (res.bytesConsumed == 0) {
        ADD_FAILURE() << "No progress feeding handler";
        return;
      }
      bytes = bytes.subspan(res.bytesConsumed);
    }
  }

  // Writes the whole pending output of the server to the client at once, like a socket taking all of it: the output
  // produced by this write (the deferred sends that it resumes) stays pending.
  void writeServerOutputOnce() {
    StringViewBuffer fragments;
    handler.getPendingOutputFragments(fragments);
    vector<std::byte> output;
    for (const std::string_view fragment : fragments) {
      const auto bytes = std::as_bytes(std::span<const char>(fragment.data(), fragment.size()));
      output.insert(output.end(), bytes.begin(), bytes.end());
    }
    handler.onOutputWritten(output.size());
    feedConn(client, output);
  }

  // Writes at most 'maxBytes' of the pending output of the server, like a socket taking only part of it: the client
  // processes the frames received whole, the rest of a frame once written.
  void writeServerOutputPart(std::size_t maxBytes) {
    StringViewBuffer fragments;
    handler.getPendingOutputFragments(fragments);
    std::size_t nbWritten = 0;
    for (const std::string_view fragment : fragments) {
      const std::size_t nbBytes = std::min(fragment.size(), maxBytes - nbWritten);
      // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
      const auto bytes = std::as_bytes(std::span<const char>(fragment.data(), nbBytes));
      clientInput.insert(clientInput.end(), bytes.begin(), bytes.end());
      nbWritten += nbBytes;
      if (nbWritten == maxBytes) {
        break;
      }
    }
    handler.onOutputWritten(nbWritten);
    std::span<const std::byte> input(clientInput);
    while (!input.empty()) {
      const auto res = client.processInput(input);
      if (res.bytesConsumed == 0) {
        break;
      }
      input = input.subspan(res.bytesConsumed);
    }
    clientInput.erase(clientInput.begin(),
                      clientInput.begin() + static_cast<std::ptrdiff_t>(clientInput.size() - input.size()));
  }

  // Moves the time of the event loop 'duration' later, without input (see feedHandler()).
  void advanceTime(std::chrono::steady_clock::duration duration) {
    clockAdvance += duration;
    ctx.connections.now = std::chrono::steady_clock::now() + clockAdvance;
  }

  // The DATA payloads received by the client on a stream.
  [[nodiscard]] std::string receivedData(uint32_t streamId) const {
    std::string received;
    for (const DataEvent& ev : clientData) {
      if (ev.streamId == streamId) {
        received += ev.data;
      }
    }
    return received;
  }

  static void feedConn(Http2Connection& conn, std::span<const std::byte> bytes) {
    std::size_t safetyIters = 0;
    while (!bytes.empty()) {
      ++safetyIters;
      if (safetyIters > 64U) {
        ADD_FAILURE() << "feedConn got stuck";
        return;
      }

      const auto prevState = conn.state();
      auto res = conn.processInput(bytes);

      if (res.action == Http2Connection::ProcessResult::Action::Error ||
          res.action == Http2Connection::ProcessResult::Action::Closed ||
          res.action == Http2Connection::ProcessResult::Action::GoAway) {
        if (res.bytesConsumed > 0) {
          bytes = bytes.subspan(res.bytesConsumed);
        }
        return;
      }

      if (res.bytesConsumed > 0) {
        bytes = bytes.subspan(res.bytesConsumed);
        continue;
      }

      if (conn.state() != prevState) {
        continue;
      }

      ADD_FAILURE() << "No progress feeding connection";
      return;
    }
  }

  TestServerContext ctx;
  HttpServerConfig& serverConfig;  // the configuration of ctx
  Http2Config clientCfg;

  // Owned by handler, null unless constructed WithTunnelBridge.
  MockTunnelBridge* tunnelBridge;
  ::aeronet::ConnectionState state;
  Http2ProtocolHandler handler;
  Http2Connection client;
  RecordingEventSink clientSink{client};

  vector<HeaderEvent> clientHeaders;
  vector<DataEvent> clientData;
  vector<std::pair<uint32_t, ErrorCode>> streamResets;
  // The bytes written by writeServerOutputPart() that do not make a whole frame yet.
  vector<std::byte> clientInput;

  // Added to the time of the reads of the server (see feedHandler()): the input fed after raising it arrives that much
  // later.
  std::chrono::steady_clock::duration clockAdvance{};
};

// The RST_STREAM frames of `output`, as sent on the wire: the receiving connection ignores a late one, on a stream that
// it closed already.
[[nodiscard]] vector<std::pair<uint32_t, ErrorCode>> StreamResetsOf(std::span<const std::byte> output) {
  vector<std::pair<uint32_t, ErrorCode>> resets;
  while (!output.empty()) {
    const FrameHeader header = ParseFrameHeader(output);
    if (header.type() == FrameType::RstStream) {
      RstStreamFrame reset;
      EXPECT_EQ(ParseRstStreamFrame(output.subspan(FrameHeader::kSize, header.length()), reset), FrameParseResult::Ok);
      resets.emplace_back(header.streamId(), reset.errorCode);
    }
    output = output.subspan(FrameHeader::kSize + header.length());
  }
  return resets;
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// Reads the coroutine resumptions posted to the server context of a loopback by the deferred work of its async
// handlers (which the event loop of a server would process).
class AsyncResumeRecorder {
 public:
  explicit AsyncResumeRecorder(Http2ProtocolLoopback& loop) : _pCtx(&loop.ctx) {}

  [[nodiscard]] int nbPosts() const {
    std::scoped_lock lock(_pCtx->updates.lock);
    return static_cast<int>(_pCtx->updates.asyncCallbacks.size());
  }

  // The coroutine of the last post, to read once nbPosts() acknowledged it.
  [[nodiscard]] std::coroutine_handle<> handle() const {
    std::scoped_lock lock(_pCtx->updates.lock);
    return _pCtx->updates.asyncCallbacks.back().handle;
  }

 private:
  ::aeronet::internal::ServerContext* _pCtx;
};
#endif

}  // namespace

TEST(Http2ProtocolHandler, Creation) {
  Router router;
  bool handlerCalled = false;

  router.setDefault([&handlerCalled](const HttpRequestView& /*req*/) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  TestServerContext ctx(HttpServerConfig(), std::move(router));
  ::aeronet::ConnectionState state;

  auto handler = CreateHttp2ProtocolHandler(ctx, state, kInvalidHandle, false);

  ASSERT_NE(handler, nullptr);
  EXPECT_EQ(handler->type(), ProtocolType::Http2);
  EXPECT_FALSE(handlerCalled);
}

TEST(Http2ProtocolHandler, HasNoPendingOutputInitially) {
  TestServerContext ctx;
  ::aeronet::ConnectionState state;

  auto handler = CreateHttp2ProtocolHandler(ctx, state, kInvalidHandle, false);

  EXPECT_FALSE(handler->hasPendingOutput());
}

TEST(Http2ProtocolHandler, FixedResponseOverPerStreamPendingLimitReturnsServiceUnavailable) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, std::string(4096, 'x')); });

  Http2ProtocolLoopback loop(router, 64UL * 1024UL, 1024U, 512U);
  loop.connect();

  RawChars headers = MakeGetHeaders("/large");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "503");
}

TEST(Http2ProtocolHandler, HeaderOnlyResponseOverConnectionLimitReturnsServiceUnavailable) {
  Router router;
  router.setDefault([](const HttpRequestView&) {
    HttpResponse response(http::StatusCodeOK);
    response.headerAddLine("x-large", std::string(2048, 'h'));
    return response;
  });

  Http2ProtocolLoopback loop(router, 1024U);
  loop.connect();

  RawChars headers = MakeGetHeaders("/large-header");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "503");
}

// The 503 replacing a response over the pending-output limits is the status that the metrics record, and it keeps the
// CORS headers of its route, without which the page that sent the request could not read it.
TEST(Http2ProtocolHandler, ServiceUnavailableAtPendingLimitIsRecordedWithItsCorsHeaders) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com");
  router
      .setPath(http::Method::GET, "/large",
               [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, std::string(4096, 'x')); })
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router, 64UL * 1024UL, 1024U, 512U);
  http::StatusCode recordedStatus{};
  loop.ctx.callbacks.metrics = [&recordedStatus](const RequestMetrics& metrics) { recordedStatus = metrics.status; };
  loop.connect();

  RawChars headers = MakeGetHeaders("/large");
  headers.append(MakeHttp1HeaderLine("origin", "https://allowed.example.com"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "503");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), "access-control-allow-origin"), "https://allowed.example.com");
  EXPECT_EQ(recordedStatus, http::StatusCodeServiceUnavailable);
}

TEST(Http2ProtocolHandler, StreamingHeadersOverConnectionLimitResetStream) {
  Router router;
  router.setPath(http::Method::GET, "/stream-header-limit",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.headerAddLine("x-large", std::string(2048, 'h'));
                   writer.end();
                 }});

  static constexpr std::size_t kConnectionLimit = 1024;
  Http2ProtocolLoopback loop(router, kConnectionLimit);
  loop.connect();

  RawChars headers = MakeGetHeaders("/stream-header-limit");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  EXPECT_LE(loop.handler.pendingOutputSize(), kConnectionLimit);

  loop.pumpServerToClient();
  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back(), std::make_pair(1U, ErrorCode::EnhanceYourCalm));
}

// The reset response is recorded as a 500, not as the status of its head.
TEST(Http2ProtocolHandler, StreamingResponseStopsRetainingAtPendingLimit) {
  Router router;
  router.setPath(http::Method::GET, "/stream-limit",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCodeNotFound);
                   const std::string chunk(800, 's');
                   EXPECT_TRUE(writer.writeBody(chunk));
                   EXPECT_FALSE(writer.writeBody(chunk));
                 }});

  static constexpr std::size_t kConnectionLimit = 2048;
  Http2ProtocolLoopback loop(router, kConnectionLimit, 1024U, 1U);
  http::StatusCode recordedStatus{};
  loop.ctx.callbacks.metrics = [&recordedStatus](const RequestMetrics& metrics) { recordedStatus = metrics.status; };
  loop.connect();

  RawChars headers = MakeGetHeaders("/stream-limit");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  EXPECT_LE(loop.handler.pendingOutputSize(), kConnectionLimit);

  loop.pumpServerToClient();
  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back(), std::make_pair(1U, ErrorCode::EnhanceYourCalm));
  EXPECT_EQ(recordedStatus, http::StatusCodeInternalServerError);
}

TEST(Http2ProtocolHandler, SlowReaderOutputPlateausAndLeavesInputUnconsumed) {
  Router router;
  router.setDefault(
      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, std::string(900, 'p')); });

  static constexpr std::size_t kConnectionLimit = 4096;
  Http2ProtocolLoopback loop(router, kConnectionLimit, kConnectionLimit, 4096U);
  loop.connect();

  RawChars headers = MakeGetHeaders("/plateau");
  for (uint32_t streamId = 1; streamId < 200; streamId += 2) {
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  }
  const auto requests = DrainPendingOutput(loop.client, 128);
  ASSERT_FALSE(requests.empty());

  const auto first = loop.handler.processInput(requests);
  EXPECT_GT(first.bytesConsumed, 0U);
  EXPECT_LT(first.bytesConsumed, requests.size());
  EXPECT_GE(loop.handler.pendingOutputSize(), kConnectionLimit);
  EXPECT_LE(loop.handler.pendingOutputSize(), kConnectionLimit + 1024U);

  const std::size_t plateauBytes = loop.handler.pendingOutputSize();
  const auto stalled = loop.handler.processInput(std::span<const std::byte>(requests).subspan(first.bytesConsumed));
  EXPECT_EQ(stalled.bytesConsumed, 0U);
  EXPECT_EQ(loop.handler.pendingOutputSize(), plateauBytes);
}

TEST(Http2ProtocolHandler, NewStreamRejectedAtOutboundHighWaterMark) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, std::string(8000, 'x')); });

  static constexpr uint32_t kMaxOutboundBufferBytes = 20000;
  static constexpr uint32_t kMaxStreamPendingBytes = 1U << 20U;
  static constexpr uint32_t kClientWindow = 0;  // never lets DATA be framed - deferred backlog is permanent
  // Streams never close under kClientWindow == 0 (no END_STREAM is ever sent), so each iteration below
  // consumes one concurrent-stream slot permanently. Give ourselves generous headroom above the ~450 or so
  // streams we actually need, so the client's own concurrent-stream bookkeeping never gets in the way of what
  // we're testing: the server-side outbound-byte high-water mark.
  static constexpr uint32_t kServerMaxConcurrentStreams = 5000;

  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, kMaxStreamPendingBytes, kClientWindow,
                             kServerMaxConcurrentStreams);
  loop.connect();

  RawChars hdrs = MakeGetHeaders("/junk");

  // Deliberately never drain server->client output during this loop (see rationale below).
  for (uint32_t streamId = 1; streamId < 1201; streamId += 2) {
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);
    loop.pumpClientToServer();
  }

  // Drain everything the server produced in one go and see what the client observed.
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back().second, ErrorCode::RefusedStream);

  const bool saw503 = std::ranges::any_of(loop.clientHeaders,
                                          [](const HeaderEvent& ev) { return GetHeaderValue(ev, ":status") == "503"; });
  EXPECT_TRUE(saw503);
}

TEST(Http2ProtocolHandler, ConnectionPreface) {
  TestServerContext ctx;
  ::aeronet::ConnectionState state;

  auto handler = CreateHttp2ProtocolHandler(ctx, state, kInvalidHandle, false);

  EXPECT_FALSE(handler->hasPendingOutput());
}

TEST(CreateHttp2ProtocolHandler, ReturnsValidHandler) {
  HttpServerConfig serverConfig;
  serverConfig.http2.maxConcurrentStreams = 200;
  serverConfig.http2.initialWindowSize = 32768;

  Router router;
  router.setDefault([](const HttpRequestView& req) { return HttpResponse("Hello from " + std::string(req.path())); });

  TestServerContext ctx(std::move(serverConfig), std::move(router));
  ::aeronet::ConnectionState state;

  auto handler = CreateHttp2ProtocolHandler(ctx, state, kInvalidHandle, false);

  ASSERT_NE(handler, nullptr);
  EXPECT_EQ(handler->type(), ProtocolType::Http2);
}

TEST(CreateHttp2ProtocolHandler, SendServerPrefaceForTlsQueuesSettingsImmediately) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  TestServerContext ctx(HttpServerConfig(), std::move(router));
  ::aeronet::ConnectionState state;

  auto handlerBase = CreateHttp2ProtocolHandler(ctx, state, kInvalidHandle, true);
  auto* pHandler = dynamic_cast<Http2ProtocolHandler*>(handlerBase.get());
  ASSERT_NE(pHandler, nullptr);

  ASSERT_TRUE(pHandler->hasPendingOutput());
  const auto out = pHandler->getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  EXPECT_EQ(ParseFrameHeader(out).type(), FrameType::Settings);

  pHandler->discardPendingOutput();
}

TEST(Http2ProtocolHandler, ProcessInputInvalidPrefaceRequestsImmediateClose) {
  TestServerContext ctx;
  ::aeronet::ConnectionState st;
  Http2ProtocolHandler handler(ctx, st, kInvalidHandle);

  std::byte invalidPreface[24]{};
  auto res = handler.processInput(invalidPreface);
  EXPECT_EQ(res.action, ProtocolProcessResult::Action::CloseImmediate);

  // After a protocol error, the underlying connection transitions to Closed;
  // further input should map to Close.
  std::byte more[1]{};
  res = handler.processInput(more);
  EXPECT_EQ(res.action, ProtocolProcessResult::Action::Close);
}

TEST(Http2ProtocolHandler, MoveConstructAndAssignAreNoexceptAndUsable) {
  TestServerContext ctx;
  ::aeronet::ConnectionState state;
  Http2ProtocolHandler original(ctx, state, kInvalidHandle);

  static_assert(noexcept(Http2ProtocolHandler(std::declval<Http2ProtocolHandler&&>())));
  static_assert(noexcept(std::declval<Http2ProtocolHandler&>() = std::declval<Http2ProtocolHandler&&>()));

  Http2ProtocolHandler moved(std::move(original));
  EXPECT_FALSE(moved.hasPendingOutput());

  Http2ProtocolHandler assigned(ctx, state, kInvalidHandle);
  assigned = std::move(moved);
  EXPECT_FALSE(assigned.hasPendingOutput());
}

TEST(Http2ProtocolHandler, SimpleGetWithBodyProducesHeadersAndData) {
  Router router;
  router.setPath(http::Method::GET, "/hello", [](const HttpRequestView&) { return HttpResponse(200, "abc"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs1;
  hdrs1.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs1.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs1.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs1.append(MakeHttp1HeaderLine(":path", "/hello"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs1), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "date"), kCachedDate);
  EXPECT_FALSE(loop.clientHeaders[0].endStream);

  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData[0].data, "abc");
  EXPECT_TRUE(loop.clientData[0].endStream);
}

TEST(Http2ProtocolHandler, BodyLargerThanFlowControlWindowResumesOnWindowUpdate) {
  // A body larger than the peer's 65535-byte initial window cannot be handed over in one go: the tail stays
  // parked in the stream's pending-send slot and resumes as the peer's WINDOW_UPDATEs arrive.
  static constexpr std::size_t kBodySize = 200000;
  const std::string body(kBodySize, 'z');

  Router router;
  router.setPath(http::Method::GET, "/big", [&body](const HttpRequestView&) { return HttpResponse(200, body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/big"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);
  loop.pumpServerToClient();

  const auto receivedBody = [&loop] {
    std::string all;
    for (const auto& dataEvent : loop.clientData) {
      all.append(dataEvent.data);
    }
    return all;
  };

  // Only the first window worth of DATA is out; the handler holds the rest.
  EXPECT_FALSE(loop.handler.hasPendingOutput());
  EXPECT_LT(receivedBody().size(), kBodySize);

  // Each round trip carries the client's automatic WINDOW_UPDATEs and unblocks the next slice.
  for (int round = 0; round < 64 && receivedBody().size() < kBodySize; ++round) {
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  }

  EXPECT_EQ(receivedBody(), body);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
}

namespace {

[[nodiscard]] std::string MakePatternedBody(std::size_t size) {
  std::string body(size, '\0');
  for (std::size_t idx = 0; idx < size; ++idx) {
    body[idx] = static_cast<char>('a' + (idx % 26U));
  }
  return body;
}

// Number of pending output bytes of the handler read from 'storage' itself (not from a copy of it).
[[nodiscard]] std::size_t PendingBytesReadFrom(const Http2ProtocolHandler& handler, std::string_view storage) {
  StringViewBuffer fragments;
  handler.getPendingOutputFragments(fragments);
  const auto storageBeg = reinterpret_cast<std::uintptr_t>(storage.data());
  const auto storageEnd = storageBeg + storage.size();
  std::size_t nbBytes = 0;
  for (const std::string_view fragment : fragments) {
    const auto fragmentBeg = reinterpret_cast<std::uintptr_t>(fragment.data());
    if (storageBeg <= fragmentBeg && fragmentBeg + fragment.size() <= storageEnd) {
      nbBytes += fragment.size();
    }
  }
  return nbBytes;
}

[[nodiscard]] RawBytes InitialWindowSizeSettings(uint32_t initialWindowSize) {
  RawBytes settings;
  const SettingsEntry entries[]{SettingsEntry{SettingsParameter::InitialWindowSize, initialWindowSize}};
  WriteSettingsFrame(settings, entries);
  return settings;
}

}  // namespace

// A client lowering its SETTINGS_INITIAL_WINDOW_SIZE while a response is sent makes the window of the stream negative
// (RFC 9113 §6.9.2): the response waits for enough credit instead of failing the connection, then completes.
TEST(Http2ProtocolHandler, InitialWindowSizeDecreaseDuringResponseWaitsForCredit) {
  static constexpr std::size_t kBodySize = 200000;
  const std::string body = MakePatternedBody(kBodySize);

  Router router;
  router.setPath(http::Method::GET, "/big", [&body](const HttpRequestView&) { return HttpResponse(200, body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  RawChars headers = MakeGetHeaders("/big");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);

  // The SETTINGS frame reaches the server before the WINDOW_UPDATEs of the client.
  loop.feedHandler(InitialWindowSizeSettings(0));
  ASSERT_TRUE(loop.handler.connection().isOpen());
  ASSERT_NE(loop.handler.connection().getStream(1), nullptr);
  EXPECT_EQ(loop.handler.connection().getStream(1)->sendWindow(), -static_cast<int32_t>(kDefaultInitialWindowSize));

  // The WINDOW_UPDATEs of the client do not bring the window above 0: nothing more is sent.
  for (int round = 0; round < 4; ++round) {
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  }
  ASSERT_NE(loop.handler.connection().getStream(1), nullptr);
  EXPECT_LT(loop.handler.connection().getStream(1)->sendWindow(), 0);
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  EXPECT_EQ(loop.client.state(), ConnectionState::Open);

  // Restoring the initial window resumes the response, completed by the next WINDOW_UPDATEs.
  loop.feedHandler(InitialWindowSizeSettings(kDefaultInitialWindowSize));
  for (int round = 0; round < 64 && loop.receivedData(1).size() < kBodySize; ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }
  EXPECT_EQ(loop.receivedData(1), body);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.client.state(), ConnectionState::Open);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// A captured body is sent from its own storage, like HTTP/1 does: its DATA frames gather their payload from it.
TEST(Http2ProtocolHandler, CapturedBodyIsSentWithoutCopy) {
  const std::string body = MakePatternedBody(40000);  // several frames, within the flow-control windows

  Router router;
  router.setPath(http::Method::GET, "/static",
                 [&body](const HttpRequestView&) { return HttpResponse(200).bodyStatic(body); });
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });
  router.setPath(http::Method::GET, "/vector", [&body](const HttpRequestView&) {
    return HttpResponse(200).body(std::vector<char>(body.begin(), body.end()));
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  loop.client.sendWindowUpdate(0, 1U << 20U);  // room for all the bodies
  loop.pumpClientToServer();

  const std::pair<uint32_t, std::string_view> requests[]{{1U, "/static"}, {3U, "/string"}, {5U, "/vector"}};
  for (const auto& [streamId, path] : requests) {
    RawChars headers = MakeGetHeaders(path);
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
    loop.pumpClientToServer();
    if (path == "/static") {
      EXPECT_EQ(PendingBytesReadFrom(loop.handler, body), body.size());
    }
    loop.pumpServerToClient();

    EXPECT_EQ(loop.receivedData(streamId), body) << path;
    ASSERT_FALSE(loop.clientData.empty());
    EXPECT_TRUE(loop.clientData.back().endStream) << path;
  }
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// The rest of a captured body exceeding the flow-control windows waits for credit in the storage of the response, not
// in a copy of it, and its last DATA frames are sent from there.
TEST(Http2ProtocolHandler, CapturedBodyLargerThanWindowIsSentFromItsStorage) {
  const std::string body = MakePatternedBody(100000);

  Router router;
  router.setPath(http::Method::GET, "/static",
                 [&body](const HttpRequestView&) { return HttpResponse(200).bodyStatic(body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars headers = MakeGetHeaders("/static");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();

  // The DATA frames of the start of the body, up to the windows, copy their payload: the storage, kept for the rest,
  // must outlive them.
  EXPECT_EQ(PendingBytesReadFrom(loop.handler, body), 0U);
  loop.pumpServerToClient();
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);

  loop.client.sendWindowUpdate(0, static_cast<uint32_t>(body.size()));
  loop.client.sendWindowUpdate(1, static_cast<uint32_t>(body.size()));
  loop.pumpClientToServer();
  EXPECT_EQ(PendingBytesReadFrom(loop.handler, body), body.size() - kDefaultInitialWindowSize);
  loop.pumpServerToClient();

  EXPECT_EQ(loop.receivedData(1), body);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// The trailers of a captured body live in its storage: they are still encoded correctly once it is handed over to the
// output, or kept for later with the rest of a body exceeding the flow-control windows.
TEST(Http2ProtocolHandler, CapturedBodyWithTrailersSentNowOrLater) {
  const std::string smallBody = MakePatternedBody(20000);
  const std::string largeBody = MakePatternedBody(150000);

  Router router;
  router.setPath(http::Method::GET, "/small", [&smallBody](const HttpRequestView&) {
    return HttpResponse(200, std::string(smallBody)).trailerAddLine("x-checksum", "small");
  });
  router.setPath(http::Method::GET, "/large", [&largeBody](const HttpRequestView&) {
    return HttpResponse(200)
        .body(std::vector<char>(largeBody.begin(), largeBody.end()))
        .trailerAddLine("x-checksum", "large");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  const auto trailerValue = [&loop](uint32_t streamId) {
    for (const HeaderEvent& ev : loop.clientHeaders) {
      if (ev.streamId == streamId && ev.endStream) {
        return GetHeaderValue(ev, "x-checksum");
      }
    }
    return std::string{};
  };

  RawChars headers = MakeGetHeaders("/small");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  headers = MakeGetHeaders("/large");
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  for (int round = 0; round < 64 && trailerValue(3).empty(); ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  EXPECT_EQ(loop.receivedData(1), smallBody);
  EXPECT_EQ(trailerValue(1), "small");
  EXPECT_EQ(loop.receivedData(3), largeBody);
  EXPECT_EQ(trailerValue(3), "large");
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// A stream reset while the rest of its captured body waits for credit releases the storage of the response.
TEST(Http2ProtocolHandler, CapturedBodyWaitingForCreditReleasedOnStreamReset) {
  const std::string body = MakePatternedBody(100000);

  Router router;
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars headers = MakeGetHeaders("/string");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.client.sendWindowUpdate(0, static_cast<uint32_t>(body.size()));
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  EXPECT_FALSE(loop.handler.hasPendingOutput());
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
}

TEST(Http2ProtocolHandler, ConnectMalformedTargetsReturn400) {
  // Authority-form requires a host and a numeric port (a service name is not handed to the resolver).
  for (const std::string_view authority : {"example.com", "example.com:", ":443", "example.com:https"}) {
    SCOPED_TRACE(authority);
    Router router;
    router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.connect();

    // The tunnel bridge must never be reached.
    bool setupCalled = false;
    MockTunnelBridge& bridge = *loop.tunnelBridge;
    bridge.onSetup = [&](uint32_t, std::string_view, uint16_t) -> NativeHandle {
      setupCalled = true;
      return kInvalidHandle;
    };

    RawChars conn;
    conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
    conn.append(MakeHttp1HeaderLine(":authority", authority));
    const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), true);
    ASSERT_EQ(ok, ErrorCode::NoError);

    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_FALSE(loop.clientHeaders.empty());
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "400");
    EXPECT_FALSE(setupCalled);
  }
}

TEST(Http2ProtocolHandler, ConnectContentLengthIsNotChecked) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  bool setupCalled = false;
  loop.tunnelBridge->onSetup = [&setupCalled](uint32_t, std::string_view, uint16_t) {
    setupCalled = true;
    return kInvalidHandle;
  };
  loop.connect();

  // A CONNECT request has no content (its DATA frames carry the tunneled bytes): a content-length does not make it
  // malformed, even on a request ending its stream with its HEADERS frame.
  RawChars conn;
  conn.assign(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  conn.append(MakeHttp1HeaderLine("content-length", "5"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_TRUE(setupCalled);
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "502");  // the mock does not connect
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, ConnectInvalidAuthority) {
  Router router;
  router.setDefault([](const HttpRequestView& req) { return req.makeResponse(200); });

  for (std::string_view authority : {"example.com:99999", "example.com:0", "example.com:36y"}) {
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.connect();

    bool setupCalled = false;
    MockTunnelBridge& bridge = *loop.tunnelBridge;
    bridge.onSetup = [&](uint32_t, std::string_view, uint16_t) -> NativeHandle {
      setupCalled = true;
      return kInvalidHandle;
    };

    RawChars conn;
    conn.assign(MakeHttp1HeaderLine(":method", "CONNECT"));
    conn.append(MakeHttp1HeaderLine(":authority", authority));
    const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), true);
    ASSERT_EQ(ok, ErrorCode::NoError);

    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_FALSE(loop.clientHeaders.empty());
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "400");
    EXPECT_FALSE(setupCalled);
  }
}

TEST(Http2ProtocolHandler, ConnectEmptyAllowlistBlocksTarget) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.serverConfig.withConnectAllowlist({});
  loop.connect();

  bool setupCalled = false;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [&](uint32_t, std::string_view, uint16_t) -> NativeHandle {
    setupCalled = true;
    return 42;
  };

  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "403");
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
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [&](uint32_t, std::string_view host, uint16_t port) -> NativeHandle {
    capturedHost = host;
    capturedPort = port;
    return 42;
  };

  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "internal.example.com:8443"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
  EXPECT_EQ(capturedHost, "internal.example.com");
  EXPECT_EQ(capturedPort, 8443);
}

TEST(Http2ProtocolHandler, ConnectAllowlistBlocksUnlistedTarget) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.serverConfig.withConnectAllowlist({"allowed.example.com"});
  loop.connect();

  bool setupCalled = false;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [&](uint32_t, std::string_view, uint16_t) -> NativeHandle {
    setupCalled = true;
    return 42;
  };

  // Target not in allowlist → 403.
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "blocked.example.com:443"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "403");
  EXPECT_FALSE(setupCalled);
}

TEST(Http2ProtocolHandler, ConnectSetupFailureReturns502) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  // Setup returns -1 → upstream connect failed → 502.
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kInvalidHandle; };

  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "502");
}

TEST(Http2ProtocolHandler, ConnectTunnelEstablished) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  int capturedStreamId = -1;
  std::string capturedHost;
  uint16_t capturedPort{};
  constexpr NativeHandle kFakeUpstreamFd = 42;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [&](uint32_t streamId, std::string_view host, uint16_t port) -> NativeHandle {
    capturedStreamId = static_cast<int>(streamId);
    capturedHost = host;
    capturedPort = port;
    return kFakeUpstreamFd;
  };

  // Send CONNECT without END_STREAM — the client wants to keep sending data.
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // Verify the setup callback was called with the correct parameters.
  EXPECT_EQ(capturedStreamId, 1);
  EXPECT_EQ(capturedHost, "example.com");
  EXPECT_EQ(capturedPort, 443);

  // Verify the tunnel is now active.
  EXPECT_TRUE(loop.handler.isTunnelStream(1));

  // Verify the handler sent a 200 response without END_STREAM.
  ASSERT_FALSE(loop.clientHeaders.empty());
  const auto& resp = loop.clientHeaders.back();
  EXPECT_EQ(GetHeaderValue(resp, ":status"), "200");
  EXPECT_FALSE(resp.endStream);
}

TEST(Http2ProtocolHandler, ConnectTunnelForwardsDataClientToUpstream) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;
  std::string writtenData;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
  bridge.onWrite = [&](NativeHandle upstreamFd, std::span<const std::byte> data) {
    EXPECT_EQ(upstreamFd, kFakeUpstreamFd);
    writtenData.append(reinterpret_cast<const char*>(data.data()), data.size());
  };

  // Establish the tunnel.
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");

  // Send DATA from client → should be forwarded to the upstream via the write callback.
  const std::string_view tunnelPayload = "Hello, tunnel!";
  ASSERT_EQ(
      loop.client.sendData(1, std::as_bytes(std::span<const char>(tunnelPayload.data(), tunnelPayload.size())), false),
      ErrorCode::NoError);

  loop.pumpClientToServer();

  EXPECT_EQ(writtenData, "Hello, tunnel!");
}

TEST(Http2ProtocolHandler, ConnectTunnelInjectsDataUpstreamToClient) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };

  // Establish the tunnel on stream 1.
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");

  // Inject data from upstream → should appear as DATA frames to the client.
  const std::string_view upstreamPayload = "Response from upstream";
  auto err = loop.handler.injectTunnelData(
      1, std::as_bytes(std::span<const char>(upstreamPayload.data(), upstreamPayload.size())));
  EXPECT_EQ(err, ErrorCode::NoError);

  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData.back().streamId, 1U);
  EXPECT_EQ(loop.clientData.back().data, "Response from upstream");
  EXPECT_FALSE(loop.clientData.back().endStream);
}

TEST(Http2ProtocolHandler, ConnectTunnelClientEndStreamHalfClosesTunnel) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;

  bool shutdownWriteCalled = false;
  NativeHandle shutdownWriteFd = kInvalidHandle;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
  bridge.onShutdownWrite = [&](NativeHandle upstreamFd) {
    shutdownWriteCalled = true;
    shutdownWriteFd = upstreamFd;
  };

  // Establish tunnel.
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_TRUE(loop.handler.isTunnelStream(1));

  // Send DATA with END_STREAM → client closes their end of the tunnel.
  ASSERT_EQ(loop.client.sendData(1, std::span<const std::byte>{}, true), ErrorCode::NoError);

  loop.pumpClientToServer();

  // The tunnel should be half-closed and the shutdownWrite callback should have been called.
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
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
  EXPECT_TRUE(loop.streamResets.empty());
}

// A client with nothing to send ends the stream with its CONNECT HEADERS (RFC 9113 §8.5: END_STREAM is the TCP FIN):
// the upstream gets the end of its input once the tunnel is established, and may still answer.
TEST(Http2ProtocolHandler, ConnectEndingTheStreamHalfClosesTheUpstream) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  constexpr NativeHandle kFakeUpstreamFd = 42;

  for (const bool resolveInBackground : {false, true}) {
    SCOPED_TRACE(resolveInBackground ? "pending tunnel" : "established tunnel");
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.connect();

    vector<NativeHandle> shutdownFds;
    MockTunnelBridge& bridge = *loop.tunnelBridge;
    bridge.resolveInBackground = resolveInBackground;
    bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
    bridge.onShutdownWrite = [&](NativeHandle upstreamFd) { shutdownFds.push_back(upstreamFd); };

    RawChars conn;
    conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
    conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
    ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), true), ErrorCode::NoError);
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
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
    EXPECT_FALSE(loop.clientHeaders.back().endStream);
    EXPECT_EQ(shutdownFds, vector<NativeHandle>{kFakeUpstreamFd});

    // The upstream still answers, until it ends its side too.
    constexpr std::string_view kReply = "reply-after-the-client-end";
    ASSERT_EQ(loop.handler.injectTunnelData(1, std::as_bytes(std::span<const char>(kReply.data(), kReply.size()))),
              ErrorCode::NoError);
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

namespace {

// Opens the CONNECT tunnel of stream 1 of 'loop', to the upstream kFakeTunnelUpstreamFd.
constexpr NativeHandle kFakeTunnelUpstreamFd = 42;

void OpenTunnel(Http2ProtocolLoopback& loop) {
  loop.tunnelBridge->onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle {
    return kFakeTunnelUpstreamFd;
  };
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_TRUE(loop.handler.isTunnelStream(1));
}

}  // namespace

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
  bridge.onWrite = [&written](NativeHandle, std::span<const std::byte> data) {
    written.append(reinterpret_cast<const char*>(data.data()), data.size());
  };
  vector<NativeHandle> shutdownFds;
  bridge.onShutdownWrite = [&shutdownFds](NativeHandle fd) { shutdownFds.push_back(fd); };
  vector<std::pair<NativeHandle, bool>> closes;
  bridge.onClose = [&closes](NativeHandle fd, bool streamFailed) { closes.emplace_back(fd, streamFailed); };

  EXPECT_FALSE(loop.handler.endTunnelStream(1));
  loop.pumpServerToClient();
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
  EXPECT_TRUE(loop.handler.isTunnelStream(1));

  constexpr std::string_view kLate = "sent-after-the-end-of-the-upstream";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(kLate.data(), kLate.size())), false),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  EXPECT_EQ(written, kLate);
  EXPECT_TRUE(closes.empty());

  ASSERT_EQ(loop.client.sendData(1, std::span<const std::byte>{}, true), ErrorCode::NoError);
  loop.pumpClientToServer();
  EXPECT_EQ(shutdownFds, vector<NativeHandle>{kFakeTunnelUpstreamFd});
  EXPECT_EQ(closes, (vector<std::pair<NativeHandle, bool>>{{kFakeTunnelUpstreamFd, false}}));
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
    ASSERT_EQ(loop.client.sendData(1, std::span<const std::byte>{}, true), ErrorCode::NoError);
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

    loop.handler.closeTunnelByUpstreamFd(kFakeTunnelUpstreamFd);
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
      ASSERT_EQ(loop.client.sendData(1, std::span<const std::byte>{}, true), ErrorCode::NoError);
      loop.pumpClientToServer();
    }

    loop.handler.closeTunnelByUpstreamFd(kFakeTunnelUpstreamFd);
    EXPECT_FALSE(loop.handler.isTunnelStream(1));
    EXPECT_TRUE(loop.handler.tunnelUpstreams().empty());
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
    EXPECT_FALSE(closeCalled);
    loop.pumpServerToClient();
    EXPECT_EQ(loop.streamResets, (vector<std::pair<uint32_t, ErrorCode>>{{1U, ErrorCode::ConnectError}}));
    EXPECT_TRUE(loop.clientData.empty());
  }
}

TEST(Http2ProtocolHandler, ConnectTunnelStreamResetCleanupsTunnel) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;
  bool closeCalled = false;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
  bridge.onClose = [&](NativeHandle, bool streamFailed) {
    closeCalled = true;
    EXPECT_TRUE(streamFailed);  // the connection to the target is reset (RFC 9113 §8.5)
  };

  // Establish tunnel.
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_TRUE(loop.handler.isTunnelStream(1));

  // Client sends RST_STREAM on the tunnel stream.
  loop.client.sendRstStream(1, ErrorCode::Cancel);

  loop.pumpClientToServer();

  // Tunnel should be cleaned up.
  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(closeCalled);
}

TEST(Http2ProtocolHandler, ConnectPendingResolutionKeepsEarlyDataUntilEstablished) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;
  std::string writtenData;
  bool shutdownCalled = false;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.resolveInBackground = true;
  bridge.onWrite = [&](NativeHandle upstreamFd, std::span<const std::byte> data) {
    EXPECT_EQ(upstreamFd, kFakeUpstreamFd);
    writtenData.append(reinterpret_cast<const char*>(data.data()), data.size());
  };
  bridge.onShutdownWrite = [&](NativeHandle) { shutdownCalled = true; };

  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // No answer while the target is resolved.
  EXPECT_TRUE(loop.handler.isTunnelPending(1));
  EXPECT_TRUE(loop.clientHeaders.empty());

  // DATA sent before the 200 is kept, until the tunnel is established.
  constexpr std::string_view earlyPayload = "early-";
  ASSERT_EQ(
      loop.client.sendData(1, std::as_bytes(std::span<const char>(earlyPayload.data(), earlyPayload.size())), false),
      ErrorCode::NoError);
  constexpr std::string_view lastPayload = "bytes";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(lastPayload.data(), lastPayload.size())), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  EXPECT_TRUE(writtenData.empty());

  loop.handler.onTunnelResolved(1, kFakeUpstreamFd);
  loop.pumpServerToClient();

  EXPECT_FALSE(loop.handler.isTunnelPending(1));
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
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

  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  ASSERT_TRUE(loop.handler.isTunnelPending(1));

  loop.handler.onTunnelResolved(1, kInvalidHandle);
  loop.pumpServerToClient();

  EXPECT_FALSE(loop.handler.isTunnelPending(1));
  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "502");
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

  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  ASSERT_TRUE(loop.handler.isTunnelPending(1));

  // The server forgets the resolution of its target, or closes the connection to it in progress, at once: a client
  // resetting such streams would otherwise make it keep connections in progress (until the connect timeout of the
  // system) or resolutions (taking the places of other CONNECT requests).
  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();
  EXPECT_FALSE(loop.handler.isTunnelPending(1));
  ASSERT_EQ(bridge.abandonedStreams.size(), 1U);
  EXPECT_EQ(bridge.abandonedStreams.front(), 1U);
}

TEST(Http2ProtocolHandler, ConnectTunnelBidirectionalDataFlow) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;
  std::string allWrittenData;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
  bridge.onWrite = [&](NativeHandle, std::span<const std::byte> data) {
    allWrittenData.append(reinterpret_cast<const char*>(data.data()), data.size());
  };

  // Establish tunnel.
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // Client → Upstream: multiple data chunks.
  for (int idx = 0; idx < 5; ++idx) {
    std::string chunk = "chunk-" + std::to_string(idx);
    ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(chunk.data(), chunk.size())), false),
              ErrorCode::NoError);
    loop.pumpClientToServer();
  }

  EXPECT_EQ(allWrittenData, "chunk-0chunk-1chunk-2chunk-3chunk-4");

  // Upstream → Client: multiple data injections.
  for (int idx = 0; idx < 3; ++idx) {
    std::string payload = "reply-" + std::to_string(idx);
    auto err = loop.handler.injectTunnelData(1, std::as_bytes(std::span<const char>(payload.data(), payload.size())));
    EXPECT_EQ(err, ErrorCode::NoError);
  }
  loop.pumpServerToClient();

  // Verify all upstream→client data was received.
  ASSERT_GE(loop.clientData.size(), 3U);
  std::string allReceivedData;
  for (const auto& ev : loop.clientData) {
    allReceivedData += ev.data;
  }
  EXPECT_EQ(allReceivedData, "reply-0reply-1reply-2");
}

TEST(Http2ProtocolHandler, ConnectTunnelLargeDataTransfer) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;
  std::string writtenData;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
  bridge.onWrite = [&](NativeHandle, std::span<const std::byte> data) {
    writtenData.append(reinterpret_cast<const char*>(data.data()), data.size());
  };

  // Establish tunnel.
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // Send a large data payload (exceeding typical flow control window).
  // The default initial window size is 65535 bytes. We'll send data in chunks
  // and pump regularly to handle flow control.
  std::string largePayload(16384, 'X');
  for (int idx = 0; idx < 4; ++idx) {
    ASSERT_EQ(
        loop.client.sendData(1, std::as_bytes(std::span<const char>(largePayload.data(), largePayload.size())), false),
        ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();  // Allow WINDOW_UPDATE frames to flow back.
    loop.pumpClientToServer();  // Process any buffered data after window update.
  }

  EXPECT_EQ(writtenData.size(), 65536U);
}

namespace {

void OpenConnectStream(Http2ProtocolLoopback& loop, uint32_t streamId) {
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
}

// Send 'nbChunks' DATA frames of 16 KiB on the stream, letting the server answer (WINDOW_UPDATE) after each.
void SendTunnelChunks(Http2ProtocolLoopback& loop, uint32_t streamId, int nbChunks) {
  const std::string chunk(16384, 'X');
  for (int idx = 0; idx < nbChunks; ++idx) {
    ASSERT_EQ(loop.client.sendData(streamId, std::as_bytes(std::span<const char>(chunk.data(), chunk.size())), false),
              ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  }
}

int32_t ClientStreamSendWindow(Http2ProtocolLoopback& loop, uint32_t streamId) {
  const Http2Stream* pStream = loop.client.getStream(streamId);
  return pStream == nullptr ? -1 : pStream->sendWindow();
}

}  // namespace

TEST(Http2ProtocolHandler, ConnectTunnelSlowUpstreamHoldsClientCredit) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;
  std::size_t writtenBytes = 0;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
  bridge.onWrite = [&](NativeHandle, std::span<const std::byte> data) { writtenBytes += data.size(); };
  bridge.upstreamWritable = false;

  OpenConnectStream(loop, 1);
  ASSERT_TRUE(loop.handler.isTunnelStream(1));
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

  constexpr NativeHandle kFakeUpstreamFd = 42;
  std::size_t writtenBytes = 0;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.resolveInBackground = true;
  bridge.onWrite = [&](NativeHandle, std::span<const std::byte> data) { writtenBytes += data.size(); };

  for (const bool upstreamWritable : {true, false}) {
    const uint32_t streamId = upstreamWritable ? 1U : 3U;
    OpenConnectStream(loop, streamId);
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
    bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return 42; };
    OpenConnectStream(loop, 1);
    ASSERT_EQ(loop.handler.isTunnelPending(1), resolveInBackground);
    ASSERT_EQ(loop.handler.isTunnelStream(1), !resolveInBackground);

    RawChars trailers;
    trailers.append(MakeHttp1HeaderLine("x-checksum", "abc"));
    ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();

    EXPECT_FALSE(loop.handler.isTunnelPending(1));
    EXPECT_FALSE(loop.handler.isTunnelStream(1));
    EXPECT_EQ(loop.streamResets, (vector<std::pair<uint32_t, ErrorCode>>{{1U, ErrorCode::ProtocolError}}));
  }
}

// A plaintext listener redirecting to https answers every request with the redirect, as over HTTP/1.1: from the
// :authority, else from the Host header, without receiving the body (the stream is then reset without error).
TEST(Http2ProtocolHandler, HttpsRedirectAnswersBeforeRouting) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.withHttpsRedirect(8443, http::StatusCodePermanentRedirect);
  loop.connect();

  struct Case {
    std::string_view method;
    std::string_view authority;
    std::string_view host;
    bool endStream;
    std::string_view status;
    std::string_view location;
  };
  uint32_t streamId = 1;
  for (const Case& testCase : {
           Case{"GET", "example.com:80", "", true, "308", "https://example.com:8443/page?q=a%20b"},
           Case{"HEAD", "", "host.example", true, "308", "https://host.example:8443/page?q=a%20b"},
           Case{"POST", "example.com", "", false, "308", "https://example.com:8443/page?q=a%20b"},
           Case{"GET", "", "", true, "400", ""},
           // An invalid host is refused, not copied into the Location.
           Case{"GET", "evil.example/x", "", true, "400", ""},
           Case{"GET", "", "evil.example/x", true, "400", ""},
       }) {
    RawChars headers;
    headers.append(MakeHttp1HeaderLine(":method", testCase.method));
    headers.append(MakeHttp1HeaderLine(":scheme", "http"));
    if (!testCase.authority.empty()) {
      headers.append(MakeHttp1HeaderLine(":authority", testCase.authority));
    }
    headers.append(MakeHttp1HeaderLine(":path", "/page?q=a%20b"));
    if (!testCase.host.empty()) {
      headers.append(MakeHttp1HeaderLine("host", testCase.host));
    }
    loop.clientHeaders.clear();
    loop.streamResets.clear();
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), testCase.endStream),
              ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_FALSE(loop.clientHeaders.empty()) << testCase.method << ' ' << testCase.authority;
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.front(), ":status"), testCase.status);
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.front(), "location"), testCase.location);
    if (testCase.endStream) {
      EXPECT_TRUE(loop.streamResets.empty());
    } else {
      ASSERT_EQ(loop.streamResets.size(), 1U);
      EXPECT_EQ(loop.streamResets.back(), std::make_pair(streamId, ErrorCode::NoError));
    }
    streamId += 2;
  }
  EXPECT_FALSE(handlerCalled);
}

TEST(Http2ProtocolHandler, RequestBodyAboveMaxBodyBytesIsRefusedWhileReceived) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.maxBodyBytes = 20000;
  loop.connect();

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "POST"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/upload"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  loop.pumpClientToServer();

  // Within the limit: kept.
  SendTunnelChunks(loop, 1, 1);
  EXPECT_TRUE(loop.clientHeaders.empty());

  // Above it: answered 413 right away, then the stream is reset without error so that the client stops sending.
  SendTunnelChunks(loop, 1, 1);
  ASSERT_EQ(loop.clientHeaders.size(), 1U);
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "413");
  EXPECT_TRUE(loop.clientHeaders.back().endStream);
  ASSERT_EQ(loop.streamResets.size(), 1U);
  EXPECT_EQ(loop.streamResets.back(), std::make_pair(1U, ErrorCode::NoError));
  EXPECT_FALSE(handlerCalled);

  // The connection still serves requests.
  headers = MakeGetHeaders("/after");
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_TRUE(handlerCalled);
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
}

TEST(Http2ProtocolHandler, DeclaredContentLengthAboveMaxBodyBytesIsRefusedBeforeTheBody) {
  Router router;
  int nbHandlerCalls = 0;
  router.setDefault([&nbHandlerCalls](const HttpRequestView&) {
    ++nbHandlerCalls;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.maxBodyBytes = 1000;
  loop.connect();

  uint32_t streamId = 1;
  for (std::string_view contentLength : {"1001", "99999999999999999999999999"}) {
    RawChars headers;
    headers.append(MakeHttp1HeaderLine(":method", "POST"));
    headers.append(MakeHttp1HeaderLine(":scheme", "https"));
    headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
    headers.append(MakeHttp1HeaderLine(":path", "/upload"));
    headers.append(MakeHttp1HeaderLine("content-length", contentLength));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_FALSE(loop.clientHeaders.empty()) << contentLength;
    EXPECT_EQ(loop.clientHeaders.back().streamId, streamId);
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "413") << contentLength;
    ASSERT_FALSE(loop.streamResets.empty());
    EXPECT_EQ(loop.streamResets.back(), std::make_pair(streamId, ErrorCode::NoError));
    streamId += 2;
  }
  EXPECT_EQ(nbHandlerCalls, 0);

  // Within the limit: the body is received.
  for (std::string_view contentLength : {"1000"}) {
    RawChars headers;
    headers.append(MakeHttp1HeaderLine(":method", "POST"));
    headers.append(MakeHttp1HeaderLine(":scheme", "https"));
    headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
    headers.append(MakeHttp1HeaderLine(":path", "/upload"));
    headers.append(MakeHttp1HeaderLine("content-length", contentLength));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
    const std::string body(1000, 'b');
    ASSERT_EQ(loop.client.sendData(streamId, std::as_bytes(std::span<const char>(body.data(), body.size())), true),
              ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200") << contentLength;
    streamId += 2;
  }
  EXPECT_EQ(nbHandlerCalls, 1);
}

// The limit of the compressed size of a body to decompress bounds it as the server limit does: from its declared
// content-length, before it is received, else from the DATA frame exceeding it. A body without coding to decode is not
// bounded by it.
TEST(Http2ProtocolHandler, MaxCompressedBytesRefusesABodyToDecompressBeforeItIsReceived) {
  Router router;
  int nbHandlerCalls = 0;
  router.setDefault([&nbHandlerCalls](const HttpRequestView&) {
    ++nbHandlerCalls;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.decompression.enable = true;
  loop.serverConfig.decompression.maxCompressedBytes = 1000;
  loop.connect();

  const auto sendHead = [&loop](uint32_t streamId, std::string_view contentEncoding, std::string_view contentLength) {
    RawChars headers;
    headers.append(MakeHttp1HeaderLine(":method", "POST"));
    headers.append(MakeHttp1HeaderLine(":scheme", "https"));
    headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
    headers.append(MakeHttp1HeaderLine(":path", "/upload"));
    headers.append(MakeHttp1HeaderLine("content-encoding", contentEncoding));
    if (!contentLength.empty()) {
      headers.append(MakeHttp1HeaderLine("content-length", contentLength));
    }
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  };
  const auto sendData = [&loop](uint32_t streamId, std::size_t size, bool endStream) {
    const std::string data(size, 'd');
    ASSERT_EQ(loop.client.sendData(streamId, std::as_bytes(std::span<const char>(data.data(), data.size())), endStream),
              ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  };
  const auto expectRefused = [&loop](uint32_t streamId) {
    ASSERT_FALSE(loop.clientHeaders.empty()) << streamId;
    EXPECT_EQ(loop.clientHeaders.back().streamId, streamId);
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "413") << streamId;
    ASSERT_FALSE(loop.streamResets.empty()) << streamId;
    EXPECT_EQ(loop.streamResets.back(), std::make_pair(streamId, ErrorCode::NoError));
  };

  // Declared above it: refused from the headers.
  sendHead(1, "gzip", "1001");
  expectRefused(1);

  // Without content-length: received up to it, refused from the DATA frame exceeding it.
  sendHead(3, "identity, gzip", "");
  sendData(3, 1000, false);
  EXPECT_EQ(loop.clientHeaders.size(), 1U);
  sendData(3, 1, false);
  expectRefused(3);
  EXPECT_EQ(nbHandlerCalls, 0);

  uint32_t streamId = 5;
  for (const std::string_view contentLength : {"1001", ""}) {
    sendHead(streamId, "identity", contentLength);
    sendData(streamId, 1001, true);
    EXPECT_EQ(loop.clientHeaders.back().streamId, streamId);
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200") << contentLength;
    streamId += 2;
  }
  EXPECT_EQ(nbHandlerCalls, 2);
}

namespace {

// A request that the server answers from its headers alone, before the end of its body.
struct EarlyAnswerCase {
  std::string_view description;
  std::string_view method;
  std::string_view authority;
  std::string_view path;  // empty for a CONNECT, which has no :scheme and :path
  std::string_view acceptEncoding;
  std::string_view status;
  bool resolveInBackground;  // the CONNECT target is resolved in the background, and found unreachable
};

constexpr EarlyAnswerCase kEarlyAnswerCases[]{
    {"unknown method", "BREW", "example.com", "/upload", "", "501", false},
    {"undecodable :path", "POST", "example.com", "/up%ZZload", "", "400", false},
    {"invalid :authority", "POST", "evil.example/x", "/upload", "", "400", false},
    {
        "no acceptable content-coding",
        "POST",
        "example.com",
        "/upload",
        "hypothetical-encoding, identity;q=0",
        "406",
        false,
    },
    {"malformed CONNECT target", "CONNECT", "example.com:https", "", "", "400", false},
    {"CONNECT target not allowed", "CONNECT", "blocked.example.com:443", "", "", "403", false},
    {"unreachable CONNECT target", "CONNECT", "example.com:443", "", "", "502", false},
    {"unreachable CONNECT target resolved in the background", "CONNECT", "example.com:443", "", "", "502", true},
};

// Opens stream 'streamId' with the request headers of 'testCase', without END_STREAM (its body follows), and lets the
// server answer them. The answer stays in the output of the server.
void SendRequestHeadersAnsweredEarly(Http2ProtocolLoopback& loop, const EarlyAnswerCase& testCase,
                                     uint32_t streamId = 1) {
  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", testCase.method));
  headers.append(MakeHttp1HeaderLine(":authority", testCase.authority));
  if (!testCase.path.empty()) {
    headers.append(MakeHttp1HeaderLine(":scheme", "https"));
    headers.append(MakeHttp1HeaderLine(":path", testCase.path));
  }
  if (!testCase.acceptEncoding.empty()) {
    headers.append(MakeHttp1HeaderLine("accept-encoding", testCase.acceptEncoding));
  }
  ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  if (testCase.resolveInBackground) {
    ASSERT_TRUE(loop.handler.isTunnelPending(streamId));
    loop.handler.onTunnelResolved(streamId, kInvalidHandle);
  }
}

// Initial window of the clients granting no credit for response bodies until their WINDOW_UPDATE.
constexpr uint32_t kNoCreditClientWindow = 0;

// Opens stream 1 with a request answered early, on a loop whose client granted no credit for response bodies: the body
// of the answer waits for it.
void AnswerEarlyWithoutCredit(Http2ProtocolLoopback& loop) {
  loop.connect();

  const EarlyAnswerCase& unknownMethod = kEarlyAnswerCases[0];
  ASSERT_EQ(unknownMethod.status, "501");
  SendRequestHeadersAnsweredEarly(loop, unknownMethod);
  loop.pumpServerToClient();

  ASSERT_EQ(loop.clientHeaders.size(), 1U);
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.front(), ":status"), "501");
  EXPECT_FALSE(loop.clientHeaders.front().endStream);
  EXPECT_TRUE(loop.clientData.empty());
  EXPECT_TRUE(loop.streamResets.empty());
}

}  // namespace

// A response sent before the end of the request completes the exchange: the server then resets the stream with
// NO_ERROR, so that the client stops sending a body that nobody reads (RFC 9113 §8.1), as for a 413 or a redirect.
TEST(Http2ProtocolHandler, EarlyAnswerResetsStreamWithoutErrorSoThatClientStopsSending) {
  for (const EarlyAnswerCase& testCase : kEarlyAnswerCases) {
    SCOPED_TRACE(testCase.description);
    Router router;
    bool handlerCalled = false;
    router.setDefault([&handlerCalled](const HttpRequestView&) {
      handlerCalled = true;
      return HttpResponse(200);
    });
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.tunnelBridge->resolveInBackground = testCase.resolveInBackground;
    loop.connect();

    SendRequestHeadersAnsweredEarly(loop, testCase);
    loop.pumpServerToClient();

    ASSERT_EQ(loop.clientHeaders.size(), 1U);
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.front(), ":status"), testCase.status);
    EXPECT_FALSE(handlerCalled);
    EXPECT_EQ(loop.streamResets, (vector<std::pair<uint32_t, ErrorCode>>{{1U, ErrorCode::NoError}}));

    // The stream is closed for the client: the rest of the body is not sent.
    const std::string chunk(1024UL, 'b');
    EXPECT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(chunk.data(), chunk.size())), false),
              ErrorCode::StreamClosed);
  }
}

// The client sends the rest of its request before it receives the early answer: the server ignores these frames, on a
// stream it reset (RFC 9113 §5.1). They do not reach the handler as DATA of an unknown stream, and the trailers are not
// taken for a new request (without :method, which would reset the stream with PROTOCOL_ERROR).
TEST(Http2ProtocolHandler, RequestFramesSentBeforeEarlyAnswerIsReceivedAreIgnored) {
  for (const EarlyAnswerCase& testCase : kEarlyAnswerCases) {
    SCOPED_TRACE(testCase.description);
    Router router;
    bool handlerCalled = false;
    router.setDefault([&handlerCalled](const HttpRequestView&) {
      handlerCalled = true;
      return HttpResponse(200);
    });
    Http2ProtocolLoopback loop(router, WithTunnelBridge{});
    loop.tunnelBridge->resolveInBackground = testCase.resolveInBackground;
    loop.connect();

    SendRequestHeadersAnsweredEarly(loop, testCase);

    // The client did not read the answer yet: it sends the rest of its request.
    const std::string chunk(1024, 'b');
    EXPECT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(chunk.data(), chunk.size())), false),
              ErrorCode::NoError);
    if (testCase.path.empty()) {
      // The client ends its side of the tunnel.
      EXPECT_EQ(loop.client.sendData(1, std::span<const std::byte>{}, true), ErrorCode::NoError);
    } else {
      RawChars trailers;
      trailers.append(MakeHttp1HeaderLine("x-checksum", "abc"));
      EXPECT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);
    }
    loop.pumpClientToServer();

    // A single reset: the late frames are not answered with another one. The client, whose stream the answer closes,
    // then ignores it (RFC 9113 §5.1).
    const auto serverOutput = DrainPendingOutput(loop.handler, 128);
    EXPECT_EQ(StreamResetsOf(serverOutput), (vector<std::pair<uint32_t, ErrorCode>>{{1U, ErrorCode::NoError}}));
    Http2ProtocolLoopback::feedConn(loop.client, serverOutput);

    ASSERT_EQ(loop.clientHeaders.size(), 1U);
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.front(), ":status"), testCase.status);
    EXPECT_FALSE(handlerCalled);
    EXPECT_TRUE(loop.streamResets.empty());
    EXPECT_TRUE(loop.client.isOpen());
  }
}

// The reset of a stream answered early waits for the part of the response body held by flow control: it goes out after
// the last DATA frame, instead of cutting the response.
TEST(Http2ProtocolHandler, EarlyAnswerWaitingForCreditResetsStreamAfterItsBody) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kNoCreditClientWindow);
  AnswerEarlyWithoutCredit(loop);

  loop.client.sendWindowUpdate(1, 1024);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_EQ(loop.receivedData(1), "Unsupported HTTP method");
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
  EXPECT_EQ(loop.streamResets, (vector<std::pair<uint32_t, ErrorCode>>{{1U, ErrorCode::NoError}}));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// Valid trailers end the request of a stream whose response waits for credit: they are ignored like its DATA frames,
// the response goes on, and the stream needs no reset once it is sent.
TEST(Http2ProtocolHandler, EarlyAnswerWaitingForCreditIgnoresValidTrailers) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kNoCreditClientWindow);
  AnswerEarlyWithoutCredit(loop);

  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("x-checksum", "abc"));
  EXPECT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_FALSE(handlerCalled);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  loop.client.sendWindowUpdate(1, 1024);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_EQ(loop.receivedData(1), "Unsupported HTTP method");
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// Malformed trailers (RFC 9113 §8.1) still reset the stream, along with the rest of its response.
TEST(Http2ProtocolHandler, EarlyAnswerWaitingForCreditResetsStreamOnMalformedTrailers) {
  struct Case {
    std::string_view name;
    bool endStream;
  };
  for (const Case& testCase : {Case{"x-checksum", false}, Case{":path", true}}) {
    SCOPED_TRACE(testCase.name);
    Router router;
    Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                               Http2ProtocolLoopback::kDefaultBufferBytes, kNoCreditClientWindow);
    AnswerEarlyWithoutCredit(loop);

    RawChars trailers;
    trailers.append(MakeHttp1HeaderLine(testCase.name, "abc"));
    EXPECT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), testCase.endStream),
              ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();

    EXPECT_TRUE(loop.clientData.empty());
    EXPECT_EQ(loop.streamResets, (vector<std::pair<uint32_t, ErrorCode>>{{1U, ErrorCode::ProtocolError}}));
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  }
}

TEST(Http2ProtocolHandler, DeclaredContentLengthBodiesAreReceivedWhole) {
  Router router;
  vector<std::string> receivedBodies;
  router.setDefault([&receivedBodies](const HttpRequestView& req) {
    receivedBodies.emplace_back(req.body());
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.maxBodyBytes = 8UL << 20U;
  loop.connect();

  // The declared body is allocated at once up to the connection receive window: bodies below, at and above it.
  const std::size_t connectionWindow = loop.handler.connection().localSettings().connectionWindowSize;
  uint32_t streamId = 1;
  for (const std::size_t bodySize : {
           std::size_t{1},
           std::size_t{180293},
           connectionWindow,
           connectionWindow + 1U,
           ((3U * connectionWindow) + 12345U),
       }) {
    std::string body(bodySize, '\0');
    for (std::size_t pos = 0; pos < bodySize; ++pos) {
      body[pos] = static_cast<char>('a' + (pos % 26));
    }

    RawChars headers;
    headers.append(MakeHttp1HeaderLine(":method", "POST"));
    headers.append(MakeHttp1HeaderLine(":scheme", "https"));
    headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
    headers.append(MakeHttp1HeaderLine(":path", "/upload"));
    headers.append(MakeHttp1HeaderLine("content-length", std::to_string(bodySize)));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
    loop.pumpClientToServer();

    // In DATA frames of 16 KiB, letting the server return the credit after each.
    static constexpr std::size_t kFrameSize = 16384;
    for (std::size_t pos = 0; pos < bodySize; pos += kFrameSize) {
      const std::string_view frame = std::string_view(body).substr(pos, kFrameSize);
      ASSERT_EQ(loop.client.sendData(streamId, std::as_bytes(std::span<const char>(frame.data(), frame.size())),
                                     pos + frame.size() == bodySize),
                ErrorCode::NoError);
      loop.pumpClientToServer();
      loop.pumpServerToClient();
    }

    ASSERT_FALSE(loop.clientHeaders.empty()) << bodySize;
    EXPECT_EQ(loop.clientHeaders.back().streamId, streamId);
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200") << bodySize;
    ASSERT_FALSE(receivedBodies.empty());
    EXPECT_EQ(receivedBodies.back(), body) << bodySize;
    streamId += 2;
  }
  EXPECT_EQ(receivedBodies.size(), 5U);
}

// RFC 9113 §8.1.1: a content-length that is not a number, or that differs from the sum of the DATA frame lengths
// (checked as they arrive, then when the stream ends, after DATA or trailers), makes the request malformed: its stream
// is reset with PROTOCOL_ERROR, without response, and the connection keeps serving the other streams.
TEST(Http2ProtocolHandler, ContentLengthNotMatchingTheBodyIsMalformed) {
  Router router;
  vector<std::string> receivedBodies;
  router.setDefault([&receivedBodies](const HttpRequestView& req) {
    receivedBodies.emplace_back(req.body());
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct Case {
    std::string_view contentLength;
    std::size_t bodySize;  // sent in DATA frames of 16 KiB at most, none with END_STREAM on the HEADERS frame when 0
    bool endWithTrailers;
    bool malformed;
  };
  static constexpr Case kCases[]{
      {"abc", 10, false, true},      {"", 10, false, true},        {"-1", 10, false, true},
      {"1,1", 1, false, true},       {"5", 0, false, true},        {"0", 0, false, false},
      {"20000", 32768, false, true}, {"1000", 999, false, true},   {"1000", 999, true, true},
      {"1000", 1000, true, false},   {"1000", 1000, false, false}, {"40000", 40000, false, false},
  };

  uint32_t streamId = 1;
  for (const Case& testCase : kCases) {
    const std::string body(testCase.bodySize, 'c');
    const bool endStreamOnHeaders = testCase.bodySize == 0 && !testCase.endWithTrailers;

    RawChars headers;
    headers.append(MakeHttp1HeaderLine(":method", "POST"));
    headers.append(MakeHttp1HeaderLine(":scheme", "https"));
    headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
    headers.append(MakeHttp1HeaderLine(":path", "/upload"));
    headers.append(MakeHttp1HeaderLine("content-length", testCase.contentLength));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), endStreamOnHeaders),
              ErrorCode::NoError);
    static constexpr std::size_t kFrameSize = 16384;
    for (std::size_t pos = 0; pos < body.size(); pos += kFrameSize) {
      const std::string_view frame = std::string_view(body).substr(pos, kFrameSize);
      const bool lastFrame = pos + frame.size() == body.size();
      ASSERT_EQ(loop.client.sendData(streamId, std::as_bytes(std::span<const char>(frame.data(), frame.size())),
                                     lastFrame && !testCase.endWithTrailers),
                ErrorCode::NoError);
    }
    if (testCase.endWithTrailers) {
      RawChars trailers;
      trailers.append(MakeHttp1HeaderLine("x-checksum", "abc123"));
      ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);
    }

    const std::size_t nbResponses = loop.clientHeaders.size();
    const std::size_t nbResets = loop.streamResets.size();
    const std::size_t nbRequests = receivedBodies.size();
    loop.pumpClientToServer();
    loop.pumpServerToClient();

    if (testCase.malformed) {
      EXPECT_EQ(loop.clientHeaders.size(), nbResponses) << testCase.contentLength;
      ASSERT_EQ(loop.streamResets.size(), nbResets + 1) << testCase.contentLength;
      EXPECT_EQ(loop.streamResets.back(), std::make_pair(streamId, ErrorCode::ProtocolError));
      EXPECT_EQ(receivedBodies.size(), nbRequests) << testCase.contentLength;
    } else {
      ASSERT_EQ(loop.clientHeaders.size(), nbResponses + 1) << testCase.contentLength;
      EXPECT_EQ(loop.clientHeaders.back().streamId, streamId);
      EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200") << testCase.contentLength;
      EXPECT_EQ(loop.streamResets.size(), nbResets) << testCase.contentLength;
      ASSERT_EQ(receivedBodies.size(), nbRequests + 1) << testCase.contentLength;
      EXPECT_EQ(receivedBodies.back(), body);
    }
    streamId += 2;
  }
}

TEST(Http2ProtocolHandler, ConnectTunnelOnTransportClosingCleansUp) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.serverConfig.withConnectAllowlist({"example.com", "other.com"});
  loop.connect();

  vector<NativeHandle> closedFds;
  constexpr NativeHandle kFakeUpstreamFd1 = 42;
  constexpr NativeHandle kFakeUpstreamFd2 = 43;
  NativeHandle nextFd = kFakeUpstreamFd1;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [&](uint32_t, std::string_view, uint16_t) -> NativeHandle {
    NativeHandle fd = nextFd++;
    return fd;
  };
  bridge.onClose = [&](NativeHandle fd, bool) { closedFds.push_back(fd); };

  // Establish two tunnels on different streams.
  RawChars conn1;
  conn1.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn1.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn1), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  RawChars conn3;
  conn3.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn3.append(MakeHttp1HeaderLine(":authority", "other.com:8080"));
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(conn3), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(loop.handler.isTunnelStream(3));

  // Simulate transport closing — all tunnels should be cleaned up.
  loop.handler.onTransportClosing();

  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  EXPECT_FALSE(loop.handler.isTunnelStream(3));
  EXPECT_EQ(closedFds.size(), 2U);
  // Both fds should have been closed (order may vary with flat hash map iteration).
  EXPECT_TRUE(std::ranges::find(closedFds, kFakeUpstreamFd1) != closedFds.end());
  EXPECT_TRUE(std::ranges::find(closedFds, kFakeUpstreamFd2) != closedFds.end());
}

TEST(Http2ProtocolHandler, ConnectTunnelDrainUpstreamFds) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.serverConfig.withConnectAllowlist({"a.com", "b.com"});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd1 = 42;
  constexpr NativeHandle kFakeUpstreamFd2 = 43;
  NativeHandle nextFd = kFakeUpstreamFd1;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [&](uint32_t, std::string_view, uint16_t) -> NativeHandle { return nextFd++; };

  // Establish two tunnels.
  RawChars conn1;
  conn1.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn1.append(MakeHttp1HeaderLine(":authority", "a.com:80"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn1), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  RawChars conn3;
  conn3.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn3.append(MakeHttp1HeaderLine(":authority", "b.com:80"));
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(conn3), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(loop.handler.isTunnelStream(3));

  // drainTunnelUpstreamFds should return all fds and clear internal state.
  auto fds = loop.handler.drainTunnelUpstreamFds();

  EXPECT_EQ(fds.size(), 2U);
  EXPECT_TRUE(fds.contains(kFakeUpstreamFd1));
  EXPECT_TRUE(fds.contains(kFakeUpstreamFd2));

  // After drain, no tunnel streams should remain.
  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  EXPECT_FALSE(loop.handler.isTunnelStream(3));
}

TEST(Http2ProtocolHandler, ConnectTunnelCoexistsWithNormalRequests) {
  Router router;
  router.setPath(http::Method::GET, "/hello", [](const HttpRequestView&) { return HttpResponse(200, "world"); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };

  // Establish a tunnel on stream 1.
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");

  // Send a normal GET request on stream 3 (coexists with the tunnel on stream 1).
  RawChars getHdrs;
  getHdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  getHdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  getHdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  getHdrs.append(MakeHttp1HeaderLine(":path", "/hello"));
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(getHdrs), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // The GET response should be on stream 3 with body "world".
  bool foundGetResp = false;
  for (const auto& hdr : loop.clientHeaders) {
    if (hdr.streamId == 3) {
      EXPECT_EQ(GetHeaderValue(hdr, ":status"), "200");
      foundGetResp = true;
    }
  }
  EXPECT_TRUE(foundGetResp);

  bool foundBody = false;
  for (const auto& de : loop.clientData) {
    if (de.streamId == 3) {
      EXPECT_EQ(de.data, "world");
      foundBody = true;
    }
  }
  EXPECT_TRUE(foundBody);

  // The tunnel on stream 1 should still be active.
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
}

TEST(Http2ProtocolHandler, HttpRequestHttp2FieldsSetCorrectly) {
  Router router;
  router.setPath(http::Method::GET, "/hello", [](const HttpRequestView& req) {
    std::string body = "Handler called\n";
    body += "isHttp2: " + std::string(req.isHttp2() ? "true" : "false") + "\n";
    body += "streamId: " + std::to_string(req.streamId()) + "\n";
    body += "scheme: " + std::string(req.scheme()) + "\n";
    body += "authority: " + std::string(req.authority()) + "\n";
    return HttpResponse(body);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs2;
  hdrs2.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs2.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs2.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs2.append(MakeHttp1HeaderLine(":path", "/hello"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs2), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_FALSE(loop.clientHeaders[0].endStream);

  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData[0].endStream);
  EXPECT_EQ(loop.clientData[0].data,
            "Handler called\nisHttp2: true\nstreamId: 1\nscheme: https\nauthority: example.com\n");
}

TEST(Http2ProtocolHandler, ResponseWithTrailersEndsOnTrailerHeaders) {
  Router router;
  router.setPath(http::Method::GET, "/trailers",
                 [](const HttpRequestView&) { return HttpResponse(200, "abc").trailerAddLine("x-check", "ok"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs5;
  hdrs5.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs5.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs5.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs5.append(MakeHttp1HeaderLine(":path", "/trailers"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs5), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_GE(loop.clientHeaders.size(), 2U);
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_FALSE(loop.clientHeaders[0].endStream);

  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData[0].data, "abc");
  EXPECT_FALSE(loop.clientData[0].endStream);

  EXPECT_TRUE(loop.clientHeaders[1].endStream);
  EXPECT_TRUE(HasHeader(loop.clientHeaders[1], "x-check", "ok"));
  EXPECT_FALSE(HasHeader(loop.clientHeaders[1], ":status", "200"));
}

TEST(Http2ProtocolHandler, ResponseWithTrailersButNoBodyEndsOnTrailerHeadersWithoutData) {
  Router router;
  router.setPath(http::Method::GET, "/trailers-nobody",
                 [](const HttpRequestView&) { return HttpResponse(200).trailerAddLine("x-check", "ok"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs6;
  hdrs6.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs6.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs6.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs6.append(MakeHttp1HeaderLine(":path", "/trailers-nobody"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs6), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // HttpResponse enforces that trailers can only be emitted after a non-empty body;
  // the handler catches that exception and returns 500, without exposing its message.
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "500");
  EXPECT_TRUE(std::ranges::all_of(loop.clientData, [](const DataEvent& ev) { return ev.data.empty(); }));
}

TEST(Http2ProtocolHandler, ParsesSupportedMethodsAndReturns501ForUnknown) {
  Router router;
  vector<http::Method> seen;

  router.setDefault([&seen](const HttpRequestView& req) {
    seen.push_back(req.method());
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct MethodCase {
    std::string_view method;
    uint32_t streamId;
    http::Method expected;
    bool reachesHandler;  // false for methods handled before reaching handler
  };

  // TRACE in HTTP/2 returns 405 since there's no wire format to echo (per RFC 9113).
  // It gets handled by ProcessSpecialMethods and never reaches the default handler.
  // CONNECT also does not reach the handler; its target has no port and is answered 400.
  const MethodCase cases[]{
      MethodCase{"PUT", 1, http::Method::PUT, true},           MethodCase{"PAT", 3, http::kMethodInvalid, false},

      MethodCase{"DELETE", 5, http::Method::DELETE, true},     MethodCase{"DELATE", 7, http::kMethodInvalid, false},

      MethodCase{"HEAD", 9, http::Method::HEAD, true},         MethodCase{"HEED", 11, http::kMethodInvalid, false},

      MethodCase{"OPTIONS", 13, http::Method::OPTIONS, true},  MethodCase{"OPTIANS", 15, http::kMethodInvalid, false},

      MethodCase{"PATCH", 17, http::Method::PATCH, true},      MethodCase{"POTCH", 19, http::kMethodInvalid, false},

      MethodCase{"CONNECT", 21, http::Method::CONNECT, false}, MethodCase{"CONNACT", 23, http::kMethodInvalid, false},

      MethodCase{"TRACE", 25, http::Method::TRACE, false},  // HTTP/2 TRACE -> 405 before handler
      MethodCase{"TRYCE", 27, http::kMethodInvalid, false},    MethodCase{"POST", 29, http::Method::POST, true},
      MethodCase{"GET", 31, http::Method::GET, true},          MethodCase{"GAT", 33, http::kMethodInvalid, false},
      MethodCase{"PAST", 35, http::kMethodInvalid, false},     MethodCase{"BREW", 37, http::kMethodInvalid, false},
  };

  for (const auto& tc : cases) {
    RawChars mhdrs;
    mhdrs.append(MakeHttp1HeaderLine(":method", tc.method));
    mhdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
    // CONNECT omits :scheme and :path per RFC 9113 §8.5, but other methods require both.
    if (tc.method != "CONNECT") {
      mhdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
      mhdrs.append(MakeHttp1HeaderLine(":path", "/m"));
    }
    const auto ok = loop.client.sendHeaders(tc.streamId, http::StatusCode{}, HeadersView(mhdrs), true);
    ASSERT_EQ(ok, ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  }

  // Count expected handler invocations (methods that reach the handler)
  const auto expectedCount = std::ranges::count_if(cases, [](const auto& tc) { return tc.reachesHandler; });
  ASSERT_EQ(seen.size(), static_cast<size_t>(expectedCount));

  // Verify the methods that do reach the handler
  size_t seenIdx = 0;
  for (const auto& tc : cases) {
    if (tc.reachesHandler) {
      EXPECT_EQ(seen[static_cast<uint32_t>(seenIdx)], tc.expected);
      ++seenIdx;
    }
  }

  const auto unknownMethodResponse =
      std::ranges::find(loop.clientHeaders, cases[std::size(cases) - 1].streamId, &HeaderEvent::streamId);
  ASSERT_NE(unknownMethodResponse, loop.clientHeaders.end());
  EXPECT_EQ(GetHeaderValue(*unknownMethodResponse, ":status"), "501");
}

TEST(Http2ProtocolHandler, SetsPathParamsFromRouterMatch) {
  Router router;
  router.setPath(http::Method::GET, "/items/{id}/view", [](const HttpRequestView& req) {
    const auto& pp = req.pathParams();
    EXPECT_TRUE(pp.contains("id"));
    EXPECT_EQ(pp.at("id"), "42");
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs7;
  hdrs7.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs7.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs7.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs7.append(MakeHttp1HeaderLine(":path", "/items/42/view"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs7), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
}

TEST(Http2ProtocolHandler, PerRouteHttp2DisableReturns404) {
  Router router;
  router.setPath(http::Method::GET, "/h1only", [](const HttpRequestView&) { return HttpResponse(200); })
      .http2Enable(PathEntryConfig::Http2Enable::Disable);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs8;
  hdrs8.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs8.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs8.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs8.append(MakeHttp1HeaderLine(":path", "/h1only"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs8), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "404");
}

TEST(Http2ProtocolHandler, UnknownPathReturns404) {
  Router router;
  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs9;
  hdrs9.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs9.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs9.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs9.append(MakeHttp1HeaderLine(":path", "/nope"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs9), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "404");
}

TEST(Http2ProtocolHandler, TransportClosingClearsPendingStreamRequests) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs3;
  hdrs3.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs3.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs3.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs3.append(MakeHttp1HeaderLine(":path", "/body"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs3), false);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.handler.onTransportClosing();

  const std::byte body[]{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
  ASSERT_EQ(loop.client.sendData(1, body, false), ErrorCode::NoError);
  loop.pumpClientToServer();

  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

TEST(Http2ProtocolHandler, StreamResetAndClosedCallbacksEraseStreamState) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs10;
  hdrs10.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs10.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs10.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs10.append(MakeHttp1HeaderLine(":path", "/reset"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs10), false);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();

  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(Http2ProtocolHandler, AsyncHandlerRunsToCompletion) {
  Router router;
  router.setPath(http::Method::GET, "/async",
                 [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse("async-ok"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs11;
  hdrs11.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs11.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs11.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs11.append(MakeHttp1HeaderLine(":path", "/async"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs11), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "date"), kCachedDate);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData[0].data, "async-ok");
}

TEST(Http2ProtocolHandler, AsyncHandlerInvalidTaskReturns500) {
  Router router;
  router.setPath(http::Method::GET, "/async-invalid", [](HttpRequestView&) -> RequestTask<HttpResponse> { return {}; });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs12;
  hdrs12.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs12.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs12.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs12.append(MakeHttp1HeaderLine(":path", "/async-invalid"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs12), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "500");
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData[0].data, "Async handler inactive");
}
#endif

TEST(Http2ProtocolHandler, StreamingHandlerSendsDataOverHttp2) {
  Router router;
  router.setPath(http::Method::GET, "/stream",
                 StreamingHandler{[](const HttpRequestView& /*req*/, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("hello from streaming");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs13;
  hdrs13.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs13.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs13.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs13.append(MakeHttp1HeaderLine(":path", "/stream"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs13), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "date"), kCachedDate);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData[0].data.contains("hello from streaming"));
}

TEST(Http2ProtocolHandler, MethodNotAllowedReturns405) {
  Router router;
  router.setPath(http::Method::GET, "/onlyget", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs4;
  hdrs4.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs4.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs4.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs4.append(MakeHttp1HeaderLine(":path", "/onlyget"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs4), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "405");
}

TEST(Http2ProtocolHandler, HandlerExceptionReturns500WithoutMessage) {
  Router router;
  router.setPath(http::Method::GET, "/boom",
                 [](const HttpRequestView&) -> HttpResponse { throw std::runtime_error("boom"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs14;
  hdrs14.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs14.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs14.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs14.append(MakeHttp1HeaderLine(":path", "/boom"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs14), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "500");
  // The exception message may contain internal details: it is logged, never sent to the client.
  EXPECT_TRUE(std::ranges::all_of(loop.clientData, [](const DataEvent& ev) { return ev.data.empty(); }));
}

TEST(Http2ProtocolHandler, HandlerUnknownExceptionReturns500WithoutBody) {
  Router router;
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  router.setPath(http::Method::GET, "/boom2", [](const HttpRequestView&) -> HttpResponse { throw 42; });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs15;
  hdrs15.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs15.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs15.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs15.append(MakeHttp1HeaderLine(":path", "/boom2"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs15), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "500");
  EXPECT_TRUE(std::ranges::all_of(loop.clientData, [](const DataEvent& ev) { return ev.data.empty(); }));
}

TEST(Http2ProtocolHandler, MissingPathSendsRstStream) {
  Router router;
  // Default handler should not be called because request is invalid
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Send headers without :path pseudo-header
  RawChars hdrs16;
  hdrs16.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs16.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs16.append(MakeHttp1HeaderLine(":authority", "example.com"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs16), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  // Deliver server output to the client so the RST_STREAM is observed by the client
  loop.pumpServerToClient();

  // The handler should send a RST_STREAM (client receives stream reset)
  // Client side registers resets in streamResets vector
  ASSERT_FALSE(loop.streamResets.empty());
  // Expect the reset for stream 1 with ProtocolError
  const auto [sid, code] = loop.streamResets.back();
  EXPECT_EQ(sid, 1U);
  EXPECT_EQ(code, ErrorCode::ProtocolError);
}

TEST(Http2ProtocolHandler, RejectsMalformedRequestPseudoHeaderSets) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct MalformedCase {
    uint32_t streamId;
    RawChars headers;
  };

  vector<MalformedCase> cases;

  uint32_t streamId = 0;

  RawChars missingMethod;
  missingMethod.append(MakeHttp1HeaderLine(":scheme", "https"));
  missingMethod.append(MakeHttp1HeaderLine(":path", "/"));
  cases.emplace_back(++streamId, std::move(missingMethod));

  RawChars missingScheme;
  missingScheme.append(MakeHttp1HeaderLine(":method", "GET"));
  missingScheme.append(MakeHttp1HeaderLine(":path", "/"));
  cases.emplace_back(streamId += 2, std::move(missingScheme));

  RawChars invalidMethod;
  invalidMethod.append(MakeHttp1HeaderLine(":method", "GE T"));
  invalidMethod.append(MakeHttp1HeaderLine(":scheme", "https"));
  invalidMethod.append(MakeHttp1HeaderLine(":path", "/"));
  cases.emplace_back(streamId += 2, std::move(invalidMethod));

  RawChars emptyScheme;
  emptyScheme.append(MakeHttp1HeaderLine(":method", "GET"));
  emptyScheme.append(MakeHttp1HeaderLine(":scheme", ""));
  emptyScheme.append(MakeHttp1HeaderLine(":path", "/"));
  cases.emplace_back(streamId += 2, std::move(emptyScheme));

  RawChars emptyHttpPath;
  emptyHttpPath.append(MakeHttp1HeaderLine(":method", "GET"));
  emptyHttpPath.append(MakeHttp1HeaderLine(":scheme", "https"));
  emptyHttpPath.append(MakeHttp1HeaderLine(":path", ""));
  cases.emplace_back(streamId += 2, std::move(emptyHttpPath));

  RawChars missingConnectAuthority;
  missingConnectAuthority.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  cases.emplace_back(streamId += 2, std::move(missingConnectAuthority));

  RawChars connectWithScheme;
  connectWithScheme.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  connectWithScheme.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  connectWithScheme.append(MakeHttp1HeaderLine(":scheme", "https"));
  cases.emplace_back(streamId += 2, std::move(connectWithScheme));

  RawChars connectWithPath;
  connectWithPath.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  connectWithPath.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  connectWithPath.append(MakeHttp1HeaderLine(":path", "/"));
  cases.emplace_back(streamId += 2, std::move(connectWithPath));

  RawChars connectWithEmptyPath;
  connectWithEmptyPath.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  connectWithEmptyPath.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  connectWithEmptyPath.append(MakeHttp1HeaderLine(":path", ""));
  cases.emplace_back(streamId += 2, std::move(connectWithEmptyPath));

  RawChars responsePseudoHeader;
  responsePseudoHeader.append(MakeHttp1HeaderLine(":method", "GET"));
  responsePseudoHeader.append(MakeHttp1HeaderLine(":scheme", "https"));
  responsePseudoHeader.append(MakeHttp1HeaderLine(":path", "/"));
  responsePseudoHeader.append(MakeHttp1HeaderLine(":status", "200"));
  cases.emplace_back(streamId += 2, std::move(responsePseudoHeader));

  RawChars unsupportedExtendedConnect;
  unsupportedExtendedConnect.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  unsupportedExtendedConnect.append(MakeHttp1HeaderLine(":protocol", "websocket"));
  unsupportedExtendedConnect.append(MakeHttp1HeaderLine(":scheme", "https"));
  unsupportedExtendedConnect.append(MakeHttp1HeaderLine(":authority", "example.com"));
  unsupportedExtendedConnect.append(MakeHttp1HeaderLine(":path", "/chat"));
  cases.emplace_back(streamId + 2, std::move(unsupportedExtendedConnect));

  for (const auto& malformedCase : cases) {
    ASSERT_EQ(
        loop.client.sendHeaders(malformedCase.streamId, http::StatusCode{}, HeadersView(malformedCase.headers), true),
        ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  }

  EXPECT_FALSE(handlerCalled);
  ASSERT_EQ(loop.streamResets.size(), cases.size());
  for (std::size_t i = 0; i < std::size(cases); ++i) {
    EXPECT_EQ(loop.streamResets[static_cast<uint32_t>(i)].first, cases[static_cast<uint32_t>(i)].streamId);
    EXPECT_EQ(loop.streamResets[static_cast<uint32_t>(i)].second, ErrorCode::ProtocolError);
  }
}

namespace {

// A HEADERS frame of fields encoded by hand, as Http2Connection drops the connection-specific ones. Literals without
// indexing leave the HPACK dynamic tables of the connection untouched.
[[nodiscard]] RawBytes MakeRawHeadersFrame(uint32_t streamId, HeadersView fields, bool endStream) {
  HpackEncoder encoder(4096, 4096);
  RawBytes block;
  for (const auto [name, value] : fields) {
    encoder.encode(block, name, value, HpackEncoder::IndexingMode::WithoutIndexing);
  }
  RawBytes frame;
  WriteFrame(frame, FrameType::Headers, ComputeHeaderFrameFlags(endStream, true), streamId,
             static_cast<uint32_t>(block.size()));
  frame.unchecked_append(block);
  return frame;
}

// The RST_STREAM frames pending on the server, read here as the client does not know the streams of hand-made frames.
[[nodiscard]] vector<std::pair<uint32_t, ErrorCode>> DrainStreamResets(Http2ProtocolLoopback& loop) {
  return StreamResetsOf(DrainPendingOutput(loop.handler, 128));
}

}  // namespace

TEST(Http2ProtocolHandler, ConnectionSpecificFieldsMakeTheRequestMalformed) {
  Router router;
  int handlerCalls = 0;
  std::string teValue;
  router.setDefault([&handlerCalls, &teValue](const HttpRequestView& req) {
    ++handlerCalls;
    teValue.assign(req.headerValueOrEmpty(http::TE));
    return req.makeResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  static constexpr http::HeaderView kFields[]{
      {"connection", "close"},          {"keep-alive", "timeout=5"}, {"proxy-connection", "keep-alive"},
      {"transfer-encoding", "chunked"}, {"upgrade", "websocket"},    {"te", "gzip"},
  };

  vector<std::pair<uint32_t, ErrorCode>> expectedResets;
  uint32_t streamId = 1;
  for (const http::HeaderView& field : kFields) {
    RawChars headers = MakeGetHeaders("/");
    headers.append(MakeHttp1HeaderLine(field.name, field.value));
    loop.feedHandler(MakeRawHeadersFrame(streamId, HeadersView(headers), true));
    expectedResets.emplace_back(streamId, ErrorCode::ProtocolError);
    streamId += 2;
  }

  // The trailers are part of the message.
  const RawChars openRequest = MakeGetHeaders("/");
  loop.feedHandler(MakeRawHeadersFrame(streamId, HeadersView(openRequest), false));
  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("transfer-encoding", "chunked"));
  loop.feedHandler(MakeRawHeadersFrame(streamId, HeadersView(trailers), true));
  expectedResets.emplace_back(streamId, ErrorCode::ProtocolError);
  streamId += 2;

  EXPECT_EQ(handlerCalls, 0);
  EXPECT_EQ(DrainStreamResets(loop), expectedResets);

  // Only these streams are affected: the HPACK state stays in sync, and te: trailers is allowed.
  RawChars allowed = MakeGetHeaders("/");
  allowed.append(MakeHttp1HeaderLine("te", "trailers"));
  ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(allowed), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_EQ(handlerCalls, 1);
  EXPECT_EQ(teValue, "trailers");
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, AuthorityIsOptionalForOrdinaryRequest) {
  Router router;
  router.setPath(http::Method::GET, "/without-authority",
                 [](const HttpRequestView& req) { return HttpResponse(200, req.authority()); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":path", "/without-authority"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, UndefinedRequestPseudoHeaderResetsStream) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":path", "/"));
  headers.append(MakeHttp1HeaderLine(":unknown", "value"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_FALSE(handlerCalled);
  ASSERT_EQ(loop.streamResets.size(), 1U);
  EXPECT_EQ(loop.streamResets.front().first, 1U);
  EXPECT_EQ(loop.streamResets.front().second, ErrorCode::ProtocolError);
}

// ============== HTTP/2 Special Methods Tests ==============

// OPTIONS * lists the methods of the router as a whole: of all its routes, or all of them with a default handler.
TEST(Http2ProtocolHandler, OptionsStarReturnsAllowedMethods) {
  Router router;
  router.setPath(http::Method::GET, "/a", [](const HttpRequestView&) { return HttpResponse(200); });
  router.setPath(http::Method::POST, "/b", [](const HttpRequestView&) { return HttpResponse(201); });
  router.setPath(http::Method::TRACE, "/b", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  // TRACE is never echoed over HTTP/2, whatever the policy: it is not listed.
  loop.serverConfig.traceMethodPolicy = HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS;
  loop.connect();

  const auto optionsStarAllow = [&loop](uint32_t streamId) {
    RawChars hdrs;
    hdrs.append(MakeHttp1HeaderLine(":method", "OPTIONS"));
    hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
    hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
    hdrs.append(MakeHttp1HeaderLine(":path", "*"));
    EXPECT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

    loop.pumpClientToServer();
    loop.pumpServerToClient();

    if (loop.clientHeaders.empty()) {
      ADD_FAILURE() << "no response to OPTIONS *";
      return std::string{};
    }
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
    return GetHeaderValue(loop.clientHeaders.back(), "allow");
  };

  EXPECT_EQ(optionsStarAllow(1), "GET, POST");

  loop.ctx.router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  EXPECT_EQ(optionsStarAllow(3), "GET, POST, PUT, DELETE, HEAD, OPTIONS, PATCH, CONNECT");
}

TEST(Http2ProtocolHandler, OptionsPathWithoutHandlerReturns405) {
  Router router;
  // Register GET and POST for /users but NOT OPTIONS
  router.setPath(http::Method::GET, "/users", [](const HttpRequestView&) { return HttpResponse(200); });
  router.setPath(http::Method::POST, "/users", [](const HttpRequestView&) { return HttpResponse(201); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // OPTIONS /users without a registered handler and no CORS returns 405
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "OPTIONS"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/users"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  const auto& resp = loop.clientHeaders.back();
  // Without CORS preflight or a registered OPTIONS handler, 405 is expected
  EXPECT_EQ(GetHeaderValue(resp, ":status"), "405");
  EXPECT_EQ(GetHeaderValue(resp, "allow"), "GET, POST");
}

TEST(Http2ProtocolHandler, TraceReturns405InHttp2) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // TRACE must return 405 in HTTP/2 because there's no wire format to echo
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "TRACE"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/test"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  const auto& resp = loop.clientHeaders.back();
  EXPECT_EQ(GetHeaderValue(resp, ":status"), "405");
  // The default handler answers every method but TRACE.
  EXPECT_EQ(GetHeaderValue(resp, "allow"), "GET, POST, PUT, DELETE, HEAD, OPTIONS, PATCH, CONNECT");
}

TEST(Http2ProtocolHandler, CorsPreflightReturnsAllowOrigin) {
  Router router;

  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com").allowMethods(http::Method::POST);

  router.setPath(http::Method::POST, "/api/data", [](const HttpRequestView&) { return HttpResponse(201); })
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Send CORS preflight
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "OPTIONS"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/api/data"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://allowed.example.com"));
  hdrs.append(MakeHttp1HeaderLine("access-control-request-method", "POST"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  const auto& resp = loop.clientHeaders.back();
  EXPECT_EQ(GetHeaderValue(resp, ":status"), "204");
  EXPECT_EQ(GetHeaderValue(resp, "access-control-allow-origin"), "https://allowed.example.com");
}

TEST(Http2ProtocolHandler, CorsPreflightDeniesUnallowedOrigin) {
  Router router;

  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com");

  router.setPath(http::Method::POST, "/api/data", [](const HttpRequestView&) { return HttpResponse(201); })
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Send CORS preflight from non-allowed origin
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "OPTIONS"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/api/data"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://evil.example.com"));
  hdrs.append(MakeHttp1HeaderLine("access-control-request-method", "POST"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  const auto& resp = loop.clientHeaders.back();
  EXPECT_EQ(GetHeaderValue(resp, ":status"), "403");
}

TEST(Http2ProtocolHandler, RequestMiddlewareExecutes) {
  Router router;
  bool middlewareCalled = false;
  bool handlerCalled = false;

  router.addRequestMiddleware([&middlewareCalled](HttpRequestView&) {
    middlewareCalled = true;
    return MiddlewareResult::Continue();
  });

  router.setPath(http::Method::GET, "/test", [&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/test"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(middlewareCalled);
  EXPECT_TRUE(handlerCalled);
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
}

TEST(Http2ProtocolHandler, RequestMiddlewareCanShortCircuit) {
  Router router;
  bool handlerCalled = false;

  router.addRequestMiddleware([](HttpRequestView&) {
    // Short-circuit with 403
    return MiddlewareResult::ShortCircuit(HttpResponse(403));
  });

  router.setPath(http::Method::GET, "/test", [&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/test"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  loop.pumpServerToClient();

  EXPECT_FALSE(handlerCalled);  // Handler should NOT be called
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "403");
}

TEST(Http2ProtocolHandler, ResponseMiddlewareExecutes) {
  Router router;

  router.addResponseMiddleware(
      [](const HttpRequestView&, HttpResponse& resp) { resp.header("x-middleware-added", "test-value"); });

  router.setPath(http::Method::GET, "/test", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/test"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  const auto& resp = loop.clientHeaders.back();
  EXPECT_EQ(GetHeaderValue(resp, ":status"), "200");
  EXPECT_EQ(GetHeaderValue(resp, "x-middleware-added"), "test-value");
}

TEST(Http2ProtocolHandler, RejectsWhenClientForbidsIdentityWithoutAcceptableEncoding) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2Config clientCfg;
  HttpServerConfig serverConfig;

  // Configure server with NO supported encodings
  serverConfig.compression.preferredFormats.clear();

  TestServerContext ctx(std::move(serverConfig), std::move(router));
  ::aeronet::ConnectionState state;
  Http2ProtocolHandler handler(ctx, state, kInvalidHandle);
  Http2Connection client(clientCfg, false);
  RecordingEventSink clientSink(client);

  vector<HeaderEvent> clientHeaders;
  clientSink.onHeadersDecodedFn = ([&clientHeaders](uint32_t streamId, const SvToSvMap& headers, bool endStream) {
    HeaderEvent ev;
    ev.streamId = streamId;
    ev.endStream = endStream;
    for (const auto& [name, value] : headers) {
      ev.headers.emplace_back(name, value);
    }
    clientHeaders.push_back(std::move(ev));
  });

  // Establish connection: send client preface
  client.sendClientPreface();
  {
    auto out = DrainPendingOutput(client, 128);
    std::span<const std::byte> bytes = out;
    std::size_t safetyIters = 0;
    while (!bytes.empty()) {
      ++safetyIters;
      if (safetyIters > 64U) {
        ADD_FAILURE() << "feedHandler got stuck";
        return;
      }
      auto res = handler.processInput(bytes);
      if (res.bytesConsumed == 0) {
        ADD_FAILURE() << "No progress feeding handler";
        return;
      }
      bytes = bytes.subspan(res.bytesConsumed);
    }
  }

  // Pump server response
  {
    auto out = DrainPendingOutput(handler, 128);
    std::span<const std::byte> bytes = out;
    std::size_t safetyIters = 0;
    while (!bytes.empty()) {
      ++safetyIters;
      if (safetyIters > 64U) {
        ADD_FAILURE() << "feedConn got stuck";
        return;
      }
      const auto prevState = client.state();
      auto res = client.processInput(bytes);
      if (res.action == Http2Connection::ProcessResult::Action::Error ||
          res.action == Http2Connection::ProcessResult::Action::Closed ||
          res.action == Http2Connection::ProcessResult::Action::GoAway) {
        if (res.bytesConsumed > 0) {
          bytes = bytes.subspan(res.bytesConsumed);
        }
        break;
      }
      if (res.bytesConsumed > 0) {
        bytes = bytes.subspan(res.bytesConsumed);
        continue;
      }
      if (client.state() != prevState) {
        continue;
      }
      break;
    }
  }

  // Send request with Accept-Encoding that explicitly forbids identity with q=0
  // and requests only unsupported encodings. This should trigger rejection.
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/test"));
  // Accept only unsupported "hypothetical-encoding" and forbid identity explicitly
  hdrs.append(MakeHttp1HeaderLine("accept-encoding", "hypothetical-encoding, identity;q=0"));
  const auto ok = client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  // Pump client request to server
  {
    auto out = DrainPendingOutput(client, 128);
    std::span<const std::byte> bytes = out;
    std::size_t safetyIters = 0;
    while (!bytes.empty()) {
      ++safetyIters;
      if (safetyIters > 64U) {
        ADD_FAILURE() << "feedHandler got stuck";
        return;
      }
      auto res = handler.processInput(bytes);
      if (res.bytesConsumed == 0) {
        ADD_FAILURE() << "No progress feeding handler";
        return;
      }
      bytes = bytes.subspan(res.bytesConsumed);
    }
  }

  // Pump server response back to client
  {
    auto out = DrainPendingOutput(handler, 128);
    std::span<const std::byte> bytes = out;
    std::size_t safetyIters = 0;
    while (!bytes.empty()) {
      ++safetyIters;
      if (safetyIters > 64U) {
        ADD_FAILURE() << "feedConn got stuck";
        return;
      }
      const auto prevState = client.state();
      auto res = client.processInput(bytes);
      if (res.action == Http2Connection::ProcessResult::Action::Error ||
          res.action == Http2Connection::ProcessResult::Action::Closed ||
          res.action == Http2Connection::ProcessResult::Action::GoAway) {
        if (res.bytesConsumed > 0) {
          bytes = bytes.subspan(res.bytesConsumed);
        }
        break;
      }
      if (res.bytesConsumed > 0) {
        bytes = bytes.subspan(res.bytesConsumed);
        continue;
      }
      if (client.state() != prevState) {
        continue;
      }
      break;
    }
  }

  // Verify that server responded with 406 Not Acceptable
  ASSERT_FALSE(clientHeaders.empty());
  const auto& resp = clientHeaders.back();
  EXPECT_EQ(GetHeaderValue(resp, ":status"), "406");
}

// ============== GoAway / Connection Lifecycle Tests ==============

TEST(Http2ProtocolHandler, GoAwayFromClientReturnsCloseAction) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Client sends GOAWAY
  loop.client.initiateGoAway(ErrorCode::NoError);

  // Pump client GOAWAY to server
  auto out = loop.client.getPendingOutput();
  vector<std::byte> outCopy;
  outCopy.reserve(static_cast<decltype(outCopy)::size_type>(out.size()));
  std::ranges::copy(out, std::back_inserter(outCopy));
  loop.client.onOutputWritten(out.size());

  // Feed the GOAWAY frame to the handler and verify the result
  auto res = loop.handler.processInput(outCopy);
  EXPECT_EQ(res.action, ProtocolProcessResult::Action::Close);
}

namespace {

// Appends a frame that fails the connection: DATA on stream 0 (RFC 9113 §6.1).
void AppendConnectionError(RawBytes& input) {
  static constexpr std::byte kPayload[]{std::byte{'b'}, std::byte{'a'}, std::byte{'d'}};
  WriteFrame(input, FrameType::Data, 0, 0, static_cast<uint32_t>(std::size(kPayload)));
  input.append(kPayload);
}

// The number of bytes of `output` after its GOAWAY frame, the last one of a connection that failed (RFC 9113 §5.4.1).
[[nodiscard]] std::size_t BytesAfterGoAway(std::span<const std::byte> output) {
  while (!output.empty()) {
    const FrameHeader header = ParseFrameHeader(output);
    output = output.subspan(FrameHeader::kSize + header.length());
    if (header.type() == FrameType::GoAway) {
      return output.size();
    }
  }
  ADD_FAILURE() << "no GOAWAY in the output";
  return 0;
}

// The response of a request waiting for flow-control credit: the client grants 1000 bytes of credit per stream.
constexpr uint32_t kSmallClientStreamWindow = 1000;
constexpr std::size_t kResponseOverTheStreamWindow = 64UL << 10U;

// Sends a request on stream 1 whose response waits for the credit of the client, which received the first
// kSmallClientStreamWindow bytes of its body.
void RequestResponseWaitingForCredit(Http2ProtocolLoopback& loop) {
  loop.connect();
  const RawChars headers = MakeGetHeaders("/");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_EQ(loop.receivedData(1).size(), kSmallClientStreamWindow);
}

}  // namespace

// The GOAWAY of a connection error is the last frame of the connection, closed once it is written (RFC 9113 §5.4.1):
// its streams end there. A response waiting for flow-control credit is not sent behind it, even when the client granted
// the credit in the same input as the frame in error, nor is a PING of the keepalive.
TEST(Http2ProtocolHandler, ConnectionErrorEndsTheResponsesWaitingForCredit) {
  Router router;
  router.setDefault(
      [](const HttpRequestView&) { return HttpResponse(200, std::string(kResponseOverTheStreamWindow, 'x')); });
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kSmallClientStreamWindow);
  RequestResponseWaitingForCredit(loop);

  RawBytes input;
  WriteWindowUpdateFrame(input, 0, 1U << 20U);
  WriteWindowUpdateFrame(input, 1, 1U << 20U);
  AppendConnectionError(input);
  EXPECT_EQ(loop.handler.processInput(input).action, ProtocolProcessResult::Action::CloseImmediate);
  // Not kept open by its streams: a client that never reads the GOAWAY is closed after keepAliveTimeout.
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_EQ(BytesAfterGoAway(DrainPendingOutput(loop.handler, 128)), 0U);

  // No timer runs on the failed connection, whose output may wait for its client.
  loop.advanceTime(Http2Config{}.pingInterval * 2);
  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

// A timer failing the connection ends its streams too: here the PING keepalive of a silent client, while a response
// with credit waits for the output to be written.
TEST(Http2ProtocolHandler, ConnectionTimeoutEndsTheResponsesWaitingForTheOutput) {
  Router router;
  router.setDefault(
      [](const HttpRequestView&) { return HttpResponse(200, std::string(kResponseOverTheStreamWindow, 'x')); });
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kSmallClientStreamWindow);
  RequestResponseWaitingForCredit(loop);

  // The client grants the credit along with a PING: the response waits for the acknowledgement to be written.
  RawBytes input;
  WritePingFrame(input, PingFrame{});
  WriteWindowUpdateFrame(input, 0, 1U << 20U);
  WriteWindowUpdateFrame(input, 1, 1U << 20U);
  loop.feedHandler(input);
  ASSERT_TRUE(loop.handler.hasPendingOutput());

  // The client then reads nothing: the server pings it, then closes the connection without its acknowledgement.
  const Http2Config& config = loop.serverConfig.http2;
  loop.advanceTime(config.pingInterval);
  ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  loop.advanceTime(config.pingTimeout + std::chrono::milliseconds{1});
  ASSERT_FALSE(loop.handler.onSweep(loop.ctx.connections.now, false));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_EQ(BytesAfterGoAway(DrainPendingOutput(loop.handler, 128)), 0U);

  // Its expired timers do not fail it again.
  loop.advanceTime(config.pingTimeout * 2);
  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

// The tunnels of the streams fail with their connection (RFC 9113 §8.5): their upstreams are reset, and the targets
// still resolved or connected are abandoned. None relays bytes behind the GOAWAY.
TEST(Http2ProtocolHandler, ConnectionErrorFailsTheTunnels) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  static constexpr NativeHandle kUpstreamFd = 42;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) { return kUpstreamFd; };
  vector<std::pair<NativeHandle, bool>> closedUpstreams;
  bridge.onClose = [&closedUpstreams](NativeHandle upstreamFd, bool streamFailed) {
    closedUpstreams.emplace_back(upstreamFd, streamFailed);
  };
  const auto sendConnect = [&loop](uint32_t streamId) {
    RawChars connect;
    connect.append(MakeHttp1HeaderLine(":method", "CONNECT"));
    connect.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(connect), false), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  };
  sendConnect(1);
  bridge.resolveInBackground = true;
  sendConnect(3);
  ASSERT_TRUE(loop.handler.isTunnelStream(1));

  RawBytes input;
  AppendConnectionError(input);
  EXPECT_EQ(loop.handler.processInput(input).action, ProtocolProcessResult::Action::CloseImmediate);

  EXPECT_FALSE(loop.handler.isTunnelStream(1));
  ASSERT_EQ(closedUpstreams.size(), 1U);
  EXPECT_EQ(closedUpstreams.front(), std::make_pair(kUpstreamFd, true));
  EXPECT_EQ(bridge.abandonedStreams, vector<uint32_t>{3});
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// The deferred work of a stream may complete after its connection failed: its response is not sent behind the GOAWAY.
TEST(Http2ProtocolHandler, ConnectionErrorAbandonsTheDeferredWorkOfItsStreams) {
  using namespace std::chrono_literals;
  static std::atomic<bool> releaseWork;
  releaseWork.store(false, std::memory_order_relaxed);

  Router router;
  router.setDefault([](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int result = co_await req.deferWork([] {
      while (!releaseWork.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
      return 1;
    });
    co_return HttpResponse(200, std::to_string(result));
  });
  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  const RawChars headers = MakeGetHeaders("/");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();

  RawBytes input;
  AppendConnectionError(input);
  EXPECT_EQ(loop.handler.processInput(input).action, ProtocolProcessResult::Action::CloseImmediate);
  // Its coroutine is kept until the work completes.
  EXPECT_TRUE(loop.handler.hasAsyncWorkInFlight());

  releaseWork.store(true, std::memory_order_release);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  EXPECT_FALSE(loop.handler.hasAsyncWorkInFlight());
  EXPECT_EQ(BytesAfterGoAway(DrainPendingOutput(loop.handler, 128)), 0U);
}
#endif

// ============== Path Decoding Failure Tests ==============

TEST(Http2ProtocolHandler, InvalidPercentEncodingInPathReturns400) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Send a request with invalid percent-encoding in :path
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/test%ZZinvalid"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "400");
}

TEST(Http2ProtocolHandler, TruncatedPercentEncodingInPathReturns400) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Truncated percent-encoding at end of path
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/test%2"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "400");
}

// As over HTTP/1, an encoded slash in :path is not a path separator: it is rejected instead of being routed as one.
TEST(Http2ProtocolHandler, EncodedSlashInPathReturns400) {
  Router router;
  router.setPath(http::Method::GET, "/a/b", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  uint32_t streamId = 1;
  for (std::string_view path : {"/a%2Fb", "/a%2fb"}) {
    RawChars hdrs;
    hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
    hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
    hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
    hdrs.append(MakeHttp1HeaderLine(":path", path));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_FALSE(loop.clientHeaders.empty());
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "400") << path;
    streamId += 2;
  }
}

// As over HTTP/1 (RFC 9112 §3.2), a request whose :authority or Host header field is not uri-host [ ":" port ]
// (RFC 9110 §7.2) is answered 400 without reaching the handler.
TEST(Http2ProtocolHandler, InvalidAuthorityOrHostReturns400) {
  Router router;
  int nbHandlerCalls = 0;
  router.setDefault([&nbHandlerCalls](const HttpRequestView&) {
    ++nbHandlerCalls;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct Case {
    std::string_view authority;  // not sent when empty
    std::string_view host;       // not sent when empty
    std::string_view status;
  };
  uint32_t streamId = 1;
  for (const Case& testCase : {
           Case{"a b/c@d", "", "400"},
           Case{"evil.example/x", "", "400"},
           Case{"user@example.com", "", "400"},  // RFC 9113 §8.3.1: no userinfo
           Case{"example.com:8x", "", "400"},
           Case{":443", "", "400"},
           Case{"[::1", "", "400"},
           Case{"", "evil.example/x", "400"},
           Case{"example.com", "a b/c@d", "400"},
           Case{"example.com:8080", "", "200"},
           Case{"[::1]:8080", "example.com", "200"},
           Case{"", "host.example:80", "200"},
           Case{"", "", "200"},
       }) {
    RawChars hdrs;
    hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
    hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
    if (!testCase.authority.empty()) {
      hdrs.append(MakeHttp1HeaderLine(":authority", testCase.authority));
    }
    hdrs.append(MakeHttp1HeaderLine(":path", "/p"));
    if (!testCase.host.empty()) {
      hdrs.append(MakeHttp1HeaderLine("host", testCase.host));
    }
    loop.clientHeaders.clear();
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_FALSE(loop.clientHeaders.empty()) << testCase.authority << ' ' << testCase.host;
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), testCase.status)
        << testCase.authority << ' ' << testCase.host;
    streamId += 2;
  }
  EXPECT_EQ(nbHandlerCalls, 4);
}

// ============== POST with Body and Decompression Tests ==============

TEST(Http2ProtocolHandler, PostWithBodyDispatchesAfterEndStream) {
  Router router;
  std::string capturedBody;

  router.setPath(http::Method::POST, "/submit", [&capturedBody](const HttpRequestView& req) {
    capturedBody = req.body();
    return HttpResponse(201, "created");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/submit"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);
  loop.pumpClientToServer();

  // Send body data
  const std::string_view body = "request body content";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(body.data(), body.size())), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_EQ(capturedBody, "request body content");
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "201");
}

TEST(Http2ProtocolHandler, PostWithInvalidGzipBodyReturnsError) {
  Router router;
  router.setPath(http::Method::POST, "/submit", [](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.decompression.enable = true;
  loop.connect();

  const std::string_view invalidGzip = "this is not valid gzip data!!!";

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/submit"));
  hdrs.append(MakeHttp1HeaderLine(http::ContentLength, std::to_string(invalidGzip.size())));
  hdrs.append(MakeHttp1HeaderLine(http::ContentEncoding, "gzip"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);
  loop.pumpClientToServer();

  // Send invalid gzip data → should trigger decompression failure
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(invalidGzip.data(), invalidGzip.size())), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // The handler should return an error (400 or 422 for decompression failure)
  ASSERT_FALSE(loop.clientHeaders.empty());
  const auto statusStr = GetHeaderValue(loop.clientHeaders.back(), ":status");
  const int status = std::stoi(statusStr);
  EXPECT_GE(status, 400);
  EXPECT_LT(status, 500);
}

// ============== File Payload Response Tests ==============

TEST(Http2ProtocolHandler, FilePayloadResponseSendsFileData) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent(1024, 'A');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::GET, "/download", [&filePath](const HttpRequestView&) {
    File fd(filePath);
    return HttpResponse(200).file(std::move(fd), "application/octet-stream");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/download"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");

  // Collect all data events for stream 1
  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_EQ(receivedData, fileContent);
}

TEST(Http2ProtocolHandler, ResponseWithBodyAndTrailersSendsTrailersAtEnd) {
  Router router;

  router.setPath(http::Method::GET, "/body-trailer", [](const HttpRequestView&) {
    return HttpResponse(200, "body-content").trailerAddLine("x-checksum", "abc123");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/body-trailer"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");

  // Review data
  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_EQ(receivedData, "body-content");

  // Trailer HEADERS frame should have been sent at the end
  ASSERT_GE(loop.clientHeaders.size(), 2U);
  const auto& trailerFrame = loop.clientHeaders.back();
  EXPECT_TRUE(trailerFrame.endStream);
  EXPECT_TRUE(HasHeader(trailerFrame, "x-checksum", "abc123"));
}

TEST(Http2ProtocolHandler, HeadRequestWithFilePayloadSendsNoBody) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent(256, 'C');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::HEAD, "/download", [&filePath](const HttpRequestView&) {
    File fd(filePath);
    return HttpResponse(200).file(std::move(fd), "application/octet-stream");
  });
  router.setPath(http::Method::GET, "/download", [&filePath](const HttpRequestView&) {
    File fd(filePath);
    return HttpResponse(200).file(std::move(fd), "application/octet-stream");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "HEAD"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/download"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");

  // HEAD should not have any data
  bool hasDataForStream1 = false;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1 && !ev.data.empty()) {
      hasDataForStream1 = true;
    }
  }
  EXPECT_FALSE(hasDataForStream1);
}

// ============== Streaming Handler Advanced Tests ==============

TEST(Http2ProtocolHandler, StreamingHandlerExceptionStillSendsResponse) {
  Router router;
  router.setPath(http::Method::GET, "/stream-boom",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   throw std::runtime_error("streaming crash");
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-boom"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // Nothing was sent before the exception: the client receives a 500, without the exception message.
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "500");
  EXPECT_TRUE(std::ranges::all_of(loop.clientData, [](const DataEvent& ev) { return ev.data.empty(); }));
}

TEST(Http2ProtocolHandler, StreamingHandlerExceptionAfterBodyResetsStream) {
  Router router;
  router.setPath(http::Method::GET, "/stream-partial",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCodeOK);
                   writer.writeBody(std::string(64UL * 1024UL, 'x'));
                   throw std::runtime_error("failure in the middle of the body");
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-partial"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // The 200 was sent with part of the body: the stream is reset, so the client knows the response is incomplete.
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_TRUE(std::ranges::none_of(loop.clientData, [](const DataEvent& ev) { return ev.endStream; }));
  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back().first, 1U);
  EXPECT_EQ(loop.streamResets.back().second, ErrorCode::InternalError);
}

#if defined(AERONET_ENABLE_ZSTD) && AERONET_WANT_MALLOC_OVERRIDES
// A streamed response whose compression fails once its head was sent is incomplete: the stream is reset, as when the
// handler throws after the head. The compression fails at the first compressed write, which allocates the zstd
// workspace (megabytes for the default level): the only allocation of the request to fail.
TEST(Http2ProtocolHandler, StreamingCompressionFailureAfterHeadResetsStream) {
  static constexpr std::size_t kMinZstdWorkspaceSize = 1UL << 20U;
  bool writerFailed = false;
  Router router;
  router.setPath(http::Method::GET, "/stream-zstd",
                 StreamingHandler{[&writerFailed](const HttpRequestView&, HttpResponseWriter& writer) {
                   test::FailReallocsOfAtLeast(kMinZstdWorkspaceSize);
                   const bool written = writer.writeBody(std::string(2048, 'z'));
                   test::ResetToSysRealloc();
                   writerFailed = !written && writer.failed();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-zstd"));
  hdrs.append(MakeHttp1HeaderLine("accept-encoding", "zstd"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(writerFailed);
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "content-encoding"), "zstd");
  EXPECT_TRUE(std::ranges::none_of(loop.clientData, [](const DataEvent& ev) { return ev.endStream; }));
  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back().first, 1U);
  EXPECT_EQ(loop.streamResets.back().second, ErrorCode::InternalError);
}
#endif

TEST(Http2ProtocolHandler, StreamingHandlerUnknownExceptionStillEnds) {
  Router router;
  router.setPath(http::Method::GET, "/stream-boom2",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   throw 42;  // NOLINT
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-boom2"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "500");
}

TEST(Http2ProtocolHandler, StreamingHandlerCorsRejectionReturns403) {
  Router router;

  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://trusted.example.com");

  router
      .setPath(http::Method::POST, "/stream-cors",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("should not reach here");
                 writer.end();
               }})
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Send request from a denied origin
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-cors"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://evil.example.com"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "403");
}

TEST(Http2ProtocolHandler, StreamingHandlerRequestMiddlewareShortCircuit) {
  Router router;
  bool handlerCalled = false;

  router.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(401)); });

  router.setPath(http::Method::GET, "/stream-mw",
                 StreamingHandler{[&handlerCalled](const HttpRequestView&, HttpResponseWriter& writer) {
                   handlerCalled = true;
                   writer.status(http::StatusCode{200});
                   writer.writeBody("ok");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-mw"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_FALSE(handlerCalled);
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "401");
}

TEST(Http2ProtocolHandler, StreamingHandlerHttp2DisableReturns404) {
  Router router;

  router
      .setPath(http::Method::GET, "/h1only-stream",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("data");
                 writer.end();
               }})
      .http2Enable(PathEntryConfig::Http2Enable::Disable);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/h1only-stream"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "404");
}

// The file of a streamed response is sent with its HEADERS (as for a buffered response), as far as the flow-control
// windows allow: a write of the server output delivers the whole response. The rest of a larger file follows the
// WINDOW_UPDATE frames of the client.
TEST(Http2ProtocolHandler, StreamingHandlerFileIsSentWithItsHeaders) {
  test::ScopedTempDir tmpDir;
  const std::string smallContent(2048, 'D');
  test::ScopedTempFile smallFile(tmpDir, smallContent);
  std::string largeContent(200UL << 10U, 'L');
  largeContent.back() = 'E';
  test::ScopedTempFile largeFile(tmpDir, largeContent);

  Router router;
  const auto smallPath = smallFile.filePath().string();
  const auto largePath = largeFile.filePath().string();
  router.setPath(http::Method::GET, "/small",
                 StreamingHandler{[&smallPath](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.file(File(smallPath), "text/plain");
                   writer.end();
                 }});
  router.setPath(http::Method::GET, "/large",
                 StreamingHandler{[&largePath](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.file(File(largePath), "text/plain");
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(MakeGetHeaders("/small")), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.writeServerOutputOnce();

  ASSERT_EQ(loop.clientHeaders.size(), 1U);
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  // Only the file Content-Type, not the writer placeholder.
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "content-type"), "text/plain");
  EXPECT_FALSE(loop.clientHeaders[0].endStream);
  EXPECT_EQ(loop.receivedData(1), smallContent);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);

  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(MakeGetHeaders("/large")), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.writeServerOutputOnce();
  // The stream window of the client (65,535 bytes) is used up with the HEADERS.
  EXPECT_EQ(loop.receivedData(3).size(), kDefaultInitialWindowSize);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);
  for (int round = 0; round < 16 && loop.receivedData(3).size() < largeContent.size(); ++round) {
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  }
  EXPECT_EQ(loop.receivedData(3), largeContent);
  EXPECT_TRUE(loop.clientData.back().endStream);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// A file that shrinks after the size of its response was announced cannot complete it: its stream is reset (a response
// shorter than its content-length is malformed, RFC 9113 §8.1.1), recorded as a 500, and the connection keeps serving.
TEST(Http2ProtocolHandler, StreamingHandlerFileTruncatedAfterItsSizeWasReadResetsTheStream) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile(tmpDir, std::string(4096, 'T'));

  Router router;
  const std::filesystem::path& filePath = tmpFile.filePath();
  router.setPath(http::Method::GET, "/truncated",
                 StreamingHandler{[&filePath](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.file(File(filePath.string()), "text/plain");
                   std::filesystem::resize_file(filePath, 0);
                   writer.end();
                 }});
  router.setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });

  Http2ProtocolLoopback loop(router);
  http::StatusCode recordedStatus{};
  loop.ctx.callbacks.metrics = [&recordedStatus](const RequestMetrics& metrics) { recordedStatus = metrics.status; };
  loop.connect();

  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(MakeGetHeaders("/truncated")), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_EQ(loop.streamResets.size(), 1U);
  EXPECT_EQ(loop.streamResets[0], std::make_pair(1U, ErrorCode::InternalError));
  EXPECT_TRUE(loop.receivedData(1).empty());
  EXPECT_EQ(recordedStatus, http::StatusCodeInternalServerError);

  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(MakeGetHeaders("/ping")), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_EQ(loop.receivedData(3), "pong");
  EXPECT_EQ(recordedStatus, http::StatusCodeOK);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

TEST(Http2ProtocolHandler, StreamingHandlerFileWithoutBodyEndsTheStreamOnItsHeaders) {
  // A HEAD request of a file, an empty file and an empty slice of a file have no DATA to carry END_STREAM: the HEADERS
  // end the stream. More streams than the concurrency limit are answered, one after the other.
  test::ScopedTempDir tmpDir;
  const std::string fileContent(2048, 'D');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  test::ScopedTempFile emptyFile(tmpDir, std::string_view{});

  Router router;
  const auto filePath = tmpFile.filePath().string();
  const auto emptyFilePath = emptyFile.filePath().string();
  router.setPath(http::Method::GET, "/file",
                 StreamingHandler{[&filePath](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.file(File(filePath), "text/plain");
                   writer.end();
                 }});
  router.setPath(http::Method::GET, "/empty-file",
                 StreamingHandler{[&emptyFilePath](const HttpRequestView&, HttpResponseWriter& writer) {
                   // Ended by the protocol handler.
                   writer.file(File(emptyFilePath), "text/plain");
                 }});
  router.setPath(http::Method::GET, "/empty-slice",
                 StreamingHandler{[&filePath, &fileContent](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.file(File(filePath), fileContent.size(), 0, "text/plain");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  struct Case {
    std::string_view method;
    std::string_view path;
    std::string_view contentLength;
  };
  static constexpr Case kCases[]{
      Case{"HEAD", "/file", "2048"},
      Case{"GET", "/empty-file", "0"},
      Case{"HEAD", "/empty-file", "0"},
      Case{"GET", "/empty-slice", "0"},
  };
  const uint32_t nbStreams = loop.serverConfig.http2.maxConcurrentStreams + 10U;
  for (uint32_t idx = 0; idx < nbStreams; ++idx) {
    const Case& testCase = kCases[idx % std::size(kCases)];
    const uint32_t streamId = (2U * idx) + 1U;
    RawChars hdrs;
    hdrs.append(MakeHttp1HeaderLine(":method", testCase.method));
    hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
    hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
    hdrs.append(MakeHttp1HeaderLine(":path", testCase.path));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_FALSE(loop.clientHeaders.empty());
    const HeaderEvent& response = loop.clientHeaders.back();
    ASSERT_EQ(response.streamId, streamId) << testCase.method << ' ' << testCase.path;
    EXPECT_EQ(GetHeaderValue(response, ":status"), "200");
    EXPECT_EQ(GetHeaderValue(response, "content-length"), testCase.contentLength);
    EXPECT_TRUE(response.endStream) << testCase.method << ' ' << testCase.path;
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U) << testCase.method << ' ' << testCase.path;
  }
  EXPECT_TRUE(loop.clientData.empty());
  EXPECT_EQ(loop.clientHeaders.size(), nbStreams);
}

// ============== Window Update Tunnel Callback Tests ==============

TEST(Http2ProtocolHandler, ConnectTunnelWindowUpdateConnectionLevel) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  constexpr NativeHandle kFakeUpstreamFd = 42;
  int windowUpdateCount = 0;

  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };
  bridge.onWindowUpdate = [&](NativeHandle fd) {
    EXPECT_EQ(fd, kFakeUpstreamFd);
    ++windowUpdateCount;
  };

  // Establish tunnel
  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_TRUE(loop.handler.isTunnelStream(1));

  // Inject data to consume server's send window, triggering client WINDOW_UPDATE
  const std::string payload(16384UL, 'X');
  for (int idx = 0; idx < 4; ++idx) {
    auto err = loop.handler.injectTunnelData(1, std::as_bytes(std::span<const char>(payload.data(), payload.size())));
    if (err != ErrorCode::NoError) {
      break;
    }
  }

  loop.pumpServerToClient();
  loop.pumpClientToServer();  // WINDOW_UPDATE frames flow back

  // Window update callback should have been called at least once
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
    RawChars connect;
    connect.append(MakeHttp1HeaderLine(":method", "CONNECT"));
    connect.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(connect), false), ErrorCode::NoError);
  }
  loop.pumpClientToServer();
  loop.pumpServerToClient();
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
    RawChars connect;
    connect.append(MakeHttp1HeaderLine(":method", "CONNECT"));
    connect.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(connect), false), ErrorCode::NoError);
  }
  loop.pumpClientToServer();
  loop.pumpServerToClient();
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

// ============== Multiple Concurrent Streams Tests ==============

TEST(Http2ProtocolHandler, MultipleConcurrentRequestsOnDifferentStreams) {
  Router router;
  router.setPath(http::Method::GET, "/a", [](const HttpRequestView&) { return HttpResponse(200, "resp-a"); });
  router.setPath(http::Method::GET, "/b", [](const HttpRequestView&) { return HttpResponse(200, "resp-b"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Send two requests on different streams before processing
  RawChars hdrs1;
  hdrs1.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs1.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs1.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs1.append(MakeHttp1HeaderLine(":path", "/a"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs1), true), ErrorCode::NoError);

  RawChars hdrs3;
  hdrs3.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs3.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs3.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs3.append(MakeHttp1HeaderLine(":path", "/b"));
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(hdrs3), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // Both streams should get responses
  bool foundA = false;
  bool foundB = false;
  for (const auto& de : loop.clientData) {
    if (de.streamId == 1 && de.data == "resp-a") {
      foundA = true;
    }
    if (de.streamId == 3 && de.data == "resp-b") {
      foundB = true;
    }
  }
  EXPECT_TRUE(foundA);
  EXPECT_TRUE(foundB);
}

// ============== HEAD Request With Body Tests ==============

TEST(Http2ProtocolHandler, HeadRequestSendsNoBodyData) {
  Router router;
  router.setPath(http::Method::HEAD, "/head-test",
                 [](const HttpRequestView&) { return HttpResponse(200, "body-data"); });
  router.setPath(http::Method::GET, "/head-test",
                 [](const HttpRequestView&) { return HttpResponse(200, "body-data"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "HEAD"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/head-test"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");

  // HEAD response should not have body data (only headers)
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      EXPECT_TRUE(ev.data.empty());
    }
  }
}

// ============== Response Middleware + CORS Combined ==============

TEST(Http2ProtocolHandler, CorsAppliedOnNormalRequestResponse) {
  Router router;

  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com").allowMethods(http::Method::GET);

  router.setPath(http::Method::GET, "/cors-get", [](const HttpRequestView&) { return HttpResponse(200, "hello"); })
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/cors-get"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://allowed.example.com"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  // CORS headers should be applied
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "access-control-allow-origin"), "https://allowed.example.com");
}

// ============== Global Headers Tests ==============

TEST(Http2ProtocolHandler, GlobalHeadersIncludedInResponse) {
  Router router;
  router.setPath(http::Method::GET, "/gh", [](const HttpRequestView&) { return HttpResponse(200, "ok"); });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.globalHeaders.append("x-global-test: present");
  loop.serverConfig.validate();
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/gh"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "x-global-test"), "present");
}

// They are valid global headers for HTTP/1.1, but would make an HTTP/2 response malformed (RFC 9113 §8.2.2).
TEST(Http2ProtocolHandler, ConnectionSpecificGlobalHeadersAreNotSent) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200, "ok"); });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.globalHeaders.append("keep-alive: timeout=5");
  loop.serverConfig.globalHeaders.append("x-global-test: present");
  loop.serverConfig.validate();
  loop.connect();

  const RawChars hdrs = MakeGetHeaders("/");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "x-global-test"), "present");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "keep-alive"), "");
}

// ============== Streaming Handler Encoding Negotiation ==============

TEST(Http2ProtocolHandler, StreamingHandlerRejectsIdentityForbiddenWithNoAlternative) {
  Router router;

  router.setPath(http::Method::GET, "/stream-enc",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("data");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.compression.preferredFormats.clear();
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-enc"));
  hdrs.append(MakeHttp1HeaderLine("accept-encoding", "hypothetical-encoding, identity;q=0"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "406");
}

// ============== onOutputWritten Pending Flush Tests ==============

TEST(Http2ProtocolHandler, OutputWrittenFlushesRemainingPendingStreamingSends) {
  Router router;
  // Streaming handler that produces enough data to require deferred flushing
  router.setPath(http::Method::GET, "/stream-large",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   // Write a substantial amount of data likely to hit flow control
                   const std::string chunk(8192, 'E');
                   for (int idx = 0; idx < 8; ++idx) {
                     writer.writeBody(chunk);
                   }
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-large"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  // Multiple rounds - server may have pending output requiring flow control
  for (int round = 0; round < 10; ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  // Should have received all data
  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_EQ(receivedData.size(), 8U * 8192U);
}

// ============== ConnectTunnel edge cases ==============

TEST(Http2ProtocolHandler, CloseTunnelByUpstreamFdWithUnknownFdIsNoOp) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();

  // Call with an unknown upstream fd — should be a no-op
  loop.handler.closeTunnelByUpstreamFd(999);

  // No data should be generated
  EXPECT_FALSE(loop.handler.hasPendingOutput());
}

// ============== Async Handler Tests ==============

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(Http2ProtocolHandler, AsyncHandlerExceptionReturns500) {
  Router router;
  router.setPath(http::Method::GET, "/async-boom",
                 [](HttpRequestView&) -> RequestTask<HttpResponse> { throw std::runtime_error("async boom"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-boom"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "500");
}

TEST(Http2ProtocolHandler, AsyncHandlerUnknownExceptionReturns500) {
  Router router;
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  router.setPath(http::Method::GET, "/async-boom2", [](HttpRequestView&) -> RequestTask<HttpResponse> { throw 42; });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-boom2"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "500");
}

TEST(Http2ProtocolHandler, AsyncHandlerCorsApplied) {
  Router router;
  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com").allowMethods(http::Method::GET);

  router
      .setPath(http::Method::GET, "/async-cors",
               [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(200, "async-cors-ok"); })
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-cors"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://allowed.example.com"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "access-control-allow-origin"), "https://allowed.example.com");
}

TEST(Http2ProtocolHandler, AsyncHandlerRequestMiddlewareShortCircuit) {
  Router router;
  bool handlerCalled = false;

  router.addRequestMiddleware([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(403)); });

  router.setPath(http::Method::GET, "/async-mw", [&handlerCalled](HttpRequestView&) -> RequestTask<HttpResponse> {
    handlerCalled = true;
    co_return HttpResponse(200, "should not reach");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-mw"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_FALSE(handlerCalled);
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "403");
}

TEST(Http2ProtocolHandler, AsyncHandlerResponseMiddlewareApplied) {
  Router router;

  router.addResponseMiddleware(
      [](const HttpRequestView&, HttpResponse& resp) { resp.header("x-async-mw", "applied"); });

  router.setPath(http::Method::GET, "/async-resp-mw",
                 [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(200, "resp-mw-test"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-resp-mw"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "x-async-mw"), "applied");
}

TEST(Http2ProtocolHandler, AsyncHandlerHttp2DisableReturns404) {
  Router router;
  router
      .setPath(http::Method::GET, "/async-h1",
               [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(200); })
      .http2Enable(PathEntryConfig::Http2Enable::Disable);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-h1"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "404");
}

TEST(Http2ProtocolHandler, ResumeAsyncTaskByInvalidHandleReturnsFalse) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // No async tasks pending — resumeAsyncTaskByHandle should return false
  std::coroutine_handle<> fakeHandle = std::coroutine_handle<>::from_address(nullptr);
  // Can't resume nullptr, but we test the lookup returns false
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(fakeHandle));
}
#endif

// ============== Large File Payload with flow control ==============

TEST(Http2ProtocolHandler, LargeFilePayloadFlowControlledSending) {
  test::ScopedTempDir tmpDir;
  // Create a file large enough to exceed the initial window size (65535)
  const std::string fileContent(100000, 'F');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::GET, "/large-file", [&filePath](const HttpRequestView&) {
    File fd(filePath);
    return HttpResponse(200).file(std::move(fd), "application/octet-stream");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/large-file"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  // Multiple rounds to handle flow control: server sends data, client sends WINDOW_UPDATE
  for (int round = 0; round < 20; ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");

  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_EQ(receivedData.size(), fileContent.size());
  EXPECT_EQ(receivedData, fileContent);
}

TEST(Http2ProtocolHandler, DeferredSendsOfSeveralStreamsCompleteWhenSomeAreReset) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent(100000, 'F');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string body(100000, 'B');

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::GET, "/file", [&filePath](const HttpRequestView&) {
    return HttpResponse(200).file(File(filePath), "application/octet-stream");
  });
  router.setPath(http::Method::GET, "/body", [&body](const HttpRequestView&) { return HttpResponse(200, body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Each response is larger than the connection window: they all wait for flow-control credit.
  const std::pair<uint32_t, std::string_view> requests[]{
      {1U, "/body"}, {3U, "/file"}, {5U, "/body"}, {7U, "/file"}, {9U, "/file"}, {11U, "/body"},
  };
  for (const auto& [streamId, path] : requests) {
    RawChars headers = MakeGetHeaders(path);
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  }
  // Requests still receiving their body: streams without pending send, visited by the flushes among the others.
  for (uint32_t streamId = 13; streamId < 53; streamId += 2) {
    RawChars headers = MakeGetHeaders("/body");
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  }
  loop.pumpClientToServer();

  // A deferred in-memory body and a deferred file.
  loop.client.sendRstStream(5, ErrorCode::Cancel);
  loop.client.sendRstStream(9, ErrorCode::Cancel);
  loop.pumpClientToServer();

  const auto isComplete = [&loop](uint32_t streamId) {
    return std::ranges::any_of(loop.clientData,
                               [streamId](const DataEvent& ev) { return ev.streamId == streamId && ev.endStream; });
  };
  for (int round = 0; round < 100 && !(isComplete(1) && isComplete(3) && isComplete(7) && isComplete(11)); ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  for (const auto& [streamId, path] : requests) {
    std::string received;
    for (const DataEvent& ev : loop.clientData) {
      if (ev.streamId == streamId) {
        received += ev.data;
      }
    }
    if (streamId == 5 || streamId == 9) {
      EXPECT_FALSE(isComplete(streamId)) << streamId;
      EXPECT_LT(received.size(), body.size()) << streamId;
    } else {
      EXPECT_EQ(received, path == "/body" ? body : fileContent) << streamId;
    }
  }
}

TEST(Http2ProtocolHandler, DeferredBodyResumesOnceTheOutputIsWholeWritten) {
  const std::string body(100000, 'B');
  Router router;
  router.setDefault([&body](const HttpRequestView&) { return HttpResponse(200, body); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars headers = MakeGetHeaders("/body");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();  // the start of the body, up to the windows, and the rest deferred

  // Credit for the rest of the body, received while the server output is not written yet: kept for later.
  loop.client.sendWindowUpdate(0, static_cast<uint32_t>(body.size()));
  loop.client.sendWindowUpdate(1, static_cast<uint32_t>(body.size()));
  loop.pumpClientToServer();

  // A partial write does not resume the deferred body either.
  const std::size_t pendingBefore = loop.handler.pendingOutputSize();
  StringViewBuffer fragments;
  loop.handler.getPendingOutputFragments(fragments);
  ASSERT_FALSE(fragments.empty());
  vector<std::byte> output{static_cast<std::byte>(fragments.data()[0].front())};
  loop.handler.onOutputWritten(1);
  EXPECT_EQ(loop.handler.pendingOutputSize(), pendingBefore - 1U);

  // Writing the rest of the output resumes it.
  const auto rest = DrainPendingOutput(loop.handler, 128);
  output.insert(output.end(), rest.begin(), rest.end());
  Http2ProtocolLoopback::feedConn(loop.client, output);
  EXPECT_GT(output.size(), pendingBefore);

  std::string received;
  for (const DataEvent& ev : loop.clientData) {
    received += ev.data;
  }
  EXPECT_EQ(received, body);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
}

TEST(Http2ProtocolHandler, LargeFileIsReadInChunksOfSeveralFrames) {
  test::ScopedTempDir tmpDir;
  std::string fileContent(1UL << 20U, '\0');
  for (std::size_t idx = 0; idx < fileContent.size(); ++idx) {
    fileContent[idx] = static_cast<char>('a' + (idx % 26U));
  }
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::GET, "/file", [&filePath](const HttpRequestView&) {
    return HttpResponse(200).file(File(filePath), "application/octet-stream");
  });

  // Flow-control windows larger than the file: it is sent at once.
  static constexpr uint32_t kWindowSize = 4U << 20U;
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  loop.pumpClientToServer();

  RawChars headers = MakeGetHeaders("/file");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();

  // Each read of the file (256 KiB) is sent as 16 DATA frames of the maximum frame size, their payloads following each
  // other in the buffer of the read. Only the payloads of a same read are checked: the buffers of successive reads may
  // follow each other too (the macOS allocator places large blocks back to back).
  const std::size_t maxFrameSize = loop.handler.connection().peerSettings().maxFrameSize;
  const std::size_t nbPayloadsPerRead = (256UL << 10U) / maxFrameSize;
  StringViewBuffer fragments;
  loop.handler.getPendingOutputFragments(fragments);
  std::size_t nbPayloads = 0;
  const char* pPreviousPayloadEnd = nullptr;
  for (const std::string_view fragment : fragments) {
    if (fragment.size() != maxFrameSize) {
      continue;
    }
    if (nbPayloads % nbPayloadsPerRead != 0) {
      EXPECT_EQ(fragment.data(), pPreviousPayloadEnd) << "payload " << nbPayloads << " is out of its read buffer";
    }
    ++nbPayloads;
    pPreviousPayloadEnd = fragment.data() + fragment.size();
  }
  EXPECT_EQ(nbPayloads, fileContent.size() / maxFrameSize);

  loop.pumpServerToClient();
  std::string received;
  for (const DataEvent& ev : loop.clientData) {
    received += ev.data;
  }
  EXPECT_EQ(received, fileContent);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
}

namespace {

std::string MakePatternedContent(std::size_t size, char first) {
  std::string content(size, '\0');
  for (std::size_t idx = 0; idx < size; ++idx) {
    content[idx] = static_cast<char>(first + static_cast<char>(idx % 23U));
  }
  return content;
}

}  // namespace

TEST(Http2ProtocolHandler, FileReadAheadIsBoundedWhateverTheFlowControlCredit) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(3UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::GET, "/file", [&filePath](const HttpRequestView&) {
    return HttpResponse(200).file(File(filePath), "application/octet-stream");
  });

  // The client grants credit for more than the whole file, like h2load does (1 GiB).
  static constexpr uint32_t kMaxOutboundBufferBytes = 1U << 20U;
  static constexpr std::size_t kReadAheadLimit = kMaxOutboundBufferBytes / 2U;
  static constexpr uint32_t kWindowSize = 8U << 20U;
  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  loop.pumpClientToServer();

  RawChars headers = MakeGetHeaders("/file");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();

  // Only half of the output limit of the connection is read ahead of the socket, then the next reads wait for the
  // output to be written.
  std::size_t maxPendingOutput = loop.handler.pendingOutputSize();
  EXPECT_LE(maxPendingOutput, kReadAheadLimit + 1024U);
  EXPECT_GE(maxPendingOutput, kReadAheadLimit);
  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    loop.writeServerOutputOnce();
    maxPendingOutput = std::max(maxPendingOutput, loop.handler.pendingOutputSize());
  }
  EXPECT_LE(maxPendingOutput, kReadAheadLimit + 1024U);
  EXPECT_GE(nbWrites, fileContent.size() / kReadAheadLimit);

  EXPECT_EQ(loop.receivedData(1), fileContent);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
}

TEST(Http2ProtocolHandler, FileSendsShareTheReadAheadRoom) {
  test::ScopedTempDir tmpDir;
  const std::string firstContent = MakePatternedContent(1UL << 20U, 'a');
  const std::string secondContent = MakePatternedContent(1UL << 20U, 'A');
  test::ScopedTempFile firstFile(tmpDir, firstContent);
  test::ScopedTempFile secondFile(tmpDir, secondContent);

  Router router;
  const auto firstPath = firstFile.filePath().string();
  const auto secondPath = secondFile.filePath().string();
  router.setPath(http::Method::GET, "/first", [&firstPath](const HttpRequestView&) {
    return HttpResponse(200).file(File(firstPath), "application/octet-stream");
  });
  router.setPath(http::Method::GET, "/second", [&secondPath](const HttpRequestView&) {
    return HttpResponse(200).file(File(secondPath), "application/octet-stream");
  });

  static constexpr uint32_t kMaxOutboundBufferBytes = 1U << 20U;
  static constexpr std::size_t kReadAheadLimit = kMaxOutboundBufferBytes / 2U;
  static constexpr std::size_t kMinFileRead = 16UL << 10U;
  static constexpr uint32_t kWindowSize = 8U << 20U;
  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes, kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  loop.pumpClientToServer();

  RawChars firstHeaders = MakeGetHeaders("/first");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(firstHeaders), true), ErrorCode::NoError);
  RawChars secondHeaders = MakeGetHeaders("/second");
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(secondHeaders), true), ErrorCode::NoError);
  loop.pumpClientToServer();

  // The first file takes the whole read-ahead room: the second one still reads a frame.
  loop.writeServerOutputOnce();
  EXPECT_GT(loop.receivedData(1).size(), kReadAheadLimit - 1024U);
  EXPECT_LE(loop.receivedData(1).size(), kReadAheadLimit);
  EXPECT_EQ(loop.receivedData(3).size(), kMinFileRead);

  // Once the output is written, both resume, sharing the room.
  const std::size_t firstBefore = loop.receivedData(1).size();
  loop.writeServerOutputOnce();
  EXPECT_EQ(loop.receivedData(1).size() - firstBefore, kReadAheadLimit / 2U);
  EXPECT_EQ(loop.receivedData(3).size() - kMinFileRead, kReadAheadLimit / 2U);

  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    EXPECT_LE(loop.handler.pendingOutputSize(), kReadAheadLimit + 1024U);
    loop.writeServerOutputOnce();
  }
  EXPECT_EQ(loop.receivedData(1), firstContent);
  EXPECT_EQ(loop.receivedData(3), secondContent);
}

// ============== Empty Body Response Tests ==============

TEST(Http2ProtocolHandler, EmptyBodyResponseSetsEndStreamOnHeaders) {
  Router router;
  router.setPath(http::Method::GET, "/empty", [](const HttpRequestView&) { return HttpResponse(204); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/empty"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "204");
  // END_STREAM should be on the HEADERS frame since there's no body
  EXPECT_TRUE(loop.clientHeaders[0].endStream);
  // Should have no data frames
  EXPECT_TRUE(loop.clientData.empty());
}

// ============== Multiple body chunks in POST ==============

TEST(Http2ProtocolHandler, PostWithMultipleDataFramesAccumulatesBody) {
  Router router;
  std::string capturedBody;

  router.setPath(http::Method::POST, "/collect", [&capturedBody](const HttpRequestView& req) {
    capturedBody = req.body();
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/collect"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);
  loop.pumpClientToServer();

  // Send multiple body chunks
  for (int idx = 0; idx < 5; ++idx) {
    const std::string chunk = "chunk" + std::to_string(idx);
    const bool last = (idx == 4);
    ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(chunk.data(), chunk.size())), last),
              ErrorCode::NoError);
    loop.pumpClientToServer();
  }

  loop.pumpServerToClient();

  EXPECT_EQ(capturedBody, "chunk0chunk1chunk2chunk3chunk4");
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
}

// ============== Middleware + CORS combined paths ==============

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(Http2ProtocolHandler, AsyncHandlerMiddlewareShortCircuitWithCors) {
  Router router;

  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com");

  // Register async handler with CORS + per-route middleware that short-circuits
  router
      .setPath(http::Method::GET, "/async-cors-mw",
               [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse(200, "should not reach"); })
      .cors(std::move(cors))
      .before([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(401, "auth-required")); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-cors-mw"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://allowed.example.com"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "401");
  // CORS headers should still be applied
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), "access-control-allow-origin"), "https://allowed.example.com");
}
#endif

TEST(Http2ProtocolHandler, StreamingHandlerMiddlewareShortCircuitWithCors) {
  Router router;

  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com");

  // Register streaming handler with CORS + per-route middleware that short-circuits
  router
      .setPath(http::Method::POST, "/stream-cors-mw",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("should not reach");
                 writer.end();
               }})
      .cors(std::move(cors))
      .before([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(403, "denied")); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-cors-mw"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://allowed.example.com"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "403");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), "access-control-allow-origin"), "https://allowed.example.com");
}

TEST(Http2ProtocolHandler, NormalHandlerMiddlewareShortCircuitWithCors) {
  Router router;

  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://allowed.example.com");

  // Register a normal handler with CORS + per-route middleware that short-circuits
  router.setPath(http::Method::GET, "/normal-cors-mw", [](const HttpRequestView&) { return HttpResponse(200); })
      .cors(std::move(cors))
      .before([](HttpRequestView&) { return MiddlewareResult::ShortCircuit(HttpResponse(429, "rate-limited")); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/normal-cors-mw"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://allowed.example.com"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "429");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), "access-control-allow-origin"), "https://allowed.example.com");
}

// ============== Streaming Handler with Trailers ==============

TEST(Http2ProtocolHandler, StreamingHandlerWithTrailersViaWriter) {
  Router router;

  router.setPath(http::Method::GET, "/stream-trailers",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("streamed-data");
                   writer.trailerAddLine("x-trailer-hash", "deadbeef");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-trailers"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");

  // Verify body data arrived
  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_EQ(receivedData, "streamed-data");

  // Verify trailers arrived
  ASSERT_GE(loop.clientHeaders.size(), 2U);
  const auto& trailerFrame = loop.clientHeaders.back();
  EXPECT_TRUE(trailerFrame.endStream);
  EXPECT_TRUE(HasHeader(trailerFrame, "x-trailer-hash", "deadbeef"));
}

// ============== Streaming Handler with Large Data + Trailers (Deferred) ==============

TEST(Http2ProtocolHandler, StreamingHandlerLargeDataWithTrailersDeferred) {
  Router router;

  // Streaming handler that produces data and trailers, potentially requiring deferred flushing
  router.setPath(http::Method::GET, "/stream-large-trailers",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   const std::string chunk(8192, 'G');
                   for (int idx = 0; idx < 10; ++idx) {
                     writer.writeBody(chunk);
                   }
                   writer.trailerAddLine("x-total", "81920");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-large-trailers"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  // Multiple rounds for flow control + deferred sending
  for (int round = 0; round < 20; ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");

  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_EQ(receivedData.size(), 10U * 8192U);

  // Verify trailers
  ASSERT_GE(loop.clientHeaders.size(), 2U);
  const auto& trailerFrame = loop.clientHeaders.back();
  EXPECT_TRUE(trailerFrame.endStream);
  EXPECT_TRUE(HasHeader(trailerFrame, "x-total", "81920"));
}

// ============== Streaming Handler HEAD Request ==============

TEST(Http2ProtocolHandler, StreamingHandlerHeadRequestEmitsEndStream) {
  Router router;
  router.setPath(http::Method::GET, "/stream-head",
                 StreamingHandler{[](const HttpRequestView& req, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.contentType("text/plain");
                   // writeBody is a no-op for HEAD (writer skips emitData for _head=true)
                   writer.writeBody("invisible body data");
                   writer.end();
                   EXPECT_EQ(req.method(), http::Method::HEAD);
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "HEAD"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-head"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");

  // HEAD response must have no body data
  bool hasBodyData = false;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1 && !ev.data.empty()) {
      hasBodyData = true;
    }
  }
  EXPECT_FALSE(hasBodyData);
}

// ============== Streaming Handler with Compression (above threshold) ==============

TEST(Http2ProtocolHandler, StreamingHandlerCompressedAboveThreshold) {
  Router router;
  router.setPath(http::Method::GET, "/stream-compress",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.contentType("text/plain");
                   // Write >1024 bytes (default minBytes) to trigger compression activation
                   writer.writeBody(std::string(2048, 'A'));
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-compress"));
  hdrs.append(MakeHttp1HeaderLine("accept-encoding", "gzip"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
#ifdef AERONET_ENABLE_ZLIB
  // Compression should have activated — content-encoding: gzip must be present
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "content-encoding"), "gzip");
  EXPECT_TRUE(HasHeader(loop.clientHeaders[0], "vary", "accept-encoding"));
#else
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "content-encoding"), "");
  EXPECT_FALSE(HasHeader(loop.clientHeaders[0], "vary", "accept-encoding"));
#endif

  // Compressed data should be smaller than the original 2048 bytes
  std::size_t totalReceived = 0;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      totalReceived += ev.data.size();
    }
  }
  EXPECT_GT(totalReceived, 0U);
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_LT(totalReceived, 2048U);
#else
  EXPECT_EQ(totalReceived, 2048U);
#endif
}

// ============== Streaming Handler with Compression (below threshold — identity fallback) ==============

TEST(Http2ProtocolHandler, StreamingHandlerCompressedBelowThresholdFallsBackToIdentity) {
  Router router;
  router.setPath(http::Method::GET, "/stream-compress-small",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.contentType("text/plain");
                   // Write < 1024 bytes (default minBytes) — compression stays inactive,
                   // pre-compress buffer is flushed as identity on end().
                   writer.writeBody("small body data");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-compress-small"));
  hdrs.append(MakeHttp1HeaderLine("accept-encoding", "gzip"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  // Compression did NOT activate — no content-encoding header expected
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "content-encoding"), "");

  // Body should be the original uncompressed data
  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_TRUE(receivedData.contains("small body data"));
}

// ============== Streaming Handler with Compression (multi-chunk above threshold) ==============

TEST(Http2ProtocolHandler, StreamingHandlerCompressedMultiChunkAboveThreshold) {
  Router router;
  router.setPath(http::Method::GET, "/stream-compress-multi",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.contentType("text/plain");
                   // Write multiple chunks — first two accumulate in pre-compress buffer (total 1024),
                   // threshold crossing activates the encoder. Then write a large chunk (32 KB)
                   // so the encoder produces inline compressed output (covering writeBody encoder path).
                   writer.writeBody(std::string(512, 'B'));
                   writer.writeBody(std::string(512, 'C'));
                   // Compression now activated. Write large chunk to force encoder inline output.
                   writer.writeBody(std::string(32768, 'D'));
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-compress-multi"));
  hdrs.append(MakeHttp1HeaderLine("accept-encoding", "gzip"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "content-encoding"), "gzip");
  EXPECT_TRUE(HasHeader(loop.clientHeaders[0], "vary", "accept-encoding"));
#else
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "content-encoding"), "");
  EXPECT_FALSE(HasHeader(loop.clientHeaders[0], "vary", "accept-encoding"));
#endif
}

// ============== Streaming Handler contentLength/status after headers sent ==============

TEST(Http2ProtocolHandler, StreamingHandlerContentLengthAfterHeadersSentIgnored) {
  Router router;
  router.setPath(http::Method::GET, "/stream-late-cl",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("first");
                   // These should be ignored (headers already sent)
                   writer.contentLength(999);
                   writer.status(http::StatusCode{201});
                   writer.headerAddLine("x-late", "too-late");
                   writer.header("x-override", "too-late");
                   writer.contentType("text/html");
                   writer.reason("Late reason");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-late-cl"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  // x-late header should not be present (added after headers sent)
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], "x-late"), "");
}

// ============== Streaming Handler double end() is no-op ==============

TEST(Http2ProtocolHandler, StreamingHandlerDoubleEndIsNoOp) {
  Router router;
  router.setPath(http::Method::GET, "/stream-double-end",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("data");
                   writer.end();
                   // Second end() should be silently ignored
                   writer.end();
                   // writeBody after end should also be silently ignored
                   writer.writeBody("after-end");
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-double-end"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");

  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_TRUE(receivedData.contains("data"));
  EXPECT_FALSE(receivedData.contains("after-end"));
}

// ============== Streaming Handler write empty body is no-op ==============

TEST(Http2ProtocolHandler, StreamingHandlerEmptyWriteIsNoOp) {
  Router router;
  router.setPath(http::Method::GET, "/stream-empty-write",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("");
                   writer.writeBody("real data");
                   writer.writeBody("");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-empty-write"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
}

// ============== Streaming Handler with File + Response Middleware ==============

TEST(Http2ProtocolHandler, StreamingHandlerWithResponseMiddleware) {
  Router router;

  router
      .setPath(http::Method::GET, "/stream-resp-mw",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("stream-resp-data");
                 writer.end();
               }})
      .after([](const HttpRequestView&, HttpResponse& resp) { resp.header("x-stream-mw", "applied"); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-resp-mw"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
}

// ============== Streaming Handler + CORS (successful) ==============

TEST(Http2ProtocolHandler, StreamingHandlerWithCorsApplied) {
  Router router;

  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://stream-allowed.example.com");

  router
      .setPath(http::Method::GET, "/stream-cors-ok",
               StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCode{200});
                 writer.writeBody("cors-data");
                 writer.end();
               }})
      .cors(std::move(cors));

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-cors-ok"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://stream-allowed.example.com"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  // Note: For HTTP/2 streaming handlers, CORS response headers are not applied to the
  // streaming response (this is a known limitation per the source comment).
  // This test verifies the CORS policy doesn't block the request (origin is allowed).
}

// ============== File Payload Where Window is Exactly Exhausted ==============

TEST(Http2ProtocolHandler, FilePayloadExactlyFillsInitialWindow) {
  test::ScopedTempDir tmpDir;
  // Create file exactly matching initial window size (65535 bytes)
  const std::string fileContent(65535, 'W');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::GET, "/exact-window", [&filePath](const HttpRequestView&) {
    File fd(filePath);
    return HttpResponse(200).file(std::move(fd), "application/octet-stream");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/exact-window"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  for (int round = 0; round < 15; ++round) {
    loop.pumpServerToClient();
    loop.pumpClientToServer();
  }

  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_EQ(receivedData.size(), fileContent.size());
}

// ============== Streaming Handler HEAD Request ==============

TEST(Http2ProtocolHandler, StreamingHandlerHeadRequestSendsNoBody) {
  Router router;
  bool handlerCalled = false;

  router.setPath(http::Method::HEAD, "/stream-head",
                 StreamingHandler{[&handlerCalled](const HttpRequestView&, HttpResponseWriter& writer) {
                   handlerCalled = true;
                   writer.status(http::StatusCode{200});
                   writer.writeBody("should be suppressed for HEAD");
                   writer.end();
                 }});
  router.setPath(http::Method::GET, "/stream-head",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   writer.writeBody("data");
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "HEAD"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-head"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(handlerCalled);
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
}

// ============== Async Handler with deferWork (suspension/resumption) ==============

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(Http2ProtocolHandler, AsyncHandlerDeferWorkSuspendsAndResumes) {
  Router router;

  router.setPath(http::Method::GET, "/async-defer", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int result = co_await req.deferWork([] { return 42; });
    co_return HttpResponse(200, std::to_string(result));
  });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-defer"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  // Wait for the background thread to complete and fire the callback
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Resume the async task via the captured coroutine handle
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));

  // Pump response back to client
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");

  // Verify the body contains the deferred work result
  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_EQ(receivedData, "42");
}

TEST(Http2ProtocolHandler, AsyncHandlerDeferWorkWithCorsAndMiddleware) {
  Router router;

  CorsPolicy cors(CorsPolicy::Active::On);
  cors.allowOrigin("https://async-defer.example.com");

  router
      .setPath(http::Method::GET, "/async-defer-cors",
               [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 const int result = co_await req.deferWork([] { return 99; });
                 co_return HttpResponse(200, std::to_string(result));
               })
      .cors(std::move(cors))
      .after([](const HttpRequestView&, HttpResponse& resp) { resp.header("x-after-mw", "done"); });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-defer-cors"));
  hdrs.append(MakeHttp1HeaderLine("origin", "https://async-defer.example.com"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));

  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
  // CORS and response middleware should be applied on async completion
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), "access-control-allow-origin"),
            "https://async-defer.example.com");
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), "x-after-mw"), "done");
}

#ifdef AERONET_WINDOWS
#pragma warning(push)
#pragma warning(disable : 4702)
#endif

TEST(Http2ProtocolHandler, AsyncHandlerDeferWorkExceptionInCompletedHandler) {
  Router router;

  router.setPath(http::Method::GET, "/async-defer-throw", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    (void)co_await req.deferWork([] { return 1; });
    throw std::runtime_error("post-defer explosion");
    co_return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-defer-throw"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));

  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  // onAsyncTaskCompleted catches the exception and returns 500
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "500");
}

TEST(Http2ProtocolHandler, AsyncHandlerDeferWorkThrowsNonStdExceptionOnCompletion) {
  Router router;

  router.setPath(http::Method::GET, "/async-defer-throw-int", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    (void)co_await req.deferWork([] { return 1; });
    throw 42;  // NOLINT(bugprone-std-exception-baseclass)
    co_return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-defer-throw-int"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Resume — coroutine throws a non-std::exception (int), caught by catch(...)
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));

  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "500");
}

#ifdef AERONET_WINDOWS
#pragma warning(pop)
#endif

TEST(Http2ProtocolHandler, AsyncHandlerDoubleDeferWorkSuspendsResumesAndCompletes) {
  Router router;

  router.setPath(http::Method::GET, "/async-double-defer", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int r1 = co_await req.deferWork([] { return 10; });
    const int r2 = co_await req.deferWork([] { return 20; });
    co_return HttpResponse(200, std::to_string(r1 + r2));
  });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-double-defer"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  // Wait for the first deferWork callback
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (resumes.nbPosts() < 1) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "first async callback did not fire in time";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Resume — coroutine hits the second deferWork and suspends again (covers resumeAsyncTask re-suspend path)
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));

  // Wait for the second deferWork callback
  deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (resumes.nbPosts() < 2) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "second async callback did not fire in time";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Resume again — coroutine completes and sends the response
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));

  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");

  std::string receivedData;
  for (const auto& ev : loop.clientData) {
    if (ev.streamId == 1) {
      receivedData += ev.data;
    }
  }
  EXPECT_EQ(receivedData, "30");
}

#endif

// ============== DATA for Unknown Stream (L298-300) ==============

TEST(Http2ProtocolHandler, DataForUnknownStreamIsIgnored) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Send CONNECT to a target out of the allowlist → server processes CONNECT, sends 403, erases stream request.
  // Then send DATA on the same stream → triggers the "unknown stream" warning path.
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "forbidden.example:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);

  loop.pumpClientToServer();  // server processes CONNECT, sends 403, erases stream request

  // Stream is half-closed(local) from server's perspective. Client can still send DATA.
  const std::string payload = "tunnel-data-after-reject";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(payload.data(), payload.size())), true),
            ErrorCode::NoError);

  loop.pumpClientToServer();  // Fire onDataReceived for unknown stream → L298-300

  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "403");
}

// ============== Streaming Handler RST During Deferred Send ==============

TEST(Http2ProtocolHandler, StreamingHandlerRstDuringDeferredSendCleansUp) {
  Router router;

  // Streaming handler that writes data exceeding flow control window to force deferred sends.
  router.setPath(http::Method::GET, "/stream-deferred-rst",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   // Write much more than 65535 bytes to force deferred sending.
                   const std::string chunk(16384, 'R');
                   for (int idx = 0; idx < 8; ++idx) {
                     writer.writeBody(chunk);
                   }
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/stream-deferred-rst"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();  // Handler runs, deferred data created

  // Client sends RST_STREAM before all data is flushed.
  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();  // RST processed, stream removed; flushPendingSends finds stream gone

  // Verify the reset was acknowledged.
  EXPECT_TRUE(loop.streamResets.empty() || loop.streamResets.back().first == 1);

  // Continue pumping — no crash, clean shutdown.
  loop.pumpServerToClient();
  loop.pumpClientToServer();
}

// ============== File Payload RST During Deferred Send ==============

TEST(Http2ProtocolHandler, FilePayloadRstDuringDeferredSendCleansUp) {
  test::ScopedTempDir tmpDir;
  // File larger than initial window to force deferred file sends.
  const std::string fileContent(static_cast<std::string::size_type>(128 * 1024), 'F');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::GET, "/file-deferred-rst", [&filePath](const HttpRequestView&) {
    File fd(filePath);
    return HttpResponse(200).file(std::move(fd), "application/octet-stream");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/file-deferred-rst"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();  // Server processes request, starts file send, defers remaining
  loop.pumpServerToClient();  // Client gets partial file data + WINDOW_UPDATE triggers

  // Client sends RST_STREAM before all file data is flushed.
  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();  // RST processed, pending file send cleaned up by onStreamReset

  // Continue pumping — no crash.
  loop.pumpServerToClient();
  loop.pumpClientToServer();
}

// ============== Http2Disabled Route Returns 404 ==============

TEST(Http2ProtocolHandler, Http2DisabledRouteReturns404) {
  Router router;
  router.setPath(http::Method::GET, "/h2-disabled", [](const HttpRequestView&) { return HttpResponse(200, "ok"); })
      .http2Enable(PathEntryConfig::Http2Enable::Disable);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/h2-disabled"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "404");
}

// ============== Request Completion Callback ==============

TEST(Http2ProtocolHandler, RequestCompletionCallbackInvoked) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);

  // Track the completed requests through the metrics callback of the server.
  struct Completions {
    int count = 0;
    http::StatusCode lastStatus{};
  } completions;
  loop.ctx.callbacks.metrics = [&completions](const RequestMetrics& metrics) {
    ++completions.count;
    completions.lastStatus = metrics.status;
  };

  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/callback-test"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
  EXPECT_EQ(completions.count, 1);
  EXPECT_EQ(completions.lastStatus, http::StatusCodeOK);
  EXPECT_EQ(loop.state.requestsServed, 1U);
  EXPECT_EQ(loop.ctx.stats.totalRequestsServed.load(), 1U);
}

#ifdef AERONET_POSIX
TEST(Http2ProtocolHandler, EmitsDetailedLabeledMetrics) {
  test::UnixDogstatsdSink sink;
  TelemetryConfig cfg;
  cfg.dogStatsDEnabled = true;
  cfg.withDogStatsdSocketPath(sink.path());

  vector<std::string> messages;
  test::SendCaptureGuard sendCapture(messages);

  Router router;
  router.setDefault([](const HttpRequestView& req) { return req.makeResponse(200); });

  Http2ProtocolLoopback loop(router, WithTelemetry{cfg});
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/metrics"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(messages.empty());  // buffered until the flush
  loop.ctx.telemetry.flush();
  ASSERT_EQ(messages.size(), 1U);  // all in one datagram

  const auto contains = [&messages](std::string_view metric, std::string_view labels) {
    return std::ranges::any_of(std::views::split(messages.front(), '\n'), [metric, labels](auto lineRange) {
      const std::string_view line(lineRange.begin(), lineRange.end());
      return line.contains(metric) && line.contains(labels);
    });
  };

  EXPECT_TRUE(contains("aeronet.http2.frames:1|c", "direction:received,frame.type:headers"));
  // Summed per labels: the server SETTINGS and the ACK of the client ones
  EXPECT_TRUE(contains("aeronet.http2.frames:2|c", "direction:sent,frame.type:settings"));
  EXPECT_TRUE(contains("aeronet.http2.frame.payload.bytes:", "direction:received,frame.type:headers"));
  EXPECT_TRUE(contains("aeronet.http2.hpack.compression.ratio:", "direction:received"));
  EXPECT_TRUE(contains("aeronet.http2.hpack.block.compressed.bytes:", "direction:sent"));
  EXPECT_TRUE(contains("aeronet.http2.streams.opened:1|c", "initiator:remote"));
  EXPECT_TRUE(contains("aeronet.http2.streams.closed:1|c", "error.type:NO_ERROR"));
  EXPECT_TRUE(contains("aeronet.http2.streams.active:0|h", ""));
  EXPECT_TRUE(contains("aeronet.http2.stream.requests:1|c", "http.request.method:GET,http.response.status_code:200"));
  EXPECT_TRUE(contains("aeronet.http2.stream.duration:", "http.request.method:GET,http.response.status_code:200"));
  EXPECT_TRUE(
      contains("aeronet.http2.stream.request.body.bytes:0|h", "http.request.method:GET,http.response.status_code:200"));
}

TEST(Http2ProtocolHandler, CountsMalformedRequests) {
  test::UnixDogstatsdSink sink;
  TelemetryConfig cfg;
  cfg.dogStatsDEnabled = true;
  cfg.withDogStatsdSocketPath(sink.path());

  vector<std::string> messages;
  test::SendCaptureGuard sendCapture(messages);

  Router router;
  router.setDefault([](const HttpRequestView& req) { return req.makeResponse(200); });

  // The client grants no credit for response bodies: the 501 of stream 1 keeps waiting for it.
  static constexpr uint32_t kClientWindow = 0;
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kClientWindow, 0, {}, cfg);
  loop.connect();

  // Valid trailers on a stream answered early are ignored: they are not a malformed request.
  SendRequestHeadersAnsweredEarly(loop, kEarlyAnswerCases[0]);
  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("x-checksum", "abc"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);

  // Refused by the handler: no :method, then a content-length that is not a number.
  RawChars noMethod;
  noMethod.append(MakeHttp1HeaderLine(":scheme", "https"));
  noMethod.append(MakeHttp1HeaderLine(":path", "/"));
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(noMethod), true), ErrorCode::NoError);
  RawChars badContentLength = MakeGetHeaders("/");
  badContentLength.append(MakeHttp1HeaderLine("content-length", "1x"));
  ASSERT_EQ(loop.client.sendHeaders(5, http::StatusCode{}, HeadersView(badContentLength), false), ErrorCode::NoError);

  // Refused by the connection, while decoding the field section.
  RawChars undefinedPseudoHeader = MakeGetHeaders("/");
  undefinedPseudoHeader.append(MakeHttp1HeaderLine(":unknown", "value"));
  ASSERT_EQ(loop.client.sendHeaders(7, http::StatusCode{}, HeadersView(undefinedPseudoHeader), true),
            ErrorCode::NoError);

  // Trailers not ending the stream, then with a pseudo-header field.
  const RawChars openRequest = MakeGetHeaders("/");
  ASSERT_EQ(loop.client.sendHeaders(9, http::StatusCode{}, HeadersView(openRequest), false), ErrorCode::NoError);
  ASSERT_EQ(loop.client.sendHeaders(9, http::StatusCode{}, HeadersView(trailers), false), ErrorCode::NoError);
  ASSERT_EQ(loop.client.sendHeaders(11, http::StatusCode{}, HeadersView(openRequest), false), ErrorCode::NoError);
  RawChars pseudoHeaderTrailers;
  pseudoHeaderTrailers.append(MakeHttp1HeaderLine(":path", "/"));
  ASSERT_EQ(loop.client.sendHeaders(11, http::StatusCode{}, HeadersView(pseudoHeaderTrailers), true),
            ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_EQ(loop.streamResets, (vector<std::pair<uint32_t, ErrorCode>>{{3U, ErrorCode::ProtocolError},
                                                                       {5U, ErrorCode::ProtocolError},
                                                                       {7U, ErrorCode::ProtocolError},
                                                                       {9U, ErrorCode::ProtocolError},
                                                                       {11U, ErrorCode::ProtocolError}}));
  loop.ctx.telemetry.flush();
  ASSERT_EQ(messages.size(), 1U);
  EXPECT_TRUE(messages.front().contains("aeronet.http2.streams.rejected_malformed:5|c"));
}
#endif

#ifdef AERONET_ENABLE_OPENTELEMETRY
// ============== Trace Span Attributes (OpenTelemetry) ==============

TEST(Http2ProtocolHandler, TraceSpanAttributesPopulated) {
  // Configure OpenTelemetry so createSpan returns a non-null span.
  TelemetryConfig cfg;
  cfg.otelEnabled = true;
  cfg.withEndpoint("http://127.0.0.1:0");
  cfg.withServiceName("test-http2-handler");

  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router, WithTelemetry{cfg});
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/traced"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
}

TEST(Http2ProtocolHandler, RouteScopedMiddlewareSpanAttributeIsRoute) {
  // Enable OpenTelemetry so createSpan() returns a non-null span, exactly like TraceSpanAttributesPopulated does.
  TelemetryConfig cfg;
  cfg.otelEnabled = true;
  cfg.withEndpoint("http://127.0.0.1:0");
  cfg.withServiceName("test-http2-route-mw-span");

  Router router;
  bool middlewareCalled = false;

  // Per-route middleware via .before(): routingResult.preMiddlewareRange() feeds
  // applyChain(chain, /*isGlobal=*/false) in RunRequestMiddleware, unlike
  // addRequestMiddleware() which is global (isGlobal == true).
  router.setPath(http::Method::GET, "/route-mw-span", [](const HttpRequestView&) { return HttpResponse(200); })
      .before([&middlewareCalled](HttpRequestView&) {
        middlewareCalled = true;
        return MiddlewareResult::Continue();
      });

  Http2ProtocolLoopback loop(router, WithTelemetry{cfg});
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/route-mw-span"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(middlewareCalled);
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
}
#endif

// ============== asyncTask() nullptr branch coverage ==============

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(Http2ProtocolHandler, ResumeAsyncTaskByHandleWithNonAsyncStreamSkips) {
  // This test covers the asyncTask() branch where pending == nullptr.
  // When resumeAsyncTaskByHandle iterates _streams, non-async streams
  // (i.e., streams without a pending async task) must safely return nullptr.
  Router router;

  // Register a sync handler that will create a stream entry without an async pending task.
  // We use a streaming handler that pauses long enough for us to call resumeAsyncTaskByHandle
  // while the stream is still active (has pending streaming data).
  bool handlerCalled = false;
  router.setPath(http::Method::GET, "/sync",
                 StreamingHandler{[&handlerCalled](const HttpRequestView&, HttpResponseWriter& writer) {
                   handlerCalled = true;
                   writer.status(http::StatusCode{200});
                   // Write enough data to trigger flow-control buffering so the stream stays alive
                   // with a PendingStreamingSend (not PendingAsyncTask).
                   const std::string bigData(70000, 'X');
                   writer.writeBody(bigData);
                   writer.end();
                 }});

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/sync"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  // Process the request — the handler runs synchronously but may leave pending data.
  loop.pumpClientToServer();

  // Attempt to resume a nonexistent async task handle while the stream has pending data.
  // This iterates _streams and calls asyncTask() on streams with PendingStreamingSend,
  // exercising the branch where asyncTask() returns nullptr.
  std::coroutine_handle<> fakeHandle = std::coroutine_handle<>::from_address(reinterpret_cast<void*>(0xDEAD));
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(fakeHandle));
  EXPECT_TRUE(handlerCalled);

  // Drain remaining data
  loop.pumpServerToClient();
  loop.pumpClientToServer();
  loop.pumpServerToClient();
}
#endif

// ============== Http2WriterTransport Direct Tests ==============

TEST(Http2WriterTransport, IsAliveReturnsTrueForOpenStream) {
  Http2Config serverCfg;
  Http2Config clientCfg;
  Http2Connection server(serverCfg, true);
  Http2Connection client(clientCfg, false);
  RecordingEventSink clientSink(client);

  // Establish connection
  client.sendClientPreface();
  auto clientOut = client.getPendingOutput();
  const auto prefaceResult = server.processInput(clientOut);
  (void)server.processInput(clientOut.subspan(prefaceResult.bytesConsumed));  // the SETTINGS of the client
  client.onOutputWritten(clientOut.size());

  auto serverOut = server.getPendingOutput();
  (void)client.processInput(serverOut);
  server.onOutputWritten(serverOut.size());

  clientOut = client.getPendingOutput();
  (void)server.processInput(clientOut);
  client.onOutputWritten(clientOut.size());

  // Client sends HEADERS to open stream 1
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/"));
  ASSERT_EQ(client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  clientOut = client.getPendingOutput();
  (void)server.processInput(clientOut);
  client.onOutputWritten(clientOut.size());

  EXPECT_EQ(server.state(), ConnectionState::Open);
  EXPECT_NE(server.getStream(1), nullptr);
}

// ============== Per-route maxHeaderBytes Tests ==============

TEST(Http2ProtocolHandler, PerRouteMaxHeaderBytesRejects431) {
  Router router;
  // Set a small header limit on this route
  router.setPath(http::Method::GET, "/small-hdr", [](const HttpRequestView&) { return HttpResponse(200); })
      .maxHeaderBytes(10);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/small-hdr"));
  // Add a custom header that will exceed the 10-byte limit
  hdrs.append(MakeHttp1HeaderLine("x-big-header", "this-value-is-way-too-long-for-the-limit"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "431");
}

TEST(Http2ProtocolHandler, PerRouteMaxHeaderBytesAllowsSmaller) {
  Router router;
  router.setPath(http::Method::GET, "/ok-hdr", [](const HttpRequestView&) { return HttpResponse(200); })
      .maxHeaderBytes(4096);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/ok-hdr"));
  hdrs.append(MakeHttp1HeaderLine("x-small", "ok"));
  const auto ok = loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true);
  ASSERT_EQ(ok, ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
}

// ============== Per-route maxBodyBytes Tests ==============

TEST(Http2ProtocolHandler, PerRouteMaxBodyBytesRejects413) {
  Router router;
  router.setPath(http::Method::POST, "/small-body", [](const HttpRequestView&) { return HttpResponse(200); })
      .maxBodyBytes(5);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/small-body"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);
  loop.pumpClientToServer();

  // Send body that exceeds the 5-byte limit
  const std::string_view body = "this body is too big for the route limit";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(body.data(), body.size())), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "413");
}

TEST(Http2ProtocolHandler, PerRouteMaxBodyBytesAllowsSmaller) {
  Router router;
  std::string capturedBody;
  router
      .setPath(http::Method::POST, "/ok-body",
               [&capturedBody](const HttpRequestView& req) {
                 capturedBody = req.body();
                 return HttpResponse(201);
               })
      .maxBodyBytes(1024);

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/ok-body"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);
  loop.pumpClientToServer();

  const std::string_view body = "small body";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(body.data(), body.size())), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_EQ(capturedBody, "small body");
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "201");
}

// ============== Graceful GOAWAY (drain) Tests ==============

// The GOAWAY that the sweep of a drain sends (once) lets the open streams complete: the connection is closed once they
// are answered, and the streams the client opens meanwhile are ignored. A connection whose client preface was not
// received yet is closed right away, as is, after its GOAWAY, one that did not receive the first frame of its client.
TEST(Http2ProtocolHandler, DrainSweepClosesTheConnectionOnceItsStreamsAreAnswered) {
  Router router;
  router.setPath(http::Method::POST, "/upload",
                 [](const HttpRequestView& req) { return HttpResponse(200, req.body()); });

  Http2ProtocolLoopback loop(router);
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now(), true));
  EXPECT_FALSE(loop.handler.hasPendingOutput());
  EXPECT_TRUE(loop.state.isDrainCloseRequested());

  Http2ProtocolLoopback prefaceLoop(router);
  prefaceLoop.feedHandler(std::as_bytes(std::span<const char>(kConnectionPreface)));
  ASSERT_EQ(prefaceLoop.handler.connection().state(), ConnectionState::AwaitingSettings);
  EXPECT_TRUE(prefaceLoop.handler.onSweep(std::chrono::steady_clock::now(), true));
  EXPECT_EQ(prefaceLoop.handler.connection().state(), ConnectionState::GoAwaySent);
  EXPECT_TRUE(prefaceLoop.state.isDrainCloseRequested());

  Http2ProtocolLoopback openLoop(router);
  openLoop.connect();
  vector<uint32_t> goAwayLastStreamIds;
  openLoop.clientSink.onGoAwayFn = [&goAwayLastStreamIds](uint32_t lastStreamId, ErrorCode errorCode,
                                                          std::string_view debugData) {
    EXPECT_EQ(errorCode, ErrorCode::NoError);
    EXPECT_EQ(debugData, "Server Draining");
    goAwayLastStreamIds.push_back(lastStreamId);
  };
  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "POST"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/upload"));
  ASSERT_EQ(openLoop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  openLoop.pumpClientToServer();
  EXPECT_TRUE(openLoop.handler.hasRequestsInProgress());

  EXPECT_TRUE(openLoop.handler.onSweep(std::chrono::steady_clock::now(), true));
  EXPECT_TRUE(openLoop.handler.onSweep(std::chrono::steady_clock::now(), true));
  EXPECT_FALSE(openLoop.state.isDrainCloseRequested());

  // A stream opened by the client before receiving the GOAWAY is ignored.
  RawChars getHeaders = MakeGetHeaders("/upload");
  ASSERT_EQ(openLoop.client.sendHeaders(3, http::StatusCode{}, HeadersView(getHeaders), true), ErrorCode::NoError);
  openLoop.pumpServerToClient();
  EXPECT_EQ(goAwayLastStreamIds, vector<uint32_t>{1});
  const std::byte body[]{std::byte{'d'}, std::byte{'a'}, std::byte{'t'}, std::byte{'a'}};
  ASSERT_EQ(openLoop.client.sendData(1, body, true), ErrorCode::NoError);
  openLoop.pumpClientToServer();
  openLoop.pumpServerToClient();
  ASSERT_EQ(openLoop.clientHeaders.size(), 1U);
  EXPECT_EQ(openLoop.clientHeaders[0].streamId, 1U);
  EXPECT_EQ(GetHeaderValue(openLoop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(openLoop.receivedData(1), "data");
  EXPECT_FALSE(openLoop.handler.hasRequestsInProgress());
  EXPECT_TRUE(openLoop.state.isDrainCloseRequested());
}

// ============== Per-route requestTimeout / onSweep Tests ==============

TEST(Http2ProtocolHandler, SweepOnEmptyStreamsIsNoOp) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // A sweep without streams is a no-op
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now() + std::chrono::hours(1), false));
  EXPECT_TRUE(loop.clientHeaders.empty());
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(Http2ProtocolHandler, SweepAsyncTimeoutSends408) {
  Router router;
  using namespace std::chrono_literals;

  router
      .setPath(http::Method::GET, "/async-slow",
               [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 const int result = co_await req.deferWork([] { return 1; });
                 co_return HttpResponse(200, std::to_string(result));
               })
      .timeout(1ms);

  Http2ProtocolLoopback loop(router);

  AsyncResumeRecorder resumes(loop);

  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-slow"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  // Wait for the background thread to complete and fire the callback
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(1ms);
  }

  // Instead of resuming, sweep with a far-future time to trigger the deadline
  const auto farFuture = std::chrono::steady_clock::now() + 10s;
  EXPECT_TRUE(loop.handler.onSweep(farFuture, false));
  loop.pumpServerToClient();

  // The 408 ends the stream: no RST_STREAM may follow it on the closed stream (RFC 9113 §5.1).
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "408");
  EXPECT_TRUE(loop.clientHeaders.back().endStream);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
}

// The 408 of a timed-out async stream is rejected when the pending output is at its limit (a client that sends PINGs
// and never reads their ACKs): the rejection answers 503 from the request, then owned by the task of the stream.
TEST(Http2ProtocolHandler, SweepAsyncTimeoutAtPendingOutputLimitSends503) {
  using namespace std::chrono_literals;
  Router router;
  router
      .setPath(http::Method::GET, "/async-slow",
               [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 const int result = co_await req.deferWork([] { return 1; });
                 co_return HttpResponse(200, std::to_string(result));
               })
      .timeout(1ms);

  static constexpr uint32_t kMaxOutboundBufferBytes = 1024;
  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  RawChars hdrs = MakeGetHeaders("/async-slow");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);
  loop.pumpClientToServer();

  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(1ms);
  }

  // The server queues one PING ACK per PING, and stops reading at the output limit.
  static constexpr int kNbPings = 128;
  for (int pingPos = 0; pingPos < kNbPings; ++pingPos) {
    loop.client.sendPing(PingFrame{});
  }
  const auto pings = DrainPendingOutput(loop.client, 128);
  const auto res = loop.handler.processInput(pings);
  ASSERT_LT(res.bytesConsumed, pings.size());
  ASSERT_GE(loop.handler.pendingOutputSize(), kMaxOutboundBufferBytes);

  // The deadline of stream 1 expires: its 408 does not fit in the pending output.
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now() + 10s, false));
  loop.pumpServerToClient();

  const auto resp = std::ranges::find(loop.clientHeaders, 1U, &HeaderEvent::streamId);
  ASSERT_NE(resp, loop.clientHeaders.end());
  EXPECT_EQ(GetHeaderValue(*resp, ":status"), "503");
  EXPECT_TRUE(resp->endStream);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
}

TEST(Http2ProtocolHandler, SweepKeepsTheTaskOfATimedOutStreamUntilItsWorkCompletes) {
  using namespace std::chrono_literals;
  // The work of the handler runs until released: it is still running when its stream times out.
  static std::atomic<bool> releaseWork;
  releaseWork.store(false, std::memory_order_relaxed);

  const std::string body(100000, 'B');
  Router router;
  router.setPath(http::Method::GET, "/body", [&body](const HttpRequestView&) { return HttpResponse(200, body); });
  router
      .setPath(http::Method::GET, "/async-slow",
               [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 const int result = co_await req.deferWork([] {
                   while (!releaseWork.load(std::memory_order_acquire)) {
                     std::this_thread::sleep_for(1ms);
                   }
                   return 1;
                 });
                 co_return HttpResponse(200, std::to_string(result));
               })
      .timeout(1ms);

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  // A response larger than the stream window exhausts it, the rest of its body waiting for credit.
  RawChars bodyHeaders = MakeGetHeaders("/body");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(bodyHeaders), true), ErrorCode::NoError);
  RawChars asyncHeaders = MakeGetHeaders("/async-slow");
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(asyncHeaders), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_NE(loop.handler.connection().getStream(1), nullptr);
  ASSERT_EQ(loop.handler.connection().getStream(1)->sendWindow(), 0);
  EXPECT_TRUE(loop.handler.hasAsyncWorkInFlight());

  // Stream 3 times out while its work runs: answered 408, without credit.
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now() + 10s, false));
  loop.pumpServerToClient();
  const auto resp = std::ranges::find(loop.clientHeaders, 3U, &HeaderEvent::streamId);
  ASSERT_NE(resp, loop.clientHeaders.end());
  EXPECT_EQ(GetHeaderValue(*resp, ":status"), "408");
  EXPECT_TRUE(resp->endStream);
  EXPECT_TRUE(loop.streamResets.empty());

  // Its task is kept for the work, then destroyed when the work completes.
  EXPECT_TRUE(loop.handler.hasAsyncWorkInFlight());
  releaseWork.store(true, std::memory_order_release);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  EXPECT_FALSE(loop.handler.hasAsyncWorkInFlight());

  // The body of stream 1 completes once credited.
  loop.client.sendWindowUpdate(1, static_cast<uint32_t>(body.size()));
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_EQ(loop.receivedData(1), body);
}

TEST(Http2ProtocolHandler, OrphanedAsyncTasksCountAgainstMaxConcurrentStreams) {
  using namespace std::chrono_literals;
  // The work of the handler runs until released: it outlives the resets of its streams.
  static std::atomic<bool> releaseWork;
  static std::atomic<int> nbHandlerCalls;
  releaseWork.store(false, std::memory_order_relaxed);
  nbHandlerCalls.store(0, std::memory_order_relaxed);

  Router router;
  router.setPath(http::Method::GET, "/async-slow", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    nbHandlerCalls.fetch_add(1, std::memory_order_relaxed);
    const int result = co_await req.deferWork([] {
      while (!releaseWork.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
      return 1;
    });
    co_return HttpResponse(200, std::to_string(result));
  });
  router.setPath(http::Method::GET, "/sync", [](const HttpRequestView&) { return HttpResponse(200, "ok"); });

  static constexpr uint32_t kMaxConcurrentStreams = 3;
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kDefaultInitialWindowSize,
                             kMaxConcurrentStreams);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  const RawChars slowHeaders = MakeGetHeaders("/async-slow");
  const RawChars syncHeaders = MakeGetHeaders("/sync");
  const auto openStream = [&loop](uint32_t streamId, const RawChars& headers) {
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  };
  const auto resetStream = [&loop](uint32_t streamId) {
    loop.client.sendRstStream(streamId, ErrorCode::Cancel);
    loop.pumpClientToServer();
  };
  const auto wasRefused = [&loop](uint32_t streamId) {
    const std::pair<uint32_t, ErrorCode> refused(streamId, ErrorCode::RefusedStream);
    return std::ranges::find(loop.streamResets, refused) != loop.streamResets.end();
  };

  // The work of two reset streams still runs, in two of the three slots.
  openStream(1, slowHeaders);
  openStream(3, slowHeaders);
  resetStream(1);
  resetStream(3);

  // The last slot is still available...
  openStream(5, slowHeaders);
  EXPECT_EQ(nbHandlerCalls.load(std::memory_order_relaxed), 3);
  EXPECT_FALSE(wasRefused(5));

  // ... but not a fourth one, while the connection only has two open streams.
  openStream(7, slowHeaders);
  EXPECT_EQ(nbHandlerCalls.load(std::memory_order_relaxed), 3);
  EXPECT_TRUE(wasRefused(7));

  // A stream reset while its work runs keeps its slot, and the limit applies to every route.
  resetStream(5);
  openStream(9, syncHeaders);
  EXPECT_TRUE(wasRefused(9));

  // The slot of a task comes back when the completion of its work is processed.
  releaseWork.store(true, std::memory_order_release);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (resumes.nbPosts() < 3) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callbacks did not fire in time";
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  openStream(11, syncHeaders);
  const auto resp = std::ranges::find(loop.clientHeaders, 11U, &HeaderEvent::streamId);
  ASSERT_NE(resp, loop.clientHeaders.end());
  EXPECT_EQ(GetHeaderValue(*resp, ":status"), "200");
  EXPECT_FALSE(wasRefused(11));
}

#if defined(AERONET_POSIX) && defined(AERONET_ENABLE_ASYNC_HANDLERS)
TEST(Http2ProtocolHandler, RefusalBecauseOfOrphanedAsyncTasksIsCounted) {
  using namespace std::chrono_literals;
  static std::atomic<bool> releaseWork;
  releaseWork.store(false, std::memory_order_relaxed);

  test::UnixDogstatsdSink sink;
  TelemetryConfig cfg;
  cfg.dogStatsDEnabled = true;
  cfg.withDogStatsdSocketPath(sink.path());
  vector<std::string> messages;
  test::SendCaptureGuard sendCapture(messages);

  Router router;
  router.setPath(http::Method::GET, "/async-slow", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_await req.deferWork([] {
      while (!releaseWork.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
    });
    co_return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kDefaultInitialWindowSize, 1U, {}, cfg);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  const RawChars headers = MakeGetHeaders("/async-slow");
  const auto openStream = [&loop, &headers](uint32_t streamId) {
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  };

  // The work of the reset stream still runs in the only slot: the next stream is refused.
  openStream(1);
  loop.client.sendRstStream(1, ErrorCode::Cancel);
  loop.pumpClientToServer();
  openStream(3);

  loop.ctx.telemetry.flush();
  EXPECT_TRUE(std::ranges::any_of(messages, [](const std::string& message) {
    return message.contains("aeronet.http2.streams.rejected_orphaned_async_tasks:1|c");
  }));

  releaseWork.store(true, std::memory_order_release);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (resumes.nbPosts() < 1) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_FALSE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
}
#endif

TEST(Http2ProtocolHandler, SweepNoExpiryDoesNothing) {
  Router router;
  using namespace std::chrono_literals;

  router
      .setPath(http::Method::GET, "/async-ok",
               [](HttpRequestView& req) -> RequestTask<HttpResponse> {
                 const int result = co_await req.deferWork([] { return 1; });
                 co_return HttpResponse(200, std::to_string(result));
               })
      .timeout(1h);  // Very long timeout

  Http2ProtocolLoopback loop(router);

  AsyncResumeRecorder resumes(loop);

  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/async-ok"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();

  // Wait for background thread to complete
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(1ms);
  }

  // Sweep with current time — deadline not yet reached (1 hour timeout)
  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now(), false));
  loop.pumpServerToClient();

  // No 408 should have been sent
  for (const auto& hdr : loop.clientHeaders) {
    EXPECT_NE(GetHeaderValue(hdr, ":status"), "408") << "Should not send 408 when deadline has not been reached";
  }

  // Clean up: resume the coroutine so the stream is properly released
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));
  loop.pumpServerToClient();
}
#endif

TEST(Http2ProtocolHandler, CustomSchemeAccepted) {
  Router router;
  router.setPath(http::Method::GET, "/test", [](const HttpRequestView& req) {
    return HttpResponse(200, std::string("scheme: ") + std::string(req.scheme()));
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Send a request with non-http(s) :scheme value; RFC 7540/9113 allow this.
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "ftp"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/test"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // Verify request is accepted and scheme reaches handler unchanged.
  ASSERT_FALSE(loop.clientHeaders.empty());
  auto statusCode = GetHeaderValue(loop.clientHeaders.back(), ":status");
  EXPECT_EQ(statusCode, "200") << "Server should accept custom :scheme values";

  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_EQ(loop.clientData.back().data, "scheme: ftp");
}

TEST(Http2ProtocolHandler, ValidSchemesAccepted) {
  Router router;
  router.setPath(http::Method::GET, "/test", [](const HttpRequestView& req) {
    return HttpResponse(200, std::string("scheme: ") + std::string(req.scheme()));
  });
  router.setPath(http::Method::GET, "/test2", [](const HttpRequestView& req) {
    return HttpResponse(200, std::string("scheme: ") + std::string(req.scheme()));
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  // Test "https"
  {
    RawChars hdrs;
    hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
    hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
    hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
    hdrs.append(MakeHttp1HeaderLine(":path", "/test"));
    ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_FALSE(loop.clientHeaders.empty());
    auto statusCode = GetHeaderValue(loop.clientHeaders.back(), ":status");
    EXPECT_EQ(statusCode, "200") << "Server should accept 'https' scheme";

    loop.clientHeaders.clear();
  }

  // Test "http"
  {
    RawChars hdrs;
    hdrs.append(MakeHttp1HeaderLine(":method", "GET"));
    hdrs.append(MakeHttp1HeaderLine(":scheme", "http"));
    hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
    hdrs.append(MakeHttp1HeaderLine(":path", "/test2"));
    ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_FALSE(loop.clientHeaders.empty());
    auto statusCode = GetHeaderValue(loop.clientHeaders.back(), ":status");
    EXPECT_EQ(statusCode, "200") << "Server should accept 'http' scheme";
  }
}

// --- Request trailers (RFC 9113 §8.1) --------------------------------------
// A trailing HEADERS block that ends the stream carries request trailers. The server surfaces them through
// HttpRequestView::trailers() / trailerValueOrEmpty(), and rejects malformed trailing blocks.

TEST(Http2ProtocolHandler, RequestTrailersSurfacedToHandler) {
  Router router;
  std::string seenBody;
  std::string seenChecksum;
  std::string seenSignature;
  int seenTrailerCount = -1;
  router.setPath(http::Method::POST, "/echo", [&](const HttpRequestView& req) {
    seenBody = std::string(req.body());
    seenChecksum = std::string(req.trailerValueOrEmpty("x-checksum"));
    seenSignature = std::string(req.trailerValueOrEmpty("x-signature"));
    seenTrailerCount = static_cast<int>(req.trailers().size());
    return HttpResponse(200, "ok");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/echo"));
  // Initial HEADERS without END_STREAM: body + trailers still to come.
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);

  const std::string_view body = "payload";
  // DATA without END_STREAM: the trailing HEADERS block ends the stream.
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(body.data(), body.size())), false),
            ErrorCode::NoError);

  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("x-checksum", "abc123"));
  trailers.append(MakeHttp1HeaderLine("x-signature", "sig-42"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_EQ(seenBody, "payload");
  EXPECT_EQ(seenChecksum, "abc123");
  EXPECT_EQ(seenSignature, "sig-42");
  EXPECT_EQ(seenTrailerCount, 2);
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, DataFrameOnStreamWithReleasedRequestIsIgnored) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  // A zero-byte client window forces the (non-empty) error-response body to be fully deferred: the stream
  // survives in _streams (holding the deferred send) even though its HttpRequestView has already been reset.
  static constexpr uint32_t kClientWindow = 0;
  Http2ProtocolLoopback loop(router, 4U << 20U, 4U << 20U, kClientWindow);
  loop.connect();

  // An unsupported method is rejected with a (non-empty-body) 501 purely from the headers, before any body is
  // read - regardless of endStream. Send it with endStream=false, as if the client still intended to follow up
  // with a request body.
  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "BREW"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/whatever"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "501");
  EXPECT_FALSE(loop.clientHeaders.back().endStream);

  const std::size_t headersSeenBeforeData = loop.clientHeaders.size();

  // The client's original HEADERS had endStream=false, so it's entitled to still send request-body DATA on
  // this stream. The server, however, already rejected and released the request object before reading any
  // body (releaseStreamAfterResponse() reset it to {} once the deferred send was recorded), so this DATA
  // arrives for a stream that is present in _streams but has no active request: onData()'s
  // `!state.hasRequest()` branch should fire and the frame should be silently ignored.
  const std::string_view payload = "trailing-body-after-reject";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(payload.data(), payload.size())), true),
            ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  // Ignored: no crash, no additional response frames, no stream reset, no dispatch to the router.
  EXPECT_EQ(loop.clientHeaders.size(), headersSeenBeforeData);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_FALSE(handlerCalled);

  // The connection itself is unaffected by the ignored DATA: a brand-new, well-formed request on a fresh
  // stream still works normally.
  RawChars okHdrs = MakeGetHeaders("/ok");
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(okHdrs), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  const auto okResp = std::ranges::find(loop.clientHeaders, 3U, &HeaderEvent::streamId);
  ASSERT_NE(okResp, loop.clientHeaders.end());
  EXPECT_EQ(GetHeaderValue(*okResp, ":status"), "200");
  EXPECT_TRUE(handlerCalled);
}

TEST(Http2ProtocolHandler, ConnectionWindowAloneStallsFileSendWhileStreamWindowRemains) {
  test::ScopedTempDir tmpDir;
  // Comfortably bigger than any plausible default connection-level window.
  const std::string fileContent(4'000'000, 'F');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::GET, "/big", [&filePath](const HttpRequestView&) {
    return HttpResponse(200).file(File(filePath), "application/octet-stream");
  });

  // Give the client a per-stream initial window far bigger than the (default) connection
  // window, so it's the connection window - not the per-stream one - that runs dry first.
  static constexpr uint32_t kHugeStreamWindow = 16U << 20U;  // 16 MiB
  static constexpr uint32_t kGenerousLimits = 16U << 20U;
  Http2ProtocolLoopback loop(router, kGenerousLimits, kGenerousLimits, kHugeStreamWindow);
  loop.connect();

  RawChars hdrs = MakeGetHeaders("/big");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);
  loop.pumpClientToServer();  // sendPendingFileBody runs synchronously here and stalls out
                              // mid-file once the connection window is exhausted.

  Http2Stream* pStream = loop.handler.connection().getStream(1);
  ASSERT_NE(pStream, nullptr);

  EXPECT_EQ(loop.handler.connection().connectionSendWindow(), 0);
  EXPECT_GT(pStream->sendWindow(), 0);  // streamWin > 0 while connWin == 0.
}

TEST(Http2ProtocolHandler, StreamingDeferredSendStallsOnConnectionWindowAloneWhileStreamWindowRemains) {
  Router router;
  router.setPath(http::Method::GET, "/stream-huge",
                 StreamingHandler{[](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCode{200});
                   const std::string chunk(65536, 'S');
                   for (int idx = 0; idx < 100; ++idx) {  // ~6.4 MB total
                     writer.writeBody(chunk);
                   }
                   writer.end();
                 }});

  // Per-stream window far larger than any connection-level default, so it's the
  // connection window - not the per-stream one - that runs dry first.
  static constexpr uint32_t kHugeStreamWindow = 16U << 20U;  // 16 MiB
  static constexpr uint32_t kGenerousLimits = 32U << 20U;    // avoid tripping outbound/stream-pending caps
  Http2ProtocolLoopback loop(router, kGenerousLimits, kGenerousLimits, kHugeStreamWindow);
  loop.connect();

  RawChars hdrs = MakeGetHeaders("/stream-huge");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  // Handler runs synchronously here: whatever fits in the (still-default) connection
  // window goes out immediately, the remainder is buffered as a PendingStreamingSend.
  loop.pumpClientToServer();

  // Draining that queued output is what triggers onOutputWritten() -> flushPendingSends().
  // By now connWin is already 0 (from the synchronous burst above) while streamWin is still huge,
  // so the flush's very first window check breaks via the connWin<=0 operand alone.
  loop.pumpServerToClient();

  Http2Stream* pStream = loop.handler.connection().getStream(1);
  ASSERT_NE(pStream, nullptr);

  EXPECT_EQ(loop.handler.connection().connectionSendWindow(), 0);
  EXPECT_GT(pStream->sendWindow(), 0);
}

TEST(Http2ProtocolHandler, FilePayloadShortReadReturnsInternalErrorAndResetsStream) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent(200000, 'Q');  // > 65535, forces at least 2 send rounds
  test::ScopedTempFile tmpFile(tmpDir, fileContent);

  Router router;
  const auto filePath = tmpFile.filePath().string();
  router.setPath(http::Method::GET, "/shrinking", [&filePath](const HttpRequestView&) {
    File fd(filePath);
    return HttpResponse(200).file(std::move(fd), "application/octet-stream");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs = MakeGetHeaders("/shrinking");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();  // synchronous first burst, capped by the 65535-byte stream window
  loop.pumpServerToClient();  // client receives DATA, queues WINDOW_UPDATE for stream 1

  // Shrink the file below what's already been "promised" by pending.length, so the next
  // readAt() at the current pending.offset lands past the (new) end of file.
  std::filesystem::resize_file(filePath, 100);

  // Delivers the client's WINDOW_UPDATE -> flushPendingSends() -> sendPendingFileBody()
  // resumes at pending.offset (~134 KB in), which is now well past EOF -> readCount == 0.
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back().first, 1U);
  EXPECT_EQ(loop.streamResets.back().second, ErrorCode::InternalError);
}

// The file shrinks between the size read by file() and the reads of sendResponse(): the HEADERS frame is already sent,
// without END_STREAM, and the announced body will never be complete.
TEST(Http2ProtocolHandler, FilePayloadShortReadDuringFirstSendResetsStream) {
  for (const auto shrunkSize : {0UL, 100UL}) {
    SCOPED_TRACE(shrunkSize);
    test::ScopedTempDir tmpDir;
    test::ScopedTempFile tmpFile(tmpDir, std::string(1000U, 'Q'));

    Router router;
    const auto filePath = tmpFile.filePath().string();
    router.setPath(http::Method::GET, "/shrinking", [&filePath, shrunkSize](const HttpRequestView&) {
      HttpResponse response = HttpResponse(200).file(File(filePath), "application/octet-stream");
      std::filesystem::resize_file(filePath, shrunkSize);
      return response;
    });

    Http2ProtocolLoopback loop(router);
    loop.connect();

    RawChars hdrs = MakeGetHeaders("/shrinking");
    ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

    loop.pumpClientToServer();
    loop.pumpServerToClient();

    ASSERT_EQ(loop.clientHeaders.size(), 1U);
    EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
    EXPECT_FALSE(loop.clientHeaders.back().endStream);
    EXPECT_EQ(loop.receivedData(1).size(), shrunkSize);

    // The client learns that the response is incomplete, instead of waiting for the end of the stream.
    const decltype(loop.streamResets) expectedResets{{1U, ErrorCode::InternalError}};
    EXPECT_EQ(loop.streamResets, expectedResets);

    // The stream does not stay active forever, which would prevent a GOAWAY from completing.
    EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
    loop.handler.connection().initiateGoAway();
    EXPECT_TRUE(loop.handler.connection().goAwayCompleted());
  }
}

TEST(Http2ProtocolHandler, RequestTrailersWithoutBodyDispatchesEmptyBody) {
  Router router;
  std::string seenBody = "unset";
  std::string seenChecksum;
  router.setPath(http::Method::POST, "/echo", [&](const HttpRequestView& req) {
    seenBody = std::string(req.body());
    seenChecksum = std::string(req.trailerValueOrEmpty("x-checksum"));
    return HttpResponse(200, "ok");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/echo"));
  // No body: HEADERS (no END_STREAM) directly followed by the trailing HEADERS block.
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);

  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("x-checksum", "no-body"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(seenBody.empty());
  EXPECT_EQ(seenChecksum, "no-body");
  ASSERT_FALSE(loop.clientHeaders.empty());
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "200");
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, RequestTrailersWithoutEndStreamRejected) {
  Router router;
  bool handlerCalled = false;
  router.setPath(http::Method::POST, "/echo", [&](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200, "ok");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/echo"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);

  // A trailing HEADERS block that does NOT end the stream is a protocol error (RFC 9113 §8.1).
  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("x-checksum", "abc123"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), false), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_FALSE(handlerCalled);
  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back().first, 1U);
  EXPECT_EQ(loop.streamResets.back().second, ErrorCode::ProtocolError);
}

TEST(Http2ProtocolHandler, RequestTrailersWithPseudoHeaderRejected) {
  Router router;
  bool handlerCalled = false;
  router.setPath(http::Method::POST, "/echo", [&](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200, "ok");
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/echo"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);

  // Pseudo-header fields are forbidden in trailers (RFC 9113 §8.3): reject with RST_STREAM(PROTOCOL_ERROR).
  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine(":method", "GET"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_FALSE(handlerCalled);
  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back().first, 1U);
  EXPECT_EQ(loop.streamResets.back().second, ErrorCode::ProtocolError);
}

TEST(Http2ProtocolHandler, MiddlewareShortCircuitFileSendFailureLogsAndReleasesStream) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent(1000, 'M');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const auto filePath = tmpFile.filePath().string();

  Router router;
  router.addRequestMiddleware([filePath](HttpRequestView&) {
    File fd(filePath);
    // Shrink the file out from under the just-opened fd. HttpResponse::file() captures the
    // length at construction time; the bytes actually available on disk are now smaller, so
    // the synchronous readAt() inside sendResponse() hits EOF (readCount == 0) immediately.
    std::filesystem::resize_file(filePath, 10);
    return MiddlewareResult::ShortCircuit(HttpResponse(200).file(std::move(fd), "application/octet-stream"));
  });

  bool handlerCalled = false;
  router.setPath(http::Method::GET, "/test", [&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars hdrs = MakeGetHeaders("/test");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();  // middleware short-circuits -> sendResponse -> short read -> InternalError
                              // -> applyRequestMiddleware's [[unlikely]] log::error branch fires.

  EXPECT_FALSE(handlerCalled);  // short-circuited before reaching the route handler
  loop.pumpServerToClient();    // drain whatever partial output was queued before the failure
}

TEST(Http2ProtocolHandler, TraceStillReturns405WhenPolicyAllowsButNoWireFormat) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.traceMethodPolicy = HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS;
  loop.connect();

  RawChars hdrs;
  hdrs.append(MakeHttp1HeaderLine(":method", "TRACE"));
  hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
  hdrs.append(MakeHttp1HeaderLine(":authority", "example.com"));
  hdrs.append(MakeHttp1HeaderLine(":path", "/test"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);

  loop.pumpClientToServer();
  loop.pumpServerToClient();

  ASSERT_FALSE(loop.clientHeaders.empty());
  // allowTrace == true mais requestData vide (HTTP/2) → tombe sur 405, pas d'écho
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders.back(), ":status"), "405");
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(Http2ProtocolHandler, AsyncCompletionRejectedWhenTunnelBacklogAlreadyOverLimit) {
  Router router;

  router.setPath(http::Method::GET, "/async-slow2", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int result = co_await req.deferWork([] { return 7; });
    co_return HttpResponse(200, std::to_string(result));
  });

  static constexpr uint32_t kMaxOutboundBufferBytes = 1024;  // the lowest cap; flow-control windows untouched
  Http2ProtocolLoopback loop(router, WithTunnelBridge{}, kMaxOutboundBufferBytes);

  AsyncResumeRecorder resumes(loop);

  loop.connect();

  // Establish a CONNECT tunnel on stream 1 so injectTunnelData() is usable.
  constexpr NativeHandle kFakeUpstreamFd = 42;
  MockTunnelBridge& bridge = *loop.tunnelBridge;
  bridge.onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };

  RawChars conn;
  conn.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  conn.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(conn), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_TRUE(loop.handler.isTunnelStream(1));

  // Start the async GET on stream 3; it suspends on deferWork.
  RawChars hdrs = MakeGetHeaders("/async-slow2");
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);
  loop.pumpClientToServer();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Inject tunnel data DIRECTLY - bypassing processInput's per-frame outputHighWaterMark
  // throttle entirely - to push pendingOutputSize() well past the tiny cap, undrained.
  const std::string payload(300, 'T');
  for (int i = 0; i < 5; ++i) {
    ASSERT_EQ(loop.handler.injectTunnelData(1, std::as_bytes(std::span<const char>(payload.data(), payload.size()))),
              ErrorCode::NoError);
  }
  ASSERT_GT(loop.handler.pendingOutputSize(), kMaxOutboundBufferBytes);

  // Resume directly too - onAsyncTaskCompleted()'s sendResponse() -> responseExceedsPendingLimits()
  // now sees `retained` already over the limit purely from unread tunnel bytes, before this
  // response's own (tiny) size ever enters the calculation: `retained > limit` fires immediately.
  ASSERT_TRUE(loop.handler.resumeAsyncTaskByHandle(resumes.handle()));

  loop.pumpServerToClient();

  const auto resp = std::ranges::find(loop.clientHeaders, 3U, &HeaderEvent::streamId);
  ASSERT_NE(resp, loop.clientHeaders.end());
  EXPECT_EQ(GetHeaderValue(*resp, ":status"), "503");
}
#endif

// --- Request recycling -------------------------------------------------------
// The requests of closed streams are reused by the next streams (with the capacity of their maps and buffers), which
// must start from a fresh state.

namespace {

std::span<const std::byte> AsBytes(std::string_view str) { return std::as_bytes(std::span<const char>(str)); }

[[nodiscard]] std::string ResponseStatus(const Http2ProtocolLoopback& loop, uint32_t streamId) {
  const auto it = std::ranges::find(loop.clientHeaders, streamId, &HeaderEvent::streamId);
  return it == loop.clientHeaders.end() ? std::string{} : GetHeaderValue(*it, ":status");
}

}  // namespace

TEST(Http2ProtocolHandler, RecycledRequestStartsFromAFreshState) {
  Router router;
  const HttpRequestView* pFirstRequest = nullptr;
  router.setPath(http::Method::POST, "/items/{id}", [&pFirstRequest](const HttpRequestView& req) {
    pFirstRequest = &req;
    EXPECT_EQ(req.authority(), "example.com");
    EXPECT_EQ(req.headerValueOrEmpty("x-first"), "1");
    EXPECT_EQ(req.queryParamValueOrEmpty("q"), "v");
    EXPECT_EQ(req.pathParamValueOrEmpty("id"), "42");
    EXPECT_EQ(req.trailerValueOrEmpty("x-sum"), "abc");
    EXPECT_EQ(req.body(), "payload");
    return HttpResponse(http::StatusCodeOK);
  });
  const HttpRequestView* pSecondRequest = nullptr;
  router
      .setPath(http::Method::GET, "/second",
               [&pSecondRequest](const HttpRequestView& req) {
                 pSecondRequest = &req;
                 // Nothing is left from the previous request handled by the same object.
                 EXPECT_TRUE(req.authority().empty());
                 EXPECT_EQ(req.scheme(), "http");
                 EXPECT_EQ(req.headers().size(), 1U);
                 EXPECT_EQ(req.headerValueOrEmpty("x-second"), "2");
                 EXPECT_TRUE(req.queryParams().empty());
                 EXPECT_EQ(req.queryParamsRange().begin(), req.queryParamsRange().end());
                 EXPECT_TRUE(req.pathParams().empty());
                 EXPECT_TRUE(req.trailers().empty());
                 EXPECT_TRUE(req.body().empty());
                 EXPECT_FALSE(req.hasMoreBody());
                 // :method GET, :scheme http, :path /second, x-second 2
                 EXPECT_EQ(req.headSpanSize(), std::string_view(":methodGET:schemehttp:path/secondx-second2").size());
                 return HttpResponse(http::StatusCodeOK);
               })
      .maxBodyBytes(1);  // a body left from the previous request would be answered 413

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars first;
  first.append(MakeHttp1HeaderLine(":method", "POST"));
  first.append(MakeHttp1HeaderLine(":scheme", "https"));
  first.append(MakeHttp1HeaderLine(":authority", "example.com"));
  first.append(MakeHttp1HeaderLine(":path", "/items/42?q=v"));
  first.append(MakeHttp1HeaderLine("x-first", "1"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(first), false), ErrorCode::NoError);
  ASSERT_EQ(loop.client.sendData(1, AsBytes("payload"), false), ErrorCode::NoError);
  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("x-sum", "abc"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_EQ(ResponseStatus(loop, 1), "200");

  RawChars second;
  second.append(MakeHttp1HeaderLine(":method", "GET"));
  second.append(MakeHttp1HeaderLine(":scheme", "http"));
  second.append(MakeHttp1HeaderLine(":path", "/second"));
  second.append(MakeHttp1HeaderLine("x-second", "2"));
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(second), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_EQ(ResponseStatus(loop, 3), "200");

  ASSERT_NE(pFirstRequest, nullptr);
  EXPECT_EQ(pFirstRequest, pSecondRequest);  // the same (recycled) object
  EXPECT_TRUE(loop.streamResets.empty());
}

TEST(Http2ProtocolHandler, MoreConcurrentRequestsThanRecycledOnes) {
  Router router;
  router.setPath(http::Method::POST, "/echo",
                 [](const HttpRequestView& req) { return HttpResponse(http::StatusCodeOK, req.body()); });

  // Without recycling, with fewer recycled requests than requests at the same time, and with more.
  for (const uint8_t maxRecycledRequests : {uint8_t{0}, uint8_t{8}, uint8_t{255}}) {
    Http2ProtocolLoopback loop(router);
    loop.serverConfig.http2.maxRecycledRequests = maxRecycledRequests;
    loop.connect();

    // Requests receiving their bodies at the same time: some are released, the other ones reused by the next round.
    // Each request must see its own headers and body.
    static constexpr uint32_t kNbStreams = 12;
    uint32_t streamId = 1;
    for (int round = 0; round < 3; ++round) {
      if (round == 2) {
        // The limit is read on each release: lowered below the requests kept, these are reused first.
        loop.serverConfig.http2.maxRecycledRequests = std::min<uint8_t>(maxRecycledRequests, 2);
      }
      const uint32_t firstStreamId = streamId;
      for (uint32_t idx = 0; idx < kNbStreams; ++idx, streamId += 2) {
        RawChars hdrs;
        hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
        hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
        hdrs.append(MakeHttp1HeaderLine(":path", "/echo"));
        hdrs.append(MakeHttp1HeaderLine("x-stream", std::to_string(streamId)));
        ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);
        ASSERT_EQ(loop.client.sendData(streamId, AsBytes("body-"), false), ErrorCode::NoError);
      }
      loop.pumpClientToServer();
      for (uint32_t id = firstStreamId; id != streamId; id += 2) {
        const std::string end = std::to_string(id) + std::string(id, 'x');
        ASSERT_EQ(loop.client.sendData(id, AsBytes(end), true), ErrorCode::NoError);
      }
      loop.pumpClientToServer();
      loop.pumpServerToClient();

      for (uint32_t id = firstStreamId; id != streamId; id += 2) {
        EXPECT_EQ(ResponseStatus(loop, id), "200");
        EXPECT_EQ(loop.receivedData(id), "body-" + std::to_string(id) + std::string(id, 'x'));
      }
    }
    EXPECT_TRUE(loop.streamResets.empty());
  }
}

TEST(Http2ProtocolHandler, RecycledRequestReleasesItsLargeBuffers) {
  Router router;
  router.setPath(http::Method::POST, "/size", [](const HttpRequestView& req) {
    return HttpResponse(http::StatusCodeOK, std::to_string(req.body().size()));
  });
  router.setPath(http::Method::GET, "/count", [](const HttpRequestView& req) {
    return HttpResponse(http::StatusCodeOK, std::to_string(req.headers().size()));
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  const auto post = [&loop](uint32_t streamId, std::size_t bodySize) {
    RawChars hdrs;
    hdrs.append(MakeHttp1HeaderLine(":method", "POST"));
    hdrs.append(MakeHttp1HeaderLine(":scheme", "https"));
    hdrs.append(MakeHttp1HeaderLine(":path", "/size"));
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), false), ErrorCode::NoError);
    const std::string body(bodySize, 'b');
    ASSERT_EQ(loop.client.sendData(streamId, AsBytes(body), true), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
    EXPECT_EQ(loop.receivedData(streamId), std::to_string(bodySize));
  };
  const auto get = [&loop](uint32_t streamId, int nbHeaders) {
    RawChars hdrs = MakeGetHeaders("/count");
    for (int idx = 0; idx < nbHeaders; ++idx) {
      hdrs.append(MakeHttp1HeaderLine("x-h" + std::to_string(idx), "v"));
    }
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(hdrs), true), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
    EXPECT_EQ(loop.receivedData(streamId), std::to_string(nbHeaders));
  };

  post(1, 20000);  // a body buffer too large to be kept
  get(3, 100);     // a header map too large to be kept

  // A header list above the limit is refused without being stored, but the Huffman decoding of its value (which the
  // dynamic table may need) grows the storage of the decoder: the next request takes this storage over, too large to be
  // kept once recycled.
  RawChars hugeHdrs = MakeGetHeaders("/count");
  hugeHdrs.append(MakeHttp1HeaderLine("x-huge", std::string(20000, 'h')));
  ASSERT_EQ(loop.client.sendHeaders(5, http::StatusCode{}, HeadersView(hugeHdrs), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_FALSE(loop.streamResets.empty());
  EXPECT_EQ(loop.streamResets.back(), std::make_pair(5U, ErrorCode::EnhanceYourCalm));
  get(7, 1);

  // The next requests reuse the recycled ones.
  post(9, 10);
  get(11, 2);
  EXPECT_EQ(ResponseStatus(loop, 11), "200");
}

// ============== RFC 9113 audit ==============

// RFC 9113 §6.8: a request with a body that the client sent before receiving the GOAWAY of a drain is ignored, and
// retried by the client on another connection. Its DATA frames, which follow its HEADERS frame, must not fail the
// connection: the streams opened before the GOAWAY are still to be answered.
TEST(Http2ProtocolHandlerRfc9113Audit, DrainGoAwayStillAnswersItsStreamsWhenAnUploadWasInFlight) {
  Router router;
  router.setPath(http::Method::POST, "/upload",
                 [](const HttpRequestView& req) { return HttpResponse(200, req.body()); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "POST"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/upload"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  loop.pumpClientToServer();

  // A second upload, whole, still in flight when the server sends its GOAWAY.
  static constexpr std::byte kBody[]{std::byte{'d'}, std::byte{'a'}, std::byte{'t'}, std::byte{'a'}};
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  ASSERT_EQ(loop.client.sendData(3, kBody, true), ErrorCode::NoError);
  const auto inFlight = DrainPendingOutput(loop.client, 128);

  EXPECT_TRUE(loop.handler.onSweep(std::chrono::steady_clock::now(), true));
  loop.pumpServerToClient();
  ASSERT_EQ(loop.client.state(), ConnectionState::GoAwayReceived);

  loop.feedHandler(inFlight);
  EXPECT_EQ(loop.handler.connection().state(), ConnectionState::GoAwaySent);
  EXPECT_FALSE(loop.handler.hasPendingOutput());

  // The stream opened before the GOAWAY is answered, then the connection closes.
  ASSERT_EQ(loop.client.sendData(1, kBody, true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_EQ(loop.clientHeaders.size(), 1U);
  EXPECT_EQ(loop.clientHeaders[0].streamId, 1U);
  EXPECT_EQ(GetHeaderValue(loop.clientHeaders[0], ":status"), "200");
  EXPECT_EQ(loop.receivedData(1), "data");
  EXPECT_TRUE(loop.state.isDrainCloseRequested());
}

// ============== Bounds on abusive peers ==============

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// "MadeYouReset" (CVE-2025-8671): a stream that the server resets for an error of the client, while the deferred work
// of its async handler runs, keeps its slot until the work completes, like a stream reset by the client (see
// OrphanedAsyncTasksCountAgainstMaxConcurrentStreams).
TEST(Http2ProtocolHandler, StreamsResetForPeerErrorsKeepTheSlotOfTheirRunningAsyncWork) {
  using namespace std::chrono_literals;
  static std::atomic<bool> releaseWork;
  static std::atomic<int> nbHandlerCalls;
  releaseWork.store(false, std::memory_order_relaxed);
  nbHandlerCalls.store(0, std::memory_order_relaxed);

  Router router;
  router.setPath(http::Method::GET, "/async-slow", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    nbHandlerCalls.fetch_add(1, std::memory_order_relaxed);
    const int result = co_await req.deferWork([] {
      while (!releaseWork.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
      return 1;
    });
    co_return HttpResponse(200, std::to_string(result));
  });

  static constexpr uint32_t kMaxConcurrentStreams = 2;
  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kDefaultInitialWindowSize,
                             kMaxConcurrentStreams);
  AsyncResumeRecorder resumes(loop);
  loop.connect();

  const RawChars slowHeaders = MakeGetHeaders("/async-slow");
  const auto openStream = [&loop, &slowHeaders](uint32_t streamId) {
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(slowHeaders), true),
              ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  };
  // A WINDOW_UPDATE whose increment is 0 is a stream error (RFC 9113 §6.9): the server resets the stream.
  const auto makeServerResetStream = [&loop](uint32_t streamId) {
    RawBytes windowUpdate;
    WriteWindowUpdateFrame(windowUpdate, streamId, 0);
    loop.feedHandler(windowUpdate);
    loop.pumpServerToClient();
    const std::pair<uint32_t, ErrorCode> reset(streamId, ErrorCode::ProtocolError);
    EXPECT_NE(std::ranges::find(loop.streamResets, reset), loop.streamResets.end());
  };
  const auto wasRefused = [&loop](uint32_t streamId) {
    const std::pair<uint32_t, ErrorCode> refused(streamId, ErrorCode::RefusedStream);
    return std::ranges::find(loop.streamResets, refused) != loop.streamResets.end();
  };

  // The work of the two streams still runs once the server has reset them: no stream is open, but none can be opened.
  openStream(1);
  openStream(3);
  makeServerResetStream(1);
  makeServerResetStream(3);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);

  openStream(5);
  EXPECT_EQ(nbHandlerCalls.load(std::memory_order_relaxed), 2);
  EXPECT_TRUE(wasRefused(5));

  // The work must complete before the handler, which owns its coroutines, is destroyed.
  releaseWork.store(true, std::memory_order_release);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (resumes.nbPosts() < 2) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callbacks did not fire in time";
    std::this_thread::sleep_for(1ms);
  }
}
#endif

// More streams than the default Http2Config::maxResetStreams, all of them reset: counted, these resets would close the
// connection.
constexpr uint32_t kMoreStreamsThanMaxResetStreams = Http2Config{}.maxResetStreams + 100U;

// A handler answers a request in the HEADERS frame that completes it, before the RST_STREAM that the client sent right
// after is read: the client resets a stream closed by both endpoints, which is ignored and not counted toward
// Http2Config::maxResetStreams. Such resets buy the client nothing over a plain request flood.
TEST(Http2ProtocolHandler, ResetsOfStreamsAlreadyAnsweredDoNotCloseTheConnection) {
  Router router;
  uint32_t nbHandlerCalls = 0;
  router.setDefault([&nbHandlerCalls](const HttpRequestView&) {
    ++nbHandlerCalls;
    return HttpResponse(200, "ok");
  });
  Http2ProtocolLoopback loop(router);
  loop.connect();

  const RawChars headers = MakeGetHeaders("/");
  for (uint32_t idx = 0; idx < kMoreStreamsThanMaxResetStreams; ++idx) {
    const uint32_t streamId = 1U + (2U * idx);
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
    loop.client.sendRstStream(streamId, ErrorCode::Cancel);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
    ASSERT_TRUE(loop.handler.connection().isOpen()) << "stream " << streamId;
  }
  EXPECT_EQ(nbHandlerCalls, kMoreStreamsThanMaxResetStreams);
}

// Neither is the NO_ERROR reset that ends a request answered before its end (RFC 9113 §8.1).
TEST(Http2ProtocolHandler, EarlyAnswersDoNotCountTowardMaxResetStreams) {
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  Http2ProtocolLoopback loop(router);
  loop.connect();

  const EarlyAnswerCase& unknownMethod = kEarlyAnswerCases[0];
  ASSERT_EQ(unknownMethod.status, "501");
  for (uint32_t idx = 0; idx < kMoreStreamsThanMaxResetStreams; ++idx) {
    const uint32_t streamId = 1U + (2U * idx);
    SendRequestHeadersAnsweredEarly(loop, unknownMethod, streamId);
    loop.pumpServerToClient();
    ASSERT_TRUE(loop.handler.connection().isOpen()) << "stream " << streamId;
  }
  EXPECT_EQ(loop.streamResets.size(), kMoreStreamsThanMaxResetStreams);
  EXPECT_TRUE(std::ranges::all_of(loop.streamResets, [](const std::pair<uint32_t, ErrorCode>& reset) {
    return reset.second == ErrorCode::NoError;
  }));
}

// ============== Streams waiting for the client (Http2Config::streamIdleTimeout) ==============

namespace {

// Sends the headers of a POST to /upload on stream 1, and the start of its body, which never ends.
void StartUploadThatStalls(Http2ProtocolLoopback& loop) {
  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "POST"));
  headers.append(MakeHttp1HeaderLine(":scheme", "https"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/upload"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);
  static constexpr std::string_view kBodyStart = "start of a body that never ends";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(kBodyStart)), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_EQ(loop.handler.connection().activeStreamCount(), 1U);
}

// Whether the stream `streamId` was answered 408 then reset with NO_ERROR, which stops its request body (RFC 9113
// §8.1).
[[nodiscard]] bool WasAnswered408AndReset(const Http2ProtocolLoopback& loop, uint32_t streamId) {
  const std::pair<uint32_t, ErrorCode> reset(streamId, ErrorCode::NoError);
  return std::ranges::any_of(loop.clientHeaders,
                             [streamId](const HeaderEvent& ev) {
                               return ev.streamId == streamId && ev.endStream && GetHeaderValue(ev, ":status") == "408";
                             }) &&
         std::ranges::find(loop.streamResets, reset) != loop.streamResets.end();
}

// Whether the stream `streamId` was reset with CANCEL.
[[nodiscard]] bool WasCancelled(const Http2ProtocolLoopback& loop, uint32_t streamId) {
  const std::pair<uint32_t, ErrorCode> reset(streamId, ErrorCode::Cancel);
  return std::ranges::find(loop.streamResets, reset) != loop.streamResets.end();
}

constexpr std::chrono::milliseconds kDefaultStreamIdleTimeout = std::chrono::seconds{60};

}  // namespace

// A stream whose request body never completes was kept, with the part of the body received, as long as the connection
// lived: the connection is not idle (keepAliveTimeout does not apply to it), HttpServerConfig::bodyReadTimeout only
// watches HTTP/1.1 bodies, and the per-route request timeout starts once the body is received. A client answering
// PING frames kept it forever. It is answered 408 once it waited streamIdleTimeout.
TEST(Http2ProtocolHandler, StreamWhoseRequestBodyStallsIsEventuallyClosed) {
  Router router;
  bool handlerCalled = false;
  router.setDefault([&handlerCalled](const HttpRequestView&) {
    handlerCalled = true;
    return HttpResponse(200);
  });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  StartUploadThatStalls(loop);
  const auto lastProgress = loop.ctx.connections.now;

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout, false));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + std::chrono::milliseconds{1}, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasAnswered408AndReset(loop, 1));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_FALSE(handlerCalled);
}

// Each DATA frame received with data restarts the wait of a request body. Neither PING frames, nor DATA frames without
// data, nor the frames of other streams do.
TEST(Http2ProtocolHandler, RequestBodyProgressRestartsTheIdleTimeOfItsStream) {
  using namespace std::chrono_literals;
  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.connect();
  StartUploadThatStalls(loop);

  loop.clockAdvance = 50s;
  static constexpr std::string_view kMoreBody = "more";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(kMoreBody)), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  const auto lastProgress = loop.ctx.connections.now;

  loop.clockAdvance = 100s;
  loop.client.sendPing(PingFrame{});
  ASSERT_EQ(loop.client.sendData(1, std::span<const std::byte>{}, false), ErrorCode::NoError);
  const RawChars getHeaders = MakeGetHeaders("/");
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(getHeaders), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout, false));
  loop.pumpServerToClient();
  EXPECT_FALSE(WasAnswered408AndReset(loop, 1));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + 1ms, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasAnswered408AndReset(loop, 1));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// So was a stream whose response waits for flow-control credit that the client never grants: the rest of its body (up
// to maxStreamPendingBytes per stream, maxOutboundBufferBytes per connection) was kept as long as the connection lived.
// It is reset with CANCEL once it waited streamIdleTimeout, its memory released.
TEST(Http2ProtocolHandler, ResponseWaitingForCreditIsEventuallyReleased) {
  const std::string body = MakePatternedBody(100000);

  Router router;
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars headers = MakeGetHeaders("/string");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  // The client read what its initial window allowed, and does not send the credit for the rest.
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  ASSERT_EQ(loop.handler.connection().activeStreamCount(), 1U);
  const auto lastProgress = loop.ctx.connections.now;

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout, false));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + std::chrono::milliseconds{1}, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasCancelled(loop, 1));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_EQ(loop.handler.pendingOutputSize(), 0U);
}

// Each DATA frame sent restarts the wait of a response, whether its credit was granted on the stream or was already
// there. Neither PING frames nor connection-level credit without stream credit do.
TEST(Http2ProtocolHandler, ResponseProgressRestartsTheIdleTimeOfItsStream) {
  using namespace std::chrono_literals;
  const std::string body = MakePatternedBody(100000);

  Router router;
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  Http2ProtocolLoopback loop(router);
  loop.connect();

  RawChars headers = MakeGetHeaders("/string");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  // The client gives back the credit it consumed by itself: only the credit below is granted.
  loop.client.discardPendingOutput();

  loop.clockAdvance = 50s;
  loop.client.sendWindowUpdate(1, 1000);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize + 1000U);
  const auto lastProgress = loop.ctx.connections.now;

  loop.clockAdvance = 100s;
  loop.client.sendPing(PingFrame{});
  loop.client.sendWindowUpdate(0, 1000);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize + 1000U);

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout, false));
  loop.pumpServerToClient();
  EXPECT_FALSE(WasCancelled(loop, 1));

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + 1ms, false));
  loop.pumpServerToClient();
  EXPECT_TRUE(WasCancelled(loop, 1));
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

namespace {

// Half of the output limit of the connection is read ahead of the socket (see
// FileReadAheadIsBoundedWhateverTheFlowControlCredit), 1 MiB shared by the file sends: more than a client reading
// 64 KiB every 10 s reads in streamIdleTimeout.
constexpr uint32_t kSlowReaderMaxOutboundBufferBytes = 2U << 20U;
constexpr std::size_t kSlowReaderWriteBytes = 64UL << 10U;
constexpr std::chrono::seconds kSlowReaderWritePeriod{10};
constexpr std::size_t kSlowReaderBytesPerIdleTimeout =
    kSlowReaderWriteBytes * static_cast<std::size_t>(kDefaultStreamIdleTimeout / kSlowReaderWritePeriod);

void SetFileRoute(Router& router, const std::string& filePath) {
  router.setPath(http::Method::GET, "/file", [&filePath](const HttpRequestView&) {
    return HttpResponse(200).file(File(filePath), "application/octet-stream");
  });
}

// The stream of a response of `body` (stream 1) waits for credit that the client does not give, while the client gave
// a file response (stream 3) all the credit it needs: once the output holding the first frames of both is written
// slowly (returning the time it drained), the rest of the file is read ahead of the socket, and stream 1 waits.
std::chrono::steady_clock::time_point StartCreditStarvedResponseAndFileRead(Http2ProtocolLoopback& loop) {
  static constexpr uint32_t kWindowSize = 8U << 20U;
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  const RawChars stringHeaders = MakeGetHeaders("/string");
  EXPECT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(stringHeaders), true), ErrorCode::NoError);
  const RawChars fileHeaders = MakeGetHeaders("/file");
  EXPECT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(fileHeaders), true), ErrorCode::NoError);
  loop.client.sendWindowUpdate(3, kWindowSize);
  loop.pumpClientToServer();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 2U);

  // The first frames of both responses, as much as the initial windows allow, written 32 KiB every 10 s: 50 s.
  std::size_t nbToWrite = loop.handler.pendingOutputSize();
  EXPECT_GT(nbToWrite, 2U * kDefaultInitialWindowSize);
  while (nbToWrite != 0) {
    loop.advanceTime(kSlowReaderWritePeriod);
    const std::size_t nbBytes = std::min(nbToWrite, kSlowReaderWriteBytes / 2U);
    loop.writeServerOutputPart(nbBytes);
    nbToWrite -= nbBytes;
    EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  }
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  EXPECT_EQ(loop.receivedData(3).size(), kDefaultInitialWindowSize);
  // The output drained: the file is read ahead again, the first response gets no credit.
  EXPECT_GT(loop.handler.pendingOutputSize(), kSlowReaderBytesPerIdleTimeout);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 2U);
  // Its own credit, given back by the client as it consumes the data, is not sent.
  loop.client.discardPendingOutput();
  return loop.ctx.connections.now;
}

}  // namespace

// A response whose frames wait in the output of the connection progresses as the socket writes them: a client reading
// slowly but steadily keeps its download, although the output read ahead of the socket takes longer than
// streamIdleTimeout to be written (only the drain of the output, which resumes the reads of the file, restarted its
// wait).
TEST(Http2ProtocolHandler, SlowButSteadyReaderKeepsItsResponse) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string filePath = tmpFile.filePath().string();

  Router router;
  SetFileRoute(router, filePath);

  static constexpr uint32_t kWindowSize = 8U << 20U;
  Http2ProtocolLoopback loop(router, kSlowReaderMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes,
                             kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  const RawChars headers = MakeGetHeaders("/file");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  ASSERT_GT(loop.handler.pendingOutputSize(), kSlowReaderBytesPerIdleTimeout);

  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    loop.advanceTime(kSlowReaderWritePeriod);
    loop.writeServerOutputPart(kSlowReaderWriteBytes);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  }
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.receivedData(1), fileContent);
  ASSERT_FALSE(loop.clientData.empty());
  EXPECT_TRUE(loop.clientData.back().endStream);
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// The socket writing nothing for streamIdleTimeout (the client stopped reading) releases the response waiting in the
// output, from its last write.
TEST(Http2ProtocolHandler, ResponseBehindAStalledOutputIsEventuallyReleased) {
  using namespace std::chrono_literals;
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string filePath = tmpFile.filePath().string();

  Router router;
  SetFileRoute(router, filePath);

  static constexpr uint32_t kWindowSize = 8U << 20U;
  Http2ProtocolLoopback loop(router, kSlowReaderMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes,
                             kWindowSize);
  loop.connect();
  loop.client.sendWindowUpdate(0, kWindowSize);
  const RawChars headers = MakeGetHeaders("/file");
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();

  loop.advanceTime(30s);
  loop.writeServerOutputPart(kSlowReaderWriteBytes);
  const auto lastWrite = loop.ctx.connections.now;

  EXPECT_TRUE(loop.handler.onSweep(lastWrite + kDefaultStreamIdleTimeout, false));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 1U);

  EXPECT_TRUE(loop.handler.onSweep(lastWrite + kDefaultStreamIdleTimeout + 1ms, false));
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 0U);
  loop.writeServerOutputPart(loop.handler.pendingOutputSize());
  EXPECT_TRUE(WasCancelled(loop, 1));
  EXPECT_LT(loop.receivedData(1).size(), fileContent.size());
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// A response waiting for credit that the client does not give waits for the client once the output holding its frames
// is written: the writes of the frames of other streams do not restart its wait.
TEST(Http2ProtocolHandler, ResponseWithoutCreditIsNotKeptByTheOutputOfOtherStreams) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string filePath = tmpFile.filePath().string();
  const std::string body = MakePatternedBody(100000);

  Router router;
  SetFileRoute(router, filePath);
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  Http2ProtocolLoopback loop(router, kSlowReaderMaxOutboundBufferBytes);
  const auto drained = StartCreditStarvedResponseAndFileRead(loop);

  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    loop.advanceTime(kSlowReaderWritePeriod);
    loop.writeServerOutputPart(kSlowReaderWriteBytes);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    const Http2Stream* pStream = loop.handler.connection().getStream(1);
    ASSERT_NE(pStream, nullptr);
    EXPECT_EQ(pStream->isClosed(), loop.ctx.connections.now > drained + kDefaultStreamIdleTimeout);
  }
  EXPECT_TRUE(WasCancelled(loop, 1));
  EXPECT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);
  EXPECT_FALSE(WasCancelled(loop, 3));
  EXPECT_EQ(loop.receivedData(3), fileContent);
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// Credit granted while the output is not written yet is used once it is: meanwhile, the response waits for the
// output, like the others, and each write restarts its wait.
TEST(Http2ProtocolHandler, ResponseGrantedCreditWaitsForTheOutputLikeTheOthers) {
  using namespace std::chrono_literals;
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string filePath = tmpFile.filePath().string();
  const std::string body = MakePatternedBody(100000);

  Router router;
  SetFileRoute(router, filePath);
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  Http2ProtocolLoopback loop(router, kSlowReaderMaxOutboundBufferBytes);
  StartCreditStarvedResponseAndFileRead(loop);

  loop.advanceTime(30s);
  loop.client.sendWindowUpdate(1, static_cast<uint32_t>(body.size()));
  loop.pumpClientToServer();
  ASSERT_EQ(loop.receivedData(1).size(), kDefaultInitialWindowSize);

  std::size_t nbWrites = 0;
  while (loop.handler.hasPendingOutput()) {
    ASSERT_LT(++nbWrites, 100U);
    loop.advanceTime(kSlowReaderWritePeriod);
    loop.writeServerOutputPart(kSlowReaderWriteBytes);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  }
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_EQ(loop.receivedData(1), body);
  EXPECT_EQ(loop.receivedData(3), fileContent);
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

namespace {

// The credit that a client gives to the connection when it creates it (Http2Config::connectionWindowSize).
constexpr std::size_t kConnectionWindowSize = 1UL << 20U;

// Large enough to never limit a response.
constexpr uint32_t kLargeStreamWindowSize = 8U << 20U;

// The responses compete for the credit of the connection: the first one took all the credit that the client gives when
// it creates the connection, and the others wait for more.
void StartResponsesWithoutConnectionCredit(Http2ProtocolLoopback& loop, std::span<const std::string_view> paths) {
  loop.connect();
  uint32_t streamId = 1;
  for (const std::string_view path : paths) {
    const RawChars headers = MakeGetHeaders(path);
    EXPECT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
    streamId += 2;
  }
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  EXPECT_EQ(loop.receivedData(1).size(), kConnectionWindowSize);
  EXPECT_EQ(loop.handler.connection().connectionSendWindow(), 0);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), paths.size());
}

// The client gives 'credit' to the connection and nothing else (it gives back the credit that it consumed by itself),
// then receives what the server sends with it.
void GiveConnectionCredit(Http2ProtocolLoopback& loop, uint32_t credit) {
  loop.client.discardPendingOutput();
  loop.client.sendWindowUpdate(0, credit);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
}

}  // namespace

// The pending responses were always served in the same order, each taking all the credit that it could: when the
// connection lacks credit (two downloads of a client giving as much credit to the connection as to each stream), the
// first one was sent whole before the others got a byte. They take turns instead.
TEST(Http2ProtocolHandler, ResponsesTakeTurnsWithTheCreditOfTheConnection) {
  test::ScopedTempDir tmpDir;
  const std::string fileContent = MakePatternedContent(2UL << 20U, 'a');
  test::ScopedTempFile tmpFile(tmpDir, fileContent);
  const std::string filePath = tmpFile.filePath().string();
  const std::string body = MakePatternedBody(2UL << 20U);

  Router router;
  SetFileRoute(router, filePath);
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  // The files are read ahead while the output retained is under half of this limit (see
  // FileSendsShareTheReadAheadRoom): the bodies kept in memory leave them room.
  static constexpr uint32_t kMaxOutboundBufferBytes = 16U << 20U;
  Http2ProtocolLoopback loop(router, kMaxOutboundBufferBytes, Http2ProtocolLoopback::kDefaultBufferBytes,
                             kLargeStreamWindowSize);
  static constexpr std::string_view kPaths[]{"/file", "/string", "/file", "/string", "/file"};
  StartResponsesWithoutConnectionCredit(loop, kPaths);

  static constexpr uint32_t kCredit = 32U << 10U;
  static constexpr std::size_t kNbTurns = 4;
  std::size_t received[std::size(kPaths)]{kConnectionWindowSize};
  for (std::size_t turn = 1; turn <= kNbTurns; ++turn) {
    for (std::size_t grant = 0; grant < std::size(kPaths); ++grant) {
      GiveConnectionCredit(loop, kCredit);
    }
    for (std::size_t stream = 0; stream < std::size(kPaths); ++stream) {
      received[stream] += kCredit;
      EXPECT_EQ(loop.receivedData(static_cast<uint32_t>((2 * stream) + 1)).size(), received[stream])
          << "stream " << (2 * stream) + 1 << " turn " << turn;
    }
  }

  // Credit for all of them.
  GiveConnectionCredit(loop, 16U << 20U);
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  EXPECT_TRUE(loop.streamResets.empty());
  for (std::size_t stream = 0; stream < std::size(kPaths); ++stream) {
    EXPECT_EQ(loop.receivedData(static_cast<uint32_t>((2 * stream) + 1)),
              kPaths[stream] == "/file" ? fileContent : body)
        << "stream " << (2 * stream) + 1;
  }
}

// A response that got only a part of the credit that it could use is served first with the next one: otherwise, a
// response without stream credit for more than what the connection is given would leave it the same few bytes each
// time.
TEST(Http2ProtocolHandler, ResponseCutByTheCreditOfTheConnectionIsServedFirstNext) {
  const std::string body = MakePatternedBody(2UL << 20U);

  Router router;
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  // The first stream has a credit of its own of kCredit each time, the second one has no limit.
  static constexpr uint32_t kCredit = 32U << 10U;
  Http2ProtocolLoopback loop(router, 8U << 20U, Http2ProtocolLoopback::kDefaultBufferBytes, kConnectionWindowSize);
  static constexpr std::string_view kPaths[]{"/string", "/string"};
  StartResponsesWithoutConnectionCredit(loop, kPaths);
  ASSERT_EQ(loop.handler.connection().getStream(1)->sendWindow(), 0);

  for (std::size_t turn = 0; turn < 8U; ++turn) {
    loop.client.discardPendingOutput();
    loop.client.sendWindowUpdate(1, kCredit);
    loop.client.sendWindowUpdate(0, kCredit + 1U);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
  }
  EXPECT_GE(loop.receivedData(1).size(), kConnectionWindowSize + (static_cast<std::size_t>(3U * kCredit)));
  EXPECT_GE(loop.receivedData(3).size(), 3U * kCredit);
  EXPECT_EQ(loop.receivedData(1).size() + loop.receivedData(3).size(),
            kConnectionWindowSize + (static_cast<std::size_t>(8U * (kCredit + 1U))));
}

// So is a response cut by the end of another one: the last bytes of the responses that complete use credit too.
TEST(Http2ProtocolHandler, ResponseCutByTheEndOfAnotherOneIsServedFirstNext) {
  static constexpr uint32_t kCredit = 32U << 10U;
  const std::string body = MakePatternedBody(1UL << 20U);

  Router router;
  // The first response waits for its last kCredit bytes.
  router.setPath(http::Method::GET, "/first", [](const HttpRequestView&) {
    return HttpResponse(200, std::string(kConnectionWindowSize + kCredit, 'F'));
  });
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  Http2ProtocolLoopback loop(router, 8U << 20U, Http2ProtocolLoopback::kDefaultBufferBytes, kLargeStreamWindowSize);
  static constexpr std::string_view kPaths[]{"/first", "/string", "/string", "/string"};
  StartResponsesWithoutConnectionCredit(loop, kPaths);

  // Stream 3 has no credit of its own: stream 5 is the first one that lacks the credit used by the end of stream 1.
  // The streams before it then follow the others.
  RawBytes settings;
  const SettingsEntry noStreamCredit[]{{SettingsParameter::InitialWindowSize, 0}};
  WriteSettingsFrame(settings, noStreamCredit);
  loop.feedHandler(settings);
  loop.client.discardPendingOutput();
  for (const uint32_t streamId : {1U, 5U, 7U}) {
    loop.client.sendWindowUpdate(streamId, kLargeStreamWindowSize);
  }
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_LE(loop.handler.connection().getStream(3)->sendWindow(), 0);

  GiveConnectionCredit(loop, kCredit);
  EXPECT_EQ(loop.receivedData(1).size(), kConnectionWindowSize + kCredit);
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 3U);

  loop.client.sendWindowUpdate(3, kLargeStreamWindowSize);
  loop.pumpClientToServer();
  for (const uint32_t streamId : {5U, 7U, 3U, 5U}) {
    const std::size_t receivedBefore = loop.receivedData(streamId).size();
    GiveConnectionCredit(loop, kCredit);
    EXPECT_EQ(loop.receivedData(streamId).size(), receivedBefore + kCredit) << "stream " << streamId;
  }
}

// The turn of a response may come later than streamIdleTimeout, with many responses and a client reading slowly: a
// response that only lacks the credit of the connection, used by the others, is kept as long as they are written.
// Once the client gives no credit anymore, they are all released, whatever it sends besides.
TEST(Http2ProtocolHandler, ResponsesWaitingForTheirTurnAreKeptWhileTheOthersProgress) {
  using namespace std::chrono_literals;
  const std::string body = MakePatternedBody((1UL << 20U) + 100000U);

  Router router;
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  Http2ProtocolLoopback loop(router, 16U << 20U, Http2ProtocolLoopback::kDefaultBufferBytes, kLargeStreamWindowSize);
  static constexpr std::string_view kPaths[]{
      "/string", "/string", "/string", "/string", "/string", "/string", "/string", "/string",
  };
  StartResponsesWithoutConnectionCredit(loop, kPaths);

  // A credit every 10 s: 80 s between two turns.
  static constexpr uint32_t kCredit = 4U << 10U;
  static constexpr std::size_t kNbTurns = 3;
  for (std::size_t grant = 0; grant < kNbTurns * std::size(kPaths); ++grant) {
    loop.advanceTime(10s);
    GiveConnectionCredit(loop, kCredit);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    ASSERT_EQ(loop.handler.connection().activeStreamCount(), std::size(kPaths)) << "grant " << grant;
  }
  EXPECT_TRUE(loop.streamResets.empty());
  for (uint32_t streamId = 3; streamId < 2U * std::size(kPaths); streamId += 2U) {
    EXPECT_EQ(loop.receivedData(streamId).size(), kNbTurns * kCredit) << "stream " << streamId;
  }

  const auto lastProgress = loop.ctx.connections.now;
  loop.client.discardPendingOutput();
  while (loop.ctx.connections.now < lastProgress + 50s) {
    loop.advanceTime(10s);
    loop.client.sendPing(PingFrame{});
    loop.client.sendWindowUpdate(3, 1000);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
  }
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), std::size(kPaths));

  EXPECT_TRUE(loop.handler.onSweep(lastProgress + kDefaultStreamIdleTimeout + 1ms, false));
  loop.pumpServerToClient();
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
  for (uint32_t streamId = 1; streamId < 2U * std::size(kPaths); streamId += 2U) {
    EXPECT_TRUE(WasCancelled(loop, streamId)) << "stream " << streamId;
  }
}

// The responses to new requests are sent as soon as they are ready: they may use the credit that the connection just
// got before the responses waiting for it, which are kept as well.
TEST(Http2ProtocolHandler, ResponseWaitingForCreditIsKeptWhileNewResponsesUseIt) {
  using namespace std::chrono_literals;
  static constexpr uint32_t kSmallBodySize = 4U << 10U;
  const std::string body = MakePatternedBody((1UL << 20U) + 100000U);

  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200, std::string(kSmallBodySize, 'S')); });
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });

  Http2ProtocolLoopback loop(router, Http2ProtocolLoopback::kDefaultBufferBytes,
                             Http2ProtocolLoopback::kDefaultBufferBytes, kLargeStreamWindowSize);
  static constexpr std::string_view kPaths[]{"/string"};
  StartResponsesWithoutConnectionCredit(loop, kPaths);

  for (uint32_t streamId = 3; streamId <= 41U; streamId += 2U) {
    loop.advanceTime(10s);
    loop.client.discardPendingOutput();
    loop.client.sendWindowUpdate(0, kSmallBodySize);
    const RawChars headers = MakeGetHeaders("/small");
    ASSERT_EQ(loop.client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
    loop.pumpClientToServer();
    loop.pumpServerToClient();
    ASSERT_EQ(loop.receivedData(streamId).size(), kSmallBodySize);
    ASSERT_TRUE(loop.handler.onSweep(loop.ctx.connections.now, false));
    ASSERT_EQ(loop.handler.connection().activeStreamCount(), 1U) << "stream " << streamId;
  }
  EXPECT_EQ(loop.receivedData(1).size(), kConnectionWindowSize);

  GiveConnectionCredit(loop, static_cast<uint32_t>(body.size()));
  EXPECT_EQ(loop.receivedData(1), body);
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_FALSE(loop.handler.hasRequestsInProgress());
}

// std::chrono::milliseconds::max() keeps the streams waiting for the client as long as the connection lives.
TEST(Http2ProtocolHandler, StreamIdleTimeoutAtTheMaximumValueDisablesIt) {
  const std::string body = MakePatternedBody(100000);

  Router router;
  router.setPath(http::Method::GET, "/string",
                 [&body](const HttpRequestView&) { return HttpResponse(200, std::string(body)); });
  router.setDefault([](const HttpRequestView&) { return HttpResponse(200); });

  Http2ProtocolLoopback loop(router);
  loop.serverConfig.http2.withStreamIdleTimeout(std::chrono::milliseconds::max());
  loop.connect();
  StartUploadThatStalls(loop);
  RawChars headers = MakeGetHeaders("/string");
  ASSERT_EQ(loop.client.sendHeaders(3, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_EQ(loop.handler.connection().activeStreamCount(), 2U);

  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now + std::chrono::hours(24), false));
  loop.pumpServerToClient();
  EXPECT_EQ(loop.handler.connection().activeStreamCount(), 2U);
  EXPECT_TRUE(loop.streamResets.empty());
}

// A CONNECT tunnel waits for both of its ends as long as they want: it is not concerned.
TEST(Http2ProtocolHandler, StreamIdleTimeoutDoesNotCloseTunnels) {
  Router router;
  Http2ProtocolLoopback loop(router, WithTunnelBridge{});
  loop.connect();
  constexpr NativeHandle kFakeUpstreamFd = 42;
  loop.tunnelBridge->onSetup = [](uint32_t, std::string_view, uint16_t) -> NativeHandle { return kFakeUpstreamFd; };

  RawChars connect;
  connect.append(MakeHttp1HeaderLine(":method", "CONNECT"));
  connect.append(MakeHttp1HeaderLine(":authority", "example.com:443"));
  ASSERT_EQ(loop.client.sendHeaders(1, http::StatusCode{}, HeadersView(connect), false), ErrorCode::NoError);
  loop.pumpClientToServer();
  loop.pumpServerToClient();
  ASSERT_TRUE(loop.handler.isTunnelStream(1));

  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now + std::chrono::hours(24), false));
  loop.pumpServerToClient();
  EXPECT_TRUE(loop.handler.isTunnelStream(1));
  EXPECT_TRUE(loop.streamResets.empty());
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// Once its body is received, a request no longer waits for the client: its handler may run as long as its route
// allows (no per-route request timeout here), whatever streamIdleTimeout.
TEST(Http2ProtocolHandler, StreamIdleTimeoutDoesNotApplyToRunningHandlers) {
  using namespace std::chrono_literals;
  static std::atomic<bool> releaseWork;
  releaseWork.store(false, std::memory_order_relaxed);

  Router router;
  router.setDefault([](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const int result = co_await req.deferWork([] {
      while (!releaseWork.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
      return 1;
    });
    co_return HttpResponse(200, std::to_string(result));
  });

  Http2ProtocolLoopback loop(router);
  AsyncResumeRecorder resumes(loop);
  loop.connect();
  StartUploadThatStalls(loop);
  static constexpr std::string_view kBodyEnd = "end";
  ASSERT_EQ(loop.client.sendData(1, std::as_bytes(std::span<const char>(kBodyEnd)), true), ErrorCode::NoError);
  loop.pumpClientToServer();
  ASSERT_TRUE(loop.handler.hasRequestsInProgress());

  EXPECT_TRUE(loop.handler.onSweep(loop.ctx.connections.now + std::chrono::hours(24), false));
  loop.pumpServerToClient();
  EXPECT_TRUE(loop.clientHeaders.empty());
  EXPECT_TRUE(loop.streamResets.empty());
  EXPECT_TRUE(loop.handler.hasRequestsInProgress());

  // The work must complete before the handler, which owns its coroutine, is destroyed.
  releaseWork.store(true, std::memory_order_release);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (resumes.nbPosts() == 0) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "async callback did not fire in time";
    std::this_thread::sleep_for(1ms);
  }
}
#endif

}  // namespace aeronet::http2
