#include "aeronet/http2-connection.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <new>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/chunk-buffer-pool.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-error-code-name.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg-strings.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/timestring.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/zerocopy-output.hpp"
#include "aeronet/zerocopy.hpp"

namespace aeronet::http2 {

class Http2ConnectionTest {
 public:
  [[nodiscard]] static std::size_t NbOutputBlocks(const Http2Connection& connection) noexcept {
    return connection._outputBlocks.size();
  }

  [[nodiscard]] static std::size_t OutputBufferSize(const Http2Connection& connection) noexcept {
    return connection._outputBuffer.size();
  }

  [[nodiscard]] static std::size_t OutputBufferCapacity(const Http2Connection& connection) noexcept {
    return connection._outputBuffer.capacity();
  }

  [[nodiscard]] static const HpackDynamicTable& EncoderDynamicTable(const Http2Connection& connection) noexcept {
    return connection._hpackEncoder.dynamicTable();
  }

  [[nodiscard]] static const HpackDynamicTable& DecoderDynamicTable(const Http2Connection& connection) noexcept {
    return connection._hpackDecoder.dynamicTable();
  }
};

namespace {

struct WireDecodedHeadersDebug {
  bool foundHeaders{false};
  bool decodeSuccess{false};
  bool hasDate{false};
  vector<std::byte> headerBlockBytes;
  vector<std::pair<std::string, std::string>> headers;
};

[[nodiscard]] WireDecodedHeadersDebug DecodeFirstHeadersFromOutput(std::span<const std::byte> output) {
  HpackDecoder decoder(4096, std::numeric_limits<uint32_t>::max(), true);

  RawBytes headerBlock;
  std::size_t pos = 0;

  while (output.size() - pos >= FrameHeader::kSize) {
    const auto header = ParseFrameHeader(output.subspan(pos));
    const std::size_t totalFrameSize = FrameHeader::kSize + header.length();
    if (output.size() - pos < totalFrameSize) {
      break;
    }

    const auto payload = output.subspan(pos + FrameHeader::kSize, header.length());

    if (header.type() == FrameType::Headers) {
      WireDecodedHeadersDebug dbg;
      dbg.foundHeaders = true;

      HeadersFrame headersFrame;
      uint32_t streamDependency{};
      if (ParseHeadersFrame(header, payload, headersFrame, streamDependency) != FrameParseResult::Ok) {
        return dbg;
      }

      headerBlock.assign(headersFrame.headerBlockFragment());

      // Gather CONTINUATION frames if needed.
      std::size_t nextPos = pos + totalFrameSize;
      bool endHeaders = header.hasFlag(FrameFlags::HeadersEndHeaders);
      while (!endHeaders) {
        if (output.size() - nextPos < FrameHeader::kSize) {
          return dbg;
        }
        const auto contHeader = ParseFrameHeader(output.subspan(nextPos));
        const std::size_t contTotalSize = FrameHeader::kSize + contHeader.length();
        if (output.size() - nextPos < contTotalSize) {
          return dbg;
        }
        if (contHeader.type() != FrameType::Continuation || contHeader.streamId() != header.streamId()) {
          return dbg;
        }

        ContinuationFrame continuation;
        ParseContinuationFrame(contHeader, output.subspan(nextPos + FrameHeader::kSize, contHeader.length()),
                               continuation);
        headerBlock.append(std::span<const std::byte>(continuation.headerBlockFragment));
        endHeaders = continuation.endHeaders;

        nextPos += contTotalSize;
      }

      dbg.headerBlockBytes.assign(headerBlock.begin(), headerBlock.end());

      auto decodeResult = decoder.decode(std::span<const std::byte>(headerBlock));
      dbg.decodeSuccess = decodeResult.isSuccess();
      if (!dbg.decodeSuccess) {
        return dbg;
      }

      const DecodedHeaders& decodedHeaders = decodeResult.decodedHeaders;
      dbg.hasDate = decodedHeaders.headers.contains(http::Date);
      for (std::size_t idx = 0; idx < std::size(kPseudoHeaderNames); ++idx) {
        if (decodedHeaders.hasPseudoHeader(static_cast<PseudoHeader>(idx))) {
          dbg.headers.emplace_back(std::string{kPseudoHeaderNames[idx]},
                                   std::string{decodedHeaders.pseudoHeaders[idx]});
        }
      }
      for (const auto& [name, value] : decodedHeaders.headers) {
        dbg.headers.emplace_back(std::string{name}, std::string{value});
      }
      return dbg;
    }

    pos += totalFrameSize;
  }

  return {};
}

// Helper to create connection preface as bytes
vector<std::byte> MakePreface() {
  vector<std::byte> preface;
  preface.reserve(static_cast<decltype(preface)::size_type>(kConnectionPreface.size()));
  std::ranges::transform(kConnectionPreface, std::back_inserter(preface),
                         [](char ch) { return static_cast<std::byte>(ch); });
  return preface;
}

[[nodiscard]] vector<std::byte> SerializeFrame(FrameHeader header, std::span<const std::byte> payload) {
  vector<std::byte> out;
  out.resize(static_cast<decltype(out)::size_type>(FrameHeader::kSize + payload.size()));
  WriteFrameHeader(out.data(), header);
  std::ranges::copy(payload, out.begin() + static_cast<std::ptrdiff_t>(FrameHeader::kSize));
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

void FeedConnection(Http2Connection& connection, std::span<const std::byte> input) {
  while (!input.empty()) {
    const auto result = connection.processInput(input);
    ASSERT_NE(result.action, Http2Connection::ProcessResult::Action::Error);
    if (result.bytesConsumed == 0) {
      ADD_FAILURE() << "No progress feeding HTTP/2 connection";
      return;
    }
    input = input.subspan(result.bytesConsumed);
  }
}

void PumpOutput(Http2Connection& source, Http2Connection& destination) {
  const auto output = DrainPendingOutput(source);
  if (!output.empty()) {
    FeedConnection(destination, output);
  }
}

void AdvanceToAwaitingSettingsAndDrainSettings(Http2Connection& conn) {
  auto preface = MakePreface();
  (void)conn.processInput(preface);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }
  ASSERT_EQ(conn.state(), ConnectionState::AwaitingSettings);
}

void AdvanceToOpenAndDrainSettingsAck(Http2Connection& conn) {
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  const FrameHeader header(0, FrameType::Settings, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, std::span<const std::byte>{});
  auto res = conn.processInput(bytes);
  ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  ASSERT_EQ(conn.state(), ConnectionState::Open);

  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }
}

// A GET request made of static table fields only, which leave the HPACK decoding state unchanged.
constexpr std::byte kStaticGetRequest[]{std::byte{0x82}, std::byte{0x84}, std::byte{0x87}};  // GET / https

// HEADERS frame of kStaticGetRequest on a stream, without END_STREAM.
[[nodiscard]] vector<std::byte> StaticGetRequestFrame(uint32_t streamId) {
  return SerializeFrame(FrameHeader(static_cast<uint32_t>(sizeof(kStaticGetRequest)), FrameType::Headers,
                                    FrameFlags::HeadersEndHeaders, streamId),
                        kStaticGetRequest);
}

// Open a stream of the client on the server `conn` with kStaticGetRequest, then drain the output.
void OpenClientStream(Http2Connection& conn, uint32_t streamId) {
  FeedConnection(conn, StaticGetRequestFrame(streamId));
  (void)DrainPendingOutput(conn);
}

// The acknowledgement of the SETTINGS of `conn` by its peer.
void AcknowledgeSettings(Http2Connection& conn) {
  FeedConnection(conn, SerializeFrame(FrameHeader(0, FrameType::Settings, FrameFlags::SettingsAck, 0), {}));
}

// Make `conn` a client connection whose server SETTINGS were received and whose own SETTINGS were acknowledged.
void AdvanceClientToOpen(Http2Connection& conn) {
  conn.sendClientPreface();
  (void)DrainPendingOutput(conn);
  FeedConnection(conn, SerializeFrame(FrameHeader(0, FrameType::Settings, FrameFlags::None, 0), {}));
  AcknowledgeSettings(conn);
  (void)DrainPendingOutput(conn);
  ASSERT_EQ(conn.state(), ConnectionState::Open);
}

// The single frame of `output`, with its payload (which points into `output`).
struct SingleFrame {
  FrameHeader header;
  std::span<const std::byte> payload;
};

[[nodiscard]] SingleFrame ParseSingleFrame(std::span<const std::byte> output) {
  EXPECT_GE(output.size(), FrameHeader::kSize);
  if (output.size() < FrameHeader::kSize) {
    return {FrameHeader(0, FrameType::Data, FrameFlags::None, 0), {}};
  }
  const FrameHeader header = ParseFrameHeader(output);
  EXPECT_EQ(output.size(), FrameHeader::kSize + header.length());
  return {header, output.subspan(FrameHeader::kSize)};
}

// Its payload would point into a destroyed output.
SingleFrame ParseSingleFrame(vector<std::byte>&& output) = delete;

// The GOAWAY frame that `output` must be made of (its debug data points into `output`).
[[nodiscard]] GoAwayFrame ParseSingleGoAway(std::span<const std::byte> output) {
  const SingleFrame frame = ParseSingleFrame(output);
  EXPECT_EQ(frame.header.type(), FrameType::GoAway);
  GoAwayFrame goAway{};
  EXPECT_EQ(ParseGoAwayFrame(frame.payload, goAway), FrameParseResult::Ok);
  return goAway;
}

// Its debug data would point into a destroyed output.
GoAwayFrame ParseSingleGoAway(vector<std::byte>&& output) = delete;

// SETTINGS frame with a single SETTINGS_ENABLE_PUSH entry.
[[nodiscard]] vector<std::byte> MakeEnablePushSettingsFrame(std::byte value) {
  const std::byte entry[]{
      std::byte{0x00}, std::byte{0x02},                          // SETTINGS_ENABLE_PUSH
      std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, value,  // value
  };

  const FrameHeader header(static_cast<uint32_t>(sizeof(entry)), FrameType::Settings, FrameFlags::None, 0);
  return SerializeFrame(header, entry);
}

constexpr auto kClosedStreamsMaxRetainedForTest = 16U;
constexpr auto kSkippedStreamIdRangesMaxRetainedForTest = 16U;

// ============================
// Connection State Tests
// ============================

TEST(Http2Connection, InitialState) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  EXPECT_EQ(conn.state(), ConnectionState::AwaitingPreface);
  EXPECT_FALSE(conn.isOpen());
  EXPECT_FALSE(conn.canCreateStreams());
  EXPECT_EQ(conn.activeStreamCount(), 0);
  EXPECT_EQ(conn.lastPeerStreamId(), 0);
  EXPECT_EQ(conn.lastLocalStreamId(), 0);
}

// ============================
// Connection Preface Tests
// ============================

TEST(Http2Connection, ProcessValidPreface) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  auto preface = MakePreface();
  auto result = conn.processInput(preface);

  EXPECT_EQ(result.action, Http2Connection::ProcessResult::Action::OutputReady);
  EXPECT_EQ(result.bytesConsumed, preface.size());
  EXPECT_EQ(conn.state(), ConnectionState::AwaitingSettings);
}

TEST(Http2Connection, ProcessPartialPreface) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  auto preface = MakePreface();
  // Only send half of the preface
  auto result = conn.processInput(std::span<const std::byte>(preface.data(), preface.size() / 2));

  EXPECT_EQ(result.action, Http2Connection::ProcessResult::Action::Continue);
  EXPECT_EQ(result.bytesConsumed, 0);
  EXPECT_EQ(conn.state(), ConnectionState::AwaitingPreface);
}

TEST(Http2Connection, ProcessInvalidPreface) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  std::byte invalidPreface[24]{};  // All zeros
  auto result = conn.processInput(invalidPreface);

  EXPECT_EQ(result.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(result.errorCode, ErrorCode::ProtocolError);
}

// ============================
// Settings Exchange Tests
// ============================

TEST(Http2Connection, ServerSendsSettingsAfterPreface) {
  Http2Config config;
  config.maxConcurrentStreams = 50;
  config.initialWindowSize = 32768;

  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  auto preface = MakePreface();
  (void)conn.processInput(std::span<const std::byte>(preface.data(), preface.size()));

  // Server should have sent SETTINGS
  auto pendingOutput = conn.getPendingOutput();
  EXPECT_FALSE(pendingOutput.empty());

  // First frame should be SETTINGS
  if (pendingOutput.size() >= FrameHeader::kSize) {
    FrameHeader header = ParseFrameHeader(pendingOutput);
    EXPECT_EQ(header.type(), FrameType::Settings);
    EXPECT_EQ(header.streamId(), 0U);
  }
}

// ============================
// Output Buffer Tests
// ============================

TEST(Http2Connection, ClientCanCreateStreamBeforeServerSettings) {
  // RFC 9113 §3.4: a client may send requests immediately after its connection preface, without waiting
  // for the server's SETTINGS (the peer settings hold the RFC defaults until they arrive).
  Http2Config config;
  Http2Connection client(config, false);
  RecordingEventSink clientSink(client);

  EXPECT_FALSE(client.canCreateStreams());  // preface not sent yet
  client.sendClientPreface();
  EXPECT_TRUE(client.canCreateStreams());

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":method", "GET"));
  headers.append(MakeHttp1HeaderLine(":scheme", "http"));
  headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
  headers.append(MakeHttp1HeaderLine(":path", "/"));
  EXPECT_EQ(client.sendHeaders(1, http::StatusCode{}, HeadersView(headers), true), ErrorCode::NoError);
}

TEST(Http2Connection, SequentialExchangesReleaseActiveStreamsOnBothSides) {
  // A full request/response exchange (client HEADERS+END_STREAM, server HEADERS + DATA+END_STREAM) must
  // drop the active-stream count back to zero on BOTH sides -- including the server, whose stream reaches
  // the Closed state through the *send* path (send END_STREAM while half-closed remote).
  Http2Config config;
  Http2Connection server(config, true);
  Http2Connection client(config, false);
  RecordingEventSink clientSink(client);

  client.sendClientPreface();
  const auto pump = [&] {
    for (int iter = 0; iter < 8 && (client.hasPendingOutput() || server.hasPendingOutput()); ++iter) {
      if (client.hasPendingOutput()) {
        PumpOutput(client, server);
      }
      if (server.hasPendingOutput()) {
        PumpOutput(server, client);
      }
    }
  };
  pump();
  ASSERT_TRUE(client.isOpen());
  ASSERT_TRUE(server.isOpen());

  for (uint32_t streamId = 1; streamId <= 5; streamId += 2) {
    RawChars reqHeaders;
    reqHeaders.append(MakeHttp1HeaderLine(":method", "GET"));
    reqHeaders.append(MakeHttp1HeaderLine(":scheme", "http"));
    reqHeaders.append(MakeHttp1HeaderLine(":authority", "example.com"));
    reqHeaders.append(MakeHttp1HeaderLine(":path", "/"));
    ASSERT_EQ(client.sendHeaders(streamId, http::StatusCode{}, HeadersView(reqHeaders), true), ErrorCode::NoError);
    pump();

    // Still open, or never opened: nothing to finalize.
    EXPECT_FALSE(server.finalizeSendClosedStream(streamId));
    EXPECT_FALSE(server.finalizeSendClosedStream(streamId + 1000U));

    ASSERT_EQ(server.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
    static constexpr std::byte body[]{std::byte{'b'}, std::byte{'o'}, std::byte{'d'}, std::byte{'y'}};
    ASSERT_EQ(server.sendData(streamId, body, true), ErrorCode::NoError);
    // The server stream reached Closed through the send path, outside frame processing: its lifecycle
    // must be finalized explicitly (the server's protocol handler does this for deferred completions).
    EXPECT_EQ(server.activeStreamCount(), 1U);
    EXPECT_TRUE(server.finalizeSendClosedStream(streamId));
    pump();

    EXPECT_EQ(client.activeStreamCount(), 0U) << "client leaks streams after exchange on stream " << streamId;
    EXPECT_EQ(server.activeStreamCount(), 0U) << "server leaks streams after exchange on stream " << streamId;
  }
}

// HttpRequest accepts the connection-specific fields for HTTP/1.1. Sent over HTTP/2, they would make the message
// malformed (RFC 9113 §8.2.2): the server would reset the stream instead of delivering its field blocks.
TEST(Http2Connection, SendRequestHeadersDropsConnectionSpecificFields) {
  Http2Config config;
  Http2Connection server(config, true);
  Http2Connection client(config, false);
  RecordingEventSink serverSink(server);

  int fieldBlocks = 0;
  serverSink.onHeadersDecodedFn = [&fieldBlocks](uint32_t, const SvToSvMap& headers, bool endStream) {
    ++fieldBlocks;
    if (endStream) {
      EXPECT_EQ(headers.size(), 1U);
      EXPECT_TRUE(headers.contains("x-trailer"));
    } else {
      EXPECT_EQ(headers.size(), 6U);  // the 4 pseudo-header fields, te and x-kept
      EXPECT_TRUE(headers.contains("te"));
      EXPECT_TRUE(headers.contains("x-kept"));
    }
  };

  client.sendClientPreface();
  PumpOutput(client, server);
  PumpOutput(server, client);
  PumpOutput(client, server);
  ASSERT_TRUE(server.isOpen());

  RawChars head;
  head.append(MakeHttp1HeaderLine("host", "example.com"));
  head.append(MakeHttp1HeaderLine("connection", "close"));
  head.append(MakeHttp1HeaderLine("keep-alive", "timeout=5"));
  head.append(MakeHttp1HeaderLine("proxy-connection", "keep-alive"));
  head.append(MakeHttp1HeaderLine("transfer-encoding", "chunked"));
  head.append(MakeHttp1HeaderLine("upgrade", "websocket"));
  head.append(MakeHttp1HeaderLine("te", "trailers"));
  head.append(MakeHttp1HeaderLine("x-kept", "1"));
  ASSERT_EQ(client.sendRequestHeaders(1, http::Method::POST, true, "/upload", "example.com", HeadersView(head), false),
            ErrorCode::NoError);

  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("connection", "close"));
  trailers.append(MakeHttp1HeaderLine("te", "gzip"));
  trailers.append(MakeHttp1HeaderLine("x-trailer", "t"));
  ASSERT_EQ(client.sendRequestHeaders(1, http::Method::POST, true, {}, {}, HeadersView(trailers), true),
            ErrorCode::NoError);

  PumpOutput(client, server);
  EXPECT_EQ(fieldBlocks, 2);
}

// The client sends :path without indexing by default, like nghttp2: the distinct paths of an API client would otherwise
// each be a dynamic table insertion, evicting the fields that repeat. Http2Config::indexRequestPath indexes it: a path
// sent again is then an index. Besides it, only :authority is indexed here (GET and https are in the static table).
TEST(Http2Connection, SendRequestHeadersIndexesPathOnlyWhenConfigured) {
  static constexpr std::string_view kPath = "/api/v1/orders/123456";
  for (const bool indexRequestPath : {false, true}) {
    Http2Config config;
    config.withIndexRequestPath(indexRequestPath);
    Http2Connection server(config, true);
    Http2Connection client(config, false);
    RecordingEventSink serverSink(server);

    vector<std::string> paths;
    serverSink.onHeadersDecodedFn = [&paths](uint32_t, const SvToSvMap& headers, bool) {
      const auto it = headers.find(http::PseudoHeaderPath);
      ASSERT_NE(it, headers.end());
      paths.emplace_back(it->second);
    };

    client.sendClientPreface();
    PumpOutput(client, server);
    PumpOutput(server, client);
    PumpOutput(client, server);

    for (const uint32_t streamId : {1U, 3U}) {
      ASSERT_EQ(client.sendRequestHeaders(streamId, http::Method::GET, true, kPath, "example.com", HeadersView{}, true),
                ErrorCode::NoError);
      PumpOutput(client, server);
    }

    EXPECT_EQ(paths, (vector<std::string>{std::string(kPath), std::string(kPath)}));
    const std::size_t expectedEntries = indexRequestPath ? 2U : 1U;
    EXPECT_EQ(Http2ConnectionTest::EncoderDynamicTable(client).entryCount(), expectedEntries);
    EXPECT_EQ(Http2ConnectionTest::DecoderDynamicTable(server).entryCount(), expectedEntries);
  }
}

// Not reserved or forbidden in the trailers, these fields may be set for HTTP/1.1. Sent over HTTP/2, they would make
// the response malformed (RFC 9113 §8.2.2).
TEST(Http2Connection, SendHeadersDropsConnectionSpecificFields) {
  Http2Config config;
  Http2Connection server(config, true);
  Http2Connection client(config, false);
  RecordingEventSink clientSink(client);

  int fieldBlocks = 0;
  clientSink.onHeadersDecodedFn = [&fieldBlocks](uint32_t, const SvToSvMap& headers, bool endStream) {
    ++fieldBlocks;
    if (endStream) {
      EXPECT_TRUE(headers.empty());
    } else {
      EXPECT_EQ(headers.size(), 3U);  // :status, x-kept and x-global
      EXPECT_TRUE(headers.contains("x-kept"));
      EXPECT_TRUE(headers.contains("x-global"));
    }
  };

  client.sendClientPreface();
  PumpOutput(client, server);
  PumpOutput(server, client);
  PumpOutput(client, server);
  ASSERT_EQ(client.sendRequestHeaders(1, http::Method::GET, true, "/", "example.com", HeadersView{}, true),
            ErrorCode::NoError);
  PumpOutput(client, server);

  RawChars head;
  head.append(MakeHttp1HeaderLine("proxy-connection", "keep-alive"));
  head.append(MakeHttp1HeaderLine("x-kept", "1"));
  const ConcatenatedHeaders globalHeaders{{"x-global: 1"}};
  ASSERT_EQ(server.sendHeaders(1, http::StatusCodeOK, HeadersView(head), false, &globalHeaders), ErrorCode::NoError);

  // Trailers holding nothing else still end the stream.
  RawChars trailers;
  trailers.append(MakeHttp1HeaderLine("connection", "close"));
  trailers.append(MakeHttp1HeaderLine("upgrade", "websocket"));
  ASSERT_EQ(server.sendHeaders(1, http::StatusCode{}, HeadersView(trailers), true), ErrorCode::NoError);

  PumpOutput(server, client);
  EXPECT_EQ(fieldBlocks, 2);
  EXPECT_TRUE(client.isOpen());
}

TEST(Http2Connection, ServerCannotCreateStreamBeforeSettings) {
  Http2Config config;
  Http2Connection server(config, true);
  // The client-side allowance must not leak into server mode: a server never creates streams before the
  // connection is fully established.
  EXPECT_FALSE(server.canCreateStreams());
}

TEST(Http2Connection, OnOutputWritten) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  auto preface = MakePreface();
  (void)conn.processInput(std::span<const std::byte>(preface.data(), preface.size()));

  EXPECT_TRUE(conn.hasPendingOutput());

  auto output = conn.getPendingOutput();
  std::size_t outputSize = output.size();

  conn.onOutputWritten(outputSize);

  EXPECT_FALSE(conn.hasPendingOutput());
}

TEST(Http2Connection, InputPausesAtOutputHighWaterMarkUntilSlowReaderDrains) {
  Http2Connection connection(Http2Config(), true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  RawBytes input;
  WritePingFrame(input, PingFrame{});
  WritePingFrame(input, PingFrame{});
  const auto bytes = std::span<const std::byte>(input.data(), input.size());
  static constexpr uint32_t kPingFrameSize = FrameHeader::kSize + 8U;

  const auto first = connection.processInput(bytes, kPingFrameSize);
  EXPECT_EQ(first.bytesConsumed, kPingFrameSize);
  EXPECT_EQ(connection.pendingOutputSize(), kPingFrameSize);

  const auto stalled = connection.processInput(bytes.subspan(first.bytesConsumed), kPingFrameSize);
  EXPECT_EQ(stalled.bytesConsumed, 0U);
  EXPECT_EQ(connection.pendingOutputSize(), kPingFrameSize);

  connection.onOutputWritten(kPingFrameSize);
  const auto resumed = connection.processInput(bytes.subspan(first.bytesConsumed), kPingFrameSize);
  EXPECT_EQ(resumed.bytesConsumed, kPingFrameSize);
  EXPECT_EQ(connection.pendingOutputSize(), kPingFrameSize);
}

TEST(Http2Connection, SmallResponsesShareOneOutputFragment) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  static constexpr std::byte kBody[]{std::byte{'p'}, std::byte{'o'}, std::byte{'n'}, std::byte{'g'}};
  for (const uint32_t streamId : {1U, 3U}) {
    ASSERT_EQ(connection.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
    RawBytes owner(sizeof(kBody));
    owner.unchecked_append(kBody);
    ASSERT_EQ(connection.sendData(streamId, std::move(owner), 0, sizeof(kBody), true), ErrorCode::NoError);
  }

  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 1U);

  const auto wire = std::as_bytes(std::span(*fragments.data()));
  std::size_t pos = 0;
  for (const uint32_t streamId : {1U, 3U}) {
    const FrameHeader headers = ParseFrameHeader(wire.subspan(pos));
    EXPECT_EQ(headers.type(), FrameType::Headers);
    EXPECT_EQ(headers.streamId(), streamId);
    pos += FrameHeader::kSize + headers.length();

    const FrameHeader data = ParseFrameHeader(wire.subspan(pos));
    EXPECT_EQ(data.type(), FrameType::Data);
    EXPECT_EQ(data.streamId(), streamId);
    EXPECT_EQ(data.flags(), FrameFlags::DataEndStream);
    ASSERT_EQ(data.length(), sizeof(kBody));
    EXPECT_TRUE(std::ranges::equal(wire.subspan(pos + FrameHeader::kSize, data.length()), kBody));
    pos += FrameHeader::kSize + data.length();
  }
  EXPECT_EQ(pos, wire.size());
}

// The response fields whose value varies (content-length, etag...) are not added to the dynamic table, which keeps the
// fields that repeat: the others, and the global headers.
TEST(Http2Connection, ResponseFieldsWithVaryingValuesAreNotIndexed) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  const ConcatenatedHeaders globalHeaders{{"x-global: gvalue"}};
  for (const uint32_t streamId : {1U, 3U, 5U}) {
    const std::string id = std::to_string(streamId);
    RawChars headers;
    headers.append(MakeHttp1HeaderLine(http::ContentType, "text/plain"));
    headers.append(MakeHttp1HeaderLine(http::ContentLength, id));
    headers.append(MakeHttp1HeaderLine(http::ETag, id));
    headers.append(MakeHttp1HeaderLine(http::LastModified, id));
    headers.append(MakeHttp1HeaderLine(http::Location, "/" + id));
    headers.append(MakeHttp1HeaderLine(http::SetCookie, "session=" + id));
    ASSERT_EQ(connection.sendHeaders(streamId, http::StatusCodeOK, HeadersView(headers), true, &globalHeaders),
              ErrorCode::NoError);

    const HpackDynamicTable& table = Http2ConnectionTest::EncoderDynamicTable(connection);
    ASSERT_EQ(table.entryCount(), 2U);
    EXPECT_EQ(table[0].name(), "x-global");
    EXPECT_EQ(table[1].name(), http::ContentType);
  }
}

// A peer that never lets the output drain completely must not make the output grow forever: written blocks are erased
// as it goes, and so are the written bytes of the output buffer (kept across the blocks), without changing the bytes
// sent. Each write leaves pending the end of the output buffer and a whole block (first half), or one byte of a block.
TEST(Http2Connection, OutputQueueStaysBoundedWhenNeverFullyDrained) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);
  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(connection);

  constexpr std::size_t kNbSteps = 2000;
  constexpr std::size_t kInlineSize = 100;  // copied in the output buffer, beside its frame header
  // Above the inline copy size: each such DATA payload is its own output block.
  constexpr std::size_t kBlockSize = 2048;

  RawBytes windowUpdates;
  WriteWindowUpdateFrame(windowUpdates, 0, static_cast<uint32_t>(kNbSteps * (kInlineSize + kBlockSize)));
  WriteWindowUpdateFrame(windowUpdates, 1, static_cast<uint32_t>(kNbSteps * (kInlineSize + kBlockSize)));
  FeedConnection(connection, windowUpdates);

  std::string expectedPayload;
  std::string wire;
  std::string pending;
  StringViewBuffer fragments;
  std::size_t maxNbOutputBlocks = 0;
  std::size_t maxOutputBufferSize = 0;
  for (std::size_t step = 0; step < kNbSteps; ++step) {
    std::byte inlineData[kInlineSize]{};
    std::ranges::fill(inlineData, static_cast<std::byte>(step));
    expectedPayload.append(kInlineSize, static_cast<char>(step));
    ASSERT_EQ(connection.sendData(1, inlineData, false), ErrorCode::NoError);

    RawBytes owner(kBlockSize);
    owner.setSize(kBlockSize);
    std::ranges::fill(owner, static_cast<std::byte>(step + 128U));
    expectedPayload.append(kBlockSize, static_cast<char>(step + 128U));
    ASSERT_EQ(connection.sendData(1, std::move(owner), 0, kBlockSize, false), ErrorCode::NoError);
    maxOutputBufferSize = std::max(maxOutputBufferSize, Http2ConnectionTest::OutputBufferSize(connection));

    connection.getPendingOutputFragments(fragments);
    pending.clear();
    for (const std::string_view fragment : fragments) {
      pending.append(fragment);
    }
    const std::size_t nbKept = step < kNbSteps / 2 ? 20U + FrameHeader::kSize + kBlockSize : 1U;
    wire.append(pending, 0, pending.size() - nbKept);
    connection.onOutputWritten(pending.size() - nbKept);
    EXPECT_EQ(connection.pendingOutputSize(), nbKept);
    maxNbOutputBlocks = std::max(maxNbOutputBlocks, Http2ConnectionTest::NbOutputBlocks(connection));
  }
  // Without erasing the written blocks, the queue would hold one entry per sent DATA block.
  EXPECT_LT(maxNbOutputBlocks, 64U);
  // Without erasing the written bytes of the output buffer, it would hold all the inline DATA frames of the first half.
  EXPECT_LT(maxOutputBufferSize, 32UL * 1024);

  connection.getPendingOutputFragments(fragments);
  for (const std::string_view fragment : fragments) {
    wire.append(fragment);
  }
  connection.onOutputWritten(connection.pendingOutputSize());
  EXPECT_FALSE(connection.hasPendingOutput());

  std::string payload;
  for (std::size_t pos = 0; pos < wire.size();) {
    ASSERT_GE(wire.size() - pos, FrameHeader::kSize);
    const FrameHeader header =
        ParseFrameHeader(std::as_bytes(std::span<const char>(wire.data() + pos, FrameHeader::kSize)));
    ASSERT_EQ(header.type(), FrameType::Data);
    ASSERT_EQ(header.streamId(), 1U);
    pos += FrameHeader::kSize;
    payload.append(wire, pos, header.length());
    pos += header.length();
  }
  EXPECT_EQ(payload, expectedPayload);
}

// DATA payloads of up to 1024 bytes are copied beside their frame header in the output buffer, larger ones are queued
// in their own block.
TEST(Http2Connection, SmallDataPayloadsAreCopiedInTheOutputBuffer) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  StringViewBuffer fragments;
  for (const std::size_t payloadSize : {1U, 1024U, 1025U}) {
    ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
    (void)DrainPendingOutput(connection);
    const std::string payload(payloadSize, 'p');
    ASSERT_EQ(connection.sendData(1, std::as_bytes(std::span(payload)), false), ErrorCode::NoError);
    connection.getPendingOutputFragments(fragments);
    EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), payloadSize <= 1024U ? 0U : 1U);
    std::string output;
    for (const std::string_view fragment : fragments) {
      output.append(fragment);
    }
    ASSERT_EQ(output.size(), FrameHeader::kSize + payloadSize);
    EXPECT_EQ(output.substr(FrameHeader::kSize), payload);
    connection.onOutputWritten(connection.pendingOutputSize());
    EXPECT_FALSE(connection.hasPendingOutput());
  }
}

// The output buffer keeps the capacity of its largest batch of frames: the periodic reclaim halves it while it is
// mostly unused, never while output is pending.
TEST(Http2Connection, ReclaimOutputBufferMemoryHalvesItsCapacityOnceWritten) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  static constexpr uint32_t kNbStreams = 60;
  const std::string payload(1024, 'p');
  for (uint32_t streamId = 1; streamId < 2U * kNbStreams; streamId += 2) {
    ASSERT_EQ(connection.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
    ASSERT_EQ(connection.sendData(streamId, std::as_bytes(std::span(payload)), true), ErrorCode::NoError);
  }
  EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 0U);
  const std::size_t peakCapacity = Http2ConnectionTest::OutputBufferCapacity(connection);
  ASSERT_GE(peakCapacity, kNbStreams * payload.size());

  // Nothing is reclaimed while output is pending.
  connection.onOutputWritten(connection.pendingOutputSize() - 1U);
  connection.reclaimOutputBufferMemory();
  EXPECT_EQ(Http2ConnectionTest::OutputBufferCapacity(connection), peakCapacity);

  connection.onOutputWritten(1U);
  EXPECT_FALSE(connection.hasPendingOutput());
  std::size_t capacity = peakCapacity;
  for (int sweep = 0; sweep < 3; ++sweep) {
    connection.reclaimOutputBufferMemory();
    EXPECT_EQ(Http2ConnectionTest::OutputBufferCapacity(connection), capacity / 2U);
    capacity /= 2U;
  }

  // The buffer still serves the next frames.
  ASSERT_EQ(connection.sendHeaders((2U * kNbStreams) + 1U, http::StatusCodeOK, HeadersView{}, true),
            ErrorCode::NoError);
  EXPECT_TRUE(connection.hasPendingOutput());
}

// Owned DATA does not take over the output buffer: the frames queued after it are written in the same buffer, whose
// allocation is reused by the next responses once the output is written.
TEST(Http2Connection, OutputBufferIsKeptAcrossOwnedDataBlocks) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  constexpr std::size_t kPayloadSize = 2048;  // above the inline copy size: each payload is its own output block
  StringViewBuffer fragments;
  const char* pOutputBuffer = nullptr;
  for (uint32_t streamId = 1; streamId < 12; streamId += 4) {
    const char* payloads[2]{};
    for (const uint32_t responseIndex : {0U, 1U}) {
      const uint32_t responseStreamId = streamId + (2U * responseIndex);
      ASSERT_EQ(connection.sendHeaders(responseStreamId, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
      RawBytes owner(kPayloadSize);
      owner.setSize(kPayloadSize);
      std::ranges::fill(owner, static_cast<std::byte>(responseStreamId));
      payloads[responseIndex] = reinterpret_cast<const char*>(owner.data());
      ASSERT_EQ(connection.sendData(responseStreamId, std::move(owner), 0, kPayloadSize, true), ErrorCode::NoError);
    }

    // HEADERS, then the DATA frame header and payload of each response.
    connection.getPendingOutputFragments(fragments);
    ASSERT_EQ(fragments.size(), 6U);
    EXPECT_EQ(fragments.data()[0].data() + fragments.data()[0].size(), fragments.data()[3].data());
    EXPECT_EQ(fragments.data()[2].data(), payloads[0]);
    EXPECT_EQ(fragments.data()[5].data(), payloads[1]);
    for (const uint32_t headersPos : {0U, 3U}) {
      const FrameHeader headers = ParseFrameHeader(std::as_bytes(std::span(fragments.data()[headersPos])));
      EXPECT_EQ(headers.type(), FrameType::Headers);
      EXPECT_EQ(headers.streamId(), streamId + (headersPos == 0 ? 0U : 2U));
      EXPECT_EQ(fragments.data()[headersPos].size(), FrameHeader::kSize + headers.length());
    }
    if (pOutputBuffer != nullptr) {
      EXPECT_EQ(fragments.data()[0].data(), pOutputBuffer);
    }
    pOutputBuffer = fragments.data()[0].data();

    connection.onOutputWritten(connection.pendingOutputSize());
    EXPECT_FALSE(connection.hasPendingOutput());
  }
}

// While output is pending, the written bytes of the output buffer are erased once they are at least half of it (and 16
// KiB), so that each byte is moved at most once on average.
TEST(Http2Connection, WrittenOutputBufferBytesAreErasedOnceHalfOfIt) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);
  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(connection);

  constexpr std::size_t kNbFrames = 400;
  constexpr std::size_t kInlineSize = 100;  // copied in the output buffer, beside its frame header
  constexpr std::size_t kFrameSize = FrameHeader::kSize + kInlineSize;
  constexpr std::size_t kBufferSize = kNbFrames * kFrameSize;

  for (std::size_t frameIndex = 0; frameIndex < kNbFrames; ++frameIndex) {
    std::byte inlineData[kInlineSize]{};
    std::ranges::fill(inlineData, static_cast<std::byte>(frameIndex));
    ASSERT_EQ(connection.sendData(1, inlineData, false), ErrorCode::NoError);
  }
  ASSERT_EQ(Http2ConnectionTest::OutputBufferSize(connection), kBufferSize);
  ASSERT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 0U);

  std::string wire;
  const auto write = [&](std::size_t nbBytes) {
    const auto output = connection.getPendingOutput();
    ASSERT_GE(output.size(), nbBytes);
    wire.append(reinterpret_cast<const char*>(output.data()), nbBytes);
    connection.onOutputWritten(nbBytes);
  };

  // More than 16 KiB written, but less than half of the buffer: kept.
  constexpr std::size_t kFirstWrite = (kBufferSize / 2) - 100U;
  static_assert(kFirstWrite >= 16UL * 1024);
  write(kFirstWrite);
  EXPECT_EQ(Http2ConnectionTest::OutputBufferSize(connection), kBufferSize);
  EXPECT_EQ(connection.pendingOutputSize(), kBufferSize - kFirstWrite);

  // Half of the buffer written: erased, the pending bytes moving to its front.
  write(100U);
  EXPECT_EQ(Http2ConnectionTest::OutputBufferSize(connection), kBufferSize / 2);
  EXPECT_EQ(connection.pendingOutputSize(), kBufferSize / 2);

  write(connection.pendingOutputSize());
  EXPECT_FALSE(connection.hasPendingOutput());
  EXPECT_EQ(Http2ConnectionTest::OutputBufferSize(connection), 0U);

  ASSERT_EQ(wire.size(), kBufferSize);
  for (std::size_t frameIndex = 0; frameIndex < kNbFrames; ++frameIndex) {
    const std::size_t pos = frameIndex * kFrameSize;
    const FrameHeader header =
        ParseFrameHeader(std::as_bytes(std::span<const char>(wire.data() + pos, FrameHeader::kSize)));
    ASSERT_EQ(header.type(), FrameType::Data);
    ASSERT_EQ(header.length(), kInlineSize);
    ASSERT_EQ(std::string_view(wire).substr(pos + FrameHeader::kSize, kInlineSize),
              std::string(kInlineSize, static_cast<char>(frameIndex)));
  }
}

// The frames of the output buffer and the blocks queued between them are sent in their queuing order, whatever the
// size of the writes, except the WINDOW_UPDATE frame (see WindowUpdatesAreSentAheadOfTheQueuedOutput).
TEST(Http2Connection, BufferedFramesAndBlocksAreSentInQueuingOrderThroughSmallWrites) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  constexpr std::size_t kSmallBlockSize = 1000;
  constexpr std::size_t kInlineSize = 100;
  constexpr std::size_t kLargeBlockSize = 20000;  // two DATA frames
  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  RawBytes smallOwner(kSmallBlockSize);
  smallOwner.setSize(kSmallBlockSize);
  std::ranges::fill(smallOwner, std::byte{'A'});
  ASSERT_EQ(connection.sendData(1, std::move(smallOwner), 0, kSmallBlockSize, false), ErrorCode::NoError);
  connection.sendPing(PingFrame{{std::byte{'p'}}, false});
  std::byte inlineData[kInlineSize]{};
  std::ranges::fill(inlineData, std::byte{'b'});
  ASSERT_EQ(connection.sendData(1, inlineData, false), ErrorCode::NoError);
  RawBytes largeOwner(kLargeBlockSize);
  largeOwner.setSize(kLargeBlockSize);
  std::ranges::fill(largeOwner, std::byte{'C'});
  ASSERT_EQ(connection.sendData(1, std::move(largeOwner), 0, kLargeBlockSize, true), ErrorCode::NoError);
  connection.sendWindowUpdate(0, 1000);

  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  std::string expected;
  for (const std::string_view fragment : fragments) {
    expected.append(fragment);
  }
  ASSERT_EQ(expected.size(), connection.pendingOutputSize());

  std::string wire;
  while (connection.hasPendingOutput()) {
    const auto output = connection.getPendingOutput();
    ASSERT_FALSE(output.empty());
    const std::size_t nbWritten = std::min<std::size_t>(output.size(), 7U);
    wire.append(reinterpret_cast<const char*>(output.data()), nbWritten);
    connection.onOutputWritten(nbWritten);
  }
  EXPECT_EQ(wire, expected);

  struct ExpectedFrame {
    std::size_t length;
    FrameType type;
    char payloadChar;
  };
  const uint32_t maxFrameSize = connection.peerSettings().maxFrameSize;
  const ExpectedFrame expectedFrames[]{
      {0, FrameType::Headers, 0},
      {kSmallBlockSize, FrameType::Data, 'A'},
      {8, FrameType::Ping, 0},
      {kInlineSize, FrameType::Data, 'b'},
      {maxFrameSize, FrameType::Data, 'C'},
      {4, FrameType::WindowUpdate, 0},
      {kLargeBlockSize - maxFrameSize, FrameType::Data, 'C'},
  };
  std::size_t pos = 0;
  for (const ExpectedFrame& expectedFrame : expectedFrames) {
    ASSERT_GE(wire.size() - pos, FrameHeader::kSize);
    const FrameHeader header =
        ParseFrameHeader(std::as_bytes(std::span<const char>(wire.data() + pos, FrameHeader::kSize)));
    EXPECT_EQ(header.type(), expectedFrame.type);
    pos += FrameHeader::kSize;
    ASSERT_LE(header.length(), wire.size() - pos);
    if (expectedFrame.payloadChar != 0) {
      EXPECT_EQ(header.length(), expectedFrame.length);
      EXPECT_EQ(std::string_view(wire).substr(pos, header.length()),
                std::string(expectedFrame.length, expectedFrame.payloadChar));
    }
    pos += header.length();
  }
  EXPECT_EQ(pos, wire.size());
}

namespace {

// The pending output is unchanged until this position: the transport may already have encrypted these bytes in a TLS
// record which waits for the socket.
constexpr std::size_t kUnchangedOutputBytes = 16UL * 1024;

constexpr std::size_t kWindowUpdateFrameSize = FrameHeader::kSize + sizeof(uint32_t);

[[nodiscard]] std::string PendingOutput(const Http2Connection& connection) {
  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  std::string output;
  for (const std::string_view fragment : fragments) {
    output.append(fragment);
  }
  EXPECT_EQ(output.size(), connection.pendingOutputSize());
  return output;
}

struct WireFrame {
  FrameHeader header;
  std::size_t pos;
};

// The frames of 'wire', which holds only whole ones.
[[nodiscard]] vector<WireFrame> ParseWire(std::string_view wire) {
  vector<WireFrame> frames;
  std::size_t pos = 0;
  while (wire.size() - pos >= FrameHeader::kSize) {
    const FrameHeader header = ParseFrameHeader(std::as_bytes(std::span(wire.substr(pos, FrameHeader::kSize))));
    frames.push_back({header, pos});
    pos += FrameHeader::kSize + header.length();
    if (pos > wire.size()) {
      ADD_FAILURE() << "the last frame is truncated";
      return frames;
    }
  }
  EXPECT_EQ(pos, wire.size());
  return frames;
}

[[nodiscard]] uint32_t WindowUpdateIncrement(std::string_view wire, const WireFrame& frame) {
  WindowUpdateFrame update{};
  EXPECT_EQ(ParseWindowUpdateFrame(
                std::as_bytes(std::span(wire.substr(frame.pos + FrameHeader::kSize, frame.header.length()))), update),
            FrameParseResult::Ok);
  return update.windowSizeIncrement;
}

// Opens the response of stream 1 on a server connection, with enough credit for 'bodySize' bytes, and writes its
// HEADERS.
void StartResponseWithCredit(Http2Connection& connection, std::size_t bodySize) {
  AdvanceToOpenAndDrainSettingsAck(connection);
  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  RawBytes windowUpdates;
  WriteWindowUpdateFrame(windowUpdates, 0, static_cast<uint32_t>(bodySize));
  WriteWindowUpdateFrame(windowUpdates, 1, static_cast<uint32_t>(bodySize));
  FeedConnection(connection, windowUpdates);
  (void)DrainPendingOutput(connection);
}

void SendOwnedData(Http2Connection& connection, uint32_t streamId, std::string_view data, bool endStream) {
  RawBytes owner(std::as_bytes(std::span(data)));
  const std::size_t size = owner.size();
  ASSERT_EQ(connection.sendData(streamId, std::move(owner), 0, size, endStream), ErrorCode::NoError);
}

}  // namespace

// The peer may wait for credit to send a request body while it reads a large response slowly: the WINDOW_UPDATE frames
// are sent between two DATA frames of the response, whose payload does not move. The output that the transport may have
// encrypted already does not change.
TEST(Http2Connection, WindowUpdatesAreSentAheadOfTheQueuedOutput) {
  Http2Connection connection(Http2Config{}, true);
  constexpr std::size_t kBodySize = 1000000;
  StartResponseWithCredit(connection, kBodySize);
  std::string body(kBodySize, '\0');
  for (std::size_t pos = 0; pos < kBodySize; ++pos) {
    body[pos] = static_cast<char>(pos % 251U);
  }
  SendOwnedData(connection, 1, body, true);
  const std::size_t maxFrameSize = connection.peerSettings().maxFrameSize;
  const std::size_t maxWireFrameSize = FrameHeader::kSize + maxFrameSize;

  // Part of the first frame is written: the first boundary beyond the next 16 KiB is the end of the second frame.
  std::string wire = PendingOutput(connection).substr(0, 100);
  connection.onOutputWritten(100);
  const std::string before = PendingOutput(connection);
  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  const char* pLastPayload = fragments.data()[fragments.size() - 1U].data();

  connection.sendWindowUpdate(3, 1234);
  connection.sendWindowUpdate(0, 5678);
  EXPECT_EQ(connection.pendingOutputSize(), before.size() + (2U * kWindowUpdateFrameSize));
  std::string after = PendingOutput(connection);
  const std::size_t firstPos = (2U * maxWireFrameSize) - 100U;
  EXPECT_EQ(std::string_view(after).substr(0, firstPos), std::string_view(before).substr(0, firstPos));
  EXPECT_EQ(std::string_view(after).substr(firstPos + (2U * kWindowUpdateFrameSize)),
            std::string_view(before).substr(firstPos));
  connection.getPendingOutputFragments(fragments);
  EXPECT_EQ(fragments.data()[fragments.size() - 1U].data(), pLastPayload);
  // The rest of the response and its beginning, with the two frames between them in a single block.
  EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 3U);

  // Nearer than 16 KiB, these frames are not changed anymore: the next one goes behind them, and splits the rest of the
  // response again.
  constexpr std::size_t kWritten = 20000;
  wire.append(after, 0, kWritten);
  connection.onOutputWritten(kWritten);
  connection.sendWindowUpdate(0, 91011);
  after = PendingOutput(connection);
  EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 5U);

  // Small writes: the frames are sent whole, across the blocks.
  while (connection.hasPendingOutput()) {
    const auto output = connection.getPendingOutput();
    ASSERT_FALSE(output.empty());
    const std::size_t nbWritten = std::min<std::size_t>(output.size(), 1021U);
    wire.append(reinterpret_cast<const char*>(output.data()), nbWritten);
    connection.onOutputWritten(nbWritten);
  }

  std::string receivedBody;
  vector<std::pair<uint32_t, uint32_t>> windowUpdates;
  vector<std::size_t> windowUpdatePos;
  bool ended = false;
  for (const WireFrame& frame : ParseWire(wire)) {
    if (frame.header.type() == FrameType::WindowUpdate) {
      windowUpdates.emplace_back(frame.header.streamId(), WindowUpdateIncrement(wire, frame));
      windowUpdatePos.push_back(frame.pos);
      continue;
    }
    ASSERT_EQ(frame.header.type(), FrameType::Data);
    EXPECT_FALSE(ended);
    ended = frame.header.hasFlag(FrameFlags::DataEndStream);
    receivedBody.append(wire, frame.pos + FrameHeader::kSize, frame.header.length());
  }
  EXPECT_TRUE(ended);
  EXPECT_TRUE(receivedBody == body);
  const vector<std::pair<uint32_t, uint32_t>> expectedWindowUpdates{{3U, 1234U}, {0U, 5678U}, {0U, 91011U}};
  EXPECT_EQ(windowUpdates, expectedWindowUpdates);
  const vector<std::size_t> expectedWindowUpdatePos{
      2U * maxWireFrameSize,
      (2U * maxWireFrameSize) + kWindowUpdateFrameSize,
      (3U * maxWireFrameSize) + (2U * kWindowUpdateFrameSize),
  };
  EXPECT_EQ(windowUpdatePos, expectedWindowUpdatePos);
}

// Whatever the number of frames of a payload: only the last one may be shorter, and end the stream.
TEST(Http2Connection, OwnedDataIsSentInFramesOfTheMaximumSize) {
  for (const bool endStream : {false, true}) {
    for (const std::size_t size : {16384U, 16385U, 32768U, 32769U, 49152U, 100000U}) {
      Http2Connection connection(Http2Config{}, true);
      StartResponseWithCredit(connection, size);
      const std::size_t maxFrameSize = connection.peerSettings().maxFrameSize;
      std::string body(size, '\0');
      for (std::size_t pos = 0; pos < size; ++pos) {
        body[pos] = static_cast<char>(pos % 251U);
      }
      SendOwnedData(connection, 1, body, endStream);
      ASSERT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 1U);

      const std::string expected = PendingOutput(connection);
      const auto frames = ParseWire(expected);
      ASSERT_EQ(frames.size(), (size + maxFrameSize - 1U) / maxFrameSize);
      std::string receivedBody;
      for (const WireFrame& frame : frames) {
        const bool last = frame.pos == frames.back().pos;
        EXPECT_EQ(frame.header.type(), FrameType::Data);
        EXPECT_EQ(frame.header.streamId(), 1U);
        EXPECT_EQ(frame.header.length(), last ? size - ((frames.size() - 1U) * maxFrameSize) : maxFrameSize);
        EXPECT_EQ(frame.header.flags(), last && endStream ? FrameFlags::DataEndStream : FrameFlags::None);
        receivedBody.append(expected, frame.pos + FrameHeader::kSize, frame.header.length());
      }
      EXPECT_TRUE(receivedBody == body);

      // Writes ending anywhere in the headers and the payloads.
      std::string wire;
      while (connection.hasPendingOutput()) {
        const std::string pending = PendingOutput(connection);
        const std::size_t nbWritten = std::min<std::size_t>(pending.size(), wire.size() % 3U == 0 ? 5U : 9001U);
        wire.append(pending, 0, nbWritten);
        connection.onOutputWritten(nbWritten);
      }
      EXPECT_TRUE(wire == expected);
    }
  }
}

#if AERONET_WANT_MALLOC_OVERRIDES
// The frame headers of owned DATA need no allocation, whatever their number.
TEST(Http2Connection, OwnedDataIsQueuedAndGatheredWithoutAllocation) {
  static constexpr std::size_t kSize = 1000000;
  Http2Connection connection(Http2Config{}, true);
  StartResponseWithCredit(connection, 2U * kSize);
  StringViewBuffer fragments;
  // The first payload makes room for the block and the fragments of the next one.
  for (const bool failAllocations : {false, true}) {
    RawBytes owner(kSize);
    owner.setSize(kSize);
    if (failAllocations) {
      test::FailNextMalloc();
      test::FailNextRealloc();
    }
    EXPECT_EQ(connection.sendData(1, std::move(owner), 0, kSize, false), ErrorCode::NoError);
    connection.getPendingOutputFragments(fragments);
    test::ResetToSysMalloc();
    test::ResetToSysRealloc();
    EXPECT_EQ(fragments.size(), 2U * ((kSize / connection.peerSettings().maxFrameSize) + 1U));
    connection.onOutputWritten(connection.pendingOutputSize());
  }
}
#endif

// A PING is acknowledged ahead of the queued output too (RFC 9113 §6.7), with its opaque data. The frames sent ahead
// keep their order and share a block while no output is written, however many PING frames the peer sends.
TEST(Http2Connection, PingAcknowledgementsAreSentAheadOfTheQueuedOutput) {
  Http2Connection connection(Http2Config{}, true);
  constexpr std::size_t kBodySize = 200000;
  StartResponseWithCredit(connection, 2U * kBodySize);
  SendOwnedData(connection, 1, std::string(kBodySize, 'b'), false);
  const std::string before = PendingOutput(connection);
  const std::size_t aheadPos = FrameHeader::kSize + connection.peerSettings().maxFrameSize;

  RawBytes expectedAhead;
  for (uint32_t pingIndex = 0; pingIndex < 1000; ++pingIndex) {
    PingFrame ping{};
    std::memcpy(ping.opaqueData, &pingIndex, sizeof(pingIndex));
    RawBytes input;
    WritePingFrame(input, ping);
    FeedConnection(connection, input);
    ping.isAck = true;
    WritePingFrame(expectedAhead, ping);
    if (pingIndex % 100U == 0) {
      connection.sendWindowUpdate(0, pingIndex + 1U);
      WriteWindowUpdateFrame(expectedAhead, 0, pingIndex + 1U);
    }
  }
  EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 3U);

  const std::string_view ahead(reinterpret_cast<const char*>(expectedAhead.data()), expectedAhead.size());
  std::string expected = before;
  expected.insert(aheadPos, ahead);
  EXPECT_TRUE(PendingOutput(connection) == expected);

  // The blocks of a discarded output are forgotten: the next frame goes to a new one.
  connection.discardPendingOutput();
  EXPECT_FALSE(connection.hasPendingOutput());
  SendOwnedData(connection, 1, std::string(kBodySize, 'c'), true);
  RawBytes input;
  WritePingFrame(input, PingFrame{});
  FeedConnection(connection, input);
  const std::string wire = PendingOutput(connection);
  const auto frames = ParseWire(wire);
  ASSERT_GT(frames.size(), 2U);
  EXPECT_EQ(frames[1].header.type(), FrameType::Ping);
  EXPECT_TRUE(frames[1].header.hasFlag(FrameFlags::PingAck));
  EXPECT_EQ(frames[1].pos, aheadPos);
}

// The output holds DATA from the first byte of it queued until the whole output is written. Control frames and DATA
// frames without bytes do not count.
TEST(Http2Connection, OutputHoldsDataUntilItIsWholeWritten) {
  Http2Connection connection(Http2Config{}, true);
  StartResponseWithCredit(connection, 100000U);
  connection.sendPing(PingFrame{});
  ASSERT_EQ(connection.sendData(1, std::span<const std::byte>{}, false), ErrorCode::NoError);
  ASSERT_TRUE(connection.hasPendingOutput());
  EXPECT_FALSE(connection.outputHoldsData());

  // A small payload is copied in the output buffer, a larger one is queued as a block.
  for (const std::size_t size : {1UL, 50000UL}) {
    SendOwnedData(connection, 1, std::string(size, 'b'), false);
    EXPECT_TRUE(connection.outputHoldsData());
    connection.sendPing(PingFrame{});
    EXPECT_TRUE(connection.outputHoldsData());
    connection.onOutputWritten(connection.pendingOutputSize() - 1U);
    EXPECT_TRUE(connection.outputHoldsData());
    connection.onOutputWritten(1U);
    EXPECT_FALSE(connection.outputHoldsData());
    connection.sendPing(PingFrame{});
    EXPECT_FALSE(connection.outputHoldsData());
  }

  SendOwnedData(connection, 1, "discarded", true);
  EXPECT_TRUE(connection.outputHoldsData());
  connection.discardPendingOutput();
  EXPECT_FALSE(connection.outputHoldsData());
}

// With less than 16 KiB of pending output, a frame follows it in the output buffer. From 16 KiB, the frames share a
// block instead, even if no other frame follows yet.
TEST(Http2Connection, WindowUpdatesFollowTheOutputSoonWritten) {
  Http2Connection connection(Http2Config{}, true);
  StartResponseWithCredit(connection, 100000);
  for (const std::size_t pendingSize : {kUnchangedOutputBytes - 1U, kUnchangedOutputBytes}) {
    // Frames of the output buffer only: the last one ends at 'pendingSize'.
    const std::string piece(1000 - FrameHeader::kSize, 's');
    while (connection.pendingOutputSize() + 2000U < pendingSize) {
      ASSERT_EQ(connection.sendData(1, std::as_bytes(std::span(piece)), false), ErrorCode::NoError);
    }
    while (connection.pendingOutputSize() != pendingSize) {
      const std::string lastPiece(
          std::min<std::size_t>(pendingSize - connection.pendingOutputSize(), 1000U) - FrameHeader::kSize, 'l');
      ASSERT_EQ(connection.sendData(1, std::as_bytes(std::span(lastPiece)), false), ErrorCode::NoError);
    }
    const std::string before = PendingOutput(connection);
    connection.sendWindowUpdate(0, 1);
    EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), pendingSize < kUnchangedOutputBytes ? 0U : 1U);
    // The first frame makes the pending output reach 16 KiB in both cases.
    connection.sendWindowUpdate(0, 2);
    connection.sendWindowUpdate(0, 3);
    EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 1U);
    const std::string after = PendingOutput(connection);
    ASSERT_TRUE(after.starts_with(before));
    const std::string_view windowUpdates = std::string_view(after).substr(before.size());
    uint32_t increment = 0;
    for (const WireFrame& frame : ParseWire(windowUpdates)) {
      EXPECT_EQ(WindowUpdateIncrement(windowUpdates, frame), ++increment);
    }
    EXPECT_EQ(increment, 3U);
    (void)DrainPendingOutput(connection);
  }
}

// Many small frames in the output buffer (a response streamed in small pieces), the first pending one being partly
// written, before and after the written ones are erased from the buffer.
TEST(Http2Connection, WindowUpdateIsSentBetweenTheFramesOfTheOutputBuffer) {
  Http2Connection connection(Http2Config{}, true);
  constexpr std::size_t kNbFrames = 1000;
  constexpr std::size_t kPayloadSize = 91;
  constexpr std::size_t kWireFrameSize = FrameHeader::kSize + kPayloadSize;
  StartResponseWithCredit(connection, kNbFrames * kPayloadSize);
  std::string expectedBody;
  for (std::size_t frameIndex = 0; frameIndex < kNbFrames; ++frameIndex) {
    const std::string piece(kPayloadSize, static_cast<char>(frameIndex % 251U));
    expectedBody += piece;
    ASSERT_EQ(connection.sendData(1, std::as_bytes(std::span(piece)), false), ErrorCode::NoError);
  }
  ASSERT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 0U);

  std::string wire;
  vector<std::size_t> expectedPos;
  for (const std::size_t nbWritten : {50UL, 30000UL, 25000UL, 1000UL}) {
    wire += PendingOutput(connection).substr(0, nbWritten);
    connection.onOutputWritten(nbWritten);
    connection.sendWindowUpdate(0, 1000);
    const std::size_t minPos = wire.size() + kUnchangedOutputBytes - (expectedPos.size() * kWindowUpdateFrameSize);
    expectedPos.push_back((((minPos + kWireFrameSize - 1U) / kWireFrameSize) * kWireFrameSize) +
                          (expectedPos.size() * kWindowUpdateFrameSize));
  }
  // The written half of the buffer was erased meanwhile.
  EXPECT_LT(Http2ConnectionTest::OutputBufferSize(connection), kNbFrames * kWireFrameSize);
  EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 2U);  // the first two were written
  wire += PendingOutput(connection);

  std::string body;
  vector<std::size_t> windowUpdatePos;
  for (const WireFrame& frame : ParseWire(wire)) {
    if (frame.header.type() == FrameType::WindowUpdate) {
      windowUpdatePos.push_back(frame.pos);
    } else {
      body.append(wire, frame.pos + FrameHeader::kSize, frame.header.length());
    }
  }
  EXPECT_TRUE(body == expectedBody);
  EXPECT_EQ(windowUpdatePos, expectedPos);
}

// No frame can separate a HEADERS frame from its CONTINUATION frames (RFC 9113 §6.10).
TEST(Http2Connection, WindowUpdateDoesNotSeparateTheFramesOfAHeaderBlock) {
  Http2Connection connection(Http2Config{}, true);
  AdvanceToOpenAndDrainSettingsAck(connection);
  RawChars headers;
  headers.append(MakeHttp1HeaderLine("x-large", std::string(100000, '{')));  // longer with the Huffman encoding: raw
  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView(headers), false), ErrorCode::NoError);
  ASSERT_EQ(connection.sendHeaders(3, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  connection.sendWindowUpdate(0, 1000);

  vector<FrameType> types;
  for (const WireFrame& frame : ParseWire(PendingOutput(connection))) {
    types.push_back(frame.header.type());
  }
  ASSERT_GE(types.size(), 8U);
  EXPECT_EQ(types.front(), FrameType::Headers);
  EXPECT_TRUE(
      std::all_of(types.begin() + 1, types.end() - 2, [](FrameType type) { return type == FrameType::Continuation; }));
  EXPECT_EQ(types[types.size() - 2U], FrameType::WindowUpdate);
  EXPECT_EQ(types.back(), FrameType::Headers);
}

// The client preface is not a frame: the WINDOW_UPDATE frames written before the output is sent follow it all the same.
TEST(Http2Connection, WindowUpdateFollowsTheClientPreface) {
  Http2Connection client(Http2Config{}, false);
  client.sendClientPreface();
  const std::string preface = PendingOutput(client);
  ASSERT_TRUE(preface.starts_with(kConnectionPreface));
  ASSERT_EQ(client.sendHeaders(1, http::StatusCode{}, HeadersView{}, false), ErrorCode::NoError);
  const std::string body(60000, 'u');
  SendOwnedData(client, 1, body, true);
  // The preface is partly written.
  client.onOutputWritten(10);
  const std::string before = PendingOutput(client);
  client.sendWindowUpdate(0, 1000);

  const std::string wire =
      preface.substr(kConnectionPreface.size()) + PendingOutput(client).substr(preface.size() - 10U);
  vector<FrameType> types;
  for (const WireFrame& frame : ParseWire(wire)) {
    types.push_back(frame.header.type());
  }
  const vector<FrameType> expectedTypes{
      FrameType::Settings,     FrameType::WindowUpdate, FrameType::Headers, FrameType::Data,
      FrameType::WindowUpdate, FrameType::Data,         FrameType::Data,    FrameType::Data,
  };
  EXPECT_EQ(types, expectedTypes);
  EXPECT_EQ(PendingOutput(client).substr(0, kUnchangedOutputBytes), before.substr(0, kUnchangedOutputBytes));
}

// Any sequence of frames and partial writes: each WINDOW_UPDATE frame and PING acknowledgement goes to the first frame
// boundary beyond the next 16 KiB of the pending output (behind the ones already there), and nothing else changes.
TEST(Http2Connection, FramesSentAheadNeverChangeTheOtherFramesNorTheNextOutputBytes) {
  // NOLINTNEXTLINE(bugprone-random-generator-seed) reproducible
  std::mt19937 rng(20261202);
  const auto random = [&rng](std::size_t min, std::size_t max) { return min + (rng() % (max - min + 1U)); };
  const auto isSentAhead = [](FrameHeader header) {
    return header.type() == FrameType::WindowUpdate ||
           (header.type() == FrameType::Ping && header.hasFlag(FrameFlags::PingAck));
  };
  for (int run = 0; run < 20; ++run) {
    Http2Connection connection(Http2Config{}, true);
    StartResponseWithCredit(connection, 1U << 30U);
    std::string wire;  // all the bytes written
    std::string expectedBody;
    std::string expectedSentAhead;
    uint32_t nextStreamId = 3;
    for (int step = 0; step < 300; ++step) {
      switch (random(0, 9)) {
        case 0:
        case 1: {
          const std::string data(random(1, 1024), static_cast<char>(step));
          expectedBody += data;
          ASSERT_EQ(connection.sendData(1, std::as_bytes(std::span(data)), false), ErrorCode::NoError);
          break;
        }
        case 2: {
          const std::string data(random(1025, 70000), static_cast<char>(step));
          expectedBody += data;
          SendOwnedData(connection, 1, data, false);
          break;
        }
        case 3:
          connection.sendPing(PingFrame{});
          break;
        case 4:
          if (nextStreamId < 60U) {
            RawChars headers;
            headers.append(MakeHttp1HeaderLine("x-large", std::string(random(1, 40000), '{')));
            ASSERT_EQ(connection.sendHeaders(nextStreamId, http::StatusCodeOK, HeadersView(headers), true),
                      ErrorCode::NoError);
            nextStreamId += 2U;
          }
          break;
        case 5:
        case 6: {
          const std::size_t nbWritten = random(0, std::min<std::size_t>(connection.pendingOutputSize(), 60000));
          if (nbWritten != 0) {
            wire += PendingOutput(connection).substr(0, nbWritten);
            connection.onOutputWritten(nbWritten);
          }
          break;
        }
        default: {
          const std::string before = PendingOutput(connection);
          RawBytes frameSentAhead;
          if (random(0, 1) == 0) {
            connection.sendWindowUpdate(0, static_cast<uint32_t>(step + 1));
            WriteWindowUpdateFrame(frameSentAhead, 0, static_cast<uint32_t>(step + 1));
          } else {
            PingFrame ping{};
            std::memcpy(ping.opaqueData, &step, sizeof(step));
            RawBytes input;
            WritePingFrame(input, ping);
            FeedConnection(connection, input);
            ping.isAck = true;
            WritePingFrame(frameSentAhead, ping);
          }
          const std::string_view sentAhead(reinterpret_cast<const char*>(frameSentAhead.data()), frameSentAhead.size());
          expectedSentAhead += sentAhead;

          // The first position where the frame can be sent.
          std::size_t expectedPos = before.size();
          for (const WireFrame& frame : ParseWire(wire + before)) {
            if (frame.pos >= wire.size() + kUnchangedOutputBytes && frame.header.type() != FrameType::Continuation &&
                !isSentAhead(frame.header)) {
              expectedPos = frame.pos - wire.size();
              break;
            }
          }
          std::string expected = before;
          expected.insert(expectedPos, sentAhead);
          ASSERT_TRUE(PendingOutput(connection) == expected);
          break;
        }
      }
    }
    wire += PendingOutput(connection);
    connection.onOutputWritten(connection.pendingOutputSize());
    EXPECT_FALSE(connection.hasPendingOutput());

    std::string body;
    std::string sentAhead;
    for (const WireFrame& frame : ParseWire(wire)) {
      if (frame.header.type() == FrameType::Data) {
        body.append(wire, frame.pos + FrameHeader::kSize, frame.header.length());
      } else if (isSentAhead(frame.header)) {
        sentAhead.append(wire, frame.pos, FrameHeader::kSize + frame.header.length());
      }
    }
    ASSERT_TRUE(body == expectedBody);
    ASSERT_TRUE(sentAhead == expectedSentAhead);
  }
}

TEST(Http2Connection, OwnedDataUsesGatherFragmentsAcrossPartialWrites) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(connection);

  constexpr std::size_t kPayloadSize = 20000;
  RawBytes owner(kPayloadSize);
  owner.setSize(kPayloadSize);
  std::ranges::fill(owner, std::byte{0x5A});
  const char* payloadData = reinterpret_cast<const char*>(owner.data());
  const std::size_t maxFrameSize = connection.peerSettings().maxFrameSize;

  ASSERT_EQ(connection.sendData(1, std::move(owner), 0, kPayloadSize, true), ErrorCode::NoError);
  EXPECT_EQ(connection.pendingOutputSize(), kPayloadSize + (2UL * FrameHeader::kSize));

  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 4U);
  EXPECT_EQ(fragments.data()[1].data(), payloadData);
  EXPECT_EQ(fragments.data()[1].size(), maxFrameSize);
  EXPECT_EQ(fragments.data()[3].data(), payloadData + maxFrameSize);
  EXPECT_EQ(fragments.data()[3].size(), kPayloadSize - maxFrameSize);

  const auto firstHeader = ParseFrameHeader(std::as_bytes(std::span(fragments.data()[0])));
  const auto secondHeader = ParseFrameHeader(std::as_bytes(std::span(fragments.data()[2])));
  EXPECT_EQ(firstHeader.type(), FrameType::Data);
  EXPECT_EQ(firstHeader.length(), maxFrameSize);
  EXPECT_EQ(firstHeader.flags(), FrameFlags::None);
  EXPECT_EQ(secondHeader.type(), FrameType::Data);
  EXPECT_EQ(secondHeader.flags(), FrameFlags::DataEndStream);

  connection.onOutputWritten(5);
  connection.getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 4U);
  EXPECT_EQ(fragments.data()[0].size(), FrameHeader::kSize - 5U);

  constexpr std::size_t kSecondFramePartialPayload = 17;
  connection.onOutputWritten((FrameHeader::kSize - 5U) + maxFrameSize + FrameHeader::kSize +
                             kSecondFramePartialPayload);
  connection.getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 1U);
  EXPECT_EQ(fragments.data()[0].data(), payloadData + maxFrameSize + kSecondFramePartialPayload);
  EXPECT_EQ(fragments.data()[0].size(), kPayloadSize - maxFrameSize - kSecondFramePartialPayload);

  connection.onOutputWritten(connection.pendingOutputSize());
  EXPECT_FALSE(connection.hasPendingOutput());
}

namespace {

// Appends the first 'nbBytes' pending bytes of the output of 'connection' to 'written', the payloads of its file frames
// being taken from 'fileContent', whose written bytes are removed.
void WriteOutput(Http2Connection& connection, std::size_t nbBytes, std::string_view& fileContent,
                 std::string& written) {
  StringViewBuffer fragments;
  while (nbBytes != 0) {
    const std::size_t filePayloadSize = connection.getPendingOutputFragments(fragments);
    std::string next;
    for (const std::string_view fragment : fragments) {
      next += fragment;
    }
    const bool isFilePayload = next.empty();
    if (isFilePayload) {
      ASSERT_NE(filePayloadSize, 0U);
      next = fileContent.substr(0, filePayloadSize);
    }
    next.resize(std::min(next.size(), nbBytes));
    nbBytes -= next.size();
    written += next;
    const std::size_t nbFileBytes = connection.onOutputWritten(next.size());
    EXPECT_EQ(nbFileBytes, isFilePayload ? next.size() : 0U);
    fileContent.remove_prefix(nbFileBytes);
  }
}

struct DataFrames {
  explicit DataFrames(std::string_view output) {
    for (auto bytes = std::as_bytes(std::span<const char>(output)); !bytes.empty();) {
      const FrameHeader header = ParseFrameHeader(bytes);
      const auto payload = bytes.subspan(FrameHeader::kSize, header.length());
      if (header.type() == FrameType::Data) {
        sizes.push_back(header.length());
        body.append(reinterpret_cast<const char*>(payload.data()), payload.size());
        endStream = header.hasFlag(FrameFlags::DataEndStream);
      } else {
        EXPECT_EQ(header.type(), FrameType::Ping);
        pingPos = sizes.size();
      }
      bytes = bytes.subspan(FrameHeader::kSize + header.length());
    }
  }

  vector<uint32_t> sizes;
  std::string body;
  // The number of DATA frames before the last PING frame.
  std::size_t pingPos{0};
  bool endStream{false};
};

// A connection whose peer accepts frames of 'maxFrameSize' bytes, and grants the credit of a few MiB.
class Http2ConnectionFileFrame : public ::testing::Test {
 protected:
  static constexpr uint32_t kMaxFrameSize = 1U << 20U;

  Http2ConnectionFileFrame() {
    AdvanceToOpenAndDrainSettingsAck(connection);
    RawBytes frames;
    const SettingsEntry settings[]{{SettingsParameter::InitialWindowSize, 8U << 20U},
                                   {SettingsParameter::MaxFrameSize, kMaxFrameSize}};
    WriteSettingsFrame(frames, settings);
    WriteWindowUpdateFrame(frames, 0, 8U << 20U);
    FeedConnection(connection, frames);
    EXPECT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
    (void)DrainPendingOutput(connection);
    for (std::size_t pos = 0; pos < content.size(); ++pos) {
      content[pos] = static_cast<char>(1U + (pos % 251U));
    }
  }

  void sendFileFrame(uint32_t payloadSize) { connection.sendFileFrame(*connection.getStream(1), payloadSize); }

  std::string content = std::string(300000, '\0');
  Http2Connection connection{Http2Config{}, true};
};

}  // namespace

// The payload of a file frame is not known: the fragments end before it, wherever the previous write stopped.
TEST_F(Http2ConnectionFileFrame, FragmentsEndBeforeTheFilePayload) {
  static constexpr uint32_t kLength = 200000;
  const int32_t creditBefore = connection.connectionSendWindow();
  connection.sendPing(PingFrame{});
  const std::size_t pingSize = connection.pendingOutputSize();
  sendFileFrame(kLength);
  connection.sendPing(PingFrame{});
  EXPECT_EQ(connection.pendingOutputSize(), (2U * pingSize) + FrameHeader::kSize + kLength);
  EXPECT_EQ(creditBefore - connection.connectionSendWindow(), static_cast<int32_t>(kLength));
  EXPECT_TRUE(connection.outputHoldsData());

  StringViewBuffer fragments;
  EXPECT_EQ(connection.getPendingOutputFragments(fragments), kLength);
  ASSERT_EQ(fragments.size(), 2U);
  EXPECT_EQ(fragments.data()[0].size(), pingSize);
  EXPECT_EQ(ParseFrameHeader(std::as_bytes(std::span<const char>(fragments.data()[1]))),
            FrameHeader(kLength, FrameType::Data, FrameFlags::None, 1));

  // A part of the frame header, then the rest of it, and a part of the payload.
  EXPECT_EQ(connection.onOutputWritten(pingSize + 4U), 0U);
  EXPECT_EQ(connection.getPendingOutputFragments(fragments), kLength);
  ASSERT_EQ(fragments.size(), 1U);
  EXPECT_EQ(fragments.data()[0].size(), FrameHeader::kSize - 4U);

  EXPECT_EQ(connection.onOutputWritten(FrameHeader::kSize - 4U), 0U);
  std::size_t remaining = kLength;
  for (const std::size_t nbWritten : {std::size_t{0}, std::size_t{1}, std::size_t{kLength - 2U}}) {
    EXPECT_EQ(connection.onOutputWritten(nbWritten), nbWritten);
    remaining -= nbWritten;
    EXPECT_EQ(connection.getPendingOutputFragments(fragments), remaining);
    EXPECT_TRUE(fragments.empty());
  }

  // What follows it, without file.
  EXPECT_EQ(connection.onOutputWritten(1U), 1U);
  EXPECT_EQ(connection.getPendingOutputFragments(fragments), 0U);
  EXPECT_EQ(connection.pendingOutputSize(), pingSize);
  EXPECT_EQ(connection.onOutputWritten(pingSize), 0U);
  EXPECT_FALSE(connection.hasPendingOutput());
}

// The file frames stay in order with the other ones, whatever the size of the writes. The control frames sent ahead of
// the output go before a file frame or after it, not inside.
TEST_F(Http2ConnectionFileFrame, StaysInOrderWithTheOtherFrames) {
  for (const std::size_t writeSize : {7UL, 4096UL, 100000UL, 1UL << 20U}) {
    SCOPED_TRACE(writeSize);
    std::string fileBytes = content;
    fileBytes.erase(100000, 50000);
    std::string_view fileContent = fileBytes;
    sendFileFrame(100000);
    ASSERT_EQ(connection.sendData(1, std::as_bytes(std::span<const char>(content).subspan(100000, 50000)), false),
              ErrorCode::NoError);
    sendFileFrame(65536);
    sendFileFrame(static_cast<uint32_t>(content.size() - 215536U));

    // The acknowledgement of a PING is sent ahead.
    RawBytes ping;
    WritePingFrame(ping, PingFrame{});
    std::string written;
    WriteOutput(connection, 10, fileContent, written);
    FeedConnection(connection, ping);
    while (connection.hasPendingOutput()) {
      WriteOutput(connection, std::min(writeSize, connection.pendingOutputSize()), fileContent, written);
    }

    const DataFrames frames(written);
    EXPECT_TRUE(frames.body == content);
    EXPECT_EQ(frames.sizes, (vector<uint32_t>{100000, 50000, 65536, static_cast<uint32_t>(content.size() - 215536U)}));
    EXPECT_EQ(frames.pingPos, 1U);
    EXPECT_FALSE(frames.endStream);
  }
}

TEST_F(Http2ConnectionFileFrame, ForgottenWithTheDiscardedOutput) {
  sendFileFrame(70000);
  connection.discardPendingOutput();
  EXPECT_FALSE(connection.hasPendingOutput());

  sendFileFrame(80000);
  StringViewBuffer fragments;
  EXPECT_EQ(connection.getPendingOutputFragments(fragments), 80000U);
}

// Zeros take the place of the bytes that cannot be sent, wherever the write stopped: the next frames stay readable.
TEST_F(Http2ConnectionFileFrame, FilledWithZeros) {
  for (const std::size_t nbWritten : {0UL, 1UL, 99999UL}) {
    SCOPED_TRACE(nbWritten);
    std::string_view fileContent = content;
    std::string written;
    sendFileFrame(100000);
    connection.sendPing(PingFrame{});
    WriteOutput(connection, FrameHeader::kSize + nbWritten, fileContent, written);
    const std::size_t pendingBefore = connection.pendingOutputSize();
    connection.fillFileFrame();
    EXPECT_EQ(connection.pendingOutputSize(), pendingBefore);
    fileContent = {};
    while (connection.hasPendingOutput()) {
      WriteOutput(connection, std::min<std::size_t>(30000, connection.pendingOutputSize()), fileContent, written);
    }

    const DataFrames frames(written);
    EXPECT_EQ(frames.sizes, vector<uint32_t>{100000});
    EXPECT_TRUE(frames.body == content.substr(0, nbWritten) + std::string(100000 - nbWritten, '\0'));
    EXPECT_EQ(frames.pingPos, 1U);
  }
}

// An HttpMessageData owner can hold the data in its embedded payload (a captured body): the DATA frames gather their
// payload from there, the owner (and its payload) being kept until written.
TEST(Http2Connection, OwnedMessageDataSendsItsEmbeddedPayloadWithoutCopy) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(connection);

  constexpr std::size_t kPayloadSize = 20000;
  HttpMessageData owner(RawChars("head"), HttpPayload(std::string(kPayloadSize, 'P')));
  const std::string_view payload = owner.secondBuffer();
  ASSERT_EQ(payload.size(), kPayloadSize);
  const std::size_t maxFrameSize = connection.peerSettings().maxFrameSize;

  ASSERT_EQ(connection.sendData(1, std::move(owner), std::as_bytes(std::span<const char>(payload)), true),
            ErrorCode::NoError);
  EXPECT_EQ(connection.pendingOutputSize(), kPayloadSize + (2UL * FrameHeader::kSize));

  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 4U);
  EXPECT_EQ(fragments.data()[1].data(), payload.data());
  EXPECT_EQ(fragments.data()[1].size(), maxFrameSize);
  EXPECT_EQ(fragments.data()[3].data(), payload.data() + maxFrameSize);
  EXPECT_EQ(fragments.data()[3].size(), kPayloadSize - maxFrameSize);
  EXPECT_EQ(ParseFrameHeader(std::as_bytes(std::span(fragments.data()[2]))).flags(), FrameFlags::DataEndStream);

  std::string wirePayload;
  wirePayload.append(fragments.data()[1]);
  wirePayload.append(fragments.data()[3]);
  EXPECT_EQ(wirePayload, std::string(kPayloadSize, 'P'));

  connection.onOutputWritten(connection.pendingOutputSize());
  EXPECT_FALSE(connection.hasPendingOutput());
}

// Data sent without owner is not copied. Its memory may be handed over later, while some of it still waits: it is then
// released once written, even if a control frame was sent ahead of its last frames meanwhile.
TEST(Http2Connection, DataSentWithoutOwnerIsRetainedUntilWritten) {
  static constexpr std::size_t kPayloadSize = 60000;
  // Written before the memory is handed over: nothing, a part of the first frame, all but the last byte, all.
  for (const std::size_t nbWritten : {std::size_t{0}, std::size_t{100}, std::size_t{60000}, std::size_t{61000}}) {
    for (const bool sendPing : {false, true}) {
      Http2Config config;
      Http2Connection connection(config, true);
      AdvanceToOpenAndDrainSettingsAck(connection);
      ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
      (void)DrainPendingOutput(connection);

      HttpMessageData owner(RawChars("head"), HttpPayload(std::string(kPayloadSize, 'P')));
      const auto payload = std::as_bytes(std::span<const char>(owner.secondBuffer()));
      ASSERT_EQ(connection.sendData(1, HttpMessageData{}, payload, false), ErrorCode::NoError);
      StringViewBuffer fragments;
      connection.getPendingOutputFragments(fragments);
      EXPECT_EQ(reinterpret_cast<const std::byte*>(fragments.data()[1].data()), payload.data());
      if (sendPing) {
        RawBytes ping;
        WritePingFrame(ping, PingFrame{});
        FeedConnection(connection, ping);
      }

      connection.onOutputWritten(std::min(nbWritten, connection.pendingOutputSize()));
      const bool stillPending = connection.hasPendingOutput();
      connection.retainUntilWritten(std::move(owner), payload);
      // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
      EXPECT_EQ(owner.empty(), stillPending);

      std::size_t nbPayloadBytes = 0;
      for (const std::byte byte : DrainPendingOutput(connection)) {
        nbPayloadBytes += static_cast<std::size_t>(byte == std::byte{'P'});
      }
      if (nbWritten == 0) {
        EXPECT_EQ(nbPayloadBytes, kPayloadSize);
      }
      EXPECT_FALSE(connection.hasPendingOutput());
    }
  }
}

// The start of a much larger memory is copied rather than retaining all of it, unless the copy cannot be allocated.
TEST(Http2Connection, UnwrittenStartOfALargeMemoryIsCopied) {
  static constexpr std::size_t kSentSize = 60000;
  for (const bool failCopy : {false, true}) {
    if (failCopy && !AERONET_WANT_MALLOC_OVERRIDES) {
      continue;
    }
    // Written before the memory is handed over: nothing, a part of the first frame, several frames.
    for (const std::size_t nbWritten : {std::size_t{0}, std::size_t{100}, std::size_t{40000}}) {
      for (const bool sendPing : {false, true}) {
        SCOPED_TRACE(testing::Message() << failCopy << ' ' << nbWritten << ' ' << sendPing);
        Http2Config config;
        Http2Connection connection(config, true);
        AdvanceToOpenAndDrainSettingsAck(connection);
        ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
        (void)DrainPendingOutput(connection);

        std::string body(4U * kSentSize, '\0');
        for (std::size_t pos = 0; pos < body.size(); ++pos) {
          body[pos] = static_cast<char>('a' + (pos % 23U));
        }
        HttpMessageData owner(RawChars("head"), HttpPayload(std::move(body)));
        const std::string_view payload = owner.secondBuffer();
        const auto sentData = std::as_bytes(std::span<const char>(payload)).first(kSentSize);
        ASSERT_EQ(connection.sendData(1, HttpMessageData{}, sentData, false), ErrorCode::NoError);
        if (sendPing) {
          RawBytes ping;
          WritePingFrame(ping, PingFrame{});
          FeedConnection(connection, ping);
        }
        connection.onOutputWritten(nbWritten);

        const auto pendingOutput = [&connection, payload](bool& refersToPayload) {
          StringViewBuffer fragments;
          connection.getPendingOutputFragments(fragments);
          std::string output;
          refersToPayload = false;
          for (const std::string_view fragment : fragments) {
            output += fragment;
            refersToPayload |=
                reinterpret_cast<std::uintptr_t>(fragment.data()) - reinterpret_cast<std::uintptr_t>(payload.data()) <
                payload.size();
          }
          return output;
        };
        bool refersToPayload = false;
        const std::string expected = pendingOutput(refersToPayload);
        EXPECT_TRUE(refersToPayload);

        if (failCopy) {
          test::FailMallocsOfAtLeast(kSentSize / 4U);
        }
        connection.retainUntilWritten(std::move(owner), sentData);
        test::ResetToSysMalloc();

        // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
        EXPECT_EQ(owner.empty(), failCopy);
        EXPECT_TRUE(pendingOutput(refersToPayload) == expected);
        EXPECT_EQ(refersToPayload, failCopy);

        owner.clear();
        const auto output = DrainPendingOutput(connection);
        EXPECT_TRUE(std::string_view(reinterpret_cast<const char*>(output.data()), output.size()) == expected);
        EXPECT_FALSE(connection.hasPendingOutput());
      }
    }
  }
}

#if AERONET_WANT_MALLOC_OVERRIDES
// A stream that could not be opened for lack of memory is not active.
TEST(Http2Connection, StreamNotOpenedForLackOfMemoryIsNotCounted) {
  Http2Config config;
  Http2Connection connection(config, false);
  AdvanceToOpenAndDrainSettingsAck(connection);
  test::FailNextMalloc();
  EXPECT_THROW((void)connection.sendHeaders(1, http::StatusCode{}, HeadersView{}, true), std::bad_alloc);
  test::ResetToSysMalloc();
  EXPECT_EQ(connection.activeStreamCount(), 0U);
  EXPECT_EQ(connection.getStream(1), nullptr);

  EXPECT_EQ(connection.sendHeaders(1, http::StatusCode{}, HeadersView{}, true), ErrorCode::NoError);
  EXPECT_EQ(connection.activeStreamCount(), 1U);
}
#endif

// The memory handed over for other data, or data copied beside its frame header, is left to its owner.
TEST(Http2Connection, RetainUntilWrittenIgnoresOtherData) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);
  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);

  const HttpMessageData sent(RawChars("head"), HttpPayload(std::string(5000, 'P')));
  const auto sentData = std::as_bytes(std::span<const char>(sent.secondBuffer()));
  ASSERT_EQ(connection.sendData(1, HttpMessageData{}, sentData, false), ErrorCode::NoError);
  ASSERT_EQ(connection.sendData(1, HttpMessageData{}, sentData.first(100), false), ErrorCode::NoError);

  HttpMessageData other(RawChars("head"), HttpPayload(std::string(5000, 'O')));
  const std::string_view otherPayload = other.secondBuffer();
  connection.retainUntilWritten(std::move(other), std::as_bytes(std::span<const char>(otherPayload)));
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(other.secondBuffer().data(), otherPayload.data());
  connection.retainUntilWritten(std::move(other), sentData.first(0));
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(other.secondBuffer().data(), otherPayload.data());
  (void)DrainPendingOutput(connection);
}

// The buffers of the DATA written are given back to be reused, if they have the capacity of the pool.
TEST(Http2Connection, WrittenChunkBuffersAreRecycled) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);
  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(connection);

  static constexpr std::size_t kDataSize = 20000;
  ChunkBufferPool pool;
  const OutputMemoryRecycler recycler{[](void* pPool, HttpMessageData&& memory, bool zerocopySent) noexcept {
                                        EXPECT_FALSE(zerocopySent);
                                        static_cast<ChunkBufferPool*>(pPool)->recycle(RawBytes(memory.releaseBuffer()));
                                      },
                                      &pool};
  RawBytes chunk = pool.acquire();
  chunk.setSize(kDataSize);
  const std::byte* pChunk = chunk.data();
  ASSERT_EQ(connection.sendData(1, std::move(chunk), 0, kDataSize, false), ErrorCode::NoError);
  RawBytes other(kDataSize);
  other.setSize(kDataSize);
  ASSERT_EQ(connection.sendData(1, std::move(other), 0, kDataSize, false), ErrorCode::NoError);

  const std::size_t outputSize = connection.pendingOutputSize();
  connection.onOutputWritten((outputSize / 2U) - 1U, recycler);
  EXPECT_EQ(pool.nbSpareBuffers(), 0U);
  connection.onOutputWritten(1U, recycler);
  EXPECT_EQ(pool.nbSpareBuffers(), 1U);
  connection.onOutputWritten(outputSize / 2U, recycler);
  EXPECT_FALSE(connection.hasPendingOutput());
  EXPECT_EQ(pool.nbSpareBuffers(), 1U);
  EXPECT_EQ(pool.acquire().data(), pChunk);
}

// The output written with MSG_ZEROCOPY: the large payloads that it owns are read in place, what is between them is
// copied.
class Http2ConnectionZerocopy : public ::testing::Test {
 protected:
  static constexpr std::size_t kMinPayloadSize = 20000;
  static constexpr std::string_view kHead = "head";
  static constexpr std::size_t kNoRetainLimit = std::numeric_limits<std::size_t>::max();
  static constexpr uint32_t kCredit = 64U << 20U;

  // The memory given back by the connection, and whether zerocopy sends read it.
  struct Recycled {
    vector<HttpMessageData> memory;
    vector<bool> zerocopySent;
  };

  Http2ConnectionZerocopy() {
    AdvanceToOpenAndDrainSettingsAck(connection);
    RawBytes updates;
    WriteWindowUpdateFrame(updates, 0, kCredit);
    for (const uint32_t streamId : {1U, 3U, 5U}) {
      EXPECT_EQ(connection.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
      WriteWindowUpdateFrame(updates, streamId, kCredit);
    }
    FeedConnection(connection, updates);
    (void)DrainPendingOutput(connection);
  }

  // Sends 'size' bytes 'ch' owned by the output. Returns them.
  std::string_view send(uint32_t streamId, std::size_t size, char ch) {
    HttpMessageData owner(RawChars(kHead), HttpPayload(std::string(size, ch)));
    const std::string_view payload = owner.secondBuffer();
    EXPECT_EQ(connection.sendData(streamId, std::move(owner), std::as_bytes(std::span<const char>(payload)), false),
              ErrorCode::NoError);
    return payload;
  }

  ZerocopyOutput gather(std::size_t maxRetainedSize = kNoRetainLimit) {
    return connection.getZerocopyOutput(fragments, copies, kMinPayloadSize, maxRetainedSize);
  }

  [[nodiscard]] std::string gathered() const {
    std::string output;
    for (const std::string_view fragment : fragments) {
      output += fragment;
    }
    return output;
  }

  [[nodiscard]] std::string pendingOutput() const {
    StringViewBuffer views;
    connection.getPendingOutputFragments(views);
    std::string output;
    for (const std::string_view view : views) {
      output += view;
    }
    return output;
  }

  // The number of gathered bytes in 'data'.
  [[nodiscard]] std::size_t nbBytesIn(std::string_view data) const {
    std::size_t nbBytes = 0;
    for (const std::string_view fragment : fragments) {
      const auto pos =
          reinterpret_cast<std::uintptr_t>(fragment.data()) - reinterpret_cast<std::uintptr_t>(data.data());
      nbBytes += pos < data.size() ? fragment.size() : 0U;
    }
    return nbBytes;
  }

  [[nodiscard]] OutputMemoryRecycler recycler() {
    return {[](void* pRecycled, HttpMessageData&& memory, bool zerocopySent) noexcept {
              Recycled& ret = *static_cast<Recycled*>(pRecycled);
              ret.memory.push_back(std::move(memory));
              ret.zerocopySent.push_back(zerocopySent);
            },
            &recycled};
  }

  Http2Connection connection{Http2Config{}, true};
  StringViewBuffer fragments;
  RawChars copies;
  Recycled recycled;
};

TEST_F(Http2ConnectionZerocopy, SmallPayloadsAreCopiedBesideTheOtherOnes) {
  RawBytes ping;
  WritePingFrame(ping, PingFrame{});
  FeedConnection(connection, ping);
  const std::string_view first = send(1, 40000, 'a');
  const std::string_view smallBody = send(3, 1500, 'b');
  const std::string_view medium = send(3, 5000, 'e');
  const std::string_view last = send(5, kMinPayloadSize, 'c');
  // Beside its frame header.
  (void)send(3, 100, 'd');

  const ZerocopyOutput output = gather();
  EXPECT_EQ(output.size, connection.pendingOutputSize());
  EXPECT_EQ(output.nbPayloads, 3U);
  // The medium one counts for the size of a large one.
  EXPECT_EQ(output.retainedSize, 40000U + (2U * kMinPayloadSize) + (2U * kHead.size()));
  EXPECT_TRUE(gathered() == pendingOutput());
  EXPECT_EQ(nbBytesIn(first), first.size());
  EXPECT_EQ(nbBytesIn(smallBody), 0U);
  EXPECT_EQ(nbBytesIn(medium), medium.size());
  EXPECT_EQ(nbBytesIn(last), last.size());
  // Consecutive copies are a single fragment.
  EXPECT_EQ(nbBytesIn(copies), copies.size());
  EXPECT_EQ(first.size() + medium.size() + last.size() + copies.size(), output.size);

  // The memory of the copied one is not retained.
  connection.onOutputWritten(output.size, recycler(), true);
  EXPECT_EQ(recycled.zerocopySent, (vector<bool>{true, false, true, true}));
}

// What cannot be sent with a large payload does not have it copied: it is written before.
TEST_F(Http2ConnectionZerocopy, OutputBeforeALargePayloadIsWrittenApart) {
  const auto expectWrittenApart = [this](std::size_t maxRetainedSize = kNoRetainLimit) {
    const std::size_t sizeBefore = connection.pendingOutputSize();
    (void)send(5, kMinPayloadSize, 'z');
    ZerocopyOutput output = gather(maxRetainedSize);
    EXPECT_EQ(output.size, sizeBefore);
    EXPECT_EQ(output.nbPayloads, 0U);
    EXPECT_TRUE(gathered() == pendingOutput().substr(0, output.size));

    connection.onOutputWritten(sizeBefore, recycler());
    output = gather(maxRetainedSize);
    EXPECT_EQ(output.size, connection.pendingOutputSize());
    EXPECT_EQ(output.nbPayloads, 1U);
    (void)DrainPendingOutput(connection);
  };

  // Small payloads, in the output buffer or in blocks.
  (void)send(1, 1000, 'a');
  (void)send(3, 1000, 'b');
  expectWrittenApart();
  (void)send(1, 2000, 'a');
  expectWrittenApart();

  // A payload that its stream may free once it is written.
  const std::string body(2U * kMinPayloadSize, 'c');
  ASSERT_EQ(connection.sendData(1, HttpMessageData{}, std::as_bytes(std::span<const char>(body)), false),
            ErrorCode::NoError);
  expectWrittenApart();

  // Many medium ones.
  for (int idx = 0; idx < 10; ++idx) {
    (void)send(1, 15000, 'd');
  }
  expectWrittenApart();

  // A single one, with too much to retain.
  (void)send(1, 5000, 'e');
  expectWrittenApart(2U * kMinPayloadSize);
}

TEST_F(Http2ConnectionZerocopy, OutputWithoutLargePayloadOfItsOwnIsNotEligible) {
  EXPECT_EQ(gather().size, 0U);

  (void)send(1, kMinPayloadSize - 1U, 'a');
  EXPECT_EQ(gather().size, 0U);
  (void)DrainPendingOutput(connection);

  // Its stream may free it once it is written.
  const std::string body(2U * kMinPayloadSize, 'b');
  ASSERT_EQ(connection.sendData(1, HttpMessageData{}, std::as_bytes(std::span<const char>(body)), false),
            ErrorCode::NoError);
  EXPECT_EQ(gather().size, 0U);
  (void)DrainPendingOutput(connection);

  // The output is written up to the file first.
  connection.sendFileFrame(*connection.getStream(3), 10000);
  (void)send(1, kMinPayloadSize, 'c');
  EXPECT_EQ(gather().size, 0U);
  connection.discardPendingOutput();

  // Nor does a CONNECT tunnel, whose data is copied, retain memory while it waits for its client.
  ASSERT_EQ(connection.sendData(1, std::as_bytes(std::span<const char>(body)), false), ErrorCode::NoError);
  EXPECT_EQ(gather().size, 0U);
  const std::string_view large = send(3, kMinPayloadSize, 'c');
  EXPECT_EQ(gather().nbPayloads, 0U);
  (void)DrainPendingOutput(connection);
  (void)send(3, kMinPayloadSize, 'c');
  ASSERT_EQ(connection.sendData(1, std::as_bytes(std::span<const char>(body)), false), ErrorCode::NoError);
  EXPECT_EQ(gather().nbPayloads, 1U);
  EXPECT_LT(gather().size, large.size() + body.size());
  (void)DrainPendingOutput(connection);

  // The end of a large one.
  (void)send(1, kMinPayloadSize, 'd');
  connection.onOutputWritten(1000);
  EXPECT_EQ(gather().size, 0U);
  EXPECT_EQ(DrainPendingOutput(connection).size(), (2U * FrameHeader::kSize) + kMinPayloadSize - 1000U);
}

TEST_F(Http2ConnectionZerocopy, OutputEndsBeforeWhatCannotBeSentWithIt) {
  const auto expectFirstOnly = [this](std::size_t maxRetainedSize = kNoRetainLimit) {
    const ZerocopyOutput output = gather(maxRetainedSize);
    EXPECT_EQ(output.size, kMinPayloadSize + (2U * FrameHeader::kSize));
    EXPECT_EQ(output.nbPayloads, 1U);
    EXPECT_TRUE(gathered() == pendingOutput().substr(0, output.size));
  };

  // A payload beyond the memory to retain, not the first one.
  (void)send(1, kMinPayloadSize, 'a');
  (void)send(3, kMinPayloadSize, 'b');
  EXPECT_EQ(gather(3U * kMinPayloadSize).nbPayloads, 2U);
  expectFirstOnly(2U * kMinPayloadSize);
  expectFirstOnly(0);
  (void)DrainPendingOutput(connection);

  // The frame of a file, written with its payload.
  (void)send(1, kMinPayloadSize, 'a');
  connection.sendFileFrame(*connection.getStream(3), 10000);
  expectFirstOnly();
  connection.discardPendingOutput();

  // A payload too large to be copied.
  (void)send(1, kMinPayloadSize, 'a');
  (void)send(3, 3000, 'b');
  const ZerocopyOutput output = gather();
  EXPECT_EQ(output.nbPayloads, 1U);
  EXPECT_TRUE(gathered() == pendingOutput().substr(0, output.size));
  EXPECT_LT(output.size, kMinPayloadSize + 3000U);
}

// The frames of a payload before a control frame sent ahead of the next ones no longer own it: they are written before
// them.
TEST_F(Http2ConnectionZerocopy, FramesBeforeAControlFrameSentAheadAreCopied) {
  const std::string_view body = send(1, 3U * 16384U, 'a');
  RawBytes ping;
  WritePingFrame(ping, PingFrame{});
  FeedConnection(connection, ping);
  ZerocopyOutput output = gather();
  EXPECT_EQ(output.nbPayloads, 0U);
  EXPECT_EQ(output.size, (2U * FrameHeader::kSize) + 16384U + sizeof(PingFrame::opaqueData));

  connection.onOutputWritten(output.size, recycler());
  EXPECT_TRUE(recycled.memory.empty());
  output = gather();
  EXPECT_EQ(output.nbPayloads, 1U);
  EXPECT_EQ(output.size, connection.pendingOutputSize());
  EXPECT_EQ(nbBytesIn(body), 2U * 16384U);
  EXPECT_TRUE(gathered() == pendingOutput());
}

TEST_F(Http2ConnectionZerocopy, NumberOfBuffersIsBounded) {
  static constexpr std::size_t kNbFrames = ZeroCopyState::kMaxBuffers;
  const std::string_view body = send(1, kNbFrames * 16384U, 'a');
  ZerocopyOutput output = gather();
  // The header and the payload of each frame.
  EXPECT_EQ(fragments.size(), ZeroCopyState::kMaxBuffers);
  EXPECT_EQ(output.size, (kNbFrames / 2U) * (FrameHeader::kSize + 16384U));
  EXPECT_TRUE(gathered() == pendingOutput().substr(0, output.size));

  // The rest, from the middle of a frame.
  connection.onOutputWritten(output.size - 5000U, recycler(), true);
  output = gather();
  EXPECT_EQ(fragments.begin()->data(), body.data() + ((kNbFrames / 2U) * 16384U) - 5000U);
  EXPECT_TRUE(gathered() == pendingOutput().substr(0, output.size));
}

// The kernel may still read a payload sent with zerocopy, in part or not, once it is written.
TEST_F(Http2ConnectionZerocopy, MemoryReadByZerocopySendsIsGivenBack) {
  const std::string_view first = send(1, kMinPayloadSize, 'a');
  const std::string_view second = send(3, kMinPayloadSize, 'b');
  const std::string_view third = send(5, kMinPayloadSize, 'c');
  const std::size_t payloadOutputSize = connection.pendingOutputSize() / 3U;
  ASSERT_NE(gather().size, 0U);

  connection.onOutputWritten(payloadOutputSize + 100U, recycler(), true);
  ASSERT_EQ(recycled.memory.size(), 1U);
  EXPECT_EQ(recycled.memory[0].secondBuffer().data(), first.data());
  // The others are copied by the kernel.
  connection.onOutputWritten(connection.pendingOutputSize(), recycler());
  ASSERT_EQ(recycled.memory.size(), 3U);
  EXPECT_EQ(recycled.memory[1].secondBuffer().data(), second.data());
  EXPECT_EQ(recycled.memory[2].secondBuffer().data(), third.data());
  EXPECT_EQ(recycled.zerocopySent, (vector<bool>{true, true, false}));
}

// Only the payload written in part is given back: behind others written whole, and even once a control frame is sent
// ahead of its next frames.
TEST_F(Http2ConnectionZerocopy, PayloadWrittenInPartIsGivenBackWhenDiscarded) {
  static constexpr std::size_t kSize = 3U * 16384U;
  for (const uint32_t nbWritten : {0U, 1U, 2U}) {
    for (const bool sendPing : {false, true}) {
      for (const bool zerocopySent : {false, true}) {
        SCOPED_TRACE(nbWritten);
        SCOPED_TRACE(sendPing);
        SCOPED_TRACE(zerocopySent);
        std::string_view payloads[3];
        std::ranges::generate(payloads, [this] { return send(1, kSize, 'a'); });
        (void)send(3, kMinPayloadSize, 'b');
        connection.onOutputWritten((nbWritten * (kSize + (3U * FrameHeader::kSize))) + 100U, recycler(), zerocopySent);
        ASSERT_EQ(recycled.memory.size(), nbWritten);
        if (sendPing) {
          RawBytes ping;
          WritePingFrame(ping, PingFrame{});
          FeedConnection(connection, ping);
        }
        connection.discardPendingOutput(recycler());
        EXPECT_FALSE(connection.hasPendingOutput());
        ASSERT_EQ(recycled.memory.size(), nbWritten + (zerocopySent ? 1U : 0U));
        if (zerocopySent) {
          EXPECT_TRUE(recycled.zerocopySent.back());
          EXPECT_EQ(recycled.memory.back().secondBuffer().data(), payloads[nbWritten].data());
        }
        recycled = {};
      }
    }
  }
}

// The payload of a small DATA frame may be written directly in the output.
TEST(Http2Connection, InlineDataPayloadIsSentFromItsPlace) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);
  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(connection);

  Http2Stream* pStream = connection.getStream(1);
  ASSERT_NE(pStream, nullptr);
  std::string expected;
  for (const std::size_t size : {std::size_t{1}, std::size_t{100}, std::size_t{1024}}) {
    const std::size_t outputSize = connection.pendingOutputSize();
    std::byte* pData = connection.nextInlineDataPayload(size);
    std::ranges::fill_n(pData, static_cast<std::ptrdiff_t>(size), std::byte{'x'});
    // Nothing is sent before.
    EXPECT_EQ(connection.pendingOutputSize(), outputSize);
    // Fewer bytes than asked for may be sent.
    const std::size_t sentSize = (size + 1U) / 2U;
    ASSERT_EQ(connection.sendData(*pStream, std::span<const std::byte>(pData, sentSize), false), ErrorCode::NoError);
    EXPECT_EQ(connection.pendingOutputSize(), outputSize + FrameHeader::kSize + sentSize);
    expected.append(sentSize, 'x');
  }

  std::string received;
  const auto output = DrainPendingOutput(connection);
  for (std::span<const std::byte> frames(output); !frames.empty();) {
    const FrameHeader header = ParseFrameHeader(frames);
    EXPECT_EQ(header.type(), FrameType::Data);
    received.append(reinterpret_cast<const char*>(frames.data()) + FrameHeader::kSize, header.length());
    frames = frames.subspan(FrameHeader::kSize + header.length());
  }
  EXPECT_EQ(received, expected);
}

// The date given aside is sent like a field of the response, after its status.
TEST(Http2Connection, SendHeadersWithADate) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);
  OpenClientStream(connection, 1);
  OpenClientStream(connection, 3);

  static constexpr std::string_view kDate = "Tue, 22 Dec 2026 12:00:00 GMT";
  const RawChars headers = MakeHttp1HeaderLine("x-field", "value");
  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView(headers), true, nullptr, kDate),
            ErrorCode::NoError);
  const auto withDate = DecodeFirstHeadersFromOutput(DrainPendingOutput(connection));
  ASSERT_TRUE(withDate.decodeSuccess);
  EXPECT_TRUE(withDate.hasDate);
  EXPECT_TRUE(std::ranges::contains(withDate.headers, std::pair<std::string, std::string>(http::Date, kDate)));
  EXPECT_TRUE(std::ranges::contains(withDate.headers, std::pair<std::string, std::string>("x-field", "value")));
  EXPECT_EQ(withDate.headers.size(), 3U);

  ASSERT_EQ(connection.sendHeaders(3, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  EXPECT_FALSE(DecodeFirstHeadersFromOutput(DrainPendingOutput(connection)).hasDate);
}

// Ids that a stream cannot have.
TEST(Http2Connection, NoStreamHasAnIdOutOfTheProtocol) {
  Http2Config config;
  Http2Connection connection(config, true);
  static constexpr uint32_t kOtherIds[]{0U, 1U << 31U, std::numeric_limits<uint32_t>::max()};
  for (const uint32_t streamId : kOtherIds) {
    EXPECT_EQ(connection.getStream(streamId), nullptr);
  }
  AdvanceToOpenAndDrainSettingsAck(connection);
  OpenClientStream(connection, 1);
  for (const uint32_t streamId : kOtherIds) {
    EXPECT_EQ(connection.getStream(streamId), nullptr);
    connection.holdStreamRecvWindow(streamId);
    connection.releaseStreamRecvWindow(streamId);
  }
  EXPECT_FALSE(connection.hasPendingOutput());
}

TEST(Http2Connection, DataOfAnUnknownStreamIsRefused) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);
  const std::byte data[10]{};
  EXPECT_EQ(connection.sendData(1, std::span<const std::byte>(data), true), ErrorCode::ProtocolError);
  EXPECT_EQ(connection.sendData(1, RawBytes(10), 0, 0, true), ErrorCode::ProtocolError);
  const auto [pData, err] = connection.sendDataInline(1, sizeof(data), true);
  EXPECT_EQ(pData, nullptr);
  EXPECT_EQ(err, ErrorCode::ProtocolError);
  EXPECT_FALSE(connection.hasPendingOutput());
}

// The SETTINGS of the peer, and their acknowledgement, adjust the windows of all the streams, however the client chose
// their ids: the ones distant of many ids share the same place in the table of the streams.
TEST(Http2Connection, SettingsAdjustTheWindowsOfStreamsWithDistantIds) {
  Http2Config config;
  config.initialWindowSize = 1000;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);
  static constexpr uint32_t kStreamIds[]{1U, 3U, 1025U, 2049U, 65537U, 65539U};
  for (const uint32_t streamId : kStreamIds) {
    OpenClientStream(connection, streamId);
  }

  static constexpr SettingsEntry kSettings[]{{SettingsParameter::InitialWindowSize, 70000U}};
  RawBytes settings;
  WriteSettingsFrame(settings, kSettings);
  FeedConnection(connection, settings);
  AcknowledgeSettings(connection);
  for (const uint32_t streamId : kStreamIds) {
    const Http2Stream* pStream = connection.getStream(streamId);
    ASSERT_NE(pStream, nullptr) << streamId;
    EXPECT_EQ(pStream->id(), streamId);
    EXPECT_EQ(pStream->sendWindow(), 70000) << streamId;
    EXPECT_EQ(pStream->recvWindow(), 1000) << streamId;
  }
}

// The owner of a stream finalizes it itself once answered: it is not told that it closed.
TEST(Http2Connection, FinalizeAnsweredStreamDoesNotNotifyTheSink) {
  Http2Config config;
  Http2Connection connection(config, true);
  RecordingEventSink sink(connection);
  vector<uint32_t> closedStreams;
  sink.onStreamClosedFn = [&closedStreams](uint32_t streamId) { closedStreams.push_back(streamId); };
  AdvanceToOpenAndDrainSettingsAck(connection);

  for (const uint32_t streamId : {1U, 3U}) {
    FeedConnection(connection,
                   SerializeFrame(FrameHeader(static_cast<uint32_t>(sizeof(kStaticGetRequest)), FrameType::Headers,
                                              FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream, streamId),
                                  kStaticGetRequest));
  }
  EXPECT_EQ(connection.activeStreamCount(), 2U);

  Http2Stream* pStream = connection.getStream(1);
  ASSERT_NE(pStream, nullptr);
  EXPECT_FALSE(connection.finalizeAnsweredStream(*pStream));
  EXPECT_EQ(connection.activeStreamCount(), 2U);
  ASSERT_EQ(connection.sendHeaders(*pStream, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  EXPECT_TRUE(connection.finalizeAnsweredStream(*pStream));
  EXPECT_EQ(connection.activeStreamCount(), 1U);
  EXPECT_TRUE(closedStreams.empty());

  // The other way to finalize a stream tells it.
  ASSERT_EQ(connection.sendHeaders(3, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  EXPECT_TRUE(connection.finalizeSendClosedStream(3));
  EXPECT_EQ(connection.activeStreamCount(), 0U);
  EXPECT_EQ(closedStreams, vector<uint32_t>{3U});
}

// Small data is copied beside its frame header, leaving its owner untouched (the caller may still use its memory).
TEST(Http2Connection, SmallOwnedMessageDataIsCopiedAndLeftToItsOwner) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(connection);

  HttpMessageData owner(RawChars("head"), HttpPayload(std::string(100, 'S')));
  const std::string_view payload = owner.secondBuffer();
  ASSERT_EQ(connection.sendData(1, std::move(owner), std::as_bytes(std::span<const char>(payload)), true),
            ErrorCode::NoError);
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(owner.secondBuffer().data(), payload.data());
  EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 0U);

  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), 1U);
  ASSERT_EQ(fragments.data()[0].size(), FrameHeader::kSize + payload.size());
  EXPECT_EQ(fragments.data()[0].substr(FrameHeader::kSize), payload);
  EXPECT_NE(fragments.data()[0].data() + FrameHeader::kSize, payload.data());
}

// Data refused on a stream that does not exist (or is closed) leaves its owner untouched.
TEST(Http2Connection, OwnedMessageDataRefusedOnUnknownOrClosedStream) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  HttpMessageData owner(RawChars("head"), HttpPayload(std::string(1000, 'R')));
  const std::string_view payload = owner.secondBuffer();
  const auto data = std::as_bytes(std::span<const char>(payload));
  EXPECT_EQ(connection.sendData(1, std::move(owner), data, true), ErrorCode::ProtocolError);

  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(connection.sendData(1, std::move(owner), data, true), ErrorCode::StreamClosed);
  // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(owner.secondBuffer().data(), payload.data());
  EXPECT_EQ(Http2ConnectionTest::NbOutputBlocks(connection), 0U);
}

TEST(Http2Connection, GatherFragmentsExposeEntireOutputQueue) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(connection);

  constexpr std::size_t kBlockCount = 40;
  // Above the inline copy size (each payload is its own output block), all of them within the default stream window.
  constexpr std::size_t kPayloadSize = 1536;
  for (std::size_t blockIndex = 0; blockIndex < kBlockCount; ++blockIndex) {
    RawBytes owner(kPayloadSize);
    owner.setSize(kPayloadSize);
    owner[0] = static_cast<std::byte>(blockIndex);
    ASSERT_EQ(connection.sendData(1, std::move(owner), 0, kPayloadSize, false), ErrorCode::NoError);
  }

  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  ASSERT_EQ(fragments.size(), kBlockCount * 2U);

  std::size_t pendingSize = 0;
  for (const std::string_view fragment : fragments) {
    pendingSize += fragment.size();
  }
  EXPECT_EQ(pendingSize, kBlockCount * (FrameHeader::kSize + kPayloadSize));

  connection.onOutputWritten(pendingSize);
  EXPECT_FALSE(connection.hasPendingOutput());
}

TEST(Http2Connection, OversizedHeaderBlockGathersContinuationWithoutRecopy) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  const std::string largeValue(30000, 'Q');
  RawChars headers;
  headers.append(MakeHttp1HeaderLine("x-large", largeValue));

  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView(headers), true), ErrorCode::NoError);

  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  ASSERT_GE(fragments.size(), 4U);

  const auto firstHeader = ParseFrameHeader(std::as_bytes(std::span(fragments.data()[0])));
  const auto continuationHeader = ParseFrameHeader(std::as_bytes(std::span(fragments.data()[2])));
  EXPECT_EQ(firstHeader.type(), FrameType::Headers);
  EXPECT_EQ(firstHeader.length(), connection.peerSettings().maxFrameSize);
  EXPECT_EQ(continuationHeader.type(), FrameType::Continuation);
  EXPECT_EQ(continuationHeader.streamId(), 1U);
  EXPECT_EQ(fragments.data()[1].data() + fragments.data()[1].size(), fragments.data()[3].data());

  const auto wire = DrainPendingOutput(connection);
  const auto decoded = DecodeFirstHeadersFromOutput(wire);
  ASSERT_TRUE(decoded.foundHeaders);
  ASSERT_TRUE(decoded.decodeSuccess);
  EXPECT_TRUE(std::ranges::any_of(
      decoded.headers, [&](const auto& header) { return header.first == "x-large" && header.second == largeValue; }));
}

// END_STREAM is a flag of the HEADERS frame, END_HEADERS of the last CONTINUATION frame (RFC 9113 §6.2 and §6.10).
TEST(Http2Connection, OversizedHeaderBlockEndsInItsLastContinuationFrame) {
  for (const bool endStream : {false, true}) {
    Http2Connection connection(Http2Config{}, true);
    AdvanceToOpenAndDrainSettingsAck(connection);

    const std::string largeValue(60000, 'Q');
    RawChars headers;
    headers.append(MakeHttp1HeaderLine("x-large", largeValue));
    ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView(headers), endStream), ErrorCode::NoError);

    const std::string wire = PendingOutput(connection);
    const auto frames = ParseWire(wire);
    ASSERT_GE(frames.size(), 4U);
    for (const WireFrame& frame : frames) {
      const bool first = frame.pos == 0;
      const bool last = frame.pos == frames.back().pos;
      EXPECT_EQ(frame.header.type(), first ? FrameType::Headers : FrameType::Continuation);
      EXPECT_EQ(frame.header.streamId(), 1U);
      EXPECT_EQ(frame.header.flags(), first && endStream ? FrameFlags::HeadersEndStream
                                      : last             ? FrameFlags::ContinuationEndHeaders
                                                         : FrameFlags::None);
      if (!last) {
        EXPECT_EQ(frame.header.length(), connection.peerSettings().maxFrameSize);
      }
    }

    const auto decoded = DecodeFirstHeadersFromOutput(DrainPendingOutput(connection));
    ASSERT_TRUE(decoded.decodeSuccess);
    EXPECT_TRUE(std::ranges::any_of(
        decoded.headers, [&](const auto& header) { return header.first == "x-large" && header.second == largeValue; }));
  }
}

TEST(Http2Connection, OversizedHeaderBlockPreservesEarlierBatchedFrames) {
  Http2Config config;
  Http2Connection connection(config, true);
  AdvanceToOpenAndDrainSettingsAck(connection);

  ASSERT_EQ(connection.sendHeaders(1, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);

  const std::string largeValue(30000, 'Q');
  RawChars headers;
  headers.append(MakeHttp1HeaderLine("x-large", largeValue));
  ASSERT_EQ(connection.sendHeaders(3, http::StatusCodeOK, HeadersView(headers), true), ErrorCode::NoError);

  StringViewBuffer fragments;
  connection.getPendingOutputFragments(fragments);
  ASSERT_GE(fragments.size(), 5U);

  const FrameHeader earlierHeaders = ParseFrameHeader(std::as_bytes(std::span(fragments.data()[0])));
  const FrameHeader largeHeaders = ParseFrameHeader(std::as_bytes(std::span(fragments.data()[1])));
  const FrameHeader continuation = ParseFrameHeader(std::as_bytes(std::span(fragments.data()[3])));
  EXPECT_EQ(earlierHeaders.type(), FrameType::Headers);
  EXPECT_EQ(earlierHeaders.streamId(), 1U);
  EXPECT_EQ(largeHeaders.type(), FrameType::Headers);
  EXPECT_EQ(largeHeaders.streamId(), 3U);
  EXPECT_EQ(continuation.type(), FrameType::Continuation);
  EXPECT_EQ(continuation.streamId(), 3U);
  EXPECT_EQ(fragments.data()[2].data() + fragments.data()[2].size(), fragments.data()[4].data());
}

TEST(Http2Connection, ResponseHeadersIncludeDateWhenBodyFollows) {
  Http2Config config;
  Http2Connection server(config, true);
  Http2Connection client(config, false);
  RecordingEventSink clientSink(client);

  // Complete minimal HTTP/2 preface + SETTINGS exchange.
  client.sendClientPreface();
  ASSERT_TRUE(client.hasPendingOutput());
  {
    const auto out = client.getPendingOutput();
    FeedConnection(server, out);  // the preface, then the SETTINGS of the client
    client.onOutputWritten(out.size());
  }

  // Server should respond with its SETTINGS.
  ASSERT_TRUE(server.hasPendingOutput());
  {
    const auto out = server.getPendingOutput();
    auto res = client.processInput(out);
    ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
    server.onOutputWritten(out.size());
  }

  // Drain any ACK/housekeeping output in both directions.
  for (int iter = 0; iter < 64 && (client.hasPendingOutput() || server.hasPendingOutput()); ++iter) {
    if (client.hasPendingOutput()) {
      const auto out = client.getPendingOutput();
      auto res = server.processInput(out);
      ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
      client.onOutputWritten(out.size());
    }
    if (server.hasPendingOutput()) {
      const auto out = server.getPendingOutput();
      auto res = client.processInput(out);
      ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
      server.onOutputWritten(out.size());
    }
  }

  ASSERT_TRUE(server.isOpen());
  ASSERT_TRUE(client.isOpen());

  ASSERT_FALSE(server.hasPendingOutput());
  ASSERT_FALSE(client.hasPendingOutput());

  // Capture decoded response headers.
  SvToSvMap decoded;
  bool gotHeaders = false;
  clientSink.onHeadersDecodedFn = ([&](uint32_t /*streamId*/, const SvToSvMap& headers, bool /*endStream*/) {
    decoded = headers;
    gotHeaders = true;
  });

  // The request of the client opens the stream.
  const uint32_t streamId = 1;
  RawChars request;
  request.append(MakeHttp1HeaderLine(":method", "GET"));
  request.append(MakeHttp1HeaderLine(":scheme", "https"));
  request.append(MakeHttp1HeaderLine(":authority", "example.com"));
  request.append(MakeHttp1HeaderLine(":path", "/"));
  ASSERT_EQ(client.sendHeaders(streamId, http::StatusCode{}, HeadersView(request), true), ErrorCode::NoError);
  while (client.hasPendingOutput()) {
    const auto out = client.getPendingOutput();
    ASSERT_NE(server.processInput(out).action, Http2Connection::ProcessResult::Action::Error);
    client.onOutputWritten(out.size());
  }
  ASSERT_FALSE(server.hasPendingOutput());

  struct RFC7231DateBuf {
    char data[RFC7231DateStrLen];
  };

  // Send response HEADERS (no END_STREAM) + DATA (END_STREAM).
  const RFC7231DateBuf dateBuf = [] {
    RFC7231DateBuf buf{};
    (void)TimeToStringRFC7231(SysClock::now(), buf.data);
    return buf;
  }();

  RawChars headers;
  headers.append(MakeHttp1HeaderLine(":status", "200"));
  headers.append(MakeHttp1HeaderLine(http::ContentType, "text/plain"));
  headers.append(MakeHttp1HeaderLine("x-custom", "original"));
  headers.append(MakeHttp1HeaderLine("x-another", "anothervalue"));
  headers.append(MakeHttp1HeaderLine("x-global", "gvalue"));
  headers.append(MakeHttp1HeaderLine(http::Date, std::string_view{dateBuf.data, RFC7231DateStrLen}));
  headers.append(MakeHttp1HeaderLine(http::ContentLength, "1"));

  ASSERT_EQ(server.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), false), ErrorCode::NoError);

  // Sanity-check: decode the outgoing HEADERS directly from the server output *before* sending DATA.
  ASSERT_TRUE(server.hasPendingOutput());
  {
    const auto out = server.getPendingOutput();
    const auto wire = DecodeFirstHeadersFromOutput(out);
    ASSERT_TRUE(wire.foundHeaders) << "No HEADERS frame found in server output";
    ASSERT_TRUE(wire.decodeSuccess) << "Failed to HPACK-decode server HEADERS";

    // Compare the raw HPACK header block against a locally generated expected block.
    HpackEncoder expectedEncoder(4096, 4096);
    RawBytes expectedBlock;
    expectedEncoder.encode(expectedBlock, ":status", "200");
    expectedEncoder.encode(expectedBlock, http::ContentType, "text/plain");
    expectedEncoder.encode(expectedBlock, "x-custom", "original");
    expectedEncoder.encode(expectedBlock, "x-another", "anothervalue");
    expectedEncoder.encode(expectedBlock, "x-global", "gvalue");
    expectedEncoder.encode(expectedBlock, http::Date, std::string_view{dateBuf.data, RFC7231DateStrLen});
    // Its value differs in most responses: not added to the dynamic table.
    expectedEncoder.encode(expectedBlock, http::ContentLength, "1", HpackEncoder::IndexingMode::WithoutIndexing);

    ASSERT_EQ(wire.headerBlockBytes.size(), expectedBlock.size()) << "Server HPACK block size differs from expected";
    ASSERT_TRUE(std::equal(wire.headerBlockBytes.begin(), wire.headerBlockBytes.end(), expectedBlock.begin()))
        << "Server HPACK block bytes differ from expected";

    if (!wire.hasDate) {
      for (const auto& [name, value] : wire.headers) {
        ADD_FAILURE() << "Wire-decoded header: '" << name << "'='" << value << "'";
      }
      FAIL() << "Missing 'date' in wire-decoded headers";
    }
  }

  static constexpr std::byte body[]{std::byte{'R'}};
  ASSERT_EQ(server.sendData(streamId, body, true), ErrorCode::NoError);

  // Deliver all server output to client.
  while (server.hasPendingOutput()) {
    const auto out = server.getPendingOutput();
    auto res = client.processInput(out);
    ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
    server.onOutputWritten(out.size());
  }

  ASSERT_TRUE(gotHeaders);
  auto it = decoded.find(http::Date);
  if (it == decoded.end()) {
    for (const auto& [name, value] : decoded) {
      ADD_FAILURE() << "Decoded header: '" << name << "'='" << value << "'";
    }
    FAIL() << "Missing 'date' in decoded headers";
  }
  EXPECT_EQ(it->second.size(), RFC7231DateStrLen);
  EXPECT_TRUE(it->second.ends_with("GMT"));
  EXPECT_NE(TryParseTimeRFC7231(it->second), kInvalidTimePoint);
}

// ============================
// Stream Management Tests
// ============================

TEST(Http2Connection, GetStreamNotFound) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  EXPECT_EQ(conn.getStream(1), nullptr);
}

TEST(Http2Connection, SendRstStreamClosesAndDecrementsActiveStreamCount) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  uint32_t closedCount = 0;
  uint32_t resetCount = 0;
  connSink.onStreamClosedFn = ([&closedCount](uint32_t) { ++closedCount; });
  connSink.onStreamResetFn = ([&resetCount](uint32_t, ErrorCode) { ++resetCount; });

  ASSERT_EQ(conn.sendHeaders(1, http::StatusCode{}, HeadersView(std::string{}), false), ErrorCode::NoError);
  // Drain any output produced by sendHeaders so we can observe the RST_STREAM from WINDOW_UPDATE
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }
  EXPECT_EQ(conn.activeStreamCount(), 1U);

  connSink.lastResetByPeer = true;
  conn.sendRstStream(1, ErrorCode::Cancel);

  EXPECT_EQ(conn.activeStreamCount(), 0U);
  EXPECT_EQ(closedCount, 1U);
  EXPECT_EQ(resetCount, 1U);
  EXPECT_FALSE(connSink.lastResetByPeer);  // reset by this endpoint
}

TEST(Http2Connection, RecvRstStreamClosesAndDecrementsActiveStreamCount) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  uint32_t closedCount = 0;
  uint32_t resetCount = 0;
  connSink.onStreamClosedFn = ([&closedCount](uint32_t) { ++closedCount; });
  connSink.onStreamResetFn = ([&resetCount](uint32_t, ErrorCode) { ++resetCount; });

  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView(std::string{}), false), ErrorCode::NoError);
  EXPECT_EQ(conn.activeStreamCount(), 1U);

  const uint32_t code = static_cast<uint32_t>(ErrorCode::Cancel);
  const std::byte payload[]{
      std::byte{static_cast<uint8_t>((code >> 24U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((code >> 16U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((code >> 8U) & 0xFFU)},
      std::byte{static_cast<uint8_t>(code & 0xFFU)},
  };
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::RstStream, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);

  EXPECT_EQ(conn.activeStreamCount(), 0U);
  EXPECT_EQ(closedCount, 1U);
  EXPECT_EQ(resetCount, 1U);
  EXPECT_TRUE(connSink.lastResetByPeer);
}

TEST(Http2Connection, DuplicateRstStreamDoesNotDoubleCloseAccounting) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  uint32_t closedCount = 0;
  uint32_t resetCount = 0;
  connSink.onStreamClosedFn = ([&](uint32_t) { ++closedCount; });
  connSink.onStreamResetFn = ([&](uint32_t, ErrorCode) { ++resetCount; });

  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView(std::string{}), false), ErrorCode::NoError);
  EXPECT_EQ(conn.activeStreamCount(), 1U);

  const uint32_t code = static_cast<uint32_t>(ErrorCode::Cancel);
  const std::byte payload[]{
      std::byte{static_cast<uint8_t>((code >> 24U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((code >> 16U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((code >> 8U) & 0xFFU)},
      std::byte{static_cast<uint8_t>(code & 0xFFU)},
  };
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::RstStream, FrameFlags::None, 1);

  // First RST_STREAM closes the stream.
  {
    auto bytes = SerializeFrame(header, payload);
    auto res = conn.processInput(bytes);
    EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  }

  EXPECT_EQ(conn.activeStreamCount(), 0U);
  EXPECT_EQ(closedCount, 1U);
  EXPECT_EQ(resetCount, 1U);

  // Duplicate RST_STREAM on an already closed (but retained) stream is ignored: neither closed nor reset again.
  {
    auto bytes = SerializeFrame(header, payload);
    auto res = conn.processInput(bytes);
    EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  }

  EXPECT_EQ(conn.activeStreamCount(), 0U);
  EXPECT_EQ(closedCount, 1U);
  EXPECT_EQ(resetCount, 1U);
}

TEST(Http2Connection, ClosedStreamsArePrunedFromMapAfterRetentionLimit) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Close more streams than the retention FIFO keeps.
  const uint32_t streamCountToClose = kClosedStreamsMaxRetainedForTest + 2U;
  for (uint32_t idx = 0; idx < streamCountToClose; ++idx) {
    const uint32_t streamId = 1U + (idx * 2U);
    ASSERT_EQ(conn.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
    EXPECT_EQ(conn.activeStreamCount(), 1U);
    conn.sendRstStream(streamId, ErrorCode::Cancel);
    EXPECT_EQ(conn.activeStreamCount(), 0U);
  }

  // Oldest stream should have been pruned.
  const std::byte dummy[]{std::byte{0}};
  EXPECT_EQ(conn.sendData(1U, dummy, false), ErrorCode::ProtocolError);

  // Most recent stream should still be retained (but closed).
  const uint32_t lastStreamId = 1U + ((streamCountToClose - 1U) * 2U);
  EXPECT_EQ(conn.sendData(lastStreamId, dummy, false), ErrorCode::StreamClosed);
}

// ============================
// GOAWAY Tests
// ============================

TEST(Http2Connection, InitiateGoAway) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  // First establish connection
  auto preface = MakePreface();
  (void)conn.processInput(std::span<const std::byte>(preface.data(), preface.size()));
  conn.onOutputWritten(conn.getPendingOutput().size());

  // Initiate GOAWAY
  conn.initiateGoAway(ErrorCode::NoError, ErrorMsg::NoError);

  EXPECT_EQ(conn.state(), ConnectionState::GoAwaySent);
  EXPECT_TRUE(conn.hasPendingOutput());

  // Check that GOAWAY frame was queued
  auto output = conn.getPendingOutput();
  if (output.size() >= FrameHeader::kSize) {
    FrameHeader header = ParseFrameHeader(output);
    EXPECT_EQ(header.type(), FrameType::GoAway);
    EXPECT_EQ(header.streamId(), 0);
  }
}

TEST(Http2Connection, DoubleGoAwayIgnored) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  auto preface = MakePreface();
  (void)conn.processInput(std::span<const std::byte>(preface.data(), preface.size()));
  conn.onOutputWritten(conn.getPendingOutput().size());

  conn.initiateGoAway(ErrorCode::NoError);
  EXPECT_EQ(conn.state(), ConnectionState::GoAwaySent);

  std::size_t outputSize = conn.getPendingOutput().size();

  // Second GOAWAY should be ignored
  conn.initiateGoAway(ErrorCode::InternalError);

  // Output size shouldn't increase
  EXPECT_EQ(conn.getPendingOutput().size(), outputSize);
}

// The NO_ERROR of a graceful GOAWAY does not tell the peer why its connection closes: a connection error sends its own
// GOAWAY after it (RFC 9113 §5.4.1, §6.8), with the same last stream.
TEST(Http2Connection, ConnectionErrorAfterAGracefulGoAwaySendsItsErrorCode) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);

  conn.initiateGoAway(ErrorCode::NoError, ErrorMsg::ServerDraining);
  const auto gracefulOutput = DrainPendingOutput(conn);
  EXPECT_EQ(ParseSingleGoAway(gracefulOutput).errorCode, ErrorCode::NoError);

  constexpr std::byte pingPayload[8]{};
  const auto pingOnStream = SerializeFrame(FrameHeader(8U, FrameType::Ping, FrameFlags::None, 1), pingPayload);
  const auto res = conn.processInput(pingOnStream);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(conn.state(), ConnectionState::Closed);

  const auto errorOutput = DrainPendingOutput(conn);
  const GoAwayFrame goAway = ParseSingleGoAway(errorOutput);
  EXPECT_EQ(goAway.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(goAway.lastStreamId, 1U);
}

// ============================
// Settings Tests
// ============================

// The connection preface of a client goes on with a SETTINGS frame (RFC 9113 §3.4): no other frame can come first.
TEST(Http2Connection, FirstFrameAfterThePrefaceMustBeSettings) {
  constexpr std::byte pingPayload[8]{};
  const vector<std::byte> firstFrames[]{
      StaticGetRequestFrame(1),
      SerializeFrame(FrameHeader(8U, FrameType::Ping, FrameFlags::None, 0), pingPayload),
      SerializeFrame(FrameHeader(0, FrameType::Settings, FrameFlags::SettingsAck, 0), {}),
  };

  for (const auto& firstFrame : firstFrames) {
    Http2Config config;
    Http2Connection conn(config, true);
    RecordingEventSink connSink(conn);
    AdvanceToAwaitingSettingsAndDrainSettings(conn);

    const auto res = conn.processInput(firstFrame);
    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
    EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
    EXPECT_EQ(res.errorMsg, ErrorMsg::ExpectedSETTINGSFrame);
    EXPECT_EQ(conn.state(), ConnectionState::Closed);
    EXPECT_EQ(conn.getStream(1), nullptr);

    const auto output = DrainPendingOutput(conn);
    EXPECT_EQ(ParseSingleGoAway(output).errorCode, ErrorCode::ProtocolError);
  }
}

// The type of the first frame is known with its whole header only, and its payload may come in a later read. The frames
// behind it do not have to wait for another read.
TEST(Http2Connection, FirstSettingsFrameMayBeSplitAndFollowedByARequest) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  RawBytes input;
  const SettingsEntry settingsEntries[]{
      SettingsEntry{SettingsParameter::MaxConcurrentStreams, 10U},
  };
  WriteSettingsFrame(input, settingsEntries);
  const auto request = StaticGetRequestFrame(1);
  input.append(request.data(), request.size());
  const std::span<const std::byte> inputSpan(input.data(), input.size());

  for (const std::size_t size : {FrameHeader::kSize - 1U, FrameHeader::kSize}) {
    const auto res = conn.processInput(inputSpan.first(size));
    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Continue);
    EXPECT_EQ(res.bytesConsumed, 0U);
    EXPECT_EQ(conn.state(), ConnectionState::AwaitingSettings);
  }

  FeedConnection(conn, inputSpan);
  EXPECT_EQ(conn.state(), ConnectionState::Open);
  EXPECT_NE(conn.getStream(1), nullptr);
}

// A drain can reach a connection between the preface and the first frame of its client. The connection has no stream:
// its GOAWAY tells that no request was processed, it closes at once, and a request still reaching it is not served.
TEST(Http2Connection, GoAwayBeforeTheFirstFrameOfTheClientServesNoRequest) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  conn.initiateGoAway(ErrorCode::NoError, ErrorMsg::ServerDraining);
  EXPECT_EQ(conn.state(), ConnectionState::GoAwaySent);
  EXPECT_TRUE(conn.goAwayCompleted());
  const auto output = DrainPendingOutput(conn);
  const GoAwayFrame goAway = ParseSingleGoAway(output);
  EXPECT_EQ(goAway.errorCode, ErrorCode::NoError);
  EXPECT_EQ(goAway.lastStreamId, 0U);

  FeedConnection(conn, StaticGetRequestFrame(1));
  EXPECT_EQ(conn.getStream(1), nullptr);
  EXPECT_EQ(conn.lastPeerStreamId(), 0U);
  EXPECT_FALSE(conn.hasPendingOutput());
}

// The preface of a server is a SETTINGS frame too, which must be the first frame it sends (RFC 9113 §3.4): a GOAWAY
// cannot come before it either, its error code and debug data being lost.
TEST(Http2Connection, ClientRejectsAFirstFrameOtherThanSettings) {
  const auto settingsAck = SerializeFrame(FrameHeader(0, FrameType::Settings, FrameFlags::SettingsAck, 0), {});
  RawBytes goAway;
  WriteGoAwayFrame(goAway, 0, ErrorCode::EnhanceYourCalm, ErrorMsg::NoError);
  const std::span<const std::byte> firstFrames[2]{
      std::span<const std::byte>(settingsAck),
      std::span<const std::byte>(goAway.data(), goAway.size()),
  };

  for (const std::span<const std::byte> firstFrame : firstFrames) {
    Http2Config config;
    Http2Connection conn(config, false);
    RecordingEventSink connSink(conn);
    conn.sendClientPreface();
    (void)DrainPendingOutput(conn);
    ASSERT_EQ(conn.state(), ConnectionState::AwaitingSettings);

    const auto res = conn.processInput(firstFrame);
    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
    EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
    EXPECT_EQ(res.errorMsg, ErrorMsg::ExpectedSETTINGSFrame);
    EXPECT_EQ(conn.state(), ConnectionState::Closed);
  }
}

TEST(Http2Connection, LocalSettings) {
  Http2Config config;
  config.maxConcurrentStreams = 200;
  config.initialWindowSize = 1048576;
  config.maxFrameSize = 32768;

  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  const auto& localSettings = conn.localSettings();
  EXPECT_EQ(localSettings.maxConcurrentStreams, 200U);
  EXPECT_EQ(localSettings.initialWindowSize, 1048576U);
  EXPECT_EQ(localSettings.maxFrameSize, 32768U);
}

TEST(Http2Connection, DefaultPeerSettings) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  const auto& peerSettings = conn.peerSettings();
  EXPECT_EQ(peerSettings.headerTableSize, 4096U);
  EXPECT_EQ(peerSettings.maxConcurrentStreams, 100U);
  EXPECT_EQ(peerSettings.initialWindowSize, 65535U);
  EXPECT_EQ(peerSettings.maxFrameSize, 16384U);
}

// ============================
// Flow Control Tests
// ============================

TEST(Http2Connection, ConnectionFlowControl) {
  Http2Config config;
  config.connectionWindowSize = 1048576;  // 1MB

  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  // Initial send window is the RFC default (65535)
  EXPECT_EQ(conn.connectionSendWindow(), 65535);

  // Receive window should be set to our configured value
  EXPECT_EQ(conn.connectionRecvWindow(), 1048576);
}

// ============================
// Callback Tests
// ============================

TEST(Http2Connection, SetCallbacks) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  bool headersCalled = false;
  bool dataCalled = false;
  bool resetCalled = false;
  bool closedCalled = false;
  bool goawayCalled = false;

  connSink.onHeadersDecodedFn = ([&](uint32_t, const SvToSvMap&, bool) { headersCalled = true; });
  connSink.onDataFn = ([&](uint32_t, std::span<const std::byte>, bool) { dataCalled = true; });
  connSink.onStreamResetFn = ([&](uint32_t, ErrorCode) { resetCalled = true; });
  connSink.onStreamClosedFn = ([&](uint32_t) { closedCalled = true; });
  connSink.onGoAwayFn = ([&](uint32_t, ErrorCode, std::string_view) { goawayCalled = true; });

  // Callbacks are set but not called yet
  EXPECT_FALSE(headersCalled);
  EXPECT_FALSE(dataCalled);
  EXPECT_FALSE(resetCalled);
  EXPECT_FALSE(closedCalled);
  EXPECT_FALSE(goawayCalled);
}

// ============================
// PING Tests
// ============================

TEST(Http2Connection, SendPing) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  // First establish connection
  auto preface = MakePreface();
  (void)conn.processInput(std::span<const std::byte>(preface.data(), preface.size()));
  conn.onOutputWritten(conn.getPendingOutput().size());

  PingFrame pingFrame;
  pingFrame.isAck = false;
  static constexpr std::byte opaqueData[]{
      std::byte{0x01}, std::byte{0x02}, std::byte{0x03}, std::byte{0x04},
      std::byte{0x05}, std::byte{0x06}, std::byte{0x07}, std::byte{0x08},
  };

  std::memcpy(pingFrame.opaqueData, opaqueData, sizeof(opaqueData));

  conn.sendPing(pingFrame);

  EXPECT_TRUE(conn.hasPendingOutput());

  auto output = conn.getPendingOutput();
  if (output.size() >= FrameHeader::kSize) {
    FrameHeader header = ParseFrameHeader(output);
    EXPECT_EQ(header.type(), FrameType::Ping);
    EXPECT_EQ(header.length(), 8U);
    EXPECT_EQ(header.streamId(), 0);
  }
}

// ============================
// Window Update Tests
// ============================

TEST(Http2Connection, SendWindowUpdate) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  auto preface = MakePreface();
  (void)conn.processInput(std::span<const std::byte>(preface.data(), preface.size()));
  conn.onOutputWritten(conn.getPendingOutput().size());

  int32_t initialWindow = conn.connectionRecvWindow();
  conn.sendWindowUpdate(0, 4096);

  EXPECT_EQ(conn.connectionRecvWindow(), initialWindow + 4096);
  EXPECT_TRUE(conn.hasPendingOutput());
}

// ============================
// RST_STREAM Tests
// ============================

TEST(Http2Connection, SendRstStream) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);

  conn.sendRstStream(1, ErrorCode::Cancel);

  EXPECT_TRUE(conn.hasPendingOutput());

  auto output = conn.getPendingOutput();
  if (output.size() >= FrameHeader::kSize) {
    FrameHeader header = ParseFrameHeader(output);
    EXPECT_EQ(header.type(), FrameType::RstStream);
    EXPECT_EQ(header.length(), 4U);
    EXPECT_EQ(header.streamId(), 1U);
  }
}

// ============================
// Empty Input Tests
// ============================

TEST(Http2Connection, ProcessEmptyInput) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  auto result = conn.processInput(std::span<const std::byte>{});

  EXPECT_EQ(result.action, Http2Connection::ProcessResult::Action::Continue);
  EXPECT_EQ(result.bytesConsumed, 0);
}

// ============================
// Frame processing error paths (connection errors)
// ============================

TEST(Http2Connection, SettingsFrameOnNonZeroStreamIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  const FrameHeader header(0, FrameType::Settings, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, std::span<const std::byte>{});
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  // Search pending output for a GOAWAY frame
  bool foundGoAway = false;
  std::size_t pos = 0;
  while (pos + FrameHeader::kSize <= out.size()) {
    FrameHeader fh = ParseFrameHeader(out.subspan(pos, FrameHeader::kSize));
    if (fh.type() == FrameType::GoAway) {
      foundGoAway = true;
      break;
    }
    pos += FrameHeader::kSize + fh.length();
  }
  EXPECT_TRUE(foundGoAway);
}

TEST(Http2Connection, SettingsFrameInvalidLengthIsFrameSizeError) {
  // Les entrées SETTINGS font 6 octets chacune ; 5 octets est invalide.
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  std::byte payload[]{std::byte{0x00}, std::byte{0x01}, std::byte{0x00}, std::byte{0x00}, std::byte{0x10}};

  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Settings, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

TEST(Http2Connection, SettingsFrameInvalidEnablePushIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  // ENABLE_PUSH must be 0 or 1.
  auto bytes = MakeEnablePushSettingsFrame(std::byte{0x02});
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(res.errorMsg, ErrorMsg::InvalidENABLE_PUSHValue);
}

TEST(Http2Connection, ServerAcceptsEnablePushFromClient) {
  // Clients may advertise SETTINGS_ENABLE_PUSH = 1 (browsers used to): the server simply never pushes.
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  auto bytes = MakeEnablePushSettingsFrame(std::byte{0x01});
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::OutputReady);
  EXPECT_EQ(res.bytesConsumed, bytes.size());
  EXPECT_EQ(conn.state(), ConnectionState::Open);
}

TEST(Http2Connection, ClientRejectsEnablePushFromServer) {
  // RFC 9113 §6.5.2: a client MUST treat SETTINGS_ENABLE_PUSH = 1 from a server as a PROTOCOL_ERROR.
  Http2Config config;
  Http2Connection client(config, false);
  RecordingEventSink clientSink(client);
  client.sendClientPreface();
  (void)DrainPendingOutput(client);

  auto bytes = MakeEnablePushSettingsFrame(std::byte{0x01});
  auto res = client.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(res.errorMsg, ErrorMsg::InvalidENABLE_PUSHValue);
}

TEST(Http2Connection, ClientAcceptsEnablePushZeroFromServer) {
  Http2Config config;
  Http2Connection client(config, false);
  RecordingEventSink clientSink(client);
  client.sendClientPreface();
  (void)DrainPendingOutput(client);

  auto bytes = MakeEnablePushSettingsFrame(std::byte{0x00});
  auto res = client.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::OutputReady);
  EXPECT_EQ(client.state(), ConnectionState::Open);
}

TEST(Http2Connection, SettingsAlwaysAdvertiseEnablePushZero) {
  // A server MUST NOT advertise SETTINGS_ENABLE_PUSH = 1 (RFC 9113 §6.5.2): clients such as curl (nghttp2) answer
  // it with a PROTOCOL_ERROR GOAWAY. Clients do not accept pushes either. The deprecated enablePush is ignored.
  Http2Config config;
  config.enablePush = true;
  for (const bool isServer : {true, false}) {
    Http2Connection conn(config, isServer);
    RecordingEventSink connSink(conn);
    if (isServer) {
      auto preface = MakePreface();
      (void)conn.processInput(preface);
    } else {
      conn.sendClientPreface();
    }
    const auto output = DrainPendingOutput(conn);
    std::span<const std::byte> frames(output.data(), output.size());
    if (!isServer) {
      ASSERT_GE(frames.size(), kConnectionPreface.size());
      frames = frames.subspan(kConnectionPreface.size());
    }
    ASSERT_GE(frames.size(), FrameHeader::kSize);
    const FrameHeader header = ParseFrameHeader(frames);
    ASSERT_EQ(header.type(), FrameType::Settings);
    ASSERT_GE(frames.size(), FrameHeader::kSize + header.length());
    const auto payload = frames.subspan(FrameHeader::kSize, header.length());

    bool foundEnablePush = false;
    for (std::size_t pos = 0; pos + 6 <= std::size(payload); pos += 6) {
      if (payload[pos] == std::byte{0x00} && payload[pos + 1] == std::byte{0x02}) {
        foundEnablePush = true;
        EXPECT_TRUE(std::ranges::all_of(payload.subspan(pos + 2, 4), [](std::byte bt) { return bt == std::byte{0}; }))
            << "isServer=" << isServer;
      }
    }
    EXPECT_TRUE(foundEnablePush) << "isServer=" << isServer;
  }
}

TEST(Http2Connection, ClientRejectsPushPromise) {
  // aeronet clients advertise SETTINGS_ENABLE_PUSH = 0, so a PUSH_PROMISE is a PROTOCOL_ERROR (RFC 9113 §6.6).
  // The server side is covered by UnexpectedPushPromiseIsProtocolError.
  Http2Config config;
  Http2Connection client(config, false);
  RecordingEventSink clientSink(client);
  AdvanceClientToOpen(client);

  // Promised stream id 2 on stream 1, with an empty header block.
  const std::byte payload[]{std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x02}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::PushPromise,
                           FrameFlags::HeadersEndHeaders, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = client.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(res.errorMsg, ErrorMsg::UnexpectedPUSH_PROMISE);
}

TEST(Http2Connection, SettingsFrameInvalidMaxFrameSizeIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  // MAX_FRAME_SIZE must be in [16384, 16777215]. Provide 16383.
  std::byte entry[]{
      std::byte{0x00}, std::byte{0x05},                                    // SETTINGS_MAX_FRAME_SIZE
      std::byte{0x00}, std::byte{0x00}, std::byte{0x3F}, std::byte{0xFF},  // 16383
  };

  const FrameHeader header(static_cast<uint32_t>(std::size(entry)), FrameType::Settings, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, entry);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Connection, SettingsInitialWindowSizeTooLargeIsFlowControlError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  // SETTINGS_INITIAL_WINDOW_SIZE (0x04) with value 0x80000000 (> 0x7FFFFFFF)
  std::byte entry[]{
      std::byte{0x00}, std::byte{0x04},  // SETTINGS_INITIAL_WINDOW_SIZE
      std::byte{0x80}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
  };

  const FrameHeader header(static_cast<uint32_t>(std::size(entry)), FrameType::Settings, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, entry);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FlowControlError);
  EXPECT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  bool foundGoAway2 = false;
  std::size_t pos2 = 0;
  while (pos2 + FrameHeader::kSize <= out.size()) {
    FrameHeader fh = ParseFrameHeader(out.subspan(pos2, FrameHeader::kSize));
    if (fh.type() == FrameType::GoAway) {
      foundGoAway2 = true;
      break;
    }
    pos2 += FrameHeader::kSize + fh.length();
  }
  EXPECT_TRUE(foundGoAway2);
}

TEST(Http2Connection, UnknownSettingsParameterIsIgnored) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  // Use an unknown SETTINGS parameter ID (0xFFFF) with an arbitrary value=1
  std::byte entry[]{
      std::byte{0xFF}, std::byte{0xFF},  // unknown ID 0xFFFF
      std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
  };

  const FrameHeader header(static_cast<uint32_t>(std::size(entry)), FrameType::Settings, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, entry);
  auto res = conn.processInput(bytes);

  // Should not be a connection error and connection should transition to Open
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(conn.state(), ConnectionState::Open);

  // A SETTINGS ACK should be emitted
  EXPECT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);

  bool foundSettingsAck = false;
  std::size_t pos = 0;
  while (pos + FrameHeader::kSize <= out.size()) {
    FrameHeader fh = ParseFrameHeader(out.subspan(pos, FrameHeader::kSize));
    if (fh.type() == FrameType::Settings && fh.flags() == FrameFlags::SettingsAck) {
      foundSettingsAck = true;
      break;
    }
    pos += FrameHeader::kSize + fh.length();
  }
  EXPECT_TRUE(foundSettingsAck);
}

TEST(Http2Connection, SettingsFrameEmptyAckIsAcceptedAndNoResponseSent) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  const FrameHeader header(0, FrameType::Settings, FrameFlags::SettingsAck, 0);

  auto bytes = SerializeFrame(header, std::span<const std::byte>{});
  auto res = conn.processInput(bytes);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Continue);
  EXPECT_EQ(res.errorCode, ErrorCode::NoError);
  EXPECT_FALSE(conn.hasPendingOutput());
}

TEST(Http2Connection, SettingsAckFrameWithPayloadIsFrameSizeError) {
  // Un ACK doit avoir un payload vide (RFC 9113 §6.5).
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  std::byte payload[]{
      std::byte{0x00}, std::byte{0x01}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
  };

  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Settings, FrameFlags::SettingsAck, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

TEST(Http2Connection, SettingsFrameWithEntriesAppliesSettingsAndSendsAck) {
  // Fusionne ParseSettingsFrameWithEntries + RoundTripSettingsFrame :
  // 3 entrées, on vérifie l'acceptation et l'ACK renvoyé.
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  std::byte payload[]{
      std::byte{0x00}, std::byte{0x01}, std::byte{0x00},
      std::byte{0x00}, std::byte{0x20}, std::byte{0x00},  // HEADER_TABLE_SIZE=8192
      std::byte{0x00}, std::byte{0x03}, std::byte{0x00},
      std::byte{0x00}, std::byte{0x00}, std::byte{0x32},  // MAX_CONCURRENT_STREAMS=50
      std::byte{0x00}, std::byte{0x05}, std::byte{0x00},
      std::byte{0x00}, std::byte{0x80}, std::byte{0x00},  // MAX_FRAME_SIZE=32768
  };

  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Settings, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::OutputReady);
  EXPECT_EQ(res.errorCode, ErrorCode::NoError);

  ASSERT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  FrameHeader ackHeader = ParseFrameHeader(out.subspan(0, FrameHeader::kSize));
  EXPECT_EQ(ackHeader.type(), FrameType::Settings);
  EXPECT_TRUE(ackHeader.hasFlag(FrameFlags::SettingsAck));
  EXPECT_EQ(ackHeader.length(), 0U);
}

TEST(Http2Connection, SettingsFrameInitialWindowSizeTooLargeIsFlowControlError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  // 0x80000000 > 0x7FFFFFFF
  std::byte payload[]{
      std::byte{0x00}, std::byte{0x04}, std::byte{0x80}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
  };

  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Settings, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FlowControlError);
}

TEST(Http2Connection, PingFrameOnNonZeroStreamIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  constexpr std::byte payload[]{
      std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8},
  };
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Ping, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Connection, PingFrameInvalidLengthIsFrameSizeError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  constexpr std::byte payload[]{
      std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7},
  };
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Ping, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

TEST(Http2Connection, PingAckFrameIsAcceptedAndNoResponseSent) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  std::byte payload[]{
      std::byte{0xAA}, std::byte{0xBB}, std::byte{0xCC}, std::byte{0xDD},
      std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44},
  };
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Ping, FrameFlags::PingAck, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);

  // Handler should accept the PING ACK and not produce output
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Continue);
  EXPECT_EQ(res.errorCode, ErrorCode::NoError);
  EXPECT_FALSE(conn.hasPendingOutput());
}

TEST(Http2Connection, GoAwayFrameInvalidLengthIsFrameSizeError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  const std::byte payload[]{
      std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
  };
  const FrameHeader header(static_cast<uint32_t>(sizeof(payload)), FrameType::GoAway, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

TEST(Http2Connection, GoAwayFrameOnNonZeroStreamIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Minimal valid GOAWAY payload is 8 bytes (last-stream-id + error-code) optionally with debug data
  std::byte payload[]{
      std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
  };
  // Non-zero stream id should be protocol error
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::GoAway, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Connection, WindowUpdateInvalidLengthIsFrameSizeError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  std::byte payload[]{std::byte{0}, std::byte{0}, std::byte{1}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::WindowUpdate, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

TEST(Http2Connection, WindowUpdateConnectionOverflowIsFlowControlError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // WINDOW_UPDATE payload is 4 bytes. Use increment 0x7FFFFFFF to cause newWindow > 0x7FFFFFFF
  const uint32_t increment = 0x7FFFFFFFU;
  std::byte payload[]{
      std::byte{static_cast<uint8_t>((increment >> 24U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((increment >> 16U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((increment >> 8U) & 0xFFU)},
      std::byte{static_cast<uint8_t>(increment & 0xFFU)},
  };

  // Connection-level
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::WindowUpdate, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FlowControlError);

  // A GOAWAY should be queued as part of connectionError handling
  EXPECT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  bool foundGoAway = false;
  std::size_t pos = 0;
  while (pos + FrameHeader::kSize <= out.size()) {
    FrameHeader fh = ParseFrameHeader(out.subspan(pos, FrameHeader::kSize));
    if (fh.type() == FrameType::GoAway) {
      foundGoAway = true;
      break;
    }
    pos += FrameHeader::kSize + fh.length();
  }
  EXPECT_TRUE(foundGoAway);
}

// A decrease of SETTINGS_INITIAL_WINDOW_SIZE can make the window of a stream negative (RFC 9113 §6.9.2): it is not an
// error, DATA waits for enough WINDOW_UPDATE credit, but an empty DATA frame can still end the stream (§6.9.1).
TEST(Http2Connection, SettingsInitialWindowSizeDecreaseCanMakeStreamWindowNegative) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  ASSERT_EQ(conn.sendHeaders(3, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);

  // The window of stream 1 is consumed, the one of stream 3 is not. The connection window bounds both: a WINDOW_UPDATE
  // gives room for all the DATA of the test.
  const uint32_t initialWindow = conn.peerSettings().initialWindowSize;
  RawBytes windowUpdate;
  WriteWindowUpdateFrame(windowUpdate, 0, 4U * initialWindow);
  FeedConnection(conn, windowUpdate);
  const vector<std::byte> payload(initialWindow, std::byte{'x'});
  ASSERT_EQ(conn.sendData(1U, payload, false), ErrorCode::NoError);
  (void)DrainPendingOutput(conn);

  RawBytes settings;
  const SettingsEntry settingsEntries[]{SettingsEntry{SettingsParameter::InitialWindowSize, 0U}};
  WriteSettingsFrame(settings, settingsEntries);
  const auto res = conn.processInput(settings);
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_TRUE(conn.isOpen());
  EXPECT_EQ(conn.peerSettings().initialWindowSize, 0U);
  const auto output = DrainPendingOutput(conn);
  ASSERT_EQ(output.size(), FrameHeader::kSize);
  const FrameHeader ack = ParseFrameHeader(std::span<const std::byte>(output));
  EXPECT_EQ(ack.type(), FrameType::Settings);
  EXPECT_TRUE(ack.hasFlag(FrameFlags::SettingsAck));

  Http2Stream* pStream1 = conn.getStream(1);
  Http2Stream* pStream3 = conn.getStream(3);
  ASSERT_NE(pStream1, nullptr);
  ASSERT_NE(pStream3, nullptr);
  EXPECT_EQ(pStream1->sendWindow(), -static_cast<int32_t>(initialWindow));
  EXPECT_EQ(pStream3->sendWindow(), 0);

  // A WINDOW_UPDATE leaving the window negative does not allow any DATA.
  windowUpdate.clear();
  WriteWindowUpdateFrame(windowUpdate, 1, initialWindow - 1U);
  FeedConnection(conn, windowUpdate);
  EXPECT_EQ(pStream1->sendWindow(), -1);
  EXPECT_EQ(conn.sendData(1U, std::span<const std::byte>(payload).first(1), false), ErrorCode::FlowControlError);
  EXPECT_EQ(pStream1->sendWindow(), -1);

  // The next one does.
  windowUpdate.clear();
  WriteWindowUpdateFrame(windowUpdate, 1, 101U);
  FeedConnection(conn, windowUpdate);
  EXPECT_EQ(pStream1->sendWindow(), 100);
  EXPECT_EQ(conn.sendData(1U, std::span<const std::byte>(payload).first(100), false), ErrorCode::NoError);
  EXPECT_EQ(pStream1->sendWindow(), 0);

  // A larger SETTINGS_INITIAL_WINDOW_SIZE gives the difference back to every stream.
  settings.clear();
  const SettingsEntry largerSettingsEntries[]{SettingsEntry{SettingsParameter::InitialWindowSize, 1000U}};
  WriteSettingsFrame(settings, largerSettingsEntries);
  FeedConnection(conn, settings);
  EXPECT_EQ(pStream1->sendWindow(), 1000);
  EXPECT_EQ(pStream3->sendWindow(), 1000);

  // Back to a negative window, an empty DATA frame still ends the stream.
  ASSERT_EQ(conn.sendData(1U, std::span<const std::byte>(payload).first(1000), false), ErrorCode::NoError);
  settings.clear();
  WriteSettingsFrame(settings, settingsEntries);
  FeedConnection(conn, settings);
  EXPECT_EQ(pStream1->sendWindow(), -1000);
  EXPECT_EQ(conn.sendData(1U, std::span<const std::byte>{}, true), ErrorCode::NoError);
  EXPECT_EQ(pStream1->state(), StreamState::HalfClosedLocal);
  EXPECT_TRUE(conn.isOpen());
}

// An increase of SETTINGS_INITIAL_WINDOW_SIZE is credit granted to every stream (RFC 9113 §6.9.2): the sink is notified
// as for a WINDOW_UPDATE of the connection, once per frame whatever the number of streams, so that the sends waiting
// for credit resume. A decrease, the same value or other settings grant nothing.
TEST(Http2Connection, SettingsInitialWindowSizeIncreaseIsNotifiedAsCreditForEveryStream) {
  struct WindowUpdate {
    uint32_t streamId;
    uint32_t increment;
  };

  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  vector<WindowUpdate> windowUpdates;
  connSink.onWindowUpdateFn = [&windowUpdates](uint32_t streamId, uint32_t increment) {
    windowUpdates.emplace_back(streamId, increment);
  };
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  ASSERT_EQ(conn.sendHeaders(3, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);

  const auto feedSettings = [&conn](std::span<const SettingsEntry> entries) {
    RawBytes settings;
    WriteSettingsFrame(settings, entries);
    FeedConnection(conn, settings);
    (void)DrainPendingOutput(conn);
  };
  const SettingsEntry decrease[]{{SettingsParameter::InitialWindowSize, 1000U}};
  feedSettings(decrease);
  feedSettings(decrease);
  const SettingsEntry otherSetting[]{{SettingsParameter::MaxConcurrentStreams, 10U}};
  feedSettings(otherSetting);
  EXPECT_TRUE(windowUpdates.empty());

  // The last value of the frame applies.
  const SettingsEntry increases[]{
      {SettingsParameter::InitialWindowSize, 5000U},
      {SettingsParameter::InitialWindowSize, 70000U},
  };
  feedSettings(increases);
  ASSERT_EQ(windowUpdates.size(), 1U);
  EXPECT_EQ(windowUpdates[0].streamId, 0U);
  EXPECT_EQ(windowUpdates[0].increment, 69000U);
  for (const uint32_t streamId : {1U, 3U}) {
    ASSERT_NE(conn.getStream(streamId), nullptr);
    EXPECT_EQ(conn.getStream(streamId)->sendWindow(), 70000) << streamId;
  }
}

TEST(Http2Connection, SettingsInitialWindowSizeStreamWindowOverflow) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Create a stream
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);

  // Bring stream send window up to INT32_MAX by issuing a single increase
  // increment: INT32_MAX - initialWindow
  constexpr int32_t kMaxWindow = std::numeric_limits<int32_t>::max();
  const uint32_t initialWindow = conn.peerSettings().initialWindowSize;
  Http2Stream* pStream = conn.getStream(1);
  ASSERT_NE(pStream, nullptr);

  const uint32_t increment =
      static_cast<uint32_t>(static_cast<int64_t>(kMaxWindow) - static_cast<int64_t>(initialWindow));
  const ErrorCode incErr = pStream->increaseSendWindow(increment);
  EXPECT_EQ(incErr, ErrorCode::NoError);

  // Now apply SETTINGS_INITIAL_WINDOW_SIZE = initialWindow + 1 which will
  // cause newWindow = kMaxWindow + 1 -> overflow and should return FlowControlError
  const uint32_t newInitial = initialWindow + 1U;
  std::byte entry[]{
      std::byte{0x00},
      std::byte{0x04},  // SETTINGS_INITIAL_WINDOW_SIZE
      std::byte{static_cast<uint8_t>((newInitial >> 24U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((newInitial >> 16U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((newInitial >> 8U) & 0xFFU)},
      std::byte{static_cast<uint8_t>(newInitial & 0xFFU)},
  };

  const FrameHeader header(static_cast<uint32_t>(std::size(entry)), FrameType::Settings, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, entry);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FlowControlError);
  EXPECT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  bool foundGoAway2 = false;
  std::size_t pos2 = 0;
  while (pos2 + FrameHeader::kSize <= out.size()) {
    FrameHeader fh = ParseFrameHeader(out.subspan(pos2, FrameHeader::kSize));
    if (fh.type() == FrameType::GoAway) {
      foundGoAway2 = true;
      break;
    }
    pos2 += FrameHeader::kSize + fh.length();
  }
  EXPECT_TRUE(foundGoAway2);
}

// ============================
// Frame processing error paths (stream errors)
// ============================

TEST(Http2Connection, WindowUpdateZeroIncrementOnStreamSendsRstStream) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);

  std::byte payload[]{std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::WindowUpdate, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::OutputReady);
  EXPECT_EQ(res.errorCode, ErrorCode::NoError);
  ASSERT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  const auto outHeader = ParseFrameHeader(out);
  EXPECT_EQ(outHeader.type(), FrameType::RstStream);
  ASSERT_EQ(outHeader.length(), 4U);

  RstStreamFrame rst;
  const auto payloadView = out.subspan(FrameHeader::kSize, outHeader.length());
  ASSERT_EQ(ParseRstStreamFrame(payloadView, rst), FrameParseResult::Ok);
  EXPECT_EQ(rst.errorCode, ErrorCode::ProtocolError);
}

// RFC 9113 §5.1: no frame can be sent on a closed stream, so even an increment that is a stream error on an open stream
// is ignored. The stream may still be known to the connection, or already forgotten.
TEST(Http2Connection, WindowUpdateOnClosedStreamIsIgnored) {
  static constexpr uint32_t kSkippedStream = 1;
  static constexpr uint32_t kClosedStream = 3;
  for (const uint32_t increment : {0U, 100U, kMaxWindowSize}) {
    Http2Config config;
    Http2Connection conn(config, true);
    RecordingEventSink connSink(conn);
    int nbWindowUpdates = 0;
    connSink.onWindowUpdateFn = [&nbWindowUpdates](uint32_t, uint32_t) { ++nbWindowUpdates; };
    AdvanceToOpenAndDrainSettingsAck(conn);
    OpenClientStream(conn, kClosedStream);
    conn.sendRstStream(kClosedStream, ErrorCode::Cancel);
    (void)DrainPendingOutput(conn);
    ASSERT_EQ(conn.getStream(kSkippedStream), nullptr);
    ASSERT_NE(conn.getStream(kClosedStream), nullptr);
    ASSERT_TRUE(conn.getStream(kClosedStream)->isClosed());

    for (const uint32_t streamId : {kSkippedStream, kClosedStream}) {
      RawBytes frame;
      WriteWindowUpdateFrame(frame, streamId, increment);

      const auto res = conn.processInput(frame);

      EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Continue) << streamId << " " << increment;
      EXPECT_FALSE(conn.hasPendingOutput()) << streamId << " " << increment;
    }
    EXPECT_EQ(nbWindowUpdates, 0);
    EXPECT_TRUE(conn.isOpen());
  }
}

TEST(Http2Connection, WindowUpdateStreamOverflowSendsRstStream) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Create a stream
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);

  // Bring stream send window up to INT32_MAX by issuing a single increase
  // increment: INT32_MAX - initialWindow
  constexpr int32_t kMaxWindow = std::numeric_limits<int32_t>::max();
  const uint32_t initialWindow = conn.peerSettings().initialWindowSize;
  Http2Stream* pStream = conn.getStream(1);
  ASSERT_NE(pStream, nullptr);

  const uint32_t increment =
      static_cast<uint32_t>(static_cast<int64_t>(kMaxWindow) - static_cast<int64_t>(initialWindow));
  const ErrorCode incErr = pStream->increaseSendWindow(increment);
  EXPECT_EQ(incErr, ErrorCode::NoError);

  // Now send a WINDOW_UPDATE for the stream with increment 1 which will overflow
  const uint32_t winInc = 1U;
  std::byte payload[]{
      std::byte{static_cast<uint8_t>((winInc >> 24U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((winInc >> 16U) & 0xFFU)},
      std::byte{static_cast<uint8_t>((winInc >> 8U) & 0xFFU)},
      std::byte{static_cast<uint8_t>(winInc & 0xFFU)},
  };

  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::WindowUpdate, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::OutputReady);

  // Search pending output for an RST_STREAM frame with FlowControlError
  ASSERT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);

  bool foundRst = false;
  std::size_t pos = 0;
  while (pos + FrameHeader::kSize <= out.size()) {
    FrameHeader fh = ParseFrameHeader(out.subspan(pos, FrameHeader::kSize));
    if (fh.type() == FrameType::RstStream && fh.length() == 4U) {
      RstStreamFrame rst;
      const auto payloadView = out.subspan(pos + FrameHeader::kSize, fh.length());
      ASSERT_EQ(ParseRstStreamFrame(payloadView, rst), FrameParseResult::Ok);
      EXPECT_EQ(rst.errorCode, ErrorCode::FlowControlError);
      foundRst = true;
      break;
    }
    pos += FrameHeader::kSize + fh.length();
  }
  EXPECT_TRUE(foundRst);
}

TEST(Http2Connection, UnexpectedContinuationFrameIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  std::byte payload[]{std::byte{0x00}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Continuation, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

namespace {

void WriteContinuationFrame(RawBytes& buffer, uint32_t streamId, std::span<const std::byte> headerBlock) {
  WriteFrame(buffer, FrameType::Continuation, FrameFlags::ContinuationEndHeaders, streamId,
             static_cast<uint32_t>(headerBlock.size()));
  buffer.unchecked_append(headerBlock);
}

}  // namespace

TEST(Http2Connection, UnexpectedPushPromiseIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  std::byte payload[]{std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::PushPromise, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(res.errorMsg, ErrorMsg::UnexpectedPUSH_PROMISE);
}

// ============================
// Unknown frame type coverage
// ============================

TEST(Http2Connection, UnknownFrameTypeIsIgnored) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Frame type 0xFE is unknown and should be silently ignored per RFC 9113 §4.1
  constexpr std::byte payload[]{std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE}, std::byte{0xEF}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), std::bit_cast<FrameType>(uint8_t{0xFE}),
                           FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_TRUE(conn.isOpen());
}

// ============================
// DATA frame error path coverage
// ============================

TEST(Http2Connection, DataFrameWithInvalidPaddingIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Create a stream first
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView(), false), ErrorCode::NoError);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Build a DATA frame with PADDED flag (0x08) where pad length exceeds payload.
  // Frame: [pad_length=0xFF] [data...] — pad_length of 255 but total payload is only 2 bytes.
  std::byte payload[]{std::byte{0xFF}, std::byte{0x00}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Data, FrameFlags::DataPadded, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Connection, DataFrameExceedsConnectionRecvWindow) {
  Http2Config config;
  // The smallest connection window, with frames allowed to exceed it at once.
  config.connectionWindowSize = kDefaultInitialWindowSize;
  config.maxFrameSize = kDefaultInitialWindowSize + 1U;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Disable the onData callback to prevent automatic WINDOW_UPDATE
  connSink.onDataFn = {};

  // Create a stream
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Send a DATA frame larger than the connection recv window.
  // We need to construct a raw frame because the peer doesn't know our window.
  vector<std::byte> payload(kDefaultInitialWindowSize + 1U, std::byte{0x42});
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Data, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FlowControlError);
}

TEST(Http2Connection, DataWindowUpdatesAreBatchedAndSkipClosedStream) {
  Http2Config config;
  config.initialWindowSize = 65535;
  config.connectionWindowSize = 100000;
  config.maxFrameSize = 40000;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  connSink.onDataFn = ([](uint32_t, std::span<const std::byte>, bool) {});

  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(conn);

  const auto feedData = [&conn](std::size_t size, bool endStream) {
    vector<std::byte> payload(static_cast<vector<std::byte>::size_type>(size), std::byte{0x42});
    const FrameHeader header{
        static_cast<uint32_t>(size),
        FrameType::Data,
        endStream ? FrameFlags::DataEndStream : FrameFlags::None,
        1,
    };
    FeedConnection(conn, SerializeFrame(header, payload));
  };

  feedData(30000, false);
  EXPECT_FALSE(conn.hasPendingOutput());
  ASSERT_NE(conn.getStream(1), nullptr);
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 35535);
  EXPECT_EQ(conn.connectionRecvWindow(), 70000);

  feedData(3000, false);
  auto output = DrainPendingOutput(conn);
  ASSERT_EQ(output.size(), FrameHeader::kSize + sizeof(uint32_t));
  auto header = ParseFrameHeader(output);
  EXPECT_EQ(header.type(), FrameType::WindowUpdate);
  EXPECT_EQ(header.streamId(), 1U);
  WindowUpdateFrame update{};
  ASSERT_EQ(ParseWindowUpdateFrame(std::span<const std::byte>(output).subspan(FrameHeader::kSize), update),
            FrameParseResult::Ok);
  EXPECT_EQ(update.windowSizeIncrement, 33000U);
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 65535);
  EXPECT_EQ(conn.connectionRecvWindow(), 67000);

  feedData(17000, true);
  output = DrainPendingOutput(conn);
  ASSERT_EQ(output.size(), FrameHeader::kSize + sizeof(uint32_t));
  header = ParseFrameHeader(output);
  EXPECT_EQ(header.type(), FrameType::WindowUpdate);
  EXPECT_EQ(header.streamId(), 0U);
  ASSERT_EQ(ParseWindowUpdateFrame(std::span<const std::byte>(output).subspan(FrameHeader::kSize), update),
            FrameParseResult::Ok);
  EXPECT_EQ(update.windowSizeIncrement, 50000U);
  EXPECT_EQ(conn.connectionRecvWindow(), 100000);
}

namespace {

void FeedDataFrame(Http2Connection& conn, uint32_t streamId, std::size_t size) {
  vector<std::byte> payload(static_cast<vector<std::byte>::size_type>(size), std::byte{0x42});
  const FrameHeader header{static_cast<uint32_t>(size), FrameType::Data, FrameFlags::None, streamId};
  FeedConnection(conn, SerializeFrame(header, payload));
}

// The increments of the WINDOW_UPDATE frames of 'output' for 'streamId', other frames being skipped.
vector<uint32_t> WindowUpdateIncrements(std::span<const std::byte> output, uint32_t streamId) {
  vector<uint32_t> increments;
  while (output.size() >= FrameHeader::kSize) {
    const auto header = ParseFrameHeader(output);
    const auto payload = output.subspan(FrameHeader::kSize, header.length());
    if (header.type() == FrameType::WindowUpdate && header.streamId() == streamId) {
      WindowUpdateFrame update{};
      EXPECT_EQ(ParseWindowUpdateFrame(payload, update), FrameParseResult::Ok);
      increments.push_back(update.windowSizeIncrement);
    }
    output = output.subspan(FrameHeader::kSize + header.length());
  }
  return increments;
}

}  // namespace

TEST(Http2Connection, DataOnClosedOrUnknownStreamsStillReplenishesConnectionWindow) {
  Http2Config config;
  config.connectionWindowSize = 100000;
  config.maxFrameSize = 40000;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  connSink.onDataFn = ([](uint32_t, std::span<const std::byte>, bool) {});

  // Stream 3 is skipped by the client: implicitly closed (RFC 9113 §5.1.1), it is unknown to the connection.
  OpenClientStream(conn, 1);
  OpenClientStream(conn, 5);
  conn.sendRstStream(1, ErrorCode::Cancel);
  (void)DrainPendingOutput(conn);

  // Frames in flight when the stream was reset: discarded, but they consumed connection-level credit, which must be
  // given back, or the peer would run out of it.
  FeedDataFrame(conn, 1, 30000);
  EXPECT_EQ(conn.connectionRecvWindow(), 70000);
  EXPECT_TRUE(WindowUpdateIncrements(DrainPendingOutput(conn), 0).empty());

  FeedDataFrame(conn, 3, 30000);
  EXPECT_EQ(conn.connectionRecvWindow(), 100000);
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(conn), 0), vector<uint32_t>{60000U});
}

TEST(Http2Connection, HeldStreamRecvWindowIsReplenishedOnRelease) {
  Http2Config config;
  config.initialWindowSize = 65535;
  config.maxFrameSize = 40000;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  connSink.onDataFn = ([](uint32_t, std::span<const std::byte>, bool) {});

  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  (void)DrainPendingOutput(conn);

  // Unknown streams are ignored.
  conn.holdStreamRecvWindow(99);
  conn.releaseStreamRecvWindow(99);
  EXPECT_FALSE(conn.hasPendingOutput());

  conn.holdStreamRecvWindow(1);
  ASSERT_TRUE(conn.getStream(1)->recvWindowHeld());
  FeedDataFrame(conn, 1, 40000);
  EXPECT_TRUE(WindowUpdateIncrements(DrainPendingOutput(conn), 1).empty());
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 25535);

  conn.releaseStreamRecvWindow(1);
  EXPECT_FALSE(conn.getStream(1)->recvWindowHeld());
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(conn), 1), vector<uint32_t>{40000U});
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 65535);

  // Released again, or with more than half of its credit left: nothing to send.
  conn.releaseStreamRecvWindow(1);
  conn.holdStreamRecvWindow(1);
  FeedDataFrame(conn, 1, 1000);
  conn.releaseStreamRecvWindow(1);
  EXPECT_TRUE(WindowUpdateIncrements(DrainPendingOutput(conn), 1).empty());

  // A stream that cannot receive anymore gets no credit.
  conn.holdStreamRecvWindow(1);
  FeedDataFrame(conn, 1, 40000);
  conn.sendRstStream(1, ErrorCode::Cancel);
  (void)DrainPendingOutput(conn);
  conn.releaseStreamRecvWindow(1);
  EXPECT_TRUE(WindowUpdateIncrements(DrainPendingOutput(conn), 1).empty());
}

// A client may send the default 65535 bytes on a stream before it receives our SETTINGS (RFC 9113 §6.9.3): a smaller
// initial window only applies from their acknowledgement, adjusting the open streams as the client does (§6.9.2).
TEST(Http2Connection, SmallerInitialWindowAppliesFromSettingsAck) {
  Http2Config config;
  config.initialWindowSize = 1024;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  connSink.onDataFn = ([](uint32_t, std::span<const std::byte>, bool) {});
  int resets = 0;
  connSink.onStreamResetFn = ([&resets](uint32_t, ErrorCode) { ++resets; });

  OpenClientStream(conn, 1);
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 65535);

  // Far above the configured window, but within the one the client can assume for now.
  for (int frame = 0; frame < 3; ++frame) {
    FeedDataFrame(conn, 1, 16384);
  }
  EXPECT_EQ(resets, 0);
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 16383);
  EXPECT_TRUE(WindowUpdateIncrements(DrainPendingOutput(conn), 1).empty());

  // The window of the client is now negative (-48128 bytes): it gets the credit to resume right away.
  AcknowledgeSettings(conn);
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(conn), 1), vector<uint32_t>{49152U});
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 1024);

  // Applied only once.
  AcknowledgeSettings(conn);
  EXPECT_FALSE(conn.hasPendingOutput());
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 1024);

  // A stream opened from now on starts from the configured window, which is enforced.
  OpenClientStream(conn, 3);
  EXPECT_EQ(conn.getStream(3)->recvWindow(), 1024);
  FeedDataFrame(conn, 3, 1025);
  EXPECT_EQ(resets, 1);
}

// The SETTINGS of an endpoint precede the HEADERS of the streams it opens, so the peer has applied them when it sees
// these streams: their window is the configured one at once. Starting at 65535 bytes, a download would stall as soon as
// the peer has used the window it knows, until the peer acknowledges the SETTINGS.
TEST(Http2Connection, SmallerInitialWindowAppliesAtOnceOnLocallyOpenedStreams) {
  Http2Config config;
  config.initialWindowSize = 1024;
  Http2Connection client(config, false);
  RecordingEventSink clientSink(client);
  clientSink.onDataFn = ([](uint32_t, std::span<const std::byte>, bool) {});
  client.sendClientPreface();
  (void)DrainPendingOutput(client);
  FeedConnection(client, SerializeFrame(FrameHeader(0, FrameType::Settings, FrameFlags::None, 0), {}));
  (void)DrainPendingOutput(client);

  ASSERT_EQ(client.sendRequestHeaders(1, http::Method::GET, true, "/", "example.com", HeadersView{}, true),
            ErrorCode::NoError);
  (void)DrainPendingOutput(client);
  ASSERT_NE(client.getStream(1), nullptr);
  EXPECT_EQ(client.getStream(1)->recvWindow(), 1024);

  // Half of the window consumed gives the server credit, without any acknowledgement.
  FeedDataFrame(client, 1, 512);
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(client), 1), vector<uint32_t>{512U});
  EXPECT_EQ(client.getStream(1)->recvWindow(), 1024);

  // Nothing to reduce when it comes.
  AcknowledgeSettings(client);
  EXPECT_EQ(client.getStream(1)->recvWindow(), 1024);
  EXPECT_FALSE(client.hasPendingOutput());
}

TEST(Http2Connection, CreditGrantedBeforeSettingsAckKeepsWindowsInSync) {
  Http2Config config;
  config.initialWindowSize = 32768;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  connSink.onDataFn = ([](uint32_t, std::span<const std::byte>, bool) {});

  OpenClientStream(conn, 1);
  for (int frame = 0; frame < 3; ++frame) {
    FeedDataFrame(conn, 1, 16384);
  }

  // Half of the configured window is reached before the acknowledgement.
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(conn), 1), vector<uint32_t>{16385U});
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 32768);

  AcknowledgeSettings(conn);
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(conn), 1), vector<uint32_t>{32767U});
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 32768);
}

TEST(Http2Connection, SmallerInitialWindowLeavesEnoughCreditUntouched) {
  Http2Config config;
  config.initialWindowSize = 40000;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  connSink.onDataFn = ([](uint32_t, std::span<const std::byte>, bool) {});

  OpenClientStream(conn, 1);
  FeedDataFrame(conn, 1, 1000);

  AcknowledgeSettings(conn);
  EXPECT_TRUE(WindowUpdateIncrements(DrainPendingOutput(conn), 1).empty());
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 39000);
}

TEST(Http2Connection, HeldStreamWaitsForReleaseWhenSmallerInitialWindowApplies) {
  Http2Config config;
  config.initialWindowSize = 1024;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  connSink.onDataFn = ([](uint32_t, std::span<const std::byte>, bool) {});

  OpenClientStream(conn, 1);
  OpenClientStream(conn, 3);
  conn.holdStreamRecvWindow(1);
  conn.holdStreamRecvWindow(3);
  FeedDataFrame(conn, 1, 16384);
  FeedDataFrame(conn, 3, 16384);

  AcknowledgeSettings(conn);
  const auto output = DrainPendingOutput(conn);
  EXPECT_TRUE(WindowUpdateIncrements(output, 1).empty());
  EXPECT_TRUE(WindowUpdateIncrements(output, 3).empty());
  EXPECT_EQ(conn.getStream(1)->recvWindow(), -15360);

  // A negative window still accepts an empty DATA frame ending the stream (RFC 9113 §6.9.1).
  FeedConnection(conn, SerializeFrame(FrameHeader(0, FrameType::Data, FrameFlags::DataEndStream, 3), {}));
  EXPECT_EQ(conn.getStream(3)->state(), StreamState::HalfClosedRemote);

  conn.releaseStreamRecvWindow(1);
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(conn), 1), vector<uint32_t>{16384U});
  EXPECT_EQ(conn.getStream(1)->recvWindow(), 1024);
}

TEST(Http2Connection, LargerInitialWindowIsNotAdjustedBySettingsAck) {
  Http2Config config;  // 1 MiB by default
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  OpenClientStream(conn, 1);
  EXPECT_EQ(conn.getStream(1)->recvWindow(), static_cast<int32_t>(1U << 20U));

  AcknowledgeSettings(conn);
  EXPECT_FALSE(conn.hasPendingOutput());
  EXPECT_EQ(conn.getStream(1)->recvWindow(), static_cast<int32_t>(1U << 20U));

  OpenClientStream(conn, 3);
  EXPECT_EQ(conn.getStream(3)->recvWindow(), static_cast<int32_t>(1U << 20U));
}

TEST(Http2Connection, PeerInitialWindowOnlyControlsNewStreamSendWindow) {
  Http2Config config;
  config.initialWindowSize = 65535;
  config.connectionWindowSize = 1U << 20U;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);
  connSink.onDataFn = ([](uint32_t, std::span<const std::byte>, bool) {});

  static constexpr uint32_t kPeerInitialWindow = 1U << 30U;
  RawBytes settings;
  const SettingsEntry settingsEntries[]{
      SettingsEntry{SettingsParameter::InitialWindowSize, kPeerInitialWindow},
  };
  WriteSettingsFrame(settings, settingsEntries);
  FeedConnection(conn, std::span<const std::byte>(settings.data(), settings.size()));
  (void)DrainPendingOutput(conn);
  ASSERT_EQ(conn.state(), ConnectionState::Open);

  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  RawBytes headerBlock;
  encoder.encode(headerBlock, ":method", "POST");
  encoder.encode(headerBlock, ":scheme", "https");
  encoder.encode(headerBlock, ":authority", "example.com");
  encoder.encode(headerBlock, ":path", "/upload");

  RawBytes headers;
  WriteFrame(headers, FrameType::Headers, ComputeHeaderFrameFlags(false, true), 1,
             static_cast<uint32_t>(headerBlock.size()));
  headers.unchecked_append(std::span<const std::byte>(headerBlock.data(), headerBlock.size()));
  FeedConnection(conn, std::span<const std::byte>(headers.data(), headers.size()));

  const Http2Stream* stream = conn.getStream(1);
  ASSERT_NE(stream, nullptr);
  EXPECT_EQ(stream->sendWindow(), static_cast<int32_t>(kPeerInitialWindow));
  EXPECT_EQ(stream->recvWindow(), static_cast<int32_t>(config.initialWindowSize));

  const std::byte data[16384]{};
  const FrameHeader dataHeader{static_cast<uint32_t>(std::size(data)), FrameType::Data, FrameFlags::None, 1};
  FeedConnection(conn, SerializeFrame(dataHeader, data));
  EXPECT_FALSE(conn.hasPendingOutput());

  FeedConnection(conn, SerializeFrame(dataHeader, data));
  const auto output = DrainPendingOutput(conn);
  ASSERT_EQ(output.size(), FrameHeader::kSize + sizeof(uint32_t));
  const auto outputHeader = ParseFrameHeader(output);
  EXPECT_EQ(outputHeader.type(), FrameType::WindowUpdate);
  EXPECT_EQ(outputHeader.streamId(), 1U);
}

TEST(Http2Connection, DataFrameOnResetStreamIsIgnored) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Create stream and close it via RST_STREAM
  OpenClientStream(conn, 1);
  conn.sendRstStream(1, ErrorCode::Cancel);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Close enough streams to prune stream 1 from the map
  for (uint32_t idx = 0; idx < kClosedStreamsMaxRetainedForTest + 2U; ++idx) {
    const uint32_t sid = 3U + (idx * 2U);
    OpenClientStream(conn, sid);
    conn.sendRstStream(sid, ErrorCode::Cancel);
  }
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }
  ASSERT_EQ(conn.getStream(1), nullptr);

  // Now send a DATA frame for pruned stream 1 — should be silently ignored
  std::byte payload[]{std::byte{0x01}, std::byte{0x02}, std::byte{0x03}, std::byte{0x04}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Data, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
}

namespace {

// A complete header block of `fields`, encoded with `encoder` (fields are added to its dynamic table).
RawBytes EncodeFieldBlock(HpackEncoder& encoder,
                          std::initializer_list<std::pair<std::string_view, std::string_view>> fields) {
  RawBytes block;
  for (const auto& [name, value] : fields) {
    encoder.encode(block, name, value);
  }
  return block;
}

vector<std::byte> HeadersFrame(uint32_t streamId, std::span<const std::byte> block, uint8_t flags) {
  return SerializeFrame(FrameHeader(static_cast<uint32_t>(block.size()), FrameType::Headers, flags, streamId), block);
}

// The CONTINUATION frame ending a field block.
vector<std::byte> LastContinuationFrame(uint32_t streamId, std::span<const std::byte> fragment) {
  return SerializeFrame(FrameHeader(static_cast<uint32_t>(std::size(fragment)), FrameType::Continuation,
                                    FrameFlags::ContinuationEndHeaders, streamId),
                        fragment);
}

// A request whose fields go into the HPACK dynamic table, besides the static GET / https.
RawBytes EncodeRequest(HpackEncoder& encoder, std::string_view name, std::string_view value) {
  return EncodeFieldBlock(encoder, {{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {name, value}});
}

// Records the streams of the decoded field blocks, and the values of their x-one and x-two fields.
struct FieldBlockRecorder {
  explicit FieldBlockRecorder(RecordingEventSink& sink) {
    sink.onHeadersDecodedFn = [this](uint32_t streamId, const SvToSvMap& headers, bool) {
      streams.push_back(streamId);
      for (const std::string_view name : {"x-one", "x-two"}) {
        if (const auto it = headers.find(name); it != headers.end()) {
          values.append(it->second);
        }
      }
    };
  }

  vector<uint32_t> streams;
  std::string values;
};

}  // namespace

// The frames the peer sent before receiving our RST_STREAM are ignored (RFC 9113 §5.1): none is answered with a
// RST_STREAM, nor reaches the sink. DATA still gives back its connection-level credit, and a field block (in a HEADERS
// frame, or split into CONTINUATION frames) still updates the HPACK decoding state shared by the connection.
TEST(Http2Connection, FramesOnAStreamThisEndpointResetAreIgnored) {
  Http2Config config;
  config.connectionWindowSize = kDefaultInitialWindowSize;  // the discarded DATA consumes more than half of it
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  vector<uint32_t> headerStreams;
  std::string lateValue;
  int dataFrames = 0;
  int resets = 0;
  connSink.onHeadersDecodedFn = [&](uint32_t streamId, const SvToSvMap& headers, bool) {
    headerStreams.push_back(streamId);
    if (const auto it = headers.find("x-late"); it != headers.end()) {
      lateValue.assign(it->second);
    }
  };
  connSink.onDataFn = [&](uint32_t, std::span<const std::byte>, bool) { ++dataFrames; };
  connSink.onStreamResetFn = [&](uint32_t, ErrorCode) { ++resets; };

  // A request with a body to come, reset by this endpoint.
  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  const RawBytes request = EncodeFieldBlock(
      encoder, {{":method", "POST"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/upload"}});
  FeedConnection(conn, HeadersFrame(1, request, FrameFlags::HeadersEndHeaders));
  ASSERT_EQ(headerStreams, vector<uint32_t>{1});
  conn.sendRstStream(1, ErrorCode::Cancel);
  (void)DrainPendingOutput(conn);
  EXPECT_EQ(resets, 1);

  // Sent by the peer before it received the RST_STREAM: the body, informational headers, trailers split into a HEADERS
  // and a CONTINUATION frame, and its own RST_STREAM. Their fields go into the HPACK dynamic table.
  const std::byte data[16384]{};
  const FrameHeader dataHeader(static_cast<uint32_t>(std::size(data)), FrameType::Data, FrameFlags::None, 1);
  for (int idx = 0; idx < 3; ++idx) {
    FeedConnection(conn, SerializeFrame(dataHeader, data));
  }
  const RawBytes interim = EncodeFieldBlock(encoder, {{":status", "103"}, {"x-early", "e"}});
  FeedConnection(conn, HeadersFrame(1, interim, FrameFlags::HeadersEndHeaders));
  const RawBytes trailers = EncodeFieldBlock(encoder, {{"x-late", "late-value"}, {"x-other", "o"}});
  const std::span<const std::byte> trailersSpan(trailers.data(), trailers.size());
  FeedConnection(conn, HeadersFrame(1, trailersSpan.first(3), FrameFlags::HeadersEndStream));
  FeedConnection(conn, SerializeFrame(FrameHeader(static_cast<uint32_t>(trailersSpan.size() - 3),
                                                  FrameType::Continuation, FrameFlags::ContinuationEndHeaders, 1),
                                      trailersSpan.subspan(3)));
  RawBytes peerReset;
  WriteRstStreamFrame(peerReset, 1, ErrorCode::Cancel);
  FeedConnection(conn, std::span<const std::byte>(peerReset.data(), peerReset.size()));
  EXPECT_EQ(headerStreams, vector<uint32_t>{1});
  EXPECT_EQ(dataFrames, 0);
  EXPECT_EQ(resets, 1);

  // Only the connection-level credit of the discarded DATA is given back.
  const auto output = DrainPendingOutput(conn);
  ASSERT_EQ(output.size(), FrameHeader::kSize + sizeof(uint32_t));
  const auto outputHeader = ParseFrameHeader(output);
  EXPECT_EQ(outputHeader.type(), FrameType::WindowUpdate);
  EXPECT_EQ(outputHeader.streamId(), 0U);

  // The next request refers to the ignored fields by their dynamic table index: decoded only if they were.
  const RawBytes next = EncodeFieldBlock(encoder, {
                                                      {":method", "GET"},
                                                      {":scheme", "https"},
                                                      {":authority", "example.com"},
                                                      {":path", "/"},
                                                      {"x-late", "late-value"},
                                                  });
  FeedConnection(conn, HeadersFrame(3, next, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  EXPECT_EQ(headerStreams, (vector<uint32_t>{1, 3}));
  EXPECT_EQ(lateValue, "late-value");
}

// A stream closed by the END_STREAM of both endpoints, still retained, is like a stream this endpoint reset: no frame
// other than PRIORITY can be sent on it (RFC 9113 §5.1), so the frames a misbehaving peer goes on sending are ignored,
// none answered with a RST_STREAM. Its field blocks are still decoded, and its RST_STREAM does not reach the sink: the
// stream closed without a reset.
TEST(Http2Connection, FramesOnAStreamClosedByBothEndpointsAreIgnored) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  vector<uint32_t> headerStreams;
  std::string lateValue;
  int dataFrames = 0;
  int resets = 0;
  int closes = 0;
  connSink.onHeadersDecodedFn = [&](uint32_t streamId, const SvToSvMap& headers, bool) {
    headerStreams.push_back(streamId);
    if (const auto it = headers.find("x-late"); it != headers.end()) {
      lateValue.assign(it->second);
    }
  };
  connSink.onDataFn = [&](uint32_t, std::span<const std::byte>, bool) { ++dataFrames; };
  connSink.onStreamResetFn = [&](uint32_t, ErrorCode) { ++resets; };
  connSink.onStreamClosedFn = [&](uint32_t) { ++closes; };

  // A complete request, answered.
  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  const RawBytes request = EncodeFieldBlock(
      encoder, {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}});
  FeedConnection(conn, HeadersFrame(1, request, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  ASSERT_TRUE(conn.finalizeSendClosedStream(1));
  (void)DrainPendingOutput(conn);
  ASSERT_EQ(closes, 1);

  // DATA, trailers and a RST_STREAM on the closed stream.
  static constexpr std::byte kBody[]{std::byte{'b'}, std::byte{'o'}, std::byte{'d'}, std::byte{'y'}};
  FeedConnection(conn, SerializeFrame(FrameHeader(4, FrameType::Data, FrameFlags::DataEndStream, 1), kBody));
  const RawBytes trailers = EncodeFieldBlock(encoder, {{"x-late", "late-value"}});
  FeedConnection(conn, HeadersFrame(1, trailers, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  RawBytes peerReset;
  WriteRstStreamFrame(peerReset, 1, ErrorCode::Cancel);
  FeedConnection(conn, peerReset);
  EXPECT_FALSE(conn.hasPendingOutput());
  EXPECT_TRUE(conn.isOpen());
  EXPECT_EQ(headerStreams, vector<uint32_t>{1});
  EXPECT_EQ(dataFrames, 0);
  EXPECT_EQ(resets, 0);
  EXPECT_EQ(closes, 1);
  EXPECT_EQ(conn.getStream(1)->errorCode(), ErrorCode::NoError);

  // The next request refers to the ignored trailers by their dynamic table index: decoded only if they were.
  const RawBytes next = EncodeFieldBlock(encoder, {
                                                      {":method", "GET"},
                                                      {":scheme", "https"},
                                                      {":authority", "example.com"},
                                                      {":path", "/"},
                                                      {"x-late", "late-value"},
                                                  });
  FeedConnection(conn, HeadersFrame(3, next, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  EXPECT_EQ(headerStreams, (vector<uint32_t>{1, 3}));
  EXPECT_EQ(lateValue, "late-value");
}

// A stream already closed is not reset: no frame other than PRIORITY is sent on a closed stream (RFC 9113 §5.1). One
// closed through the send path is finalized (as by finalizeSendClosedStream()), and the sink is told that it closed,
// once, but never that it was reset.
TEST(Http2Connection, ResetOfAClosedStreamOnlyFinalizesIt) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  int resets = 0;
  vector<uint32_t> closedStreams;
  connSink.onStreamResetFn = [&](uint32_t, ErrorCode) { ++resets; };
  connSink.onStreamClosedFn = [&](uint32_t streamId) { closedStreams.push_back(streamId); };

  // A complete request, whose response ends the stream outside frame processing: closed, not finalized yet.
  FeedConnection(conn,
                 HeadersFrame(1, kStaticGetRequest, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  (void)DrainPendingOutput(conn);
  ASSERT_TRUE(conn.getStream(1)->isClosed());
  ASSERT_EQ(conn.activeStreamCount(), 1U);

  for (int idx = 0; idx < 2; ++idx) {
    conn.sendRstStream(1, ErrorCode::Cancel);
    EXPECT_FALSE(conn.hasPendingOutput());
    EXPECT_EQ(conn.activeStreamCount(), 0U);
    EXPECT_EQ(closedStreams, vector<uint32_t>{1U});
    EXPECT_EQ(resets, 0);
    EXPECT_EQ(conn.getStream(1)->errorCode(), ErrorCode::NoError);
  }
}

// A field block that cannot be decompressed fails the connection, even on a stream this endpoint reset: the HPACK
// decoding state would be lost.
TEST(Http2Connection, UndecodableFieldBlockOnAResetStreamIsAConnectionError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  const RawBytes request = EncodeFieldBlock(
      encoder, {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}});
  FeedConnection(conn, HeadersFrame(1, request, FrameFlags::HeadersEndHeaders));
  conn.sendRstStream(1, ErrorCode::Cancel);
  (void)DrainPendingOutput(conn);

  const std::byte invalidIndex[]{std::byte{0x80}};  // indexed field of index 0
  const auto frame = HeadersFrame(1, invalidIndex, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream);
  const auto res = conn.processInput(frame);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::CompressionError);
}

// A field block on a stream that cannot receive one, half-closed (remote) here, is a stream error (STREAM_CLOSED,
// RFC 9113 §5.1) decoded first, in a HEADERS frame or split into CONTINUATION frames: the peer encoded it with the
// HPACK dynamic table of the connection, which its next field blocks refer to (RFC 9113 §4.3).
TEST(Http2Connection, FieldBlockOnAHalfClosedRemoteStreamIsDecodedBeforeTheReset) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  vector<uint32_t> headerStreams;
  std::string values;
  connSink.onHeadersDecodedFn = [&](uint32_t streamId, const SvToSvMap& headers, bool) {
    headerStreams.push_back(streamId);
    for (const std::string_view name : {"x-one", "x-two"}) {
      if (const auto it = headers.find(name); it != headers.end()) {
        values.append(it->second);
      }
    }
  };
  const auto expectStreamClosedReset = [&conn](uint32_t streamId) {
    const auto output = DrainPendingOutput(conn);
    ASSERT_EQ(output.size(), FrameHeader::kSize + sizeof(uint32_t));
    const std::span<const std::byte> out(output);
    const FrameHeader outHeader = ParseFrameHeader(out);
    EXPECT_EQ(outHeader.type(), FrameType::RstStream);
    EXPECT_EQ(outHeader.streamId(), streamId);
    RstStreamFrame rst;
    ASSERT_EQ(ParseRstStreamFrame(out.subspan(FrameHeader::kSize), rst), FrameParseResult::Ok);
    EXPECT_EQ(rst.errorCode, ErrorCode::StreamClosed);
  };

  // Complete requests: their streams are half-closed (remote).
  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  for (const uint32_t streamId : {1U, 3U}) {
    const RawBytes request = EncodeFieldBlock(
        encoder, {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}});
    FeedConnection(conn, HeadersFrame(streamId, request, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  }
  ASSERT_EQ(headerStreams, (vector<uint32_t>{1, 3}));

  // A second field block on each, whose fields go into the HPACK dynamic table: in a HEADERS frame on stream 1, split
  // into a HEADERS and a CONTINUATION frame on stream 3.
  const RawBytes one = EncodeFieldBlock(encoder, {{"x-one", "first"}});
  FeedConnection(conn, HeadersFrame(1, one, FrameFlags::HeadersEndHeaders));
  expectStreamClosedReset(1);
  const RawBytes two = EncodeFieldBlock(encoder, {{"x-two", "second"}, {"x-other", "o"}});
  const std::span<const std::byte> twoSpan(two.data(), two.size());
  FeedConnection(conn, HeadersFrame(3, twoSpan.first(3), FrameFlags::None));
  FeedConnection(conn, SerializeFrame(FrameHeader(static_cast<uint32_t>(twoSpan.size() - 3), FrameType::Continuation,
                                                  FrameFlags::ContinuationEndHeaders, 3),
                                      twoSpan.subspan(3)));
  expectStreamClosedReset(3);
  EXPECT_EQ(headerStreams, (vector<uint32_t>{1, 3}));
  EXPECT_TRUE(conn.isOpen());

  // The next request refers to these fields by their dynamic table index: decoded only if they were.
  const RawBytes next = EncodeFieldBlock(encoder, {
                                                      {":method", "GET"},
                                                      {":scheme", "https"},
                                                      {":authority", "example.com"},
                                                      {":path", "/"},
                                                      {"x-one", "first"},
                                                      {"x-two", "second"},
                                                  });
  FeedConnection(conn, HeadersFrame(5, next, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  EXPECT_EQ(headerStreams, (vector<uint32_t>{1, 3, 5}));
  EXPECT_EQ(values, "firstsecond");
}

// A field block that cannot be decompressed fails the connection on a half-closed (remote) stream as well, instead of
// resetting the stream.
TEST(Http2Connection, UndecodableFieldBlockOnAHalfClosedRemoteStreamIsAConnectionError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  const RawBytes request = EncodeFieldBlock(
      encoder, {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}});
  FeedConnection(conn, HeadersFrame(1, request, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));

  const std::byte invalidIndex[]{std::byte{0x80}};  // indexed field of index 0
  const auto res = conn.processInput(HeadersFrame(1, invalidIndex, FrameFlags::HeadersEndHeaders));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::CompressionError);
}

// The frames of the client on a stream this endpoint reset, then forgot (pruned) once enough streams closed after it,
// are ignored like on any closed stream (RFC 9113 §5.1), instead of being taken for a stream id that does not increase.
// Their field block, the trailers of a request whose body was refused for instance, is decoded all the same, in a
// HEADERS frame or split into CONTINUATION frames: the next field blocks of the client refer to its dynamic table
// insertions.
TEST(Http2Connection, FieldBlocksOnAStreamResetThenPrunedAreDecodedAndIgnored) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  const FieldBlockRecorder recorder(connSink);

  // Streams waiting for their body, reset by this endpoint: the first ones are pruned.
  constexpr uint32_t kNbStreams = kClosedStreamsMaxRetainedForTest + 2U;
  for (uint32_t streamId = 1; streamId < 2U * kNbStreams; streamId += 2) {
    OpenClientStream(conn, streamId);
    conn.sendRstStream(streamId, ErrorCode::Cancel);
  }
  (void)DrainPendingOutput(conn);
  ASSERT_EQ(conn.getStream(1), nullptr);
  ASSERT_EQ(conn.getStream(3), nullptr);

  // Their trailers, sent before the client received the RST_STREAM: in a HEADERS frame on stream 1, split into a
  // HEADERS and a CONTINUATION frame on stream 3.
  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  const RawBytes one = EncodeFieldBlock(encoder, {{"x-one", "first"}});
  FeedConnection(conn, HeadersFrame(1, one, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  const RawBytes two = EncodeFieldBlock(encoder, {{"x-two", "second"}, {"x-other", "o"}});
  const std::span<const std::byte> twoSpan(two.data(), two.size());
  FeedConnection(conn, HeadersFrame(3, twoSpan.first(3), FrameFlags::HeadersEndStream));
  FeedConnection(conn, LastContinuationFrame(3, twoSpan.subspan(3)));
  EXPECT_FALSE(conn.hasPendingOutput());
  EXPECT_EQ(recorder.streams.size(), kNbStreams);
  EXPECT_EQ(conn.getStream(1), nullptr);
  EXPECT_EQ(conn.getStream(3), nullptr);

  // The next request refers to these fields by their dynamic table index: decoded only if they were.
  const uint32_t nextStreamId = (2U * kNbStreams) + 1U;
  const RawBytes next = EncodeFieldBlock(
      encoder, {{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {"x-one", "first"}, {"x-two", "second"}});
  FeedConnection(conn, HeadersFrame(nextStreamId, next, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  EXPECT_EQ(recorder.streams.back(), nextStreamId);
  EXPECT_EQ(recorder.values, "firstsecond");
}

// A stream reset, then pruned, between its HEADERS frame and the CONTINUATION frame ending its field block (by the
// responses to other streams): the field block is decoded all the same.
TEST(Http2Connection, ContinuationOfAStreamPrunedMeanwhileIsDecoded) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  const FieldBlockRecorder recorder(connSink);
  constexpr uint32_t kNbOtherStreams = kClosedStreamsMaxRetainedForTest + 1U;
  for (uint32_t streamId = 1; streamId < 2U * kNbOtherStreams; streamId += 2) {
    OpenClientStream(conn, streamId);
  }

  const uint32_t streamId = (2U * kNbOtherStreams) + 1U;
  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  const RawBytes request = EncodeRequest(encoder, "x-one", "first");
  const std::span<const std::byte> requestSpan(request.data(), request.size());
  FeedConnection(conn, HeadersFrame(streamId, requestSpan.first(3), FrameFlags::HeadersEndStream));
  conn.sendRstStream(streamId, ErrorCode::Cancel);
  for (uint32_t otherStreamId = 1; otherStreamId < streamId; otherStreamId += 2) {
    conn.sendRstStream(otherStreamId, ErrorCode::Cancel);
  }
  (void)DrainPendingOutput(conn);
  ASSERT_EQ(conn.getStream(streamId), nullptr);

  FeedConnection(conn, LastContinuationFrame(streamId, requestSpan.subspan(3)));
  EXPECT_FALSE(conn.hasPendingOutput());
  EXPECT_EQ(recorder.streams.size(), kNbOtherStreams);

  const RawBytes next = EncodeRequest(encoder, "x-one", "first");
  FeedConnection(conn, HeadersFrame(streamId + 2, next, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  EXPECT_EQ(recorder.streams.back(), streamId + 2);
  EXPECT_EQ(recorder.values, "first");
}

namespace {

// The result of a request of the client (kStaticGetRequest) on `streamId`, on a server where the client opened the
// streams `openedStreamIds` in this order, each reset by the server: all but the last kClosedStreamsMaxRetainedForTest
// are pruned. A request that is ignored leaves the connection open, without output.
Http2Connection::ProcessResult RequestAfterResetStreams(std::span<const uint32_t> openedStreamIds, uint32_t streamId) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  for (const uint32_t openedStreamId : openedStreamIds) {
    OpenClientStream(conn, openedStreamId);
    conn.sendRstStream(openedStreamId, ErrorCode::Cancel);
  }
  (void)DrainPendingOutput(conn);
  EXPECT_EQ(conn.getStream(openedStreamIds.front()), nullptr);

  const auto res = conn.processInput(StaticGetRequestFrame(streamId));
  if (res.action != Http2Connection::ProcessResult::Action::Error) {
    EXPECT_TRUE(conn.isOpen());
    EXPECT_FALSE(conn.hasPendingOutput());
  }
  return res;
}

void ExpectStreamIdNotIncreasing(const Http2Connection::ProcessResult& res) {
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(res.errorMsg, ErrorMsg::StreamIdNotIncreasing);
}

}  // namespace

// A stream id that the client skipped is closed (RFC 9113 §5.1.1): a request on it has a stream id that does not
// increase, a connection error, even once the streams opened above it are closed and forgotten (pruned), whose late
// field blocks are ignored. Here the client skips 1 and 3 with its first stream, then 9 and 11.
TEST(Http2Connection, StreamIdsSkippedByTheClientStayClosedOnceTheStreamsAboveArePruned) {
  // 5, 7, 13, 15, then kClosedStreamsMaxRetainedForTest streams, retained: the first four are pruned.
  vector<uint32_t> openedStreamIds{5, 7};
  for (uint32_t streamId = 13; openedStreamIds.size() < kClosedStreamsMaxRetainedForTest + 4U; streamId += 2) {
    openedStreamIds.push_back(streamId);
  }

  for (const uint32_t skippedStreamId : {1U, 3U, 9U, 11U}) {
    SCOPED_TRACE(skippedStreamId);
    ExpectStreamIdNotIncreasing(RequestAfterResetStreams(openedStreamIds, skippedStreamId));
  }
  for (const uint32_t prunedStreamId : {5U, 15U}) {
    SCOPED_TRACE(prunedStreamId);
    EXPECT_EQ(RequestAfterResetStreams(openedStreamIds, prunedStreamId).action,
              Http2Connection::ProcessResult::Action::Continue);
  }
}

// The ranges of stream ids that the client skipped are bounded: only the last kSkippedStreamIdRangesMaxRetainedForTest
// are remembered, the ids of an older one being then taken for those of pruned streams (a request on them is ignored).
TEST(Http2Connection, OnlyTheLatestRangesOfStreamIdsSkippedByTheClientAreRemembered) {
  // The client skips one id with each of its first streams (1 with 3, 5 with 7...), then opens the next ones in
  // sequence, until all those are pruned.
  constexpr uint32_t kNbRanges = kSkippedStreamIdRangesMaxRetainedForTest + 1U;
  const auto skippedStreamId = [](uint32_t range) { return (4U * range) + 1U; };
  vector<uint32_t> openedStreamIds;
  for (uint32_t range = 0; range < kNbRanges; ++range) {
    openedStreamIds.push_back(skippedStreamId(range) + 2U);
  }
  for (uint32_t streamId = openedStreamIds.back() + 2U;
       openedStreamIds.size() < kNbRanges + kClosedStreamsMaxRetainedForTest; streamId += 2) {
    openedStreamIds.push_back(streamId);
  }

  EXPECT_EQ(RequestAfterResetStreams(openedStreamIds, skippedStreamId(0)).action,
            Http2Connection::ProcessResult::Action::Continue);
  for (const uint32_t range : {1U, kNbRanges - 1U}) {
    SCOPED_TRACE(range);
    ExpectStreamIdNotIncreasing(RequestAfterResetStreams(openedStreamIds, skippedStreamId(range)));
  }
}

// The streams closed while a frame is processed, from the sink callbacks or by the frame itself, are pruned once it is
// done: after the callbacks, its handler goes on with its stream (replenishing its window for DATA, closing it for a
// field block ending it). Outside frame processing, a closed stream is pruned at once.
TEST(Http2Connection, StreamsClosedWhileAFrameIsProcessedArePrunedAfterIt) {
  Http2Config config;
  config.initialWindowSize = 65535;
  config.maxFrameSize = 40000;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // As many closed streams as retained (1 to 31): the next closing prunes stream 1.
  for (uint32_t streamId = 1; streamId < 2U * kClosedStreamsMaxRetainedForTest; streamId += 2) {
    OpenClientStream(conn, streamId);
    conn.sendRstStream(streamId, ErrorCode::Cancel);
  }
  constexpr uint32_t kDataStreamId = (2U * kClosedStreamsMaxRetainedForTest) + 1U;
  constexpr uint32_t kResetStreamId = kDataStreamId + 2U;
  constexpr uint32_t kRequestStreamId = kResetStreamId + 2U;
  OpenClientStream(conn, kDataStreamId);
  OpenClientStream(conn, kResetStreamId);
  (void)DrainPendingOutput(conn);
  ASSERT_NE(conn.getStream(1), nullptr);

  // DATA whose callback resets another stream.
  bool retainedInDataCallback = false;
  connSink.onDataFn = [&](uint32_t streamId, std::span<const std::byte>, bool) {
    ASSERT_EQ(streamId, kDataStreamId);
    conn.sendRstStream(kResetStreamId, ErrorCode::Cancel);
    retainedInDataCallback = conn.getStream(1) != nullptr;
  };
  FeedDataFrame(conn, kDataStreamId, 40000);
  EXPECT_TRUE(retainedInDataCallback);
  EXPECT_EQ(conn.getStream(1), nullptr);
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(conn), kDataStreamId), vector<uint32_t>{40000U});
  EXPECT_EQ(conn.activeStreamCount(), 1U);

  // A request whose callback resets the DATA stream and answers it, closing its stream.
  bool retainedInHeadersCallback = false;
  connSink.onHeadersDecodedFn = [&](uint32_t streamId, const SvToSvMap&, bool endStream) {
    ASSERT_EQ(streamId, kRequestStreamId);
    ASSERT_TRUE(endStream);
    conn.sendRstStream(kDataStreamId, ErrorCode::Cancel);
    EXPECT_EQ(conn.sendHeaders(streamId, http::StatusCodeNoContent, HeadersView{}, true), ErrorCode::NoError);
    retainedInHeadersCallback = conn.getStream(3) != nullptr && conn.getStream(5) != nullptr;
  };
  vector<uint32_t> closedStreams;
  connSink.onStreamClosedFn = [&](uint32_t streamId) { closedStreams.push_back(streamId); };
  FeedConnection(conn, HeadersFrame(kRequestStreamId, kStaticGetRequest,
                                    FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  EXPECT_TRUE(retainedInHeadersCallback);
  EXPECT_EQ(closedStreams, (vector<uint32_t>{kDataStreamId, kRequestStreamId}));
  EXPECT_EQ(conn.getStream(3), nullptr);
  EXPECT_EQ(conn.getStream(5), nullptr);
  ASSERT_NE(conn.getStream(kRequestStreamId), nullptr);
  EXPECT_TRUE(conn.getStream(kRequestStreamId)->isClosed());
  EXPECT_EQ(conn.activeStreamCount(), 0U);

  // Outside frame processing.
  ASSERT_EQ(conn.sendHeaders(kRequestStreamId + 2U, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  conn.sendRstStream(kRequestStreamId + 2U, ErrorCode::Cancel);
  EXPECT_EQ(conn.getStream(7), nullptr);
}

// After the GOAWAY of this endpoint, the new streams of the client are ignored (RFC 9113 §6.8): neither opened nor
// answered. Their field block is decoded all the same, in a HEADERS frame or split into CONTINUATION frames: the next
// field blocks of the client, the trailers of a stream still served here, refer to its dynamic table insertions.
TEST(Http2Connection, NewStreamsAfterTheGoAwayOfThisEndpointAreDecodedAndIgnored) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  const FieldBlockRecorder recorder(connSink);
  OpenClientStream(conn, 1);
  conn.initiateGoAway(ErrorCode::NoError);
  const auto goAwayOutput = DrainPendingOutput(conn);
  EXPECT_EQ(ParseSingleGoAway(goAwayOutput).lastStreamId, 1U);

  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  const RawBytes three = EncodeRequest(encoder, "x-one", "first");
  FeedConnection(conn, HeadersFrame(3, three, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  const RawBytes five = EncodeRequest(encoder, "x-two", "second");
  const std::span<const std::byte> fiveSpan(five.data(), five.size());
  FeedConnection(conn, HeadersFrame(5, fiveSpan.first(3), FrameFlags::HeadersEndStream));
  FeedConnection(conn, LastContinuationFrame(5, fiveSpan.subspan(3)));
  EXPECT_EQ(conn.getStream(3), nullptr);
  EXPECT_EQ(conn.getStream(5), nullptr);
  EXPECT_EQ(conn.lastPeerStreamId(), 1U);
  EXPECT_EQ(recorder.streams, vector<uint32_t>{1});
  EXPECT_FALSE(conn.hasPendingOutput());

  const RawBytes trailers = EncodeFieldBlock(encoder, {{"x-one", "first"}, {"x-two", "second"}});
  FeedConnection(conn, HeadersFrame(1, trailers, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  EXPECT_EQ(recorder.streams, (vector<uint32_t>{1, 1}));
  EXPECT_EQ(recorder.values, "firstsecond");

  // A GOAWAY received afterwards keeps the new streams of the client ignored.
  RawBytes goAway;
  WriteGoAwayFrame(goAway, 0, ErrorCode::NoError, ErrorMsg::NoError);
  EXPECT_EQ(conn.processInput(goAway).action, Http2Connection::ProcessResult::Action::GoAway);
  EXPECT_EQ(conn.state(), ConnectionState::GoAwaySent);
  FeedConnection(conn, StaticGetRequestFrame(7));
  EXPECT_EQ(conn.getStream(7), nullptr);
}

// A client ignores a field block on a stream it opened, then forgot (pruned), like the late response to a request it
// cancelled. A HEADERS frame on a stream it did not open is a connection error (RFC 9113 §5.1.1): a server cannot open
// streams without pushing them.
TEST(Http2Connection, ClientIgnoresTheResponseOfAForgottenStreamAndRejectsTheOthers) {
  Http2Config config;
  Http2Connection client(config, false);
  RecordingEventSink clientSink(client);
  AdvanceClientToOpen(client);
  const FieldBlockRecorder recorder(clientSink);

  RawChars request;
  request.append(MakeHttp1HeaderLine(":method", "GET"));
  request.append(MakeHttp1HeaderLine(":scheme", "https"));
  request.append(MakeHttp1HeaderLine(":authority", "example.com"));
  request.append(MakeHttp1HeaderLine(":path", "/"));
  constexpr uint32_t kNbStreams = kClosedStreamsMaxRetainedForTest + 1U;
  for (uint32_t streamId = 1; streamId < 2U * kNbStreams; streamId += 2) {
    ASSERT_EQ(client.sendHeaders(streamId, http::StatusCode{}, HeadersView(request), true), ErrorCode::NoError);
    client.sendRstStream(streamId, ErrorCode::Cancel);
  }
  const uint32_t liveStreamId = (2U * kNbStreams) + 1U;
  ASSERT_EQ(client.sendHeaders(liveStreamId, http::StatusCode{}, HeadersView(request), true), ErrorCode::NoError);
  (void)DrainPendingOutput(client);
  ASSERT_EQ(client.getStream(1), nullptr);
  EXPECT_EQ(client.lastLocalStreamId(), liveStreamId);

  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  const RawBytes late = EncodeFieldBlock(encoder, {{":status", "200"}, {"x-one", "first"}});
  FeedConnection(client, HeadersFrame(1, late, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  EXPECT_TRUE(recorder.streams.empty());
  const RawBytes response = EncodeFieldBlock(encoder, {{":status", "200"}, {"x-one", "first"}});
  FeedConnection(client, HeadersFrame(liveStreamId, response, FrameFlags::HeadersEndHeaders));
  EXPECT_EQ(recorder.streams, vector<uint32_t>{liveStreamId});
  EXPECT_EQ(recorder.values, "first");

  for (const uint32_t idleStreamId : {liveStreamId + 2, 2U}) {
    Http2Connection otherClient(config, false);
    RecordingEventSink otherSink(otherClient);
    AdvanceClientToOpen(otherClient);
    ASSERT_EQ(otherClient.sendHeaders(1, http::StatusCode{}, HeadersView(request), true), ErrorCode::NoError);
    (void)DrainPendingOutput(otherClient);
    const auto res = otherClient.processInput(StaticGetRequestFrame(idleStreamId));
    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
    EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
    EXPECT_EQ(res.errorMsg, ErrorMsg::HEADERSOnIdleStream);
  }
}

// RST_STREAM, DATA and WINDOW_UPDATE frames on an idle stream (never opened) are connection errors (RFC 9113 §5.1,
// §6.4): above the last stream opened by the client, or a stream of the server, which does not push. On a closed
// stream, here one the client skipped, they are ignored.
TEST(Http2Connection, FramesOnIdleStreamsAreConnectionErrors) {
  struct FrameCase {
    RawBytes (*make)(uint32_t streamId);
    ErrorMsg errorMsg;
  };
  const FrameCase frameCases[]{
      FrameCase{
          [](uint32_t streamId) {
            RawBytes frame;
            WriteRstStreamFrame(frame, streamId, ErrorCode::Cancel);
            return frame;
          },
          ErrorMsg::RST_STREAMOnIdleStream,
      },
      FrameCase{
          [](uint32_t streamId) {
            static constexpr std::byte kPayload[]{std::byte{'d'}, std::byte{'a'}, std::byte{'t'}, std::byte{'a'}};
            const auto frame = SerializeFrame(
                FrameHeader(static_cast<uint32_t>(std::size(kPayload)), FrameType::Data, FrameFlags::None, streamId),
                kPayload);
            return RawBytes(std::span<const std::byte>(frame));
          },
          ErrorMsg::DATAOnIdleStream,
      },
      FrameCase{
          [](uint32_t streamId) {
            RawBytes frame;
            WriteWindowUpdateFrame(frame, streamId, 100);
            return frame;
          },
          ErrorMsg::WINDOW_UPDATEOnIdleStream,
      },
      // A zero increment is a stream error, which cannot be reported on a stream that does not exist yet.
      FrameCase{
          [](uint32_t streamId) {
            RawBytes frame;
            WriteWindowUpdateFrame(frame, streamId, 0);
            return frame;
          },
          ErrorMsg::WINDOW_UPDATEOnIdleStream,
      },
  };
  const auto expectIdleStreamError = [](Http2Connection& conn, std::span<const std::byte> frame, ErrorMsg errorMsg) {
    const auto res = conn.processInput(frame);
    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
    EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
    EXPECT_EQ(res.errorMsg, errorMsg);
  };

  Http2Config config;
  for (const FrameCase& frameCase : frameCases) {
    for (const uint32_t idleStreamId : {5U, 2U}) {
      Http2Connection server(config, true);
      RecordingEventSink serverSink(server);
      AdvanceToOpenAndDrainSettingsAck(server);
      OpenClientStream(server, 3);
      FeedConnection(server, frameCase.make(1));
      EXPECT_TRUE(server.isOpen());
      expectIdleStreamError(server, frameCase.make(idleStreamId), frameCase.errorMsg);
    }

    // The idle streams of a client are above the last one it opened.
    Http2Connection client(config, false);
    RecordingEventSink clientSink(client);
    AdvanceClientToOpen(client);
    RawChars request;
    request.append(MakeHttp1HeaderLine(":method", "GET"));
    request.append(MakeHttp1HeaderLine(":path", "/"));
    ASSERT_EQ(client.sendHeaders(1, http::StatusCode{}, HeadersView(request), false), ErrorCode::NoError);
    (void)DrainPendingOutput(client);
    expectIdleStreamError(client, frameCase.make(3), frameCase.errorMsg);
  }
}

// The stream completing the budget of Http2Config::maxStreamsPerConnection sends a graceful GOAWAY (NO_ERROR) naming it
// as the last stream: the client opens its next streams on another connection, while this one serves its streams, then
// has nothing left to do (goAwayCompleted()).
TEST(Http2Connection, MaxStreamsPerConnectionSendsAGracefulGoAway) {
  Http2Config config;
  config.maxStreamsPerConnection = 2;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);
  EXPECT_TRUE(conn.isOpen());

  FeedConnection(conn, StaticGetRequestFrame(3));
  const auto output = DrainPendingOutput(conn);
  const GoAwayFrame goAway = ParseSingleGoAway(output);
  EXPECT_EQ(goAway.lastStreamId, 3U);
  EXPECT_EQ(goAway.errorCode, ErrorCode::NoError);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(goAway.debugData.data()), goAway.debugData.size()),
            "Max Streams Per Connection Reached");
  EXPECT_EQ(conn.state(), ConnectionState::GoAwaySent);
  EXPECT_EQ(conn.activeStreamCount(), 2U);

  // The next streams of the client are ignored.
  FeedConnection(conn, StaticGetRequestFrame(5));
  EXPECT_EQ(conn.getStream(5), nullptr);
  EXPECT_FALSE(conn.goAwayCompleted());

  conn.sendRstStream(1, ErrorCode::Cancel);
  EXPECT_FALSE(conn.goAwayCompleted());
  conn.sendRstStream(3, ErrorCode::Cancel);
  EXPECT_TRUE(conn.goAwayCompleted());
}

// The SETTINGS of this endpoint must be acknowledged within settingsTimeout of the first check after their sending: a
// connection error SETTINGS_TIMEOUT otherwise (RFC 9113 §6.5.3).
TEST(Http2Connection, UnacknowledgedSettingsTimeOut) {
  using namespace std::chrono_literals;
  using Action = Http2Connection::ProcessResult::Action;
  Http2Config config;
  config.settingsTimeout = 100ms;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(conn.checkTimeouts(start, start).action, Action::Continue);  // not sent yet: no wait started
  AdvanceToOpenAndDrainSettingsAck(conn);  // the SETTINGS of the client, without acknowledging those of the server

  // The first check after their sending starts the wait.
  EXPECT_EQ(conn.checkTimeouts(start + 1s, start).action, Action::Continue);
  EXPECT_EQ(conn.checkTimeouts(start + 1099ms, start).action, Action::Continue);
  const auto res = conn.checkTimeouts(start + 1100ms, start);
  EXPECT_EQ(res.action, Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::SettingsTimeout);
  EXPECT_EQ(res.errorMsg, ErrorMsg::SETTINGSTimeout);
  const auto output = DrainPendingOutput(conn);
  EXPECT_EQ(ParseSingleGoAway(output).errorCode, ErrorCode::SettingsTimeout);

  // A later sweep on the closed connection runs no timer: the error is reported once, and nothing follows the GOAWAY.
  EXPECT_EQ(conn.checkTimeouts(start + 1200ms, start).action, Action::Continue);
  EXPECT_FALSE(conn.hasPendingOutput());

  // Acknowledged, once their wait started or before, they never time out.
  for (const bool waitStarted : {true, false}) {
    Http2Connection otherConn(config, true);
    RecordingEventSink otherSink(otherConn);
    AdvanceToOpenAndDrainSettingsAck(otherConn);
    if (waitStarted) {
      EXPECT_EQ(otherConn.checkTimeouts(start, start).action, Action::Continue);
    }
    AcknowledgeSettings(otherConn);
    EXPECT_EQ(otherConn.checkTimeouts(start + 1h, start + 1h).action, Action::Continue);
  }
}

// The next check of the timers must come when the first of the running ones elapses.
TEST(Http2Connection, NextTimeoutIsTheFirstTimerToElapse) {
  using namespace std::chrono_literals;
  using Action = Http2Connection::ProcessResult::Action;
  static constexpr auto kNever = std::chrono::steady_clock::time_point::max();
  Http2Config config;
  config.settingsTimeout = 5s;
  config.streamIdleTimeout = 3s;
  config.pingInterval = 2s;
  config.pingTimeout = 1s;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(conn.hasTimeoutToStart());
  EXPECT_EQ(conn.nextTimeout(start), kNever);

  AdvanceToOpenAndDrainSettingsAck(conn);
  EXPECT_TRUE(conn.hasTimeoutToStart());
  EXPECT_EQ(conn.nextTimeout(start), kNever);
  conn.startTimeouts(start);
  EXPECT_FALSE(conn.hasTimeoutToStart());
  conn.startTimeouts(start + 1s);  // started already
  EXPECT_EQ(conn.nextTimeout(start), start + 5s);

  const std::span<const std::byte> request(kStaticGetRequest);
  FeedConnection(conn, HeadersFrame(1, request.first(1), FrameFlags::HeadersEndStream));
  EXPECT_TRUE(conn.hasTimeoutToStart());
  conn.startTimeouts(start + 1s);
  EXPECT_FALSE(conn.hasTimeoutToStart());
  EXPECT_EQ(conn.nextTimeout(start + 2500ms), start + 4s);
  // A stream is open: a PING once the connection is silent.
  EXPECT_EQ(conn.nextTimeout(start + 1s), start + 3s);
  FeedConnection(conn, LastContinuationFrame(1, request.subspan(1)));
  EXPECT_EQ(conn.nextTimeout(start + 2500ms), start + 4500ms);
  EXPECT_EQ(conn.nextTimeout(start + 4s), start + 5s);
  AcknowledgeSettings(conn);
  EXPECT_EQ(conn.nextTimeout(start + 10s), start + 12s);
  EXPECT_EQ(conn.checkTimeouts(start + 12s, start + 10s).action, Action::OutputReady);
  EXPECT_EQ(conn.nextTimeout(start + 10s), start + 13s);
  EXPECT_EQ(conn.nextTimeout(start + 12500ms), start + 13500ms);

  EXPECT_EQ(conn.checkTimeouts(start + 13s, start + 10s).action, Action::Error);
  EXPECT_EQ(conn.nextTimeout(start + 10s), kNever);
}

// No timer can be disabled with 0 (Http2Config::validate() rejects it): std::chrono::milliseconds::max(), or any value
// beyond the range of the clock, never expires.
TEST(Http2Connection, TimeoutsBeyondTheRangeOfTheClockNeverExpire) {
  using namespace std::chrono_literals;
  using Action = Http2Connection::ProcessResult::Action;
  const auto start = std::chrono::steady_clock::now();
  // Representable: 'start' is the time since boot (or since an epoch close to it).
  const auto muchLater =
      start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::years{200});
  for (const std::chrono::milliseconds timeout :
       {std::chrono::milliseconds::max(), std::chrono::milliseconds{std::chrono::years{1000}}}) {
    // The SETTINGS are never acknowledged.
    Http2Config config;
    config.settingsTimeout = timeout;
    Http2Connection settingsConn(config, true);
    RecordingEventSink settingsSink(settingsConn);
    AdvanceToOpenAndDrainSettingsAck(settingsConn);
    EXPECT_EQ(settingsConn.checkTimeouts(start, start).action, Action::Continue);
    EXPECT_EQ(settingsConn.checkTimeouts(muchLater, start).action, Action::Continue);

    // A connection with an open stream is never pinged.
    config = Http2Config{};
    config.pingInterval = timeout;
    Http2Connection silentConn(config, true);
    RecordingEventSink silentSink(silentConn);
    AdvanceToOpenAndDrainSettingsAck(silentConn);
    AcknowledgeSettings(silentConn);
    OpenClientStream(silentConn, 1);
    EXPECT_EQ(silentConn.checkTimeouts(muchLater, start).action, Action::Continue);
    EXPECT_FALSE(silentConn.hasPendingOutput());

    // A PING is never acknowledged: no second PING, and the connection stays open.
    config = Http2Config{};
    config.pingInterval = 1s;
    config.pingTimeout = timeout;
    Http2Connection pingConn(config, true);
    RecordingEventSink pingSink(pingConn);
    AdvanceToOpenAndDrainSettingsAck(pingConn);
    AcknowledgeSettings(pingConn);
    OpenClientStream(pingConn, 1);
    EXPECT_EQ(pingConn.checkTimeouts(start + 1s, start).action, Action::OutputReady);
    const auto pingOutput = DrainPendingOutput(pingConn);
    EXPECT_EQ(ParseSingleFrame(pingOutput).header.type(), FrameType::Ping);
    EXPECT_EQ(pingConn.checkTimeouts(muchLater, start).action, Action::Continue);
    EXPECT_FALSE(pingConn.hasPendingOutput());

    // A field block is never ended.
    config = Http2Config{};
    config.streamIdleTimeout = timeout;
    Http2Connection blockConn(config, true);
    RecordingEventSink blockSink(blockConn);
    AdvanceToOpenAndDrainSettingsAck(blockConn);
    AcknowledgeSettings(blockConn);
    FeedConnection(blockConn, HeadersFrame(1, std::span(kStaticGetRequest).first(1), FrameFlags::None));
    EXPECT_EQ(blockConn.checkTimeouts(start, start).action, Action::Continue);
    EXPECT_EQ(blockConn.checkTimeouts(muchLater, muchLater).action, Action::Continue);
    EXPECT_FALSE(blockConn.hasPendingOutput());
  }
}

// While streams are open, a PING is sent once nothing happened on the connection for pingInterval, and must be
// acknowledged within pingTimeout. An idle connection is not pinged: its keep-alive timeout applies.
TEST(Http2Connection, PingKeepAliveDetectsADeadPeer) {
  using namespace std::chrono_literals;
  using Action = Http2Connection::ProcessResult::Action;
  Http2Config config;
  config.pingInterval = 1s;
  config.pingTimeout = 2s;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  AcknowledgeSettings(conn);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(conn.checkTimeouts(start + 10s, start).action, Action::Continue);
  EXPECT_FALSE(conn.hasPendingOutput());

  OpenClientStream(conn, 1);
  EXPECT_EQ(conn.checkTimeouts(start + 999ms, start).action, Action::Continue);
  EXPECT_EQ(conn.checkTimeouts(start + 1s, start).action, Action::OutputReady);
  const auto pingOutput = DrainPendingOutput(conn);
  const SingleFrame ping = ParseSingleFrame(pingOutput);
  EXPECT_EQ(ping.header.type(), FrameType::Ping);
  EXPECT_FALSE(ping.header.hasFlag(FrameFlags::PingAck));

  // Its acknowledgement ends the wait: the next PING is sent once nothing happened for pingInterval again.
  RawBytes ack;
  WritePingFrame(ack, PingFrame{{}, true});
  FeedConnection(conn, ack);
  EXPECT_FALSE(conn.hasPendingOutput());
  EXPECT_EQ(conn.checkTimeouts(start + 5s, start + 4500ms).action, Action::Continue);
  EXPECT_EQ(conn.checkTimeouts(start + 5500ms, start + 4500ms).action, Action::OutputReady);
  (void)DrainPendingOutput(conn);

  // Not acknowledged within pingTimeout: the peer is considered dead.
  EXPECT_EQ(conn.checkTimeouts(start + 7499ms, start + 4500ms).action, Action::Continue);
  EXPECT_FALSE(conn.hasPendingOutput());
  const auto res = conn.checkTimeouts(start + 7500ms, start + 4500ms);
  EXPECT_EQ(res.action, Action::Error);
  EXPECT_EQ(res.errorMsg, ErrorMsg::PINGTimeout);
  const auto goAwayOutput = DrainPendingOutput(conn);
  EXPECT_EQ(ParseSingleGoAway(goAwayOutput).errorCode, ErrorCode::NoError);
}

// A peer active after the PING (reading the output queued before it, slowly) is alive: its acknowledgement is awaited
// from its last activity (the activity before the PING does not move the deadline, see PingKeepAliveDetectsADeadPeer).
TEST(Http2Connection, PingAcknowledgementIsAwaitedFromTheLastActivityAfterIt) {
  using namespace std::chrono_literals;
  using Action = Http2Connection::ProcessResult::Action;
  Http2Config config;
  config.pingInterval = 1s;
  config.pingTimeout = 2s;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  AcknowledgeSettings(conn);
  OpenClientStream(conn, 1);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(conn.checkTimeouts(start + 1s, start).action, Action::OutputReady);
  (void)DrainPendingOutput(conn);

  EXPECT_EQ(conn.checkTimeouts(start + 3s, start + 2500ms).action, Action::Continue);
  EXPECT_EQ(conn.checkTimeouts(start + 4499ms, start + 2500ms).action, Action::Continue);
  const auto res = conn.checkTimeouts(start + 4500ms, start + 2500ms);
  EXPECT_EQ(res.action, Action::Error);
  EXPECT_EQ(res.errorMsg, ErrorMsg::PINGTimeout);
}

// The peer can send nothing but the CONTINUATION frames of a field block until it ends it (RFC 9113 §6.10): the block
// must be complete within streamIdleTimeout of the first check after its HEADERS frame, its frames not restarting the
// wait. A connection error NO_ERROR otherwise.
TEST(Http2Connection, UnfinishedFieldBlockTimesOut) {
  using namespace std::chrono_literals;
  using Action = Http2Connection::ProcessResult::Action;
  Http2Config config;
  config.streamIdleTimeout = 1s;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  vector<uint32_t> streamsDecoded;
  connSink.onHeadersDecodedFn = [&streamsDecoded](uint32_t streamId, const SvToSvMap&, bool) {
    streamsDecoded.push_back(streamId);
  };
  AdvanceToOpenAndDrainSettingsAck(conn);
  AcknowledgeSettings(conn);
  const std::span<const std::byte> request(kStaticGetRequest);
  const auto start = std::chrono::steady_clock::now();

  // A field block ended in time.
  FeedConnection(conn, HeadersFrame(1, request.first(1), FrameFlags::HeadersEndStream));
  EXPECT_EQ(conn.checkTimeouts(start, start).action, Action::Continue);
  FeedConnection(conn, LastContinuationFrame(1, request.subspan(1)));
  EXPECT_EQ(streamsDecoded, vector<uint32_t>{1});

  // The next one waits from the first check after its HEADERS frame, beyond the deadline of the previous one.
  FeedConnection(conn, HeadersFrame(3, request.first(1), FrameFlags::HeadersEndStream));
  EXPECT_EQ(conn.checkTimeouts(start + 1500ms, start + 1500ms).action, Action::Continue);
  FeedConnection(conn,
                 SerializeFrame(FrameHeader(1, FrameType::Continuation, FrameFlags::None, 3), request.subspan(1, 1)));
  EXPECT_EQ(conn.checkTimeouts(start + 2499ms, start + 2400ms).action, Action::Continue);
  EXPECT_FALSE(conn.hasPendingOutput());
  const auto res = conn.checkTimeouts(start + 2500ms, start + 2400ms);
  EXPECT_EQ(res.action, Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::NoError);
  EXPECT_EQ(res.errorMsg, ErrorMsg::HeaderBlockTimeout);
  const auto output = DrainPendingOutput(conn);
  const GoAwayFrame goAway = ParseSingleGoAway(output);
  EXPECT_EQ(goAway.errorCode, ErrorCode::NoError);
  EXPECT_EQ(goAway.lastStreamId, 3U);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(goAway.debugData.data()), goAway.debugData.size()),
            "Header Block Timeout");
  EXPECT_EQ(streamsDecoded, vector<uint32_t>{1});
}

// A dynamic table size update above our SETTINGS_HEADER_TABLE_SIZE is a connection error (RFC 7541 §6.3): the peer
// could otherwise make the dynamic table of the decoder hold up to 4 GiB.
TEST(Http2Connection, DynamicTableSizeUpdateAboveHeaderTableSizeIsCompressionError) {
  Http2Config config;
  config.headerTableSize = 8192;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  const uint8_t flags = FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream;

  HpackEncoder encoder(4096, 4096);
  encoder.setMaxDynamicTableSize(config.headerTableSize);
  const RawBytes request = EncodeFieldBlock(
      encoder, {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}});
  FeedConnection(conn, HeadersFrame(1, request, flags));
  EXPECT_EQ(Http2ConnectionTest::DecoderDynamicTable(conn).maxSizeBytes(), config.headerTableSize);

  RawBytes oversized;
  encoder.encodeDynamicTableSizeUpdate(oversized, config.headerTableSize + 1U);
  const auto res = conn.processInput(HeadersFrame(3, oversized, flags));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::CompressionError);
  EXPECT_EQ(Http2ConnectionTest::DecoderDynamicTable(conn).maxSizeBytes(), config.headerTableSize);
}

// A headerTableSize below the initial 4096 bytes applies once the peer acknowledges our SETTINGS (RFC 9113 §4.3.1):
// the requests its encoder sent before may refer to the dynamic table it had until then.
TEST(Http2Connection, SmallerHeaderTableSizeAppliesOnSettingsAck) {
  Http2Config config;
  config.headerTableSize = 0;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  vector<uint32_t> headerStreams;
  connSink.onHeadersDecodedFn = [&](uint32_t streamId, const SvToSvMap&, bool) { headerStreams.push_back(streamId); };
  const uint8_t flags = FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream;
  const std::initializer_list<std::pair<std::string_view, std::string_view>> fields{
      {":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}, {"x-custom", "value"},
  };

  // The second request refers to the fields of the first one by their dynamic table index.
  HpackEncoder encoder(4096, 4096);
  FeedConnection(conn, HeadersFrame(1, EncodeFieldBlock(encoder, fields), flags));
  FeedConnection(conn, HeadersFrame(3, EncodeFieldBlock(encoder, fields), flags));
  EXPECT_EQ(headerStreams, (vector<uint32_t>{1, 3}));
  EXPECT_GT(Http2ConnectionTest::DecoderDynamicTable(conn).entryCount(), 0U);

  FeedConnection(conn, SerializeFrame(FrameHeader(0, FrameType::Settings, FrameFlags::SettingsAck, 0),
                                      std::span<const std::byte>{}));
  EXPECT_EQ(Http2ConnectionTest::DecoderDynamicTable(conn).maxSizeBytes(), 0U);
  EXPECT_EQ(Http2ConnectionTest::DecoderDynamicTable(conn).entryCount(), 0U);

  // The encoder starts its next block by reducing its table accordingly.
  encoder.setMaxDynamicTableSize(config.headerTableSize);
  FeedConnection(conn, HeadersFrame(5, EncodeFieldBlock(encoder, fields), flags));
  EXPECT_EQ(headerStreams, (vector<uint32_t>{1, 3, 5}));

  RawBytes oversized;
  encoder.encodeDynamicTableSizeUpdate(oversized, kDefaultHeaderTableSize);
  const auto res = conn.processInput(HeadersFrame(7, oversized, flags));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::CompressionError);
}

// The encoder starts with the initial 4096 bytes of the table of the peer (RFC 9113 §4.3.1), and keeps at most
// headerTableSize bytes whatever the peer advertises: advertising 4 GiB would otherwise make it keep every indexed
// field sent on the connection.
TEST(Http2Connection, EncoderDynamicTableIsCappedByHeaderTableSize) {
  Http2Config serverConfig;
  serverConfig.headerTableSize = 8192;
  Http2Config clientConfig;
  clientConfig.headerTableSize = std::numeric_limits<uint32_t>::max();
  Http2Connection server(serverConfig, true);
  Http2Connection client(clientConfig, false);
  RecordingEventSink clientSink(client);
  vector<std::string> requestIds;
  clientSink.onHeadersDecodedFn = [&](uint32_t, const SvToSvMap& headers, bool) {
    if (const auto it = headers.find("x-request-id"); it != headers.end()) {
      requestIds.emplace_back(it->second);
    }
  };
  EXPECT_EQ(Http2ConnectionTest::EncoderDynamicTable(server).maxSizeBytes(), kDefaultHeaderTableSize);

  client.sendClientPreface();
  const auto pump = [&] {
    for (int iter = 0; iter < 8 && (client.hasPendingOutput() || server.hasPendingOutput()); ++iter) {
      if (client.hasPendingOutput()) {
        PumpOutput(client, server);
      }
      if (server.hasPendingOutput()) {
        PumpOutput(server, client);
      }
    }
  };
  pump();
  ASSERT_TRUE(server.isOpen());

  // Each response adds a field of about 110 bytes to the dynamic table.
  static constexpr uint32_t kNbResponses = 300;
  const std::string idPrefix(64U, 'r');
  for (uint32_t idx = 0; idx < kNbResponses; ++idx) {
    const uint32_t streamId = 1U + (2U * idx);
    RawChars reqHeaders;
    reqHeaders.append(MakeHttp1HeaderLine(":method", "GET"));
    reqHeaders.append(MakeHttp1HeaderLine(":scheme", "http"));
    reqHeaders.append(MakeHttp1HeaderLine(":authority", "example.com"));
    reqHeaders.append(MakeHttp1HeaderLine(":path", "/"));
    ASSERT_EQ(client.sendHeaders(streamId, http::StatusCode{}, HeadersView(reqHeaders), true), ErrorCode::NoError);
    pump();

    RawChars respHeaders;
    respHeaders.append(MakeHttp1HeaderLine("x-request-id", idPrefix + std::to_string(idx)));
    ASSERT_EQ(server.sendHeaders(streamId, http::StatusCodeOK, HeadersView(respHeaders), true), ErrorCode::NoError);
    server.finalizeSendClosedStream(streamId);
    pump();
  }

  ASSERT_EQ(requestIds.size(), kNbResponses);
  EXPECT_EQ(requestIds.back(), idPrefix + std::to_string(kNbResponses - 1U));
  const HpackDynamicTable& table = Http2ConnectionTest::EncoderDynamicTable(server);
  EXPECT_EQ(table.maxSizeBytes(), serverConfig.headerTableSize);
  EXPECT_LE(table.currentSizeBytes(), serverConfig.headerTableSize);
  EXPECT_EQ(Http2ConnectionTest::DecoderDynamicTable(client).maxSizeBytes(), serverConfig.headerTableSize);
}

// Browsers advertise a larger table than the default headerTableSize: the table of the encoder does not change, so
// there is no size update to send.
TEST(Http2Connection, LargerPeerHeaderTableSizeSendsNoSizeUpdate) {
  Http2Config config;
  Http2Connection conn(config, true);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);
  RawBytes settings;
  const SettingsEntry settingsEntries[]{SettingsEntry{SettingsParameter::HeaderTableSize, 65536U}};
  WriteSettingsFrame(settings, settingsEntries);
  FeedConnection(conn, std::span<const std::byte>(settings.data(), settings.size()));
  (void)DrainPendingOutput(conn);
  ASSERT_EQ(conn.state(), ConnectionState::Open);

  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  const auto dbg = DecodeFirstHeadersFromOutput(DrainPendingOutput(conn));
  ASSERT_TRUE(dbg.decodeSuccess);
  ASSERT_FALSE(dbg.headerBlockBytes.empty());
  EXPECT_NE(static_cast<uint8_t>(dbg.headerBlockBytes[0]) & 0xE0U, 0x20U);
  EXPECT_EQ(Http2ConnectionTest::EncoderDynamicTable(conn).maxSizeBytes(), kDefaultHeaderTableSize);
}

// A peer advertising 0 then 4096 may have cleared its table as soon as the first value was acknowledged: the next block
// has to clear the table of the encoder too, before restoring its size (RFC 7541 §4.2).
TEST(Http2Connection, HeaderTableSizeChangedTwiceSignalsTheSmallestThenTheLast) {
  Http2Config config;
  Http2Connection conn(config, true);
  AdvanceToOpenAndDrainSettingsAck(conn);
  HpackDecoder peerDecoder(kDefaultHeaderTableSize, std::numeric_limits<uint32_t>::max(), true,
                           HpackDecoder::Messages::Responses);

  RawChars headers;
  headers.append(MakeHttp1HeaderLine("x-custom", "value"));
  uint32_t streamId = 1;
  const auto sendResponse = [&] {
    EXPECT_EQ(conn.sendHeaders(streamId, http::StatusCodeOK, HeadersView(headers), true), ErrorCode::NoError);
    streamId += 2U;
    return DecodeFirstHeadersFromOutput(DrainPendingOutput(conn)).headerBlockBytes;
  };
  const auto feedSettings = [&](std::span<const SettingsEntry> entries) {
    RawBytes settings;
    WriteSettingsFrame(settings, entries);
    FeedConnection(conn, settings);
    (void)DrainPendingOutput(conn);
  };
  const auto expectTableRestored = [&] {
    peerDecoder.setMaxDynamicTableSize(0U);
    peerDecoder.setMaxDynamicTableSize(kDefaultHeaderTableSize);
    const auto block = sendResponse();
    ASSERT_GE(block.size(), 4U);
    EXPECT_EQ(static_cast<uint8_t>(block[0]), 0x20U);  // 0
    EXPECT_EQ(static_cast<uint8_t>(block[1]), 0x3FU);  // 4096 on 3 bytes
    EXPECT_EQ(static_cast<uint8_t>(block[2]), 0xE1U);
    EXPECT_EQ(static_cast<uint8_t>(block[3]), 0x1FU);
    const auto result = peerDecoder.decode(block);
    ASSERT_TRUE(result.isSuccess());
    ASSERT_EQ(result.decodedHeaders.fieldLines.size(), 1U);
    EXPECT_EQ(result.decodedHeaders.fieldLines[0].value, "value");
  };

  ASSERT_TRUE(peerDecoder.decode(sendResponse()).isSuccess());
  EXPECT_EQ(peerDecoder.dynamicTable().entryCount(), 1U);

  // In two SETTINGS frames.
  const SettingsEntry cleared[]{SettingsEntry{SettingsParameter::HeaderTableSize, 0U}};
  const SettingsEntry restored[]{SettingsEntry{SettingsParameter::HeaderTableSize, kDefaultHeaderTableSize}};
  feedSettings(cleared);
  feedSettings(restored);
  expectTableRestored();

  // In a single one.
  const SettingsEntry clearedAndRestored[]{
      SettingsEntry{SettingsParameter::HeaderTableSize, 0U},
      SettingsEntry{SettingsParameter::HeaderTableSize, kDefaultHeaderTableSize},
  };
  feedSettings(clearedAndRestored);
  expectTableRestored();

  EXPECT_EQ(Http2ConnectionTest::EncoderDynamicTable(conn).maxSizeBytes(), kDefaultHeaderTableSize);
  EXPECT_EQ(Http2ConnectionTest::EncoderDynamicTable(conn).entryCount(), peerDecoder.dynamicTable().entryCount());
}

// The decoder of the peer starts with a table of 4096 bytes, and expects a size update in the next header block when it
// advertises a smaller size (RFC 7541 §4.2): nghttp2 fails the connection with COMPRESSION_ERROR otherwise. A
// headerTableSize below 4096 is signaled in the first header block, also when the size advertised by the peer does not
// change the table of the encoder (0 and 0, 2048 and 3000), and when the peer advertises none.
TEST(Http2Connection, HeaderTableSizeBelowTheInitialSizeIsSignaledInTheFirstHeaderBlock) {
  static constexpr uint32_t kNotAdvertised = std::numeric_limits<uint32_t>::max();
  struct Case {
    uint32_t headerTableSize;
    uint32_t advertised;
    vector<uint32_t> updates;
  };
  static const Case cases[]{
      Case{0U, 0U, {0U}},                    // The same size as the table of the encoder
      Case{2048U, 3000U, {2048U}},           // Capped to the size of the table of the encoder
      Case{2048U, kNotAdvertised, {2048U}},  // The peer still has 4096 bytes
      Case{2048U, 1024U, {1024U}},           // Smaller than headerTableSize
      Case{2048U, 65536U, {2048U}},          // Larger than the initial size
      Case{4096U, 3000U, {3000U}},           // The default headerTableSize
      Case{4096U, kNotAdvertised, {}},       // Nothing changes
      Case{4096U, 4096U, {}},                // Nothing changes
      Case{8192U, 3000U, {3000U}},           // Above the initial size
      Case{8192U, 65536U, {8192U}},          // Above the initial size, capped by headerTableSize
      Case{8192U, kNotAdvertised, {}},       // The initial size until the peer advertises a larger one
  };

  for (const bool isServer : {true, false}) {
    for (const auto& [headerTableSize, advertised, updates] : cases) {
      SCOPED_TRACE(::testing::Message() << (isServer ? "server" : "client") << ", headerTableSize " << headerTableSize
                                        << ", advertised " << advertised);
      Http2Config config;
      config.headerTableSize = headerTableSize;
      Http2Connection conn(config, isServer);
      if (isServer) {
        AdvanceToAwaitingSettingsAndDrainSettings(conn);
      } else {
        conn.sendClientPreface();
        (void)DrainPendingOutput(conn);
      }
      const SettingsEntry entries[]{SettingsEntry{SettingsParameter::HeaderTableSize, advertised}};
      RawBytes settings;
      WriteSettingsFrame(settings, std::span<const SettingsEntry>(entries).first(advertised == kNotAdvertised ? 0 : 1));
      FeedConnection(conn, settings);
      (void)DrainPendingOutput(conn);
      ASSERT_TRUE(conn.isOpen());

      HpackDecoder peerDecoder(kDefaultHeaderTableSize, std::numeric_limits<uint32_t>::max(), true,
                               isServer ? HpackDecoder::Messages::Responses : HpackDecoder::Messages::Requests);
      if (advertised != kNotAdvertised) {
        peerDecoder.setMaxDynamicTableSize(advertised);
      }

      RawChars headers;
      if (!isServer) {
        headers.append(MakeHttp1HeaderLine(":method", "GET"));
        headers.append(MakeHttp1HeaderLine(":scheme", "http"));
        headers.append(MakeHttp1HeaderLine(":authority", "example.com"));
        headers.append(MakeHttp1HeaderLine(":path", "/"));
      }
      headers.append(MakeHttp1HeaderLine("x-custom", "value"));
      for (const uint32_t streamId : {1U, 3U}) {
        ASSERT_EQ(
            conn.sendHeaders(streamId, isServer ? http::StatusCodeOK : http::StatusCode{}, HeadersView(headers), true),
            ErrorCode::NoError);
        const vector<std::byte> wireBlock = DecodeFirstHeadersFromOutput(DrainPendingOutput(conn)).headerBlockBytes;
        const std::span<const std::byte> block(wireBlock);

        // Only the first block signals the size.
        RawBytes expectedUpdates;
        if (streamId == 1U) {
          HpackEncoder updateEncoder(4096, 4096);
          for (const uint32_t size : updates) {
            updateEncoder.encodeDynamicTableSizeUpdate(expectedUpdates, size);
          }
        }
        ASSERT_GT(block.size(), expectedUpdates.size());
        EXPECT_TRUE(std::ranges::equal(block.first(expectedUpdates.size()), expectedUpdates));
        EXPECT_NE(static_cast<uint8_t>(block[expectedUpdates.size()]) & 0xE0U, 0x20U);  // not another size update

        const auto result = peerDecoder.decode(block);
        ASSERT_TRUE(result.isSuccess());
        if (isServer) {
          ASSERT_EQ(result.decodedHeaders.fieldLines.size(), 1U);
          EXPECT_EQ(result.decodedHeaders.fieldLines[0].value, "value");
        } else {
          EXPECT_EQ(result.decodedHeaders.headers.at("x-custom"), "value");
        }
      }
      const HpackDynamicTable& encoderTable = Http2ConnectionTest::EncoderDynamicTable(conn);
      EXPECT_EQ(encoderTable.maxSizeBytes(), peerDecoder.dynamicTable().maxSizeBytes());
      EXPECT_EQ(encoderTable.entryCount(), peerDecoder.dynamicTable().entryCount());
    }
  }
}

TEST(Http2Connection, DataFrameExceedsStreamRecvWindow) {
  Http2Config config;
  config.initialWindowSize = 65535;
  config.connectionWindowSize = 1U << 20U;  // Large connection window (1MB)
  config.maxFrameSize = 100000;             // Allow frames up to 100KB
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Create a stream (stream recv window = local initialWindowSize = 65535)
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Send a DATA frame exceeding the stream recv window (65535 bytes)
  vector<std::byte> payload(66000, std::byte{0x42});
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Data, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  // Stream error produces RST_STREAM in output, but processFrames returns NoError
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  ASSERT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  const auto outHeader = ParseFrameHeader(out);
  EXPECT_EQ(outHeader.type(), FrameType::RstStream);
}

// A DATA frame refused by the window of its stream is discarded, but it consumed connection-level credit: never given
// back, it would end up stalling the other streams of the connection.
TEST(Http2Connection, StreamFlowControlErrorGivesBackConnectionCredit) {
  Http2Config config;
  config.initialWindowSize = 65535;
  config.connectionWindowSize = 100000;
  config.maxFrameSize = 100000;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  int resets = 0;
  connSink.onStreamResetFn = ([&resets](uint32_t, ErrorCode) { ++resets; });
  OpenClientStream(conn, 1);

  FeedDataFrame(conn, 1, 66000);

  EXPECT_EQ(resets, 1);
  EXPECT_EQ(conn.connectionRecvWindow(), 100000);
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(conn), 0), vector<uint32_t>{66000U});
}

TEST(Http2Connection, DataFrameOnHalfClosedRemoteIsStreamError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Have client send HEADERS with END_STREAM for stream 1 → HalfClosedRemote on server
  HpackEncoder encoder(4096, 4096);
  RawBytes headerBlock;
  encoder.encode(headerBlock, ":method", "GET");
  encoder.encode(headerBlock, ":path", "/");
  encoder.encode(headerBlock, ":scheme", "https");
  encoder.encode(headerBlock, ":authority", "localhost");

  RawBytes headersBuf;
  WriteFrame(headersBuf, FrameType::Headers, ComputeHeaderFrameFlags(true, true), 1,
             static_cast<uint32_t>(headerBlock.size()));
  headersBuf.unchecked_append(
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(headerBlock.data()), headerBlock.size()));

  auto hdrSpan = std::span<const std::byte>(reinterpret_cast<const std::byte*>(headersBuf.data()), headersBuf.size());
  auto resHdr = conn.processInput(hdrSpan);
  ASSERT_NE(resHdr.action, Http2Connection::ProcessResult::Action::Error);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Now send DATA on stream 1 → canReceive() false (HalfClosedRemote) → stream error
  std::byte payload[]{std::byte{0x01}, std::byte{0x02}, std::byte{0x03}, std::byte{0x04}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Data, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  ASSERT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  const auto outHeader = ParseFrameHeader(out);
  EXPECT_EQ(outHeader.type(), FrameType::RstStream);
}

// ============================
// HEADERS frame error path coverage
// ============================

TEST(Http2Connection, HeadersFrameWithInvalidPaddingIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Build a HEADERS frame with PADDED flag where pad length exceeds payload.
  // flags: PADDED (0x08) | END_HEADERS (0x04)
  std::byte payload[]{std::byte{0xFF}, std::byte{0x82}};  // pad_length=255, minimal HPACK
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Headers,
                           FrameFlags::HeadersEndHeaders | FrameFlags::HeadersPadded, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Connection, HeadersEvenStreamIdFromClientIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);  // server
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Send a HEADERS frame with even stream ID (server-initiated) from a client peer
  HpackEncoder encoder(4096, 4096);
  RawBytes headerBlock;
  encoder.encode(headerBlock, ":method", "GET");
  encoder.encode(headerBlock, ":path", "/");
  encoder.encode(headerBlock, ":scheme", "https");
  encoder.encode(headerBlock, ":authority", "localhost");

  RawBytes buf;
  WriteFrame(buf, FrameType::Headers, ComputeHeaderFrameFlags(true, true), 2,
             static_cast<uint32_t>(headerBlock.size()));
  buf.unchecked_append(
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(headerBlock.data()), headerBlock.size()));

  auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), buf.size());
  auto res = conn.processInput(span);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Connection, HeadersStreamIdNotIncreasingIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);  // server
  AdvanceToOpenAndDrainSettingsAck(conn);

  HpackEncoder encoder(4096, 4096);

  // Send HEADERS for stream 3 first
  {
    RawBytes headerBlock;
    encoder.encode(headerBlock, ":method", "GET");
    encoder.encode(headerBlock, ":path", "/first");
    encoder.encode(headerBlock, ":scheme", "https");
    encoder.encode(headerBlock, ":authority", "localhost");

    RawBytes buf;
    WriteFrame(buf, FrameType::Headers, ComputeHeaderFrameFlags(true, true), 3,
               static_cast<uint32_t>(headerBlock.size()));
    buf.unchecked_append(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(headerBlock.data()), headerBlock.size()));

    auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), buf.size());
    auto res = conn.processInput(span);
    ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  }
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Now send HEADERS for stream 1 (not increasing)
  {
    RawBytes headerBlock;
    encoder.encode(headerBlock, ":method", "GET");
    encoder.encode(headerBlock, ":path", "/second");
    encoder.encode(headerBlock, ":scheme", "https");
    encoder.encode(headerBlock, ":authority", "localhost");

    RawBytes buf;
    WriteFrame(buf, FrameType::Headers, ComputeHeaderFrameFlags(true, true), 1,
               static_cast<uint32_t>(headerBlock.size()));
    buf.unchecked_append(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(headerBlock.data()), headerBlock.size()));

    auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), buf.size());
    auto res = conn.processInput(span);
    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
    EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  }
}

// A HEADERS frame exceeding our SETTINGS_MAX_CONCURRENT_STREAMS is a stream error (RFC 9113 §5.1.2), not a connection
// error: the stream is refused with REFUSED_STREAM, so that the peer can retry its request, and the other streams go
// on. Its field block, whole or split into CONTINUATION frames, still updates the HPACK decoding state.
TEST(Http2Connection, HeadersAboveMaxConcurrentStreamsRefuseTheStream) {
  for (const bool split : {false, true}) {
    SCOPED_TRACE(split ? "split into CONTINUATION" : "single HEADERS");
    Http2Config config;
    config.maxConcurrentStreams = 1;
    Http2Connection conn(config, true);
    RecordingEventSink connSink(conn);
    AdvanceToOpenAndDrainSettingsAck(conn);
    vector<uint32_t> headerStreams;
    std::string refusedValue;
    vector<uint32_t> resetStreams;
    ErrorCode resetCode = ErrorCode::NoError;
    connSink.onHeadersDecodedFn = [&](uint32_t streamId, const SvToSvMap& headers, bool) {
      headerStreams.push_back(streamId);
      if (const auto it = headers.find("x-refused"); it != headers.end()) {
        refusedValue.assign(it->second);
      }
    };
    connSink.onStreamResetFn = [&](uint32_t streamId, ErrorCode errorCode) {
      resetStreams.push_back(streamId);
      resetCode = errorCode;
    };

    // Stream 1 stays open (no END_STREAM).
    HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
    const RawBytes first = EncodeFieldBlock(
        encoder, {{":method", "POST"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/upload"}});
    FeedConnection(conn, HeadersFrame(1, first, FrameFlags::HeadersEndHeaders));
    ASSERT_EQ(headerStreams, vector<uint32_t>{1});

    // Stream 3 exceeds the limit. Its x-refused field goes into the HPACK dynamic table.
    const std::initializer_list<std::pair<std::string_view, std::string_view>> request{
        {":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}, {"x-refused", "value"},
    };
    const RawBytes refused = EncodeFieldBlock(encoder, request);
    const std::span<const std::byte> refusedSpan(refused.data(), refused.size());
    if (split) {
      FeedConnection(conn, HeadersFrame(3, refusedSpan.first(3), FrameFlags::HeadersEndStream));
    } else {
      FeedConnection(conn, HeadersFrame(3, refusedSpan, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
    }
    EXPECT_EQ(conn.state(), ConnectionState::Open);
    EXPECT_EQ(resetStreams, vector<uint32_t>{3});
    EXPECT_EQ(resetCode, ErrorCode::RefusedStream);
    EXPECT_EQ(conn.activeStreamCount(), 1U);
    EXPECT_EQ(conn.lastPeerStreamId(), 3U);

    const auto output = conn.getPendingOutput();
    ASSERT_EQ(output.size(), FrameHeader::kSize + sizeof(uint32_t));
    const auto outputHeader = ParseFrameHeader(output);
    EXPECT_EQ(outputHeader.type(), FrameType::RstStream);
    EXPECT_EQ(outputHeader.streamId(), 3U);
    RstStreamFrame reset;
    ASSERT_EQ(ParseRstStreamFrame(output.subspan(FrameHeader::kSize), reset), FrameParseResult::Ok);
    EXPECT_EQ(reset.errorCode, ErrorCode::RefusedStream);
    conn.onOutputWritten(output.size());

    if (split) {
      // The rest of the field block, sent before the peer received the RST_STREAM, is not a protocol error.
      FeedConnection(conn, SerializeFrame(FrameHeader(static_cast<uint32_t>(refusedSpan.size() - 3),
                                                      FrameType::Continuation, FrameFlags::ContinuationEndHeaders, 3),
                                          refusedSpan.subspan(3)));
      EXPECT_FALSE(conn.hasPendingOutput());
    }
    EXPECT_EQ(headerStreams, vector<uint32_t>{1});

    // Once stream 1 ends, the peer retries the request on stream 5, referring to x-refused by its dynamic table index:
    // decoded only if the field block of stream 3 was.
    RawBytes peerReset;
    WriteRstStreamFrame(peerReset, 1, ErrorCode::Cancel);
    FeedConnection(conn, std::span<const std::byte>(peerReset.data(), peerReset.size()));
    EXPECT_EQ(conn.activeStreamCount(), 0U);
    const RawBytes retry = EncodeFieldBlock(encoder, request);
    FeedConnection(conn, HeadersFrame(5, retry, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
    EXPECT_EQ(headerStreams, (vector<uint32_t>{1, 5}));
    EXPECT_EQ(refusedValue, "value");
  }
}

TEST(Http2Connection, HeadersStreamDependsOnItselfIsStreamError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Build a HEADERS frame with PRIORITY flag where streamDependency == streamId
  RawBytes buf;
  std::byte hb[]{std::byte{0x82}};
  // Stream 1 depends on stream 1 (itself)
  WriteHeadersFrameWithPriority(buf, 1, hb, 1, 16, false, false, true);

  auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), buf.size());
  auto res = conn.processInput(span);
  // Stream error produces RST_STREAM in output
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  ASSERT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  const auto outHeader = ParseFrameHeader(out);
  EXPECT_EQ(outHeader.type(), FrameType::RstStream);
}

namespace {

// The pending output of `conn` must be a single RST_STREAM frame on this stream, with this error code.
void ExpectSingleRstStream(Http2Connection& conn, uint32_t streamId, ErrorCode errorCode) {
  const auto output = DrainPendingOutput(conn);
  ASSERT_EQ(output.size(), FrameHeader::kSize + sizeof(uint32_t));
  const auto header = ParseFrameHeader(output);
  EXPECT_EQ(header.type(), FrameType::RstStream);
  EXPECT_EQ(header.streamId(), streamId);
  RstStreamFrame reset;
  ASSERT_EQ(ParseRstStreamFrame(std::span<const std::byte>(output).subspan(FrameHeader::kSize), reset),
            FrameParseResult::Ok);
  EXPECT_EQ(reset.errorCode, errorCode);
}

// A HEADERS frame ending the stream, whose priority makes the stream depend on itself.
RawBytes SelfDependentHeadersFrame(uint32_t streamId, std::span<const std::byte> block, bool endHeaders) {
  RawBytes frame;
  WriteHeadersFrameWithPriority(frame, streamId, block, streamId, 16, false, true, endHeaders);
  return frame;
}

// The values of these fields in `headers`, one after the other.
std::string FieldValues(const SvToSvMap& headers, std::initializer_list<std::string_view> names) {
  std::string values;
  for (const std::string_view name : names) {
    if (const auto it = headers.find(name); it != headers.end()) {
      values.append(it->second);
    }
  }
  return values;
}

}  // namespace

// A stream cannot depend on itself: a stream error (RFC 7540 §5.3.1), reported once the HEADERS frame has opened the
// stream, a RST_STREAM being forbidden on an idle one (RFC 9113 §6.4). Its field block, whole or split into
// CONTINUATION frames, still updates the HPACK decoding state (RFC 9113 §4.3).
TEST(Http2Connection, HeadersDependingOnItselfOpenAndResetTheStreamAndDecodeTheFieldBlock) {
  for (const bool split : {false, true}) {
    SCOPED_TRACE(split ? "split into CONTINUATION" : "single HEADERS");
    Http2Config config;
    Http2Connection conn(config, true);
    RecordingEventSink connSink(conn);
    AdvanceToOpenAndDrainSettingsAck(conn);
    vector<uint32_t> headerStreams;
    std::string lastValues;
    vector<uint32_t> resetStreams;
    ErrorCode resetCode = ErrorCode::NoError;
    connSink.onHeadersDecodedFn = [&](uint32_t streamId, const SvToSvMap& headers, bool) {
      headerStreams.push_back(streamId);
      lastValues = FieldValues(headers, {"x-first", "x-self"});
    };
    connSink.onStreamResetFn = [&](uint32_t streamId, ErrorCode errorCode) {
      resetStreams.push_back(streamId);
      resetCode = errorCode;
    };

    HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
    const RawBytes first = EncodeRequest(encoder, "x-first", "one");
    FeedConnection(conn, HeadersFrame(1, first, FrameFlags::HeadersEndHeaders));

    // Stream 3 depends on itself. Its x-self field enters the HPACK dynamic table, shifting the index of x-first.
    const RawBytes selfDependent = EncodeRequest(encoder, "x-self", "two");
    const std::span<const std::byte> block(selfDependent.data(), selfDependent.size());
    FeedConnection(conn, SelfDependentHeadersFrame(3, split ? block.first(3) : block, !split));

    EXPECT_EQ(conn.state(), ConnectionState::Open);
    EXPECT_EQ(conn.lastPeerStreamId(), 3U);
    EXPECT_EQ(conn.activeStreamCount(), 1U);
    EXPECT_EQ(resetStreams, vector<uint32_t>{3});
    EXPECT_EQ(resetCode, ErrorCode::ProtocolError);
    ExpectSingleRstStream(conn, 3, ErrorCode::ProtocolError);

    if (split) {
      // The rest of the field block, sent before the peer received the RST_STREAM, is not a protocol error.
      FeedConnection(conn, LastContinuationFrame(3, block.subspan(3)));
      EXPECT_FALSE(conn.hasPendingOutput());
    }
    EXPECT_EQ(headerStreams, vector<uint32_t>{1});

    // The next request refers to both fields by their dynamic table index: right only if stream 3 was decoded.
    const RawBytes next = EncodeFieldBlock(
        encoder, {{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {"x-first", "one"}, {"x-self", "two"}});
    FeedConnection(conn, HeadersFrame(5, next, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
    EXPECT_EQ(headerStreams, (vector<uint32_t>{1, 5}));
    EXPECT_EQ(lastValues, "onetwo");
  }
}

// A stream refused above maxConcurrentStreams is not reset a second time for depending on itself.
TEST(Http2Connection, HeadersDependingOnItselfAboveMaxConcurrentStreamsAreOnlyRefused) {
  Http2Config config;
  config.maxConcurrentStreams = 1;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);
  vector<uint32_t> resetStreams;
  connSink.onStreamResetFn = [&](uint32_t streamId, ErrorCode) { resetStreams.push_back(streamId); };

  FeedConnection(conn, SelfDependentHeadersFrame(3, kStaticGetRequest, true));

  ExpectSingleRstStream(conn, 3, ErrorCode::RefusedStream);
  EXPECT_EQ(resetStreams, vector<uint32_t>{3});
  EXPECT_EQ(conn.activeStreamCount(), 1U);
}

// On a stream already open, the dependency on itself resets the stream once: the frames the peer sent before receiving
// the RST_STREAM are ignored (RFC 9113 §5.1). All their field blocks are decoded.
TEST(Http2Connection, HeadersDependingOnItselfResetAnOpenStreamOnce) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);
  vector<uint32_t> headerStreams;
  std::string lastValues;
  vector<uint32_t> resetStreams;
  connSink.onHeadersDecodedFn = [&](uint32_t streamId, const SvToSvMap& headers, bool) {
    headerStreams.push_back(streamId);
    lastValues = FieldValues(headers, {"x-first", "x-second"});
  };
  connSink.onStreamResetFn = [&](uint32_t streamId, ErrorCode) { resetStreams.push_back(streamId); };

  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  const RawBytes first = EncodeFieldBlock(encoder, {{"x-first", "one"}});
  FeedConnection(conn, SelfDependentHeadersFrame(1, first, true));
  ExpectSingleRstStream(conn, 1, ErrorCode::ProtocolError);
  EXPECT_EQ(conn.activeStreamCount(), 0U);

  const RawBytes second = EncodeFieldBlock(encoder, {{"x-second", "two"}});
  FeedConnection(conn, SelfDependentHeadersFrame(1, second, true));
  EXPECT_FALSE(conn.hasPendingOutput());
  EXPECT_EQ(resetStreams, vector<uint32_t>{1});
  EXPECT_TRUE(headerStreams.empty());

  const RawBytes next = EncodeFieldBlock(
      encoder, {{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {"x-first", "one"}, {"x-second", "two"}});
  FeedConnection(conn, HeadersFrame(3, next, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream));
  EXPECT_EQ(headerStreams, vector<uint32_t>{3});
  EXPECT_EQ(lastValues, "onetwo");
}

// The whole frame is parsed before its dependency is looked at: its invalid padding fails the connection.
TEST(Http2Connection, HeadersDependingOnItselfWithInvalidPaddingIsAConnectionError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  constexpr std::byte kPayload[]{
      std::byte{0xC8},                                                     // pad length 200, longer than the payload
      std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},  // stream dependency 1
      std::byte{0x0F},                                                     // weight
      std::byte{0x82},                                                     // header block
  };
  const auto frame = SerializeFrame(
      FrameHeader(static_cast<uint32_t>(std::size(kPayload)), FrameType::Headers,
                  // NOLINTNEXTLINE(bugprone-signed-bitwise) uint8_t flags, promoted to int by the first '|'
                  FrameFlags::HeadersPadded | FrameFlags::HeadersPriority | FrameFlags::HeadersEndHeaders, 1),
      kPayload);

  const auto res = conn.processInput(frame);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(res.errorMsg, ErrorMsg::InvalidPaddingInHEADERSFrame);
}

TEST(Http2Connection, HeadersBlockTooLargeIsEnhanceYourCalm) {
  Http2Config config;
  config.maxFrameSize = 300000;  // Allow large frames to pass frame-size check
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Build a HEADERS frame without END_HEADERS so the header block is accumulated.
  // The header block fragment is larger than kMaxHeaderBlockAccumulationSize (256KB).
  vector<std::byte> hugeBlock(257 * 1024, std::byte{0x00});

  RawBytes buf;
  WriteFrame(buf, FrameType::Headers, ComputeHeaderFrameFlags(false, false), 1,
             static_cast<uint32_t>(hugeBlock.size()));
  buf.unchecked_append(std::span<const std::byte>(hugeBlock.data(), hugeBlock.size()));

  auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), buf.size());
  auto res = conn.processInput(span);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::EnhanceYourCalm);
}

TEST(Http2Connection, DecodedHeaderListOverLocalLimitResetsStream) {
  Http2Config config;
  config.maxHeaderListSize = 200;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  bool headersCalled = false;
  connSink.onHeadersDecodedFn = ([&](uint32_t, const SvToSvMap&, bool) { headersCalled = true; });

  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  RawBytes headerBlock;
  encoder.encode(headerBlock, ":method", "GET");
  encoder.encode(headerBlock, ":scheme", "https");
  encoder.encode(headerBlock, ":authority", "example.com");
  encoder.encode(headerBlock, ":path", "/");
  encoder.encode(headerBlock, "x-large", "012345678901234567890123456789");

  RawBytes frame;
  WriteFrame(frame, FrameType::Headers, ComputeHeaderFrameFlags(true, true), 1,
             static_cast<uint32_t>(headerBlock.size()));
  frame.unchecked_append(std::span<const std::byte>(headerBlock.data(), headerBlock.size()));

  const auto input = std::span<const std::byte>(frame.data(), frame.size());
  const auto res = conn.processInput(input);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::OutputReady);
  EXPECT_FALSE(headersCalled);
  EXPECT_EQ(conn.state(), ConnectionState::Open);

  ASSERT_TRUE(conn.hasPendingOutput());
  EXPECT_EQ(ParseFrameHeader(conn.getPendingOutput()).type(), FrameType::RstStream);
}

TEST(Http2Connection, HeadersHpackDecodingFailedIsCompressionError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Create invalid HPACK data — a dynamic table reference with index beyond what exists
  // Index 255 doesn't exist in the empty dynamic table
  std::byte invalidHpack[]{std::byte{0x7F}, std::byte{0x80}};

  RawBytes buf;
  WriteFrame(buf, FrameType::Headers, ComputeHeaderFrameFlags(false, true), 1,
             static_cast<uint32_t>(std::size(invalidHpack)));
  buf.unchecked_append(std::span<const std::byte>(invalidHpack, std::size(invalidHpack)));

  auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), buf.size());
  auto res = conn.processInput(span);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::CompressionError);
}

TEST(Http2Connection, MalformedFieldSectionResetsStreamWithoutClosingConnection) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  bool headersCalled = false;
  connSink.onHeadersDecodedFn = ([&](uint32_t, const SvToSvMap&, bool) { headersCalled = true; });

  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  RawBytes headerBlock;
  encoder.encode(headerBlock, ":method", "GET");
  encoder.encode(headerBlock, ":method", "GET");

  RawBytes frame;
  WriteFrame(frame, FrameType::Headers, ComputeHeaderFrameFlags(true, true), 1,
             static_cast<uint32_t>(headerBlock.size()));
  frame.unchecked_append(headerBlock);

  const auto res = conn.processInput(frame);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::OutputReady);
  EXPECT_EQ(conn.state(), ConnectionState::Open);
  EXPECT_FALSE(headersCalled);
  ASSERT_TRUE(conn.hasPendingOutput());

  const auto output = conn.getPendingOutput();
  const auto outputHeader = ParseFrameHeader(output);
  EXPECT_EQ(outputHeader.type(), FrameType::RstStream);
  RstStreamFrame reset;
  ASSERT_EQ(ParseRstStreamFrame(output.subspan(FrameHeader::kSize), reset), FrameParseResult::Ok);
  EXPECT_EQ(reset.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Connection, MalformedContinuationFieldSectionResetsStreamWithoutClosingConnection) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  bool headersCalled = false;
  connSink.onHeadersDecodedFn = ([&](uint32_t, const SvToSvMap&, bool) { headersCalled = true; });

  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  RawBytes headerBlock;
  encoder.encode(headerBlock, ":method", "GET");
  encoder.encode(headerBlock, ":method", "GET");
  ASSERT_GT(headerBlock.size(), 1U);

  RawBytes headersFrame;
  WriteFrame(headersFrame, FrameType::Headers, ComputeHeaderFrameFlags(true, false), 1, 1U);
  headersFrame.unchecked_append(std::span<const std::byte>(headerBlock.data(), 1U));
  EXPECT_EQ(conn.processInput(headersFrame).action, Http2Connection::ProcessResult::Action::Continue);

  RawBytes continuationFrame;
  WriteContinuationFrame(continuationFrame, 1,
                         std::span<const std::byte>(headerBlock.data() + 1U, headerBlock.size() - 1U));
  const auto res = conn.processInput(continuationFrame);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::OutputReady);
  EXPECT_EQ(conn.state(), ConnectionState::Open);
  EXPECT_FALSE(headersCalled);
  ASSERT_TRUE(conn.hasPendingOutput());

  const auto output = conn.getPendingOutput();
  const auto outputHeader = ParseFrameHeader(output);
  EXPECT_EQ(outputHeader.type(), FrameType::RstStream);
  RstStreamFrame reset;
  ASSERT_EQ(ParseRstStreamFrame(output.subspan(FrameHeader::kSize), reset), FrameParseResult::Ok);
  EXPECT_EQ(reset.errorCode, ErrorCode::ProtocolError);
}

// A field block rejected after its END_STREAM closed the stream (a response head to a complete request, or trailers
// after a complete response), malformed or above maxHeaderListSize, in a HEADERS frame or in CONTINUATION frames: no
// RST_STREAM can be sent on the closed stream (RFC 9113 §5.1), but the sink is told that the stream was reset, once.
// The connection stays open.
TEST(Http2Connection, RejectedFieldBlockEndingTheStreamResetsItWithoutAFrame) {
  Http2Config config;
  config.maxHeaderListSize = 200;
  RawChars request;
  request.append(MakeHttp1HeaderLine(":method", "GET"));
  request.append(MakeHttp1HeaderLine(":scheme", "https"));
  request.append(MakeHttp1HeaderLine(":authority", "example.com"));
  request.append(MakeHttp1HeaderLine(":path", "/"));
  const std::string largeValue(config.maxHeaderListSize, 'v');

  struct Case {
    std::string_view name;
    std::string_view value;
    bool inTrailers;
    bool continuation;
    ErrorCode errorCode;
  };
  for (const Case& testCase : {
           Case{"X-Upper", "v", false, false, ErrorCode::ProtocolError},
           Case{"X-Upper", "v", false, true, ErrorCode::ProtocolError},
           Case{"x-large", largeValue, false, false, ErrorCode::EnhanceYourCalm},
           Case{"X-Upper", "v", true, false, ErrorCode::ProtocolError},
           Case{"x-large", largeValue, true, true, ErrorCode::EnhanceYourCalm},
       }) {
    Http2Connection client(config, false);
    RecordingEventSink clientSink(client);
    AdvanceClientToOpen(client);
    int headerBlocks = 0;
    vector<ErrorCode> resets;
    vector<uint32_t> closedStreams;
    clientSink.lastResetByPeer = true;
    clientSink.onHeadersDecodedFn = [&](uint32_t, const SvToSvMap&, bool) { ++headerBlocks; };
    clientSink.onStreamResetFn = [&](uint32_t streamId, ErrorCode errorCode) {
      EXPECT_EQ(streamId, 1U);
      resets.push_back(errorCode);
    };
    clientSink.onStreamClosedFn = [&](uint32_t streamId) { closedStreams.push_back(streamId); };

    ASSERT_EQ(client.sendHeaders(1, http::StatusCode{}, HeadersView(request), true), ErrorCode::NoError);
    (void)DrainPendingOutput(client);

    HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
    static constexpr auto kLiteral = HpackEncoder::IndexingMode::WithoutIndexing;
    RawBytes block;
    encoder.encode(block, http::PseudoHeaderStatus, "200", kLiteral);
    if (testCase.inTrailers) {
      FeedConnection(client, HeadersFrame(1, block, FrameFlags::HeadersEndHeaders));
      ASSERT_EQ(headerBlocks, 1) << testCase.name;
      block.clear();
    }
    AppendLiteralField(block, testCase.name, testCase.value);

    const std::span<const std::byte> blockSpan(block.data(), block.size());
    vector<std::byte> lastFrame;
    if (testCase.continuation) {
      FeedConnection(client, HeadersFrame(1, blockSpan.first(1), FrameFlags::HeadersEndStream));
      lastFrame = LastContinuationFrame(1, blockSpan.subspan(1));
    } else {
      lastFrame = HeadersFrame(1, blockSpan, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream);
    }
    const auto res = client.processInput(lastFrame);

    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Continue) << testCase.name;  // no frame to send
    EXPECT_EQ(res.bytesConsumed, lastFrame.size()) << testCase.name;
    EXPECT_TRUE(client.isOpen()) << testCase.name;
    EXPECT_FALSE(client.hasPendingOutput()) << testCase.name;
    EXPECT_EQ(headerBlocks, testCase.inTrailers ? 1 : 0) << testCase.name;
    EXPECT_EQ(resets, vector<ErrorCode>{testCase.errorCode}) << testCase.name;
    EXPECT_FALSE(clientSink.lastResetByPeer) << testCase.name;  // rejected by this endpoint
    EXPECT_EQ(closedStreams, vector<uint32_t>{1U}) << testCase.name;
    EXPECT_EQ(client.activeStreamCount(), 0U) << testCase.name;
    ASSERT_NE(client.getStream(1), nullptr) << testCase.name;
    EXPECT_EQ(client.getStream(1)->errorCode(), testCase.errorCode) << testCase.name;
  }
}

// ============================
// PRIORITY frame error path coverage
// ============================

TEST(Http2Connection, PriorityFrameOnStreamZeroIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  RawBytes buf;
  WritePriorityFrame(buf, 0, 1, 16, false);

  // Rewrite stream ID to 0 in the serialized frame
  auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), buf.size());
  auto res = conn.processInput(span);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

TEST(Http2Connection, PriorityFrameInvalidSizeIsFrameSizeError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // PRIORITY frame must be exactly 5 bytes. Send 3 bytes.
  std::byte payload[]{std::byte{0x00}, std::byte{0x00}, std::byte{0x01}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::Priority, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

TEST(Http2Connection, PriorityFrameSelfDependencyIsStreamError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Create a stream first
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Send PRIORITY where stream depends on itself
  RawBytes buf;
  WritePriorityFrame(buf, 1, 1, 16, false);

  auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), buf.size());
  auto res = conn.processInput(span);
  // Stream error produces RST_STREAM in output
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  ASSERT_TRUE(conn.hasPendingOutput());
  const auto out = conn.getPendingOutput();
  ASSERT_GE(out.size(), FrameHeader::kSize);
  const auto outHeader = ParseFrameHeader(out);
  EXPECT_EQ(outHeader.type(), FrameType::RstStream);
}

// A RST_STREAM is forbidden on an idle stream (RFC 9113 §6.4), and PRIORITY does not open it (§6.3): the stream error
// asked by RFC 7540 §5.3.1 can only be raised to a connection error there (§5.4.1).
TEST(Http2Connection, PriorityFrameSelfDependencyOnIdleStreamIsConnectionError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  RawBytes frame;
  WritePriorityFrame(frame, 1, 1, 16, false);
  const auto res = conn.processInput(frame);

  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(res.errorMsg, ErrorMsg::StreamDependsOnItself);
  const auto output = DrainPendingOutput(conn);
  ASSERT_GE(output.size(), FrameHeader::kSize);
  EXPECT_EQ(ParseFrameHeader(output).type(), FrameType::GoAway);
}

// Nothing to reset on a closed stream, or on one skipped by the client, implicitly closed (RFC 9113 §5.1.1).
TEST(Http2Connection, PriorityFrameSelfDependencyOnClosedStreamIsIgnored) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 3);
  RawBytes peerReset;
  WriteRstStreamFrame(peerReset, 3, ErrorCode::Cancel);
  FeedConnection(conn, peerReset);
  uint32_t nbResets = 0;
  connSink.onStreamResetFn = [&](uint32_t, ErrorCode) { ++nbResets; };

  for (const uint32_t streamId : {1U, 3U}) {
    RawBytes frame;
    WritePriorityFrame(frame, streamId, streamId, 16, false);
    FeedConnection(conn, frame);
    EXPECT_EQ(conn.state(), ConnectionState::Open);
    EXPECT_FALSE(conn.hasPendingOutput());
  }
  EXPECT_EQ(nbResets, 0U);
}

TEST(Http2Connection, PriorityFrameFloodOnIdleStreamsIsEnhanceYourCalm) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Send > 10000 PRIORITY frames on non-existent (idle) streams
  for (uint32_t idx = 0; idx <= 10000; ++idx) {
    if (conn.hasPendingOutput()) {
      conn.onOutputWritten(conn.getPendingOutput().size());
    }
    const uint32_t fakeStreamId = 1U + (idx * 2U);
    RawBytes buf;
    WritePriorityFrame(buf, fakeStreamId, 0, 16, false);

    auto span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(buf.data()), buf.size());
    auto res = conn.processInput(span);
    if (idx < 10000) {
      ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error) << "Failed at idx=" << idx;
    } else {
      EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
      EXPECT_EQ(res.errorCode, ErrorCode::EnhanceYourCalm);
    }
  }
}

// The cap counts the PRIORITY frames on non-existent streams since the last stream the client opened, on both
// endpoints: a long-lived connection whose peer now and then reprioritizes forgotten streams never reaches it (a pooled
// connection of a client for instance), only a flood between two requests does.
TEST(Http2Connection, PriorityFramesOnUnknownStreamsAreCountedSinceTheLastOpenedStream) {
  static constexpr uint32_t kMaxPriorityFrames = 10000;
  for (const bool isServer : {true, false}) {
    SCOPED_TRACE(isServer ? "server" : "client");
    Http2Config config;
    Http2Connection conn(config, isServer);
    RecordingEventSink connSink(conn);
    if (isServer) {
      AdvanceToOpenAndDrainSettingsAck(conn);
    } else {
      AdvanceClientToOpen(conn);
    }

    // PRIORITY frames on idle streams, above the ones the client opens below.
    RawBytes priorities;
    for (uint32_t idx = 0; idx < kMaxPriorityFrames; ++idx) {
      WritePriorityFrame(priorities, 1001U + (2U * idx), 0, 16, false);
    }
    for (const uint32_t streamId : {1U, 3U, 5U}) {
      FeedConnection(conn, priorities);
      ASSERT_TRUE(conn.isOpen());
      if (isServer) {
        OpenClientStream(conn, streamId);
      } else {
        ASSERT_EQ(conn.sendRequestHeaders(streamId, http::Method::GET, true, "/", "example.com", HeadersView{}, true),
                  ErrorCode::NoError);
        (void)DrainPendingOutput(conn);
      }
    }
    FeedConnection(conn, priorities);
    ASSERT_TRUE(conn.isOpen());

    RawBytes oneMore;
    WritePriorityFrame(oneMore, 999, 0, 16, false);
    const auto res = conn.processInput(oneMore);
    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
    EXPECT_EQ(res.errorCode, ErrorCode::EnhanceYourCalm);
  }
}

// ============================
// PRIORITY tree depth limiting
// ============================

// Http2Config::enablePriority only controls the bookkeeping of the priorities: their frames are still validated.
TEST(Http2Connection, DisabledPriorityIsValidatedButNotRecorded) {
  Http2Config config;
  config.enablePriority = false;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  const auto expectDefaultPriority = [&conn] {
    const Http2Stream* pStream = conn.getStream(1);
    ASSERT_NE(pStream, nullptr);
    EXPECT_EQ(pStream->streamDependency(), 0U);
    EXPECT_EQ(pStream->weight(), 16U);
    EXPECT_FALSE(pStream->isExclusive());
  };

  RawBytes headers;
  WriteHeadersFrameWithPriority(headers, 1, kStaticGetRequest, 0, 55, true, false, true);
  FeedConnection(conn, std::span<const std::byte>(headers.data(), headers.size()));
  expectDefaultPriority();

  RawBytes priority;
  WritePriorityFrame(priority, 1, 3, 55, true);
  FeedConnection(conn, std::span<const std::byte>(priority.data(), priority.size()));
  expectDefaultPriority();

  RawBytes selfDependency;
  WritePriorityFrame(selfDependency, 1, 1, 16, false);
  (void)conn.processInput(std::span<const std::byte>(selfDependency.data(), selfDependency.size()));
  const auto output = DrainPendingOutput(conn);
  EXPECT_EQ(ParseSingleFrame(output).header.type(), FrameType::RstStream);
}

TEST(Http2Connection, PriorityChainWithinDepthLimitIsNotClamped) {
  Http2Config config;
  config.maxPriorityTreeDepth = 3;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  for (uint32_t streamId : {1U, 3U, 5U, 7U}) {
    ASSERT_EQ(conn.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  }
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  const auto sendPriority = [&](uint32_t streamId, uint32_t dependency) {
    RawBytes buf;
    WritePriorityFrame(buf, streamId, dependency, 16, false);
    auto span = std::span<const std::byte>(buf.data(), buf.size());
    ASSERT_NE(conn.processInput(span).action, Http2Connection::ProcessResult::Action::Error);
  };

  // Chain 3->1, 5->3, 7->5. Ancestor walk from 7 hits exactly the configured
  // limit (3), so nothing should be clamped.
  sendPriority(3, 1);
  sendPriority(5, 3);
  sendPriority(7, 5);

  EXPECT_EQ(conn.getStream(7)->streamDependency(), 5U);
  EXPECT_EQ(conn.getStream(5)->streamDependency(), 3U);
  EXPECT_EQ(conn.getStream(3)->streamDependency(), 1U);
}

TEST(Http2Connection, PriorityChainExceedingDepthLimitIsClampedToRoot) {
  Http2Config config;
  config.maxPriorityTreeDepth = 3;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  for (uint32_t streamId : {1U, 3U, 5U, 7U, 9U}) {
    ASSERT_EQ(conn.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  }
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  const auto sendPriority = [&](uint32_t streamId, uint32_t dependency) {
    RawBytes buf;
    WritePriorityFrame(buf, streamId, dependency, 16, false);
    auto span = std::span<const std::byte>(buf.data(), buf.size());
    ASSERT_NE(conn.processInput(span).action, Http2Connection::ProcessResult::Action::Error);
  };

  sendPriority(3, 1);
  sendPriority(5, 3);
  sendPriority(7, 5);

  // One link further: 9 -> 7 would put stream 9 at depth 4, past the limit of 3.
  // It should be silently clamped to the root, not rejected.
  sendPriority(9, 7);

  EXPECT_EQ(conn.getStream(9)->streamDependency(), 0U);
  EXPECT_TRUE(conn.isOpen());  // policy clamp, not a connection error
}

TEST(Http2Connection, PriorityViaHeadersFrameExceedingDepthLimitIsClampedToRoot) {
  Http2Config config;
  config.maxPriorityTreeDepth = 1;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Both ancestor streams must actually exist as real (HEADERS-created) streams.
  // PRIORITY frames targeting a non-existent stream ID are accepted but discarded
  // (see the idle-stream branch in handlePriorityFrame) -- they persist no
  // dependency state for the ancestor walk to traverse.
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  ASSERT_EQ(conn.sendHeaders(3, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  RawBytes buf;
  WritePriorityFrame(buf, 3, 1, 16, false);
  {
    auto span = std::span<const std::byte>(buf.data(), buf.size());
    ASSERT_NE(conn.processInput(span).action, Http2Connection::ProcessResult::Action::Error);
  }
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }
  ASSERT_EQ(conn.getStream(3)->streamDependency(), 1U);

  // A new stream created via HEADERS carrying a priority block, depending on
  // stream 3, would sit two ancestors deep (5 -> 3 -> 1) -- one past the
  // configured limit of 1.
  RawBytes hb;
  std::byte fragment[]{std::byte{0x82}};
  WriteHeadersFrameWithPriority(hb, 5, fragment, 3, 16, false, false, true);
  auto span = std::span<const std::byte>(hb.data(), hb.size());
  EXPECT_NE(conn.processInput(span).action, Http2Connection::ProcessResult::Action::Error);

  EXPECT_EQ(conn.getStream(5)->streamDependency(), 0U);
}

// A stream made to depend on one of its descendants: that descendant is first moved to the former parent of the stream,
// keeping its weight (RFC 7540 §5.3.3). Recorded as is, the dependency would make a cycle, which the walk of every
// later dependency on it would go round up to maxPriorityTreeDepth.
TEST(Http2Connection, PriorityDependencyOnADescendantMovesItToTheFormerParent) {
  Http2Connection conn(Http2Config(), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  for (const uint32_t streamId : {1U, 3U, 5U, 7U}) {
    OpenClientStream(conn, streamId);
  }

  // 5 -> 3 -> 1 -> 7 -> root.
  RawBytes priorities;
  WritePriorityFrame(priorities, 1, 7, 15, false);
  WritePriorityFrame(priorities, 3, 1, 15, false);
  WritePriorityFrame(priorities, 5, 3, 99, false);
  FeedConnection(conn, priorities);
  ASSERT_EQ(conn.getStream(5)->streamDependency(), 3U);

  // 1 -> 5, 5 descending from 1: 5 is first moved under 7, the former parent of 1.
  RawBytes priority;
  WritePriorityFrame(priority, 1, 5, 31, false);
  FeedConnection(conn, priority);
  ASSERT_TRUE(conn.isOpen());

  EXPECT_EQ(conn.getStream(5)->streamDependency(), 7U);
  EXPECT_EQ(conn.getStream(5)->weight(), 100U);
  EXPECT_EQ(conn.getStream(1)->streamDependency(), 5U);
  EXPECT_EQ(conn.getStream(1)->weight(), 32U);
  EXPECT_EQ(conn.getStream(3)->streamDependency(), 1U);
  EXPECT_EQ(conn.getStream(7)->streamDependency(), 0U);
}

// A dependency on a stream that the connection does not know (idle, or forgotten) is recorded: the walk up the
// dependency chain ends there.
TEST(Http2Connection, PriorityDependencyOnAnUnknownStreamIsRecorded) {
  Http2Connection conn(Http2Config(), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);
  OpenClientStream(conn, 3);

  // 3 -> 1 -> 101, an idle stream.
  RawBytes priorities;
  WritePriorityFrame(priorities, 1, 101, 15, false);
  WritePriorityFrame(priorities, 3, 1, 15, false);
  FeedConnection(conn, priorities);
  ASSERT_TRUE(conn.isOpen());

  EXPECT_EQ(conn.getStream(1)->streamDependency(), 101U);
  EXPECT_EQ(conn.getStream(3)->streamDependency(), 1U);
}

// ============================
// RST_STREAM frame error path coverage
// ============================

TEST(Http2Connection, RstStreamFrameInvalidSizeIsFrameSizeError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // RST_STREAM payload must be exactly 4 bytes. Send 3 bytes.
  std::byte payload[]{std::byte{0x00}, std::byte{0x00}, std::byte{0x01}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::RstStream, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

// ============================
// SETTINGS MAX_FRAME_SIZE upper bound coverage
// ============================

TEST(Http2Connection, SettingsMaxFrameSizeTooLargeIsProtocolError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToAwaitingSettingsAndDrainSettings(conn);

  // MAX_FRAME_SIZE must be <= 16777215. Provide 16777216 (0x01000000).
  std::byte entry[]{
      std::byte{0x00}, std::byte{0x05},                                    // SETTINGS_MAX_FRAME_SIZE
      std::byte{0x01}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},  // 16777216
  };

  const FrameHeader header(static_cast<uint32_t>(std::size(entry)), FrameType::Settings, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, entry);
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
}

// ============================
// CONTINUATION frame error path coverage
// ============================

TEST(Http2Connection, ContinuationHeaderBlockTooLargeIsEnhanceYourCalm) {
  Http2Config config;
  config.maxFrameSize = 300000;  // Allow large frames to pass frame-size check
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Send HEADERS without END_HEADERS with a small fragment
  std::byte smallFragment[]{std::byte{0x82}};
  RawBytes headersBuf;
  WriteFrame(headersBuf, FrameType::Headers, ComputeHeaderFrameFlags(false, false), 1,
             static_cast<uint32_t>(std::size(smallFragment)));
  headersBuf.unchecked_append(smallFragment);

  auto hdrSpan = std::span<const std::byte>(reinterpret_cast<const std::byte*>(headersBuf.data()), headersBuf.size());
  auto resHdr = conn.processInput(hdrSpan);
  ASSERT_NE(resHdr.action, Http2Connection::ProcessResult::Action::Error);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Send a CONTINUATION with a huge fragment that exceeds kMaxHeaderBlockAccumulationSize
  vector<std::byte> hugeBlock(257 * 1024, std::byte{0x00});
  RawBytes contBuf;
  WriteContinuationFrame(contBuf, 1, std::span<const std::byte>(hugeBlock.data(), hugeBlock.size()));

  auto contSpan = std::span<const std::byte>(reinterpret_cast<const std::byte*>(contBuf.data()), contBuf.size());
  auto res = conn.processInput(contSpan);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::EnhanceYourCalm);
}

TEST(Http2Connection, ContinuationDecodedHeaderListOverLocalLimitResetsStream) {
  Http2Config config;
  config.maxHeaderListSize = 200;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  bool headersCalled = false;
  connSink.onHeadersDecodedFn = ([&](uint32_t, const SvToSvMap&, bool) { headersCalled = true; });

  HpackEncoder encoder(config.headerTableSize, config.headerTableSize);
  RawBytes headerBlock;
  encoder.encode(headerBlock, ":method", "GET");
  encoder.encode(headerBlock, ":scheme", "https");
  encoder.encode(headerBlock, ":authority", "example.com");
  encoder.encode(headerBlock, ":path", "/");
  encoder.encode(headerBlock, "x-large", "012345678901234567890123456789");

  const std::size_t splitPos = headerBlock.size() / 2U;
  ASSERT_NE(splitPos, 0U);
  ASSERT_LT(splitPos, headerBlock.size());

  RawBytes headersFrame;
  WriteFrame(headersFrame, FrameType::Headers, ComputeHeaderFrameFlags(false, false), 1,
             static_cast<uint32_t>(splitPos));
  headersFrame.unchecked_append(std::span<const std::byte>(headerBlock.data(), splitPos));
  const auto headersInput = std::span<const std::byte>(headersFrame.data(), headersFrame.size());
  EXPECT_EQ(conn.processInput(headersInput).action, Http2Connection::ProcessResult::Action::Continue);

  RawBytes continuationFrame;
  WriteContinuationFrame(continuationFrame, 1,
                         std::span<const std::byte>(headerBlock.data() + splitPos, headerBlock.size() - splitPos));
  const auto continuationInput = std::span<const std::byte>(continuationFrame.data(), continuationFrame.size());
  EXPECT_EQ(conn.processInput(continuationInput).action, Http2Connection::ProcessResult::Action::OutputReady);
  EXPECT_FALSE(headersCalled);
  EXPECT_EQ(conn.state(), ConnectionState::Open);

  ASSERT_TRUE(conn.hasPendingOutput());
  const auto output = conn.getPendingOutput();
  const auto outputHeader = ParseFrameHeader(output);
  ASSERT_EQ(outputHeader.type(), FrameType::RstStream);
  RstStreamFrame reset;
  const auto payload = output.subspan(FrameHeader::kSize, outputHeader.length());
  ASSERT_EQ(ParseRstStreamFrame(payload, reset), FrameParseResult::Ok);
  EXPECT_EQ(reset.errorCode, ErrorCode::EnhanceYourCalm);
}

TEST(Http2Connection, ContinuationHpackDecodeFailedIsCompressionError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Send HEADERS without END_HEADERS with a small valid-looking fragment
  std::byte fragment[]{std::byte{0x82}};
  RawBytes headersBuf;
  WriteFrame(headersBuf, FrameType::Headers, ComputeHeaderFrameFlags(false, false), 1,
             static_cast<uint32_t>(std::size(fragment)));
  headersBuf.unchecked_append(fragment);

  auto hdrSpan = std::span<const std::byte>(reinterpret_cast<const std::byte*>(headersBuf.data()), headersBuf.size());
  auto resHdr = conn.processInput(hdrSpan);
  ASSERT_NE(resHdr.action, Http2Connection::ProcessResult::Action::Error);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Send CONTINUATION with END_HEADERS but invalid HPACK data.
  // The accumulated block will be [0x82] + invalid bytes.
  // 0x82 is ":method GET" indexed field. Appending invalid HPACK after it.
  std::byte invalidHpack[]{std::byte{0x7F}, std::byte{0x80}};
  RawBytes contBuf;
  WriteContinuationFrame(contBuf, 1, invalidHpack);

  auto contSpan = std::span<const std::byte>(reinterpret_cast<const std::byte*>(contBuf.data()), contBuf.size());
  auto res = conn.processInput(contSpan);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::CompressionError);
}

// ============================
// sendData error path coverage
// ============================

TEST(Http2Connection, SendDataConnectionWindowRestoresStreamWindowOnOverflow) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Create a stream
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::NoError);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Deplete connection send window (default 65535)
  vector<std::byte> big(static_cast<vector<std::byte>::size_type>(conn.connectionSendWindow()), std::byte{0x00});
  ASSERT_EQ(conn.sendData(1, big, false), ErrorCode::NoError);
  EXPECT_EQ(conn.connectionSendWindow(), 0);

  // Increase stream window to allow more data on the stream side
  Http2Stream* pStream = conn.getStream(1);
  ASSERT_NE(pStream, nullptr);
  (void)pStream->increaseSendWindow(1000);

  // Now try to send more data — stream has window but connection doesn't.
  // This should restore the stream window and return FlowControlError.
  std::byte extra[]{std::byte{0x01}};
  EXPECT_EQ(conn.sendData(1, extra, false), ErrorCode::FlowControlError);

  // The stream window should have been restored
  EXPECT_GT(pStream->sendWindow(), 0);
}

// ============================
// GoAwaySent state processInput coverage
// ============================

TEST(Http2Connection, ProcessInputInGoAwaySentState) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Initiate GOAWAY
  conn.initiateGoAway(ErrorCode::NoError, ErrorMsg::NoError);
  ASSERT_EQ(conn.state(), ConnectionState::GoAwaySent);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Send a valid frame while in GoAwaySent state — should still process frames
  constexpr std::byte pingPayload[]{
      std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8},
  };
  const FrameHeader header(static_cast<uint32_t>(std::size(pingPayload)), FrameType::Ping, FrameFlags::None, 0);

  auto bytes = SerializeFrame(header, pingPayload);
  auto res = conn.processInput(bytes);
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  // Should still have produced a PING ACK response
  EXPECT_TRUE(conn.hasPendingOutput());
}

// ============================
// sendServerPreface / sendClientPreface edge cases
// ============================

TEST(Http2Connection, SendServerPrefaceDoesNothingIfAlreadySent) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  // First call sends SETTINGS
  conn.sendServerPreface();
  EXPECT_TRUE(conn.hasPendingOutput());
  auto firstSize = conn.getPendingOutput().size();

  // Second call should be ignored
  conn.sendServerPreface();
  EXPECT_EQ(conn.getPendingOutput().size(), firstSize);
}

TEST(Http2Connection, SendServerPrefaceDoesNothingForClient) {
  Http2Config config;
  Http2Connection conn(config, false);  // client

  conn.sendServerPreface();
  EXPECT_FALSE(conn.hasPendingOutput());
}

TEST(Http2Connection, SendClientPrefaceDoesNothingIfAlreadySent) {
  Http2Config config;
  Http2Connection conn(config, false);  // client

  conn.sendClientPreface();
  EXPECT_TRUE(conn.hasPendingOutput());
  auto firstSize = conn.getPendingOutput().size();

  // Second call should be ignored
  conn.sendClientPreface();
  EXPECT_EQ(conn.getPendingOutput().size(), firstSize);
}

TEST(Http2Connection, SendClientPrefaceDoesNothingForServer) {
  Http2Config config;
  Http2Connection conn(config, true);  // server

  conn.sendClientPreface();
  EXPECT_FALSE(conn.hasPendingOutput());
}

// ============================
// Closed state coverage
// ============================

TEST(Http2Connection, ProcessInputInClosedStateReturnsClosed) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Force connection to closed state via a connection error
  std::byte payload[]{std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01}};
  const FrameHeader header(static_cast<uint32_t>(std::size(payload)), FrameType::PushPromise, FrameFlags::None, 1);

  auto bytes = SerializeFrame(header, payload);
  (void)conn.processInput(bytes);
  ASSERT_EQ(conn.state(), ConnectionState::Closed);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Now processInput should return Closed
  std::byte moreBuf[]{std::byte{0x00}};
  auto res = conn.processInput(moreBuf);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Closed);
}

// ============================
// sendHeaders error path coverage
// ============================

TEST(Http2Connection, SendHeadersOnHalfClosedLocalReturnsStreamClosed) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Send HEADERS with END_STREAM → stream 1 goes Idle → HalfClosedLocal
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Try again on the same stream → onSendHeaders on HalfClosedLocal returns StreamClosed
  EXPECT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, false), ErrorCode::StreamClosed);
}

// ============================
// DATA/HEADERS FrameSizeError paths
// ============================

TEST(Http2Connection, DataFrameWithPaddedFlagButEmptyPayloadIsFrameSizeError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // First create stream 1 with a valid HEADERS frame
  HpackEncoder encoder(4096, 4096);
  RawBytes headerBlock;
  encoder.encode(headerBlock, ":method", "GET");
  encoder.encode(headerBlock, ":path", "/");
  encoder.encode(headerBlock, ":scheme", "https");
  encoder.encode(headerBlock, ":authority", "localhost");

  RawBytes headersBuf;
  WriteFrame(headersBuf, FrameType::Headers, ComputeHeaderFrameFlags(false, true), 1,
             static_cast<uint32_t>(headerBlock.size()));
  headersBuf.unchecked_append(
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(headerBlock.data()), headerBlock.size()));

  auto hdrSpan = std::span<const std::byte>(reinterpret_cast<const std::byte*>(headersBuf.data()), headersBuf.size());
  auto resHdr = conn.processInput(hdrSpan);
  ASSERT_NE(resHdr.action, Http2Connection::ProcessResult::Action::Error);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Send DATA frame with PADDED flag but ZERO-length payload → FrameSizeError from ParseDataFrame
  const FrameHeader header(0, FrameType::Data, FrameFlags::DataPadded, 1);

  auto bytes = SerializeFrame(header, std::span<const std::byte>{});
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

TEST(Http2Connection, HeadersFrameWithPaddedFlagButEmptyPayloadIsFrameSizeError) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Send HEADERS frame with PADDED flag but zero-length payload → FrameSizeError from ParseHeadersFrame
  const FrameHeader header(0, FrameType::Headers, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersPadded, 1);

  auto bytes = SerializeFrame(header, std::span<const std::byte>{});
  auto res = conn.processInput(bytes);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::FrameSizeError);
}

// ============================
// CONTINUATION completion: endStream close
// ============================

TEST(Http2Connection, ContinuationCompletionWithEndStreamClosesStream) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  // Step 1: Client sends HEADERS on stream 1 with END_HEADERS (no END_STREAM) → Open
  HpackEncoder encoder(4096, 4096);
  RawBytes headerBlock;
  encoder.encode(headerBlock, ":method", "GET");
  encoder.encode(headerBlock, ":path", "/");
  encoder.encode(headerBlock, ":scheme", "https");
  encoder.encode(headerBlock, ":authority", "localhost");

  RawBytes hdr1Buf;
  WriteFrame(hdr1Buf, FrameType::Headers, ComputeHeaderFrameFlags(false, true), 1,
             static_cast<uint32_t>(headerBlock.size()));
  hdr1Buf.unchecked_append(
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(headerBlock.data()), headerBlock.size()));

  auto hdr1Span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(hdr1Buf.data()), hdr1Buf.size());
  auto res1 = conn.processInput(hdr1Span);
  ASSERT_NE(res1.action, Http2Connection::ProcessResult::Action::Error);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Step 2: Server sends response headers with END_STREAM → stream becomes HalfClosedLocal
  ASSERT_EQ(conn.sendHeaders(1, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Step 3: Client sends HEADERS on stream 1 with END_STREAM but WITHOUT END_HEADERS
  // → enters continuation mode. Stream is HalfClosedLocal; onRecvHeaders(true) → Closed
  HpackEncoder encoder2(4096, 4096);
  RawBytes headerBlock2;
  encoder2.encode(headerBlock2, ":method", "GET");

  RawBytes hdr2Buf;
  WriteFrame(hdr2Buf, FrameType::Headers, ComputeHeaderFrameFlags(true, false), 1,
             static_cast<uint32_t>(headerBlock2.size()));
  hdr2Buf.unchecked_append(
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(headerBlock2.data()), headerBlock2.size()));

  auto hdr2Span = std::span<const std::byte>(reinterpret_cast<const std::byte*>(hdr2Buf.data()), hdr2Buf.size());
  auto res2 = conn.processInput(hdr2Span);
  ASSERT_NE(res2.action, Http2Connection::ProcessResult::Action::Error);
  if (conn.hasPendingOutput()) {
    conn.onOutputWritten(conn.getPendingOutput().size());
  }

  // Step 4: Send CONTINUATION with END_HEADERS to complete the block
  // onRecvHeaders(endStream=true) on HalfClosedLocal → Closed → closeStream called
  HpackEncoder encoder3(4096, 4096);
  RawBytes contHeaderBlock;
  encoder3.encode(contHeaderBlock, ":path", "/");

  RawBytes contBuf;
  WriteContinuationFrame(
      contBuf, 1,
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(contHeaderBlock.data()), contHeaderBlock.size()));

  auto contSpan = std::span<const std::byte>(reinterpret_cast<const std::byte*>(contBuf.data()), contBuf.size());
  auto res = conn.processInput(contSpan);
  // Should succeed - stream transitions to Closed and gets cleaned up
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error);
  // Stream 1 should be in closed state (kept briefly for late frames)
  const auto* stream = conn.getStream(1);
  ASSERT_NE(stream, nullptr);
  EXPECT_TRUE(stream->isClosed());
}

// ============================
// RFC 9113 audit (sections 3.4, 4, 5, 6 and 7)
// ============================

constexpr std::byte kAuditFourBytes[]{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
constexpr std::byte kAuditEightBytes[]{
    std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8},
};

// A frame type that RFC 9113 does not define, as an extension would send.
constexpr FrameType kAuditUnknownFrameType = std::bit_cast<FrameType>(uint8_t{0x20});

// The frame rules of RFC 9113 whose violation is a connection error, on a server with stream 1 open: the error code
// of each, reported by a GOAWAY naming the last stream of the client.
TEST(Http2ConnectionRfc9113Audit, FramesBreakingAFrameRuleAreConnectionErrors) {
  struct RuleCase {
    std::string_view rule;
    vector<std::byte> (*makeInput)();
    ErrorCode errorCode;
    ErrorMsg errorMsg;
  };
  const RuleCase ruleCases[]{
      RuleCase{
          "6.1 DATA on stream 0",
          [] { return SerializeFrame(FrameHeader(4, FrameType::Data, FrameFlags::None, 0), kAuditFourBytes); },
          ErrorCode::ProtocolError,
          ErrorMsg::DATAFrameOnStreamZero,
      },
      RuleCase{
          "6.2 HEADERS on stream 0",
          [] { return HeadersFrame(0, kStaticGetRequest, FrameFlags::HeadersEndHeaders); },
          ErrorCode::ProtocolError,
          ErrorMsg::HEADERSFrameOnStreamZero,
      },
      RuleCase{
          "6.2 HEADERS too short for its priority fields",
          [] {
            return SerializeFrame(
                FrameHeader(4, FrameType::Headers, FrameFlags::HeadersEndHeaders | FrameFlags::HeadersPriority, 3),
                kAuditFourBytes);
          },
          ErrorCode::FrameSizeError,
          ErrorMsg::InvalidHEADERSFrame,
      },
      RuleCase{
          "6.4 RST_STREAM on stream 0",
          [] { return SerializeFrame(FrameHeader(4, FrameType::RstStream, FrameFlags::None, 0), kAuditFourBytes); },
          ErrorCode::ProtocolError,
          ErrorMsg::RST_STREAMFrameOnStreamZero,
      },
      RuleCase{
          "6.9 WINDOW_UPDATE of 0 on the connection",
          [] { return SerializeFrame(FrameHeader(4, FrameType::WindowUpdate, FrameFlags::None, 0), kAuditFourBytes); },
          ErrorCode::ProtocolError,
          ErrorMsg::ZeroWINDOW_UPDATEIncrementOnConnection,
      },
      RuleCase{
          "6.10 CONTINUATION without a field block",
          [] { return LastContinuationFrame(1, kStaticGetRequest); },
          ErrorCode::ProtocolError,
          ErrorMsg::UnexpectedCONTINUATIONFrame,
      },
      // Rejected from its frame header, before its payload is received.
      RuleCase{
          "4.2 frame above SETTINGS_MAX_FRAME_SIZE",
          [] { return SerializeFrame(FrameHeader(16385, FrameType::Data, FrameFlags::None, 1), {}); },
          ErrorCode::FrameSizeError,
          ErrorMsg::FrameExceedsMaximumSize,
      },
  };

  for (const RuleCase& ruleCase : ruleCases) {
    SCOPED_TRACE(ruleCase.rule);
    Http2Config config;
    ASSERT_EQ(config.maxFrameSize, 16384U);
    Http2Connection conn(config, true);
    RecordingEventSink connSink(conn);
    AdvanceToOpenAndDrainSettingsAck(conn);
    OpenClientStream(conn, 1);

    const auto res = conn.processInput(ruleCase.makeInput());
    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
    EXPECT_EQ(res.errorCode, ruleCase.errorCode);
    EXPECT_EQ(res.errorMsg, ruleCase.errorMsg);
    EXPECT_EQ(conn.state(), ConnectionState::Closed);

    const auto output = DrainPendingOutput(conn);
    const GoAwayFrame goAway = ParseSingleGoAway(output);
    EXPECT_EQ(goAway.errorCode, ruleCase.errorCode);
    EXPECT_EQ(goAway.lastStreamId, 1U);
  }
}

// RFC 9113 §4.3, §5.5, §6.2 and §6.10: a field block is a contiguous sequence of frames. Between a HEADERS frame
// without END_HEADERS and the last CONTINUATION frame of its stream, any other frame is a connection error
// (PROTOCOL_ERROR): of another stream or of the same one, of the connection, of an unknown type, or a CONTINUATION of
// another stream.
TEST(Http2ConnectionRfc9113Audit, OnlyContinuationOfItsStreamFollowsAnUnfinishedFieldBlock) {
  struct NextFrame {
    std::string_view name;
    vector<std::byte> (*make)();
    ErrorMsg errorMsg;
  };
  const NextFrame nextFrames[]{
      NextFrame{
          "DATA of another stream",
          [] { return SerializeFrame(FrameHeader(4, FrameType::Data, FrameFlags::None, 1), kAuditFourBytes); },
          ErrorMsg::ExpectedCONTINUATIONFrame,
      },
      NextFrame{
          "HEADERS of the same stream",
          [] { return HeadersFrame(3, kStaticGetRequest, FrameFlags::HeadersEndHeaders); },
          ErrorMsg::ExpectedCONTINUATIONFrame,
      },
      NextFrame{
          "PING",
          [] { return SerializeFrame(FrameHeader(8, FrameType::Ping, FrameFlags::None, 0), kAuditEightBytes); },
          ErrorMsg::ExpectedCONTINUATIONFrame,
      },
      NextFrame{
          "frame of an unknown type",
          [] { return SerializeFrame(FrameHeader(4, kAuditUnknownFrameType, FrameFlags::None, 0), kAuditFourBytes); },
          ErrorMsg::ExpectedCONTINUATIONFrame,
      },
      NextFrame{
          "CONTINUATION of another stream",
          [] { return LastContinuationFrame(1, {}); },
          ErrorMsg::CONTINUATIONOnWrongStream,
      },
      NextFrame{
          "CONTINUATION of stream 0",
          [] { return LastContinuationFrame(0, {}); },
          ErrorMsg::CONTINUATIONOnWrongStream,
      },
  };

  for (const NextFrame& nextFrame : nextFrames) {
    SCOPED_TRACE(nextFrame.name);
    Http2Config config;
    Http2Connection conn(config, true);
    RecordingEventSink connSink(conn);
    AdvanceToOpenAndDrainSettingsAck(conn);
    OpenClientStream(conn, 1);
    FeedConnection(conn, HeadersFrame(3, std::span<const std::byte>(kStaticGetRequest).first(1), FrameFlags::None));

    const auto res = conn.processInput(nextFrame.make());
    EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
    EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
    EXPECT_EQ(res.errorMsg, nextFrame.errorMsg);
  }
}

// RFC 9113 §4.1: the reserved bit of a stream identifier, and the flags without semantics for a frame type, are
// ignored. §6.9: so is the reserved bit of a window size increment. §6.7: a PING is answered with its payload.
TEST(Http2ConnectionRfc9113Audit, ReservedBitsAndUndefinedFlagsAreIgnored) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);

  // PING with every flag but ACK, and the reserved bit of its stream identifier.
  auto ping = SerializeFrame(FrameHeader(8, FrameType::Ping, uint8_t{0xFE}, 0), kAuditEightBytes);
  ping[5] |= std::byte{0x80};
  FeedConnection(conn, ping);
  {
    const auto output = DrainPendingOutput(conn);
    const SingleFrame pong = ParseSingleFrame(output);
    EXPECT_EQ(pong.header.type(), FrameType::Ping);
    EXPECT_EQ(pong.header.flags(), FrameFlags::PingAck);
    EXPECT_EQ(pong.header.streamId(), 0U);
    EXPECT_TRUE(std::ranges::equal(pong.payload, kAuditEightBytes));
  }

  // DATA with every flag but END_STREAM and PADDED.
  std::string received;
  bool ended = false;
  connSink.onDataFn = [&](uint32_t streamId, std::span<const std::byte> data, bool endStream) {
    EXPECT_EQ(streamId, 1U);
    received.append(reinterpret_cast<const char*>(data.data()), data.size());
    ended = ended || endStream;
  };
  static constexpr std::byte kData[]{std::byte{'d'}, std::byte{'a'}, std::byte{'t'}, std::byte{'a'}};
  FeedConnection(conn, SerializeFrame(FrameHeader(4, FrameType::Data, uint8_t{0xF6}, 1), kData));
  EXPECT_EQ(received, "data");
  EXPECT_FALSE(ended);

  // WINDOW_UPDATE with every flag, and the reserved bit of its increment (5).
  ASSERT_NE(conn.getStream(1), nullptr);
  const int32_t sendWindow = conn.getStream(1)->sendWindow();
  static constexpr std::byte kIncrement[]{std::byte{0x80}, std::byte{0}, std::byte{0}, std::byte{5}};
  FeedConnection(conn, SerializeFrame(FrameHeader(4, FrameType::WindowUpdate, uint8_t{0xFF}, 1), kIncrement));
  EXPECT_EQ(conn.getStream(1)->sendWindow(), sendWindow + 5);
  EXPECT_FALSE(conn.hasPendingOutput());

  // SETTINGS with every flag but ACK: acknowledged.
  FeedConnection(conn, SerializeFrame(FrameHeader(0, FrameType::Settings, uint8_t{0xFE}, 0), {}));
  {
    const auto output = DrainPendingOutput(conn);
    const SingleFrame ack = ParseSingleFrame(output);
    EXPECT_EQ(ack.header.type(), FrameType::Settings);
    EXPECT_EQ(ack.header.flags(), FrameFlags::SettingsAck);
    EXPECT_EQ(ack.header.length(), 0U);
  }

  // A field block in a HEADERS frame with every flag without semantics for it, then CONTINUATION frames with every flag
  // (but END_HEADERS for the first one): their END_STREAM, PADDED and PRIORITY bits mean nothing there.
  vector<uint32_t> requestStreams;
  bool requestEnded = false;
  connSink.onHeadersDecodedFn = [&](uint32_t streamId, const SvToSvMap&, bool endStream) {
    requestStreams.push_back(streamId);
    requestEnded = endStream;
  };
  const std::span<const std::byte> request(kStaticGetRequest);
  FeedConnection(conn, HeadersFrame(3, request.first(1), uint8_t{0xD2}));
  FeedConnection(conn,
                 SerializeFrame(FrameHeader(1, FrameType::Continuation, uint8_t{0xFB}, 3), request.subspan(1, 1)));
  FeedConnection(conn, SerializeFrame(FrameHeader(1, FrameType::Continuation, uint8_t{0xFF}, 3), request.subspan(2)));
  EXPECT_EQ(requestStreams, vector<uint32_t>{3});
  EXPECT_FALSE(requestEnded);
  ASSERT_NE(conn.getStream(3), nullptr);
  EXPECT_EQ(conn.getStream(3)->state(), StreamState::Open);

  // RST_STREAM with every flag: closes the stream, and is not answered (§5.4.2).
  static constexpr std::byte kCancel[]{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{8}};
  FeedConnection(conn, SerializeFrame(FrameHeader(4, FrameType::RstStream, uint8_t{0xFF}, 3), kCancel));
  ASSERT_NE(conn.getStream(3), nullptr);
  EXPECT_TRUE(conn.getStream(3)->isClosed());
  EXPECT_EQ(conn.getStream(3)->errorCode(), ErrorCode::Cancel);
  EXPECT_FALSE(conn.hasPendingOutput());
  EXPECT_TRUE(conn.isOpen());
}

// RFC 9113 §6.1 and §6.9.1: the whole payload of a DATA frame is flow-controlled, with its Pad Length and Padding.
TEST(Http2ConnectionRfc9113Audit, PaddingOfDataCountsAgainstBothWindows) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);
  std::string received;
  connSink.onDataFn = [&](uint32_t, std::span<const std::byte> data, bool) {
    received.append(reinterpret_cast<const char*>(data.data()), data.size());
  };
  const int32_t connectionWindow = conn.connectionRecvWindow();
  ASSERT_NE(conn.getStream(1), nullptr);
  const int32_t streamWindow = conn.getStream(1)->recvWindow();

  // Pad Length (100), 4 bytes of data, 100 bytes of padding.
  vector<std::byte> payload(static_cast<vector<std::byte>::size_type>(105), std::byte{0});
  payload[0] = std::byte{100};
  payload[1] = std::byte{'d'};
  payload[2] = std::byte{'a'};
  payload[3] = std::byte{'t'};
  payload[4] = std::byte{'a'};
  FeedConnection(conn, SerializeFrame(FrameHeader(105, FrameType::Data, FrameFlags::DataPadded, 1), payload));
  EXPECT_EQ(received, "data");
  EXPECT_EQ(conn.connectionRecvWindow(), connectionWindow - 105);
  EXPECT_EQ(conn.getStream(1)->recvWindow(), streamWindow - 105);
}

// RFC 9113 §7: an unknown error code triggers no special behavior. A RST_STREAM carrying one closes only its stream,
// and a GOAWAY carrying one is reported as is, like any error code other than NO_ERROR.
TEST(Http2ConnectionRfc9113Audit, UnknownErrorCodesTriggerNoSpecialBehavior) {
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange) a code that RFC 9113 does not define
  static constexpr auto kUnknownErrorCode = static_cast<ErrorCode>(0xBEEFU);
  EXPECT_EQ(ErrorCodeName(kUnknownErrorCode), "UNKNOWN_ERROR");

  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  vector<std::pair<uint32_t, ErrorCode>> resets;
  connSink.onStreamResetFn = [&resets](uint32_t streamId, ErrorCode code) { resets.emplace_back(streamId, code); };
  ErrorCode goAwayCode = ErrorCode::NoError;
  connSink.onGoAwayFn = [&goAwayCode](uint32_t, ErrorCode code, std::string_view) { goAwayCode = code; };
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);
  OpenClientStream(conn, 3);

  RawBytes reset;
  WriteRstStreamFrame(reset, 1, kUnknownErrorCode);
  FeedConnection(conn, reset);
  EXPECT_EQ(resets, (vector<std::pair<uint32_t, ErrorCode>>{{1U, kUnknownErrorCode}}));
  EXPECT_TRUE(conn.getStream(1)->isClosed());
  EXPECT_FALSE(conn.getStream(3)->isClosed());
  EXPECT_TRUE(conn.isOpen());
  EXPECT_FALSE(conn.hasPendingOutput());

  RawBytes goAway;
  WriteGoAwayFrame(goAway, 0, kUnknownErrorCode, ErrorMsg::NoError);
  const auto res = conn.processInput(goAway);
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::GoAway);
  EXPECT_EQ(res.errorCode, kUnknownErrorCode);
  EXPECT_EQ(goAwayCode, kUnknownErrorCode);
  EXPECT_EQ(conn.state(), ConnectionState::GoAwayReceived);
}

// A frame on a stream of the client, for the cases below.
struct AuditStreamFrame {
  std::string_view name;
  RawBytes (*make)(uint32_t streamId);
};

// RFC 9113 §6.8: after its GOAWAY, an endpoint can discard the frames of the streams above the last stream it named,
// which the peer opened before receiving the GOAWAY. Such a stream is not idle for the peer: once its HEADERS frame is
// ignored, its DATA, RST_STREAM (the request is cancelled) and WINDOW_UPDATE frames must not fail the connection, which
// still has to answer the streams up to the last one (here stream 1).
TEST(Http2ConnectionRfc9113Audit, FramesOfAStreamIgnoredAfterGoAwayAreNotConnectionErrors) {
  const AuditStreamFrame frames[]{
      AuditStreamFrame{
          "DATA",
          [](uint32_t streamId) {
            const auto frame =
                SerializeFrame(FrameHeader(4, FrameType::Data, FrameFlags::DataEndStream, streamId), kAuditFourBytes);
            return RawBytes(std::span<const std::byte>(frame));
          },
      },
      AuditStreamFrame{
          "RST_STREAM",
          [](uint32_t streamId) {
            RawBytes frame;
            WriteRstStreamFrame(frame, streamId, ErrorCode::Cancel);
            return frame;
          },
      },
      AuditStreamFrame{
          "WINDOW_UPDATE",
          [](uint32_t streamId) {
            RawBytes frame;
            WriteWindowUpdateFrame(frame, streamId, 100);
            return frame;
          },
      },
  };

  for (const AuditStreamFrame& frame : frames) {
    SCOPED_TRACE(frame.name);
    Http2Config config;
    Http2Connection conn(config, true);
    RecordingEventSink connSink(conn);
    AdvanceToOpenAndDrainSettingsAck(conn);
    OpenClientStream(conn, 1);
    conn.initiateGoAway(ErrorCode::NoError);
    (void)DrainPendingOutput(conn);

    // A request with a body, sent by the client before it received the GOAWAY: its HEADERS frame is ignored.
    FeedConnection(conn, StaticGetRequestFrame(3));
    ASSERT_EQ(conn.getStream(3), nullptr);

    const auto res = conn.processInput(frame.make(3));
    EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error)
        << ErrorCodeName(res.errorCode) << ": " << ConvertProcessResultErrorMsgToSv(res.errorMsg);
    EXPECT_EQ(conn.state(), ConnectionState::GoAwaySent);
    EXPECT_FALSE(conn.hasPendingOutput());
  }
}

// RFC 9113 §6.8: the DATA frames of a stream ignored after a GOAWAY MUST be counted toward the connection flow-control
// window. Their credit is given back, like for the other discarded DATA frames: the streams still served need it.
TEST(Http2ConnectionRfc9113Audit, DataOfAStreamIgnoredAfterGoAwayCountsTowardTheConnectionWindow) {
  Http2Config config;
  config.connectionWindowSize = 100000;
  config.maxFrameSize = 40000;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);
  conn.initiateGoAway(ErrorCode::NoError);
  (void)DrainPendingOutput(conn);
  FeedConnection(conn, StaticGetRequestFrame(3));

  const vector<std::byte> payload(static_cast<vector<std::byte>::size_type>(30000), std::byte{0x42});
  const auto dataFrame = SerializeFrame(FrameHeader(30000, FrameType::Data, FrameFlags::None, 3), payload);
  for (const int32_t expectedWindow : {70000, 100000}) {
    const auto res = conn.processInput(dataFrame);
    ASSERT_NE(res.action, Http2Connection::ProcessResult::Action::Error)
        << ErrorCodeName(res.errorCode) << ": " << ConvertProcessResultErrorMsgToSv(res.errorMsg);
    EXPECT_EQ(conn.connectionRecvWindow(), expectedWindow);
  }
  EXPECT_EQ(WindowUpdateIncrements(DrainPendingOutput(conn), 0), vector<uint32_t>{60000U});
}

// RFC 9113 §6.9.2: a change of SETTINGS_INITIAL_WINDOW_SIZE adjusts the flow-control windows that the receiver
// maintains, and is a connection error when one of them exceeds 2^31-1. A stream that the peer reset has no window
// anymore: the peer, which knows it is closed, may raise the setting whatever credit it had granted on it.
TEST(Http2ConnectionRfc9113Audit, InitialWindowSizeIncreaseIgnoresTheStreamsThePeerClosed) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);

  RawBytes update;
  WriteWindowUpdateFrame(update, 1, kMaxWindowSize - kDefaultInitialWindowSize);
  FeedConnection(conn, update);
  ASSERT_NE(conn.getStream(1), nullptr);
  ASSERT_EQ(conn.getStream(1)->sendWindow(), static_cast<int32_t>(kMaxWindowSize));
  RawBytes reset;
  WriteRstStreamFrame(reset, 1, ErrorCode::Cancel);
  FeedConnection(conn, reset);
  ASSERT_NE(conn.getStream(1), nullptr);
  ASSERT_TRUE(conn.getStream(1)->isClosed());
  OpenClientStream(conn, 3);

  // SETTINGS_INITIAL_WINDOW_SIZE (0x04) = 65536, one more than the default.
  static constexpr std::byte kEntry[]{
      std::byte{0}, std::byte{4}, std::byte{0}, std::byte{1}, std::byte{0}, std::byte{0},
  };
  const auto res = conn.processInput(SerializeFrame(FrameHeader(6, FrameType::Settings, FrameFlags::None, 0), kEntry));
  EXPECT_NE(res.action, Http2Connection::ProcessResult::Action::Error)
      << ErrorCodeName(res.errorCode) << ": " << ConvertProcessResultErrorMsgToSv(res.errorMsg);
  EXPECT_TRUE(conn.isOpen());
  EXPECT_EQ(conn.peerSettings().initialWindowSize, 65536U);
  ASSERT_NE(conn.getStream(3), nullptr);
  EXPECT_EQ(conn.getStream(3)->sendWindow(), 65536);
}

// RFC 9113 §3.4: an invalid connection preface is a connection error (PROTOCOL_ERROR). Bytes that cannot start the
// preface are invalid at once: here an HTTP/1.1 request, shorter than the preface, after which the client waits.
TEST(Http2ConnectionRfc9113Audit, PrefaceIsRejectedAtItsFirstInvalidByte) {
  Http2Config config;
  Http2Connection conn(config, true);
  RecordingEventSink connSink(conn);

  static constexpr std::string_view kHttp1Request = "GET / HTTP/1.1\r\n\r\n";
  ASSERT_LT(kHttp1Request.size(), kConnectionPreface.size());
  const auto res = conn.processInput(std::as_bytes(std::span<const char>(kHttp1Request)));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::ProtocolError);
  EXPECT_EQ(conn.state(), ConnectionState::Closed);
}

// ============== Bounds on abusive peers ==============
// These tests feed small frame sequences, and stop at the first connection error.

// Feeds `frames` to the server `conn`, whose output is read by the peer, and returns the error code of the connection
// error they caused (NO_ERROR if none).
[[nodiscard]] ErrorCode FeedUntilConnectionError(Http2Connection& conn, std::span<const std::byte> frames) {
  while (!frames.empty()) {
    const auto res = conn.processInput(frames);
    (void)DrainPendingOutput(conn);
    if (res.action == Http2Connection::ProcessResult::Action::Error) {
      return res.errorCode;
    }
    if (res.bytesConsumed == 0) {
      ADD_FAILURE() << "No progress feeding HTTP/2 connection";
      break;
    }
    frames = frames.subspan(res.bytesConsumed);
  }
  return ErrorCode::NoError;
}

// "Rapid Reset" (CVE-2023-44487): a client resetting each stream right after opening it never has more than one open
// stream, so maxConcurrentStreams does not bound it, and the request of each stream is served all the same. Only
// maxStreamsPerConnection (1,000,000 by default) would end such a connection: Http2Config::maxResetStreams closes it
// with ENHANCE_YOUR_CALM (RFC 9113 §10.5) long before.
TEST(Http2Connection, StreamsResetByThePeerAsSoonAsOpenedAreBounded) {
  Http2Connection conn(Http2Config(), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  static constexpr uint32_t kNbStreams = 5000;
  ErrorCode errorCode = ErrorCode::NoError;
  uint32_t nbStreamsReset = 0;
  for (; nbStreamsReset < kNbStreams && errorCode == ErrorCode::NoError; ++nbStreamsReset) {
    const uint32_t streamId = 1U + (2U * nbStreamsReset);
    RawBytes frames(StaticGetRequestFrame(streamId));
    WriteRstStreamFrame(frames, streamId, ErrorCode::Cancel);
    errorCode = FeedUntilConnectionError(conn, frames);
  }

  EXPECT_EQ(errorCode, ErrorCode::EnhanceYourCalm) << nbStreamsReset << " streams opened then reset by the peer";
  EXPECT_EQ(conn.state(), ConnectionState::Closed);
}

// "MadeYouReset" (CVE-2025-8671): the same churn without any RST_STREAM from the client, which makes the server reset
// each stream instead, here with a WINDOW_UPDATE whose increment is 0 (a stream error, RFC 9113 §6.9). The streams that
// this endpoint resets for an error of the peer count toward the same bound.
TEST(Http2Connection, StreamsResetForTheErrorsOfThePeerAreBounded) {
  Http2Connection conn(Http2Config(), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  static constexpr uint32_t kNbStreams = 5000;
  ErrorCode errorCode = ErrorCode::NoError;
  uint32_t nbStreamsReset = 0;
  for (; nbStreamsReset < kNbStreams && errorCode == ErrorCode::NoError; ++nbStreamsReset) {
    const uint32_t streamId = 1U + (2U * nbStreamsReset);
    RawBytes frames(StaticGetRequestFrame(streamId));
    WriteWindowUpdateFrame(frames, streamId, 0);
    errorCode = FeedUntilConnectionError(conn, frames);
  }

  EXPECT_EQ(errorCode, ErrorCode::EnhanceYourCalm) << nbStreamsReset << " streams reset for an error of the peer";
  EXPECT_EQ(conn.state(), ConnectionState::Closed);
}

// Opens the stream `streamId` of the client on the server `conn`, then resets it from the client, and returns the error
// code of the connection error this caused (NO_ERROR if none).
[[nodiscard]] ErrorCode OpenAndResetClientStream(Http2Connection& conn, uint32_t streamId) {
  RawBytes frames(StaticGetRequestFrame(streamId));
  WriteRstStreamFrame(frames, streamId, ErrorCode::Cancel);
  return FeedUntilConnectionError(conn, frames);
}

// Opens the stream `streamId` of the client on the server `conn` with a complete request, and answers it: the stream is
// closed by both endpoints.
void OpenAndAnswerClientStream(Http2Connection& conn, uint32_t streamId) {
  FeedConnection(conn,
                 SerializeFrame(FrameHeader(static_cast<uint32_t>(sizeof(kStaticGetRequest)), FrameType::Headers,
                                            FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream, streamId),
                                kStaticGetRequest));
  ASSERT_EQ(conn.sendHeaders(streamId, http::StatusCodeOK, HeadersView{}, true), ErrorCode::NoError);
  ASSERT_TRUE(conn.finalizeSendClosedStream(streamId));
  (void)DrainPendingOutput(conn);
}

// The bound applies when the client opens a stream: the one opened once maxResetStreams streams were reset (all of them
// here) is not processed, and the GOAWAY names the last stream that was.
TEST(Http2Connection, MaxResetStreamsClosesTheConnectionAtTheNextStreamOpened) {
  static constexpr uint32_t kMaxResetStreams = 4;
  Http2Connection conn(Http2Config().withMaxResetStreams(kMaxResetStreams), true);
  RecordingEventSink connSink(conn);
  uint32_t nbRequests = 0;
  connSink.onHeadersDecodedFn = [&nbRequests](uint32_t, const SvToSvMap&, bool) { ++nbRequests; };
  AdvanceToOpenAndDrainSettingsAck(conn);

  uint32_t streamId = 1;
  for (; streamId < 2U * kMaxResetStreams; streamId += 2U) {
    ASSERT_EQ(OpenAndResetClientStream(conn, streamId), ErrorCode::NoError) << "stream " << streamId;
  }
  EXPECT_EQ(nbRequests, kMaxResetStreams);

  const auto res = conn.processInput(StaticGetRequestFrame(streamId));
  EXPECT_EQ(res.action, Http2Connection::ProcessResult::Action::Error);
  EXPECT_EQ(res.errorCode, ErrorCode::EnhanceYourCalm);
  EXPECT_EQ(res.errorMsg, ErrorMsg::TooManyResetStreams);
  EXPECT_EQ(conn.state(), ConnectionState::Closed);
  EXPECT_EQ(nbRequests, kMaxResetStreams);
  EXPECT_EQ(conn.getStream(streamId), nullptr);

  const auto output = DrainPendingOutput(conn);
  const GoAwayFrame goAway = ParseSingleGoAway(output);
  EXPECT_EQ(goAway.errorCode, ErrorCode::EnhanceYourCalm);
  EXPECT_EQ(goAway.lastStreamId, streamId - 2U);
}

// The bound is a ratio: a client answered on as many streams as it resets keeps its connection, whatever its number of
// resets. The connection closes once its resets are more than half of its streams.
TEST(Http2Connection, MaxResetStreamsOnlyClosesConnectionsResettingMostOfTheirStreams) {
  static constexpr uint32_t kMaxResetStreams = 4;
  static constexpr uint32_t kNbPairs = 100;
  Http2Connection conn(Http2Config().withMaxResetStreams(kMaxResetStreams), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  uint32_t streamId = 1;
  for (uint32_t pairIdx = 0; pairIdx < kNbPairs; ++pairIdx, streamId += 4U) {
    OpenAndAnswerClientStream(conn, streamId);
    ASSERT_EQ(OpenAndResetClientStream(conn, streamId + 2U), ErrorCode::NoError) << "pair " << pairIdx;
  }
  EXPECT_TRUE(conn.isOpen());

  // 101 streams reset out of 201.
  ASSERT_EQ(OpenAndResetClientStream(conn, streamId), ErrorCode::NoError);
  EXPECT_EQ(FeedUntilConnectionError(conn, StaticGetRequestFrame(streamId + 2U)), ErrorCode::EnhanceYourCalm);
}

// The resets of the server for an error of the client count, whatever sends them: the connection itself, or the handler
// of the requests (a stream refused, a malformed request, a response exceeding its pending bytes).
TEST(Http2Connection, MaxResetStreamsCountsTheResetsOfTheServerForAnErrorOfTheClient) {
  for (const ErrorCode errorCode :
       {ErrorCode::ProtocolError, ErrorCode::RefusedStream, ErrorCode::EnhanceYourCalm, ErrorCode::StreamClosed}) {
    SCOPED_TRACE(ErrorCodeName(errorCode));
    Http2Connection conn(Http2Config().withMaxResetStreams(1), true);
    RecordingEventSink connSink(conn);
    AdvanceToOpenAndDrainSettingsAck(conn);
    OpenClientStream(conn, 1);
    conn.sendRstStream(1, errorCode);
    (void)DrainPendingOutput(conn);
    EXPECT_EQ(FeedUntilConnectionError(conn, StaticGetRequestFrame(3)), ErrorCode::EnhanceYourCalm);
  }
}

// Not counted: the resets of the server that the client did not cause (the NO_ERROR reset ending a request answered
// before its end, a failure of the server or of a CONNECT target), and the reset by the client of a stream already
// answered. Counted, any of them would close these connections at their second stream.
TEST(Http2Connection, MaxResetStreamsIgnoresTheResetsTheClientDidNotCause) {
  static constexpr uint32_t kNbStreams = 8;
  for (const ErrorCode errorCode : {ErrorCode::NoError, ErrorCode::InternalError, ErrorCode::ConnectError}) {
    SCOPED_TRACE(ErrorCodeName(errorCode));
    Http2Connection conn(Http2Config().withMaxResetStreams(1), true);
    RecordingEventSink connSink(conn);
    AdvanceToOpenAndDrainSettingsAck(conn);
    for (uint32_t idx = 0; idx < kNbStreams; ++idx) {
      const uint32_t streamId = 1U + (2U * idx);
      OpenClientStream(conn, streamId);
      ASSERT_TRUE(conn.isOpen()) << "stream " << streamId;
      conn.sendRstStream(streamId, errorCode);
      (void)DrainPendingOutput(conn);
    }
    EXPECT_TRUE(conn.isOpen());
  }

  SCOPED_TRACE("reset by the client once answered");
  Http2Connection conn(Http2Config().withMaxResetStreams(1), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  for (uint32_t idx = 0; idx < kNbStreams; ++idx) {
    const uint32_t streamId = 1U + (2U * idx);
    OpenAndAnswerClientStream(conn, streamId);
    RawBytes reset;
    WriteRstStreamFrame(reset, streamId, ErrorCode::Cancel);
    ASSERT_EQ(FeedUntilConnectionError(conn, reset), ErrorCode::NoError) << "stream " << streamId;
  }
  EXPECT_TRUE(conn.isOpen());
}

// A stream reset by the server, then by the client, which sent its RST_STREAM before receiving the one of the server,
// counts once: counted twice, the third stream would close the connection.
TEST(Http2Connection, MaxResetStreamsCountsAStreamResetByBothEndpointsOnce) {
  static constexpr uint32_t kMaxResetStreams = 4;
  Http2Connection conn(Http2Config().withMaxResetStreams(kMaxResetStreams), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  uint32_t streamId = 1;
  for (; streamId < 2U * kMaxResetStreams; streamId += 2U) {
    RawBytes frames(StaticGetRequestFrame(streamId));
    WriteWindowUpdateFrame(frames, streamId, 0);  // reset by the server with PROTOCOL_ERROR
    WriteRstStreamFrame(frames, streamId, ErrorCode::Cancel);
    ASSERT_EQ(FeedUntilConnectionError(conn, frames), ErrorCode::NoError) << "stream " << streamId;
  }
  EXPECT_EQ(FeedUntilConnectionError(conn, StaticGetRequestFrame(streamId)), ErrorCode::EnhanceYourCalm);
}

TEST(Http2Connection, MaxResetStreamsAtTheMaximumValueDisablesTheBound) {
  static constexpr uint32_t kNbStreams = 2000;  // twice the default bound
  Http2Connection conn(Http2Config().withMaxResetStreams(std::numeric_limits<uint32_t>::max()), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);

  for (uint32_t idx = 0; idx < kNbStreams; ++idx) {
    ASSERT_EQ(OpenAndResetClientStream(conn, 1U + (2U * idx)), ErrorCode::NoError) << "stream " << 1U + (2U * idx);
  }
  EXPECT_TRUE(conn.isOpen());
}

// A client opens its streams itself: the resets of its streams, by itself or by its server, are no churn of a peer.
TEST(Http2Connection, MaxResetStreamsDoesNotApplyToClients) {
  static constexpr uint32_t kNbStreams = 8;
  Http2Connection client(Http2Config().withMaxResetStreams(1), false);
  RecordingEventSink clientSink(client);
  AdvanceClientToOpen(client);
  RawChars request;
  request.append(MakeHttp1HeaderLine(":method", "GET"));
  request.append(MakeHttp1HeaderLine(":path", "/"));

  for (uint32_t idx = 0; idx < kNbStreams; ++idx) {
    const uint32_t streamId = 1U + (2U * idx);
    ASSERT_EQ(client.sendHeaders(streamId, http::StatusCode{}, HeadersView(request), false), ErrorCode::NoError)
        << "stream " << streamId;
    if (idx % 2U == 0) {
      client.sendRstStream(streamId, ErrorCode::Cancel);
    } else {
      RawBytes reset;
      WriteRstStreamFrame(reset, streamId, ErrorCode::RefusedStream);
      FeedConnection(client, reset);
    }
    (void)DrainPendingOutput(client);
  }
  EXPECT_TRUE(client.isOpen());
}

// Feeds `frame` `nbFrames` times to the server `conn`, and returns the error code of the connection error it caused
// (NO_ERROR if none), and the number of frames fed until then.
struct RepeatedFrameResult {
  ErrorCode errorCode;
  uint32_t nbFrames;
};

[[nodiscard]] RepeatedFrameResult FeedRepeatedFrame(Http2Connection& conn, std::span<const std::byte> frame,
                                                    uint32_t nbFrames) {
  RepeatedFrameResult res{ErrorCode::NoError, 0};
  while (res.nbFrames < nbFrames && res.errorCode == ErrorCode::NoError) {
    res.errorCode = FeedUntilConnectionError(conn, frame);
    ++res.nbFrames;
  }
  return res;
}

// The DATA and CONTINUATION frames carrying neither bytes nor their END flag that a connection accepts in a row.
constexpr uint32_t kMaxConsecutiveEmptyFramesForTest = 16U;

// Many frames: unbounded, a connection would accept them all.
constexpr uint32_t kManyFrames = 100000U;

// "Empty Frames Flood" (CVE-2019-9518): a header block may go on with any number of CONTINUATION frames without
// payload, which never reach the limit of the accumulated header block bytes (256 KiB), and keep the stream of the
// block open as long as they come. A HEADERS frame without payload nor END flag counts as well.
TEST(Http2Connection, EmptyContinuationFramesAreBounded) {
  const auto staticGetRequestStart = SerializeFrame(
      FrameHeader(static_cast<uint32_t>(sizeof(kStaticGetRequest)), FrameType::Headers, FrameFlags::None, 1),
      kStaticGetRequest);
  const auto emptyHeaders = SerializeFrame(FrameHeader(0, FrameType::Headers, FrameFlags::None, 1), {});
  for (const bool emptyFirstFrame : {false, true}) {
    SCOPED_TRACE(emptyFirstFrame ? "empty HEADERS frame" : "HEADERS frame with a field block fragment");
    Http2Connection conn(Http2Config(), true);
    RecordingEventSink connSink(conn);
    AdvanceToOpenAndDrainSettingsAck(conn);
    FeedConnection(conn, emptyFirstFrame ? emptyHeaders : staticGetRequestStart);

    const auto emptyContinuation = SerializeFrame(FrameHeader(0, FrameType::Continuation, FrameFlags::None, 1), {});
    const RepeatedFrameResult res = FeedRepeatedFrame(conn, emptyContinuation, kManyFrames);

    EXPECT_EQ(res.errorCode, ErrorCode::EnhanceYourCalm)
        << res.nbFrames << " empty CONTINUATION frames in one header block";
    EXPECT_EQ(res.nbFrames, kMaxConsecutiveEmptyFramesForTest + (emptyFirstFrame ? 0U : 1U));
    EXPECT_EQ(conn.state(), ConnectionState::Closed);
  }
}

// So may a request body, with DATA frames carrying neither data nor END_STREAM: they consume no flow-control credit, or
// only that of their padding, which is given back.
TEST(Http2Connection, EmptyDataFramesAreBounded) {
  const std::byte padding[]{std::byte{4}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
  const auto emptyData = SerializeFrame(FrameHeader(0, FrameType::Data, FrameFlags::None, 1), {});
  const auto paddingOnlyData = SerializeFrame(
      FrameHeader(static_cast<uint32_t>(std::size(padding)), FrameType::Data, FrameFlags::DataPadded, 1), padding);
  for (const auto& frame : {emptyData, paddingOnlyData}) {
    SCOPED_TRACE(frame.size() == FrameHeader::kSize ? "empty" : "padding only");
    Http2Connection conn(Http2Config(), true);
    RecordingEventSink connSink(conn);
    AdvanceToOpenAndDrainSettingsAck(conn);
    OpenClientStream(conn, 1);

    const RepeatedFrameResult res = FeedRepeatedFrame(conn, frame, kManyFrames);

    EXPECT_EQ(res.errorCode, ErrorCode::EnhanceYourCalm) << res.nbFrames << " DATA frames without data on one stream";
    EXPECT_EQ(res.nbFrames, kMaxConsecutiveEmptyFramesForTest + 1U);
    EXPECT_EQ(conn.state(), ConnectionState::Closed);
  }
}

// The empty frames are counted in a row, across the DATA, HEADERS and CONTINUATION frames of all streams: a DATA frame
// carrying data, a HEADERS frame carrying a field block fragment, an empty DATA frame with END_STREAM or an empty
// CONTINUATION frame with END_HEADERS restarts the count, unlike the frames of other types.
TEST(Http2Connection, FramesMakingProgressRestartTheCountOfEmptyFrames) {
  Http2Connection conn(Http2Config(), true);
  RecordingEventSink connSink(conn);
  uint32_t nbStreamResets = 0;
  connSink.onStreamResetFn = [&nbStreamResets](uint32_t, ErrorCode) { ++nbStreamResets; };
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);

  const auto emptyData = SerializeFrame(FrameHeader(0, FrameType::Data, FrameFlags::None, 1), {});
  const auto feedEmptyFramesUpToTheBound = [&conn](std::span<const std::byte> frame) {
    const RepeatedFrameResult res = FeedRepeatedFrame(conn, frame, kMaxConsecutiveEmptyFramesForTest);
    ASSERT_EQ(res.errorCode, ErrorCode::NoError) << "after " << res.nbFrames << " empty frames";
  };
  const auto feedProgress = [&conn](std::span<const std::byte> frame) {
    ASSERT_EQ(FeedUntilConnectionError(conn, frame), ErrorCode::NoError);
  };

  feedEmptyFramesUpToTheBound(emptyData);
  const std::byte oneByte[]{std::byte{'a'}};
  feedProgress(SerializeFrame(FrameHeader(1, FrameType::Data, FrameFlags::None, 1), oneByte));

  feedEmptyFramesUpToTheBound(emptyData);
  feedProgress(SerializeFrame(
      FrameHeader(static_cast<uint32_t>(sizeof(kStaticGetRequest)), FrameType::Headers, FrameFlags::None, 3),
      kStaticGetRequest));

  feedEmptyFramesUpToTheBound(SerializeFrame(FrameHeader(0, FrameType::Continuation, FrameFlags::None, 3), {}));
  feedProgress(SerializeFrame(FrameHeader(0, FrameType::Continuation, FrameFlags::ContinuationEndHeaders, 3), {}));
  ASSERT_NE(conn.getStream(3), nullptr);

  const auto emptyDataOnStream3 = SerializeFrame(FrameHeader(0, FrameType::Data, FrameFlags::None, 3), {});
  feedEmptyFramesUpToTheBound(emptyDataOnStream3);
  feedProgress(SerializeFrame(FrameHeader(0, FrameType::Data, FrameFlags::DataEndStream, 1), {}));

  feedEmptyFramesUpToTheBound(emptyDataOnStream3);
  const std::byte pingData[8]{};
  feedProgress(SerializeFrame(FrameHeader(8, FrameType::Ping, FrameFlags::None, 0), pingData));
  EXPECT_EQ(nbStreamResets, 0U);
  EXPECT_EQ(FeedUntilConnectionError(conn, emptyDataOnStream3), ErrorCode::EnhanceYourCalm);
}

// A HEADERS frame without field block fragment nor END flag counts as well, whatever the frames before it.
TEST(Http2Connection, EmptyHeadersFramesCountAmongTheEmptyFrames) {
  Http2Connection conn(Http2Config(), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);

  const auto emptyData = SerializeFrame(FrameHeader(0, FrameType::Data, FrameFlags::None, 1), {});
  ASSERT_EQ(FeedRepeatedFrame(conn, emptyData, kMaxConsecutiveEmptyFramesForTest).errorCode, ErrorCode::NoError);
  EXPECT_EQ(FeedUntilConnectionError(conn, SerializeFrame(FrameHeader(0, FrameType::Headers, FrameFlags::None, 3), {})),
            ErrorCode::EnhanceYourCalm);
}

// Two streams depending on each other (RFC 7540 §5.3.3 moves the first one to the former parent of the second instead)
// would make a cycle that the depth check of every later dependency on them walks up to maxPriorityTreeDepth.
TEST(Http2Connection, PriorityDependencyCycleIsNotRecorded) {
  Http2Connection conn(Http2Config(), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);
  OpenClientStream(conn, 3);

  RawBytes priorities;
  WritePriorityFrame(priorities, 1, 3, 16, false);
  WritePriorityFrame(priorities, 3, 1, 16, false);
  FeedConnection(conn, priorities);
  ASSERT_TRUE(conn.isOpen());

  // The root (stream 0) is reached from stream 3 through stream 1.
  EXPECT_EQ(conn.getStream(3)->streamDependency(), 1U);
  EXPECT_EQ(conn.getStream(1)->streamDependency(), 0U);
}

// The limit of PRIORITY frames only counted the ones on streams that the connection does not know, whereas the ones on
// its open streams cost more: each walks the dependency chain of its stream. All of them count now.
TEST(Http2Connection, PriorityFramesOnOpenStreamsAreBounded) {
  static constexpr uint32_t kMaxPriorityFrames = 10000;
  Http2Connection conn(Http2Config(), true);
  RecordingEventSink connSink(conn);
  AdvanceToOpenAndDrainSettingsAck(conn);
  OpenClientStream(conn, 1);
  OpenClientStream(conn, 3);

  RawBytes priority;
  WritePriorityFrame(priority, 1, 3, 16, false);
  const RepeatedFrameResult res = FeedRepeatedFrame(conn, priority, kManyFrames);

  EXPECT_EQ(res.errorCode, ErrorCode::EnhanceYourCalm) << res.nbFrames << " PRIORITY frames on an open stream";
  EXPECT_EQ(res.nbFrames, kMaxPriorityFrames + 1U);
  EXPECT_EQ(conn.state(), ConnectionState::Closed);
}

}  // namespace
}  // namespace aeronet::http2
