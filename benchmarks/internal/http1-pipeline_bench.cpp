// Throughput of HTTP/1.1 requests pipelined on a single keep-alive connection: each iteration writes a batch of
// pipelined requests at once, then receives all their responses. The server serves many requests from each read of
// its input buffer, which exercises the consumption of the served requests from it and the batching of their responses.
//
// Throughput of the upload of a chunked request body received by many reads: each iteration writes a request whose
// chunks are each in their own write, then receives its response. The time must be linear in the size of the body, as
// the chunks received by the previous reads are not decoded again.
//
// The same pipelined requests through an async handler: one that completes right away, whose time per request must not
// depend on the size of the batch either, and one suspending on deferred work (a thread per request). With a compressed
// body received with its head, the connection of the suspended handler takes over the buffer of the decompression
// (shared by the connections), that the next compressed request grows again. Also the deferred ones on the streams of
// an HTTP/2 connection, whose responses are written together.
//
// Responses made with HttpRequestView::makeResponse() for bodies of several sizes, one at a time or pipelined: the
// buffers of the sent responses are reused.
//
// Streamed responses of several chunks of a given size, with and without a declared length.
//
// A request on each of many connections in turn: what the server touches of each one is no longer in the CPU caches.
#include <benchmark/benchmark.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/test_util.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_ENABLE_HTTP2
#include <span>

#include "aeronet/hpack.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/raw-bytes.hpp"
#endif

#ifdef AERONET_ENABLE_ZLIB
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/raw-chars.hpp"
#endif

#ifdef AERONET_WINDOWS
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

namespace aeronet {

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kGet = "GET /pipelined HTTP/1.1\r\nHost: localhost\r\nUser-Agent: bench\r\n\r\n";
constexpr std::string_view kPost =
    "POST /pipelined HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16\r\n\r\n0123456789abcdef";
constexpr std::string_view kBodyGet = "GET /body HTTP/1.1\r\nHost: localhost\r\nUser-Agent: bench\r\n\r\n";
// Its response carries a Connection header.
constexpr std::string_view kBodyGetHttp10 =
    "GET /body HTTP/1.0\r\nHost: localhost\r\nUser-Agent: bench\r\nConnection: keep-alive\r\n\r\n";
constexpr std::string_view kChunkedGet = "GET /chunked HTTP/1.1\r\nHost: localhost\r\nUser-Agent: bench\r\n\r\n";
constexpr std::string_view kFixedGet = "GET /fixed HTTP/1.1\r\nHost: localhost\r\nUser-Agent: bench\r\n\r\n";
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
constexpr std::string_view kAsyncGet = "GET /async HTTP/1.1\r\nHost: localhost\r\nUser-Agent: bench\r\n\r\n";
constexpr std::string_view kDeferredGet = "GET /deferred HTTP/1.1\r\nHost: localhost\r\nUser-Agent: bench\r\n\r\n";
#endif

class PipelineFixture : public benchmark::Fixture {
 public:
  // Argument 0: the number of pipelined requests of a batch. Argument 1: whether TCP_NODELAY is set (the default
  // configuration does not set it on plaintext HTTP/1.1 connections).
  void SetUp(const benchmark::State& state) override {
    stopFlag.store(false, std::memory_order_relaxed);
    // The single connection serves all the iterations.
    HttpServerConfig config =
        HttpServerConfig{}.withPort(0).withMaxRequestsPerConnection(std::numeric_limits<uint32_t>::max());
    if (state.range(1) != 0) {
      config.withTcpNoDelay();
    }
#ifdef AERONET_ENABLE_HTTP2
    config.http2.withMaxStreamsPerConnection(std::numeric_limits<uint32_t>::max());
#endif
    server = std::make_unique<SingleHttpServer>(std::move(config));
    server->router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });
    server->router().setPath(http::Method::GET, "/body", [this](const HttpRequestView& req) {
      return req.makeResponse(std::string_view(responseBody));
    });
    const auto writeChunks = [this](HttpResponseWriter& writer) {
      for (std::size_t chunkPos = 0; chunkPos < kNbStreamedChunks; ++chunkPos) {
        writer.writeBody(responseBody);
      }
      writer.end();
    };
    server->router().setPath(
        http::Method::GET, "/chunked",
        [writeChunks](const HttpRequestView&, HttpResponseWriter& writer) { writeChunks(writer); });
    server->router().setPath(http::Method::GET, "/fixed",
                             [this, writeChunks](const HttpRequestView&, HttpResponseWriter& writer) {
                               writer.contentLength(kNbStreamedChunks * responseBody.size());
                               writeChunks(writer);
                             });
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    server->router().setPath(http::Method::GET, "/async",
                             [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse("OK"); });
    server->router().setPath(http::Method::GET, "/deferred", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
      co_await req.deferWork([]{});
      co_return HttpResponse("OK");
    });
    server->router().setPath(http::Method::POST, "/deferred", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
      benchmark::DoNotOptimize(co_await req.bodyAwaitable());
      co_await req.deferWork([]{});
      co_return HttpResponse("OK");
    });
#endif
    loopThread =
        std::jthread([this] { server->runUntil([this] { return stopFlag.load(std::memory_order_relaxed); }); });
    client = std::make_unique<test::ClientConnection>(server->port());
    test::setRecvTimeout(client->fd(), 5s);
  }

  void TearDown(const benchmark::State& /*state*/) override {
    client.reset();
    stopFlag.store(true, std::memory_order_relaxed);
    if (loopThread.joinable()) {
      loopThread.join();
    }
    server.reset();
  }

 protected:
  static constexpr std::size_t kNbStreamedChunks = 8;

  // Receives exactly nbBytes (the responses all have the same size). Returns false on error or timeout.
  [[nodiscard]] bool recvExactly(std::size_t nbBytes) {
    while (nbBytes != 0) {
      const std::size_t maxBytes = recvBuffer.size() < nbBytes ? recvBuffer.size() : nbBytes;
#ifdef AERONET_WINDOWS
      const auto received = ::recv(client->fd(), recvBuffer.data(), static_cast<int>(maxBytes), 0);
#else
      const auto received = ::recv(client->fd(), recvBuffer.data(), maxBytes, 0);
#endif
      if (received <= 0) {
        return false;
      }
      nbBytes -= static_cast<std::size_t>(received);
    }
    return true;
  }

  void run(benchmark::State& state, std::string_view request) {
    const auto nbRequests = static_cast<std::size_t>(state.range(0));
    std::string batch;
    batch.reserve(nbRequests * request.size());
    for (std::size_t requestPos = 0; requestPos < nbRequests; ++requestPos) {
      batch.append(request);
    }
    recvBuffer.resize(std::size_t{1} << 16U);

    // The size of a response, constant (fixed width Date header): measured on a first request.
    test::sendAll(client->fd(), request);
    const std::size_t responseSize = test::recvWithTimeout(client->fd(), 2s).size();
    if (responseSize == 0) {
      state.SkipWithError("no response");
      return;
    }

    for ([[maybe_unused]] auto iter : state) {
      test::sendAll(client->fd(), batch, 5s);
      if (!recvExactly(nbRequests * responseSize)) {
        state.SkipWithError("responses not received");
        break;
      }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(nbRequests));
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(batch.size()));
  }

#ifdef AERONET_ENABLE_HTTP2
  // Argument 0: the number of requests sent at once, each on its own stream of an HTTP/2 connection.
  void runMultiplexed(benchmark::State& state, std::string_view path) {
    const auto nbRequests = static_cast<uint32_t>(state.range(0));
    http2::HpackEncoder encoder(0, 0);
    RawBytes block;
    encoder.encode(block, ":method", "GET");
    encoder.encode(block, ":scheme", "http");
    encoder.encode(block, ":authority", "localhost");
    encoder.encode(block, ":path", path);

    RawBytes output;
    output.append(std::as_bytes(std::span<const char>(http2::kConnectionPreface)));
    http2::WriteSettingsFrame(output, {});
    http2::WriteSettingsAckFrame(output);
    http2::WriteWindowUpdateFrame(output, 0, http2::kMaxWindowSize - http2::kDefaultInitialWindowSize);

    uint32_t streamId = 1;
    std::string input;
    for ([[maybe_unused]] auto iter : state) {
      for (uint32_t requestPos = 0; requestPos < nbRequests; ++requestPos, streamId += 2) {
        http2::WriteFrame(output, http2::FrameType::Headers, http2::ComputeHeaderFrameFlags(true, true), streamId,
                          static_cast<uint32_t>(block.size()));
        output.append(block);
      }
      test::sendAll(client->fd(), {reinterpret_cast<const char*>(output.data()), output.size()}, 5s);
      output.clear();
      for (uint32_t nbEnded = 0; nbEnded < nbRequests;) {
        if (test::RecvAppend(client->fd(), input, std::size_t{1} << 16U) <= 0) {
          state.SkipWithError("responses not received");
          return;
        }
        nbEnded += eraseWholeFrames(input);
      }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(nbRequests));
  }

  // Erases the frames received whole, and returns the number of DATA frames ending a response.
  static uint32_t eraseWholeFrames(std::string& input) {
    uint32_t nbEnded = 0;
    std::size_t pos = 0;
    while (input.size() - pos >= http2::FrameHeader::kSize) {
      const http2::FrameHeader header =
          http2::ParseFrameHeader(std::as_bytes(std::span<const char>(input).subspan(pos)));
      if (input.size() - pos < http2::FrameHeader::kSize + header.length()) {
        break;
      }
      pos += http2::FrameHeader::kSize + header.length();
      if (header.type() == http2::FrameType::Data && header.hasFlag(http2::FrameFlags::DataEndStream)) {
        ++nbEnded;
      }
    }
    input.erase(0, pos);
    return nbEnded;
  }
#endif

  // Argument 0: the number of requests sent at once, each on its own connection. Argument 2: the number of connections.
  void runOnEachConnection(benchmark::State& state) {
    const auto batchSize = static_cast<std::size_t>(state.range(0));
    std::vector<test::ClientConnection> clients;
    for (int64_t idx = 0; idx < state.range(2); ++idx) {
      clients.emplace_back(server->port());
      test::setRecvTimeout(clients.back().fd(), 5s);
    }
    char response[1024];
    std::size_t first = 0;
    for ([[maybe_unused]] auto iter : state) {
      for (std::size_t pos = first; pos != first + batchSize; ++pos) {
        test::sendAll(clients[pos].fd(), kGet);
      }
      for (std::size_t pos = first; pos != first + batchSize; ++pos) {
        // A small response, received whole.
        if (::recv(clients[pos].fd(), response, sizeof(response), 0) <= 0) {
          state.SkipWithError("response not received");
          return;
        }
      }
      first = (first + batchSize) % clients.size();
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(batchSize));
  }

  // Argument 0: the size of the body in KiB, sent in chunks of kUploadChunkSize bytes.
  void runChunkedUpload(benchmark::State& state) {
    static constexpr std::size_t kUploadChunkSize = std::size_t{16} << 10U;
    static constexpr std::string_view kHead =
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n";
    static constexpr std::string_view kLastChunk = "0\r\n\r\n";

    const std::size_t nbChunks = (static_cast<std::size_t>(state.range(0)) << 10U) / kUploadChunkSize;
    const std::string chunk = std::format("{:x}\r\n", kUploadChunkSize) + std::string(kUploadChunkSize, 'x') + "\r\n";
    recvBuffer.resize(std::size_t{1} << 16U);
    // A chunk is not delayed until the previous one is acknowledged.
    if (!SetTcpNoDelay(client->fd())) {
      state.SkipWithError("TCP_NODELAY failed");
      return;
    }

    // The size of a response, constant (fixed width Date header): measured on a first request.
    test::sendAll(client->fd(), kHead);
    test::sendAll(client->fd(), kLastChunk);
    const std::size_t responseSize = test::recvWithTimeout(client->fd(), 2s).size();
    if (responseSize == 0) {
      state.SkipWithError("no response");
      return;
    }

    for ([[maybe_unused]] auto iter : state) {
      test::sendAll(client->fd(), kHead, 5s);
      for (std::size_t chunkPos = 0; chunkPos < nbChunks; ++chunkPos) {
        test::sendAll(client->fd(), chunk, 5s);
      }
      test::sendAll(client->fd(), kLastChunk, 5s);
      if (!recvExactly(responseSize)) {
        state.SkipWithError("response not received");
        break;
      }
    }
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(nbChunks * kUploadChunkSize));
  }

  std::unique_ptr<SingleHttpServer> server;
  std::atomic<bool> stopFlag{false};
  std::jthread loopThread;
  std::unique_ptr<test::ClientConnection> client;
  std::string responseBody;
  std::string recvBuffer;
};

BENCHMARK_DEFINE_F(PipelineFixture, PipelinedGet)(benchmark::State& state) { run(state, kGet); }
BENCHMARK_REGISTER_F(PipelineFixture, PipelinedGet)
    ->ArgsProduct({{1, 8, 64, 512, 4096}, {0, 1}})
    ->ArgNames({"batch", "nodelay"})
    ->UseRealTime();

BENCHMARK_DEFINE_F(PipelineFixture, GetOnEachConnection)(benchmark::State& state) { runOnEachConnection(state); }
BENCHMARK_REGISTER_F(PipelineFixture, GetOnEachConnection)
    ->ArgsProduct({{64}, {1}, {64, 1024, 8192}})
    ->ArgNames({"batch", "nodelay", "connections"})
    ->UseRealTime();

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
BENCHMARK_DEFINE_F(PipelineFixture, PipelinedAsyncGet)(benchmark::State& state) { run(state, kAsyncGet); }
BENCHMARK_REGISTER_F(PipelineFixture, PipelinedAsyncGet)
    ->ArgsProduct({{1, 8, 64, 512, 4096}, {1}})
    ->ArgNames({"batch", "nodelay"})
    ->UseRealTime();

BENCHMARK_DEFINE_F(PipelineFixture, PipelinedDeferredGet)(benchmark::State& state) { run(state, kDeferredGet); }
BENCHMARK_REGISTER_F(PipelineFixture, PipelinedDeferredGet)
    ->ArgsProduct({{1, 8}, {1}})
    ->ArgNames({"batch", "nodelay"})
    ->UseRealTime();

#ifdef AERONET_ENABLE_HTTP2
BENCHMARK_DEFINE_F(PipelineFixture, MultiplexedDeferredGet)(benchmark::State& state) {
  runMultiplexed(state, "/deferred");
}
BENCHMARK_REGISTER_F(PipelineFixture, MultiplexedDeferredGet)
    ->ArgsProduct({{1, 8, 100}, {1}})
    ->ArgNames({"streams", "nodelay"})
    ->UseRealTime();
#endif
#endif

#if defined(AERONET_ENABLE_ASYNC_HANDLERS) && defined(AERONET_ENABLE_ZLIB)
BENCHMARK_DEFINE_F(PipelineFixture, DeferredGzipPost)(benchmark::State& state) {
  // Argument 2: the size of the decompressed body in KiB.
  const RawChars body =
      test::Compress(Encoding::gzip, test::MakePatternedPayload(static_cast<std::size_t>(state.range(2)) << 10U));
  std::string request =
      std::format("POST /deferred HTTP/1.1\r\nHost: localhost\r\nContent-Encoding: gzip\r\nContent-Length: {}\r\n\r\n",
                  body.size());
  request.append(std::string_view(body));
  run(state, request);
}
BENCHMARK_REGISTER_F(PipelineFixture, DeferredGzipPost)
    ->ArgsProduct({{1}, {1}, {16, 256, 1024}})
    ->ArgNames({"batch", "nodelay", "kib"})
    ->UseRealTime();
#endif

BENCHMARK_DEFINE_F(PipelineFixture, PipelinedPostWithBody)(benchmark::State& state) { run(state, kPost); }
BENCHMARK_REGISTER_F(PipelineFixture, PipelinedPostWithBody)
    ->ArgsProduct({{1, 8, 64, 512, 4096}, {1}})
    ->ArgNames({"batch", "nodelay"})
    ->UseRealTime();

// Argument 2: the size of the body of the responses. Argument 3: whether the requests are HTTP/1.0 ones.
BENCHMARK_DEFINE_F(PipelineFixture, MakeResponseBody)(benchmark::State& state) {
  responseBody.assign(static_cast<std::size_t>(state.range(2)), 'x');
  run(state, state.range(3) != 0 ? kBodyGetHttp10 : kBodyGet);
}
BENCHMARK_REGISTER_F(PipelineFixture, MakeResponseBody)
    ->ArgsProduct({{1, 16}, {1}, {16, 1024, 4096, 16384, 49152}, {0, 1}})
    ->ArgNames({"batch", "nodelay", "body", "http10"})
    ->UseRealTime();

// Argument 2: the size of the chunks.
BENCHMARK_DEFINE_F(PipelineFixture, StreamedChunks)(benchmark::State& state) {
  responseBody.assign(static_cast<std::size_t>(state.range(2)), 'x');
  run(state, state.range(3) != 0 ? kFixedGet : kChunkedGet);
}
BENCHMARK_REGISTER_F(PipelineFixture, StreamedChunks)
    ->ArgsProduct({{1}, {1}, {64, 1024, 16384, 262144}, {0, 1}})
    ->ArgNames({"batch", "nodelay", "chunk", "fixed"})
    ->UseRealTime();

// Argument 0 is the size of the body in KiB (1, 8 and 64 MiB).
BENCHMARK_DEFINE_F(PipelineFixture, ChunkedUpload)(benchmark::State& state) { runChunkedUpload(state); }
BENCHMARK_REGISTER_F(PipelineFixture, ChunkedUpload)
    ->ArgsProduct({{1024, 8192, 65536}, {1}})
    ->ArgNames({"bodyKiB", "nodelay"})
    ->UseRealTime();

}  // namespace
}  // namespace aeronet

BENCHMARK_MAIN();
