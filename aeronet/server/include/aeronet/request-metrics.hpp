#pragma once

#include <cstddef>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"

namespace aeronet {

struct RequestMetrics {
  http::StatusCode status{0};
  http::Method method;
  http::Version version;
  bool reusedConnection{false};  // the connection served another request before this one
  std::string_view path;
  std::string_view clientIp;
  std::string_view userAgent;
  std::size_t bytesIn{0};
  std::size_t bytesOut{0};  // body of the response as sent (compressed), without head, framing nor trailers
  std::chrono::nanoseconds duration{0};  // from the read of the request head to its response, handler included
};

}  // namespace aeronet
