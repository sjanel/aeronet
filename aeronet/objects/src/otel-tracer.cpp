#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/sdk/resource/resource.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/dogstatsd.hpp"
#include "aeronet/log.hpp"
#include "aeronet/metric-label.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/telemetry-config.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "counter-accumulator.hpp"
#include "dogstatsd-metrics.hpp"
#include "otlp-span-export.hpp"
#include "span-recorder.hpp"
#include "span-sampler.hpp"

// Detect metrics SDK support for MeterProvider
#if __has_include(<opentelemetry/sdk/metrics/meter_provider.h>)
#define AERONET_HAVE_METRICS_SDK 1
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/sdk/metrics/aggregation/aggregation_config.h>
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader_options.h>
#include <opentelemetry/sdk/metrics/instruments.h>
#include <opentelemetry/sdk/metrics/meter_provider.h>
#include <opentelemetry/sdk/metrics/metric_reader.h>
#include <opentelemetry/sdk/metrics/view/instrument_selector_factory.h>
#include <opentelemetry/sdk/metrics/view/meter_selector_factory.h>
#include <opentelemetry/sdk/metrics/view/view.h>
#include <opentelemetry/sdk/metrics/view/view_registry.h>
#include <opentelemetry/version.h>  // needed for OPENTELEMETRY_ABI_VERSION_NO NOLINT(misc-include-cleaner)

#include "aeronet/city-hash.hpp"
#include "aeronet/hash-map.hpp"
#include "otel-metric-labels.hpp"
#if OPENTELEMETRY_ABI_VERSION_NO < 2
#include <opentelemetry/context/context.h>

#include "gauge-deltas.hpp"
#endif
#endif

// Detect OTLP metrics exporter
#if __has_include(<opentelemetry/exporters/otlp/otlp_http_metric_exporter.h>)
#define AERONET_HAVE_OTLP_METRICS 1
#include <opentelemetry/exporters/otlp/otlp_http_metric_exporter.h>
#include <opentelemetry/exporters/otlp/otlp_http_metric_exporter_options.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader.h>
#if OPENTELEMETRY_VERSION_MAJOR == 1 && OPENTELEMETRY_VERSION_MINOR < 29
#include <opentelemetry/sdk/common/exporter_utils.h>
#include <opentelemetry/sdk/metrics/export/metric_producer.h>
#include <opentelemetry/sdk/metrics/push_metric_exporter.h>
#endif
#endif

namespace aeronet::tracing {

namespace {

inline auto OtelSv(std::string_view sv) { return opentelemetry::nostd::string_view(sv.data(), sv.size()); }

opentelemetry::sdk::resource::Resource buildTelemetryResource(const TelemetryConfig& cfg) {
  if (cfg.serviceName().empty()) {
    log::warn("Telemetry service name is empty; using default resource attributes");
    return opentelemetry::sdk::resource::Resource::Create({});
  }
  return opentelemetry::sdk::resource::Resource::Create({{"service.name", std::string(cfg.serviceName())}});
}

#ifdef AERONET_HAVE_METRICS_SDK
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
using OtelGauge = opentelemetry::metrics::Gauge<int64_t>;
#else
// The ABI v1 - the default one of opentelemetry-cpp, built by vcpkg, Conan and the system packages - has no synchronous
// gauge: see GaugeDeltas.
using OtelGauge = opentelemetry::metrics::UpDownCounter<int64_t>;
#endif
#endif

#if defined(AERONET_HAVE_METRICS_SDK) && defined(AERONET_HAVE_OTLP_METRICS)
// The OTLP endpoint of the metrics, from the one of the traces: /v1/traces becomes /v1/metrics, which is added to an
// endpoint without it.
std::string MetricsEndpoint(std::string_view tracesEndpoint) {
  static constexpr std::string_view kTracesPath = "/v1/traces";
  static constexpr std::string_view kMetricsPath = "/v1/metrics";

  std::string endpoint(tracesEndpoint);
  if (const auto tracesPos = endpoint.find(kTracesPath); tracesPos != std::string::npos) {
    endpoint.replace(tracesPos, kTracesPath.size(), kMetricsPath);
  } else {
    endpoint.append(kMetricsPath.substr(endpoint.ends_with('/') ? 1U : 0U));
  }
  return endpoint;
}

// Longest export interval given to the SDK: 100 years, never reached. The SDK converts it and the export timeout to
// nanoseconds, which overflow from 292 years: it would export in a loop, or drop each export as timed out.
constexpr std::chrono::milliseconds kMaxExportInterval = std::chrono::hours{24 * 365 * 100};

#if OPENTELEMETRY_VERSION_MAJOR == 1 && OPENTELEMETRY_VERSION_MINOR < 29
// Before opentelemetry-cpp 1.29, the periodic reader drops at its shutdown the metrics recorded since its last export:
// this exporter collects and exports them when the reader shuts it down. The thread of the reader has ended by then, so
// this last export is never concurrent with a periodic one, which the exporters do not support.
class LastExportAtShutdown final : public opentelemetry::sdk::metrics::PushMetricExporter {
 public:
  explicit LastExportAtShutdown(std::unique_ptr<opentelemetry::sdk::metrics::PushMetricExporter> exporter)
      : _exporter(std::move(exporter)) {}

  // The reader owning this exporter, to set before it starts.
  void setReader(opentelemetry::sdk::metrics::MetricReader& reader) noexcept { _pReader = &reader; }

  opentelemetry::sdk::common::ExportResult Export(
      const opentelemetry::sdk::metrics::ResourceMetrics& data) noexcept override {
    return _exporter->Export(data);
  }

  [[nodiscard]] opentelemetry::sdk::metrics::AggregationTemporality GetAggregationTemporality(
      opentelemetry::sdk::metrics::InstrumentType instrumentType) const noexcept override {
    return _exporter->GetAggregationTemporality(instrumentType);
  }

  bool ForceFlush(std::chrono::microseconds timeout) noexcept override { return _exporter->ForceFlush(timeout); }

  bool Shutdown(std::chrono::microseconds timeout) noexcept override {
    assert(_pReader != nullptr);
    const bool exported = _pReader->Collect([this](opentelemetry::sdk::metrics::ResourceMetrics& data) {
      return _exporter->Export(data) == opentelemetry::sdk::common::ExportResult::kSuccess;
    });
    return _exporter->Shutdown(timeout) && exported;
  }

 private:
  std::unique_ptr<opentelemetry::sdk::metrics::PushMetricExporter> _exporter;
  opentelemetry::sdk::metrics::MetricReader* _pReader{nullptr};
};
#endif

// Exports the metrics over OTLP HTTP every cfg.exportInterval, from a thread of its own, and at its shutdown.
std::shared_ptr<opentelemetry::sdk::metrics::MetricReader> MakeOtlpMetricReader(const TelemetryConfig& cfg) {
  opentelemetry::exporter::otlp::OtlpHttpMetricExporterOptions exporterOpts;
  if (!cfg.endpoint().empty()) {
    exporterOpts.url = MetricsEndpoint(cfg.endpoint());
    log::info("Initializing OTLP HTTP metrics exporter with endpoint: {}", exporterOpts.url);
  }
  exporterOpts.http_headers = detail::MakeOtlpHeaders(cfg);

  opentelemetry::sdk::metrics::PeriodicExportingMetricReaderOptions readerOpts;
  readerOpts.export_interval_millis = std::min(cfg.exportInterval, kMaxExportInterval);
  // Still less than the interval: the SDK would replace both with its defaults.
  readerOpts.export_timeout_millis = std::min(cfg.exportTimeout, kMaxExportInterval - std::chrono::milliseconds{1});

  auto exporter = std::make_unique<opentelemetry::exporter::otlp::OtlpHttpMetricExporter>(exporterOpts);
#if OPENTELEMETRY_VERSION_MAJOR == 1 && OPENTELEMETRY_VERSION_MINOR < 29
  auto lastExporter = std::make_unique<LastExportAtShutdown>(std::move(exporter));
  LastExportAtShutdown& lastExporterRef = *lastExporter;
  auto reader =
      std::make_shared<opentelemetry::sdk::metrics::PeriodicExportingMetricReader>(std::move(lastExporter), readerOpts);
  lastExporterRef.setReader(*reader);
  return reader;
#else
  return std::make_shared<opentelemetry::sdk::metrics::PeriodicExportingMetricReader>(std::move(exporter), readerOpts);
#endif
}

// One view per histogram of cfg.histogramBuckets(), with its bucket boundaries.
std::unique_ptr<opentelemetry::sdk::metrics::ViewRegistry> MakeHistogramViews(const TelemetryConfig& cfg) {
  auto viewRegistry = std::make_unique<opentelemetry::sdk::metrics::ViewRegistry>();
  for (const auto& [metricName, boundaries] : cfg.histogramBuckets()) {
    auto histogramCfg = std::make_shared<opentelemetry::sdk::metrics::HistogramAggregationConfig>();
    histogramCfg->boundaries_.assign(boundaries.begin(), boundaries.end());

    std::string metricNameStr(metricName);

    auto instrumentSelector = opentelemetry::sdk::metrics::InstrumentSelectorFactory::Create(
        opentelemetry::sdk::metrics::InstrumentType::kHistogram, metricNameStr, "");
    auto meterSelector = opentelemetry::sdk::metrics::MeterSelectorFactory::Create("aeronet", AERONET_VERSION_STR, "");

    auto view = std::make_unique<opentelemetry::sdk::metrics::View>(
        metricNameStr, /*description=*/"", opentelemetry::sdk::metrics::AggregationType::kHistogram, histogramCfg);

    viewRegistry->AddView(std::move(instrumentSelector), std::move(meterSelector), std::move(view));
  }
  return viewRegistry;
}

std::unique_ptr<opentelemetry::sdk::metrics::MeterProvider> MakeMeterProvider(
    const TelemetryConfig& cfg, const opentelemetry::sdk::resource::Resource& resource) {
  auto meterProvider = std::make_unique<opentelemetry::sdk::metrics::MeterProvider>(MakeHistogramViews(cfg), resource);
  meterProvider->AddMetricReader(MakeOtlpMetricReader(cfg));
  return meterProvider;
}
#endif

// Seed of the span sampler and of the span ids: the contexts of a process draw different sequences.
uint64_t RandomSeed() {
  std::random_device randomDevice;
  return (static_cast<uint64_t>(randomDevice()) << 32U) ^ randomDevice();
}

}  // namespace

// TelemetryContext implementation details
class TelemetryContextImpl {
 public:
  explicit TelemetryContextImpl(const TelemetryConfig& cfg)
      : _spanSampler(cfg.sampleRate, RandomSeed()), _dogstatsd(cfg) {}

  TelemetryContextImpl(const TelemetryContextImpl&) = delete;
  TelemetryContextImpl(TelemetryContextImpl&&) = delete;
  TelemetryContextImpl& operator=(const TelemetryContextImpl&) = delete;
  TelemetryContextImpl& operator=(TelemetryContextImpl&&) = delete;

  ~TelemetryContextImpl() {
    flush();
#ifdef AERONET_HAVE_METRICS_SDK
    // The SDK may miss the end of its last export, and would then wait for the whole export interval.
    static constexpr std::chrono::seconds kMaxShutdownWait{10};
    if (_meterProvider && !_meterProvider->Shutdown(kMaxShutdownWait)) {
      log::warn("The metrics exporter did not confirm its last export");
    }
#endif
  }

  void flush() noexcept {
    _pendingCounters.flush([this](std::string_view name, uint64_t delta, MetricLabels labels) {
#ifdef AERONET_HAVE_METRICS_SDK
      recordInstrument(_counters, &opentelemetry::metrics::Meter::CreateUInt64Counter, name, labels,
                       [delta](auto& counter, const auto&... otelLabels) { counter.Add(delta, otelLabels...); });
#endif
      _dogstatsd.increment(name, delta, labels);
    });
    _dogstatsd.flush();
    if (_spanRecorder) {
      _spanRecorder->flush();
    }
  }

#ifdef AERONET_HAVE_METRICS_SDK
  void recordGauge(std::string_view name, int64_t value, MetricLabels labels) noexcept {
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
    recordInstrument(_gauges, &opentelemetry::metrics::Meter::CreateInt64Gauge, name, labels,
                     [value](auto& gauge, const auto&... otelLabels) { gauge.Record(value, otelLabels...); });
#else
    recordInstrument(_gauges, &opentelemetry::metrics::Meter::CreateInt64UpDownCounter, name, labels,
                     [this, name, value, labels](auto& gauge, const auto&... otelLabels) {
                       gauge.Add(_gaugeDeltas.update(name, labels, value), otelLabels...);
                     });
#endif
  }

  void recordHistogram(std::string_view name, double value, MetricLabels labels) noexcept {
    recordInstrument(_histograms, &opentelemetry::metrics::Meter::CreateDoubleHistogram, name, labels,
                     [value](auto& histogram, const auto&... otelLabels) {
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
                       histogram.Record(value, otelLabels...);
#else
                       // The ABI v1 only records a histogram value with an explicit context.
                       histogram.Record(value, otelLabels..., opentelemetry::context::Context{});
#endif
                     });
  }

  // Calls record() with the instrument of this name, made by 'create' the first time, followed by the labels as
  // OpenTelemetry attributes when there are some. No-op without meter.
  template <class Instruments, class CreateFn, class RecordFn>
  void recordInstrument(Instruments& instruments, CreateFn create, std::string_view name, MetricLabels labels,
                        RecordFn record) noexcept {
    if (!_meter) {
      return;
    }
    try {
      const auto [it, inserted] = instruments.try_emplace(name);
      if (inserted) {
        it->second = ((*_meter).*create)(OtelSv(name), "", "");
      }
      if (labels.empty()) {
        record(*it->second);
      } else {
        record(*it->second, detail::OtelMetricLabels(labels));
      }
    } catch (const std::exception& ex) {
      log::error("Failed to record metric '{}': {}", name, ex.what());
    }
  }
#endif

  // Applies TelemetryConfig::sampleRate before a span is created.
  detail::SpanSampler _spanSampler;

#ifdef AERONET_HAVE_METRICS_SDK
  std::unique_ptr<opentelemetry::sdk::metrics::MeterProvider> _meterProvider;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> _meter;
  // Keyed by views of the names stored in _pendingCounters.
  HashMap<std::string_view, opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>>, CityHash>
      _counters;
  // Keyed by copies of the names, which the caller may destroy after the call.
  HashMap<RawChars32, opentelemetry::nostd::unique_ptr<OtelGauge>, CityHash, std::equal_to<>> _gauges;
  HashMap<RawChars32, opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>, CityHash,
          std::equal_to<>>
      _histograms;
#if OPENTELEMETRY_ABI_VERSION_NO < 2
  detail::GaugeDeltas _gaugeDeltas;
#endif
#endif

  detail::CounterAccumulator _pendingCounters;
  detail::DogStatsdMetrics _dogstatsd;
  // The spans, recorded and exported by aeronet, null when OpenTelemetry is disabled. Last: destroyed first, it exports
  // its last spans.
  std::unique_ptr<detail::SpanRecorder> _spanRecorder;
};

TelemetryContext::TelemetryContext() noexcept = default;

TelemetryContext::TelemetryContext(const TelemetryConfig& cfg) {
  auto impl = std::make_unique<TelemetryContextImpl>(cfg);
  TelemetryContextImpl& ctx = *impl;
  if (!cfg.otelEnabled) {
    log::trace("Telemetry disabled in config");
    if (cfg.dogStatsDEnabled) {
      _impl = std::move(impl);
    }
    return;
  }

  const auto telemetryResource = buildTelemetryResource(cfg);

  // Spans end on the event loop thread: they must not be exported there. The recorder only appends an ended span to
  // its batch, exported by its own thread as soon as the batch is full, or at a flush() once exportInterval passed.
  ctx._spanRecorder = std::make_unique<detail::SpanRecorder>(detail::MakeOtlpHttpSpanSink(cfg),
                                                             detail::MakeOtlpSpanBatchHeader(telemetryResource),
                                                             cfg.exportInterval, RandomSeed());

  // Initialize metrics provider if SDK available
#if defined(AERONET_HAVE_METRICS_SDK) && defined(AERONET_HAVE_OTLP_METRICS)
  ctx._meterProvider = MakeMeterProvider(cfg, telemetryResource);
  // Get meter from this provider (NOT from global)
  ctx._meter = ctx._meterProvider->GetMeter("aeronet", AERONET_VERSION_STR);
  assert(ctx._meter != nullptr);

  log::debug("Metrics provider initialized successfully");

#else
  log::warn("Metrics SDK not available - metrics disabled");
#endif

  _impl = std::move(impl);
}

TelemetryContext::~TelemetryContext() = default;

TelemetryContext::TelemetryContext(TelemetryContext&&) noexcept = default;
TelemetryContext& TelemetryContext::operator=(TelemetryContext&&) noexcept = default;

SpanPtr TelemetryContext::createSpan(std::string_view name) const noexcept {
  if (!_impl || !_impl->_spanRecorder || !_impl->_spanSampler.sample()) {
    return nullptr;
  }
  return _impl->_spanRecorder->createSpan(name);
}

void TelemetryContext::counterAdd(std::string_view name, uint64_t delta, MetricLabels labels) const noexcept {
  if (_impl) {
    _impl->_pendingCounters.add(name, delta, labels);
  }
}

void TelemetryContext::flush() const noexcept {
  if (_impl) {
    _impl->flush();
  }
}

void TelemetryContext::gauge(std::string_view name, int64_t value, MetricLabels labels) const noexcept {
  if (_impl) {
#ifdef AERONET_HAVE_METRICS_SDK
    _impl->recordGauge(name, value, labels);
#endif
    _impl->_dogstatsd.gauge(name, value, labels);
  }
}

void TelemetryContext::histogram(std::string_view name, double value, MetricLabels labels) const noexcept {
  if (_impl) {
#ifdef AERONET_HAVE_METRICS_SDK
    _impl->recordHistogram(name, value, labels);
#endif
    _impl->_dogstatsd.histogram(name, value, labels);
  }
}

void TelemetryContext::timing(std::string_view name, std::chrono::milliseconds ms, MetricLabels labels) const noexcept {
  if (_impl) {
#ifdef AERONET_HAVE_METRICS_SDK
    _impl->recordGauge(name, ms.count(), labels);
#endif
    _impl->_dogstatsd.timing(name, ms, labels);
  }
}

DogStatsD* TelemetryContext::dogstatsdClient() const noexcept {
  return _impl ? &_impl->_dogstatsd.dogstatsdClient() : nullptr;
}

}  // namespace aeronet::tracing
