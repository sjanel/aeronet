#include <gtest/gtest.h>
#include <opentelemetry/proto/collector/metrics/v1/metrics_service.pb.h>
#include <opentelemetry/proto/collector/trace/v1/trace_service.pb.h>
#include <opentelemetry/proto/metrics/v1/metrics.pb.h>

#ifdef AERONET_POSIX
#include <netinet/in.h>
#include <sys/socket.h>
#elifdef AERONET_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <atomic>
#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/errno-throw.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/log.hpp"
#include "aeronet/metric-label.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/otlp_test_collector.hpp"
#include "aeronet/scoped-env-var.hpp"
#include "aeronet/socket.hpp"
#include "aeronet/telemetry-config.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/tracing/tracer.hpp"
#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/router.hpp"
#include "aeronet/websocket-endpoint.hpp"
#include "aeronet/websocket-handler.hpp"
#endif

using namespace std::chrono_literals;

namespace aeronet {

namespace {

// A collector that never answers: its listening socket never accepts, so the connections of the exporters stay in its
// backlog and an export only ends at the exporter timeout. Closing it resets these connections.
class UnresponsiveCollector {
 public:
  UnresponsiveCollector() : _listen(Socket::Type::Stream) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;  // ephemeral
    if (::bind(_listen.fd(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      ThrowSystemError("bind unresponsive collector socket");
    }
    if (::listen(_listen.fd(), 16) != 0) {
      ThrowSystemError("listen unresponsive collector socket");
    }
    socklen_t len = sizeof(addr);  // NOLINT(misc-include-cleaner)
    if (::getsockname(_listen.fd(), reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ThrowSystemError("getsockname for unresponsive collector");
    }
    _port = ntohs(addr.sin_port);
  }

  [[nodiscard]] std::string endpointForTraces() const {
    return "http://127.0.0.1:" + std::to_string(_port) + "/v1/traces";
  }

  void close() noexcept { _listen.close(); }

 private:
  Socket _listen;
  uint16_t _port{0};
};

bool SpansContainHttpRequest(const ::opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest& proto) {
  for (const auto& resourceSpan : proto.resource_spans()) {
    for (const auto& scopeSpan : resourceSpan.scope_spans()) {
      for (const auto& span : scopeSpan.spans()) {
        if (span.name() == "http.request") {
          return true;
        }
      }
    }
  }
  return false;
}

bool ResourceContainsService(const ::opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest& proto,
                             std::string_view serviceName) {
  for (const auto& resourceSpan : proto.resource_spans()) {
    for (const auto& attr : resourceSpan.resource().attributes()) {
      if (attr.key() == "service.name" && attr.value().string_value() == serviceName) {
        return true;
      }
    }
  }
  return false;
}

bool MetricsContainCounter(const ::opentelemetry::proto::collector::metrics::v1::ExportMetricsServiceRequest& proto,
                           std::string_view metricName) {
  using ::opentelemetry::proto::metrics::v1::NumberDataPoint;
  for (const auto& resourceMetric : proto.resource_metrics()) {
    for (const auto& scopeMetric : resourceMetric.scope_metrics()) {
      for (const auto& metric : scopeMetric.metrics()) {
        if (metric.name() != metricName || !metric.has_sum()) {
          continue;
        }
        for (const auto& point : metric.sum().data_points()) {
          switch (point.value_case()) {
            case NumberDataPoint::kAsInt:
              if (point.as_int() > 0) {
                return true;
              }
              break;
            case NumberDataPoint::kAsDouble:
              if (point.as_double() > 0.0) {
                return true;
              }
              break;
            default:
              break;
          }
        }
      }
    }
  }
  return false;
}

bool MetricsContainLabel(const ::opentelemetry::proto::collector::metrics::v1::ExportMetricsServiceRequest& proto,
                         std::string_view metricName, std::string_view key, std::string_view value) {
  const auto pointsContainLabel = [key, value](const auto& points) {
    for (const auto& point : points) {
      for (const auto& attribute : point.attributes()) {
        if (attribute.key() == key && attribute.value().string_value() == value) {
          return true;
        }
      }
    }
    return false;
  };

  for (const auto& resourceMetric : proto.resource_metrics()) {
    for (const auto& scopeMetric : resourceMetric.scope_metrics()) {
      for (const auto& metric : scopeMetric.metrics()) {
        if (metric.name() != metricName) {
          continue;
        }
        if ((metric.has_sum() && pointsContainLabel(metric.sum().data_points())) ||
            (metric.has_gauge() && pointsContainLabel(metric.gauge().data_points())) ||
            (metric.has_histogram() && pointsContainLabel(metric.histogram().data_points()))) {
          return true;
        }
      }
    }
  }
  return false;
}

// Value of the gauge of this name in proto, with the label key=value, or without labels when key is empty. A gauge is
// exported as a gauge with the OpenTelemetry ABI v2, and as an up-down counter (a non-monotonic sum) with the ABI v1.
// Returns -1 if absent.
int64_t ExportedGaugeValue(const ::opentelemetry::proto::collector::metrics::v1::ExportMetricsServiceRequest& proto,
                           std::string_view metricName, std::string_view key, std::string_view value) {
  const auto pointValue = [key, value](const auto& points) -> int64_t {
    for (const auto& point : points) {
      const bool matches = key.empty() ? point.attributes_size() == 0
                                       : point.attributes_size() == 1 && point.attributes(0).key() == key &&
                                             point.attributes(0).value().string_value() == value;
      if (matches) {
        return point.as_int();
      }
    }
    return -1;
  };

  for (const auto& resourceMetric : proto.resource_metrics()) {
    for (const auto& scopeMetric : resourceMetric.scope_metrics()) {
      for (const auto& metric : scopeMetric.metrics()) {
        if (metric.name() != metricName) {
          continue;
        }
        if (metric.has_gauge()) {
          return pointValue(metric.gauge().data_points());
        }
        if (metric.has_sum()) {
          return pointValue(metric.sum().data_points());
        }
      }
    }
  }
  return -1;
}

// Sum of the values of the first data point of the histogram of this name in proto, -1 if absent.
double ExportedHistogramSum(const ::opentelemetry::proto::collector::metrics::v1::ExportMetricsServiceRequest& proto,
                            std::string_view metricName) {
  for (const auto& resourceMetric : proto.resource_metrics()) {
    for (const auto& scopeMetric : resourceMetric.scope_metrics()) {
      for (const auto& metric : scopeMetric.metrics()) {
        if (metric.name() == metricName && metric.has_histogram() && metric.histogram().data_points_size() != 0) {
          return metric.histogram().data_points(0).sum();
        }
      }
    }
  }
  return -1;
}

}  // namespace

TEST(OpenTelemetryEndToEnd, EmitsTracesAndMetrics) {
  test::OtlpTestCollector collector;

  TelemetryConfig telemetryCfg;
  telemetryCfg.otelEnabled = true;
  telemetryCfg.withEndpoint(collector.endpointForTraces());
  telemetryCfg.withServiceName("aeronet-e2e");
  telemetryCfg.withSampleRate(1.0);
  telemetryCfg.addHttpHeader("x-test-auth", "otel-secret");
  telemetryCfg.exportInterval = std::chrono::milliseconds{200};  // Fast export for test
  telemetryCfg.exportTimeout = std::chrono::milliseconds{199};   // Must be < exportInterval

  HttpServerConfig serverCfg;
  serverCfg.withTelemetryConfig(telemetryCfg);
  serverCfg.enableKeepAlive = false;

  test::TestServer server(serverCfg);
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("otel-ok"); });

  const auto response = test::simpleGet(server.port(), "/otel");
  ASSERT_FALSE(response.empty());
  EXPECT_TRUE(response.contains("otel-ok"));

  // Collect requests until we have both trace and metrics exports or timeout. Both are exported periodically by
  // background threads, in any order: several metrics exports may come before the trace one.
  // The metric reader exports once as soon as it starts, then every exportInterval. When its thread starts late, this
  // first export may hold the metrics the server recorded before accepting the connection (maintenance gauges, events
  // processed) but not yet the accepted connection: wait for an export that contains it.
  test::CapturedOtlpRequest traceReq;
  bool traceCaptured = false;
  bool metricsCaptured = false;
  const auto deadline = std::chrono::steady_clock::now() + 3s;  // NOLINT(misc-include-cleaner)
  while ((!traceCaptured || !metricsCaptured) && std::chrono::steady_clock::now() < deadline) {
    try {
      auto req = collector.waitForRequest(500ms);  // NOLINT(misc-include-cleaner)
      if (req.path == "/v1/traces") {
        EXPECT_FALSE(traceCaptured) << "The single span should be exported once";
        traceReq = std::move(req);
        traceCaptured = true;
      } else if (req.path == "/v1/metrics" && !metricsCaptured) {
        ::opentelemetry::proto::collector::metrics::v1::ExportMetricsServiceRequest metricsProto;
        EXPECT_TRUE(metricsProto.ParseFromString(req.body));
        metricsCaptured = MetricsContainCounter(metricsProto, "aeronet.connections.accepted");
      }
    } catch (const std::exception&) {
      log::error("timed out waiting for a single request; loop and check overall deadline");
    }
  }

  ASSERT_TRUE(traceCaptured) << "Trace export not captured";
  EXPECT_TRUE(metricsCaptured) << "No metrics export with aeronet.connections.accepted captured";

  EXPECT_EQ(traceReq.method, "POST");
  EXPECT_EQ(traceReq.headerValue("x-test-auth"), "otel-secret");

  ::opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest traceProto;
  ASSERT_TRUE(traceProto.ParseFromString(traceReq.body));
  EXPECT_TRUE(SpansContainHttpRequest(traceProto));
  EXPECT_TRUE(ResourceContainsService(traceProto, "aeronet-e2e"));

  // The single span is exported once. Metrics are exported periodically, so later metrics exports may be pending.
  for (const auto& req : collector.drain()) {
    EXPECT_NE(req.path, "/v1/traces");
  }
}

// aeronet gives its encoded spans to the OTLP HTTP client of opentelemetry-cpp as bytes, which its JSON conversion
// would skip: the traces are sent in protobuf whatever the protocol asked by the environment.
TEST(OpenTelemetryEndToEnd, TracesAreSentInProtobufWhenJsonIsAsked) {
  const test::ScopedEnvVar tracesProtocol("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", "http/json");
  test::OtlpTestCollector collector;

  TelemetryConfig telemetryCfg;
  telemetryCfg.otelEnabled = true;
  telemetryCfg.withEndpoint(collector.endpointForTraces());
  telemetryCfg.withServiceName("aeronet-e2e-json");
  telemetryCfg.exportInterval = 50ms;
  telemetryCfg.exportTimeout = 49ms;

  HttpServerConfig serverCfg;
  serverCfg.withTelemetryConfig(telemetryCfg);
  serverCfg.enableKeepAlive = false;

  test::TestServer server(serverCfg);
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("otel-ok"); });
  EXPECT_TRUE(test::simpleGet(server.port(), "/otel").contains("otel-ok"));

  test::CapturedOtlpRequest traceReq;
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (traceReq.path.empty() && std::chrono::steady_clock::now() < deadline) {
    try {
      auto req = collector.waitForRequest(500ms);
      if (req.path == "/v1/traces") {
        traceReq = std::move(req);
      }
    } catch (const std::exception&) {
      log::error("timed out waiting for a single request; loop and check overall deadline");
    }
  }
  ASSERT_EQ(traceReq.path, "/v1/traces") << "Trace export not captured";
  EXPECT_EQ(traceReq.headerValue("content-type"), "application/x-protobuf");
  ::opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest traceProto;
  ASSERT_TRUE(traceProto.ParseFromString(traceReq.body));
  EXPECT_TRUE(SpansContainHttpRequest(traceProto));
  EXPECT_TRUE(ResourceContainsService(traceProto, "aeronet-e2e-json"));
}

// A collector rejecting some spans answers with a partial success, logged by the exporter.
TEST(OpenTelemetryEndToEnd, TraceExportPartialSuccess) {
  ::opentelemetry::proto::collector::trace::v1::ExportTraceServiceResponse partialSuccess;
  partialSuccess.mutable_partial_success()->set_rejected_spans(1);
  partialSuccess.mutable_partial_success()->set_error_message("rejected by the test collector");
  std::atomic<int> nbTraceExports{0};
  test::TestServer collector(HttpServerConfig{});
  collector.router().setDefault(
      [response = partialSuccess.SerializeAsString(), &nbTraceExports](const HttpRequestView& req) {
        if (req.path() == "/v1/traces") {
          nbTraceExports.fetch_add(1);
        }
        return HttpResponse(http::StatusCodeOK, std::string_view{response}, "application/x-protobuf");
      });

  TelemetryConfig telemetryCfg;
  telemetryCfg.otelEnabled = true;
  telemetryCfg.withEndpoint("http://127.0.0.1:" + std::to_string(collector.port()) + "/v1/traces");
  {
    HttpServerConfig serverCfg;
    serverCfg.withTelemetryConfig(telemetryCfg);
    serverCfg.enableKeepAlive = false;
    test::TestServer server(serverCfg);
    server.router().setDefault([](const HttpRequestView&) { return HttpResponse("otel-ok"); });
    EXPECT_TRUE(test::simpleGet(server.port(), "/otel").contains("otel-ok"));
  }  // The destruction of the server exports its span.
  EXPECT_EQ(nbTraceExports.load(), 1);
}

TEST(OpenTelemetryEndToEnd, EmitsPerMeasurementLabels) {
  test::OtlpTestCollector collector;

  TelemetryConfig cfg;
  cfg.otelEnabled = true;
  cfg.withEndpoint(collector.endpointForTraces());
  cfg.withServiceName("aeronet-label-e2e");
  cfg.exportInterval = 50ms;
  cfg.exportTimeout = 49ms;

  tracing::TelemetryContext telemetry(cfg);
  const MetricLabel labels[]{
      {"protocol", "h2"},
      {"frame.type", "headers"},
  };
  telemetry.counterAdd("aeronet.test.labeled", 1UL, labels);
  telemetry.gauge("aeronet.test.labeled_gauge", 2, labels);
  telemetry.histogram("aeronet.test.labeled_histogram", 3.0, labels);
  telemetry.timing("aeronet.test.labeled_timing", 4ms, labels);
  telemetry.flush();

  bool counterProtocolFound = false;
  bool counterFrameTypeFound = false;
  bool gaugeFound = false;
  bool histogramFound = false;
  bool timingFound = false;
  const auto deadline = std::chrono::steady_clock::now() + 2s;  // NOLINT(misc-include-cleaner)
  while (!(counterProtocolFound && counterFrameTypeFound && gaugeFound && histogramFound && timingFound) &&
         std::chrono::steady_clock::now() < deadline) {
    try {
      const auto request = collector.waitForRequest(250ms);
      if (request.path != "/v1/metrics") {
        continue;
      }

      ::opentelemetry::proto::collector::metrics::v1::ExportMetricsServiceRequest proto;
      ASSERT_TRUE(proto.ParseFromString(request.body));
      counterProtocolFound |= MetricsContainLabel(proto, "aeronet.test.labeled", "protocol", "h2");
      counterFrameTypeFound |= MetricsContainLabel(proto, "aeronet.test.labeled", "frame.type", "headers");
      gaugeFound |= MetricsContainLabel(proto, "aeronet.test.labeled_gauge", "protocol", "h2");
      histogramFound |= MetricsContainLabel(proto, "aeronet.test.labeled_histogram", "protocol", "h2");
      timingFound |= MetricsContainLabel(proto, "aeronet.test.labeled_timing", "protocol", "h2");
    } catch (const std::exception& ex) {
      // Periodic exports are asynchronous. Keep polling until the overall deadline.
      log::warn("timed out waiting for a single request; loop and check overall deadline: {}", ex.what());
    }
  }

  EXPECT_TRUE(counterProtocolFound);
  EXPECT_TRUE(counterFrameTypeFound);
  EXPECT_TRUE(gaugeFound);
  EXPECT_TRUE(histogramFound);
  EXPECT_TRUE(timingFound);
}

// A gauge exports its last value, per label set, whatever the OpenTelemetry ABI.
TEST(OpenTelemetryEndToEnd, GaugesExportTheirLastValue) {
  test::OtlpTestCollector collector;

  TelemetryConfig cfg;
  cfg.otelEnabled = true;
  cfg.withEndpoint(collector.endpointForTraces());
  cfg.withServiceName("aeronet-gauge-e2e");
  cfg.exportInterval = 50ms;
  cfg.exportTimeout = 49ms;

  tracing::TelemetryContext telemetry(cfg);
  const MetricLabel h2[]{{"protocol", "h2"}};
  const MetricLabel h1[]{{"protocol", "http/1.1"}};
  for (const int64_t value : {5, 12, 3}) {
    telemetry.gauge("aeronet.test.last_gauge", value);
  }
  for (const int64_t value : {7, 2}) {
    telemetry.gauge("aeronet.test.last_gauge", value, h2);
  }
  for (const int64_t value : {9, 0, 4}) {
    telemetry.gauge("aeronet.test.last_gauge", value, h1);
  }
  telemetry.timing("aeronet.test.last_timing", 40ms);
  telemetry.timing("aeronet.test.last_timing", 25ms);

  // An export may happen in the middle of the updates above: wait for one with all the last values.
  int64_t noLabelValue = -1;
  int64_t h2Value = -1;
  int64_t h1Value = -1;
  int64_t timingValue = -1;
  const auto hasLastValues = [&] { return noLabelValue == 3 && h2Value == 2 && h1Value == 4 && timingValue == 25; };
  const auto deadline = std::chrono::steady_clock::now() + 2s;  // NOLINT(misc-include-cleaner)
  while (!hasLastValues() && std::chrono::steady_clock::now() < deadline) {
    try {
      const auto request = collector.waitForRequest(250ms);
      if (request.path != "/v1/metrics") {
        continue;
      }

      ::opentelemetry::proto::collector::metrics::v1::ExportMetricsServiceRequest proto;
      ASSERT_TRUE(proto.ParseFromString(request.body));
      noLabelValue = ExportedGaugeValue(proto, "aeronet.test.last_gauge", "", "");
      h2Value = ExportedGaugeValue(proto, "aeronet.test.last_gauge", "protocol", "h2");
      h1Value = ExportedGaugeValue(proto, "aeronet.test.last_gauge", "protocol", "http/1.1");
      timingValue = ExportedGaugeValue(proto, "aeronet.test.last_timing", "", "");
    } catch (const std::exception& ex) {
      // Periodic exports are asynchronous. Keep polling until the overall deadline.
      log::warn("timed out waiting for a single request; loop and check overall deadline: {}", ex.what());
    }
  }

  EXPECT_EQ(noLabelValue, 3);
  EXPECT_EQ(h2Value, 2);
  EXPECT_EQ(h1Value, 4);
  EXPECT_EQ(timingValue, 25);
}

// std::chrono::milliseconds::max() never exports the metrics periodically, and an export timeout as long never drops
// them: they are exported at the destruction of the context.
TEST(OpenTelemetryEndToEnd, LongestExportIntervalExportsMetricsAtTheDestruction) {
  test::OtlpTestCollector collector;

  TelemetryConfig cfg;
  cfg.otelEnabled = true;
  cfg.withEndpoint(collector.endpointForTraces());
  cfg.withServiceName("aeronet-longest-export-interval-e2e");
  cfg.exportInterval = std::chrono::milliseconds::max();

  for (const std::chrono::milliseconds exportTimeout : {5000ms, std::chrono::milliseconds::max() - 1ms}) {
    SCOPED_TRACE(exportTimeout.count());
    cfg.exportTimeout = exportTimeout;
    cfg.validate();

    {
      tracing::TelemetryContext telemetry(cfg);
      telemetry.gauge("aeronet.test.longest_interval", 5);
      std::this_thread::sleep_for(100ms);
      // The metric reader exports once as soon as it starts, before or after the update above.
      EXPECT_LE(collector.drain().size(), 1U);
    }

    const auto lastExports = collector.drain();
    ASSERT_FALSE(lastExports.empty());
    ::opentelemetry::proto::collector::metrics::v1::ExportMetricsServiceRequest proto;
    ASSERT_TRUE(proto.ParseFromString(lastExports.back().body));
    EXPECT_EQ(ExportedGaugeValue(proto, "aeronet.test.longest_interval", "", ""), 5);
  }
}

// The name of a metric only needs to remain valid until the call returns: here, all the names are written in the same
// buffer.
TEST(OpenTelemetryEndToEnd, MetricNamesMayBeTemporary) {
  test::OtlpTestCollector collector;

  TelemetryConfig cfg;
  cfg.otelEnabled = true;
  cfg.withEndpoint(collector.endpointForTraces());
  cfg.withServiceName("aeronet-metric-names-e2e");
  cfg.exportInterval = 50ms;
  cfg.exportTimeout = 49ms;

  static constexpr int kFirstIdx = 10;  // all the names have the same size
  static constexpr int kEndIdx = 100;
  static constexpr int kLastRound = 2;
  static constexpr std::string_view kGaugePrefix = "aeronet.test.temporary_gauge_";
  static constexpr std::string_view kHistogramPrefix = "aeronet.test.temporary_histogram_";

  tracing::TelemetryContext telemetry(cfg);
  std::string gaugeName;
  std::string histogramName;
  for (int round = 1; round <= kLastRound; ++round) {
    for (int idx = kFirstIdx; idx < kEndIdx; ++idx) {
      gaugeName.assign(kGaugePrefix).append(std::to_string(idx));
      histogramName.assign(kHistogramPrefix).append(std::to_string(idx));
      telemetry.gauge(gaugeName, (round * 1000) + idx);
      telemetry.histogram(histogramName, idx);
    }
  }

  // Number of gauges with their own last value, and of histograms with all their own values, in an export.
  int nbGauges = 0;
  int nbHistograms = 0;
  const auto deadline = std::chrono::steady_clock::now() + 2s;  // NOLINT(misc-include-cleaner)
  while ((nbGauges != kEndIdx - kFirstIdx || nbHistograms != kEndIdx - kFirstIdx) &&
         std::chrono::steady_clock::now() < deadline) {
    try {
      const auto request = collector.waitForRequest(250ms);
      if (request.path != "/v1/metrics") {
        continue;
      }

      ::opentelemetry::proto::collector::metrics::v1::ExportMetricsServiceRequest proto;
      ASSERT_TRUE(proto.ParseFromString(request.body));
      nbGauges = 0;
      nbHistograms = 0;
      for (int idx = kFirstIdx; idx < kEndIdx; ++idx) {
        gaugeName.assign(kGaugePrefix).append(std::to_string(idx));
        histogramName.assign(kHistogramPrefix).append(std::to_string(idx));
        if (ExportedGaugeValue(proto, gaugeName, "", "") == (kLastRound * 1000) + idx) {
          ++nbGauges;
        }
        if (ExportedHistogramSum(proto, histogramName) == kLastRound * idx) {
          ++nbHistograms;
        }
      }
    } catch (const std::exception& ex) {
      // Periodic exports are asynchronous. Keep polling until the overall deadline.
      log::warn("timed out waiting for a single request; loop and check overall deadline: {}", ex.what());
    }
  }

  EXPECT_EQ(nbGauges, kEndIdx - kFirstIdx);
  EXPECT_EQ(nbHistograms, kEndIdx - kFirstIdx);
}

TEST(OpenTelemetryEndToEnd, EmitsMiddlewareSpanAttributes) {
  test::OtlpTestCollector collector;

  TelemetryConfig telemetryCfg;
  telemetryCfg.otelEnabled = true;
  telemetryCfg.withEndpoint(collector.endpointForTraces());
  telemetryCfg.withServiceName("aeronet-mw-e2e");
  telemetryCfg.withSampleRate(1.0);
  telemetryCfg.exportInterval = std::chrono::milliseconds{200};
  telemetryCfg.exportTimeout = std::chrono::milliseconds{199};

  HttpServerConfig serverCfg;
  serverCfg.withTelemetryConfig(telemetryCfg);
  serverCfg.enableKeepAlive = false;

  test::TestServer server(serverCfg);
  server.router().addRequestMiddleware([](HttpRequestView& req) {
    return req.path() == "/refused" ? MiddlewareResult::ShortCircuit(HttpResponse(http::StatusCodeForbidden))
                                    : MiddlewareResult::Continue();
  });
  server.router().addResponseMiddleware([](const HttpRequestView&, HttpResponse&) {});
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("mw-ok"); });

  const auto response = test::simpleGet(server.port(), "/mw");
  ASSERT_FALSE(response.empty());
  ASSERT_TRUE(test::simpleGet(server.port(), "/refused").starts_with("HTTP/1.1 403"));

  // The spans of the request and response middleware of both requests.
  int nbMiddlewareSpans = 0;
  int nbShortCircuits = 0;
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (nbMiddlewareSpans < 4 && std::chrono::steady_clock::now() < deadline) {
    try {
      auto req = collector.waitForRequest(500ms);
      if (req.path != "/v1/traces") {
        continue;
      }
      ::opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest proto;
      ASSERT_TRUE(proto.ParseFromString(req.body));
      for (const auto& rs : proto.resource_spans()) {
        for (const auto& ss : rs.scope_spans()) {
          for (const auto& span : ss.spans()) {
            if (span.name() == "aeronet.middleware") {
              ++nbMiddlewareSpans;
              for (const auto& attribute : span.attributes()) {
                if (attribute.key() == "aeronet.middleware.short_circuit") {
                  nbShortCircuits += static_cast<int>(attribute.value().int_value());
                }
              }
            }
          }
        }
      }
    } catch (const std::exception&) { /* keep polling */
      log::error("caught exception in ttest EmitsMiddlewareSpanAttributes");
    }
  }
  EXPECT_EQ(nbMiddlewareSpans, 4);
  EXPECT_EQ(nbShortCircuits, 1);
}

// A request whose head is received in several reads has one span, with its attributes. A rejected head has none.
TEST(OpenTelemetryEndToEnd, OneSpanPerRequestWhateverTheReadsOfItsHead) {
  test::OtlpTestCollector collector;

  TelemetryConfig telemetryCfg;
  telemetryCfg.otelEnabled = true;
  telemetryCfg.withEndpoint(collector.endpointForTraces());
  telemetryCfg.withServiceName("aeronet-split-head-e2e");
  telemetryCfg.withSampleRate(1.0);
  telemetryCfg.exportInterval = std::chrono::milliseconds{100};
  telemetryCfg.exportTimeout = std::chrono::milliseconds{99};

  HttpServerConfig serverCfg;
  serverCfg.withTelemetryConfig(telemetryCfg);

  test::TestServer server(serverCfg);
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("split-ok"); });

  {
    test::ClientConnection cnx(server.port());
    for (std::string_view part : {"GET /split HTTP/1.1\r\n", "host: x\r\n", "connection: close\r\n\r\n"}) {
      test::sendAll(cnx.fd(), part);
      std::this_thread::sleep_for(30ms);  // each part is a read of its own
    }
    EXPECT_TRUE(test::recvUntilClosed(cnx.fd()).ends_with("split-ok"));
  }
  {
    test::ClientConnection cnx(server.port());
    test::sendAll(cnx.fd(), "GET /bad HTTP/1.1\r\nhost: x\r\nbad header\r\n\r\n");
    EXPECT_TRUE(test::recvUntilClosed(cnx.fd()).starts_with("HTTP/1.1 400"));
  }

  // Several export intervals: the spans of both requests, if any, are exported meanwhile.
  int nbRequestSpans = 0;
  int nbSpansWithMethod = 0;
  int nbSpansWithStatus = 0;
  int nbSpansWithDuration = 0;
  std::string scheme;
  for (const auto deadline = std::chrono::steady_clock::now() + 600ms; std::chrono::steady_clock::now() < deadline;) {
    try {
      const auto req = collector.waitForRequest(100ms);
      if (req.path != "/v1/traces") {
        continue;
      }
      ::opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest proto;
      ASSERT_TRUE(proto.ParseFromString(req.body));
      for (const auto& rs : proto.resource_spans()) {
        for (const auto& ss : rs.scope_spans()) {
          for (const auto& span : ss.spans()) {
            if (span.name() != "http.request") {
              continue;
            }
            ++nbRequestSpans;
            for (const auto& attr : span.attributes()) {
              if (attr.key() == "http.method" && attr.value().string_value() == "GET") {
                ++nbSpansWithMethod;
              } else if (attr.key() == "http.status_code" && attr.value().int_value() == 200) {
                ++nbSpansWithStatus;
              } else if (attr.key() == "http.duration_us") {
                ++nbSpansWithDuration;
              } else if (attr.key() == "http.scheme") {
                scheme = attr.value().string_value();
              }
            }
          }
        }
      }
    } catch (const std::exception&) {
      // Periodic exports are asynchronous: keep polling until the deadline.
      log::error("timed out waiting for a single request; loop and check overall deadline");
    }
  }
  EXPECT_EQ(nbRequestSpans, 1);
  EXPECT_EQ(nbSpansWithMethod, 1);
  EXPECT_EQ(nbSpansWithStatus, 1);
  EXPECT_EQ(scheme, "http");
  // The duration of a request is the one of its span.
  EXPECT_EQ(nbSpansWithDuration, 0);
}

// The span of a request whose client leaves before its end (here in the middle of its body) ends with its connection,
// without status code. It ended once another connection reused the connection state, its duration covering the wait.
TEST(OpenTelemetryEndToEnd, SpanOfAnAbortedRequestEndsWithItsConnection) {
  test::OtlpTestCollector collector;

  TelemetryConfig telemetryCfg;
  telemetryCfg.otelEnabled = true;
  telemetryCfg.withEndpoint(collector.endpointForTraces());
  telemetryCfg.withServiceName("aeronet-aborted-request-e2e");
  telemetryCfg.withSampleRate(1.0);
  telemetryCfg.exportInterval = std::chrono::milliseconds{100};
  telemetryCfg.exportTimeout = std::chrono::milliseconds{99};

  HttpServerConfig serverCfg;
  serverCfg.withTelemetryConfig(telemetryCfg);

  test::TestServer server(serverCfg);
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("never"); });

  {
    test::ClientConnection cnx(server.port());
    test::sendAll(cnx.fd(), "POST /aborted HTTP/1.1\r\nhost: x\r\ncontent-length: 100\r\n\r\npartial");
    std::this_thread::sleep_for(50ms);  // the server received the head
  }

  // No other request: the span is exported once the server handled the close.
  int nbAbortedSpans = 0;
  bool hasStatus = false;
  uint64_t durationNs = 0;
  for (const auto deadline = std::chrono::steady_clock::now() + 1500ms;
       nbAbortedSpans == 0 && std::chrono::steady_clock::now() < deadline;) {
    try {
      const auto req = collector.waitForRequest(100ms);
      if (req.path != "/v1/traces") {
        continue;
      }
      ::opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest proto;
      ASSERT_TRUE(proto.ParseFromString(req.body));
      for (const auto& rs : proto.resource_spans()) {
        for (const auto& ss : rs.scope_spans()) {
          for (const auto& span : ss.spans()) {
            bool aborted = false;
            bool spanHasStatus = false;
            for (const auto& attr : span.attributes()) {
              aborted = aborted || (attr.key() == "http.target" && attr.value().string_value() == "/aborted");
              spanHasStatus = spanHasStatus || attr.key() == "http.status_code";
            }
            if (span.name() == "http.request" && aborted) {
              ++nbAbortedSpans;
              hasStatus = spanHasStatus;
              durationNs = span.end_time_unix_nano() - span.start_time_unix_nano();
            }
          }
        }
      }
    } catch (const std::exception&) {
      log::error("periodic exports are asynchronous: keep polling until the deadline.");
    }
  }
  EXPECT_EQ(nbAbortedSpans, 1);
  EXPECT_FALSE(hasStatus);
  EXPECT_LT(durationNs, 1000000000ULL);
}

#ifdef AERONET_ENABLE_WEBSOCKET
// The span of an accepted WebSocket upgrade ends with its 101 response. It stayed open for the life of the WebSocket
// connection, ended without status code when the connection ended.
TEST(OpenTelemetryEndToEnd, SpanOfAWebSocketUpgradeEndsWithIts101) {
  test::OtlpTestCollector collector;

  TelemetryConfig telemetryCfg;
  telemetryCfg.otelEnabled = true;
  telemetryCfg.withEndpoint(collector.endpointForTraces());
  telemetryCfg.withServiceName("aeronet-websocket-upgrade-e2e");
  telemetryCfg.withSampleRate(1.0);
  telemetryCfg.exportInterval = std::chrono::milliseconds{100};
  telemetryCfg.exportTimeout = std::chrono::milliseconds{99};

  HttpServerConfig serverCfg;
  serverCfg.withTelemetryConfig(telemetryCfg);

  test::TestServer server(serverCfg);
  server.postRouterUpdate([](Router& router) {
    router.setWebSocket("/ws", WebSocketEndpoint::WithCallbacks(websocket::WebSocketCallbacks{}));
  });

  // The WebSocket connection stays open while the spans are exported.
  test::ClientConnection cnx(server.port());
  test::sendAll(cnx.fd(),
                "GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
  test::setRecvTimeout(cnx.fd(), 1s);
  ASSERT_TRUE(test::RecvHead(cnx.fd()).starts_with("HTTP/1.1 101"));

  int nbUpgradeSpans = 0;
  int64_t status = 0;
  for (const auto deadline = std::chrono::steady_clock::now() + 1500ms;
       nbUpgradeSpans == 0 && std::chrono::steady_clock::now() < deadline;) {
    try {
      const auto req = collector.waitForRequest(100ms);
      if (req.path != "/v1/traces") {
        continue;
      }
      ::opentelemetry::proto::collector::trace::v1::ExportTraceServiceRequest proto;
      ASSERT_TRUE(proto.ParseFromString(req.body));
      for (const auto& rs : proto.resource_spans()) {
        for (const auto& ss : rs.scope_spans()) {
          for (const auto& span : ss.spans()) {
            bool isUpgrade = false;
            int64_t spanStatus = 0;
            for (const auto& attr : span.attributes()) {
              isUpgrade = isUpgrade || (attr.key() == "http.target" && attr.value().string_value() == "/ws");
              if (attr.key() == "http.status_code") {
                spanStatus = attr.value().int_value();
              }
            }
            if (span.name() == "http.request" && isUpgrade) {
              ++nbUpgradeSpans;
              status = spanStatus;
            }
          }
        }
      }
    } catch (const std::exception&) {
      log::error("periodic exports are asynchronous: keep polling until the deadline.");
    }
  }
  EXPECT_EQ(nbUpgradeSpans, 1);
  EXPECT_EQ(status, http::StatusCodeSwitchingProtocols);
}
#endif

// Spans end on the event loop thread. Exporting them there would stall all the connections of the server until the
// collector answers - here until the exporter timeout (10 s by default) after each request.
TEST(OpenTelemetryEndToEnd, UnresponsiveCollectorDoesNotDelayRequests) {
  UnresponsiveCollector collector;

  TelemetryConfig telemetryCfg;
  telemetryCfg.otelEnabled = true;
  telemetryCfg.withEndpoint(collector.endpointForTraces());

  HttpServerConfig serverCfg;
  serverCfg.withTelemetryConfig(telemetryCfg);
  serverCfg.enableKeepAlive = false;

  test::TestServer server(serverCfg);
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("otel-ok"); });

  const auto start = std::chrono::steady_clock::now();
  for (int requestPos = 0; requestPos < 3; ++requestPos) {
    EXPECT_TRUE(test::simpleGet(server.port(), "/otel").contains("otel-ok"));
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);

  // Reset the connections of the exporters before the server flushes its telemetry on destruction, which would
  // otherwise wait for the exporter timeouts.
  collector.close();
}

}  // namespace aeronet