#pragma once

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-protocol-handler.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/router.hpp"
#include "aeronet/telemetry-config.hpp"
#include "aeronet/tunnel-bridge.hpp"
#include "aeronet/vector.hpp"
#include "test-server-context.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <coroutine>

#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/request-task.hpp"
#endif

// The loopback of the Http2ProtocolHandler tests: a handler connected to an HTTP/2 client in memory, and the helpers
// that build their requests and read their responses.
namespace aeronet::http2 {

using ::aeronet::test::kCachedDate;
using ::aeronet::test::TestServerContext;

// A HEADERS frame (and its CONTINUATION frames) received by the client.
struct HeaderEvent {
  uint32_t streamId{0};
  bool endStream{false};
  vector<std::pair<std::string, std::string>> headers;
};

// A DATA frame received by the client.
struct DataEvent {
  uint32_t streamId{0};
  bool endStream{false};
  std::string data;
};

// A RST_STREAM frame: the stream and its error code.
using StreamReset = std::pair<uint32_t, ErrorCode>;
using StreamResets = vector<StreamReset>;

// Whether 'ev' has the field 'name' with 'value'.
[[nodiscard]] bool HasHeader(const HeaderEvent& ev, std::string_view name, std::string_view value);

// The value of the field 'name' of 'ev', empty if absent.
[[nodiscard]] std::string GetHeaderValue(const HeaderEvent& ev, std::string_view name);

// The bytes of 'str'.
[[nodiscard]] inline std::span<const std::byte> AsBytes(std::string_view str) {
  return std::as_bytes(std::span<const char>(str));
}

// A header block of 'fields', in this order (pseudo-header fields included).
[[nodiscard]] RawChars MakeHeaders(std::initializer_list<http::HeaderView> fields);

// The header block of a request of 'method' on 'path', with :scheme https and :authority example.com, then 'fields'.
[[nodiscard]] RawChars MakeRequestHeaders(std::string_view method, std::string_view path,
                                          std::initializer_list<http::HeaderView> fields = {});

// The header block of a GET request of 'path' (see MakeRequestHeaders()).
[[nodiscard]] RawChars MakeGetHeaders(std::string_view path, std::initializer_list<http::HeaderView> fields = {});

// The header block of a CONNECT request (RFC 9113 §8.5): :method and :authority only.
[[nodiscard]] RawChars MakeConnectHeaders(std::string_view authority = "example.com:443");

// Serves the file 'filePath' (application/octet-stream) on 'method' 'path'.
void SetFileRoute(Router& router, std::string_view path, std::string filePath, http::Method method = http::Method::GET);

// A SETTINGS frame setting SETTINGS_INITIAL_WINDOW_SIZE to 'initialWindowSize'.
[[nodiscard]] RawBytes InitialWindowSizeSettings(uint32_t initialWindowSize);

// 'size' bytes cycling through the 26 lower-case letters.
[[nodiscard]] std::string MakePatternedBody(std::size_t size);

// 'size' bytes cycling through the 23 characters from 'first'.
[[nodiscard]] std::string MakePatternedContent(std::size_t size, char first);

// A telemetry configuration sending its DogStatsD metrics to the socket 'socketPath'.
[[nodiscard]] TelemetryConfig DogStatsDTelemetry(std::string_view socketPath);

// The whole pending output of 'conn' or 'handler', written in at most 'maxChunks' writes.
[[nodiscard]] vector<std::byte> DrainPendingOutput(Http2Connection& conn, std::size_t maxChunks = 128);
[[nodiscard]] vector<std::byte> DrainPendingOutput(Http2ProtocolHandler& handler, std::size_t maxChunks = 128);

// Test mock for ITunnelBridge that delegates to std::function members.
class MockTunnelBridge final : public ITunnelBridge {
 public:
  TunnelSetup setupTunnel(uint32_t streamId, std::string_view host, uint16_t port) override;

  bool writeTunnel(NativeHandle upstreamFd, std::span<const std::byte> data) override;

  void shutdownTunnelWrite(NativeHandle upstreamFd) override;

  bool closeTunnel(NativeHandle upstreamFd, bool streamFailed) override;

  void onTunnelWindowUpdate(NativeHandle upstreamFd) override;

  void abandonTunnel(uint32_t streamId) override { abandonedStreams.push_back(streamId); }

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
  // Answer Overloaded, as the server does when too many host names are being resolved.
  bool overloaded{false};
  // Returned by writeTunnel(): false when the upstream does not keep up.
  bool upstreamWritable{true};
  // Returned by closeTunnel(): false when the upstream of a tunnel ended on both sides still writes the last bytes of
  // its client.
  bool upstreamClosesAtOnce{true};
};

// Tag of the Http2ProtocolLoopback constructor whose handler owns a MockTunnelBridge, for the CONNECT tunnel tests.
struct WithTunnelBridge {};

// Tag of the Http2ProtocolLoopback constructor whose server context has the given telemetry.
struct WithTelemetry {
  TelemetryConfig config;
};

// An Http2ProtocolHandler and an HTTP/2 client connection exchanging their output in memory. The client records the
// frames it receives.
class Http2ProtocolLoopback {
 public:
  static constexpr uint32_t kDefaultBufferBytes = 4U << 20U;

  explicit Http2ProtocolLoopback(Router& router, uint32_t maxOutboundBufferBytes = kDefaultBufferBytes,
                                 uint32_t maxStreamPendingBytes = kDefaultBufferBytes,
                                 uint32_t clientInitialWindowSize = kDefaultInitialWindowSize,
                                 uint32_t serverMaxConcurrentStreams = 0,
                                 std::unique_ptr<MockTunnelBridge> mockTunnelBridge = {},
                                 TelemetryConfig telemetryConfig = {});

  // The handler owns a MockTunnelBridge, configured through tunnelBridge.
  Http2ProtocolLoopback(Router& router, WithTunnelBridge withTunnelBridge,
                        uint32_t maxOutboundBufferBytes = kDefaultBufferBytes);

  Http2ProtocolLoopback(Router& router, WithTelemetry withTelemetry);

  // Exchanges the prefaces and the SETTINGS frames of both endpoints.
  void connect();

  // Delivers the pending output of the client to the server.
  void pumpClientToServer(std::size_t maxChunks = 128);

  // Delivers the pending output of the server to the client.
  void pumpServerToClient(std::size_t maxChunks = 128);

  // pumpClientToServer(), then pumpServerToClient().
  void roundTrip() {
    pumpClientToServer();
    pumpServerToClient();
  }

  // Makes the client send 'headers' on stream 'streamId', without delivering them.
  void sendHeaders(uint32_t streamId, const RawChars& headers, bool endStream = true);

  // Makes the client send 'data' in a DATA frame on stream 'streamId', without delivering it.
  void sendData(uint32_t streamId, std::string_view data, bool endStream);

  // Makes the client send the request 'headers' on stream 'streamId', then lets the server answer it (roundTrip()).
  void request(uint32_t streamId, const RawChars& headers, bool endStream = true);

  // Feeds 'bytes' to the handler, as read from the socket at the time of the event loop.
  void feedHandler(std::span<const std::byte> bytes);

  // Writes the whole pending output of the server to the client at once, like a socket taking all of it: the output
  // produced by this write (the deferred sends that it resumes) stays pending.
  void writeServerOutputOnce();

  // Writes at most 'maxBytes' of the pending output of the server, like a socket taking only part of it: the client
  // processes the frames received whole, the rest of a frame once written.
  void writeServerOutputPart(std::size_t maxBytes);

  // Moves the time of the event loop 'duration' later, without input (see feedHandler()).
  void advanceTime(std::chrono::steady_clock::duration duration);

  // The DATA payloads received by the client on a stream.
  [[nodiscard]] std::string receivedData(uint32_t streamId) const;

  // The value of the field 'name' of the response on stream 'streamId' (its first HEADERS frame), empty if absent.
  [[nodiscard]] std::string responseField(uint32_t streamId, std::string_view name) const;

  // The :status of the response on stream 'streamId', empty without response.
  [[nodiscard]] std::string status(uint32_t streamId) const { return responseField(streamId, ":status"); }

  // The last RST_STREAM received by the client, {0, NO_ERROR} without one.
  [[nodiscard]] StreamReset lastStreamReset() const {
    return streamResets.empty() ? StreamReset{} : streamResets.back();
  }

  // Whether the last DATA frame received by the client ends its stream.
  [[nodiscard]] bool lastDataEndsStream() const { return !clientData.empty() && clientData.back().endStream; }

  // Feeds 'bytes' to 'conn', until it fails, closes or receives a GOAWAY.
  static void feedConn(Http2Connection& conn, std::span<const std::byte> bytes);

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
  StreamResets streamResets;
  // The bytes written by writeServerOutputPart() that do not make a whole frame yet.
  vector<std::byte> clientInput;

  // Added to the time of the reads of the server (see feedHandler()): the input fed after raising it arrives that much
  // later.
  std::chrono::steady_clock::duration clockAdvance{};
};

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// Reads the coroutine resumptions posted to the server context of a loopback by the deferred work of its async
// handlers (which the event loop of a server would process).
class AsyncResumeRecorder {
 public:
  explicit AsyncResumeRecorder(Http2ProtocolLoopback& loop) : _pCtx(&loop.ctx) {}

  // The number of posts since the construction. Takes the new ones from the server context, as its event loop would:
  // they live in the frames of their coroutines.
  [[nodiscard]] int nbPosts();

  // Waits (5 s at most) until the deferred work posted 'nbExpectedPosts' resumptions.
  [[nodiscard]] ::testing::AssertionResult waitForPosts(int nbExpectedPosts);

  // The coroutine of the last post acknowledged by nbPosts().
  [[nodiscard]] std::coroutine_handle<> handle() const noexcept { return _lastHandle; }

 private:
  ::aeronet::internal::ServerContext* _pCtx;
  std::coroutine_handle<> _lastHandle;
  int _nbPosts{0};
};

// Deferred work running until released, which outlives the events of its stream (a reset, a timeout, a connection
// error): HoldWork() before the request, WaitUntilWorkReleased() in the work, then ReleaseWork(). The work must
// complete before the handler that owns its coroutines is destroyed: once released, wait for its posts
// (AsyncResumeRecorder::waitForPosts()).
void HoldWork();
void WaitUntilWorkReleased();
void ReleaseWork();

// An async handler answering 200 with the result of its deferred work, which runs until released (see HoldWork()).
RequestTask<HttpResponse> AnswerHeldWork(HttpRequestView& req);
#endif

}  // namespace aeronet::http2
