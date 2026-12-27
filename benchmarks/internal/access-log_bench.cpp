// Micro-benchmark of a line of the access log, in both formats, written to the null device: a usual request, and one
// whose decoded path and user agent have characters to escape.
#include <benchmark/benchmark.h>

#include <string_view>

#include "aeronet/access-log-config.hpp"
#include "aeronet/access-log-writer.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/request-metrics.hpp"

namespace aeronet {
namespace {

#ifdef AERONET_WINDOWS
constexpr std::string_view kNullDevice = "NUL";
#else
constexpr std::string_view kNullDevice = "/dev/null";
#endif

void LogRequests(benchmark::State& state, AccessLogConfig::Format format, std::string_view path,
                 std::string_view userAgent) {
  AccessLogConfig config;
  config.sink = AccessLogConfig::Sink::File;
  config.format = format;
  config.filePath = kNullDevice;
  AccessLogWriter writer(config);

  RequestMetrics metrics;
  metrics.status = 200;
  metrics.method = http::Method::GET;
  metrics.version = http::HTTP_1_1;
  metrics.path = path;
  metrics.clientIp = "192.168.1.42";
  metrics.userAgent = userAgent;
  metrics.bytesOut = 4096;
  metrics.duration = std::chrono::microseconds{150};
  for ([[maybe_unused]] auto iter : state) {
    benchmark::DoNotOptimize(metrics);
    writer.log(metrics);
  }
}

void BM_AccessLogLine(benchmark::State& state, AccessLogConfig::Format format) {
  LogRequests(state, format, "/api/v1/customers/48151623/orders",
              "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36");
}
BENCHMARK_CAPTURE(BM_AccessLogLine, clf, AccessLogConfig::Format::CLF);
BENCHMARK_CAPTURE(BM_AccessLogLine, json, AccessLogConfig::Format::JSON);

void BM_AccessLogLineEscaped(benchmark::State& state, AccessLogConfig::Format format) {
  LogRequests(state, format, "/search/\"quoted text\"\r\n", R"(Agent/1.0 ("a comment" \o/))");
}
BENCHMARK_CAPTURE(BM_AccessLogLineEscaped, clf, AccessLogConfig::Format::CLF);
BENCHMARK_CAPTURE(BM_AccessLogLineEscaped, json, AccessLogConfig::Format::JSON);

}  // namespace
}  // namespace aeronet

BENCHMARK_MAIN();
