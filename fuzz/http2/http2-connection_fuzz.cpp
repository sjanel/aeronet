#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-event-sink.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/sv-buffer.hpp"
#include "http2-fuzz-peer.hpp"

namespace aeronet::http2::fuzz {
namespace {

struct LocalStep {
  uint8_t action;
  uint32_t streamId;
  uint32_t value;
};

enum class LocalAction : uint8_t {
  Write,          // write 'value' bytes of the pending output (none: the transport would block)
  ResetStream,    // sendRstStream(streamId, value)
  GoAway,         // initiateGoAway(value)
  Ping,           // sendPing(value)
  CheckTimeouts,  // checkTimeouts(), 'value' ms later
  HoldWindow,     // holdStreamRecvWindow(streamId)
  ReleaseWindow,  // releaseStreamRecvWindow(streamId)
  Send,           // client: a new request, with a body of value % ConnectionConfig::bodySize bytes; server: an early
                  // response on streamId
  ReclaimMemory,  // reclaimOutputBufferMemory()
};

constexpr uint8_t kNbLocalActions = 9;

using Step = std::variant<DataStep, HeadersStep, PriorityStep, RstStreamStep, SettingsStep, PingStep, GoAwayStep,
                          WindowUpdateStep, RawFrameStep, LocalStep>;

struct ConnectionConfig {
  uint32_t maxConcurrentStreams;
  uint32_t initialWindowSize;
  uint32_t connectionWindowSize;
  uint32_t maxFrameSize;
  uint32_t maxHeaderListSize;
  uint32_t headerTableSize;
  uint32_t maxResetStreams;
  uint32_t maxStreamsPerConnection;
  uint16_t maxPriorityTreeDepth;
  bool enablePriority;
  bool mergeUnknownRequestHeaders;
  // The size of the bodies of the responses (server) or uploads (client) of the local endpoint.
  uint32_t bodySize;
  // When processInput() stops processing frames (0: the frames are fed one at a time).
  uint32_t outputHighWaterMark;
  // Offer each frame without its last byte first.
  bool splitFrames;
  // Write the whole output after each step: the flow control of the local endpoint is then checked exactly, as the
  // frames it sends are read before the next step. Otherwise only the Write actions write it, in part.
  bool writeAfterEachStep;
};

Http2Config MakeHttp2Config(const ConnectionConfig& config) {
  Http2Config http2Config;
  http2Config.maxConcurrentStreams = config.maxConcurrentStreams;
  http2Config.initialWindowSize = config.initialWindowSize;
  http2Config.connectionWindowSize = config.connectionWindowSize;
  http2Config.maxFrameSize = config.maxFrameSize;
  http2Config.maxHeaderListSize = config.maxHeaderListSize;
  http2Config.headerTableSize = config.headerTableSize;
  http2Config.maxResetStreams = config.maxResetStreams;
  http2Config.maxStreamsPerConnection = config.maxStreamsPerConnection;
  http2Config.maxPriorityTreeDepth = config.maxPriorityTreeDepth;
  http2Config.enablePriority = config.enablePriority;
  http2Config.mergeUnknownRequestHeaders = config.mergeUnknownRequestHeaders;
  http2Config.validate();
  return http2Config;
}

// The bytes of the bodies of the local endpoint.
std::string_view Body(std::size_t size) {
  static const std::string kBody = [] {
    std::string body(1U << 17U, '\0');
    for (std::size_t idx = 0; idx < body.size(); ++idx) {
      body[idx] = static_cast<char>('a' + (idx % 26U));
    }
    return body;
  }();
  return std::string_view(kBody).substr(0, size);
}

// ---- The application of the local endpoint: it answers each request (server), or sends requests (client), with a
// body sent as its credit allows. It closes the streams that it ends, as the protocol handlers do.

class Application final : public EventSink {
 public:
  Application(Http2Connection& connection, bool isServer, uint32_t bodySize)
      : _connection(connection), _bodySize(bodySize), _isServer(isServer) {
    _connection.setEventSink(this);
  }

  Application(const Application&) = delete;
  Application(Application&&) noexcept = delete;
  Application& operator=(const Application&) = delete;
  Application& operator=(Application&&) noexcept = delete;

  ~Application() override { _connection.setEventSink(nullptr); }

  void onHeadersDecoded(uint32_t streamId, DecodedHeaders& decodedHeaders, bool endStream) override {
    if (_isServer && decodedHeaders.hasPseudoHeader(PseudoHeader::Path)) {
      _paths[streamId] = decodedHeaders.pseudoHeader(PseudoHeader::Path);
    }
    if (endStream) {
      respond(streamId);
    }
  }

  void onData(uint32_t streamId, std::span<const std::byte> /*data*/, bool endStream) override {
    if (endStream) {
      respond(streamId);
    }
  }

  void onStreamReset(uint32_t streamId, ErrorCode /*errorCode*/, bool /*byPeer*/) override { forget(streamId); }

  void onStreamClosed(uint32_t streamId) override { forget(streamId); }

  void onGoAway(uint32_t /*lastStreamId*/, ErrorCode /*errorCode*/, std::string_view /*debugData*/) override {}

  void onWindowUpdate(uint32_t streamId, uint32_t /*increment*/) override {
    if (streamId != 0) {
      sendBody(streamId);
      return;
    }
    std::vector<uint32_t> streamIds;
    for (const auto& [id, size] : _pendingBodyBytes) {
      streamIds.push_back(id);
    }
    for (const uint32_t id : streamIds) {
      sendBody(id);
    }
  }

  // Server: the response of a request, once (an early one when the request did not end yet). It echoes the visible
  // characters of the path, so that the field blocks vary.
  void respond(uint32_t streamId) {
    const Http2Stream* pStream = _connection.getStream(streamId);
    if (!_isServer || pStream == nullptr || !pStream->canSend() || !_responded.insert(streamId).second) {
      return;
    }
    std::string fields("content-type: text/plain\r\n");
    std::string path = std::move(_paths[streamId]);
    std::erase_if(path, [](char ch) { return ch <= ' ' || ch > '~'; });
    if (!path.empty()) {
      fields.append("x-path: ").append(path).append("\r\n");
    }
    const bool endStream = _bodySize == 0;
    if (_connection.sendHeaders(streamId, http::StatusCodeOK, HeadersView(fields), endStream) != ErrorCode::NoError) {
      return;
    }
    if (endStream) {
      _connection.finalizeSendClosedStream(streamId);
    } else {
      _pendingBodyBytes[streamId] = _bodySize;
      sendBody(streamId);
    }
  }

  // Client: a new request, with a body of up to bodySize bytes. The bits of 'value' add connection-specific fields,
  // which the connection drops, and cookies, which it splits.
  void request(uint32_t value) {
    const uint32_t lastStreamId = _connection.lastLocalStreamId();
    const uint32_t streamId = lastStreamId == 0 ? 1U : lastStreamId + 2U;
    if (streamId > kMaxWindowSize || !_connection.canCreateStreams()) {
      return;
    }
    static constexpr http::Method kMethods[]{http::Method::GET, http::Method::POST, http::Method::PUT,
                                             http::Method::HEAD};
    std::string fields("x-request: ");
    fields.append(std::to_string(value)).append("\r\n");
    if ((value & 0x10U) != 0) {
      fields.append("connection: keep-alive\r\nte: gzip\r\ntransfer-encoding: chunked\r\nupgrade: h2c\r\n");
    }
    if ((value & 0x20U) != 0) {
      fields.append("te: trailers\r\ncookie: a=1\r\n");
    }
    const std::string target = "/r" + std::to_string(value);
    const uint32_t bodySize = _bodySize == 0 ? 0 : value % (_bodySize + 1U);
    if (_connection.sendRequestHeaders(streamId, kMethods[value % std::size(kMethods)], (value & 0x40U) != 0, target,
                                       "example.com", HeadersView(fields), bodySize == 0,
                                       (value & 0x80U) != 0 ? "b=2; c=3" : std::string_view{}) != ErrorCode::NoError) {
      return;
    }
    if (bodySize == 0) {
      _connection.finalizeSendClosedStream(streamId);
    } else {
      _pendingBodyBytes[streamId] = bodySize;
      sendBody(streamId);
    }
  }

 private:
  void forget(uint32_t streamId) {
    _pendingBodyBytes.erase(streamId);
    _paths.erase(streamId);
  }

  void sendBody(uint32_t streamId) {
    const auto it = _pendingBodyBytes.find(streamId);
    if (it == _pendingBodyBytes.end()) {
      return;
    }
    const Http2Stream* pStream = _connection.getStream(streamId);
    if (pStream == nullptr || !pStream->canSend()) {
      _pendingBodyBytes.erase(it);
      return;
    }
    const int64_t credit = std::min<int64_t>(_connection.connectionSendWindow(), pStream->sendWindow());
    if (credit <= 0) {
      return;
    }
    const auto size = static_cast<uint32_t>(std::min<int64_t>(credit, it->second));
    const bool endStream = size == it->second;
    const ErrorCode errorCode = _connection.sendData(streamId, AsBytes(Body(size)), endStream);
    if (errorCode != ErrorCode::NoError || endStream) {
      _pendingBodyBytes.erase(it);
      if (errorCode == ErrorCode::NoError) {
        _connection.finalizeSendClosedStream(streamId);
      }
      return;
    }
    it->second -= size;
  }

  Http2Connection& _connection;
  std::map<uint32_t, std::string> _paths;
  std::map<uint32_t, uint32_t> _pendingBodyBytes;
  std::set<uint32_t> _responded;
  uint32_t _bodySize;
  bool _isServer;
};

// ---- A connection fed with the steps of a fuzz test

class ConnectionRun {
 public:
  ConnectionRun(bool localIsServer, const ConnectionConfig& config)
      : _http2Config(MakeHttp2Config(config)),
        _connection(_http2Config, localIsServer),
        _application(_connection, localIsServer, config.bodySize),
        _peer(config.headerTableSize),
        _checker(localIsServer, config.writeAfterEachStep),
        _config(config),
        _localIsServer(localIsServer) {}

  // Whatever the peer sends, the local endpoint sends only frames that RFC 9113 allows (checked by OutputChecker), a
  // GOAWAY last when it fails the connection, never a compression error when the peer encodes its field blocks right,
  // and never changes the first 16 KiB of its pending output (a TLS record may hold them, see writeOutput()).
  void run(const std::vector<Step>& steps) {
    if (_localIsServer) {
      const Http2Connection::ProcessResult result = _connection.processInput(AsBytes(kConnectionPreface));
      ASSERT_EQ(result.action, Http2Connection::ProcessResult::Action::OutputReady);
      ASSERT_EQ(result.bytesConsumed, kConnectionPreface.size());
    } else {
      _connection.sendClientPreface();
    }
    for (const Step& step : steps) {
      if (const auto* pLocal = std::get_if<LocalStep>(&step)) {
        ASSERT_NO_FATAL_FAILURE(runLocalStep(*pLocal));
      } else {
        ASSERT_NO_FATAL_FAILURE(feedPeerFrames(step));
      }
      if (_failed) {
        return;
      }
      if (_localIsServer) {
        ASSERT_LE(_connection.activeStreamCount(), _config.maxConcurrentStreams);
      }
      if (_config.writeAfterEachStep) {
        ASSERT_NO_FATAL_FAILURE(writeOutput(std::numeric_limits<std::size_t>::max()));
      }
    }
    ASSERT_NO_FATAL_FAILURE(writeOutput(std::numeric_limits<std::size_t>::max()));
    _checker.expectWholeFrames();
    _checker.expectAcknowledgements();
    // No amplification: a few control frames per step at most.
    EXPECT_LE(_checker.nbControlFrames(), (3U * steps.size()) + 4U);
  }

 private:
  void runLocalStep(const LocalStep& step) {
    const uint32_t streamId = step.streamId;
    switch (static_cast<LocalAction>(step.action % kNbLocalActions)) {
      case LocalAction::Write:
        ASSERT_NO_FATAL_FAILURE(writeOutput(step.value));
        break;
      case LocalAction::ResetStream:
        if (_connection.getStream(streamId) != nullptr) {
          _connection.sendRstStream(streamId, static_cast<ErrorCode>(step.value % 14U));
        }
        break;
      case LocalAction::GoAway:
        _connection.initiateGoAway(static_cast<ErrorCode>(step.value % 14U));
        break;
      case LocalAction::Ping: {
        PingFrame ping{};
        std::memcpy(ping.opaqueData, &step.value, sizeof(step.value));
        _connection.sendPing(ping);
        break;
      }
      case LocalAction::CheckTimeouts: {
        _now += std::chrono::milliseconds(step.value % 100000U);
        const Http2Connection::ProcessResult result = _connection.checkTimeouts(_now, _lastActivity);
        if (result.action == Http2Connection::ProcessResult::Action::Error) {
          ASSERT_NO_FATAL_FAILURE(expectGoAwayLast(result.errorCode));
        }
        break;
      }
      case LocalAction::HoldWindow:
        _connection.holdStreamRecvWindow(streamId);
        break;
      case LocalAction::ReleaseWindow:
        _connection.releaseStreamRecvWindow(streamId);
        break;
      case LocalAction::Send:
        if (_localIsServer) {
          _application.respond(streamId);
        } else {
          _application.request(step.value);
        }
        break;
      case LocalAction::ReclaimMemory:
        _connection.reclaimOutputBufferMemory();
        break;
    }
  }

  // The frames of a step, as the transport reads them: each first offered without its last byte when splitFrames is
  // set (nothing is consumed), then one at a time, or all of them with the output high-water mark of the configuration
  // (the output is then written when it is reached). Feeding a step at once keeps the flow control check exact: only a
  // field block has several frames.
  void feedPeerFrames(const Step& step) {
    _input.clear();
    std::visit(
        [this]<class StepType>(const StepType& frameStep) {
          if constexpr (!std::is_same_v<StepType, LocalStep>) {
            _peer.append(frameStep, _http2Config.maxFrameSize, _input);
          }
        },
        step);
    std::span<const std::byte> data(_input.data(), _input.size());
    _lastActivity = _now;
    while (!data.empty()) {
      const std::size_t frameSize = FrameHeader::kSize + ParseFrameHeader(data).length();
      if (_config.splitFrames) {
        const Http2Connection::ProcessResult result = _connection.processInput(data.first(frameSize - 1U));
        if (result.action == Http2Connection::ProcessResult::Action::Error) {
          ASSERT_NO_FATAL_FAILURE(expectGoAwayLast(result.errorCode));
          return;
        }
        ASSERT_EQ(result.bytesConsumed, 0U) << "incomplete frame consumed";
      }
      const Http2Connection::ProcessResult result = _config.outputHighWaterMark == 0
                                                        ? _connection.processInput(data.first(frameSize))
                                                        : _connection.processInput(data, _config.outputHighWaterMark);
      // The frames that were processed. On a connection error, the last one consumed failed it (the others are not
      // consumed when the first one fails it).
      const bool failed = result.action == Http2Connection::ProcessResult::Action::Error;
      std::size_t pos = 0;
      while (pos < result.bytesConsumed) {
        const FrameHeader header = ParseFrameHeader(data.subspan(pos));
        const std::size_t nextPos = pos + FrameHeader::kSize + header.length();
        if (failed && nextPos == result.bytesConsumed) {
          _checker.onFailingPeerFrame(header);
          break;
        }
        ASSERT_NO_FATAL_FAILURE(_checker.onPeerFrame(header, data.subspan(pos + FrameHeader::kSize, header.length())));
        pos = nextPos;
      }
      if (failed) {
        ASSERT_NO_FATAL_FAILURE(expectGoAwayLast(result.errorCode));
        return;
      }
      ASSERT_EQ(pos, result.bytesConsumed) << "frame consumed in part";
      if (result.bytesConsumed == 0) {
        // The output reached the high-water mark: the transport writes it before reading more.
        ASSERT_NE(_config.outputHighWaterMark, 0U);
        ASSERT_GE(_connection.pendingOutputSize(), _config.outputHighWaterMark) << "no frame processed";
        ASSERT_NO_FATAL_FAILURE(writeOutput(std::numeric_limits<std::size_t>::max()));
      }
      data = data.subspan(result.bytesConsumed);
    }
  }

  // Writes at most 'maxBytes' of the pending output to the peer. The first 16 KiB of the pending output never change
  // (only the frames beyond may be sent ahead of others): when the socket would block, OpenSSL keeps the record that it
  // encrypted, and the next write must start with the same bytes.
  void writeOutput(std::size_t maxBytes) {
    _connection.getPendingOutputFragments(_fragments);
    std::string pending;
    for (const std::string_view fragment : _fragments) {
      pending.append(fragment);
    }
    ASSERT_EQ(pending.size(), _connection.pendingOutputSize());
    ASSERT_EQ(pending.empty(), !_connection.hasPendingOutput());
    const std::span<const std::byte> first = _connection.getPendingOutput();
    ASSERT_TRUE(pending.starts_with(std::string_view(reinterpret_cast<const char*>(first.data()), first.size())));
    ASSERT_TRUE(pending.empty() || !first.empty());
    ASSERT_TRUE(pending.starts_with(_frozenOutput)) << "first pending output bytes changed";
    const std::size_t nbWritten = std::min(maxBytes, pending.size());
    if (nbWritten != 0) {
      _lastActivity = _now;
    }
    ASSERT_NO_FATAL_FAILURE(_checker.receive(AsBytes(std::string_view(pending).substr(0, nbWritten))));
    _connection.onOutputWritten(nbWritten);
    _frozenOutput = pending.substr(nbWritten, kMaxEncryptedOutputBytes);
  }

  // The connection failed: its GOAWAY is the last frame it sends.
  void expectGoAwayLast(ErrorCode errorCode) {
    _failed = true;
    ASSERT_NO_FATAL_FAILURE(writeOutput(std::numeric_limits<std::size_t>::max()));
    const FrameHeader* pLast = _checker.lastFrame();
    ASSERT_NE(pLast, nullptr);
    ASSERT_EQ(pLast->type(), FrameType::GoAway);
    EXPECT_EQ(_checker.lastGoAwayErrorCode(), static_cast<uint32_t>(errorCode));
    if (_peer.hpackStateShared()) {
      EXPECT_NE(errorCode, ErrorCode::CompressionError) << "compression error on field blocks encoded right";
    }
    _checker.expectWholeFrames();
  }

  static constexpr std::size_t kMaxEncryptedOutputBytes = 16UL * 1024;

  Http2Config _http2Config;
  Http2Connection _connection;
  Application _application;
  Peer _peer;
  OutputChecker _checker;
  StringViewBuffer _fragments;
  RawBytes _input;
  std::string _frozenOutput;
  std::chrono::steady_clock::time_point _now{std::chrono::hours(1)};
  std::chrono::steady_clock::time_point _lastActivity{_now};
  const ConnectionConfig& _config;
  bool _localIsServer;
  bool _failed{false};
};

// ---- The fuzz tests

void ServerFollowsTheProtocol(const std::vector<Step>& steps, const ConnectionConfig& config) {
  ConnectionRun(true, config).run(steps);
}

void ClientFollowsTheProtocol(const std::vector<Step>& steps, const ConnectionConfig& config) {
  ConnectionRun(false, config).run(steps);
}

// ---- Domains

auto StepDomain() {
  return fuzztest::VariantOf(DataStepDomain(), HeadersStepDomain(), PriorityStepDomain(), RstStreamStepDomain(),
                             SettingsStepDomain(), PingStepDomain(), GoAwayStepDomain(), WindowUpdateStepDomain(),
                             RawFrameStepDomain(),
                             fuzztest::StructOf<LocalStep>(fuzztest::InRange<uint8_t>(0, kNbLocalActions - 1U),
                                                           StreamIdDomain(), WindowValueDomain()));
}

auto ConfigDomain() {
  return fuzztest::StructOf<ConnectionConfig>(
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 8), fuzztest::Just(100U)),
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(1, 100000),
                      fuzztest::ElementOf({uint32_t{1} << 20U, kMaxWindowSize})),
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(65535, 200000),
                      fuzztest::ElementOf({uint32_t{1} << 20U, kMaxWindowSize})),
      fuzztest::OneOf(fuzztest::Just(16384U), fuzztest::InRange<uint32_t>(16384, 70000)),
      fuzztest::InRange<uint32_t>(1, 16384), fuzztest::InRange<uint32_t>(0, 8192),
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 30), fuzztest::Just(1000U)),
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(1, 30), fuzztest::Just(1000000U)), fuzztest::InRange<uint16_t>(1, 8),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::InRange<uint32_t>(0, 100000),
      fuzztest::OneOf(fuzztest::Just(0U), fuzztest::InRange<uint32_t>(1, 70000)), fuzztest::Arbitrary<bool>(),
      fuzztest::Arbitrary<bool>());
}

constexpr ConnectionConfig kDefaultConfig{100, 65535, 65535, 16384, 8192, 4096,  1000, 1000000,
                                          8,   true,  true,  30000, 0,    false, true};

LocalStep Write(uint32_t nbBytes) { return {static_cast<uint8_t>(LocalAction::Write), 0, nbBytes}; }

LocalStep Local(LocalAction action, uint32_t streamId, uint32_t value) {
  return {static_cast<uint8_t>(action), streamId, value};
}

HeadersStep Request(uint32_t streamId, bool endStream, std::string path = "/") {
  return {streamId,
          endStream,
          false,
          0,
          0,
          16384,
          {{":method", endStream ? "GET" : "POST"},
           {":scheme", "https"},
           {":authority", "example.com"},
           {":path", std::move(path)}}};
}

std::vector<std::tuple<std::vector<Step>, ConnectionConfig>> ServerSeeds() {
  ConnectionConfig partialWrites = kDefaultConfig;
  partialWrites.writeAfterEachStep = false;
  ConnectionConfig smallWindows = kDefaultConfig;
  smallWindows.initialWindowSize = 100;
  smallWindows.maxConcurrentStreams = 2;
  ConnectionConfig batchedInput = kDefaultConfig;
  batchedInput.outputHighWaterMark = 100;
  batchedInput.splitFrames = true;
  ConnectionConfig noStreams = kDefaultConfig;
  noStreams.maxConcurrentStreams = 0;
  return {
      {{SettingsStep{false, {{4, 1000}, {1, 100}}}, SettingsStep{true, {}}, Request(1, true),
        Request(3, false, "/upload"), DataStep{3, false, true, 3, "abc"}, DataStep{3, true, false, 0, "def"},
        WindowUpdateStep{0, 100000}, WindowUpdateStep{1, 50000}, PingStep{false, 42}, Request(5, true, "/b"),
        RstStreamStep{5, 8}, GoAwayStep{0, 0, "bye"}},
       kDefaultConfig},
      {{SettingsStep{false, {}}, Request(1, true), Request(3, true), Write(10), PingStep{false, 1}, Write(0),
        WindowUpdateStep{1, 40000}, WindowUpdateStep{0, 40000}, PingStep{false, 2}, Write(100), Request(5, true),
        Write(20000), Local(LocalAction::GoAway, 0, 0), Write(1U << 20U)},
       partialWrites},
      {{SettingsStep{false, {{4, 10}}}, Request(1, false), DataStep{1, false, false, 0, std::string(200, 'x')},
        Local(LocalAction::HoldWindow, 1, 0), DataStep{1, true, false, 0, "y"}, Local(LocalAction::ReleaseWindow, 1, 0),
        Request(3, true), Request(5, true), Request(7, true), Local(LocalAction::CheckTimeouts, 0, 6000),
        SettingsStep{false, {{4, 70000}}}},
       smallWindows},
      // A field block split in CONTINUATION frames, priorities, an unknown frame type.
      {{SettingsStep{false, {}}, HeadersStep{1, true, true, 0x80000000U, 15, 5, Request(1, true).fields},
        PriorityStep{3, 1, 0}, RawFrameStep{10, 0, 0, "ext"}, Local(LocalAction::ResetStream, 1, 8)},
       batchedInput},
      // A refused stream (no concurrent stream allowed) whose field block cannot be decoded: RST_STREAM, then GOAWAY.
      {{SettingsStep{false, {}}, RawFrameStep{1, FrameFlags::HeadersEndHeaders, 1, std::string(1, '\0')}}, noStreams},
  };
}

std::vector<std::tuple<std::vector<Step>, ConnectionConfig>> ClientSeeds() {
  ConnectionConfig partialWrites = kDefaultConfig;
  partialWrites.writeAfterEachStep = false;
  ConnectionConfig tinyWindow = partialWrites;
  tinyWindow.initialWindowSize = 1;
  const std::vector<Field> response{{":status", "200"}, {"content-type", "text/plain"}, {"content-length", "3"}};
  return {
      {{SettingsStep{false, {{4, 1000}, {3, 2}}}, Local(LocalAction::Send, 0, 0x30), SettingsStep{true, {}},
        HeadersStep{1, false, false, 0, 0, 16384, response}, DataStep{1, true, false, 0, "abc"},
        Local(LocalAction::Send, 0, 1000 | 0x80), WindowUpdateStep{3, 100000}, WindowUpdateStep{0, 100000},
        HeadersStep{3, true, false, 0, 0, 2, {{":status", "204"}}}, PingStep{false, 7}, GoAwayStep{3, 0, ""}},
       kDefaultConfig},
      {{SettingsStep{false, {{1, 0}}}, Local(LocalAction::Send, 0, 0x50), Write(30), Local(LocalAction::Send, 0, 2),
        Write(0), PingStep{false, 3}, Write(1U << 20U), HeadersStep{1, true, false, 0, 0, 16384, response},
        Local(LocalAction::ResetStream, 3, 8)},
       partialWrites},
      // DATA of the server on a stream whose HEADERS it cannot have received yet: they are behind more than 16 KiB of
      // output, and the WINDOW_UPDATE that the DATA calls for is sent ahead of them.
      {{SettingsStep{false, {}}, Local(LocalAction::Send, 0, 16268), Local(LocalAction::Send, 0, 1),
        DataStep{3, false, false, 0, "a"}},
       tinyWindow},
  };
}

FUZZ_TEST(Http2ConnectionFuzz, ServerFollowsTheProtocol)
    .WithDomains(fuzztest::VectorOf(StepDomain()).WithMaxSize(64), ConfigDomain())
    .WithSeeds(ServerSeeds);

FUZZ_TEST(Http2ConnectionFuzz, ClientFollowsTheProtocol)
    .WithDomains(fuzztest::VectorOf(StepDomain()).WithMaxSize(64), ConfigDomain())
    .WithSeeds(ClientSeeds);

}  // namespace
}  // namespace aeronet::http2::fuzz
