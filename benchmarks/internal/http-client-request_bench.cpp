// Microbenchmark of HttpClient::request() for a request built once and sent again and again on the same connection, as
// a client polling an API does: 'reused' gives it as a const reference, 'moved' gives up a copy made for each call.
//
// The loopback server thread only counts the bytes of the requests, whose size is known, and answers each one with the
// same small response, so that the client is the bottleneck. The requests have an inline body of state.range(0) bytes
// (0: a GET), or a captured one.

#include <benchmark/benchmark.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/raw-chars.hpp"

namespace {

using aeronet::HttpClient;
using aeronet::HttpRequest;

constexpr std::string_view kResponse =
    "HTTP/1.1 200 OK\r\nDate: Thu, 05 Nov 2026 10:00:00 GMT\r\nServer: bench\r\nContent-Type: text/plain\r\n"
    "Content-Length: 2\r\n\r\nok";

// Loopback server for one connection, on which it receives requests with bodies of 'bodySize' bytes until the client
// closes it.
class CountingServer {
 public:
  explicit CountingServer(std::size_t bodySize) : _bodySize(bodySize) {
    _listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (_listenFd < 0 || ::bind(_listenFd, reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
        ::listen(_listenFd, 1) != 0 || ::getsockname(_listenFd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      throw std::runtime_error("unable to listen");
    }
    _port = ntohs(addr.sin_port);
    _thread = std::thread([this] { serve(); });
  }

  CountingServer(const CountingServer&) = delete;
  CountingServer(CountingServer&&) = delete;
  CountingServer& operator=(const CountingServer&) = delete;
  CountingServer& operator=(CountingServer&&) = delete;

  ~CountingServer() {
    _thread.join();
    ::close(_listenFd);
  }

  [[nodiscard]] std::string url() const { return "http://127.0.0.1:" + std::to_string(_port) + "/resource"; }

 private:
  void serve() const {
    const int fd = ::accept(_listenFd, nullptr, nullptr);
    aeronet::RawChars received(1UL << 18U);
    std::size_t requestSize = 0;  // known once the head of the first request is received: they are all the same
    for (std::size_t nbReceived = 0;;) {
      const auto nbRead = ::recv(fd, received.data() + (requestSize == 0 ? nbReceived : 0),
                                 received.capacity() - (requestSize == 0 ? nbReceived : 0), 0);
      if (nbRead <= 0) {
        break;
      }
      nbReceived += static_cast<std::size_t>(nbRead);
      if (requestSize == 0) {
        const std::size_t headEnd = std::string_view(received.data(), nbReceived).find(aeronet::http::DoubleCRLF);
        if (headEnd == std::string_view::npos) {
          continue;
        }
        requestSize = headEnd + aeronet::http::DoubleCRLF.size() + _bodySize;
      }
      if (nbReceived == requestSize) {
        nbReceived = 0;
        if (::send(fd, kResponse.data(), kResponse.size(), MSG_NOSIGNAL) <= 0) {
          break;
        }
      }
    }
    ::close(fd);
  }

  std::size_t _bodySize;
  std::thread _thread;
  int _listenFd{-1};
  uint16_t _port{0};
};

enum class BodyKind : uint8_t { Inline, Captured };

HttpRequest MakeBenchRequest(HttpClient& client, const std::string& url, std::size_t bodySize, BodyKind bodyKind) {
  if (bodySize == 0) {
    return client.makeRequest(aeronet::http::Method::GET, url);
  }
  std::string body(bodySize, 'x');
  if (bodyKind == BodyKind::Captured) {
    return client.makeRequest(aeronet::http::Method::POST, url, std::move(body));
  }
  return client.makeRequest(aeronet::http::Method::POST, url, std::string_view(body));
}

void RunRequests(benchmark::State& state, BodyKind bodyKind, bool reused) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  CountingServer server(bodySize);
  HttpClient client;
  const HttpRequest req = MakeBenchRequest(client, server.url(), bodySize, bodyKind);
  for ([[maybe_unused]] auto iter : state) {
    auto result = reused ? client.request(req) : client.request(HttpRequest(req));
    if (!result) {
      state.SkipWithError("request failed");
      break;
    }
    benchmark::DoNotOptimize(result->bodyInMemory().data());
  }
  state.SetItemsProcessed(state.iterations());
}

void BM_ReusedRequest(benchmark::State& state) { RunRequests(state, BodyKind::Inline, true); }
void BM_ReusedCapturedRequest(benchmark::State& state) { RunRequests(state, BodyKind::Captured, true); }
void BM_MovedRequest(benchmark::State& state) { RunRequests(state, BodyKind::Inline, false); }

BENCHMARK(BM_ReusedRequest)->Arg(0)->Arg(1UL << 10U)->Arg(1UL << 16U)->Arg(1UL << 20U)->UseRealTime();
BENCHMARK(BM_ReusedCapturedRequest)->Arg(1UL << 16U)->Arg(1UL << 20U)->UseRealTime();
BENCHMARK(BM_MovedRequest)->Arg(0)->Arg(1UL << 20U)->UseRealTime();

}  // namespace

BENCHMARK_MAIN();
