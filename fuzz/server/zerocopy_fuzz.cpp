#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "aeronet/file.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-event-sink.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/log.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/zerocopy-mode.hpp"
#include "server/simulated-kernel.hpp"

namespace aeronet::fuzz {
namespace {

// ---- The bodies

constexpr std::size_t kMaxBodySize = std::size_t{3} << 20U;

// Bytes that never repeat at a short distance: those of another response, or shifted, cannot go unnoticed.
const std::string& Content() {
  static const std::string kContent = [] {
    std::string content(kMaxBodySize + 256U, '\0');
    uint32_t state = 1;
    for (char& ch : content) {
      state = (state * 1664525U) + 1013904223U;
      ch = static_cast<char>(state >> 24U);
    }
    return content;
  }();
  return kContent;
}

// A body starts at any of the first 256 bytes: two responses of the same size differ.
std::string_view Body(std::size_t size, uint8_t start) { return std::string_view(Content()).substr(start, size); }

// The path of a file holding Content().
const std::string& ContentFile() {
  static const std::string kPath = [] {
    const int fd = ::memfd_create("aeronet-zerocopy-fuzz", MFD_CLOEXEC);
    EXPECT_EQ(::write(fd, Content().data(), Content().size()), static_cast<ssize_t>(Content().size()));
    return "/proc/self/fd/" + std::to_string(fd);
  }();
  return kPath;
}

// ---- The scenario

struct ServerSetup {
  uint32_t zerocopyMinBytes;
  uint32_t maxZerocopyPendingBytes;
  uint32_t maxOutboundBufferBytes;
  uint32_t maxLockedBytes;
  uint16_t keepAliveTimeoutMs;
  uint16_t streamIdleTimeoutMs;
  uint16_t pollIntervalMs;
  bool alwaysZerocopy;
  bool enableKeepAlive;
};

// The steps act on the connection of index 'cnx' modulo the number of connections.

// Opens a connection, whose client announces these HTTP/2 settings.
struct ConnectStep {
  bool http2;
  uint32_t sendBufferSize;
  uint32_t windowSize;
  uint32_t maxFrameSize;
};

enum class Route : uint8_t { Memory, Inline, Static, File, Stream, Slow };
constexpr uint8_t kNbRoutes = 6;

struct RequestStep {
  uint8_t cnx;
  uint8_t route;
  uint8_t start;
  uint32_t size;
};

// Starts an upload, whose body never ends before the end of the scenario, or sends more bytes of it.
struct UploadStep {
  uint8_t cnx;
};

struct TunnelStep {
  uint8_t cnx;
};

// The target of a tunnel sends more bytes.
struct TunnelDataStep {
  uint8_t tunnel;
  uint32_t size;
};

// The client reads and acknowledges bytes.
struct ReadStep {
  uint8_t cnx;
  uint32_t size;
};

// From now on, the client also reads that many bytes, and the kernel completes a send, during one write of the server
// out of 'period'.
struct ReadDuringWritesStep {
  uint8_t cnx;
  uint8_t period;
  uint32_t size;
};

struct CompleteStep {
  uint8_t cnx;
  uint8_t nbSends;
  bool copied;
  bool lastFirst;
};

struct PingStep {
  uint8_t cnx;
};

struct ResetStreamStep {
  uint8_t cnx;
  uint8_t stream;
};

struct ElapseStep {
  uint16_t ms;
};

struct SendBufferStep {
  uint8_t cnx;
  uint32_t size;
};

struct LockedMemoryStep {
  uint32_t maxBytes;
};

// A zerocopy send fails, once others succeeded.
struct FailedSendStep {
  uint8_t cnx;
  uint8_t nbSendsBefore;
  bool interrupted;  // or no buffer space
};

// The client closes its side during the n-th next write of the server, now if 0.
struct CloseClientStep {
  uint8_t cnx;
  uint8_t nbWrites;
  bool reset;
};

struct UpdateConfigStep {
  uint16_t keepAliveTimeoutMs;
  uint32_t maxZerocopyPendingBytes;
};

// The server stops there.
struct StopStep {};

using Action = std::variant<ConnectStep, RequestStep, UploadStep, TunnelStep, TunnelDataStep, ReadStep,
                            ReadDuringWritesStep, CompleteStep, PingStep, ResetStreamStep, ElapseStep, SendBufferStep,
                            LockedMemoryStep, FailedSendStep, CloseClientStep, UpdateConfigStep, StopStep>;

struct Step {
  Action action;
  // Whether the next step happens before the server sees this one.
  bool withNext;
};

// ---- The clients

// Writes that the server refused to the streaming handlers, their response exceeding maxOutboundBufferBytes: it is cut.
thread_local int nbRefusedWrites = 0;

// A response, a tunnel or an upload expected by a client.
struct Exchange {
  [[nodiscard]] bool mayBeCut() const noexcept { return isStreamed && nbRefusedWrites != 0; }

  // The bytes to receive, all of them unless it is a tunnel.
  std::string_view body;
  std::size_t nbReceived{0};
  int status{0};
  bool isStreamed{false};
  bool isTunnel{false};
  bool isUpload{false};
  bool ended{false};
  bool reset{false};
};

void CheckReceived(Exchange& exchange, std::string_view data) {
  if (exchange.status == http::StatusCodeOK && !exchange.isUpload) {
    if (data.size() > exchange.body.size() - exchange.nbReceived) {
      ADD_FAILURE() << "more bytes than expected: " << exchange.nbReceived << " + " << data.size() << " of "
                    << exchange.body.size();
      return;
    }
    if (data != exchange.body.substr(exchange.nbReceived, data.size())) {
      ADD_FAILURE() << "wrong bytes after " << exchange.nbReceived << " of " << exchange.body.size();
    }
  }
  exchange.nbReceived += data.size();
}

std::string PathOf(const RequestStep& step, std::size_t size) {
  static constexpr std::string_view kNames[]{"/memory", "/inline", "/static", "/file", "/stream", "/slow"};
  static_assert(std::size(kNames) == kNbRoutes);
  std::string path(kNames[step.route % kNbRoutes]);
  path.append("/").append(std::to_string(size)).append("/").append(std::to_string(step.start));
  return path;
}

constexpr std::string_view kTunnelTarget = "10.9.0.9:80";

class Client {
 public:
  explicit Client(SimulatedSocket& socket) : _pSocket(&socket) {}

  Client(const Client&) = delete;
  Client(Client&&) = delete;
  Client& operator=(const Client&) = delete;
  Client& operator=(Client&&) = delete;

  virtual ~Client() = default;

  [[nodiscard]] SimulatedSocket& socket() noexcept { return *_pSocket; }

  virtual void request(std::string_view path, const Exchange& exchange) = 0;
  virtual void upload() = 0;
  virtual void endUploads() = 0;
  virtual void openTunnel() = 0;
  virtual void ping() = 0;
  virtual void resetStream(uint8_t index) = 0;

  // Reads up to 'maxBytes' bytes. Returns whether there were some.
  bool read(std::size_t maxBytes) {
    const std::string bytes = _pSocket->receive(maxBytes);
    if (!bytes.empty()) {
      onReceived(bytes);
    }
    if (_pSocket->endReceived()) {
      close(false);
    }
    return !bytes.empty();
  }

  void close(bool reset) {
    ended = true;
    if (reset) {
      _pSocket->reset();
    } else {
      _pSocket->shutdownWrite();
    }
  }

  // Checks that every request is answered, on a connection that nothing interrupted.
  virtual void checkAllAnswered() const = 0;

  [[nodiscard]] virtual bool hasTunnel() const = 0;

  // Whether a tunnel is one of its requests in progress: those of HTTP/2 give more time to the client.
  [[nodiscard]] virtual bool hasHttp2Tunnel() const { return false; }

  // Whether the client ended its side of the connection.
  bool ended{false};

 protected:
  virtual void onReceived(std::string_view bytes) = 0;

  static void CheckAnswered(const Exchange& exchange) {
    if (exchange.isTunnel || exchange.reset || exchange.mayBeCut()) {
      return;
    }
    EXPECT_TRUE(exchange.ended) << "no end of response: status " << exchange.status << ", " << exchange.nbReceived
                                << " bytes of " << exchange.body.size();
  }

  SimulatedSocket* _pSocket;
};

class Http1Client final : public Client {
 public:
  using Client::Client;

  void request(std::string_view path, const Exchange& exchange) override {
    if (!canRequest()) {
      return;
    }
    _pSocket->send("GET " + std::string(path) + " HTTP/1.1\r\nhost: h\r\n\r\n");
    _exchanges.push_back(exchange);
  }

  void upload() override {
    if (!_uploading && canRequest()) {
      _pSocket->send("POST /upload HTTP/1.1\r\nhost: h\r\ncontent-length: " + std::to_string(kUploadSize) + "\r\n\r\n");
      _exchanges.push_back({.isUpload = true});
      _uploading = true;
      _nbUploadedBytes = 0;
    } else if (_uploading && _nbUploadedBytes + 1U < kUploadSize) {
      _pSocket->send("x");
      ++_nbUploadedBytes;
    }
  }

  void endUploads() override {
    if (std::exchange(_uploading, false)) {
      _pSocket->send(std::string(kUploadSize - _nbUploadedBytes, 'x'));
    }
  }

  void openTunnel() override {
    if (canRequest()) {
      _pSocket->send("CONNECT " + std::string(kTunnelTarget) + " HTTP/1.1\r\nhost: h\r\n\r\n");
      _exchanges.push_back({.body = Content(), .isTunnel = true});
      _hasTunnel = true;
    }
  }

  // The activity of a client that waits for nothing.
  void ping() override { upload(); }

  void resetStream([[maybe_unused]] uint8_t index) override {}

  void checkAllAnswered() const override {
    // Nothing follows a cut response.
    if (!_closing && (_exchanges.empty() || !_exchanges.front().mayBeCut())) {
      std::ranges::for_each(_exchanges, CheckAnswered);
    }
  }

  [[nodiscard]] bool hasTunnel() const override { return _hasTunnel; }

 protected:
  void onReceived(std::string_view bytes) override {
    _input.append(bytes);
    while (!_input.empty()) {
      if (_nbBodyBytesLeft == 0 && !readHead()) {
        return;
      }
      Exchange& exchange = _exchanges.front();
      const std::size_t nbBytes = std::min(_nbBodyBytesLeft, _input.size());
      CheckReceived(exchange, std::string_view(_input).substr(0, nbBytes));
      _input.erase(0, nbBytes);
      _nbBodyBytesLeft -= nbBytes;
      if (_nbBodyBytesLeft == 0) {
        _exchanges.pop_front();
      }
    }
  }

 private:
  static constexpr std::size_t kUploadSize = 1000;

  // Nothing follows an upload nor a tunnel.
  [[nodiscard]] bool canRequest() const noexcept { return !ended && !_uploading && !_hasTunnel; }

  // Reads the head of the next response. Returns false if it is not entirely received.
  bool readHead() {
    static constexpr std::string_view kEnd = "\r\n\r\n";
    const auto endPos = _input.find(kEnd);
    if (endPos == std::string::npos) {
      return false;
    }
    if (_exchanges.empty()) {
      ADD_FAILURE() << "response without request: " << ::testing::PrintToString(_input.substr(0, endPos));
      _input.clear();
      return false;
    }
    const std::string_view head(_input.data(), endPos + 2U);
    Exchange& exchange = _exchanges.front();
    std::from_chars(head.data() + std::string_view("HTTP/1.1 ").size(), head.data() + head.size(), exchange.status);
    if (exchange.status != http::StatusCodeOK) {
      _hasTunnel = _hasTunnel && !exchange.isTunnel;
    }
    if (exchange.isTunnel && exchange.status == http::StatusCodeOK) {
      _nbBodyBytesLeft = std::numeric_limits<std::size_t>::max();
    } else {
      static constexpr std::string_view kContentLength = "\r\ncontent-length: ";
      const auto pos = head.find(kContentLength);
      if (pos == std::string_view::npos) {
        ADD_FAILURE() << "no content-length: " << ::testing::PrintToString(head);
      } else {
        std::from_chars(head.data() + pos + kContentLength.size(), head.data() + head.size(), _nbBodyBytesLeft);
      }
      if (exchange.status == http::StatusCodeOK && !exchange.isUpload) {
        EXPECT_EQ(_nbBodyBytesLeft, exchange.body.size());
      }
    }
    _closing = _closing || head.contains("connection: close");
    _input.erase(0, endPos + kEnd.size());
    if (_nbBodyBytesLeft == 0) {
      _exchanges.pop_front();
      return !_input.empty() && readHead();
    }
    return true;
  }

  std::string _input;
  // Not answered yet, the first one being answered.
  std::deque<Exchange> _exchanges;
  std::size_t _nbBodyBytesLeft{0};
  std::size_t _nbUploadedBytes{0};
  bool _uploading{false};
  bool _hasTunnel{false};
  bool _closing{false};
};

class Http2Client final : public Client, private http2::EventSink {
 public:
  Http2Client(SimulatedSocket& socket, const ConnectStep& step)
      : Client(socket),
        _connection(Http2Config{}
                        .withInitialWindowSize(step.windowSize)
                        .withConnectionWindowSize(std::max(step.windowSize, 65535U))
                        .withMaxFrameSize(step.maxFrameSize),
                    false) {
    _connection.setEventSink(this);
    _connection.sendClientPreface();
    flush();
  }

  void request(std::string_view path, const Exchange& exchange) override {
    open(":method: GET\r\n:scheme: http\r\n:authority: h\r\n:path: " + std::string(path) + "\r\n", exchange);
  }

  void upload() override {
    const auto it = std::ranges::find_if(_exchanges, IsUploading);
    if (it == _exchanges.end()) {
      open(":method: POST\r\n:scheme: http\r\n:authority: h\r\n:path: /upload\r\n", {.isUpload = true});
    } else {
      sendUploadData(it->first, false);
    }
  }

  void endUploads() override {
    for (const auto& exchange : _exchanges) {
      if (IsUploading(exchange)) {
        sendUploadData(exchange.first, true);
      }
    }
  }

  void openTunnel() override {
    open(":method: CONNECT\r\n:authority: " + std::string(kTunnelTarget) + "\r\n",
         {.body = Content(), .isTunnel = true});
  }

  void ping() override {
    if (!ended) {
      _connection.sendPing(http2::PingFrame{});
      flush();
    }
  }

  void resetStream(uint8_t index) override {
    if (ended || _exchanges.empty()) {
      return;
    }
    const auto it = std::next(_exchanges.begin(), static_cast<std::ptrdiff_t>(index % _exchanges.size()));
    const http2::Http2Stream* pStream = _connection.getStream(it->first);
    if (!it->second.ended && !it->second.reset && pStream != nullptr && !pStream->isClosed()) {
      it->second.reset = true;
      _connection.sendRstStream(it->first, http2::ErrorCode::Cancel);
      flush();
    }
  }

  void checkAllAnswered() const override {
    EXPECT_FALSE(_goAwayReceived) << "unexpected GOAWAY";
    for (const auto& [streamId, exchange] : _exchanges) {
      SCOPED_TRACE(streamId);
      CheckAnswered(exchange);
      EXPECT_FALSE(exchange.resetByServer && !exchange.mayBeCut()) << "stream reset by the server";
    }
  }

  [[nodiscard]] bool hasTunnel() const override {
    return std::ranges::any_of(_exchanges, [](const auto& exchange) {
      return exchange.second.isTunnel && !exchange.second.reset && !exchange.second.resetByServer &&
             exchange.second.status == http::StatusCodeOK;
    });
  }

  [[nodiscard]] bool hasHttp2Tunnel() const override { return hasTunnel(); }

 protected:
  void onReceived(std::string_view bytes) override {
    _input.append(bytes);
    std::size_t nbConsumed = 0;
    while (nbConsumed < _input.size()) {
      const std::span<const char> pending(_input.data() + nbConsumed, _input.size() - nbConsumed);
      const auto result = _connection.processInput(std::as_bytes(pending));
      if (result.action == http2::Http2Connection::ProcessResult::Action::Error) {
        ADD_FAILURE() << "invalid HTTP/2 output of the server";
        ended = true;
        break;
      }
      if (result.bytesConsumed == 0) {
        break;
      }
      nbConsumed += result.bytesConsumed;
    }
    _input.erase(0, nbConsumed);
    flush();
  }

 private:
  struct StreamExchange : Exchange {
    StreamExchange(const Exchange& exchange) : Exchange(exchange) {}

    bool resetByServer{false};
  };

  static bool IsUploading(const std::pair<const uint32_t, StreamExchange>& exchange) {
    return exchange.second.isUpload && !exchange.second.ended && !exchange.second.reset &&
           !exchange.second.resetByServer;
  }

  void open(std::string_view headers, const Exchange& exchange) {
    if (ended || _goAwayReceived || !_connection.canCreateStreams()) {
      return;
    }
    const uint32_t streamId = std::exchange(_nextStreamId, _nextStreamId + 2U);
    const bool endStream = !exchange.isTunnel && !exchange.isUpload;
    EXPECT_EQ(_connection.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), endStream),
              http2::ErrorCode::NoError);
    _exchanges.emplace(streamId, exchange);
    flush();
  }

  void sendUploadData(uint32_t streamId, bool endStream) {
    const http2::Http2Stream* pStream = _connection.getStream(streamId);
    if (!ended && pStream != nullptr && pStream->canSend()) {
      EXPECT_EQ(_connection.sendData(streamId, std::as_bytes(std::span<const char>("x", 1U)), endStream),
                http2::ErrorCode::NoError);
      flush();
    }
  }

  void flush() {
    while (_connection.hasPendingOutput()) {
      const auto output = _connection.getPendingOutput();
      _pSocket->send({reinterpret_cast<const char*>(output.data()), output.size()});
      _connection.onOutputWritten(output.size());
    }
  }

  void onHeadersDecoded(uint32_t streamId, http2::DecodedHeaders& decodedHeaders, bool endStream) override {
    StreamExchange& exchange = _exchanges.at(streamId);
    const std::string_view status = decodedHeaders.pseudoHeaders[static_cast<std::size_t>(http2::PseudoHeader::Status)];
    std::from_chars(status.data(), status.data() + status.size(), exchange.status);
    onEnd(exchange, endStream);
  }

  void onData(uint32_t streamId, std::span<const std::byte> data, bool endStream) override {
    StreamExchange& exchange = _exchanges.at(streamId);
    CheckReceived(exchange, {reinterpret_cast<const char*>(data.data()), data.size()});
    onEnd(exchange, endStream);
  }

  static void onEnd(StreamExchange& exchange, bool endStream) {
    if (!endStream) {
      return;
    }
    exchange.ended = true;
    if (exchange.status == http::StatusCodeOK && !exchange.isUpload && !exchange.isTunnel) {
      EXPECT_EQ(exchange.nbReceived, exchange.body.size());
    }
  }

  void onStreamReset(uint32_t streamId, [[maybe_unused]] http2::ErrorCode errorCode, bool byPeer) override {
    if (byPeer) {
      // Not after a whole response, the server telling that it does not read the rest of a request.
      StreamExchange& exchange = _exchanges.at(streamId);
      exchange.resetByServer = !exchange.ended;
    }
  }

  void onStreamClosed([[maybe_unused]] uint32_t streamId) override {}

  void onGoAway([[maybe_unused]] uint32_t lastStreamId, http2::ErrorCode errorCode,
                [[maybe_unused]] std::string_view debugData) override {
    _goAwayReceived = true;
    EXPECT_EQ(errorCode, http2::ErrorCode::NoError) << debugData;
  }

  void onWindowUpdate([[maybe_unused]] uint32_t streamId, [[maybe_unused]] uint32_t increment) override {}

  http2::Http2Connection _connection;
  std::string _input;
  std::map<uint32_t, StreamExchange> _exchanges;
  uint32_t _nextStreamId{1};
  bool _goAwayReceived{false};
};

// ---- The server

std::size_t SizeOf(const HttpRequestView& req) { return std::stoul(std::string(req.pathParamValueOrEmpty("size"))); }

std::string_view BodyOf(const HttpRequestView& req) {
  return Body(SizeOf(req), static_cast<uint8_t>(std::stoul(std::string(req.pathParamValueOrEmpty("start")))));
}

constexpr int64_t kSlowHandlerDuration = 7 * kMillisecond;

Router MakeRouter() {
  Router router;
  router.setPath(http::Method::GET, "/memory/{size}/{start}", [](const HttpRequestView& req) {
    return HttpResponse(http::StatusCodeOK).body(std::string(BodyOf(req)));
  });
  router.setPath(http::Method::GET, "/inline/{size}/{start}",
                 [](const HttpRequestView& req) { return req.makeResponse(BodyOf(req)); });
  router.setPath(http::Method::GET, "/static/{size}/{start}",
                 [](const HttpRequestView& req) { return HttpResponse(http::StatusCodeOK).bodyStatic(BodyOf(req)); });
  router.setPath(http::Method::GET, "/file/{size}/{start}", [](const HttpRequestView& req) {
    const auto offset = static_cast<std::size_t>(BodyOf(req).data() - Content().data());
    return HttpResponse(http::StatusCodeOK).file(File(ContentFile()), offset, SizeOf(req));
  });
  router.setPath(http::Method::GET, "/stream/{size}/{start}",
                 StreamingHandler{[](const HttpRequestView& req, HttpResponseWriter& writer) {
                   std::string_view body = BodyOf(req);
                   const std::size_t writeSize = (body.size() / 3U) + 1U;
                   writer.status(http::StatusCodeOK);
                   writer.contentLength(body.size());
                   for (; !body.empty(); body.remove_prefix(std::min(writeSize, body.size()))) {
                     // Its buffer is only read during the call.
                     const std::string data(body.substr(0, writeSize));
                     if (!writer.writeBody(data)) {
                       ++nbRefusedWrites;
                       return;
                     }
                   }
                   writer.end();
                 }});
  router.setPath(http::Method::GET, "/slow/{size}/{start}", [](const HttpRequestView& req) {
    SimulatedKernel::Current()->block(kSlowHandlerDuration);
    return HttpResponse(http::StatusCodeOK).body(std::string(BodyOf(req)));
  });
  router.setPath(http::Method::POST, "/upload",
                 [](const HttpRequestView& req) { return req.makeResponse(std::to_string(req.body().size())); });
  return router;
}

HttpServerConfig MakeConfig(const ServerSetup& setup) {
  HttpServerConfig config;
  config.zerocopyMode = setup.alwaysZerocopy ? ZerocopyMode::Enabled : ZerocopyMode::Opportunistic;
  config.zerocopyMinBytes = setup.zerocopyMinBytes;
  config.maxZerocopyPendingBytes = setup.maxZerocopyPendingBytes;
  config.maxOutboundBufferBytes = setup.maxOutboundBufferBytes;
  config.keepAliveTimeout = std::chrono::milliseconds{setup.keepAliveTimeoutMs};
  config.pollInterval = std::chrono::milliseconds{setup.pollIntervalMs};
  config.enableKeepAlive = setup.enableKeepAlive;
  config.maxFileLoadThreads = 0;  // no other thread
  config.connectAllowlist.append("*");
  config.http2.streamIdleTimeout = std::chrono::milliseconds{setup.streamIdleTimeoutMs};
  // The other timers of HTTP/2 also close connections.
  config.http2.settingsTimeout = std::chrono::milliseconds::max();
  config.http2.pingInterval = std::chrono::milliseconds::max();
  return config;
}

// ---- The fuzz test

class Scenario {
 public:
  Scenario(const ServerSetup& setup, const std::vector<Step>& steps)
      : _pSteps(&steps),
        _minKeepAlive(setup.keepAliveTimeoutMs * kMillisecond),
        _maxKeepAlive(_minKeepAlive),
        _streamIdleTimeout(setup.streamIdleTimeoutMs * kMillisecond),
        _pollInterval(setup.pollIntervalMs * kMillisecond) {
    _kernel.setMaxLockedBytes(setup.maxLockedBytes);
    _kernel.onConnected = [this](SimulatedSocket& target) { _targets.push_back({&target, 0}); };
    _kernel.onTimeChecked = [this] { checkStalledConnections(); };
    _startTime = _kernel.now();
    _lastConfigUpdate = _startTime;
    {
      SingleHttpServer server(MakeConfig(setup), MakeRouter());
      _pServer = &server;
      server.runUntil([this] { return _phase == Phase::Done; });
      _pServer = nullptr;
    }
    // The server waited for the end of the reads of the device.
    EXPECT_EQ(_kernel.lockedBytes(), 0U) << "memory still locked once the server stopped";
  }

 private:
  static constexpr std::size_t kMaxConnections = 4;

  enum class Phase : uint8_t { Steps, Reading, Idle, Done };

  struct Target {
    SimulatedSocket* pSocket;
    std::size_t nbSent;
  };

  // Called when the server waits.
  bool onServerWaiting() {
    checkResetConnections();
    for (const Target& target : _targets) {
      (void)target.pSocket->receive(std::numeric_limits<std::size_t>::max());
    }
    while (_phase == Phase::Steps) {
      if (_stepIndex == _pSteps->size()) {
        _phase = Phase::Reading;
        for (const auto& pClient : _clients) {
          pClient->endUploads();
        }
        return true;
      }
      const Step& step = (*_pSteps)[_stepIndex++];
      std::visit([this](const auto& action) { apply(action); }, step.action);
      if (!step.withNext) {
        return _phase != Phase::Done;
      }
    }
    if (_phase == Phase::Reading) {
      if (readAll()) {
        return true;
      }
      onAllRead();
      return true;
    }
    if (_phase == Phase::Idle) {
      onIdle();
    }
    return _phase != Phase::Done;
  }

  // The clients read all that they can. Returns whether there was something.
  bool readAll() {
    bool progressed = false;
    for (const auto& pClient : _clients) {
      progressed |= pClient->read(std::numeric_limits<std::size_t>::max());
      progressed |= pClient->socket().hasZerocopySends() && !pClient->socket().closed();
      pClient->socket().complete(std::numeric_limits<std::size_t>::max());
    }
    return progressed;
  }

  // The server has nothing more to send although no time elapsed: every request must be answered.
  void onAllRead() {
    if (_kernel.now() - _startTime < std::min(_minKeepAlive, _streamIdleTimeout)) {
      for (const auto& pClient : _clients) {
        if (!pClient->ended) {
          EXPECT_FALSE(pClient->socket().resetByServer()) << "connection reset by the server";
          pClient->checkAllAnswered();
        }
      }
    }
    // Then only the tunnels may stay.
    for (const auto& pClient : _clients) {
      if (pClient->hasTunnel()) {
        pClient->close(false);
      }
    }
    for (const Target& target : _targets) {
      target.pSocket->shutdownWrite();
    }
    _phase = Phase::Idle;
    static constexpr int64_t kLingeringCloseTimeout = 5000 * kMillisecond;
    _idleEnd = _kernel.now() + _streamIdleTimeout + (4 * (_maxKeepAlive + _pollInterval)) + kLingeringCloseTimeout;
  }

  void onIdle() {
    if (readAll()) {
      return;
    }
    if (_kernel.now() < _idleEnd) {
      _kernel.elapse(_minKeepAlive);
      return;
    }
    for (const auto& pClient : _clients) {
      EXPECT_TRUE(pClient->socket().closed()) << "an idle connection is not closed";
    }
    _phase = Phase::Done;
  }

  // The memory of the zerocopy sends of a client reading nothing is not kept forever, whatever it does.
  void checkStalledConnections() {
    const int64_t maxStall = std::max(_streamIdleTimeout, _maxKeepAlive) + (3 * (_maxKeepAlive + _pollInterval)) +
                             (static_cast<int64_t>(_nbSlowRequests) * kSlowHandlerDuration);
    for (const auto& pClient : _clients) {
      const SimulatedSocket& socket = pClient->socket();
      if (!socket.closed() && socket.hasZerocopySends() &&
          _kernel.now() - std::max(socket.stalledSince(), _lastConfigUpdate) > maxStall && !_stallReported) {
        _stallReported = true;
        ADD_FAILURE() << "connection kept although its client acknowledged nothing for "
                      << (_kernel.now() - socket.stalledSince()) / kMillisecond << " ms";
      }
    }
  }

  // A client still reading does not lose its connection.
  void checkResetConnections() {
    for (const auto& pClient : _clients) {
      const SimulatedSocket& socket = pClient->socket();
      if (socket.resetByServer() && !pClient->ended) {
        pClient->ended = true;
        EXPECT_GE(socket.stallDurationAtReset(),
                  pClient->hasHttp2Tunnel() ? std::max(_streamIdleTimeout, _minKeepAlive) : _minKeepAlive)
            << "connection reset " << socket.stallDurationAtReset() / kMillisecond
            << " ms after the last bytes acknowledged by its client";
      }
    }
  }

  // Calls 'fct' with the client of index 'cnx', if any.
  template <class Fct>
  void with(uint8_t cnx, const Fct& fct) {
    if (!_clients.empty()) {
      fct(*_clients[cnx % _clients.size()]);
    }
  }

  void apply(const ConnectStep& step) {
    if (_clients.size() == kMaxConnections) {
      return;
    }
    SimulatedSocket& socket = _kernel.connect();
    socket.setSendBufferSize(step.sendBufferSize);
    if (step.http2) {
      _clients.push_back(std::make_unique<Http2Client>(socket, step));
    } else {
      _clients.push_back(std::make_unique<Http1Client>(socket));
    }
  }

  void apply(const RequestStep& step) {
    // The bodies of a scenario are bounded: they may be read in small pieces.
    const std::size_t size =
        std::clamp<std::size_t>(step.size, 1U, std::clamp<std::size_t>(_nbBodyBytesLeft, 1U, kMaxBodySize));
    _nbBodyBytesLeft -= std::min(_nbBodyBytesLeft, size);
    const auto route = static_cast<Route>(step.route % kNbRoutes);
    _nbSlowRequests += route == Route::Slow ? 1 : 0;
    const Exchange exchange{.body = Body(size, step.start), .isStreamed = route == Route::Stream};
    with(step.cnx, [&](Client& client) { client.request(PathOf(step, size), exchange); });
  }

  void apply(const UploadStep& step) {
    with(step.cnx, [](Client& client) { client.upload(); });
  }

  void apply(const TunnelStep& step) {
    with(step.cnx, [](Client& client) { client.openTunnel(); });
  }

  void apply(const TunnelDataStep& step) {
    if (!_targets.empty()) {
      Target& target = _targets[step.tunnel % _targets.size()];
      const std::string_view data = std::string_view(Content()).substr(target.nbSent, step.size);
      target.pSocket->send(data);
      target.nbSent += data.size();
    }
  }

  void apply(const ReadStep& step) {
    with(step.cnx, [&step](Client& client) { client.read(step.size); });
  }

  void apply(const ReadDuringWritesStep& step) {
    with(step.cnx, [&step](Client& client) {
      client.socket().onWrite = [&client, size = step.size, period = step.period, nbWrites = 0]() mutable {
        if (++nbWrites % period == 0) {
          client.read(size);
          client.socket().complete(1);
        }
      };
    });
  }

  void apply(const CompleteStep& step) {
    with(step.cnx, [&step](Client& client) { client.socket().complete(step.nbSends, step.copied, step.lastFirst); });
  }

  void apply(const PingStep& step) {
    with(step.cnx, [](Client& client) { client.ping(); });
  }

  void apply(const ResetStreamStep& step) {
    with(step.cnx, [&step](Client& client) { client.resetStream(step.stream); });
  }

  void apply(const ElapseStep& step) { _kernel.elapse(step.ms * kMillisecond); }

  void apply(const SendBufferStep& step) {
    with(step.cnx, [&step](Client& client) { client.socket().setSendBufferSize(step.size); });
  }

  void apply(const LockedMemoryStep& step) { _kernel.setMaxLockedBytes(step.maxBytes); }

  void apply(const FailedSendStep& step) {
    with(step.cnx, [&step](Client& client) {
      client.socket().failZerocopySend(step.interrupted ? EINTR : ENOBUFS, step.nbSendsBefore);
    });
  }

  void apply(const CloseClientStep& step) {
    with(step.cnx, [&step](Client& client) {
      if (step.nbWrites == 0) {
        client.close(step.reset);
        return;
      }
      client.socket().onWrite = [&client, reset = step.reset, nbWrites = step.nbWrites]() mutable {
        if (nbWrites != 0 && --nbWrites == 0) {
          client.close(reset);
        }
      };
    });
  }

  void apply(const UpdateConfigStep& step) {
    const std::chrono::milliseconds keepAliveTimeout{step.keepAliveTimeoutMs};
    _pServer->postConfigUpdate(
        [keepAliveTimeout, maxPendingBytes = step.maxZerocopyPendingBytes](HttpServerConfig& config) {
          config.keepAliveTimeout = keepAliveTimeout;
          config.maxZerocopyPendingBytes = maxPendingBytes;
        });
    _minKeepAlive = std::min(_minKeepAlive, step.keepAliveTimeoutMs * kMillisecond);
    _maxKeepAlive = std::max(_maxKeepAlive, step.keepAliveTimeoutMs * kMillisecond);
    _lastConfigUpdate = _kernel.now();
    _kernel.interruptWait();
  }

  void apply([[maybe_unused]] const StopStep& step) { _phase = Phase::Done; }

  SimulatedKernel _kernel{[this] { return onServerWaiting(); }};
  const std::vector<Step>* _pSteps;
  SingleHttpServer* _pServer{nullptr};
  std::vector<std::unique_ptr<Client>> _clients;
  std::vector<Target> _targets;
  std::size_t _stepIndex{0};
  std::size_t _nbBodyBytesLeft{4U * kMaxBodySize};
  int64_t _minKeepAlive;
  int64_t _maxKeepAlive;
  int64_t _streamIdleTimeout;
  int64_t _pollInterval;
  int64_t _startTime;
  int64_t _lastConfigUpdate;
  int64_t _idleEnd{0};
  int _nbSlowRequests{0};
  Phase _phase{Phase::Steps};
  bool _stallReported{false};
};

// Whatever the sizes of the responses, what the kernel takes of them and when it completes its sends, the clients
// receive their bytes. The memory of the sends is neither released nor modified while the kernel may read it, nor kept
// for a client that reads nothing.
void ResponsesKeepTheirBytesAndMemory(const ServerSetup& setup, const std::vector<Step>& steps) {
  log::set_level(log::level::off);
  nbRefusedWrites = 0;
  const Scenario scenario(setup, steps);
}

// ---- Domains

auto SizeDomain() {
  return fuzztest::OneOf(fuzztest::InRange<uint32_t>(1, 6000), fuzztest::InRange<uint32_t>(1, 300000),
                         fuzztest::ElementOf<uint32_t>({4095, 4096, 16384, 131071, 131072, 131073, 262144, 1048576}),
                         fuzztest::InRange<uint32_t>(1, static_cast<uint32_t>(kMaxBodySize)));
}

// From less than a frame to more than all the bodies.
auto BufferSizeDomain() {
  return fuzztest::OneOf(fuzztest::InRange<uint32_t>(2000, 300000), fuzztest::InRange<uint32_t>(2000, 8U << 20U));
}

auto TimeoutDomain() { return fuzztest::InRange<uint16_t>(20, 1000); }

auto LockedMemoryDomain() {
  return fuzztest::OneOf(fuzztest::Just(std::numeric_limits<uint32_t>::max()),
                         fuzztest::InRange<uint32_t>(0, 16U << 20U));
}

auto RetainedMemoryDomain() {
  return fuzztest::OneOf(fuzztest::Just(8U << 20U), fuzztest::InRange<uint32_t>(1024, 8U << 20U));
}

auto ServerSetupDomain() {
  return fuzztest::StructOf<ServerSetup>(
      fuzztest::OneOf(fuzztest::Just(128U << 10U), fuzztest::InRange<uint32_t>(1, 5000),
                      fuzztest::InRange<uint32_t>(1, 200000)),
      RetainedMemoryDomain(), fuzztest::OneOf(fuzztest::Just(4U << 20U), fuzztest::InRange<uint32_t>(20000, 8U << 20U)),
      LockedMemoryDomain(), TimeoutDomain(), TimeoutDomain(), TimeoutDomain(), fuzztest::Arbitrary<bool>(),
      fuzztest::Arbitrary<bool>());
}

auto StepDomain() {
  const auto index = fuzztest::InRange<uint8_t>(0, 3);
  return fuzztest::StructOf<Step>(
      fuzztest::VariantOf(
          fuzztest::StructOf<ConnectStep>(
              fuzztest::Arbitrary<bool>(), BufferSizeDomain(),
              fuzztest::OneOf(fuzztest::Just(16U << 20U), fuzztest::InRange<uint32_t>(4000, 2U << 20U)),
              fuzztest::ElementOf<uint32_t>({16384, 40000, 131072, 1048576})),
          fuzztest::StructOf<RequestStep>(index, fuzztest::InRange<uint8_t>(0, kNbRoutes - 1U),
                                          fuzztest::Arbitrary<uint8_t>(), SizeDomain()),
          fuzztest::StructOf<UploadStep>(index), fuzztest::StructOf<TunnelStep>(index),
          fuzztest::StructOf<TunnelDataStep>(index, SizeDomain()), fuzztest::StructOf<ReadStep>(index, SizeDomain()),
          // A segment at least: the kernel does not free less.
          fuzztest::StructOf<ReadDuringWritesStep>(index, fuzztest::InRange<uint8_t>(1, 8),
                                                   fuzztest::InRange<uint32_t>(500, 300000)),
          fuzztest::StructOf<CompleteStep>(index, fuzztest::InRange<uint8_t>(1, 8), fuzztest::Arbitrary<bool>(),
                                           fuzztest::Arbitrary<bool>()),
          fuzztest::StructOf<PingStep>(index),
          fuzztest::StructOf<ResetStreamStep>(index, fuzztest::Arbitrary<uint8_t>()),
          fuzztest::StructOf<ElapseStep>(fuzztest::InRange<uint16_t>(1, 5000)),
          fuzztest::StructOf<SendBufferStep>(index, BufferSizeDomain()),
          fuzztest::StructOf<LockedMemoryStep>(LockedMemoryDomain()),
          fuzztest::StructOf<FailedSendStep>(index, fuzztest::InRange<uint8_t>(0, 4), fuzztest::Arbitrary<bool>()),
          fuzztest::StructOf<CloseClientStep>(index, fuzztest::InRange<uint8_t>(0, 8), fuzztest::Arbitrary<bool>()),
          fuzztest::StructOf<UpdateConfigStep>(TimeoutDomain(), RetainedMemoryDomain()),
          fuzztest::StructOf<StopStep>()),
      fuzztest::Arbitrary<bool>());
}

// ---- Seeds

constexpr ServerSetup kDefaultSetup{
    .zerocopyMinBytes = 128U << 10U,
    .maxZerocopyPendingBytes = 8U << 20U,
    .maxOutboundBufferBytes = 4U << 20U,
    .maxLockedBytes = std::numeric_limits<uint32_t>::max(),
    .keepAliveTimeoutMs = 100,
    .streamIdleTimeoutMs = 1000,
    .pollIntervalMs = 50,
    .alwaysZerocopy = false,
    .enableKeepAlive = true,
};

constexpr uint32_t kMiB = 1U << 20U;
constexpr ConnectStep kHttp1{false, kMiB, 16U << 20U, 16384};
constexpr ConnectStep kHttp2{true, kMiB, 16U << 20U, 16384};

constexpr uint8_t kMemory = static_cast<uint8_t>(Route::Memory);

std::vector<std::tuple<ServerSetup, std::vector<Step>>> Seeds() {
  std::vector<std::tuple<ServerSetup, std::vector<Step>>> seeds;
  const auto add = [&seeds](const std::vector<Action>& actions, const ServerSetup& setup = kDefaultSetup) {
    std::vector<Step> steps;
    for (const Action& action : actions) {
      steps.push_back({action, false});
    }
    seeds.emplace_back(setup, std::move(steps));
  };
  for (const ConnectStep& connect : {kHttp1, kHttp2}) {
    // Every kind of response, large and small.
    std::vector<Action> actions{connect};
    for (uint8_t route = 0; route < kNbRoutes; ++route) {
      actions.emplace_back(RequestStep{0, route, route, 300000});
      actions.emplace_back(RequestStep{0, route, route, 5000});
    }
    add(actions);
    // Read in several times, the sends completing late.
    add({connect, RequestStep{0, kMemory, 1, kMiB}, RequestStep{0, kMemory, 2, kMiB}, ReadStep{0, 1200000},
         CompleteStep{0, 1, false, false}, ReadStep{0, 300000}, CompleteStep{0, 8, false, true}});
    // The last send completes first.
    add({connect, RequestStep{0, kMemory, 1, 300000}, RequestStep{0, kMemory, 2, 300000}, ReadStep{0, kMiB},
         CompleteStep{0, 1, false, true}, CompleteStep{0, 8, false, false}});
    // The server stops, or the client resets the connection, with sends in flight.
    add({connect, RequestStep{0, kMemory, 1, 2U * kMiB}, ReadStep{0, 700000}, StopStep{}});
    add({connect, RequestStep{0, kMemory, 1, 2U * kMiB}, ReadStep{0, 700000}, CloseClientStep{0, 0, true}});
    add({connect, RequestStep{0, kMemory, 1, 2U * kMiB}, ReadStep{0, 700000}, CloseClientStep{0, 0, false}});
    // The client reads nothing, but sends.
    std::vector<Action> pings{connect, RequestStep{0, kMemory, 1, 500000}};
    for (int idx = 0; idx < 40; ++idx) {
      pings.emplace_back(PingStep{0});
      pings.emplace_back(ElapseStep{60});
    }
    add(pings);
    // Little locked memory, shared by two connections.
    ServerSetup littleMemory = kDefaultSetup;
    littleMemory.maxLockedBytes = 600000;
    add({connect, connect, RequestStep{0, kMemory, 1, kMiB}, RequestStep{1, kMemory, 2, kMiB}, ReadStep{0, 200000},
         CompleteStep{0, 8, false, false}, ReadStep{1, 200000}, FailedSendStep{1, 0, false},
         FailedSendStep{0, 0, true}},
        littleMemory);
    // The kernel copies: MSG_ZEROCOPY is not used anymore.
    add({connect, RequestStep{0, kMemory, 1, 200000}, ReadStep{0, 300000}, CompleteStep{0, 1, true, false},
         RequestStep{0, kMemory, 1, 200000}});
    // A tunnel, behind a response.
    add({connect, RequestStep{0, kMemory, 1, 300000}, TunnelStep{0}, TunnelDataStep{0, 200000}, ReadStep{0, 400000},
         TunnelDataStep{0, 500000}, ElapseStep{3000}});
    // The settings change with sends in flight.
    add({connect, RequestStep{0, kMemory, 1, 2U * kMiB}, ElapseStep{90}, UpdateConfigStep{30, 100000},
         ReadStep{0, 100000}, ElapseStep{40}, RequestStep{0, kMemory, 2, kMiB}, ReadStep{0, 1000}});
  }
  // Everything fits in the socket, in several sends, then one of them fails or the client resets the connection.
  ServerSetup largeOutput = kDefaultSetup;
  largeOutput.maxOutboundBufferBytes = 8U * kMiB;
  for (ConnectStep connect : {kHttp1, kHttp2}) {
    connect.sendBufferSize = 8U * kMiB;
    std::vector<Action> actions{connect, SendBufferStep{0, 2000}};
    for (uint8_t start = 0; start < 3; ++start) {
      actions.emplace_back(RequestStep{0, kMemory, start, 5U * kMiB / 2U});
    }
    actions.emplace_back(SendBufferStep{0, 8U * kMiB});
    add(actions, largeOutput);
    for (const Action& failure : std::initializer_list<Action>{FailedSendStep{0, 1, false}, FailedSendStep{0, 1, true},
                                                               CloseClientStep{0, 2, true}}) {
      std::vector<Action> failedActions = actions;
      failedActions.insert(failedActions.end() - 1, failure);
      add(failedActions, largeOutput);
    }
    // Small writes of a streaming handler, behind one sent in part.
    ServerSetup tinySends = kDefaultSetup;
    tinySends.zerocopyMinBytes = 200;
    connect.sendBufferSize = 2000;
    static constexpr uint8_t kStream = static_cast<uint8_t>(Route::Stream);
    for (uint8_t period = 1; period <= 4; ++period) {
      add({connect, ReadDuringWritesStep{0, period, 500}, RequestStep{0, kStream, 1, 4500}, ReadStep{0, 500},
           RequestStep{0, kStream, 2, 9000}},
          tinySends);
    }
    // The checks of the sends: right after the last bytes acknowledged, as the configuration is updated or once other
    // sends start.
    connect.sendBufferSize = kMiB;
    add({connect, RequestStep{0, kMemory, 1, 500000}, ElapseStep{95}, ReadStep{0, 1000}, ElapseStep{10},
         UpdateConfigStep{100, 8U * kMiB}, ElapseStep{20}});
    add({connect, RequestStep{0, kMemory, 1, 500000}, ReadStep{0, kMiB}, ElapseStep{105},
         CompleteStep{0, 8, false, false}, ElapseStep{60}, RequestStep{0, kMemory, 2, 500000}, ElapseStep{60}});
  }
  // Small bodies around the large ones, with a small buffer.
  ConnectStep smallBuffer = kHttp2;
  smallBuffer.sendBufferSize = 100000;
  add({smallBuffer, RequestStep{0, kMemory, 1, 10000}, RequestStep{0, kMemory, 2, 400000},
       RequestStep{0, kMemory, 3, 3000}, RequestStep{0, kMemory, 4, 3000}, RequestStep{0, kMemory, 5, 200000},
       PingStep{0}, ResetStreamStep{0, 1}, ReadStep{0, 150000}, RequestStep{0, kMemory, 6, 500000}});
  // Large frames, and little credit.
  ConnectStep largeFrames = kHttp2;
  largeFrames.maxFrameSize = kMiB;
  add({largeFrames, RequestStep{0, kMemory, 1, 3U * kMiB}, RequestStep{0, 3, 2, 3U * kMiB}, PingStep{0},
       ReadStep{0, 100000}, PingStep{0}});
  ConnectStep littleCredit = kHttp2;
  littleCredit.windowSize = 200000;
  add({littleCredit, RequestStep{0, kMemory, 1, 2U * kMiB}, RequestStep{0, kMemory, 2, 2U * kMiB},
       ResetStreamStep{0, 0}, ReadStep{0, 100000}});
  // Requests at the limit of the output, that some room in the socket, not told by an event yet, lets the server
  // answer.
  ServerSetup littleOutput = kDefaultSetup;
  littleOutput.maxOutboundBufferBytes = kMiB;
  littleCredit.sendBufferSize = 100000;
  for (const uint32_t size : {400000U, 415000U, 430000U}) {
    add({littleCredit, RequestStep{0, kMemory, 1, 150000}, RequestStep{0, kMemory, 2, 600000}, ReadStep{0, 30000},
         RequestStep{0, kMemory, 3, size}, ReadStep{0, 30000}, RequestStep{0, kMemory, 4, 1000}},
        littleOutput);
  }
  add({littleCredit, TunnelStep{0}, TunnelDataStep{0, 3U * kMiB}, ReadStep{0, 30000}, RequestStep{0, kMemory, 1, 1000},
       ReadStep{0, 30000}, RequestStep{0, kMemory, 1, 1000}},
      littleOutput);
  return seeds;
}

FUZZ_TEST(ZerocopyFuzz, ResponsesKeepTheirBytesAndMemory)
    .WithDomains(ServerSetupDomain(), fuzztest::VectorOf(StepDomain()).WithMaxSize(100))
    .WithSeeds(Seeds);

}  // namespace
}  // namespace aeronet::fuzz
