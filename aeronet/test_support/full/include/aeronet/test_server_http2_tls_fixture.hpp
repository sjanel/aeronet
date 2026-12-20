#pragma once

#include <cstdint>
#include <functional>
#include <utility>

#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/test-tls-helper.hpp"
#include "aeronet/test_server_fixture.hpp"

namespace aeronet::test {

/// TLS-enabled HTTP/2 test server fixture.
///
/// Features:
///  * TLS certificate of SharedEphemeralCertKey()
///  * HTTP/2 protocol support (ALPN "h2")
///  * Unified handler works for both HTTP/1.1 and HTTP/2
///
/// Usage:
///   TlsHttp2TestServer ts;
///   ts.setDefault([](const HttpRequestView& req) {
///     return HttpResponse("Hello HTTP/2!");
///   });
struct TlsHttp2TestServer {
  using Mutator = std::function<void(HttpServerConfig&)>;
  using Http2Mutator = std::function<void(Http2Config&)>;
  using RequestHandler = std::function<HttpResponse(const HttpRequestView&)>;

  TlsHttp2TestServer() noexcept {
    server.postConfigUpdate([](HttpServerConfig& cfg) {
      const auto& [certPem, keyPem] = SharedEphemeralCertKey();
      cfg.withTlsCertKeyMemory(certPem, keyPem);

      cfg.withTlsAlpnProtocols({"h2"});
      cfg.withHttp2(Http2Config{.enable = true});
    });
  }

  [[nodiscard]] uint16_t port() const noexcept { return server.port(); }
  void stop() { server.stop(); }

  /// Set the unified request handler (works for both HTTP/1.1 and HTTP/2)
  void setDefault(RequestHandler handler) { server.server.router().setDefault(std::move(handler)); }

  [[nodiscard]] auto stats() const { return server.server.stats(); }
  SingleHttpServer& http() { return server.server; }

  TestServer server;
};

}  // namespace aeronet::test
