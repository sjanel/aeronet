// Microbenchmark of HttpClient::request() for a request built once and sent again and again on the same connection, as
// a client polling an API does: 'reused' gives it as a const reference, 'moved' gives up a copy made for each call.
//
// The loopback server thread only counts the bytes of the requests, whose size is known, and answers each one with the
// same prebuilt response, so that the client is the bottleneck. The CPU time is the one of the client. The requests
// have an inline body of state.range(0) bytes (0: a GET), or a captured one, and a small response. The responses are
// the ones of a GET, with a body of state.range(0) bytes, in chunks of state.range(1) bytes for the chunked ones.
// 'FreshClient' makes each request with a new client, whose buffers are empty. 'Cookie' adds a cookie of the jar to
// each request, 'NoReuse' the "close" option, on a new connection each time, and 'Http2NoReuse' does the same over
// HTTP/2. 'Verb' calls get() or post(), which build the request, and 'Headers' sends a request with 10 more headers.

#include <benchmark/benchmark.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef AERONET_ENABLE_HTTP2
#include <span>

#include "aeronet/client-protocol.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/raw-bytes.hpp"
#endif

#include "aeronet/base-fd.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/response-body-sink.hpp"

namespace {

using aeronet::HttpClient;
using aeronet::HttpClientConfig;
using aeronet::HttpRequest;

constexpr std::string_view kHeadStart =
    "HTTP/1.1 200 OK\r\nDate: Thu, 05 Nov 2026 10:00:00 GMT\r\nServer: bench\r\nContent-Type: text/plain\r\n";

std::string LengthResponse(std::size_t bodySize) {
  std::string response(kHeadStart);
  response.append("Content-Length: ").append(std::to_string(bodySize)).append(aeronet::http::DoubleCRLF);
  response.append(bodySize, 'y');
  return response;
}

std::string ChunkedResponse(std::size_t bodySize, std::size_t chunkSize) {
  std::string response(kHeadStart);
  response.append("Transfer-Encoding: chunked").append(aeronet::http::DoubleCRLF);
  for (std::size_t left = bodySize; left != 0;) {
    const std::size_t size = std::min(left, chunkSize);
    char hex[16];
    response.append(hex, std::to_chars(hex, hex + sizeof(hex), size, 16).ptr).append(aeronet::http::CRLF);
    response.append(size, 'y').append(aeronet::http::CRLF);
    left -= size;
  }
  response.append("0").append(aeronet::http::DoubleCRLF);
  return response;
}

// Loopback server for one connection, or for successive ones until its destruction, on which it receives requests with
// bodies of 'bodySize' bytes, answered with 'response', until the client closes them.
class CountingServer {
 public:
  explicit CountingServer(std::size_t bodySize, std::string response = LengthResponse(2), bool singleConnection = true)
      : _response(std::move(response)),
        _bodySize(bodySize),
        _singleConnection(singleConnection),
        _listenFd(::socket(AF_INET, SOCK_STREAM, 0)) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (!_listenFd || ::bind(_listenFd.fd(), reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
        ::listen(_listenFd.fd(), 1) != 0 ||
        ::getsockname(_listenFd.fd(), reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      throw std::runtime_error("unable to listen");
    }
    _port = ntohs(addr.sin_port);
    _thread = std::thread([this] {
      while (serve() && !_singleConnection) {
      }
    });
  }

  CountingServer(const CountingServer&) = delete;
  CountingServer(CountingServer&&) = delete;
  CountingServer& operator=(const CountingServer&) = delete;
  CountingServer& operator=(CountingServer&&) = delete;

  ~CountingServer() {
    if (!_singleConnection) {
      ::shutdown(_listenFd.fd(), SHUT_RDWR);
    }
    _thread.join();
  }

  [[nodiscard]] std::string url() const { return "http://127.0.0.1:" + std::to_string(_port) + "/resource"; }

 private:
  // Serves the next connection. Returns false when there is none.
  [[nodiscard]] bool serve() const {
    const aeronet::BaseFd acceptFd(::accept(_listenFd.fd(), nullptr, nullptr));
    if (!acceptFd) {
      return false;
    }
    // The reset sent when the client closes first leaves no connection in TIME_WAIT, which would use up its ports.
    static constexpr linger kAbortiveClose{.l_onoff = 1, .l_linger = 0};
    // NOLINTNEXTLINE(misc-include-cleaner)
    if (::setsockopt(acceptFd.fd(), SOL_SOCKET, SO_LINGER, &kAbortiveClose, sizeof(kAbortiveClose)) < 0) {
      throw std::runtime_error("unable to ::setsockopt");
    }
    aeronet::RawChars received(1UL << 18U);
    std::size_t requestSize = 0;  // known once the head of the first request is received: they are all the same
    for (std::size_t nbReceived = 0;;) {
      const auto nbRead = ::recv(acceptFd.fd(), received.data() + (requestSize == 0 ? nbReceived : 0),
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
      // The preface of HTTP/2 passes for a head: the frames received with it, the ones of the request, are answered.
      if (nbReceived >= requestSize) {
        nbReceived = 0;
        // Blocking: sent whole, unless the connection fails.
        if (::send(acceptFd.fd(), _response.data(), _response.size(), MSG_NOSIGNAL) <= 0) {
          break;
        }
      }
    }
    return true;
  }

  std::string _response;
  std::size_t _bodySize;
  bool _singleConnection;
  std::thread _thread;
  aeronet::BaseFd _listenFd{-1};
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

// Sends 'req' until the end of the benchmark.
void SendRequests(benchmark::State& state, HttpClient& client, const HttpRequest& req, bool reused) {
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

void RunRequests(benchmark::State& state, BodyKind bodyKind, bool reused) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  CountingServer server(bodySize);
  HttpClient client;
  SendRequests(state, client, MakeBenchRequest(client, server.url(), bodySize, bodyKind), reused);
}

void RunVerbs(benchmark::State& state) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  CountingServer server(bodySize);
  const std::string url = server.url();
  const std::string body(bodySize, 'x');
  HttpClient client;
  for ([[maybe_unused]] auto iter : state) {
    auto result = bodySize == 0 ? client.get(url) : client.post(url, body);
    if (!result) {
      state.SkipWithError("request failed");
      break;
    }
    benchmark::DoNotOptimize(result->bodyInMemory().data());
  }
  state.SetItemsProcessed(state.iterations());
}

void RunGets(benchmark::State& state, std::string response) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  CountingServer server(0, std::move(response));
  HttpClient client;
  const HttpRequest req = client.makeRequest(aeronet::http::Method::GET, server.url());
  for ([[maybe_unused]] auto iter : state) {
    auto result = client.request(req);
    if (!result || result->bodyInMemory().size() != bodySize) {
      state.SkipWithError("request failed");
      break;
    }
    benchmark::DoNotOptimize(result->bodyInMemory().data());
  }
  state.SetItemsProcessed(state.iterations());
}

// Counts the bytes of a body.
class CountingSink final : public aeronet::ResponseBodySink {
 public:
  bool onHead([[maybe_unused]] const aeronet::HttpResponse& head,
              [[maybe_unused]] const aeronet::ResponseBodyInfo& body) override {
    return true;
  }

  bool onBody(std::string_view piece) override {
    benchmark::DoNotOptimize(piece.data());
    _nbBytes += piece.size();
    return true;
  }

  [[nodiscard]] std::size_t nbBytes() const noexcept { return _nbBytes; }

 private:
  std::size_t _nbBytes{0};
};

void RunStreamedGets(benchmark::State& state, std::string response) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  CountingServer server(0, std::move(response));
  HttpClient client;
  const HttpRequest req = client.makeRequest(aeronet::http::Method::GET, server.url());
  for ([[maybe_unused]] auto iter : state) {
    CountingSink sink;
    if (!client.request(req, sink) || sink.nbBytes() != bodySize) {
      state.SkipWithError("request failed");
      break;
    }
  }
  state.SetItemsProcessed(state.iterations());
}

void RunFreshClientGets(benchmark::State& state, std::string response) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  CountingServer server(0, std::move(response), false);
  const std::string url = server.url();
  for ([[maybe_unused]] auto iter : state) {
    HttpClient client;
    auto result = client.get(url);
    if (!result || result->bodyInMemory().size() != bodySize) {
      state.SkipWithError("request failed");
      break;
    }
    benchmark::DoNotOptimize(result->bodyInMemory().data());
  }
  state.SetItemsProcessed(state.iterations());
}

void BM_Response(benchmark::State& state) { RunGets(state, LengthResponse(static_cast<std::size_t>(state.range(0)))); }

void BM_ChunkedResponse(benchmark::State& state) {
  RunGets(state, ChunkedResponse(static_cast<std::size_t>(state.range(0)), static_cast<std::size_t>(state.range(1))));
}

void BM_StreamedResponse(benchmark::State& state) {
  RunStreamedGets(state, LengthResponse(static_cast<std::size_t>(state.range(0))));
}

void BM_StreamedChunkedResponse(benchmark::State& state) {
  RunStreamedGets(state,
                  ChunkedResponse(static_cast<std::size_t>(state.range(0)), static_cast<std::size_t>(state.range(1))));
}

void BM_FreshClientResponse(benchmark::State& state) {
  RunFreshClientGets(state, LengthResponse(static_cast<std::size_t>(state.range(0))));
}

void BM_FreshClientChunkedResponse(benchmark::State& state) {
  RunFreshClientGets(
      state, ChunkedResponse(static_cast<std::size_t>(state.range(0)), static_cast<std::size_t>(state.range(1))));
}

void BM_ReusedRequest(benchmark::State& state) { RunRequests(state, BodyKind::Inline, true); }
void BM_ReusedCapturedRequest(benchmark::State& state) { RunRequests(state, BodyKind::Captured, true); }
void BM_MovedRequest(benchmark::State& state) { RunRequests(state, BodyKind::Inline, false); }

void BM_CookieRequest(benchmark::State& state) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  CountingServer server(bodySize, LengthResponse(2), false);
  const std::string url = server.url();
  HttpClient client(HttpClientConfig{}.withCookies(10));
  if (!client.cookieJar().setCookie(url, "session=0123456789abcdef0123456789abcdef; Path=/")) {
    state.SkipWithError("cookie refused");
    return;
  }
  SendRequests(state, client, MakeBenchRequest(client, url, bodySize, BodyKind::Inline), true);
}

void BM_NoReuseRequest(benchmark::State& state) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  CountingServer server(bodySize, LengthResponse(2), false);
  HttpClientConfig config;
  config.keepAlive = false;
  HttpClient client(std::move(config));
  SendRequests(state, client, MakeBenchRequest(client, server.url(), bodySize, BodyKind::Inline), true);
}

#ifdef AERONET_ENABLE_HTTP2
// The frames answering the first request of a connection, sent at once: the settings of the server, and a response with
// a body of 2 bytes.
std::string Http2Response() {
  namespace http2 = aeronet::http2;
  static constexpr std::byte kStatusOk[]{std::byte{0x88}};  // ":status: 200" in the static table of HPACK
  static constexpr std::byte kBody[]{std::byte{'y'}, std::byte{'y'}};
  aeronet::RawBytes frames;
  http2::WriteSettingsFrame(frames, {});
  http2::WriteSettingsAckFrame(frames);
  http2::WriteFrame(frames, http2::FrameType::Headers, http2::FrameFlags::HeadersEndHeaders, 1, sizeof(kStatusOk));
  frames.append(std::span<const std::byte>(kStatusOk));
  http2::WriteFrame(frames, http2::FrameType::Data, http2::FrameFlags::DataEndStream, 1, sizeof(kBody));
  frames.append(std::span<const std::byte>(kBody));
  return {reinterpret_cast<const char*>(frames.data()), frames.size()};
}

void BM_Http2NoReuseRequest(benchmark::State& state) {
  CountingServer server(0, Http2Response(), false);
  HttpClientConfig config;
  config.keepAlive = false;
  config.withHttpVersion(aeronet::HttpVersionMode::Http2);
  HttpClient client(std::move(config));
  SendRequests(state, client, MakeBenchRequest(client, server.url(), 0, BodyKind::Inline), true);
}
#endif

void BM_HeadersRequest(benchmark::State& state) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  CountingServer server(bodySize);
  HttpClient client;
  HttpRequest req = MakeBenchRequest(client, server.url(), bodySize, BodyKind::Inline);
  for (char ch = '0'; ch <= '9'; ++ch) {
    const char name[]{'x', '-', 'h', 'e', 'a', 'd', 'e', 'r', '-', ch};
    req.headerAddLine(aeronet::LowerAsciiKey{std::string_view(name, sizeof(name))}, "some header value of usual size");
  }
  SendRequests(state, client, req, true);
}

BENCHMARK(BM_ReusedRequest)->Arg(0)->Arg(1UL << 10U)->Arg(1UL << 16U)->Arg(1UL << 20U)->UseRealTime();
BENCHMARK(BM_ReusedCapturedRequest)->Arg(1UL << 16U)->Arg(1UL << 20U)->UseRealTime();
BENCHMARK(BM_MovedRequest)->Arg(0)->Arg(1UL << 20U)->UseRealTime();
BENCHMARK(BM_CookieRequest)
    ->Arg(0)
    ->Arg(1UL << 10U)
    ->Arg(1UL << 12U)
    ->Arg(1UL << 14U)
    ->Arg(1UL << 16U)
    ->Arg(1UL << 20U)
    ->UseRealTime();
BENCHMARK(BM_NoReuseRequest)->Arg(0)->Arg(1UL << 16U)->Arg(1UL << 20U)->UseRealTime();
#ifdef AERONET_ENABLE_HTTP2
BENCHMARK(BM_Http2NoReuseRequest)->UseRealTime();
#endif
BENCHMARK(RunVerbs)
    ->Name("BM_Verb")
    ->Arg(0)
    ->Arg(1UL << 10U)
    ->Arg(1UL << 12U)
    ->Arg(1UL << 14U)
    ->Arg(1UL << 16U)
    ->Arg(1UL << 20U)
    ->UseRealTime();
BENCHMARK(BM_HeadersRequest)->Arg(0)->Arg(1UL << 10U)->UseRealTime();
BENCHMARK(BM_Response)->Arg(1UL << 15U)->Arg(1UL << 17U)->Arg(1UL << 20U)->Arg(1UL << 23U)->UseRealTime();
BENCHMARK(BM_ChunkedResponse)
    ->Args({64, 64})
    ->Args({1UL << 10U, 1UL << 10U})
    ->Args({1UL << 12U, 1UL << 12U})
    ->Args({15000, 15000})
    ->Args({1UL << 17U, 1UL << 12U})
    ->Args({1UL << 20U, 1UL << 10U})
    ->Args({1UL << 20U, 1UL << 14U})
    ->Args({1UL << 20U, 1UL << 18U})
    ->UseRealTime();
BENCHMARK(BM_StreamedResponse)->Arg(1UL << 15U)->Arg(1UL << 20U)->Arg(1UL << 23U)->UseRealTime();
BENCHMARK(BM_StreamedChunkedResponse)->Args({1UL << 20U, 1UL << 14U})->UseRealTime();
BENCHMARK(BM_FreshClientResponse)->Arg(2)->Arg(1UL << 17U)->Arg(1UL << 20U)->Arg(1UL << 23U)->UseRealTime();
BENCHMARK(BM_FreshClientChunkedResponse)->Args({1UL << 20U, 1UL << 14U})->UseRealTime();

}  // namespace

BENCHMARK_MAIN();
