// Time of a request answered with a file (HttpResponse::file()) on a single keep-alive HTTP/1.1 connection: each
// iteration writes a request, then receives its response.
//
// A file of at most inlineFileThresholdBytes is read into the buffer of its response head and written with it at once.
// Sent after its head with sendfile() (the threshold set to 0), the file is a second write: without TCP_NODELAY (the
// default configuration on plaintext connections), Nagle's algorithm holds it until the client acknowledges the head
// when it fits in a TCP segment (64 KiB on loopback). This client acknowledges it at once, so the time does not show
// the 40 ms of a client delaying its acknowledgments (curl and wrk do), only the round trip that the end of a file
// larger than a segment waits for. With TCP_NODELAY, the head and the file are corked: the time is then the cost of
// each path, the read and copy of the file against the sendfile() and setsockopt() calls.
#include <benchmark/benchmark.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_util.hpp"

#ifdef AERONET_WINDOWS
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

namespace aeronet {

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kGet = "GET /file HTTP/1.1\r\nHost: localhost\r\nUser-Agent: bench\r\n\r\n";

class FileResponseFixture : public benchmark::Fixture {
 public:
  // Argument 0: the size of the file in KiB. Argument 1: whether the file is read into the buffer of its head (default
  // inlineFileThresholdBytes) or sent with sendfile() (0). Argument 2: whether TCP_NODELAY is set.
  void SetUp(const benchmark::State& state) override {
    stopFlag.store(false, std::memory_order_relaxed);
    file = std::make_unique<test::ScopedTempFile>(tmpDir,
                                                  std::string(static_cast<std::size_t>(state.range(0)) << 10U, 'f'));
    // The single connection serves all the iterations.
    HttpServerConfig config =
        HttpServerConfig{}.withPort(0).withMaxRequestsPerConnection(std::numeric_limits<uint32_t>::max());
    if (state.range(1) == 0) {
      config.withInlineFileThresholdBytes(0);
    }
    if (state.range(2) != 0) {
      config.withTcpNoDelay();
    }
    server = std::make_unique<SingleHttpServer>(std::move(config));
    server->router().setDefault(
        [path = file->filePath().string()](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });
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
    file.reset();
  }

  // Receives exactly nbBytes. Returns false on error or timeout.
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

  void process(benchmark::State& state) {
    recvBuffer.resize(std::size_t{1} << 17U);
    // The size of a response, constant (fixed width Date header): measured on a first request.
    test::sendAll(client->fd(), kGet);
    const std::size_t responseSize = test::recvWithTimeout(client->fd(), 2s).size();
    if (responseSize == 0) {
      state.SkipWithError("no response");
      return;
    }

    for ([[maybe_unused]] auto iter : state) {
      test::sendAll(client->fd(), kGet, 5s);
      if (!recvExactly(responseSize)) {
        state.SkipWithError("response not received");
        break;
      }
    }
    state.SetItemsProcessed(state.iterations());
    state.SetBytesProcessed(state.iterations() * (static_cast<uint32_t>(state.range(0)) << 10U));
  }

  test::ScopedTempDir tmpDir;
  std::unique_ptr<test::ScopedTempFile> file;
  std::unique_ptr<SingleHttpServer> server;
  std::atomic<bool> stopFlag{false};
  std::jthread loopThread;
  std::unique_ptr<test::ClientConnection> client;
  std::string recvBuffer;
};

BENCHMARK_DEFINE_F(FileResponseFixture, Get)(benchmark::State& state) { process(state); }

}  // namespace

BENCHMARK_REGISTER_F(FileResponseFixture, Get)
    ->ArgNames({"KiB", "inline", "nodelay"})
    ->ArgsProduct({{1, 4, 16, 32, 64}, {0, 1}, {0, 1}})
    ->UseRealTime();

}  // namespace aeronet

BENCHMARK_MAIN();
