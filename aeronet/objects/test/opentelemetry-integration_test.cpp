#include <gtest/gtest.h>

#ifdef AERONET_POSIX
#include <sys/socket.h>
#include <sys/un.h>
#endif

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#ifdef AERONET_ENABLE_OPENTELEMETRY
#include "../src/otel-metric-labels.hpp"
#endif

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/features.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/metric-label.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/otlp_test_collector.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/telemetry-config.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/tracing/tracer.hpp"

namespace aeronet {

namespace {
constexpr bool kDefaultEnabled = aeronet::openTelemetryEnabled();

#ifdef AERONET_POSIX
// Unix datagram socket bound to 'socketPath', receiving the DogStatsD metrics (1s receive timeout).
BaseFd BindDogStatsDSocket(std::string_view socketPath) {
  BaseFd serverFd(::socket(AF_UNIX, SOCK_DGRAM, 0));
  if (!serverFd) {
    return serverFd;
  }

  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  *Append(socketPath, addr.sun_path) = '\0';  // Null-terminate the path
  if (::bind(serverFd.fd(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    return BaseFd{};
  }

  // Use test helper to set a receive timeout on the socket.
  test::setRecvTimeout(serverFd.fd(), std::chrono::seconds{1});
  return serverFd;
}

// The datagrams queued on 'fd', concatenated (empty if there is none), without waiting: the metrics are sent
// synchronously, by flush() or by the destruction of their context, and a Unix datagram is queued by its send().
std::string QueuedDatagrams(NativeHandle fd) {
  std::string datagrams;
  char buf[1UL << 16U];
  for (auto nb = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT); nb > 0; nb = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT)) {
    datagrams.append(buf, static_cast<std::size_t>(nb));
  }
  return datagrams;
}
#endif
}  // namespace

// Test basic TelemetryContext functionality
TEST(OpenTelemetryIntegration, Lifecycle) {
  tracing::TelemetryContext telemetry;

  // Initialize with valid config
  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.withEndpoint("http://localhost:4318/v1/traces");
  cfg.withServiceName("aeronet-integration-test");
  cfg.withSampleRate(1.0);

  telemetry = tracing::TelemetryContext(cfg);
}

TEST(OpenTelemetryIntegration, Endpoint) {
  tracing::TelemetryContext telemetry;

  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.withEndpoint("http://localhost:4318");

  telemetry = tracing::TelemetryContext(cfg);

  cfg.withEndpoint("http://localhost:4318/");
  telemetry = tracing::TelemetryContext(cfg);
}

TEST(OpenTelemetryIntegration, HistogramBuckets) {
  tracing::TelemetryContext telemetry;

  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.withEndpoint("http://localhost:4318/v1/metrics");
  cfg.withServiceName("aeronet-integration-test");

  // Configure custom histogram buckets
  TelemetryConfig::HistogramBoundariesMap buckets;
  cfg.addHistogramBuckets("test.histogram", std::vector{0.1, 1.0, 10.0, 100.0});
  cfg.addHistogramBuckets("test.histogram2", std::vector{1.0, 2.0});

  telemetry = tracing::TelemetryContext(cfg);
}

TEST(OpenTelemetryIntegration, MetricsOperations) {
  // A connection refused, without collector, takes 2 s on Windows: too long for the exports of all these contexts.
  test::OtlpTestCollector collector;
  tracing::TelemetryContext telemetry;
  const MetricLabel labels[]{{"protocol", "h2"}};

  // Should be safe to call even without initialization
  auto span = telemetry.createSpan("test.span");
  EXPECT_EQ(span, nullptr);
  telemetry.counterAdd("test.counter", 10U);
  telemetry.counterAdd("test.counter", 5U);
  telemetry.gauge("test.gauge", 3);
  telemetry.histogram("test.histogram", 3.14);
  telemetry.timing("test.timing", std::chrono::milliseconds(100));
  telemetry.counterAdd("test.labeled.counter", 10U, labels);
  telemetry.gauge("test.labeled.gauge", 3, labels);
  telemetry.histogram("test.labeled.histogram", 3.14, labels);
  telemetry.timing("test.labeled.timing", std::chrono::milliseconds(100), labels);

  // Initialize
  TelemetryConfig cfg;
  cfg.withEndpoint(collector.endpointForPath("/v1/metrics"));
  cfg.withServiceName("aeronet-test");

  for (bool otelEnabled : {false, kDefaultEnabled}) {
    for (bool dogStatsDEnabled : {false, true}) {
      cfg.otelEnabled = otelEnabled;
      cfg.dogStatsDEnabled = dogStatsDEnabled;
      // The span of the previous context is released before the context is replaced.
      span.reset();
      telemetry = tracing::TelemetryContext(cfg);

      // Should work after initialization (or silently fail)
      span = telemetry.createSpan("test.span");
      EXPECT_EQ(span != nullptr, otelEnabled);
      telemetry.counterAdd("events.processed", 100U);
      telemetry.counterAdd("bytes.written", 1024U);
      telemetry.gauge("test.gauge", 3);
      telemetry.gauge("test.gauge2", 3);
      telemetry.histogram("test.histogram", 2.71);
      telemetry.histogram("test.histogram2", 1.61);
      telemetry.timing("test.timing", std::chrono::milliseconds(250));
      telemetry.timing("test.timing2", std::chrono::milliseconds(500));
      telemetry.counterAdd("events.with-empty-labels", 1U, {});
      telemetry.gauge("gauge.with-empty-labels", 4, {});
      telemetry.histogram("histogram.with-empty-labels", 2.5, {});
      telemetry.timing("timing.with-empty-labels", std::chrono::milliseconds(25), {});
      telemetry.counterAdd("events.labeled", 2U, labels);
      telemetry.flush();
      cfg.withEndpoint(collector.endpointForPath("/v1/metrics/"));
    }
  }
}

#ifdef AERONET_ENABLE_OPENTELEMETRY

TEST(OpenTelemetryIntegration, MetricLabelsAdapterSupportsSizeIterationAndEarlyStop) {
  const MetricLabel labels[]{
      {"protocol", "h2"},
      {"frame.type", "headers"},
  };
  const tracing::detail::OtelMetricLabels otelLabels(labels);
  EXPECT_EQ(otelLabels.size(), 2U);

  std::size_t visited = 0;
  EXPECT_FALSE(otelLabels.ForEachKeyValue([&](auto, auto) {
    ++visited;
    return false;
  }));
  EXPECT_EQ(visited, 1U);

  EXPECT_TRUE(otelLabels.ForEachKeyValue([&](auto, auto) {
    ++visited;
    return true;
  }));
  EXPECT_EQ(visited, 3U);
}

#endif

TEST(OpenTelemetryIntegration, SpanOperations) {
  tracing::TelemetryContext telemetry;

  // Should return nullptr before initialization
  auto span1 = telemetry.createSpan("test-span-1");
  EXPECT_EQ(span1, nullptr);

  // Initialize
  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.withEndpoint("http://localhost:4318/v1/traces");
  cfg.withServiceName("aeronet-test");
  cfg.withSampleRate(1.0);

  telemetry = tracing::TelemetryContext(cfg);

  auto span2 = telemetry.createSpan("test-span-2");

  if (cfg.otelEnabled) {
    ASSERT_NE(span2, nullptr);

    span2->setAttribute("test.key", "test.value");
    span2->setAttribute("test.number", 42);
    span2->end();
  } else {
    EXPECT_EQ(span2, nullptr);
  }

  cfg.otelEnabled = false;
  cfg.dogStatsDEnabled = true;
  // The span is released before its context is replaced.
  span2.reset();
  telemetry = tracing::TelemetryContext(cfg);

  auto span3 = telemetry.createSpan("test-span-3");
  EXPECT_EQ(span3, nullptr);
}

// The sample rate is applied before a span is started: an unsampled span is not created at all.
TEST(OpenTelemetryIntegration, SpanSampling) {
  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.withEndpoint("http://localhost:4318/v1/traces");
  cfg.withServiceName("aeronet-test");
  for (const double rate : {0.0, 0.5, 1.0}) {
    cfg.withSampleRate(rate);
    const tracing::TelemetryContext telemetry(cfg);
    int nbSpans = 0;
    static constexpr int kNbSpans = 1000;
    for (int spanPos = 0; spanPos < kNbSpans; ++spanPos) {
      if (tracing::SpanPtr span = telemetry.createSpan("sampled")) {
        ++nbSpans;
        span->end();
      }
    }
    if (cfg.otelEnabled) {
      // All or none at the ends, about half in between.
      EXPECT_NEAR(nbSpans, rate * kNbSpans, rate == 0.5 ? 0.1 * kNbSpans : 0.0) << rate;
    } else {
      EXPECT_EQ(nbSpans, 0);
    }
  }
}

TEST(OpenTelemetryIntegration, IndependentContexts) {
  // Test that multiple TelemetryContext instances are independent
  tracing::TelemetryContext telemetry1;
  tracing::TelemetryContext telemetry2;

  TelemetryConfig cfg1;
  cfg1.otelEnabled = kDefaultEnabled;
  cfg1.withEndpoint("http://localhost:4318/v1/traces");
  cfg1.withServiceName("service-1");

  TelemetryConfig cfg2;
  cfg2.otelEnabled = kDefaultEnabled;
  cfg2.withEndpoint("http://localhost:4319/v1/traces");  // Different port
  cfg2.withServiceName("service-2");

  telemetry1 = tracing::TelemetryContext(cfg1);
  telemetry2 = tracing::TelemetryContext(cfg2);

  // Operations on one context don't affect the other
  telemetry1.counterAdd("context1.counter");
  telemetry2.counterAdd("context2.counter");

  telemetry1.gauge("context1.gauge", 1);
  telemetry2.gauge("context2.gauge", 2);

  telemetry1.histogram("context1.histogram", 1.1);
  telemetry2.histogram("context2.histogram", 2.2);

  telemetry1.timing("context1.timing", std::chrono::milliseconds(150));
  telemetry2.timing("context2.timing", std::chrono::milliseconds(250));

  auto span1 = telemetry1.createSpan("context1-span");
  auto span2 = telemetry2.createSpan("context2-span");

  // Clean up
  if (span1) {
    span1->end();
  }
  if (span2) {
    span2->end();
  }
}

// Additional tests that require OpenTelemetry at compile-time
TEST(OpenTelemetryIntegration, Disabled) {
  tracing::TelemetryContext telemetry;

  TelemetryConfig cfg;
  cfg.otelEnabled = false;  // Explicitly disabled

  telemetry = tracing::TelemetryContext(cfg);

  // Operations should be no-ops
  auto span = telemetry.createSpan("should-be-null");
  EXPECT_EQ(span, nullptr);
}

#ifdef AERONET_POSIX
TEST(OpenTelemetryIntegration, DogStatsDMetricsEmission) {
  // Create an isolated temporary directory and use a socket path inside it.
  test::ScopedTempDir tmpDir("aeronet-dsd-dir-");
  const auto socketPath = tmpDir.dirPath() / "aeronet-dsd.sock";
  BaseFd serverFd = BindDogStatsDSocket(socketPath.c_str());
  ASSERT_TRUE(serverFd);

  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.dogStatsDEnabled = true;
  cfg.withDogStatsdSocketPath(socketPath.string());
  cfg.withDogStatsdNamespace("aeronet");
  cfg.withServiceName("test-service");
  // Ensure default tags (service:) are appended to the dogstatsd tags
  cfg.validate();

  tracing::TelemetryContext telemetry(cfg);
  telemetry.counterAdd("test.metric", 7);
  telemetry.gauge("test.gauge", 3);
  telemetry.histogram("test.histogram", 4.25);
  telemetry.timing("test.timing", std::chrono::milliseconds(15));
  telemetry.flush();

  auto payload = QueuedDatagrams(serverFd.fd());
  EXPECT_TRUE(payload.contains("aeronet.test.metric:7|c"));
  EXPECT_EQ(payload.contains("service:test-service"), kDefaultEnabled);
  EXPECT_TRUE(payload.contains("aeronet.test.histogram:4.25|h"));
  EXPECT_TRUE(payload.contains("aeronet.test.timing:15|ms"));
}

TEST(OpenTelemetryIntegration, NoSpanWithDogStatsDOnly) {
  test::ScopedTempDir tmpDir("aeronet-dsd-dir-");
  const auto socketPath = tmpDir.dirPath() / "aeronet-dsd.sock";
  BaseFd serverFd = BindDogStatsDSocket(socketPath.c_str());
  ASSERT_TRUE(serverFd);

  TelemetryConfig cfg;
  cfg.withDogStatsdSocketPath(socketPath.string()).enableDogStatsDMetrics(true);

  tracing::TelemetryContext telemetry(cfg);
  EXPECT_TRUE(telemetry.enabled());
  EXPECT_EQ(telemetry.createSpan("ignored"), nullptr);
}

// The telemetry context keeps its own copy of the DogStatsD tags: its owner (HttpClient, SingleHttpServer) may be
// moved, moving the configuration the context was built from.
TEST(OpenTelemetryIntegration, DogStatsDTagsDoNotReferToTheConfig) {
  test::ScopedTempDir tmpDir("aeronet-dsd-dir-");
  const auto socketPath = tmpDir.dirPath() / "aeronet-dsd.sock";
  BaseFd serverFd = BindDogStatsDSocket(socketPath.c_str());
  ASSERT_TRUE(serverFd);

  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.dogStatsDEnabled = true;
  cfg.withDogStatsdSocketPath(socketPath.string());
  cfg.withDogStatsdNamespace("aeronet");
  cfg.addDogStatsdTag("env:test");
  cfg.validate();

  tracing::TelemetryContext telemetry(cfg);
  cfg = TelemetryConfig{};
  cfg.addDogStatsdTag("other:tag");

  const MetricLabel labels[]{{"protocol", "h2"}};
  telemetry.counterAdd("test.metric", 7);
  telemetry.counterAdd("test.metric", 7, labels);
  telemetry.gauge("test.gauge", 3);
  telemetry.gauge("test.gauge", 3, labels);
  telemetry.histogram("test.histogram", 4.25);
  telemetry.histogram("test.histogram", 4.25, labels);
  telemetry.timing("test.timing", std::chrono::milliseconds(15));
  telemetry.timing("test.timing", std::chrono::milliseconds(15), labels);
  telemetry.flush();

  // One line per metric, all of them with the tags of the original configuration.
  auto payload = QueuedDatagrams(serverFd.fd());
  EXPECT_TRUE(payload.contains("aeronet.test.metric:7|c")) << payload;
  EXPECT_TRUE(payload.contains("aeronet.test.timing:15|ms")) << payload;
  std::size_t nbTaggedMetrics = 0;
  for (auto pos = payload.find("env:test"); pos != std::string::npos; pos = payload.find("env:test", pos + 1U)) {
    ++nbTaggedMetrics;
  }
  EXPECT_EQ(nbTaggedMetrics, 8U) << payload;
  EXPECT_FALSE(payload.contains("other:tag")) << payload;
}

// Counters are summed in memory per name and labels until the flush, which sends them with the other buffered metrics
// in a single datagram.
TEST(OpenTelemetryIntegration, DogStatsDCountersSummedUntilFlush) {
  test::ScopedTempDir tmpDir("aeronet-dsd-dir-");
  const auto socketPath = tmpDir.dirPath() / "aeronet-dsd.sock";
  BaseFd serverFd = BindDogStatsDSocket(socketPath.c_str());
  ASSERT_TRUE(serverFd);

  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.dogStatsDEnabled = true;
  cfg.withDogStatsdSocketPath(socketPath.string());
  cfg.withDogStatsdNamespace("svc");
  cfg.validate();

  tracing::TelemetryContext telemetry(cfg);
  const MetricLabel received[]{{"direction", "received"}};
  const MetricLabel sent[]{{"direction", "sent"}};
  for (int requestIdx = 0; requestIdx < 100; ++requestIdx) {
    telemetry.counterAdd("bytes.read", 10);
    telemetry.counterAdd("frames", 1, received);
    telemetry.counterAdd("frames", 2, sent);
  }
  telemetry.histogram("ratio", 0.5, sent);
  EXPECT_TRUE(QueuedDatagrams(serverFd.fd()).empty());

  telemetry.flush();
  const std::string payload = QueuedDatagrams(serverFd.fd());
  EXPECT_EQ(test::countOccurrences(payload, "\n"), 3) << payload;
  EXPECT_TRUE(payload.starts_with("svc.ratio:0.5|h|#")) << payload;
  EXPECT_TRUE(payload.contains("\nsvc.bytes.read:1000|c")) << payload;
  EXPECT_TRUE(payload.contains("\nsvc.frames:100|c|#")) << payload;
  EXPECT_TRUE(payload.contains("direction:received")) << payload;
  EXPECT_TRUE(payload.contains("\nsvc.frames:200|c|#")) << payload;

  // Only the counters incremented since the last flush are sent.
  telemetry.counterAdd("frames", 3, sent);
  telemetry.flush();
  const std::string secondPayload = QueuedDatagrams(serverFd.fd());
  EXPECT_TRUE(secondPayload.starts_with("svc.frames:3|c|#")) << secondPayload;
  EXPECT_TRUE(secondPayload.ends_with("direction:sent")) << secondPayload;
  EXPECT_FALSE(secondPayload.contains('\n')) << secondPayload;

  telemetry.flush();
  EXPECT_TRUE(QueuedDatagrams(serverFd.fd()).empty());
}

TEST(OpenTelemetryIntegration, DogStatsDCountersFlushedAtDestruction) {
  test::ScopedTempDir tmpDir("aeronet-dsd-dir-");
  const auto socketPath = tmpDir.dirPath() / "aeronet-dsd.sock";
  BaseFd serverFd = BindDogStatsDSocket(socketPath.c_str());
  ASSERT_TRUE(serverFd);

  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.dogStatsDEnabled = true;
  cfg.withDogStatsdSocketPath(socketPath.string());
  cfg.withDogStatsdNamespace("svc");

  tracing::TelemetryContext telemetry(cfg);
  telemetry.counterAdd("first", 2);
  // The assignment destroys the previous context
  telemetry = tracing::TelemetryContext(cfg);
  EXPECT_EQ(QueuedDatagrams(serverFd.fd()), "svc.first:2|c");

  telemetry.counterAdd("second", 3);
  telemetry = tracing::TelemetryContext{};
  EXPECT_EQ(QueuedDatagrams(serverFd.fd()), "svc.second:3|c");
}
#endif  // AERONET_POSIX

TEST(OpenTelemetryIntegration, DogStatsDClientRetrieveNull) {
  tracing::TelemetryContext telemetry;
  EXPECT_EQ(telemetry.dogstatsdClient(), nullptr);
  telemetry.counterAdd("ignored");
  EXPECT_NO_THROW(telemetry.flush());
}

#ifdef AERONET_ENABLE_OPENTELEMETRY

TEST(OpenTelemetryIntegration, NoServiceName) {
  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.withEndpoint("http://localhost:4318/v1/traces");
  // Intentionally omit service name

  // should be using default resource attributes
  tracing::TelemetryContext telemetry(cfg);
  EXPECT_NE(telemetry.createSpan("span-without-service-name"), nullptr);
}

TEST(OpenTelemetryIntegration, EmptyEndpoint) {
  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.withEndpoint("");  // Empty endpoint
  cfg.withServiceName("test-service");

  // should be using default resource attributes
  tracing::TelemetryContext telemetry(cfg);
  EXPECT_NE(telemetry.createSpan("span-without-service-name"), nullptr);
}

#if AERONET_WANT_MALLOC_OVERRIDES

TEST(OpenTelemetryIntegration, MallocFailureHandling) {
  TelemetryConfig cfg;
  cfg.otelEnabled = kDefaultEnabled;
  cfg.withEndpoint("http://localhost:4318/v1/traces");
  cfg.withServiceName("aeronet-test");

  tracing::TelemetryContext telemetry(cfg);

  // Set to fail next malloc
  test::FailNextMalloc(1);  // no successes, 1 failure

  // If malloc failure was injected, telemetry should be a no-op instance
  EXPECT_NO_THROW(telemetry.counterAdd("test.should-fail", 1));
  test::FailNextMalloc(1);
  EXPECT_NO_THROW(telemetry.gauge("test.should-fail-gauge", 1));
  test::FailNextMalloc(1);
  EXPECT_NO_THROW(telemetry.histogram("test.should-fail-histogram", 1.0));
  test::FailNextMalloc(1);
  EXPECT_NO_THROW(telemetry.timing("test.should-fail-timing", std::chrono::milliseconds(100)));

  const MetricLabel labels[]{{"protocol", "h2"}};
  test::FailNextMalloc(1);
  EXPECT_NO_THROW(telemetry.counterAdd("test.should-fail-labeled-counter", 1, labels));
  test::FailNextMalloc(1);
  EXPECT_NO_THROW(telemetry.gauge("test.should-fail-labeled-gauge", 1, labels));
  test::FailNextMalloc(1);
  EXPECT_NO_THROW(telemetry.histogram("test.should-fail-labeled-histogram", 1.0, labels));
  test::FailNextMalloc(1);
  EXPECT_NO_THROW(telemetry.timing("test.should-fail-labeled-timing", std::chrono::milliseconds(100), labels));

  // The counters are exported at the flush: make the creation of the OpenTelemetry counter fail
  telemetry.counterAdd("test.should-fail-at-flush", 1);
  test::FailNextMalloc(1);
  EXPECT_NO_THROW(telemetry.flush());
}

#endif

#else

TEST(OpenTelemetryIntegration, ShouldThrowIfDisabledAndAsked) {
  TelemetryConfig cfg;
  cfg.otelEnabled = true;

  // Should always return false when OpenTelemetry is disabled at compile-time
  EXPECT_THROW(tracing::TelemetryContext{cfg}, std::invalid_argument);
}

#endif  // AERONET_ENABLE_OPENTELEMETRY
}  // namespace aeronet
