#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string_view>
#include <thread>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/path-handlers.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/router-update-proxy.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/test_util.hpp"

namespace aeronet::test {

// Lightweight RAII test server harness to reduce boilerplate in unit tests.
// Responsibilities:
//  * Construct SingleHttpServer (binds & listens immediately)
//  * Start event loop in a background jthread using runUntil(stopFlag)
//  * Wait for the event loop to run (or for the readiness probe when enabled) instead of arbitrary sleep_for
//  * Stop & join automatically on destruction (idempotent)
//
// Usage pattern:
//   TestServer ts(HttpServerConfig{});              // starts immediately
//   ts.router().setDefault(...);                  // register handlers
//   auto port = ts.port();                      // fetch ephemeral port
//   <perform requests>
//   // automatic cleanup at scope end (or call ts.stop() early)
//
// Thread-safety: same as underlying SingleHttpServer (single-threaded event loop). Do not call stop() concurrently
// from multiple threads (benign but unnecessary).

class TestServer {
 public:
  TestServer() noexcept;

  explicit TestServer(HttpServerConfig cfg, RouterConfig routerCfg = RouterConfig(),
                      std::chrono::milliseconds poll = std::chrono::milliseconds{1}) noexcept;

  [[nodiscard]] uint16_t port() const noexcept;

  void resetConfig();

  void postConfigUpdate(std::function<void(HttpServerConfig&)> updater);

  void resetConfigAndPostUpdate(std::function<void(HttpServerConfig&)> updater);

  void postRouterUpdate(std::function<void(Router&)> updater);

  // Waits until the event loop has read and processed the bytes that its connections had received before the call: what
  // is sent next is then received by another read. Much shorter than a sleep, which Windows rounds up to 15 ms.
  // Among the connections still to accept, only covers the first HttpServerConfig::maxAcceptBatchSize ones.
  void waitForReceivedInput();

  RouterUpdateProxy router() { return server.router(); }

  RouterUpdateProxy resetRouterAndGet(std::function<void(Router&)> initializer = {});

  // Cooperative stop; safe to call multiple times.
  void stop() noexcept { server.stop(); }

  // Stops then starts again the server on the same port, its listening socket being created again, and waits for its
  // event loop to run.
  void restart();

  void resetRouter(std::function<void(Router&)> initializer = {});

  // Configuration and router (its routes, middleware and own configuration) of the server.
  struct Snapshot {
    HttpServerConfig config;
    Router router;
  };

  [[nodiscard]] Snapshot snapshot();

  // Brings the server back to 'state', without any callback, restarting it if it was stopped. Its statistics and its
  // open connections are kept.
  void restore(const Snapshot& state);

  SingleHttpServer server;
};

// A running server whose polls are counted: an event loop kept busy by an event that nothing consumes does not wait at
// its polls.
class PollCountingServer {
 public:
  // Far above the polls of an idle event loop during countPolls() (one per poll interval of 20 ms), and far below the
  // ones of a busy one (tens of thousands). A loaded machine may sleep much longer than asked: up to 4 s here.
  static constexpr uint32_t kMaxIdlePolls = 200;

  explicit PollCountingServer(HttpServerConfig config = {});

  [[nodiscard]] uint16_t port() const noexcept { return server.port(); }

  RouterUpdateProxy router() { return server.router(); }

  // The number of polls of the event loop during 50 ms.
  [[nodiscard]] uint32_t countPolls() const;

  SingleHttpServer server;

 private:
  std::atomic<uint32_t> _nbPolls{0};
  std::jthread _loop;
};

void LogScopedConfigUpdateDestructorError();

// Blocks the event loop of a server in the handler of a route while a client sends, so that its next poll reports all
// the bytes sent meanwhile in a single event, already in the receive queue of the server (a half-close included).
// Usage: register handler() on a route, send a request for it, call runWhileBlocked(), then read its response.
class EventLoopBlocker {
 public:
  // The handler of the blocking route: it returns once runWhileBlocked() sent its bytes. Its response is "blocked".
  [[nodiscard]] RequestHandler handler();

  // Waits until the event loop is in handler() (throws after 10 s), calls 'sendWhileBlocked', then releases the event
  // loop, returning once the handler returned. Can be called again for another request of the blocking route.
  void runWhileBlocked(const std::function<void()>& sendWhileBlocked);

 private:
  std::atomic<bool> _inHandler{false};
  std::atomic<bool> _released{false};
};

// Opens a connection to 'server' and sends 'request' (possibly empty) on it while the event loop is blocked: the
// request is served right after the accept, before the registration of the connection in the event loop. Adds a GET
// /block route.
[[nodiscard]] ClientConnection SendWithConnection(TestServer& server, std::string_view request);

// Generic RAII scope guard for temporarily changing an HttpServerConfig field via
// TestServer::postConfigUpdate(). Captures the previous value on construction and
// restores it on destruction. Movable so it can be returned from factory functions.
//
// Usage:
//   ScopedConfigUpdate<std::chrono::milliseconds> guard(
//       ts,
//       [](const HttpServerConfig& c) { return c.headerReadTimeout; },
//       [](HttpServerConfig& c, auto v) { c.withHeaderReadTimeout(v); },
//       std::chrono::milliseconds{500});
//
template <typename T>
class ScopedConfigUpdate {
 public:
  template <typename Getter, typename Setter>
  ScopedConfigUpdate(TestServer& server, Getter&& getter, Setter&& setter, T newValue)
      : _server(&server), _setter(std::forward<Setter>(setter)), _previous(getter(server.server.config())) {
    _server->postConfigUpdate([this, val = std::move(newValue)](HttpServerConfig& cfg) { _setter(cfg, val); });
  }

  ScopedConfigUpdate(const ScopedConfigUpdate&) = delete;
  ScopedConfigUpdate& operator=(const ScopedConfigUpdate&) = delete;
  ScopedConfigUpdate(ScopedConfigUpdate&& other) noexcept
      : _server(other._server), _setter(std::move(other._setter)), _previous(std::move(other._previous)) {
    other._server = nullptr;
  }
  ScopedConfigUpdate& operator=(ScopedConfigUpdate&&) = delete;

  ~ScopedConfigUpdate() {
    if (_server != nullptr) {
      try {
        _server->postConfigUpdate([this](HttpServerConfig& cfg) { _setter(cfg, _previous); });
      } catch (...) {
        LogScopedConfigUpdateDestructorError();
      }
    }
  }

 private:
  TestServer* _server;
  std::function<void(HttpServerConfig&, T)> _setter;
  T _previous;
};

inline bool WaitForServer(auto& server, bool running = true,
                          std::chrono::milliseconds timeout = std::chrono::milliseconds(500)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
    if (server.isRunning() == running) {
      return true;
    }
  }
  return false;
}

// Begins a drain of 'server' (whose own deadline is too far to be reached), which ends once its last connection is
// closed, then waits for this end at most for 'timeout'. Returns true if it ended: it tells when the server released
// its connections. isRunning() cannot tell it, false as soon as the drain begins.
inline bool DrainEndsWithin(auto& server, std::chrono::milliseconds timeout) {
  server.beginDrain(std::chrono::hours{1});
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (server.isDraining()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  return true;
}

}  // namespace aeronet::test