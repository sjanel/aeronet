// Microbenchmark of the downloads of HttpClient: GET requests on one connection to an aeronet server, whose thread
// sends the same body of state.range(0) bytes each time, without copy, in cleartext or over TLS.
//
// The server works about as much as the client: compare the CPU time, the one of the client thread only. The wall time
// also depends on how the two threads overlap.
//
// Counters, per download, for the client thread:
//   * reads - read() and recv() system calls (OpenSSL reads the socket with read()).
#include <benchmark/benchmark.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "aeronet/client-protocol.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/response-body-sink.hpp"
#include "aeronet/test_server_fixture.hpp"
#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/test-tls-helper.hpp"
#endif

namespace {

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): state of the interposers below
thread_local uint64_t tNbReads = 0;

}  // namespace

// Interpose the ones of the C library, for OpenSSL too.
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
extern "C" ssize_t read(int fd, void* buf, std::size_t count) {
  ++tNbReads;
  return ::syscall(SYS_read, fd, buf, count);
}

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
extern "C" ssize_t recv(int fd, void* buf, std::size_t len, int flags) {
  ++tNbReads;
  return ::syscall(SYS_recvfrom, fd, buf, len, flags, nullptr, nullptr);
}

namespace {

enum class Protocol : uint8_t { Http11, Http11Tls, H2c, H2Tls };

constexpr bool IsTls(Protocol protocol) { return protocol == Protocol::Http11Tls || protocol == Protocol::H2Tls; }

constexpr bool IsHttp2(Protocol protocol) { return protocol == Protocol::H2c || protocol == Protocol::H2Tls; }

// Discards the body it receives.
class CountingSink final : public aeronet::ResponseBodySink {
 public:
  bool onHead([[maybe_unused]] const aeronet::HttpResponse& head,
              [[maybe_unused]] const aeronet::ResponseBodyInfo& body) override {
    return true;
  }

  bool onBody(std::string_view data) override {
    _nbBytes += data.size();
    return true;
  }

  [[nodiscard]] std::size_t nbBytes() const noexcept { return _nbBytes; }

 private:
  std::size_t _nbBytes{0};
};

aeronet::HttpServerConfig MakeServerConfig([[maybe_unused]] Protocol protocol) {
  aeronet::HttpServerConfig config;
#ifdef AERONET_ENABLE_OPENSSL
  if (IsTls(protocol)) {
    const auto& [certPem, keyPem] = aeronet::test::SharedEphemeralCertKey();
    config.withTlsCertKeyMemory(certPem, keyPem);
    config.withTlsAlpnProtocols({"h2", "http/1.1"});
  }
#endif
  return config;
}

aeronet::HttpClientConfig MakeClientConfig(Protocol protocol) {
  aeronet::HttpClientConfig config;
  config.withHttpVersion(IsHttp2(protocol) ? aeronet::HttpVersionMode::Http2 : aeronet::HttpVersionMode::Http1_1);
  config.withDefaultAcceptEncoding("identity");  // the server would compress the body otherwise
#ifdef AERONET_ENABLE_OPENSSL
  config.tlsVerifyPeer = false;
#endif
  return config;
}

// Downloads `url` once, in the response or, `streamed`, to a sink. Returns the size of the body, 0 for a failure.
std::size_t Download(aeronet::HttpClient& client, std::string_view url, bool streamed) {
  if (streamed) {
    CountingSink sink;
    return client.get(url, sink) ? sink.nbBytes() : 0;
  }
  const auto result = client.get(url);
  return result ? result->bodyInMemory().size() : 0;
}

void RunDownloads(benchmark::State& state, Protocol protocol, bool streamed) {
  const auto bodySize = static_cast<std::size_t>(state.range(0));
  const std::string body(bodySize, 'x');

  aeronet::test::TestServer server(MakeServerConfig(protocol));
  server.router().setDefault([&body](const aeronet::HttpRequestView&) {
    return aeronet::HttpResponse().bodyStatic(body, "application/octet-stream");
  });

  aeronet::HttpClient client(MakeClientConfig(protocol));
  const std::string url =
      (IsTls(protocol) ? "https://127.0.0.1:" : "http://127.0.0.1:") + std::to_string(server.port()) + "/";
  if (Download(client, url, streamed) != bodySize) {  // connects, not timed
    state.SkipWithError("connection failed");
    return;
  }

  const uint64_t firstNbReads = tNbReads;
  for ([[maybe_unused]] auto iter : state) {
    if (Download(client, url, streamed) != bodySize) {
      state.SkipWithError("download failed");
      break;
    }
  }
  state.SetBytesProcessed(state.iterations() * state.range(0));
  state.counters["reads"] =
      benchmark::Counter(static_cast<double>(tNbReads - firstNbReads), benchmark::Counter::kAvgIterations);
}

void AllSizes(benchmark::Benchmark* bench) { bench->Arg(1U << 10U)->Arg(1U << 16U)->Arg(1U << 20U); }

BENCHMARK_CAPTURE(RunDownloads, http11, Protocol::Http11, false)->Apply(AllSizes);
BENCHMARK_CAPTURE(RunDownloads, h2c, Protocol::H2c, false)->Apply(AllSizes);
BENCHMARK_CAPTURE(RunDownloads, h2c_streamed, Protocol::H2c, true)->Arg(1U << 20U);
#ifdef AERONET_ENABLE_OPENSSL
BENCHMARK_CAPTURE(RunDownloads, http11_tls, Protocol::Http11Tls, false)->Apply(AllSizes);
BENCHMARK_CAPTURE(RunDownloads, h2_tls, Protocol::H2Tls, false)->Apply(AllSizes);
BENCHMARK_CAPTURE(RunDownloads, h2_tls_streamed, Protocol::H2Tls, true)->Arg(1U << 20U);
#endif

}  // namespace

BENCHMARK_MAIN();
