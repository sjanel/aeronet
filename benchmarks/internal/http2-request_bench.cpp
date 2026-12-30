// HTTP/2 request handling micro-benchmarks: the server side of a stream, from its HEADERS frame to its response.
// Measures the HPACK decoding of the request head, the building of its HttpRequestView, the routing and the response
// encoding, as done for each stream of a connection. Also the maintenance of many HTTP/2 connections.
#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/connection-state.hpp"
#include "aeronet/connection.hpp"
#include "aeronet/file.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-protocol-handler.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/protocol-handler.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_WINDOWS
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

namespace aeronet::http2 {
namespace {

// Fields of a browser-like GET request: the pseudo-header fields, then the regular ones (the first N of them are sent).
constexpr http::HeaderView kPseudoHeaderFields[]{
    {":method", "GET"},
    {":scheme", "https"},
    {":authority", "bench.example.com"},
    {":path", "/api/v1/items?page=2&sort=name"},
};

constexpr http::HeaderView kRegularFields[]{
    {"user-agent", "Mozilla/5.0 (X11; Linux x86_64; rv:131.0) Gecko/20100101 Firefox/131.0"},
    {"accept", "application/json, text/plain, */*"},
    {"accept-language", "en-US,en;q=0.5"},
    {"accept-encoding", "gzip, deflate, br, zstd"},
    {"referer", "https://bench.example.com/dashboard"},
    {"cookie", "session=7f3a9c2e5b1d4f6a8e0c; theme=dark; lang=en"},
    {"sec-fetch-dest", "empty"},
    {"sec-fetch-mode", "cors"},
    {"sec-fetch-site", "same-origin"},
    {"priority", "u=4"},
    {"te", "trailers"},
    {"x-request-id", "4b2c8e1a-9f3d-4c7b-a6e5-1d0f2b3c4a5e"},
    {"x-client-version", "3.14.2"},
    {"authorization", "Bearer eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiJiZW5jaCJ9.c2lnbmF0dXJl"},
    {"cache-control", "no-cache"},
    {"pragma", "no-cache"},
    {"origin", "https://bench.example.com"},
    {"dnt", "1"},
    {"x-forwarded-for", "203.0.113.42"},
    {"x-forwarded-proto", "https"},
    {"x-correlation-id", "c0ffee00-1234-5678-9abc-def012345678"},
    {"x-tenant", "acme"},
    {"x-feature-flags", "new-ui,fast-path"},
    {"if-none-match", "W/\"5e8b-1a2b3c4d\""},
};

// The server side of an HTTP/2 connection, fed with HEADERS frames as a client would send them.
class Http2RequestBench {
 public:
  explicit Http2RequestBench(std::size_t nbRegularFields, std::size_t responseBodySize = 2)
      : Http2RequestBench(std::string(responseBodySize, 'x')) {
    _ctx.router.setDefault([body = std::string_view(_responseBody)](const HttpRequestView&) {
      return HttpResponse(http::StatusCodeOK, body);
    });
    start(nbRegularFields);
  }

  // The responses are the file 'filePath', of 'fileSize' bytes, opened for each of them.
  Http2RequestBench(const std::string& filePath, std::size_t fileSize) : Http2RequestBench(std::string(fileSize, 'x')) {
    _ctx.router.setDefault(
        [filePath](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK).file(File(filePath)); });
    start(1);
  }

  // The responses are written by a streaming handler, in 'nbWrites' writes of 'writeSize' bytes.
  struct StreamedResponse {
    std::size_t nbWrites;
    std::size_t writeSize;
  };
  explicit Http2RequestBench(StreamedResponse response)
      : Http2RequestBench(std::string(response.nbWrites * response.writeSize, 'x')) {
    _ctx.router.setDefault(
        [response, body = std::string_view(_responseBody)](const HttpRequestView&, HttpResponseWriter& writer) {
          for (std::size_t idx = 0; idx < response.nbWrites; ++idx) {
            writer.writeBody(body.substr(idx * response.writeSize, response.writeSize));
          }
        });
    start(1);
  }

  // The next requests have a body of 'bodySize' bytes (not 0), in DATA frames of at most kMaxDataFrameSize bytes.
  void setRequestBody(std::size_t bodySize) {
    for (std::size_t pos = 0; pos < bodySize; pos += kMaxDataFrameSize) {
      const std::size_t frameSize = std::min(bodySize - pos, kMaxDataFrameSize);
      _dataFramePositions.push_back(_frame.size());
      WriteFrame(_frame, FrameType::Data, pos + frameSize == bodySize ? FrameFlags::DataEndStream : FrameFlags::None, 0,
                 static_cast<uint32_t>(frameSize));
      const std::string payload(frameSize, 'b');
      _frame.append(std::as_bytes(std::span<const char>(payload)));
    }
  }

  // Send the request in a new stream and consume its response.
  void sendRequest() {
    WriteFrameHeader(_frame.data(),
                     FrameHeader(static_cast<uint32_t>(_headersFrameSize - FrameHeader::kSize), FrameType::Headers,
                                 ComputeHeaderFrameFlags(_dataFramePositions.empty(), true), _streamId));
    for (const std::size_t pos : _dataFramePositions) {
      const FrameHeader header = ParseFrameHeader({_frame.data() + pos, FrameHeader::kSize});
      WriteFrameHeader(_frame.data() + pos, FrameHeader(header.length(), header.type(), header.flags(), _streamId));
    }
    _streamId += 2;
    if (feed(_frame) < _responseBody.size()) [[unlikely]] {
      // The benchmark would go on, reporting the cost of requests that are only decoded, or refused.
      std::fputs(Format("HTTP/2 request on stream {} was not answered\n", _streamId - 2U).c_str(), stderr);
      std::abort();
    }

    // Give back the connection credit taken by the response bodies, as a client reading them does: once it is used
    // up (after 2 GiB of bodies), the responses wait for it and the next streams are refused.
    _usedConnectionCredit += _responseBody.size();
    if (_usedConnectionCredit >= kConnectionCreditStep) [[unlikely]] {
      _creditFrame.clear();
      WriteWindowUpdateFrame(_creditFrame, 0, static_cast<uint32_t>(_usedConnectionCredit));
      _usedConnectionCredit = 0;
      feed(_creditFrame);
    }
  }

 private:
  explicit Http2RequestBench(std::string responseBody)
      : _ctx(MakeConfig(), Router{}),
        _handler(_ctx, _connectionState, kInvalidHandle),
        _responseBody(std::move(responseBody)) {
    _ctx.config.validate();
  }

  void start(std::size_t nbRegularFields) {
    // Connection preface and SETTINGS exchange. The windows never limit the responses.
    RawBytes setup;
    setup.append(std::as_bytes(std::span<const char>(kConnectionPreface)));
    const SettingsEntry settings[]{{SettingsParameter::InitialWindowSize, kMaxWindowSize}};
    WriteSettingsFrame(setup, settings);
    feed(setup);
    setup.clear();
    WriteSettingsAckFrame(setup);
    // The largest connection window: the responses never wait for flow-control credit.
    WriteWindowUpdateFrame(setup, 0, kMaxWindowSize - kDefaultInitialWindowSize);
    feed(setup);

    // A client indexes the fields of its first request, and refers to them for the next ones: the first block inserts
    // them in the dynamic table, the second one, sent for each benchmarked stream, references them.
    const uint32_t tableSize = _ctx.config.http2.headerTableSize;
    HpackEncoder encoder(tableSize, tableSize);
    RawBytes firstBlock;
    RawBytes block;
    for (RawBytes* pBlock : {&firstBlock, &block}) {
      for (const http::HeaderView& field : kPseudoHeaderFields) {
        encoder.encode(*pBlock, field.name, field.value);
      }
      for (std::size_t idx = 0; idx < nbRegularFields; ++idx) {
        encoder.encode(*pBlock, kRegularFields[idx].name, kRegularFields[idx].value);
      }
    }

    setHeaderBlock(firstBlock);
    sendRequest();
    setHeaderBlock(block);
  }

  void setHeaderBlock(const RawBytes& block) {
    _headersFrameSize = FrameHeader::kSize + block.size();
    _frame = RawBytes(_headersFrameSize);
    _frame.setSize(FrameHeader::kSize);
    _frame.unchecked_append(block);
  }

  // The streams of a connection are not limited: a benchmark opens millions of them, and the requests received after
  // the GOAWAY sent at the limit (Http2Config::maxStreamsPerConnection) are not served.
  [[nodiscard]] static HttpServerConfig MakeConfig() {
    HttpServerConfig config;
    config.http2.withMaxStreamsPerConnection(std::numeric_limits<uint32_t>::max());
    return config;
  }

  // Process 'input', then write the whole output at once, as a socket taking all of it. Returns the output size.
  std::size_t feed(std::span<const std::byte> input) {
    while (!input.empty()) {
      const auto res = _handler.processInput(input);
      if (res.bytesConsumed == 0 || res.action == ProtocolProcessResult::Action::Close ||
          res.action == ProtocolProcessResult::Action::CloseImmediate) {
        std::fputs(Format("HTTP/2 connection stopped processing at stream {} (action {})\n", _streamId,
                          static_cast<int>(res.action))
                       .c_str(),
                   stderr);
        std::abort();
      }
      input = input.subspan(res.bytesConsumed);
    }
    std::size_t outputSize = 0;
    while (_handler.hasPendingOutput()) {
      _handler.getPendingOutputFragments(_fragments);
      std::size_t nbBytes = 0;
      for (const std::string_view fragment : _fragments) {
        nbBytes += fragment.size();
      }
      _handler.onOutputWritten(nbBytes);
      outputSize += nbBytes;
    }
    return outputSize;
  }

  static constexpr std::size_t kMaxDataFrameSize = 16384;

  // Connection credit granted again at once (a quarter of the largest window).
  static constexpr std::size_t kConnectionCreditStep = 1UL << 29U;

  ::aeronet::internal::ServerContext _ctx;
  ::aeronet::ConnectionState _connectionState;
  Http2ProtocolHandler _handler;
  std::string _responseBody;
  StringViewBuffer _fragments;
  // The HEADERS frame of a request, then its DATA frames.
  RawBytes _frame;
  std::size_t _headersFrameSize{0};
  vector<std::size_t> _dataFramePositions;
  RawBytes _creditFrame;
  std::size_t _usedConnectionCredit{0};
  uint32_t _streamId{1};
};

// One GET request per stream, with the given number of regular header fields.
void BM_Http2GetRequest(benchmark::State& state) {
  Http2RequestBench bench(static_cast<std::size_t>(state.range(0)));
  for ([[maybe_unused]] auto iter : state) {
    bench.sendRequest();
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Http2GetRequest)->Arg(1)->Arg(12)->Arg(24);

// One GET request per stream, answered with a body of the given size: copied beside its frame header in the output
// of the connection when small, queued with its storage otherwise (see Http2Connection::sendData()).
void BM_Http2GetResponseBody(benchmark::State& state) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  Http2RequestBench bench(1, bodySize);
  for ([[maybe_unused]] auto iter : state) {
    bench.sendRequest();
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(bodySize));
}
BENCHMARK(BM_Http2GetResponseBody)->Arg(16)->Arg(256)->Arg(1024)->Arg(4096)->Arg(16384);

// One GET request per stream, answered with a file of the given size.
void BM_Http2GetFile(benchmark::State& state) {
  const auto fileSize = static_cast<std::size_t>(state.range(0));
  const test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, std::string(fileSize, 'f'));
  Http2RequestBench bench(file.filePath().string(), fileSize);
  for ([[maybe_unused]] auto iter : state) {
    bench.sendRequest();
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(fileSize));
}
BENCHMARK(BM_Http2GetFile)->Arg(100)->Arg(1000)->Arg(16384)->Arg(262144)->Arg(1U << 20U)->Arg(16U << 20U);

// One GET request per stream, answered by a streaming handler. Arguments: its number of writes, and the size of each.
void BM_Http2StreamedResponse(benchmark::State& state) {
  const Http2RequestBench::StreamedResponse response{
      static_cast<std::size_t>(state.range(0)),
      static_cast<std::size_t>(state.range(1)),
  };
  Http2RequestBench bench(response);
  for ([[maybe_unused]] auto iter : state) {
    bench.sendRequest();
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(state.iterations() * state.range(0) * state.range(1));
}
BENCHMARK(BM_Http2StreamedResponse)->Args({4, 100})->Args({16, 4096})->Args({4, 16384})->Args({16, 65536});

// One POST request per stream, whose body has the given size, in frames of at most 16 KiB.
void BM_Http2PostBody(benchmark::State& state) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  Http2RequestBench bench(1);
  bench.setRequestBody(bodySize);
  for ([[maybe_unused]] auto iter : state) {
    bench.sendRequest();
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(bodySize));
}
BENCHMARK(BM_Http2PostBody)->Arg(100)->Arg(4096)->Arg(16384)->Arg(65536)->Arg(1U << 20U);

// Responses downloaded in parallel by a client giving as little credit to the connection as by default: they compete
// for it, each flush of the pending responses (see Http2ProtocolHandler::flushPendingSends()) sending on one or two
// streams.
class Http2ParallelDownloadsBench {
 public:
  explicit Http2ParallelDownloadsBench(std::size_t bodySize)
      : _body(bodySize, 'x'), _ctx(MakeConfig(), Router{}), _handler(_ctx, _connectionState, kInvalidHandle) {
    _ctx.config.validate();
    _ctx.router.setDefault(
        [body = std::string_view(_body)](const HttpRequestView&) { return HttpResponse().bodyStatic(body); });

    RawBytes setup;
    setup.append(std::as_bytes(std::span<const char>(kConnectionPreface)));
    // Only the credit of the connection limits the responses.
    const SettingsEntry settings[]{{SettingsParameter::InitialWindowSize, kMaxWindowSize}};
    WriteSettingsFrame(setup, settings);
    WriteSettingsAckFrame(setup);
    feed(setup);

    // Literals without indexing: the same block for each request.
    HpackEncoder encoder(0, 0);
    _block.setSize(FrameHeader::kSize);
    for (const http::HeaderView& field : kPseudoHeaderFields) {
      encoder.encode(_block, field.name, field.value);
    }
  }

  // Download 'nbStreams' responses, the client giving back the credit it consumed each time it read the output.
  void download(uint32_t nbStreams) {
    _input.clear();
    for (uint32_t idx = 0; idx < nbStreams; ++idx) {
      WriteFrameHeader(_block.data(), FrameHeader(static_cast<uint32_t>(_block.size() - FrameHeader::kSize),
                                                  FrameType::Headers, ComputeHeaderFrameFlags(true, true), _streamId));
      _input.append(_block);
      _streamId += 2;
    }
    feed(_input);
    std::size_t nbRounds = 0;
    while (_handler.hasRequestsInProgress()) {
      const int32_t window = _handler.connection().connectionSendWindow();
      if (++nbRounds > _body.size() * nbStreams || std::cmp_equal(window, kDefaultInitialWindowSize)) {
        std::fputs(Format("HTTP/2 downloads stalled before stream {}\n", _streamId).c_str(), stderr);
        std::abort();
      }
      _input.clear();
      WriteWindowUpdateFrame(_input, 0, kDefaultInitialWindowSize - static_cast<uint32_t>(window));
      feed(_input);
    }
    // The credit of the last bytes.
    const auto window = static_cast<uint32_t>(_handler.connection().connectionSendWindow());
    if (window != kDefaultInitialWindowSize) {
      _input.clear();
      WriteWindowUpdateFrame(_input, 0, kDefaultInitialWindowSize - window);
      feed(_input);
    }
  }

 private:
  [[nodiscard]] static HttpServerConfig MakeConfig() {
    HttpServerConfig config;
    config.maxOutboundBufferBytes = 64U << 20U;
    config.http2.withMaxStreamsPerConnection(std::numeric_limits<uint32_t>::max());
    return config;
  }

  void feed(std::span<const std::byte> input) {
    while (!input.empty()) {
      const std::size_t bytesConsumed = _handler.processInput(input).bytesConsumed;
      if (bytesConsumed == 0) {
        std::fputs(Format("HTTP/2 connection stopped processing at stream {}\n", _streamId).c_str(), stderr);
        std::abort();
      }
      input = input.subspan(bytesConsumed);
    }
    while (_handler.hasPendingOutput()) {
      _handler.onOutputWritten(_handler.pendingOutputSize());
    }
  }

  std::string _body;
  ::aeronet::internal::ServerContext _ctx;
  ::aeronet::ConnectionState _connectionState;
  Http2ProtocolHandler _handler;
  RawBytes _block{256};
  RawBytes _input;
  uint32_t _streamId{1};
};

// Arguments: number of responses downloaded in parallel, and size of each.
void BM_Http2ParallelDownloads(benchmark::State& state) {
  const auto nbStreams = static_cast<uint32_t>(state.range(0));
  const auto bodySize = static_cast<std::size_t>(state.range(1));
  Http2ParallelDownloadsBench bench(bodySize);
  for ([[maybe_unused]] auto iter : state) {
    bench.download(nbStreams);
  }
  state.SetItemsProcessed(state.iterations() * nbStreams);
  state.SetBytesProcessed(state.iterations() * nbStreams * static_cast<int64_t>(bodySize));
}
BENCHMARK(BM_Http2ParallelDownloads)->ArgsProduct({{1, 4, 32, 100}, {100000, 400000}})->ArgNames({"streams", "body"});

// The connections of a server, each with uploads waiting for their client.
class Http2MaintenanceBench {
 public:
  Http2MaintenanceBench(uint32_t nbConnections, uint32_t nbStreams) : _ctx(MakeConfig(nbStreams), Router{}) {
    _ctx.config.validate();
    _ctx.lifecycle.enterStarting();
    _ctx.lifecycle.enterRunning();
    const RawBytes input = MakeInput(nbStreams);
    const auto start = std::chrono::steady_clock::now();
    for (uint32_t pos = 0; pos < nbConnections; ++pos) {
      // Accepted at a steady pace during a keepAliveTimeout.
      _ctx.connections.now = start + (_ctx.config.keepAliveTimeout * pos / nbConnections);
      if (!open(input)) {
        break;
      }
    }
  }

  Http2MaintenanceBench(const Http2MaintenanceBench&) = delete;
  Http2MaintenanceBench(Http2MaintenanceBench&&) = delete;
  Http2MaintenanceBench& operator=(const Http2MaintenanceBench&) = delete;
  Http2MaintenanceBench& operator=(Http2MaintenanceBench&&) = delete;

  ~Http2MaintenanceBench() { _ctx.io.closeAllConnections(); }

  // The maintenance that the event loop runs every pollInterval.
  void tick() {
    _ctx.connections.now += _ctx.config.pollInterval;
    _ctx.maintenance.sweepIdleConnections();
  }

  [[nodiscard]] std::size_t nbConnections() const { return _ctx.connections.size(); }

 private:
  // No timeout elapses.
  [[nodiscard]] static HttpServerConfig MakeConfig(uint32_t nbStreams) {
    HttpServerConfig config;
    config.http2.withMaxConcurrentStreams(nbStreams)
        .withPingInterval(std::chrono::milliseconds::max())
        .withStreamIdleTimeout(std::chrono::milliseconds::max());
    return config;
  }

  // What the client sends: its preface, then the HEADERS frames of the uploads.
  [[nodiscard]] static RawBytes MakeInput(uint32_t nbStreams) {
    RawBytes input;
    input.append(std::as_bytes(std::span<const char>(kConnectionPreface)));
    WriteSettingsFrame(input, {});
    WriteSettingsAckFrame(input);
    HpackEncoder encoder(0, 0);
    RawBytes block;
    encoder.encode(block, ":method", "POST");
    encoder.encode(block, ":scheme", "http");
    encoder.encode(block, ":authority", "bench.example.com");
    encoder.encode(block, ":path", "/upload");
    for (uint32_t pos = 0; pos < nbStreams; ++pos) {
      WriteFrame(input, FrameType::Headers, ComputeHeaderFrameFlags(false, true), (2U * pos) + 1U,
                 static_cast<uint32_t>(block.size()));
      input.append(block);
    }
    return input;
  }

  // Returns false without a descriptor for the connection.
  [[nodiscard]] bool open(std::span<const std::byte> input) {
    Connection cnx(BaseFd(::socket(AF_INET, SOCK_STREAM, 0)));
    if (!cnx) {
      return false;
    }
    const auto cnxIt = _ctx.connections.emplace(std::move(cnx));
    const NativeHandle fd = cnxIt->fd();
    ::aeronet::ConnectionState& state = _ctx.connections.connectionState(cnxIt);
    state.initializeStateNewConnection(_ctx.config, sockaddr_storage{}, _ctx.compressionState,
                                       _ctx.sharedBuffers.response);
    state.lastActivity = _ctx.connections.now;
    _ctx.maintenance.refreshKeepAliveDeadline(cnxIt);
    _ctx.dispatch.installHttp2Handler(fd, state, false);
    IProtocolHandler& handler = *state.protocolHandler;
    while (!input.empty()) {
      input = input.subspan(handler.processInput(input).bytesConsumed);
    }
    handler.onOutputWritten(handler.pendingOutputSize());
    return true;
  }

  ::aeronet::internal::ServerContext _ctx;
};

// One maintenance tick. Arguments: number of HTTP/2 connections, and of uploads waiting on each.
void BM_Http2Maintenance(benchmark::State& state) {
  const auto nbConnections = static_cast<uint32_t>(state.range(0));
  Http2MaintenanceBench bench(nbConnections, static_cast<uint32_t>(state.range(1)));
  if (bench.nbConnections() != nbConnections) {
    state.SkipWithError("unable to open the connections (limit of open descriptors?)");
    return;
  }
  for ([[maybe_unused]] auto iter : state) {
    bench.tick();
  }
  if (bench.nbConnections() != nbConnections) {
    state.SkipWithError("connections closed by the maintenance");
  }
}
BENCHMARK(BM_Http2Maintenance)
    ->Args({100, 1})
    ->Args({1000, 1})
    ->Args({10000, 1})
    ->Args({100, 100})
    ->Args({1000, 100})
    ->ArgNames({"connections", "streams"})
    ->Unit(benchmark::kMicrosecond);

}  // namespace
}  // namespace aeronet::http2

BENCHMARK_MAIN();
