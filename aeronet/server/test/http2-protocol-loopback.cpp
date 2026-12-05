#include "http2-protocol-loopback.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-helpers.hpp"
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
#include "aeronet/internal/date-header-cache.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/telemetry-config.hpp"
#include "aeronet/tunnel-bridge.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <atomic>
#include <coroutine>
#include <mutex>
#include <thread>

#include "aeronet/request-task.hpp"
#endif

namespace aeronet::http2 {
namespace {

// The wall clock of the tests: kCachedDate, in seconds since the epoch.
std::time_t CachedDateSeconds(std::time_t* /*unused*/) { return 784111777; }

template <class OutputSource>
vector<std::byte> DrainOutputOf(OutputSource& source, std::size_t maxChunks) {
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
      std::ranges::copy(AsBytes(fragment), std::back_inserter(output));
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

}  // namespace

TestServerContext::TestServerContext(HttpServerConfig config, Router router)
    : ServerContext(std::move(config), std::move(router)) {
  dateHeader = ::aeronet::internal::DateHeaderCache(&CachedDateSeconds);
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // As the first run of a server.
  ensureThreadPool();
#endif
}

bool HasHeader(const HeaderEvent& ev, std::string_view name, std::string_view value) {
  return std::ranges::any_of(ev.headers, [&](const auto& kv) { return kv.first == name && kv.second == value; });
}

std::string GetHeaderValue(const HeaderEvent& ev, std::string_view name) {
  const auto it = std::ranges::find(ev.headers, name, [](const auto& kv) { return std::string_view(kv.first); });
  return it == ev.headers.end() ? std::string{} : it->second;
}

RawChars MakeHeaders(std::initializer_list<http::HeaderView> fields) {
  RawChars headers;
  for (const http::HeaderView& field : fields) {
    headers.append(MakeHttp1HeaderLine(field.name, field.value));
  }
  return headers;
}

RawChars MakeRequestHeaders(std::string_view method, std::string_view path,
                            std::initializer_list<http::HeaderView> fields) {
  RawChars headers =
      MakeHeaders({{":method", method}, {":scheme", "https"}, {":authority", "example.com"}, {":path", path}});
  for (const http::HeaderView& field : fields) {
    headers.append(MakeHttp1HeaderLine(field.name, field.value));
  }
  return headers;
}

RawChars MakeGetHeaders(std::string_view path, std::initializer_list<http::HeaderView> fields) {
  return MakeRequestHeaders("GET", path, fields);
}

RawChars MakeConnectHeaders(std::string_view authority) {
  return MakeHeaders({{":method", "CONNECT"}, {":authority", authority}});
}

void SetFileRoute(Router& router, std::string_view path, std::string filePath, http::Method method) {
  router.setPath(method, path, [filePath = std::move(filePath)](const HttpRequestView&) {
    return HttpResponse(200).file(File(filePath), "application/octet-stream");
  });
}

RawBytes InitialWindowSizeSettings(uint32_t initialWindowSize) {
  RawBytes settings;
  const SettingsEntry entries[]{SettingsEntry{SettingsParameter::InitialWindowSize, initialWindowSize}};
  WriteSettingsFrame(settings, entries);
  return settings;
}

std::string MakePatternedBody(std::size_t size) {
  std::string body(size, '\0');
  for (std::size_t idx = 0; idx < size; ++idx) {
    body[idx] = static_cast<char>('a' + (idx % 26U));
  }
  return body;
}

std::string MakePatternedContent(std::size_t size, char first) {
  std::string content(size, '\0');
  for (std::size_t idx = 0; idx < size; ++idx) {
    content[idx] = static_cast<char>(first + static_cast<char>(idx % 23U));
  }
  return content;
}

TelemetryConfig DogStatsDTelemetry(std::string_view socketPath) {
  TelemetryConfig config;
  config.dogStatsDEnabled = true;
  config.withDogStatsdSocketPath(socketPath);
  return config;
}

vector<std::byte> DrainPendingOutput(Http2Connection& conn, std::size_t maxChunks) {
  return DrainOutputOf(conn, maxChunks);
}

vector<std::byte> DrainPendingOutput(Http2ProtocolHandler& handler, std::size_t maxChunks) {
  return DrainOutputOf(handler, maxChunks);
}

ITunnelBridge::TunnelSetup MockTunnelBridge::setupTunnel(uint32_t streamId, std::string_view host, uint16_t port) {
  TunnelSetup setup;
  if (resolveInBackground) {
    setup.status = TunnelSetup::Status::Pending;
    return setup;
  }
  setup.upstreamFd = onSetup ? onSetup(streamId, host, port) : kInvalidHandle;
  setup.status = setup.upstreamFd != kInvalidHandle ? TunnelSetup::Status::Established : TunnelSetup::Status::Failed;
  return setup;
}

bool MockTunnelBridge::writeTunnel(NativeHandle upstreamFd, std::span<const std::byte> data) {
  if (onWrite) {
    onWrite(upstreamFd, data);
  }
  return upstreamWritable;
}

void MockTunnelBridge::shutdownTunnelWrite(NativeHandle upstreamFd) {
  if (onShutdownWrite) {
    onShutdownWrite(upstreamFd);
  }
}

bool MockTunnelBridge::closeTunnel(NativeHandle upstreamFd, bool streamFailed) {
  if (onClose) {
    onClose(upstreamFd, streamFailed);
  }
  return upstreamClosesAtOnce;
}

void MockTunnelBridge::onTunnelWindowUpdate(NativeHandle upstreamFd) {
  if (onWindowUpdate) {
    onWindowUpdate(upstreamFd);
  }
}

Http2ProtocolLoopback::Http2ProtocolLoopback(Router& router, uint32_t maxOutboundBufferBytes,
                                             uint32_t maxStreamPendingBytes, uint32_t clientInitialWindowSize,
                                             uint32_t serverMaxConcurrentStreams,
                                             std::unique_ptr<MockTunnelBridge> mockTunnelBridge,
                                             TelemetryConfig telemetryConfig)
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

  clientSink.onHeadersDecodedFn = [this](uint32_t streamId, const SvToSvMap& headers, bool endStream) {
    HeaderEvent ev;
    ev.streamId = streamId;
    ev.endStream = endStream;
    for (const auto& [name, value] : headers) {
      ev.headers.emplace_back(name, value);
    }
    clientHeaders.push_back(std::move(ev));
  };

  clientSink.onDataFn = [this](uint32_t streamId, std::span<const std::byte> data, bool endStream) {
    DataEvent ev;
    ev.streamId = streamId;
    ev.endStream = endStream;
    ev.data.assign(reinterpret_cast<const char*>(data.data()), data.size());
    clientData.push_back(std::move(ev));
  };

  clientSink.onStreamResetFn = [this](uint32_t streamId, ErrorCode errorCode) {
    streamResets.emplace_back(streamId, errorCode);
  };
}

Http2ProtocolLoopback::Http2ProtocolLoopback(Router& router, [[maybe_unused]] WithTunnelBridge withTunnelBridge,
                                             uint32_t maxOutboundBufferBytes)
    : Http2ProtocolLoopback(router, maxOutboundBufferBytes, kDefaultBufferBytes, kDefaultInitialWindowSize, 0,
                            std::make_unique<MockTunnelBridge>()) {}

Http2ProtocolLoopback::Http2ProtocolLoopback(Router& router, WithTelemetry withTelemetry)
    : Http2ProtocolLoopback(router, kDefaultBufferBytes, kDefaultBufferBytes, kDefaultInitialWindowSize, 0, {},
                            std::move(withTelemetry.config)) {}

void Http2ProtocolLoopback::connect() {
  client.sendClientPreface();
  roundTrip();
  roundTrip();

  ASSERT_EQ(handler.connection().state(), ConnectionState::Open);
  ASSERT_EQ(client.state(), ConnectionState::Open);
}

void Http2ProtocolLoopback::pumpClientToServer(std::size_t maxChunks) {
  const auto output = DrainPendingOutput(client, maxChunks);
  if (!output.empty()) {
    feedHandler(output);
  }
}

void Http2ProtocolLoopback::pumpServerToClient(std::size_t maxChunks) {
  const auto output = DrainPendingOutput(handler, maxChunks);
  if (!output.empty()) {
    feedConn(client, output);
  }
}

void Http2ProtocolLoopback::sendHeaders(uint32_t streamId, const RawChars& headers, bool endStream) {
  ASSERT_EQ(client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), endStream), ErrorCode::NoError);
}

void Http2ProtocolLoopback::sendData(uint32_t streamId, std::string_view data, bool endStream) {
  ASSERT_EQ(client.sendData(streamId, AsBytes(data), endStream), ErrorCode::NoError);
}

void Http2ProtocolLoopback::request(uint32_t streamId, const RawChars& headers, bool endStream) {
  sendHeaders(streamId, headers, endStream);
  roundTrip();
}

void Http2ProtocolLoopback::feedHandler(std::span<const std::byte> bytes) {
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

void Http2ProtocolLoopback::writeServerOutputOnce() {
  StringViewBuffer fragments;
  handler.getPendingOutputFragments(fragments);
  vector<std::byte> output;
  for (const std::string_view fragment : fragments) {
    const auto bytes = AsBytes(fragment);
    output.insert(output.end(), bytes.begin(), bytes.end());
  }
  handler.onOutputWritten(output.size());
  feedConn(client, output);
}

void Http2ProtocolLoopback::writeServerOutputPart(std::size_t maxBytes) {
  StringViewBuffer fragments;
  handler.getPendingOutputFragments(fragments);
  std::size_t nbWritten = 0;
  for (const std::string_view fragment : fragments) {
    const std::size_t nbBytes = std::min(fragment.size(), maxBytes - nbWritten);
    const auto bytes = AsBytes(fragment.substr(0, nbBytes));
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

void Http2ProtocolLoopback::advanceTime(std::chrono::steady_clock::duration duration) {
  clockAdvance += duration;
  ctx.connections.now = std::chrono::steady_clock::now() + clockAdvance;
}

std::string Http2ProtocolLoopback::receivedData(uint32_t streamId) const {
  std::string received;
  for (const DataEvent& ev : clientData) {
    if (ev.streamId == streamId) {
      received += ev.data;
    }
  }
  return received;
}

std::string Http2ProtocolLoopback::responseField(uint32_t streamId, std::string_view name) const {
  const auto it = std::ranges::find(clientHeaders, streamId, &HeaderEvent::streamId);
  return it == clientHeaders.end() ? std::string{} : GetHeaderValue(*it, name);
}

void Http2ProtocolLoopback::feedConn(Http2Connection& conn, std::span<const std::byte> bytes) {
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

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
namespace {

std::atomic<bool> gWorkReleased;

}  // namespace

int AsyncResumeRecorder::nbPosts() const {
  std::scoped_lock lock(_pCtx->updates.lock);
  return static_cast<int>(_pCtx->updates.asyncCallbacks.size());
}

::testing::AssertionResult AsyncResumeRecorder::waitForPosts(int nbExpectedPosts) const {
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (nbPosts() < nbExpectedPosts) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return ::testing::AssertionFailure()
             << "the deferred work did not post " << nbExpectedPosts << " resumptions in time";
    }
    std::this_thread::sleep_for(1ms);
  }
  return ::testing::AssertionSuccess();
}

std::coroutine_handle<> AsyncResumeRecorder::handle() const {
  std::scoped_lock lock(_pCtx->updates.lock);
  return _pCtx->updates.asyncCallbacks.empty() ? std::coroutine_handle<>{}
                                               : _pCtx->updates.asyncCallbacks.back().handle;
}

void HoldWork() { gWorkReleased.store(false, std::memory_order_relaxed); }

void WaitUntilWorkReleased() {
  using namespace std::chrono_literals;
  while (!gWorkReleased.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(1ms);
  }
}

void ReleaseWork() { gWorkReleased.store(true, std::memory_order_release); }

RequestTask<HttpResponse> AnswerHeldWork(HttpRequestView& req) {
  const int result = co_await req.deferWork([] {
    WaitUntilWorkReleased();
    return 1;
  });
  co_return HttpResponse(200, std::to_string(result));
}
#endif

}  // namespace aeronet::http2
