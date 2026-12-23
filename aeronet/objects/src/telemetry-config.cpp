#include "aeronet/telemetry-config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <span>
#include <stdexcept>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-trim.hpp"

namespace aeronet {

namespace {

// Takes the DogStatsD socket path from the environment variables of the Datadog clients. The first one set wins.
void SetDogStatsdSocketPathFromEnv(TelemetryConfig& cfg) {
  for (const char* envName : {"DD_DOGSTATSD_SOCKET_PATH", "DD_DOGSTATSD_SOCKET"}) {
    if (const char* path = std::getenv(envName)) {
      cfg.withDogStatsdSocketPath(path);
      return;
    }
  }
}

// Adds the DogStatsD tag of the service name, unless it is already there.
void AddServiceTag(TelemetryConfig& cfg) {
  static constexpr std::string_view kServiceTagPrefix = "service:";

  const std::string_view serviceName = cfg.serviceName();
  RawChars serviceTag(kServiceTagPrefix.size() + serviceName.size());
  serviceTag.unchecked_append(kServiceTagPrefix);
  serviceTag.unchecked_append(serviceName);

  if (!cfg.dogstatsdTags().contains(serviceTag)) {
    cfg.addDogStatsdTag(serviceTag);
  }
}

// The only step of TelemetryConfig::validate() that changes the configuration.
void ApplyDefaults(TelemetryConfig& cfg) {
  if (cfg.dogStatsDEnabled && cfg.dogstatsdSocketPath().empty()) {
    SetDogStatsdSocketPathFromEnv(cfg);
  }
  if (cfg.otelEnabled && !cfg.serviceName().empty()) {
    AddServiceTag(cfg);
  }
}

void CheckDogStatsd(const TelemetryConfig& cfg) {
  if (cfg.dogstatsdSocketPath().empty()) {
    throw std::invalid_argument("DogStatsD metrics enabled but no socket path configured");
  }
}

void CheckOtel(const TelemetryConfig& cfg) {
  // NOLINTNEXTLINE(readability-simplify-boolean-expr)
  if (!(cfg.sampleRate >= 0.0F && cfg.sampleRate <= 1.0F)) {  // NaN too
    log::critical("Invalid sample rate {}, must be between 0 and 1", cfg.sampleRate);
    throw std::invalid_argument("Invalid sample rate");
  }
  if (cfg.exportTimeout >= cfg.exportInterval) {
    throw std::invalid_argument(Format("Export timeout {}ms must be less than export interval {}ms",
                                       cfg.exportTimeout.count(), cfg.exportInterval.count()));
  }
}

}  // namespace

void TelemetryConfig::validate() {
  ApplyDefaults(*this);
  if (dogStatsDEnabled) {
    CheckDogStatsd(*this);
  }
  if (otelEnabled) {
    CheckOtel(*this);
  }
}

TelemetryConfig& TelemetryConfig::withEndpoint(std::string_view ep) {
  _staticStrings.set(0, ep);
  return *this;
}

TelemetryConfig& TelemetryConfig::withServiceName(std::string_view serviceName) {
  _staticStrings.set(1, serviceName);
  return *this;
}

TelemetryConfig& TelemetryConfig::withDogStatsdSocketPath(std::string_view path) {
  _staticStrings.set(2, path);
  return *this;
}

TelemetryConfig& TelemetryConfig::withDogStatsdNamespace(std::string_view ns) {
  _staticStrings.set(3, ns);
  return *this;
}

TelemetryConfig& TelemetryConfig::enableDogStatsDMetrics(bool on) {
  dogStatsDEnabled = on;
  return *this;
}

TelemetryConfig& TelemetryConfig::addDogStatsdTag(std::string_view tag) {
  _dogstatsdTags.append(tag);
  return *this;
}

TelemetryConfig& TelemetryConfig::withSampleRate(double rate) {
  this->sampleRate = static_cast<float>(rate);
  return *this;
}

TelemetryConfig& TelemetryConfig::addHistogramBuckets(std::string_view name, std::span<const double> boundaries) {
  if (name.empty()) {
    throw std::invalid_argument("Histogram bucket instrument name cannot be empty");
  }
  if (boundaries.size() < 2UL) {
    throw std::invalid_argument(
        Format("Histogram '{}' bucket boundaries must contain at least two elements", std::string_view(name)));
  }
  if (!std::ranges::all_of(boundaries, [](double val) { return std::isfinite(val); })) {
    throw std::invalid_argument(Format("Histogram '{}' has non-finite bucket boundary", std::string_view(name)));
  }
  if (std::ranges::adjacent_find(boundaries, [](double lhs, double rhs) { return lhs >= rhs; }) != boundaries.end()) {
    throw std::invalid_argument(
        Format("Histogram '{}' bucket boundaries not strictly increasing", std::string_view(name)));
  }
  const auto [it, inserted] =
      _histogramBuckets.emplace(RawChars32{name}, vector<double>{boundaries.begin(), boundaries.end()});
  if (!inserted) {
    log::warn("Overwriting '{}' histogram bucket boundaries", name);
    it->second.assign_range(boundaries);
  }
  return *this;
}

TelemetryConfig& TelemetryConfig::addHttpHeader(std::string_view name, std::string_view value) {
  name = TrimOws(name);
  if (!http::IsValidHeaderName(name)) {
    throw std::invalid_argument("HTTP header name is invalid");
  }
  value = TrimOws(value);
  if (!http::IsValidHeaderValue(value)) {
    throw std::invalid_argument("HTTP header value is invalid");
  }

  RawChars header(name.size() + 1U + value.size());

  char* pData = header.data();
  pData = Append(name, pData);
  *pData++ = ':';
  pData = Append(value, pData);
  header.setEnd(pData);

  _httpHeaders.append(header);
  return *this;
}

}  // namespace aeronet