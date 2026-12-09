#pragma once

#include <string_view>

#include "aeronet/http-server-config.hpp"
#include "aeronet/internal/server-context.hpp"
#include "aeronet/router.hpp"

namespace aeronet::test {

// The Date header of the responses of the server contexts of the tests.
inline constexpr std::string_view kCachedDate = "Sun, 06 Nov 1994 08:49:37 GMT";

// The server context of the protocol loopbacks of the tests (Http1ProtocolLoopback, http2::Http2ProtocolLoopback), as
// a started server's (per-route limits clamped to the global ones), whose Date header is kCachedDate.
struct TestServerContext : ::aeronet::internal::ServerContext {
  explicit TestServerContext(HttpServerConfig config = HttpServerConfig(), Router router = Router());
};

}  // namespace aeronet::test
