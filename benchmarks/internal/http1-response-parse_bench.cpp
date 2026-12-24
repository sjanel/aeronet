// Micro-benchmark for the HTTP/1.1 client Http1ResponseParser body ownership paths.
//
// On completion, the parser transfers a suitably-sized identity receive or chunked reassembly allocation into
// HttpResponse and installs an equal-capacity empty replacement. These benchmarks cover that steady-state rotation:
// the next keep-alive exchange does not re-grow its scratch buffer, while the completed body avoids a second copy.
// BM_StreamChunkedBody covers a chunked body streamed to a ResponseBodySink instead, read after read.
#include <benchmark/benchmark.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/internal/http-response-access.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/response-body-sink.hpp"
#include "http1-response-parser.hpp"

namespace aeronet {
namespace {

constexpr std::size_t kMaxResponseBytes = 64UL * 1024UL * 1024UL;

// The response that the HTTP/1.1 engine gives to the parser.
HttpResponse MakeEngineResponse() { return internal::HttpResponseAccess::MakeUnallocated(); }

// Build a chunked HTTP/1.1 response whose body is `bodyBytes` bytes split into `chunkBytes`-sized chunks.
std::string MakeChunkedResponse(std::size_t bodyBytes, std::size_t chunkBytes) {
  std::string raw = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\n\r\n";
  for (std::size_t emitted = 0; emitted < bodyBytes;) {
    const std::size_t take = std::min(chunkBytes, bodyBytes - emitted);
    char hex[16];
    const auto [ptr, ec] = std::to_chars(hex, hex + sizeof(hex), take, 16);
    raw.append(hex, ptr);
    raw.append(http::CRLF);
    raw.append(take, 'x');
    raw.append(http::CRLF);
    emitted += take;
  }
  raw.append("0\r\n\r\n");  // last-chunk marker + trailing CRLF
  return raw;
}

std::string MakeIdentityResponse(std::size_t bodyBytes) {
  std::string raw = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: ";
  raw.append(std::to_string(bodyBytes));
  raw.append("\r\n\r\n");
  raw.append(bodyBytes, 'x');
  return raw;
}

// Build a bodyless response with repeated consumed headers, isolating status/header CRLF scanning without
// response-header storage or body assembly dominating the measurement.
std::string MakeHeadOnlyResponse(std::size_t headerCount, std::size_t valueBytes) {
  std::string raw = "HTTP/1.1 204 No Content\r\n";
  raw.reserve(raw.size() + (headerCount * (sizeof("Content-Type: \r\n") - 1U + valueBytes)) + 2U);
  for (std::size_t idx = 0; idx < headerCount; ++idx) {
    raw.append("Content-Type: ");
    raw.append(valueBytes, 'x');
    raw.append(http::CRLF);
  }
  raw.append(http::CRLF);
  return raw;
}

void BM_ChunkedTransferBody(benchmark::State& state) {
  std::string response =
      MakeChunkedResponse(static_cast<std::size_t>(state.range(0)), static_cast<std::size_t>(state.range(1)));
  RawChars bodyBuf;
  for ([[maybe_unused]] auto iter : state) {
    HttpResponse resp;
    Http1ResponseParser parser(bodyBuf);
    parser.reset(false);
    auto st = parser.parse(response, false, resp, kMaxResponseBytes);
    benchmark::DoNotOptimize(st);
    benchmark::DoNotOptimize(resp.bodyInMemory().data());
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(response.size()));
}
BENCHMARK(BM_ChunkedTransferBody)->Args({256UL * 1024UL, 1024UL})->Args({64UL * 1024UL, 16UL});

void BM_IdentityTransferBody(benchmark::State& state) {
  const std::string response = MakeIdentityResponse(static_cast<std::size_t>(state.range(0)));
  RawChars bodyBuf;
  RawChars receiveBuffer(response.size());
  for ([[maybe_unused]] auto iter : state) {
    receiveBuffer.assign(response);
    HttpResponse resp;
    Http1ResponseParser parser(bodyBuf);
    parser.reset(false);
    auto status = parser.parse(receiveBuffer, false, resp, kMaxResponseBytes);
    benchmark::DoNotOptimize(status);
    benchmark::DoNotOptimize(resp.bodyInMemory().data());
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(response.size()));
}
BENCHMARK(BM_IdentityTransferBody)->Arg(256UL * 1024UL)->Arg((1UL << 20U) + 123U);

void BM_ResponseHeadScan(benchmark::State& state) {
  std::string response =
      MakeHeadOnlyResponse(static_cast<std::size_t>(state.range(0)), static_cast<std::size_t>(state.range(1)));
  RawChars bodyBuf;
  for ([[maybe_unused]] auto iter : state) {
    HttpResponse resp;
    Http1ResponseParser parser(bodyBuf);
    parser.reset(false);
    auto st = parser.parse(response, false, resp, kMaxResponseBytes);
    benchmark::DoNotOptimize(st);
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(response.size()));
}
BENCHMARK(BM_ResponseHeadScan)->Args({32UL, 64UL});

// Parses a typical small response, received whole in the receive buffer of the client: status line with a reason, the
// usual headers, state.range(0) more ones, and a body of state.range(1) bytes. Its names come in the spelling of most
// HTTP/1.1 servers, lower-cased by the parser.
void BM_ResponseHead(benchmark::State& state) {
  static constexpr std::size_t kReadBytes = 16384;
  const auto bodyBytes = static_cast<std::size_t>(state.range(1));
  std::string response =
      "HTTP/1.1 200 OK\r\nDate: Thu, 05 Nov 2026 10:00:00 GMT\r\nServer: aeronet\r\nContent-Type: text/plain\r\n"
      "Content-Length: ";
  response.append(std::to_string(bodyBytes));
  response.append(http::CRLF);
  for (int64_t idx = 0; idx < state.range(0); ++idx) {
    response.append("X-Response-Header-").append(std::to_string(idx)).append(": some-header-value-");
    response.append(std::to_string(idx)).append(http::CRLF);
  }
  response.append(http::CRLF);
  response.append(bodyBytes, 'x');

  RawChars bodyBuf;
  RawChars receiveBuffer(kReadBytes);
  for ([[maybe_unused]] auto iter : state) {
    receiveBuffer.assign(response);
    HttpResponse resp = MakeEngineResponse();
    Http1ResponseParser parser(bodyBuf);
    parser.reset(false);
    auto status = parser.parse(receiveBuffer, false, resp, kMaxResponseBytes);
    benchmark::DoNotOptimize(status);
    benchmark::DoNotOptimize(resp.bodyInMemory().data());
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(response.size()));
}
BENCHMARK(BM_ResponseHead)->ArgsProduct({{0, 4, 16}, {13, 512, 4096, 65536}})->ArgNames({"headers", "body"});

// Connection header values of typical responses, indexed by the benchmark argument (0: no Connection header).
constexpr std::string_view kConnectionValues[]{
    "", "keep-alive", "close", "keep-alive, Upgrade", "Upgrade, foo, bar, baz, keep-alive",
};

// Parses a small bodyless response with the usual headers and a Connection header (or none), to measure the cost of
// the connection-option scan within a whole head parse.
void BM_ResponseConnectionHeader(benchmark::State& state) {
  std::string response =
      "HTTP/1.1 200 OK\r\nDate: Thu, 05 Nov 2026 10:00:00 GMT\r\nServer: aeronet\r\nContent-Type: text/plain\r\n"
      "Content-Length: 0\r\n";
  const std::string_view connection = kConnectionValues[static_cast<std::size_t>(state.range(0))];
  if (!connection.empty()) {
    response.append("Connection: ");
    response.append(connection);
    response.append(http::CRLF);
  }
  response.append(http::CRLF);
  RawChars bodyBuf;
  for ([[maybe_unused]] auto iter : state) {
    HttpResponse resp;
    Http1ResponseParser parser(bodyBuf);
    parser.reset(false);
    auto st = parser.parse(response, false, resp, kMaxResponseBytes);
    benchmark::DoNotOptimize(st);
    benchmark::DoNotOptimize(parser.keepAlive());
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(response.size()));
}
BENCHMARK(BM_ResponseConnectionHeader)->DenseRange(0, 4);

// Counts the delivered body bytes.
class CountingSink final : public ResponseBodySink {
 public:
  bool onHead([[maybe_unused]] const HttpResponse& head, [[maybe_unused]] const ResponseBodyInfo& body) override {
    return true;
  }

  bool onBody(std::string_view chunk) override {
    benchmark::DoNotOptimize(chunk.data());
    bytes += chunk.size();
    return true;
  }

  std::size_t bytes{0};
};

// Streams a chunked body of state.range(0) bytes in chunks of state.range(1) bytes like the HTTP/1.1 engine does for a
// response delivered to a ResponseBodySink: each 16 KiB read is appended to the receive buffer and parsed, the body it
// carries is delivered to the sink (a virtual call), then the consumed bytes are dropped from the buffer.
void BM_StreamChunkedBody(benchmark::State& state) {
  static constexpr std::size_t kReadBytes = 16384;
  const std::string response =
      MakeChunkedResponse(static_cast<std::size_t>(state.range(0)), static_cast<std::size_t>(state.range(1)));
  const std::string_view raw(response);
  RawChars bodyBuf;
  RawChars receive(2 * kReadBytes);
  CountingSink sink;
  ResponseBodySink* pSink = &sink;
  benchmark::DoNotOptimize(pSink);  // a sink of unknown type, as for the engine
  for ([[maybe_unused]] auto iter : state) {
    HttpResponse resp;
    Http1ResponseParser parser(bodyBuf);
    parser.reset(false, /*streamHead=*/true);
    receive.clear();
    for (std::size_t off = 0;;) {
      const std::string_view read = raw.substr(off, kReadBytes);
      off += read.size();
      receive.append(read);
      auto st = parser.parse(receive, false, resp, kMaxResponseBytes);
      if (st == Http1ResponseParser::Status::HeadComplete) {
        parser.startStreaming();
        st = parser.parse(receive, false, resp, kMaxResponseBytes);
      }
      while (st == Http1ResponseParser::Status::BodyPiece) {
        pSink->onBody(parser.streamedBody(receive));
        st = parser.parse(receive, false, resp, kMaxResponseBytes);
      }
      if (parser.streaming()) {
        parser.discardStreamed(receive);
      }
      if (st != Http1ResponseParser::Status::NeedMore) {
        break;
      }
    }
  }
  if (sink.bytes != static_cast<std::size_t>(state.iterations()) * static_cast<std::size_t>(state.range(0))) {
    state.SkipWithError("streamed body size mismatch");
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(response.size()));
}
BENCHMARK(BM_StreamChunkedBody)
    ->ArgsProduct({{1UL << 20U}, {16, 256, 1024, 16384}})
    ->ArgNames({"body", "chunk"})
    ->Unit(benchmark::kMicrosecond);

}  // namespace
}  // namespace aeronet

BENCHMARK_MAIN();
