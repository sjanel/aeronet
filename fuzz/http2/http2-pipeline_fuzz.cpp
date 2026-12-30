#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <ostream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-protocol-handler.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/tunnel-bridge.hpp"
#include "fuzz-router.hpp"
#include "http2-fuzz-peer.hpp"
#include "test-server-context.hpp"

namespace aeronet::http2::fuzz {
namespace {

// ---- The input of the server: the frames of a client

// A request of the client on its next stream, to a route of PipelineRouter(): a HEADERS frame (and CONTINUATION
// frames), a DATA frame per chunk of its body, then its trailers.
struct RequestStep {
  uint8_t route;
  uint8_t method;
  std::string query;  // after '?' in :path, when not empty
  std::vector<Field> fields;
  std::vector<std::string> body;
  std::vector<Field> trailers;
  uint8_t encoding;  // of the compressed body, among the supported ones
  bool endStream;    // the request ends (on its last frame)
  bool contentLength;
  bool wrongContentLength;  // one more than the size of the body
  bool compressed;
};

using Step = std::variant<RequestStep, DataStep, HeadersStep, PriorityStep, RstStreamStep, SettingsStep, PingStep,
                          GoAwayStep, WindowUpdateStep, RawFrameStep>;

constexpr std::string_view kRoutes[]{"/echo", "/stream", "/async", "/file", "/missing"};
constexpr std::string_view kMethods[]{"GET", "HEAD", "POST", "PUT", "DELETE", "OPTIONS", "PATCH", "TRACE"};

// The client window that lets the server send its responses whole, at the end of the input.
constexpr int64_t kFinalWindow = int64_t{1} << 30U;

// The bytes of a connection of a client, and what they ask of the server.
struct ClientInput {
  RawBytes bytes;
  // The streams of the requests that the client ended, and the streams that it reset (not answered then).
  std::set<uint32_t> endedRequests;
  std::set<uint32_t> resetStreams;
  // The field blocks of the client were all encoded by its HPACK encoder.
  bool hpackStateShared{true};
};

// Builds the input of the server: the connection preface of the client with 'settings', the frames of 'steps', then
// WINDOW_UPDATE frames giving the server the credit to send its responses whole.
// The WINDOW_UPDATE and SETTINGS frames that could take a window of the server above 2^31-1 are not sent: whether they
// do depends on the DATA that the server sent before, thus on the reads, as the DATA waiting for credit leaves the
// server after the next frames of the read. The connection fuzz test checks the errors of these overflows.
class ClientInputBuilder {
 public:
  ClientInputBuilder(const Http2Config& serverConfig, const std::vector<Setting>& settings)
      : _peer(serverConfig.headerTableSize), _serverMaxFrameSize(serverConfig.maxFrameSize) {
    _input.bytes.append(AsBytes(kConnectionPreface));
    appendStep(SettingsStep{false, settings});
  }

  // The steps after a GOAWAY of the client are not sent: a request on a new stream would be served, or lost with the
  // connection, depending on whether the server closed it meanwhile, which it does once its streams ended (RFC 9113
  // §6.8), thus depending on the reads.
  void append(const Step& step) {
    if (!_goAwaySent) {
      std::visit([this](const auto& stepAlternative) { appendStep(stepAlternative); }, step);
    }
  }

  ClientInput finish() && {
    if (_connectionGrant < kFinalWindow) {
      _peer.append(WindowUpdateStep{0, static_cast<uint32_t>(kFinalWindow - _connectionGrant)}, _serverMaxFrameSize,
                   _input.bytes);
    }
    for (const uint32_t streamId : _requestStreams) {
      const int64_t window = _initialWindowSize + _streamGrants[streamId];
      if (window < kFinalWindow) {
        _peer.append(WindowUpdateStep{streamId, static_cast<uint32_t>(kFinalWindow - window)}, _serverMaxFrameSize,
                     _input.bytes);
      }
    }
    _input.hpackStateShared = _peer.hpackStateShared();
    return std::move(_input);
  }

 private:
  void appendStep(const RequestStep& step) {
    const uint32_t streamId = _nextStreamId;
    if (streamId > kMaxWindowSize) {
      return;
    }
    _nextStreamId += 2U;
    _requestStreams.push_back(streamId);

    std::string body;
    for (const std::string& chunk : step.body) {
      body.append(chunk);
    }
    std::vector<std::string_view> chunks(step.body.begin(), step.body.end());
    RawChars compressed;
    const auto& encodings = ::aeronet::test::SupportedEncodings();
    std::vector<Field> fields{{":method", std::string(kMethods[step.method % std::size(kMethods)])},
                              {":scheme", "https"},
                              {":authority", "example.com"},
                              {":path", std::string(kRoutes[step.route % std::size(kRoutes)])}};
    if (!step.query.empty()) {
      fields.back().value.append("?").append(step.query);
    }
    if (step.compressed && !encodings.empty()) {
      const Encoding encoding = encodings[step.encoding % encodings.size()];
      compressed = ::aeronet::test::Compress(encoding, body);
      body.assign(compressed.data(), compressed.size());
      fields.emplace_back("content-encoding", std::string(GetEncodingStr(encoding)));
      chunks.clear();
      for (std::size_t pos = 0; pos < body.size(); pos += 4096U) {
        chunks.push_back(std::string_view(body).substr(pos, 4096U));
      }
    }
    if (step.contentLength || step.wrongContentLength) {
      fields.emplace_back("content-length", std::to_string(body.size() + (step.wrongContentLength ? 1U : 0U)));
    }
    fields.insert(fields.end(), step.fields.begin(), step.fields.end());

    const bool endsWithHeaders = chunks.empty() && step.trailers.empty();
    appendStep(HeadersStep{streamId, step.endStream && endsWithHeaders, false, 0, 0, 16384, std::move(fields)});
    for (std::size_t idx = 0; idx < chunks.size(); ++idx) {
      const bool last = idx + 1U == chunks.size() && step.trailers.empty();
      appendStep(DataStep{streamId, step.endStream && last, false, 0, std::string(chunks[idx])});
    }
    if (!step.trailers.empty()) {
      appendStep(HeadersStep{streamId, step.endStream, false, 0, 0, 16384, step.trailers});
    }
    if (step.endStream) {
      _input.endedRequests.insert(streamId);
    }
  }

  void appendStep(const RstStreamStep& step) {
    _input.resetStreams.insert(step.streamId & kMaxWindowSize);
    _peer.append(step, _serverMaxFrameSize, _input.bytes);
  }

  // An acknowledgement has no settings (see Peer::append()).
  void appendStep(const SettingsStep& step) {
    if (step.ack || applySettings(step.settings)) {
      _peer.append(step, _serverMaxFrameSize, _input.bytes);
    }
  }

  void appendStep(const WindowUpdateStep& step) {
    if (grant(step.streamId, step.increment)) {
      _peer.append(step, _serverMaxFrameSize, _input.bytes);
    }
  }

  void appendStep(const GoAwayStep& step) {
    _goAwaySent = true;
    _peer.append(step, _serverMaxFrameSize, _input.bytes);
  }

  // A raw WINDOW_UPDATE or SETTINGS frame that the server reads as one is checked as the steps of these frames.
  void appendStep(const RawFrameStep& step) {
    const FrameType type = static_cast<FrameType>(step.type);
    const std::span<const std::byte> payload = AsBytes(step.payload);
    if (type == FrameType::WindowUpdate && payload.size() == sizeof(uint32_t) &&
        !grant(step.streamId, Read32(payload.data()))) {
      return;
    }
    if (type == FrameType::Settings && (step.streamId & kMaxWindowSize) == 0 &&
        (step.flags & FrameFlags::SettingsAck) == 0 && payload.size() % kSettingSize == 0) {
      std::vector<Setting> settings;
      for (std::size_t pos = 0; pos < payload.size(); pos += kSettingSize) {
        settings.emplace_back(static_cast<uint16_t>((static_cast<uint16_t>(payload[pos]) << 8U) |
                                                    static_cast<uint16_t>(payload[pos + 1U])),
                              Read32(payload.data() + pos + 2U));
      }
      if (!applySettings(settings)) {
        return;
      }
    }
    if (type == FrameType::RstStream) {
      _input.resetStreams.insert(step.streamId & kMaxWindowSize);
    }
    _goAwaySent = _goAwaySent || type == FrameType::GoAway;
    _peer.append(step, _serverMaxFrameSize, _input.bytes);
  }

  template <class StepType>
  void appendStep(const StepType& step) {
    _peer.append(step, _serverMaxFrameSize, _input.bytes);
  }

  // Counts the credit of a WINDOW_UPDATE, unless the window could exceed 2^31-1 with it (the server sent nothing yet).
  bool grant(uint32_t streamId, uint32_t increment) {
    streamId &= kMaxWindowSize;
    int64_t& granted = streamId == 0 ? _connectionGrant : _streamGrants[streamId];
    const int64_t newGrant = granted + (increment & kMaxWindowSize);
    if ((streamId == 0 ? 0 : _initialWindowSize) + newGrant > kMaxWindowSize) {
      return false;
    }
    granted = newGrant;
    if (streamId != 0) {
      _maxStreamGrant = std::max(_maxStreamGrant, newGrant);
    }
    return true;
  }

  // The windows of the streams follow SETTINGS_INITIAL_WINDOW_SIZE (RFC 9113 §6.9.2): applies the settings, unless one
  // of the windows could exceed 2^31-1 with them. A value above 2^31-1 fails the connection whatever the reads.
  bool applySettings(const std::vector<Setting>& settings) {
    int64_t initialWindowSize = _initialWindowSize;
    for (const Setting& setting : settings) {
      if (static_cast<SettingsParameter>(setting.id) == SettingsParameter::InitialWindowSize) {
        if (setting.value <= kMaxWindowSize && setting.value + _maxStreamGrant > kMaxWindowSize) {
          return false;
        }
        initialWindowSize = setting.value;
      }
    }
    _initialWindowSize = initialWindowSize;
    return true;
  }

  static constexpr std::size_t kSettingSize = 6;

  ClientInput _input;
  Peer _peer;
  // The credit given to the server: on the connection (its initial window included), and by WINDOW_UPDATE frames on
  // each stream (the largest in _maxStreamGrant).
  std::map<uint32_t, int64_t> _streamGrants;
  std::vector<uint32_t> _requestStreams;
  int64_t _connectionGrant{kDefaultInitialWindowSize};
  int64_t _maxStreamGrant{0};
  int64_t _initialWindowSize{kDefaultInitialWindowSize};
  uint32_t _serverMaxFrameSize;
  uint32_t _nextStreamId{1};
  bool _goAwaySent{false};
};

// ---- The server

// The server configuration fields that change how the requests are answered. Not the limits of its output, nor
// SETTINGS_MAX_CONCURRENT_STREAMS: they make the server refuse streams depending on when its output is written.
struct ServerSetup {
  uint32_t maxBodyBytes;
  uint32_t maxHeaderListSize;
  uint32_t headerTableSize;
  uint32_t initialWindowSize;
  uint32_t maxStreamsPerConnection;
  bool mergeUnknownRequestHeaders;
  bool enablePriority;
  bool decompressBodies;
};

HttpServerConfig MakeConfig(const ServerSetup& setup) {
  HttpServerConfig config;
  config.maxBodyBytes = setup.maxBodyBytes;
  config.http2.maxHeaderListSize = setup.maxHeaderListSize;
  config.http2.headerTableSize = setup.headerTableSize;
  config.http2.initialWindowSize = setup.initialWindowSize;
  config.http2.maxStreamsPerConnection = setup.maxStreamsPerConnection;
  config.http2.mergeUnknownRequestHeaders = setup.mergeUnknownRequestHeaders;
  config.http2.enablePriority = setup.enablePriority;
  config.decompression.enable = setup.decompressBodies;
  config.decompression.maxDecompressedBytes = 64U << 10U;
  config.decompression.streamingDecompressionThresholdBytes = 512;
  config.maxFileLoadThreads = 0;  // no event loop resumes the sends
  config.validate();
  return config;
}

// The routes of FuzzRouter(), and /file: a file larger than the default windows and maximum frame size, read from its
// descriptor as its DATA frames are sent (Http2ProtocolHandler::sendFileBody()).
Router PipelineRouter() {
  static const ::aeronet::test::ScopedTempDir servedDir;
  static const ::aeronet::test::ScopedTempFile servedFile(servedDir, [] {
    // Bytes of a period that no frame size divides.
    std::string content(40000, '\0');
    for (std::size_t pos = 0; pos < content.size(); ++pos) {
      content[pos] = static_cast<char>(pos % 251U);
    }
    return content;
  }());
  Router router = ::aeronet::fuzz::FuzzRouter();
  router.setPath(http::kAllMethods, "/file", [](const HttpRequestView& /*req*/) {
    return HttpResponse(http::StatusCodeOK).file(File(servedFile.filePath().string()));
  });
  return router;
}

// A CONNECT request never reaches the network: its tunnel cannot be set up.
class RefusingTunnelBridge final : public ITunnelBridge {
 public:
  TunnelSetup setupTunnel(uint32_t /*streamId*/, std::string_view /*host*/, uint16_t /*port*/) override { return {}; }

  bool writeTunnel(NativeHandle /*upstreamFd*/, std::span<const std::byte> /*data*/) override { return false; }

  void shutdownTunnelWrite(NativeHandle /*upstreamFd*/) override {}

  bool closeTunnel(NativeHandle /*upstreamFd*/, bool /*streamFailed*/) override { return true; }

  void onTunnelWindowUpdate(NativeHandle /*upstreamFd*/) override {}

  void abandonTunnel(uint32_t /*streamId*/) override {}
};

// How a connection served by the server ended.
enum class ConnectionEnd : uint8_t {
  Open,    // its input was all processed
  Closed,  // by the server, once its streams ended after a GOAWAY, or on a GOAWAY of the client with an error
  Failed,  // on a connection error
};

void PrintTo(ConnectionEnd end, std::ostream* os) {
  static constexpr std::string_view kNames[]{"Open", "Closed", "Failed"};
  *os << kNames[static_cast<std::size_t>(end)];
}

// What the server answered to a connection.
struct ServedConnection {
  // The streams that the client did not reset.
  std::map<uint32_t, StreamOutcome> outcomes;
  // The error code of the last GOAWAY of the server, kNotReset without one.
  uint32_t goAwayErrorCode{kNotReset};
  ConnectionEnd end{ConnectionEnd::Open};
};

// The server of a connection, its input read as on readable events of its socket, its output written whole after
// each processing, as the event loop does (internal::ProtocolDispatch::processSpecialProtocolHandler()).
class Server {
 public:
  explicit Server(const ServerSetup& setup)
      : _ctx(MakeConfig(setup), PipelineRouter()),
        _handler(_ctx, _state, kInvalidHandle, std::make_unique<RefusingTunnelBridge>()),
        _checker(true, false) {
    // As a running server, whose time does not move: no timeout expires.
    _ctx.lifecycle.enterStarting();
    _ctx.lifecycle.enterRunning();
    _ctx.connections.now = std::chrono::steady_clock::time_point(std::chrono::hours(1));
    _state.lastActivity = _ctx.connections.now;
  }

  // Serves 'input' received in reads of 'readSizes' bytes (the rest in a last read), until the connection closes. The
  // frames that it writes follow RFC 9113 (OutputChecker), its GOAWAY last when it fails the connection, never with a
  // compression error when the client encodes its field blocks right. Unless the connection closes, each request that
  // the client ended and did not reset gets a whole response or a reset (the input ends with the credit for the
  // responses), but the ones beyond the last stream of a GOAWAY of the server.
  ServedConnection serve(const ClientInput& input, const std::vector<uint16_t>& readSizes) {
    std::span<const std::byte> bytes(input.bytes.data(), input.bytes.size());
    auto readSizeIt = readSizes.begin();
    while (!bytes.empty() && _end == ConnectionEnd::Open) {
      const std::size_t readSize =
          readSizeIt == readSizes.end() ? bytes.size() : std::min<std::size_t>(*readSizeIt++, bytes.size());
      _inBuffer.append(bytes.first(readSize));
      bytes = bytes.subspan(readSize);
      processInBuffer(input.hpackStateShared);
      if (::testing::Test::HasFatalFailure()) {
        return {};
      }
    }
    writeOutput();
    if (_end == ConnectionEnd::Open && _state.isAnyCloseRequested()) {
      // Its last stream ended with this write.
      _end = ConnectionEnd::Closed;
    }
    _checker.expectWholeFrames();

    ServedConnection served;
    served.end = _end;
    if (_checker.goAwaySent()) {
      served.goAwayErrorCode = _checker.lastGoAwayErrorCode();
    }
    if (_end == ConnectionEnd::Open) {
      _checker.expectAcknowledgements();
    }
    for (const auto& [streamId, outcome] : _checker.outcomes()) {
      if (!input.resetStreams.contains(streamId)) {
        served.outcomes.emplace(streamId, outcome);
      }
    }
    if (_end == ConnectionEnd::Open) {
      for (const uint32_t streamId : input.endedRequests) {
        if (input.resetStreams.contains(streamId) || streamId > _checker.goAwayLastStreamId()) {
          continue;
        }
        const auto it = served.outcomes.find(streamId);
        EXPECT_TRUE(it != served.outcomes.end() && (it->second.ended || it->second.resetErrorCode != kNotReset))
            << "request on stream " << streamId << " left without response";
      }
    }
    return served;
  }

 private:
  void processInBuffer(bool hpackStateShared) {
    while (!_inBuffer.empty() && _end == ConnectionEnd::Open) {
      const ProtocolProcessResult result =
          _handler.processInput(std::span<const std::byte>(_inBuffer.data(), _inBuffer.size()));
      const bool failed = result.action == ProtocolProcessResult::Action::CloseImmediate;
      ASSERT_NO_FATAL_FAILURE(notifyProcessedFrames(result.bytesConsumed, failed));
      writeOutput();
      if (result.outputRefersToInput) {
        _handler.releaseInput();
      }
      _inBuffer.erase_front(result.bytesConsumed);
      if (failed) {
        _end = ConnectionEnd::Failed;
        // The GOAWAY of a connection error is its last frame.
        const FrameHeader* pLast = _checker.lastFrame();
        ASSERT_NE(pLast, nullptr);
        ASSERT_EQ(pLast->type(), FrameType::GoAway);
        if (hpackStateShared) {
          EXPECT_NE(_checker.lastGoAwayErrorCode(), static_cast<uint32_t>(ErrorCode::CompressionError))
              << "compression error on field blocks encoded right";
        }
        return;
      }
      // The last stream after a GOAWAY may also end with the write of the output (its pending DATA): the handler then
      // requests the close from the connection state, after which the server reads nothing more.
      if (result.action == ProtocolProcessResult::Action::Close || _state.isAnyCloseRequested()) {
        _end = ConnectionEnd::Closed;
        return;
      }
      if (result.bytesConsumed == 0) {
        // An incomplete frame: the next read completes it. The output was written, which does not block the input.
        return;
      }
    }
  }

  // The checker learns the frames that the server processed: the connection preface first, then whole frames. The
  // last one failed the connection when 'failed'.
  void notifyProcessedFrames(std::size_t nbConsumed, bool failed) {
    std::span<const std::byte> consumed(_inBuffer.data(), nbConsumed);
    if (!_prefaceConsumed && !consumed.empty()) {
      ASSERT_GE(consumed.size(), kConnectionPreface.size());
      consumed = consumed.subspan(kConnectionPreface.size());
      _prefaceConsumed = true;
    }
    while (!consumed.empty()) {
      ASSERT_GE(consumed.size(), FrameHeader::kSize);
      const FrameHeader header = ParseFrameHeader(consumed);
      const std::size_t frameSize = FrameHeader::kSize + header.length();
      ASSERT_GE(consumed.size(), frameSize) << "frame consumed in part";
      if (failed && frameSize == consumed.size()) {
        _checker.onFailingPeerFrame(header);
        return;
      }
      ASSERT_NO_FATAL_FAILURE(_checker.onPeerFrame(header, consumed.subspan(FrameHeader::kSize, header.length())));
      consumed = consumed.subspan(frameSize);
    }
  }

  void writeOutput() {
    while (_handler.hasPendingOutput()) {
      _handler.getPendingOutputFragments(_fragments);
      std::size_t nbWritten = 0;
      for (const std::string_view fragment : _fragments) {
        ASSERT_NO_FATAL_FAILURE(_checker.receive(AsBytes(fragment)));
        nbWritten += fragment.size();
      }
      // Its write may resume pending sends.
      _handler.onOutputWritten(nbWritten);
    }
  }

  test::TestServerContext _ctx;
  ::aeronet::ConnectionState _state;
  Http2ProtocolHandler _handler;
  OutputChecker _checker;
  StringViewBuffer _fragments;
  RawBytes _inBuffer;
  bool _prefaceConsumed{false};
  ConnectionEnd _end{ConnectionEnd::Open};
};

// ---- The fuzz test

// Whether 'outcome' is the beginning of 'other', the rest of its response cut by a reset or by the end of its
// connection ('connectionEnded').
bool IsCutBeginningOf(const StreamOutcome& outcome, bool connectionEnded, const StreamOutcome& other) {
  return !outcome.ended && (outcome.resetErrorCode != kNotReset || connectionEnded) &&
         outcome.fieldBlocks.size() <= other.fieldBlocks.size() &&
         std::equal(outcome.fieldBlocks.begin(), outcome.fieldBlocks.end(), other.fieldBlocks.begin()) &&
         other.data.starts_with(outcome.data);
}

// The responses of two runs are the same, but where they are cut. The DATA waiting for credit is sent once the output
// is written, after the next frames of its read: a frame of the client on its ended stream then resets the stream
// while its response is sent, is ignored once it was (RFC 9113 §5.1), and so is the RST_STREAM(NO_ERROR) after a whole
// response to a request still received (§8.1). A connection error, or the close of the connection once its last stream
// ended after a GOAWAY, may come before the end of a response in one run only: a connection error after the close in
// the other.
void ExpectSameResponses(const ServedConnection& lhs, const ServedConnection& rhs) {
  std::set<uint32_t> streamIds;
  for (const ServedConnection* pServed : {&lhs, &rhs}) {
    for (const auto& [streamId, outcome] : pServed->outcomes) {
      streamIds.insert(streamId);
    }
  }
  const StreamOutcome noOutcome;
  for (const uint32_t streamId : streamIds) {
    const auto lhsIt = lhs.outcomes.find(streamId);
    const auto rhsIt = rhs.outcomes.find(streamId);
    const StreamOutcome& lhsOutcome = lhsIt == lhs.outcomes.end() ? noOutcome : lhsIt->second;
    const StreamOutcome& rhsOutcome = rhsIt == rhs.outcomes.end() ? noOutcome : rhsIt->second;
    const bool same = lhsOutcome.ended && rhsOutcome.ended
                          ? lhsOutcome.fieldBlocks == rhsOutcome.fieldBlocks && lhsOutcome.data == rhsOutcome.data
                          : lhsOutcome == rhsOutcome;
    EXPECT_TRUE(same || IsCutBeginningOf(lhsOutcome, lhs.end != ConnectionEnd::Open, rhsOutcome) ||
                IsCutBeginningOf(rhsOutcome, rhs.end != ConnectionEnd::Open, lhsOutcome))
        << "stream " << streamId << ": " << ::testing::PrintToString(lhsOutcome) << " vs "
        << ::testing::PrintToString(rhsOutcome);
  }
  const bool failedAfterClose = (lhs.end == ConnectionEnd::Closed && rhs.end == ConnectionEnd::Failed) ||
                                (lhs.end == ConnectionEnd::Failed && rhs.end == ConnectionEnd::Closed);
  if (!failedAfterClose) {
    EXPECT_EQ(lhs.end, rhs.end);
    EXPECT_EQ(lhs.goAwayErrorCode, rhs.goAwayErrorCode);
  }
}

// The requests of a connection are answered the same way whatever the reads they are received in, but where their
// responses are cut (see ExpectSameResponses()), each response following the protocol.
void SplitReadsServeLikeOneRead(const std::vector<Step>& steps, const std::vector<Setting>& clientSettings,
                                const std::vector<uint16_t>& readSizes, const ServerSetup& setup) {
  ClientInputBuilder builder(MakeConfig(setup).http2, clientSettings);
  for (const Step& step : steps) {
    builder.append(step);
  }
  const ClientInput input = std::move(builder).finish();
  const ServedConnection whole = Server(setup).serve(input, {});
  ASSERT_FALSE(::testing::Test::HasFatalFailure());
  const ServedConnection split = Server(setup).serve(input, readSizes);
  ASSERT_FALSE(::testing::Test::HasFatalFailure());
  ExpectSameResponses(whole, split);
}

// ---- Domains

auto RequestStepDomain() {
  return fuzztest::StructOf<RequestStep>(
      fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint8_t>(),
      fuzztest::String().WithMaxSize(64).WithDictionary(
          std::vector<std::string>{"a=1", "&", "=", "%20", "%", "+", "#", "?", "b"}),
      fuzztest::VectorOf(FieldDomain()).WithMaxSize(8),
      fuzztest::VectorOf(fuzztest::String().WithMaxSize(4096)).WithMaxSize(8),
      fuzztest::VectorOf(FieldDomain()).WithMaxSize(3), fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<bool>(),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>());
}

auto StepDomain() {
  return fuzztest::VariantOf(RequestStepDomain(), DataStepDomain(), HeadersStepDomain(), PriorityStepDomain(),
                             RstStreamStepDomain(), SettingsStepDomain(), PingStepDomain(), GoAwayStepDomain(),
                             WindowUpdateStepDomain(), RawFrameStepDomain());
}

auto ServerSetupDomain() {
  return fuzztest::StructOf<ServerSetup>(
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(1, 4096), fuzztest::Just(uint32_t{1} << 20U)),
      fuzztest::InRange<uint32_t>(64, 16384), fuzztest::InRange<uint32_t>(0, 8192),
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(1, 100000), fuzztest::Just(kDefaultInitialWindowSize)),
      fuzztest::OneOf(fuzztest::InRange<uint32_t>(1, 8), fuzztest::Just(1000U)), fuzztest::Arbitrary<bool>(),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>());
}

constexpr ServerSetup kDefaultSetup{
    .maxBodyBytes = 1U << 20U,
    .maxHeaderListSize = 8192,
    .headerTableSize = 4096,
    .initialWindowSize = kDefaultInitialWindowSize,
    .maxStreamsPerConnection = 1000,
    .mergeUnknownRequestHeaders = true,
    .enablePriority = true,
    .decompressBodies = true,
};

RequestStep Request(uint8_t route, uint8_t method, std::vector<std::string> body = {},
                    std::vector<Field> trailers = {}) {
  return {.route = route,
          .method = method,
          .query = {},
          .fields = {{"x-a", "1"}, {"cookie", "a=1"}, {"cookie", "b=2"}},
          .body = std::move(body),
          .trailers = std::move(trailers),
          .encoding = 0,
          .endStream = true,
          .contentLength = false,
          .wrongContentLength = false,
          .compressed = false};
}

// Requests of the Http2ProtocolHandler tests to each route of PipelineRouter(): with bodies, trailers, compressed
// bodies, a wrong content-length, resets, small windows, and a GOAWAY of the client.
std::vector<std::tuple<std::vector<Step>, std::vector<Setting>, std::vector<uint16_t>, ServerSetup>> Seeds() {
  RequestStep compressed = Request(0, 2, {std::string(3000, 'z'), std::string(4000, 'y'), "tail"});
  compressed.compressed = true;
  compressed.contentLength = true;
  RequestStep wrongLength = Request(1, 3, {"abc"});
  wrongLength.wrongContentLength = true;
  RequestStep open = Request(2, 2, {"part"});
  open.endStream = false;
  RequestStep query = Request(0, 0);
  query.query = "a=1&b=%20x";
  const std::vector<std::vector<Step>> stepLists{
      {Request(0, 0), Request(1, 1), Request(2, 2, {"hello", " world"}), Request(3, 0), Request(4, 0),
       Request(0, 3, {"body"}, {{"x-t", "v"}}), query},
      {compressed, wrongLength, open, RstStreamStep{5, 8}, DataStep{5, true, true, 2, "late"}, PingStep{false, 1},
       SettingsStep{true, {}}},
      {Request(1, 2, std::vector<std::string>(5, std::string(4000, 'b'))), PriorityStep{1, 0, 10},
       WindowUpdateStep{0, 1000}, Request(0, 0), GoAwayStep{1, 0, "bye"}},
      {Request(2, 4, {"x"}, {{"x-t", "1"}, {"x-u", "2"}}), RawFrameStep{10, 0, 0, "unknown type"},
       HeadersStep{3, true, false, 0, 0, 16384, {{":method", "GET"}, {":path", "/echo"}}}},
  };
  std::vector<std::tuple<std::vector<Step>, std::vector<Setting>, std::vector<uint16_t>, ServerSetup>> seeds;
  ServerSetup smallLimits = kDefaultSetup;
  smallLimits.maxBodyBytes = 16;
  smallLimits.maxHeaderListSize = 512;
  smallLimits.headerTableSize = 0;
  smallLimits.initialWindowSize = 10;
  smallLimits.maxStreamsPerConnection = 2;
  for (const std::vector<Step>& steps : stepLists) {
    seeds.emplace_back(steps, std::vector<Setting>{}, std::vector<uint16_t>{100, 1, 7}, kDefaultSetup);
    seeds.emplace_back(steps, std::vector<Setting>{{4, 100}, {1, 0}, {5, 20000}}, std::vector<uint16_t>(300, 1),
                       smallLimits);
  }
  // The last stream after the GOAWAY of the server ends with the write of its output, which closes the connection.
  ServerSetup oneStream = kDefaultSetup;
  oneStream.maxStreamsPerConnection = 1;
  seeds.emplace_back(std::vector<Step>{Request(0, 0), WindowUpdateStep{1, 1000}, PingStep{false, 2}},
                     std::vector<Setting>{{4, 0}}, std::vector<uint16_t>{67}, oneStream);
  // SETTINGS_INITIAL_WINDOW_SIZE overflowing the window of a stream given 1 byte of credit, unless the server sent
  // its DATA before (with the second read, not with the first): not sent.
  RequestStep bare = Request(0, 0);
  bare.fields.clear();
  seeds.emplace_back(std::vector<Step>{bare, WindowUpdateStep{1, 1}, SettingsStep{false, {{4, kMaxWindowSize}}}},
                     std::vector<Setting>{{4, 0}}, std::vector<uint16_t>{80},
                     ServerSetup{.maxBodyBytes = 1,
                                 .maxHeaderListSize = 181,
                                 .headerTableSize = 0,
                                 .initialWindowSize = 1,
                                 .maxStreamsPerConnection = 2,
                                 .mergeUnknownRequestHeaders = false,
                                 .enablePriority = false,
                                 .decompressBodies = false});
  return seeds;
}

FUZZ_TEST(Http2PipelineFuzz, SplitReadsServeLikeOneRead)
    .WithDomains(fuzztest::VectorOf(StepDomain()).WithMaxSize(32), fuzztest::VectorOf(SettingDomain()).WithMaxSize(6),
                 fuzztest::VectorOf(fuzztest::InRange<uint16_t>(1, 1024)), ServerSetupDomain())
    .WithSeeds(Seeds);

}  // namespace
}  // namespace aeronet::http2::fuzz
