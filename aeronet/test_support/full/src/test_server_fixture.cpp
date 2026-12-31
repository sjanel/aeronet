#include "aeronet/test_server_fixture.hpp"

#include <atomic>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/log.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/router-update-proxy.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/test_util.hpp"

namespace aeronet::test {

namespace {

// Posted updates wake the event loop up: they are applied at once whatever the poll interval. The config is not read
// to scale this timeout: the event loop may be applying an update posted directly with server.postConfigUpdate.
constexpr std::chrono::milliseconds kUpdateWarnTimeout{200};

void WaitReady(SingleHttpServer& server, std::chrono::milliseconds timeout) noexcept {
  // If builtin probes are enabled, actively poll the readiness probe path until we receive 200 OK
  // or the timeout elapses. Otherwise wait for the event loop to run.
  const auto& cfg = server.config();
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  if (cfg.builtinProbes.enabled) {
    const auto probePath = std::string(cfg.builtinProbes.readinessPath());
    while (std::chrono::steady_clock::now() < deadline) {
      try {
        RequestOptions opt;
        opt.target = probePath;
        const auto resp = requestOrThrow(server.port(), opt);
        // Request returned; check if it contains HTTP/ status 200 in the status line.
        if (resp.starts_with("HTTP/1.1 200")) {
          return;
        }
      } catch (const std::exception& ex) {
        log::error("Readiness probe request failed, retrying... {}", ex.what());
      }
      std::this_thread::sleep_for(5ms);  // NOLINT(misc-include-cleaner)
    }
    log::error("server readiness probe did not return 200 within timeout");
  }

  // The listening socket accepts connections (into its backlog) as soon as the server is constructed: no probe
  // connection is needed. It would even be harmful: left for the event loop to accept at some later point, it could
  // consume the accept hooks a test installs for its own next connection (g_on_accept_install_actions).
  while (!server.isRunning() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);  // NOLINT(misc-include-cleaner)
  }
  if (!server.isRunning()) {
    log::error("server event loop not running within timeout");
  }
}

#ifdef AERONET_WINDOWS
constexpr int kMaxCachedConnections = 0;
#else
constexpr int kMaxCachedConnections = 1;
#endif

SingleHttpServer CreateServer() noexcept {
  SingleHttpServer server;
  try {
    server = SingleHttpServer(HttpServerConfig{}
                                  .withPollInterval(std::chrono::milliseconds{1})
                                  .withMaxCachedConnections(kMaxCachedConnections),
                              RouterConfig{});
    server.start();
    WaitReady(server, std::chrono::milliseconds{500});
  } catch (const std::exception& ex) {
    log::error("TestServer failed to start: {}", ex.what());
  }
  return server;
}

SingleHttpServer CreateServer(HttpServerConfig cfg, RouterConfig routerCfg, std::chrono::milliseconds poll) noexcept {
  SingleHttpServer server;
  try {
    server = SingleHttpServer(std::move(cfg.withPollInterval(poll).withMaxCachedConnections(kMaxCachedConnections)),
                              std::move(routerCfg));
    server.start();
    WaitReady(server, std::chrono::milliseconds{500});
  } catch (const std::exception& ex) {
    log::error("TestServer failed to start: {}", ex.what());
  }
  return server;
}

}  // namespace

TestServer::TestServer() noexcept : server(CreateServer()) {}

TestServer::TestServer(HttpServerConfig cfg, RouterConfig routerCfg, std::chrono::milliseconds poll) noexcept
    : server(CreateServer(std::move(cfg), std::move(routerCfg), poll)) {}

uint16_t TestServer::port() const noexcept {
  try {
    return server.port();
  } catch (const std::exception& ex) {
    log::error("TestServer exception in port(): {}", ex.what());
  }
  return 0;
}

void TestServer::restart() {
  server.stop();
  server.start();
  WaitReady(server, std::chrono::milliseconds{500});
}

void TestServer::resetConfig() {
  postConfigUpdate([](HttpServerConfig& cfg) {
    const auto port = cfg.port;
    cfg = HttpServerConfig{};
    cfg.withPort(port);
  });
}

void TestServer::postConfigUpdate(std::function<void(HttpServerConfig&)> updater) {
  auto completion = std::make_shared<std::promise<void>>();
  auto future = completion->get_future();

  server.postConfigUpdate(std::move(updater));
  // Completion is signaled by a second update: updates are applied in order, so the server is then done with the first
  // one (including the restoration of its immutable fields, which happens after the given updater).
  server.postConfigUpdate([completion](HttpServerConfig&) { completion->set_value(); });

  if (future.wait_for(kUpdateWarnTimeout) == std::future_status::timeout) {
    log::warn("Config update did not complete within {} ms", kUpdateWarnTimeout.count());
    // Fallback with a hard deadline to avoid hanging the test suite on a stuck event loop.
    if (future.wait_for(std::chrono::seconds{10}) == std::future_status::timeout) {
      throw std::runtime_error("postConfigUpdate: server event loop appears stuck (10 s timeout)");
    }
  }
}

void TestServer::resetConfigAndPostUpdate(std::function<void(HttpServerConfig&)> updater) {
  postConfigUpdate([updater = std::move(updater)](HttpServerConfig& cfg) mutable {
    const auto port = cfg.port;
    cfg = HttpServerConfig{};  // Reset to default
    cfg.withPort(port);
    updater(cfg);
  });
}

void TestServer::postRouterUpdate(std::function<void(Router&)> updater) {
  auto completion = std::make_shared<std::promise<void>>();
  auto future = completion->get_future();

  server.postRouterUpdate([completion, updater = std::move(updater)](Router& router) mutable {
    try {
      updater(router);
    } catch (...) {
      completion->set_value();
      throw;
    }
    completion->set_value();
  });

  if (future.wait_for(kUpdateWarnTimeout) == std::future_status::timeout) {
    log::warn("Router update did not complete within {} ms", kUpdateWarnTimeout.count());
    // Fallback with a hard deadline to avoid hanging the test suite on a stuck event loop.
    if (future.wait_for(std::chrono::seconds{10}) == std::future_status::timeout) {
      throw std::runtime_error("postRouterUpdate: server event loop appears stuck (10 s timeout)");
    }
  }
}

void TestServer::waitForReceivedInput() {
  // The first update may be applied right before the poll that reports the bytes, the second one is applied after it.
  postRouterUpdate([](Router&) {});
  postRouterUpdate([](Router&) {});
}

RouterUpdateProxy TestServer::resetRouterAndGet(std::function<void(Router&)> initializer) {
  resetRouter(std::move(initializer));
  return router();
}

void TestServer::resetRouter(std::function<void(Router&)> initializer) {
  postRouterUpdate([init = std::move(initializer)](Router& router) mutable {
    router.clear();
    if (init) {
      init(router);
    }
  });
}

TestServer::Snapshot TestServer::snapshot() {
  Snapshot state;
  // Read by the event loop, once it applied the updates posted before.
  postConfigUpdate([&state](HttpServerConfig& cfg) { state.config = cfg; });
  postRouterUpdate([&state](Router& router) { state.router = router; });
  return state;
}

void TestServer::restore(const Snapshot& state) {
  if (!server.isRunning()) {
    restart();
  }
  postConfigUpdate([this, config = state.config](HttpServerConfig& cfg) {
    cfg = config;
    // From the event loop, which applies them at once: each of these calls would otherwise wait for it.
    server.setParserErrorCallback({});
    server.setMetricsCallback({});
#ifdef AERONET_ENABLE_OPENSSL
    server.setTlsHandshakeCallback({});
#endif
    server.setExpectationHandler({});
    server.setMiddlewareMetricsCallback({});
  });
  postRouterUpdate([saved = state.router](Router& router) { router = saved; });
}

PollCountingServer::PollCountingServer(HttpServerConfig config)
    : server(std::move(config.withPollInterval(std::chrono::milliseconds{20}))), _loop([this](std::stop_token token) {
        server.runUntil([this, &token] {
          _nbPolls.fetch_add(1, std::memory_order_relaxed);
          return token.stop_requested();
        });
      }) {}

uint32_t PollCountingServer::countPolls() const {
  const uint32_t nbPollsBefore = _nbPolls.load(std::memory_order_relaxed);
  std::this_thread::sleep_for(std::chrono::milliseconds{200});
  return _nbPolls.load(std::memory_order_relaxed) - nbPollsBefore;
}

void LogScopedConfigUpdateDestructorError() {
  log::error("Failed to restore HttpServerConfig field in ScopedConfigUpdate destructor");
}

RequestHandler EventLoopBlocker::handler() {
  return [this](const HttpRequestView&) {
    _inHandler.store(true);
    while (!_released.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    _inHandler.store(false);
    return HttpResponse("blocked");
  };
}

void EventLoopBlocker::runWhileBlocked(const std::function<void()>& sendWhileBlocked) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (!_inHandler.load()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      throw std::runtime_error("EventLoopBlocker: the request of the blocking route did not reach its handler");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  try {
    sendWhileBlocked();
  } catch (...) {
    _released.store(true);  // the server could not stop otherwise
    throw;
  }
  // Loopback delivery may be asynchronous (macOS): let the kernel queue the bytes before the event loop polls again.
  std::this_thread::sleep_for(std::chrono::milliseconds{20});
  _released.store(true);
  while (_inHandler.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  _released.store(false);
}

ClientConnection SendWithConnection(TestServer& server, std::string_view request) {
  EventLoopBlocker blocker;
  server.router().setPath(http::Method::GET, "/block", blocker.handler());
  ClientConnection blocking(server.port());
  // Closing: it is never registered once its handler returned.
  sendAll(blocking.fd(), SimpleGetRequest("/block", http::close));
  ClientConnection cnx;
  blocker.runWhileBlocked([&] {
    cnx = ClientConnection(server.port());
    sendAll(cnx.fd(), request);
  });
  return cnx;
}

}  // namespace aeronet::test
