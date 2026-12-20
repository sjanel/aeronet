#pragma once

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/router-update-proxy.hpp"
#include "aeronet/test-tls-helper.hpp"
#include "aeronet/test_server_fixture.hpp"

namespace aeronet::test {

// TLS-enabled variant of TestServer, with the certificate of SharedEphemeralCertKey(), that optionally configures ALPN
// protocols or applies additional user-supplied mutations to the HttpServerConfig before launch.
//
// Usage:
//   TlsTestServer ts; // basic TLS (no ALPN)
//   TlsTestServer ts({"http/1.1"}); // with ALPN preference list
//   TlsTestServer ts({}, [](HttpServerConfig& cfg){ cfg.withMaxRequestsPerConnection(5); });
//   ts.router().setDefault(...);
//
// Exposes the same interface expectations as TestServer (ts.server, ts.port(), ts.stop()).
struct TlsTestServer {
  TestServer server;  // underlying generic test server (already RAII-managed)

  using Mutator = std::function<void(HttpServerConfig&)>;

  static HttpServerConfig MakeConfig(std::initializer_list<std::string_view> alpn, const Mutator& mut) {
    HttpServerConfig cfg;  // ephemeral port by default
    const auto& [certPem, keyPem] = SharedEphemeralCertKey();
    cfg.withTlsCertKeyMemory(certPem, keyPem);
    if (alpn.size() != 0) {
      cfg.withTlsAlpnProtocols(alpn);
    }
    if (mut) {
      mut(cfg);
    }
    return cfg;
  }

  // Also the default constructor: explicit would only be wrong for a braced list of protocols.
  // NOLINTNEXTLINE(*-explicit-constructor)
  explicit TlsTestServer(std::initializer_list<std::string_view> alpn = {}, const Mutator& mut = nullptr,
                         std::chrono::milliseconds poll = std::chrono::milliseconds{1})
      : server(MakeConfig(alpn, mut), RouterConfig(), poll) {}

  [[nodiscard]] uint16_t port() const noexcept { return server.port(); }
  void stop() { server.stop(); }

  // Forward selected SingleHttpServer APIs for convenience to reduce nested server.server noise.
  RouterUpdateProxy router() { return server.router(); }

  void setDefault(RequestHandler handler) { router().setDefault(std::move(handler)); }
  void setDefault(StreamingHandler handler) { router().setDefault(std::move(handler)); }

  template <typename ErrCb>
  void setParserErrorCallback(ErrCb&& cb) {
    server.server.setParserErrorCallback(std::forward<ErrCb>(cb));
  }
  [[nodiscard]] auto stats() const { return server.server.stats(); }
  auto& http() { return server.server; }
};

}  // namespace aeronet::test