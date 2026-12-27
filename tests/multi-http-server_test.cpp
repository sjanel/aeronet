#include "aeronet/multi-http-server.hpp"

#include <gtest/gtest.h>

#ifdef AERONET_POSIX
#include <poll.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "aeronet/access-log-config.hpp"
#include "aeronet/builtin-probes-config.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/log.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/router.hpp"
#include "aeronet/server-stats.hpp"
#include "aeronet/signal-handler.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/test-tls-helper.hpp"
#include "aeronet/test_tls_client.hpp"
#include "aeronet/tls-config.hpp"
#include "aeronet/tls-handshake-callback.hpp"
#endif

namespace aeronet {

using namespace std::chrono_literals;

namespace {

HttpServerConfig MakeConfig(uint32_t nbThreads = HttpServerConfig{}.port) {
  HttpServerConfig cfg;
  cfg.withReusePort().withNbThreads(nbThreads).withPollInterval(1ms);
  return cfg;
}

}  // namespace

TEST(MultiHttpServer, ConstructorChecks) {
  EXPECT_NO_THROW(MultiHttpServer(HttpServerConfig{}));
  EXPECT_NO_THROW(MultiHttpServer(HttpServerConfig{}.withReusePort()));
  EXPECT_NO_THROW(MultiHttpServer(HttpServerConfig{}.withReusePort(false)));
}

TEST(MultiHttpServer, EmptyChecks) {
  MultiHttpServer multi;
  EXPECT_TRUE(multi.empty());
  EXPECT_THROW(multi.router(), std::logic_error);
  EXPECT_THROW(multi.run(), std::logic_error);
  EXPECT_THROW(multi.start(), std::logic_error);
  EXPECT_FALSE(multi.isRunning());
  EXPECT_FALSE(multi.isDraining());
  EXPECT_EQ(multi.nbThreads(), 0);
  EXPECT_EQ(multi.probePort(), 0);

  // Calling stop should be safe even on an empty server
  EXPECT_NO_THROW(multi.stop());

  EXPECT_THROW(multi.postRouterUpdate({}), std::logic_error);
  EXPECT_THROW(multi.postConfigUpdate({}), std::logic_error);

  EXPECT_THROW(multi.setParserErrorCallback({}), std::logic_error);
  EXPECT_THROW(multi.setMetricsCallback({}), std::logic_error);
  EXPECT_THROW(multi.setExpectationHandler({}), std::logic_error);
}

TEST(MultiHttpServer, BasicStartAndServe) {
  const uint16_t threads = 4;
  MultiHttpServer multi(MakeConfig(threads));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("Hello"); });
  auto handle = multi.startDetached();

  auto port = multi.port();
  ASSERT_GT(port, 0);

  std::string r1 = test::simpleGet(port, "/one");
  std::string r2 = test::simpleGet(port, "/two");
  EXPECT_TRUE(r1.contains("Hello"));
  EXPECT_TRUE(r2.contains("Hello"));

  auto stats = multi.stats();
  EXPECT_EQ(stats.per.size(), static_cast<std::size_t>(threads));

  EXPECT_THROW((void)multi.startDetached(), std::logic_error);  // already started

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, ManagedStartIsStoppedByServer) {
  MultiHttpServer multi(MakeConfig(1U));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("Managed"); });

  multi.start();
  const auto resp = test::simpleGet(multi.port(), "/managed");
  EXPECT_TRUE(resp.contains("Managed")) << resp;

  EXPECT_TRUE(multi.isRunning());

  multi.stop();
  EXPECT_FALSE(multi.isRunning());
}

#ifdef AERONET_ENABLE_OPENSSL
TEST(MultiHttpServer, StatsAggregatesTlsAlpnDistribution) {
  auto [certPem, keyPem] = test::MakeEphemeralCertKey();
  HttpServerConfig cfg = MakeConfig(1U);
  cfg.withTlsCertKeyMemory(certPem, keyPem);
  cfg.withTlsAlpnProtocols({"http/1.1"});
  // kTLS is off by default: attempt it, so that the connection counts in one of the kTLS counters checked below.
  cfg.withTlsKtlsMode(TLSConfig::KtlsMode::Opportunistic);

  std::atomic_bool callbackInvoked{false};

  MultiHttpServer multi(std::move(cfg));
  multi.setTlsHandshakeCallback([&callbackInvoked]([[maybe_unused]] const TlsHandshakeEvent& event) {
    callbackInvoked.store(true, std::memory_order_release);
    callbackInvoked.notify_all();
  });
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("TLS"); });
  auto handle = multi.startDetachedAndStopWhen({});
  test::TlsClient::Options opts;
  opts.alpn = {"http/1.1"};
  test::TlsClient client(multi.port(), opts);
  ASSERT_TRUE(client.handshakeOk());
  callbackInvoked.wait(false);  // blocks until the store above happens, with implicit acquire semantics
  EXPECT_TRUE(callbackInvoked.load(std::memory_order_acquire));
  auto response = client.get("/alpn");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));
  auto stats = multi.stats();
  auto it =
      std::ranges::find_if(stats.total.tlsAlpnDistribution, [](const auto& kv) { return kv.first == "http/1.1"; });
  ASSERT_NE(it, stats.total.tlsAlpnDistribution.end());
  EXPECT_GT(it->second, 0U);
  // Every scalar counter of the total sums the ones of the servers (kTLS counters included), the maxima excepted.
  EXPECT_GE(stats.total.ktlsSendEnabledConnections + stats.total.ktlsSendEnableFallbacks, 1U);
  stats.total.for_each_field([&stats](std::string_view name, uint64_t total) {
    uint64_t expected = 0;
    for (const ServerStats& serverStats : stats.per) {
      serverStats.for_each_field([&](std::string_view fieldName, uint64_t value) {
        if (fieldName == name) {
          expected = name.starts_with("max") || name.ends_with("MaxNs") ? std::max(expected, value) : expected + value;
        }
      });
    }
    EXPECT_EQ(total, expected) << name;
  });
  handle.stop();
  handle.rethrowIfError();
}

// The total has one count per name, the sum of the ones of the servers.
TEST(MultiHttpServer, TlsCountsByNameAreSummedOverTheServers) {
  static constexpr int kMaxConnections = 64;
  auto [certPem, keyPem] = test::MakeEphemeralCertKey();
  HttpServerConfig cfg = MakeConfig(2U);
  cfg.withTlsCertKeyMemory(certPem, keyPem);
  cfg.withTlsAlpnProtocols({"http/1.1"});
  MultiHttpServer multi(std::move(cfg));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("TLS"); });
  auto handle = multi.startDetached();

  test::TlsClient::Options opts;
  opts.alpn = {"http/1.1"};
  // The kernel chooses the server of each connection: until both have some (not guaranteed, the sums hold anyway).
  MultiHttpServer::AggregatedStats stats;
  for (int nbConnections = 1; nbConnections <= kMaxConnections; ++nbConnections) {
    test::TlsClient client(multi.port(), opts);
    ASSERT_TRUE(client.handshakeOk());
    ASSERT_TRUE(client.get("/").starts_with("HTTP/1.1 200"));
    stats = multi.stats();
    ASSERT_EQ(stats.total.tlsAlpnDistribution.size(), 1U);
    EXPECT_EQ(stats.total.tlsAlpnDistribution.front().second, static_cast<uint64_t>(nbConnections));
    if (std::ranges::none_of(stats.per, [](const ServerStats& st) { return st.tlsAlpnDistribution.empty(); })) {
      break;
    }
  }

  using Counts = std::map<std::string, uint64_t>;
  const auto expectSummed = [&stats](auto member) {
    Counts expected;
    for (const ServerStats& serverStats : stats.per) {
      for (const auto& [name, count] : serverStats.*member) {
        expected[name] += count;
      }
    }
    const auto& total = stats.total.*member;
    EXPECT_EQ(total.size(), expected.size());
    EXPECT_EQ(Counts(total.begin(), total.end()), expected);
  };
  expectSummed(&ServerStats::tlsAlpnDistribution);
  expectSummed(&ServerStats::tlsVersionCounts);
  expectSummed(&ServerStats::tlsCipherCounts);
  expectSummed(&ServerStats::tlsHandshakeFailureReasons);
  handle.stop();
  handle.rethrowIfError();
}

namespace {

// Posts updater to every worker and waits until all of them applied it. Returns the certificate file path of the
// config of each worker, read by the worker itself after the update.
std::vector<std::string> PostConfigUpdateToAllWorkers(MultiHttpServer& multi,
                                                      const std::function<void(HttpServerConfig&)>& updater) {
  struct Observed {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> certFiles;
  };
  auto observed = std::make_shared<Observed>();
  multi.postConfigUpdate(updater);
  multi.postConfigUpdate([observed](HttpServerConfig& cfg) {
    std::scoped_lock lock(observed->mutex);
    observed->certFiles.emplace_back(cfg.tls.certFile());
    observed->cv.notify_all();
  });
  std::unique_lock lock(observed->mutex);
  EXPECT_TRUE(observed->cv.wait_for(lock, 10s, [&] { return observed->certFiles.size() == multi.nbThreads(); }));
  return observed->certFiles;
}

}  // namespace

TEST(MultiHttpServer, TlsUpdatesAreAppliedOrRejectedByEveryWorker) {
  static constexpr uint32_t kNbThreads = 3;
  // "localhost" has a longer common name than "server": the rewritten certificate file changes size.
  const auto serverCertKey = test::MakeEphemeralCertKey("server");
  const auto localhostCertKey = test::MakeEphemeralCertKey("localhost");
  test::ScopedTempDir dir;
  const auto certPath = dir.dirPath() / "fullchain.pem";
  const auto keyPath = dir.dirPath() / "privkey.pem";
  test::WriteFile(certPath, serverCertKey.first);
  test::WriteFile(keyPath, serverCertKey.second);
  test::ScopedTempFile invalidCertFile(dir, "not a certificate");

  HttpServerConfig cfg = MakeConfig(kNbThreads);
  cfg.withTlsCertKey(certPath.string(), keyPath.string());
  MultiHttpServer multi(std::move(cfg));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("TLS"); });
  auto handle = multi.startDetached();

  // Enough connections to reach every worker (SO_REUSEPORT spreads them by a hash of their source port).
  const auto expectCommonNameOfNewConnections = [&multi](std::string_view expected) {
    for (int connection = 0; connection < 16; ++connection) {
      test::TlsClient client(multi.port());
      ASSERT_TRUE(client.handshakeOk());
      EXPECT_EQ(client.peerCommonName(), expected);
    }
  };
  expectCommonNameOfNewConnections("server");

  // An invalid certificate is rejected by every worker: all keep their previous config and TLS context.
  const auto certFiles = PostConfigUpdateToAllWorkers(multi, [&invalidCertFile](HttpServerConfig& serverCfg) {
    serverCfg.tls.withCertFile(invalidCertFile.filePath().string());
  });
  EXPECT_EQ(certFiles, std::vector<std::string>(kNbThreads, certPath.string()));
  expectCommonNameOfNewConnections("server");

  // Files rewritten in place are reloaded by every worker.
  test::WriteFile(certPath, localhostCertKey.first);
  test::WriteFile(keyPath, localhostCertKey.second);
  PostConfigUpdateToAllWorkers(multi, [](HttpServerConfig&) {});
  expectCommonNameOfNewConnections("localhost");

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, SessionTicketsResumeOnAnyWorker) {
  // 8 ms modulo 2^64: without saturation, the only ticket key would be rotated every 8 ms.
  static constexpr std::chrono::seconds kLifetime{2066035336255469781};
  const auto [certPem, keyPem] = test::MakeEphemeralCertKey();
  HttpServerConfig cfg = MakeConfig(2U);
  cfg.withTlsCertKeyMemory(certPem, keyPem);
  cfg.tls.withTlsSessionTickets(true).withTlsSessionTicketLifetime(kLifetime).withTlsSessionTicketMaxKeys(1);
  MultiHttpServer multi(std::move(cfg));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("TLS"); });
  auto handle = multi.startDetached();

  for (int attempt = 0; attempt < 8; ++attempt) {
    const auto session = test::NewTlsSession(multi.port());
    ASSERT_NE(session.get(), nullptr);

    std::this_thread::sleep_for(10ms);
    test::TlsClient other(multi.port());
    ASSERT_TRUE(other.handshakeOk());

    EXPECT_TRUE(test::NewConnectionResumes(multi.port(), session.get())) << attempt;
  }

  handle.stop();
  handle.rethrowIfError();
}

namespace {

using TlsSessions = std::vector<test::TlsClient::SessionUniquePtr>;

// Enough sessions, and connections resuming them, to reach every worker.
TlsSessions NewTlsSessions(uint16_t port) {
  TlsSessions sessions;
  for (int connection = 0; connection < 16; ++connection) {
    sessions.push_back(test::NewTlsSession(port));
    EXPECT_NE(sessions.back().get(), nullptr);
  }
  return sessions;
}

std::ptrdiff_t NbResumed(uint16_t port, const TlsSessions& sessions) {
  return std::ranges::count_if(sessions,
                               [port](const auto& session) { return test::NewConnectionResumes(port, session.get()); });
}

}  // namespace

TEST(MultiHttpServer, SessionTicketsEnabledByAnUpdateResumeOnAnyWorker) {
  const auto [certPem, keyPem] = test::MakeEphemeralCertKey();
  HttpServerConfig cfg = MakeConfig(4U);
  cfg.withTlsCertKeyMemory(certPem, keyPem);
  MultiHttpServer multi(std::move(cfg));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("TLS"); });
  auto handle = multi.startDetached();
  EXPECT_EQ(NbResumed(multi.port(), NewTlsSessions(multi.port())), 0);

  PostConfigUpdateToAllWorkers(multi, [](HttpServerConfig& config) { config.tls.withTlsSessionTickets(true); });
  EXPECT_EQ(NbResumed(multi.port(), NewTlsSessions(multi.port())), 16);

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, SessionTicketSettingsUpdateRenewsTheKeysOfAllWorkers) {
  const auto [certPem, keyPem] = test::MakeEphemeralCertKey();
  HttpServerConfig cfg = MakeConfig(4U);
  cfg.withTlsCertKeyMemory(certPem, keyPem);
  cfg.tls.withTlsSessionTickets(true);
  MultiHttpServer multi(std::move(cfg));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("TLS"); });
  auto handle = multi.startDetached();
  const auto port = multi.port();

  // Another TLS setting: the keys are kept.
  TlsSessions sessions = NewTlsSessions(port);
  PostConfigUpdateToAllWorkers(multi, [](HttpServerConfig& config) { config.withTlsHandshakeTimeout(5s); });
  EXPECT_EQ(NbResumed(port, sessions), 16);

  const auto expectRenewedKeys = [&multi, port](std::string_view name, auto updater) {
    const TlsSessions previous = NewTlsSessions(port);
    PostConfigUpdateToAllWorkers(multi, updater);
    EXPECT_EQ(NbResumed(port, previous), 0) << name;
    EXPECT_EQ(NbResumed(port, NewTlsSessions(port)), 16) << name;
  };
  expectRenewedKeys("maxKeys", [](HttpServerConfig& config) { config.tls.withTlsSessionTicketMaxKeys(3); });
  expectRenewedKeys("lifetime", [](HttpServerConfig& config) { config.tls.withTlsSessionTicketLifetime(1h); });
  expectRenewedKeys("static", [](HttpServerConfig& config) { config.tls.withTlsSessionTicketKey({}); });
  expectRenewedKeys("no static", [](HttpServerConfig& config) { config.tls.clearTlsSessionTicketKeys(); });

  // Two updates in a row: the workers do not apply them in step.
  sessions = NewTlsSessions(port);
  multi.postConfigUpdate([](HttpServerConfig& config) { config.tls.withTlsSessionTickets(false); });
  PostConfigUpdateToAllWorkers(multi, [](HttpServerConfig& config) { config.tls.withTlsSessionTickets(true); });
  EXPECT_EQ(NbResumed(port, sessions), 0);
  EXPECT_EQ(NbResumed(port, NewTlsSessions(port)), 16);

  handle.stop();
  handle.rethrowIfError();
}
#endif

// This test only validates that two servers can bind the same port with SO_REUSEPORT enabled
// and accept at least one connection each. It does not attempt to assert load distribution.

TEST(HttpMultiReusePort, TwoServersBindSamePort) {
  SingleHttpServer serverA(MakeConfig());
  serverA.router().setDefault([](const HttpRequestView&) { return HttpResponse("AAAA"); });

  const auto port = serverA.port();

  SingleHttpServer serverB(MakeConfig().withPort(port));
  serverB.router().setDefault([](const HttpRequestView&) { return HttpResponse("BBBB"); });

  serverA.start();
  serverB.start();

  test::WaitForServer(serverA);
  test::WaitForServer(serverB);

  bool hasA = false;
  bool hasB = false;
  for (int i = 0; i < 1000 && !(hasA && hasB); ++i) {
    std::string retryResp = test::simpleGet(port, "/test");
    if (retryResp.ends_with("AAAA")) {
      hasA = true;
    }
    if (retryResp.ends_with("BBBB")) {
      hasB = true;
    }
  }

  serverA.stop();
  serverB.stop();

  // At least one of the responses should contain body A and one body B
  // Because of hashing, both could come from same server but with two sequential connects
  // we expect distribution eventually, so tolerate the rare case of both identical by allowing either pattern
#ifdef AERONET_MACOS
  // macOS kernel routes all SO_REUSEPORT loopback traffic to the most recently bound socket.
  // This is a known FreeBSD-inherited kernel limitation. The recommended fix is to use
  // MultiHttpServer which uses shared-fd accept() distribution on macOS instead.
  EXPECT_TRUE(hasA || hasB);
#elifdef AERONET_WINDOWS
  // SO_REUSEPORT is not available on Windows; SO_REUSEADDR allows port sharing but
  // the kernel does not load-balance — all connections go to one socket.
  EXPECT_TRUE(hasA || hasB);
#else
  EXPECT_TRUE(hasA);
  EXPECT_TRUE(hasB);
#endif
}

TEST(MultiHttpServer, BeginDrainClosesKeepAliveConnections) {
  HttpServerConfig cfg = MakeConfig(2U);
  cfg.enableKeepAlive = true;
  MultiHttpServer multi(std::move(cfg));
  const auto port = multi.port();

  multi.router().setDefault([]([[maybe_unused]] const HttpRequestView& req) { return HttpResponse("OK"); });

  auto handle = multi.startDetachedAndStopWhen({});

  test::ClientConnection cnx(port);
  const NativeHandle fd = cnx.fd();

  const auto connectionClosedHeaderRaw = MakeHttp1HeaderLine(http::Connection, http::close);

  test::sendAll(fd, BuildRawHttp11("GET", "/", MakeHttp1HeaderLine(http::Connection, http::keepalive)));
  const auto initial = test::recvWithTimeout(fd);
  ASSERT_FALSE(initial.contains(connectionClosedHeaderRaw));

  multi.beginDrain(200ms);
  EXPECT_TRUE(multi.isDraining());

  // During drain, listener remains open to allow health probe connections
  // Existing keep-alive connections will receive Connection: close on next response
  test::sendAll(fd, BuildRawHttp11("GET", "/two", MakeHttp1HeaderLine(http::Connection, http::keepalive)));
  const auto drained = test::recvWithTimeout(fd);
  EXPECT_TRUE(drained.contains(connectionClosedHeaderRaw));

  EXPECT_TRUE(test::WaitForPeerClose(fd, 500ms));

  handle.stop();
  EXPECT_FALSE(handle.started());
  handle.rethrowIfError();
}

TEST(MultiHttpServer, RapidStartStopCycles) {
  // Keep cycles modest to avoid lengthening normal test runtime too much; adjust if needed.
  MultiHttpServer multi(MakeConfig(2U));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("S"); });
  for (int statePos = 0; statePos < 100; ++statePos) {
    auto handle = multi.startDetached();
    ASSERT_TRUE(handle.started());
    handle.stop();
    EXPECT_FALSE(handle.started());
    handle.rethrowIfError();
  }
}

TEST(MultiHttpServer, StartDetachedStopsWhenPredicateFires) {
  MultiHttpServer multi(MakeConfig(1U));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("Predicate"); });

  struct PredicateState {
    std::atomic<bool> stop{false};
    std::atomic<bool> observed{false};
    std::atomic<int> invocations{0};
  };

  auto state = std::make_shared<PredicateState>();
  auto handle = multi.startDetachedAndStopWhen([state] {
    state->invocations.fetch_add(1, std::memory_order_relaxed);
    if (!state->stop.load(std::memory_order_relaxed)) {
      return false;
    }
    state->observed.store(true, std::memory_order_relaxed);
    return true;
  });

  test::WaitForServer(multi);

  auto port = multi.port();
  ASSERT_GT(port, 0);
  auto resp = test::simpleGet(port, "/predicate");
  EXPECT_TRUE(resp.contains("Predicate"));

  // The worker evaluates the predicate once per poll cycle (1 ms), but a loaded machine can keep it off the CPU for
  // much longer: the wait does not scale with the poll interval, and ends as soon as the predicate fires.
  state->stop.store(true, std::memory_order_relaxed);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!state->observed.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }

  EXPECT_TRUE(state->observed.load(std::memory_order_relaxed));
  EXPECT_GT(state->invocations.load(std::memory_order_relaxed), 0);

  handle.stop();
  handle.rethrowIfError();
}

// Verifies that MultiHttpServer can be stopped and started again (restart) while reusing the same port by default.
// SingleHttpServer itself remains single-shot; restart creates fresh SingleHttpServer instances internally.
#ifdef AERONET_LINUX
TEST(MultiHttpServer, EphemeralPortStaysReservedWhileStopped) {
  // The ephemeral port is rebound on restart: while stopped, it must not be obtainable by another process, which the
  // restart would otherwise silently share incoming connections with (SO_REUSEPORT).
  MultiHttpServer multi(MakeConfig(2U));
  multi.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.path()); });
  const auto port = multi.port();

  // No request before the checks: the server closes 'Connection: close' connections first, and their TIME_WAIT state
  // would then also prevent the plain bind.
  for (int cycle = 0; cycle < 2; ++cycle) {
    auto handle = multi.startDetached();
    handle.stop();
    EXPECT_FALSE(test::PortIsFreeForPlainBind(port));
  }

  auto handle = multi.startDetached();
  EXPECT_EQ(multi.port(), port);
  EXPECT_TRUE(test::simpleGet(port, "/restarted").contains("/restarted"));
  handle.stop();
}
#endif

TEST(MultiHttpServer, RestartBasicSamePort) {
  MultiHttpServer multi(MakeConfig(2U));
  multi.router().setDefault([](const HttpRequestView&) { return HttpResponse("Phase1"); });
  auto handle1 = multi.startDetached();
  const auto p1 = multi.port();
  ASSERT_GT(p1, 0);
  auto r1 = test::simpleGet(p1, "/a", {});
  ASSERT_EQ(r1.statusCode, http::StatusCodeOK);
  ASSERT_TRUE(r1.body.contains("Phase1"));
  handle1.stop();
  handle1.rethrowIfError();

#ifdef AERONET_WINDOWS
  // Allow extra time for OS-level socket and thread cleanup before rebinding.
  std::this_thread::sleep_for(50ms);
#endif

  // Change handler before restart; old servers are discarded, so new handler should take effect.
  multi.router().setDefault([](const HttpRequestView&) { return HttpResponse("Phase2"); });
  auto handle2 = multi.startDetached();
  const auto p2 = multi.port();  // same port expected unless user reset cfg.port in between
  EXPECT_EQ(p1, p2);
  auto r2 = test::simpleGet(p2, "/b", {});
  ASSERT_EQ(r2.statusCode, http::StatusCodeOK);
  EXPECT_TRUE(r2.body.contains("Phase2"));
  handle2.stop();
  handle2.rethrowIfError();
}

TEST(MultiHttpServerCopy, CopyConstructWhileStopped) {
  MultiHttpServer original(MakeConfig(2U));
  original.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("COPY-CONST"); });

  const auto expectedThreads = original.nbThreads();
  const auto expectedPort = original.port();

  MultiHttpServer clone(original);
  original.stop();

  EXPECT_EQ(clone.nbThreads(), expectedThreads);
  EXPECT_EQ(clone.port(), expectedPort);

  auto handle = clone.startDetached();
  auto resp = test::simpleGet(clone.port(), "/copy-construct");
  EXPECT_TRUE(resp.ends_with("COPY-CONST"));
  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServerCopy, CopyAssignWhileStopped) {
  MultiHttpServer assigned;
  {
    MultiHttpServer source(MakeConfig(2U));
    source.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("COPY-ASSIGN"); });
    assigned = source;
  }

  EXPECT_FALSE(assigned.empty());
  EXPECT_EQ(assigned.nbThreads(), 2U);

  auto handle = assigned.startDetached();
  auto resp = test::simpleGet(assigned.port(), "/copy-assign");
  EXPECT_TRUE(resp.ends_with("COPY-ASSIGN"));
  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServerCopy, CopyConstructWhileRunningThrows) {
  MultiHttpServer original(MakeConfig(2U));
  original.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("RUN"); });

  auto handle = original.startDetached();
  ASSERT_TRUE(handle.started());

  auto resp = test::simpleGet(original.port(), "/run");
  EXPECT_TRUE(resp.ends_with("RUN"));

  EXPECT_THROW({ (void)MultiHttpServer(original); }, std::logic_error);
  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServerCopy, CopyAssignWhileRunningThrows) {
  MultiHttpServer target(MakeConfig(2U));
  MultiHttpServer source(MakeConfig(2U));

  source.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("RUN"); });

  auto handle = source.startDetached();
  ASSERT_TRUE(handle.started());

  auto resp = test::simpleGet(source.port(), "/run");
  EXPECT_TRUE(resp.ends_with("RUN"));

  EXPECT_THROW({ target = source; }, std::logic_error);
  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, MoveThenRestartDifferentConfig) {
  MultiHttpServer multi(MakeConfig(1U));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("R1"); });

  auto port = multi.port();

  auto handle = multi.startDetached();

  static constexpr std::size_t kBodySize = 512;

  auto bodySzStr = std::to_string(kBodySize);

  std::string req = "POST /p HTTP/1.1\r\nHost: test\r\nConnection: close\r\n";
  req.append("Content-Length: ").append(bodySzStr).append("\r\n\r\n");
  req.append(kBodySize, 'X');

  std::string resp1 = test::sendAndCollect(port, req);

  EXPECT_TRUE(resp1.starts_with("HTTP/1.1 200"));

  multi.postConfigUpdate([](HttpServerConfig& serverCfg) { serverCfg.maxBodyBytes = kBodySize - 1; });

  std::this_thread::sleep_for(2ms);  // allow config to propagate

  auto firstPort = multi.port();
  ASSERT_GT(firstPort, 0);
  handle.stop();
  EXPECT_FALSE(multi.isRunning());
  handle.rethrowIfError();

  // Direct access not exposed; emulate by move-assigning a new wrapper then restarting (validates restart still works
  // after move too).
  MultiHttpServer moved(std::move(multi));

  // We can't directly change baseConfig; for this focused test we'll just check that keeping existing port works.
  moved.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("R2"); });
  handle = moved.startDetached();
  auto secondPort = moved.port();

  std::string resp2 = test::sendAndCollect(secondPort, req);

  EXPECT_TRUE(resp2.starts_with("HTTP/1.1 413 Payload Too Large"));

  EXPECT_EQ(firstPort, secondPort);  // Documented default behavior (same port unless baseConfig mutated externally)
  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, MoveWhileRunning) {
  MultiHttpServer multi(MakeConfig());
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("BeforeMove"); });
  auto handle = multi.startDetached();
  auto port = multi.port();
  ASSERT_GT(port, 0);
  auto resp1 = test::simpleGet(port, "/pre", {});
  ASSERT_EQ(resp1.statusCode, 200);
  ASSERT_TRUE(resp1.body.ends_with("BeforeMove"));

  // Move the running server
  MultiHttpServer moved(std::move(multi));
  auto resp2 = test::simpleGet(port, "/post", {});
  EXPECT_EQ(resp2.statusCode, 200);
  EXPECT_TRUE(resp2.body.ends_with("BeforeMove"));

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, MoveAssignmentWhileRunning) {
  // Source server
  MultiHttpServer src(MakeConfig());
  src.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("SrcBody"); });
  auto srcHandle = src.startDetached();
  auto srcPort = src.port();
  ASSERT_GT(srcPort, 0);
  // Destination server already running with a different body
  MultiHttpServer dst(MakeConfig());
  dst.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("DstOriginal"); });
  auto dstHandle = dst.startDetached();
  auto dstPort = dst.port();
  ASSERT_GT(dstPort, 0);
  ASSERT_NE(srcPort, dstPort) << "Ephemeral ports unexpectedly collided";
  // Sanity: both respond with their respective bodies
  auto preSrc = test::simpleGet(srcPort, "/preSrc", {});
  auto preDst = test::simpleGet(dstPort, "/preDst", {});
  ASSERT_TRUE(preSrc.body.ends_with("SrcBody"));
  ASSERT_TRUE(preDst.body.ends_with("DstOriginal"));

  // Stop both handles before performing any move operations
  // Note: With AsyncHandle pattern, you should stop servers before moving them
  srcHandle.stop();
  dstHandle.stop();

  // Now we can safely move-assign after servers are stopped
  dst = std::move(src);
  EXPECT_EQ(dst.port(), srcPort);

  srcHandle.rethrowIfError();
  dstHandle.rethrowIfError();
}

TEST(MultiHttpServer, AsyncHandleMoveConstructorAndAssignment) {
  MultiHttpServer multiA(MakeConfig(1U));
  multiA.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("MA"); });

  // start and obtain a handle
  auto hA = multiA.startDetached();
  ASSERT_TRUE(hA.started());
  std::this_thread::sleep_for(5ms);

  // Move-construct from hA -> hB
  auto hB = std::move(hA);
  EXPECT_TRUE(hB.started());
  EXPECT_FALSE(hA.started());  // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  // Start another server to provide a second handle for move-assignment
  MultiHttpServer multiB(MakeConfig(1U));
  multiB.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("MB"); });
  auto hC = multiB.startDetached();
  ASSERT_TRUE(hC.started());
  std::this_thread::sleep_for(5ms);

  // Move-assign hB into hC
  hC = std::move(hB);
  // After move assignment, source is moved-from
  EXPECT_FALSE(hB.started());  // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  // Destination now should be running
  EXPECT_TRUE(hC.started());

  // Stop and rethrow to ensure clean shutdown
  hC.stop();
  EXPECT_FALSE(hC.started());
  hC.rethrowIfError();
}

TEST(MultiHttpServer, SelfAssignmentsAreNoOps) {
  MultiHttpServer multi(MakeConfig(1U));
  const auto originalPort = multi.port();

  auto& copyAlias = multi;
  multi = copyAlias;
  auto& moveAlias = multi;
  multi = std::move(moveAlias);

  EXPECT_EQ(multi.port(), originalPort);
  auto handle = multi.startDetached();
  auto& handleAlias = handle;
  handle = std::move(handleAlias);
  EXPECT_TRUE(handle.started());
  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, WorkerErrorsAreRetainedAfterStop) {
  MultiHttpServer multi(MakeConfig(2U));
  for (int i = 0; i < 2; ++i) {
    std::atomic<int> predicateCalls{0};
    std::atomic<bool> errorThrown{false};

    auto handle = multi.startDetachedAndStopWhen([&predicateCalls, &errorThrown, i] {
      predicateCalls.fetch_add(1, std::memory_order_relaxed);
      if (!errorThrown.exchange(true, std::memory_order_relaxed)) {
        if (i == 0) {
          throw std::runtime_error("worker error");
        }
        // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
        throw 42;
      }
      return false;
    });

    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (predicateCalls.load(std::memory_order_relaxed) < 2 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    EXPECT_GE(predicateCalls.load(std::memory_order_relaxed), 2);

    handle.stop();
    if (i == 0) {
      EXPECT_THROW(handle.rethrowIfError(), std::runtime_error);
    } else {
      EXPECT_THROW(handle.rethrowIfError(), int);
    }
  }
}

TEST(MultiHttpServer, AggregatedStatsJsonAndSetters) {
  // Test AggregatedStats::json_str()
  MultiHttpServer::AggregatedStats stats;
  ServerStats s1;
  s1.totalRequestsServed = 1;
  ServerStats s2;
  s2.totalRequestsServed = 2;
  stats.per.push_back(s1);
  stats.per.push_back(s2);
  auto json = stats.json_str();
  ASSERT_FALSE(json.empty());
  EXPECT_EQ(json.front(), '[');
  EXPECT_EQ(json.back(), ']');
  // Should contain two object markers
  size_t objs = 0;
  for (size_t pos = 0; pos + 1 < json.size(); ++pos) {
    if (json[pos] == '{' && json[pos + 1] == '"') {
      ++objs;
    }
  }
  EXPECT_GE(objs, 2U);

  Router router;

  auto& testCbHandler = router.setPath(http::Method::GET, "/test-cb",
                                       [](const HttpRequestView& req) { return req.makeResponse("Cool"); });

  testCbHandler.after([](const HttpRequestView&, HttpResponse& resp) { resp.headerAddLine("x-after-cb", "Yes"); });

  MultiHttpServer multi(MakeConfig(8U), std::move(router));

  std::atomic<int> errorsCount{0};
  multi.setParserErrorCallback([&](http::StatusCode) { errorsCount.fetch_add(1, std::memory_order_relaxed); });

  std::atomic<int> metricsCbCount{0};
  multi.setMetricsCallback(
      [&](const SingleHttpServer::RequestMetrics&) { metricsCbCount.fetch_add(1, std::memory_order_relaxed); });

  std::atomic<int> expectCbCount{0};
  multi.setExpectationHandler([&expectCbCount](const HttpRequestView& /*req*/,
                                               std::string_view /*token*/) -> SingleHttpServer::ExpectationResult {
    expectCbCount.fetch_add(1, std::memory_order_relaxed);
    SingleHttpServer::ExpectationResult expect;
    expect.kind = SingleHttpServer::ExpectationResultKind::Continue;
    return expect;
  });

  std::atomic<int> middlewareCbCount{0};
  multi.setMiddlewareMetricsCallback([&](const MiddlewareMetrics& metrics) {
    EXPECT_EQ(metrics.requestPath, "/test-cb");
    middlewareCbCount.fetch_add(1, std::memory_order_relaxed);
  });

  // start the server briefly
  auto handle = multi.startDetached();

  // Send a normal request to exercise metrics callback
  {
    auto resp = test::simpleGet(multi.port(), "/test-cb");

    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
    EXPECT_TRUE(resp.contains("x-after-cb: Yes"));
  }

  // Send a malformed request to trigger parser error callback (e.g., invalid start-line)
  {
    test::ClientConnection cnx(multi.port());
    NativeHandle fd = cnx.fd();
    std::string bad = "BADREQUEST /somepath whatever\r\n\r\n";
    test::sendAll(fd, bad);
    // peer may be closed; just ignore the response
    auto resp = test::recvWithTimeout(fd);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 501")) << resp;
  }

  // Validate callbacks were invoked at least once where applicable
  for (int attempts = 0; attempts < 50 && errorsCount.load(std::memory_order_relaxed) == 0; ++attempts) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(errorsCount.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(metricsCbCount.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(middlewareCbCount.load(std::memory_order_relaxed), 1);

  // After start, attempting to set callbacks should throw logic_error
  EXPECT_THROW(multi.setParserErrorCallback({}), std::logic_error);
  EXPECT_THROW(multi.setMetricsCallback({}), std::logic_error);
  EXPECT_THROW(multi.setExpectationHandler({}), std::logic_error);
  EXPECT_THROW(multi.setMiddlewareMetricsCallback({}), std::logic_error);

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, AutoThreadCountConstructor) {
  MultiHttpServer multi(MakeConfig());
  // Port should be resolved immediately at construction time.
  EXPECT_GT(multi.port(), 0);

  multi.router().setDefault([](const HttpRequestView&) { return HttpResponse("Auto"); });
  auto handle = multi.startDetached();
  auto port = multi.port();
  ASSERT_GT(port, 0);
  auto resp = test::simpleGet(port, "/");
  EXPECT_TRUE(resp.contains("Auto"));
  auto stats = multi.stats();
  EXPECT_GE(stats.per.size(), static_cast<std::size_t>(1));
  handle.stop();
  EXPECT_FALSE(handle.started());
  handle.rethrowIfError();
}

TEST(MultiHttpServer, MoveConstruction) {
  MultiHttpServer original(HttpServerConfig{});  // auto threads
  EXPECT_GT(original.port(), 0);                 // resolved at construction
  original.router().setDefault([](const HttpRequestView&) { return HttpResponse("Move"); });
  auto port = original.port();
  ASSERT_GT(port, 0);
  // Move into new instance
  MultiHttpServer moved(std::move(original));
  auto handle = moved.startDetached();
  // Original should no longer be running (state moved)
  EXPECT_FALSE(moved.port() == 0);
  // Basic request still works after move
  auto resp = test::simpleGet(moved.port(), "/mv");
  EXPECT_TRUE(resp.contains("Move"));
  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, DefaultConstructorAndMoveAssignment) {
  MultiHttpServer source(MakeConfig());  // not started yet
  EXPECT_GT(source.port(), 0);
  source.router().setDefault([](const HttpRequestView&) { return HttpResponse("MoveAssign"); });
  const auto originalPort = source.port();
  const auto originalThreads = source.nbThreads();
  ASSERT_GE(originalThreads, 1U);

  MultiHttpServer target;  // default constructed inert target
  EXPECT_FALSE(target.isRunning());
  EXPECT_EQ(target.nbThreads(), 0U);

  // Move BEFORE start
  target = std::move(source);
  EXPECT_EQ(target.port(), originalPort);
  EXPECT_EQ(target.nbThreads(), originalThreads);
  EXPECT_FALSE(target.isRunning());

  // Start after move
  auto handle = target.startDetached();
  ASSERT_TRUE(handle.started());
  auto resp = test::simpleGet(target.port(), "/ma");
  EXPECT_TRUE(resp.contains("MoveAssign"));
  handle.stop();
  EXPECT_FALSE(handle.started());
  handle.rethrowIfError();
}

TEST(MultiHttpServer, BlockingRunMethod) {
  // Test the blocking run() method which should start servers and block until completion
  MultiHttpServer multi(MakeConfig(2U));

  multi.router().setDefault(
      [](const HttpRequestView& req) { return HttpResponse("Blocking:" + std::string(req.path())); });

  auto port = multi.port();
  ASSERT_GT(port, 0);

  // Launch run() in a background thread since it blocks
  std::jthread serverThread([&multi] {
    multi.run();  // This will block until servers complete
  });

  // Verify servers are running and responsive. The request is only answered once run() has started the servers,
  // which guarantees the 'already running' check below cannot race with run() in serverThread (otherwise, the
  // second run() could win, and serverThread would terminate the process with an uncaught std::logic_error).
  auto resp1 = test::simpleGet(port, "/test");
  EXPECT_TRUE(resp1.contains("Blocking:/test"));

  EXPECT_THROW(multi.run(), std::logic_error);  // already running

  // Trigger graceful drain with short timeout to cause run() to complete
  // beginDrain() is safe to call concurrently with run()
  multi.beginDrain(100ms);

  // Wait for run() to complete
  serverThread.join();
}

TEST(MultiHttpServer, BlockingRunReturnsWhenNoWorkerCanStart) {
  // Every worker fails to start (its access log file cannot be opened): run() must return instead of waiting forever
  // for one of them to be running.
  const auto missingDir = std::filesystem::temp_directory_path() / "aeronet-missing-access-log-dir";
  ASSERT_FALSE(std::filesystem::exists(missingDir));
  HttpServerConfig cfg = MakeConfig(2U);
  cfg.accessLog.sink = AccessLogConfig::Sink::File;
  cfg.accessLog.filePath = (missingDir / "access.log").string();
  MultiHttpServer multi(std::move(cfg));

  auto runResult = std::async(std::launch::async, [&multi] { multi.run(); });
  const bool returned = runResult.wait_for(5s) == std::future_status::ready;
  if (!returned) {
    multi.stop();  // unblocks run(), so that a regression fails this test instead of hanging it
  }
  runResult.get();
  EXPECT_TRUE(returned);
}

TEST(MultiHttpServer, RunStopAndRestart) {
  // Test that run() properly cleans up and allows restart
  MultiHttpServer multi(MakeConfig(2U));

  multi.router().setDefault([](const HttpRequestView&) { return HttpResponse("First"); });

  auto port = multi.port();

  // First run cycle
  auto handle = multi.startDetached();

  EXPECT_TRUE(multi.isRunning());

  auto resp1 = test::simpleGet(port, "/");
  EXPECT_TRUE(resp1.contains("First"));

  // Update handler for second run
  multi.postRouterUpdate(
      [](Router& router) { router.setDefault([](const HttpRequestView& req) { return req.makeResponse("Second"); }); });

  std::this_thread::sleep_for(2ms);  // allow update to propagate

  multi.beginDrain(100ms);
  handle.stop();

  EXPECT_FALSE(multi.isRunning());
  handle.rethrowIfError();

#ifdef AERONET_WINDOWS
  // Allow extra time for OS-level socket and thread cleanup before rebinding.
  std::this_thread::sleep_for(50ms);
#endif

  // Second run cycle
  handle = multi.startDetached();

  auto resp2 = test::simpleGet(port, "/");
  EXPECT_FALSE(resp2.contains("First"));
  EXPECT_TRUE(resp2.contains("Second"));

  multi.beginDrain(100ms);
  handle.stop();
  handle.rethrowIfError();
}

namespace {

// Changes the routes while several event loops run.
class MultiHttpServerRouterUpdate : public testing::Test {
 protected:
  static constexpr int kNbRequests = 32;

  // Runs 'check' on the router of each server, once it applied the updates posted before.
  void checkRouters(const std::function<void(Router&)>& check) {
    std::latch remaining(static_cast<std::ptrdiff_t>(multi.nbThreads()));
    multi.postRouterUpdate([&check, &remaining](Router& router) {
      check(router);
      remaining.count_down();
    });
    remaining.wait();
  }

  // Each request has its own connection, for the kernel to spread them over the event loops.
  void expectResponses(std::string_view target, std::string_view status, std::string_view content = {}) {
    checkRouters([](Router&) {});
    test::RequestOptions opts;
    opts.target = target;
    opts.headers.emplace_back(http::Origin, "https://example.com");
    for (int reqPos = 0; reqPos < kNbRequests; ++reqPos) {
      const std::string resp = test::requestOrThrow(multi.port(), opts);
      ASSERT_TRUE(resp.starts_with(status)) << resp;
      ASSERT_TRUE(resp.contains(content)) << resp;
    }
  }

  MultiHttpServer multi{MakeConfig(4U)};
  MultiHttpServer::AsyncHandle handle = multi.startDetached();
};

}  // namespace

TEST_F(MultiHttpServerRouterUpdate, SetPath) {
  multi.router().setPath(http::Method::GET, "/normal", [](const HttpRequestView&) { return HttpResponse("normal"); });
  multi.router().setPath(http::Method::GET | http::Method::POST, "/streaming/{id}",
                         [](const HttpRequestView&, HttpResponseWriter& writer) {
                           writer.writeBody("streaming");
                           writer.end();
                         });
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  multi.router().setPath(http::Method::GET, "/async",
                         [](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse("async"); });
#endif

  expectResponses("/normal", "HTTP/1.1 200", "normal");
  expectResponses("/streaming/1", "HTTP/1.1 200", "streaming");
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  expectResponses("/async", "HTTP/1.1 200", "async");
#endif
}

TEST_F(MultiHttpServerRouterUpdate, FromHandler) {
  multi.router().setPath(http::Method::GET, "/add", [this](const HttpRequestView&) {
    multi.router().setPath(http::Method::GET, "/new", [](const HttpRequestView&) { return HttpResponse("new"); });
    return HttpResponse("added");
  });
  checkRouters([](Router&) {});
  EXPECT_TRUE(test::simpleGet(multi.port(), "/add").contains("added"));
  expectResponses("/new", "HTTP/1.1 200", "new");
}

TEST_F(MultiHttpServerRouterUpdate, SetDefault) {
  multi.router().setDefault([](const HttpRequestView&) { return HttpResponse("normal"); });
  expectResponses("/any", "HTTP/1.1 200", "normal");

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  multi.router().setDefault([](HttpRequestView&) -> RequestTask<HttpResponse> { co_return HttpResponse("async"); });
  expectResponses("/any", "HTTP/1.1 200", "async");
#endif

  multi.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody("streaming");
    writer.end();
  });
  expectResponses("/any", "HTTP/1.1 200", "streaming");
}

TEST_F(MultiHttpServerRouterUpdate, GlobalMiddleware) {
  std::atomic<int> nbPreCalls{0};
  multi.router()
      .setDefault([](const HttpRequestView&) { return HttpResponse("body"); })
      .addRequestMiddleware([&nbPreCalls](HttpRequestView&) {
        ++nbPreCalls;
        return MiddlewareResult::Continue();
      })
      .addResponseMiddleware([](const HttpRequestView&, HttpResponse& resp) { resp.header("x-global-post", "yes"); });

  expectResponses("/any", "HTTP/1.1 200", MakeHttp1HeaderLine("x-global-post", "yes"));
  EXPECT_EQ(nbPreCalls.load(), kNbRequests);
}

TEST_F(MultiHttpServerRouterUpdate, RouterReplacementAndClear) {
  Router router;
  router.setPath(http::Method::GET, "/replaced", [](const HttpRequestView&) { return HttpResponse("replaced"); });
  multi.router() = std::move(router);
  expectResponses("/replaced", "HTTP/1.1 200", "replaced");

  multi.router().clear();
  expectResponses("/replaced", "HTTP/1.1 404");
}

TEST_F(MultiHttpServerRouterUpdate, PathMiddlewareAndCors) {
  std::atomic<int> nbPreCalls{0};
  multi.router()
      .setPath(http::Method::GET, "/configured", [](const HttpRequestView&) { return HttpResponse("body"); })
      .before([&nbPreCalls](HttpRequestView&) {
        ++nbPreCalls;
        return MiddlewareResult::Continue();
      })
      .after([](const HttpRequestView&, HttpResponse& resp) { resp.header("x-path-post", "yes"); })
      .cors(CorsPolicy(CorsPolicy::Active::On).allowOrigin("https://example.com"));

  expectResponses("/configured", "HTTP/1.1 200", MakeHttp1HeaderLine("x-path-post", "yes"));
  EXPECT_EQ(nbPreCalls.load(), kNbRequests);
  expectResponses("/configured", "HTTP/1.1 200",
                  MakeHttp1HeaderLine(http::AccessControlAllowOrigin, "https://example.com"));
}

// The entry of each server is configured exactly once, also when other routes were registered in the meantime.
TEST_F(MultiHttpServerRouterUpdate, PathConfiguredOnceInEachServer) {
  const auto handler = [](const HttpRequestView&) { return HttpResponse("body"); };
  auto route = multi.router().setPath(http::Method::GET, "/route", handler);
  for (int routePos = 0; routePos < 64; ++routePos) {
    multi.router().setPath(http::Method::GET, "/other-" + std::to_string(routePos), handler);
  }
  route.before([](HttpRequestView&) { return MiddlewareResult::Continue(); })
      .after([](const HttpRequestView&, HttpResponse&) {})
      .cors(CorsPolicy(CorsPolicy::Active::On).allowAnyOrigin())
      .maxBodyBytes(42)
      .maxHeaderBytes(4242)
      .timeout(30s);

  checkRouters([](Router& router) {
    const auto result = router.match(http::Method::GET, "/route");
    ASSERT_NE(result.requestHandler(), nullptr);
    EXPECT_TRUE(*result.requestHandler());
    ASSERT_EQ(result.preMiddlewareRange().size(), 1U);
    EXPECT_TRUE(result.preMiddlewareRange().front());
    ASSERT_EQ(result.postMiddlewareRange().size(), 1U);
    EXPECT_TRUE(result.postMiddlewareRange().front());
    EXPECT_NE(result.corsPolicy(), nullptr);
    EXPECT_EQ(result.pathConfig().maxBodyBytes, 42U);
    EXPECT_EQ(result.pathConfig().maxHeaderBytes, 4242U);
    EXPECT_EQ(result.pathConfig().requestTimeout, 30s);
    EXPECT_TRUE(router.match(http::Method::GET, "/other-0").preMiddlewareRange().empty());
  });
}

// The state of a posted updater is not shared between the event loops.
TEST_F(MultiHttpServerRouterUpdate, PostedUpdaterIsCopiedForEachServer) {
  std::atomic<int> nbFirstCalls{0};
  multi.postRouterUpdate([&nbFirstCalls, called = false](Router&) mutable {
    if (!std::exchange(called, true)) {
      ++nbFirstCalls;
    }
  });
  checkRouters([](Router&) {});
  EXPECT_EQ(nbFirstCalls.load(), 4);
}

TEST(MultiHttpServer, RunUntilStopsWhenPredicateFires) {
  MultiHttpServer multi(MakeConfig(2U));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("RunUntil"); });

  std::atomic<bool> done = false;
  std::jthread runner([&multi, &done](std::stop_token st) {
    multi.runUntil([&done, &st] { return done.load(std::memory_order_relaxed) || st.stop_requested(); });
  });

  // Wait for the server to be running to avoid race condition where rebuildServers destroys the listener
  test::WaitForServer(multi);

  auto port = multi.port();
  ASSERT_GT(port, 0);

  auto resp = test::simpleGet(port, "/run-until");
  EXPECT_TRUE(resp.contains("RunUntil"));

  done.store(true, std::memory_order_relaxed);
  runner.join();

  EXPECT_FALSE(multi.isRunning());
}

namespace {

void RequestStopFromHandler(MultiHttpServer& multi) {
  try {
    static_cast<void>(test::simpleGet(multi.port(), "/stop"));
  } catch (const std::exception& ex) {
    // The response may be cut by the stop.
    log::info("Exception caught while performing simpleGet to /stop: {}", ex.what());
  }
}

}  // namespace

TEST(MultiHttpServer, StopFromHandlerOfStartedServer) {
  // From an event-loop thread, stop() must neither join it (std::terminate) nor wait for the threads to be joined.
  MultiHttpServer multi(MakeConfig(2U));
  multi.router().setPath(http::Method::GET, "/stop", [&multi](const HttpRequestView& req) {
    multi.stop();
    return req.makeResponse("stopping");
  });

  multi.start();
  const auto port = multi.port();
  RequestStopFromHandler(multi);
  EXPECT_TRUE(test::WaitForListenerClosed(port, 2s));
  EXPECT_TRUE(multi.isRunning());  // its threads are not joined yet

  multi.stop();  // joins the event-loop threads, which already stopped by themselves
  EXPECT_FALSE(multi.isRunning());

  multi.start();  // restartable
  EXPECT_TRUE(test::simpleGet(port, "/").contains("404"));
  multi.stop();
}

TEST(MultiHttpServer, StopFromHandlerOfBlockingRun) {
  // run() joins every worker, including the one calling stop(): stop() must not wait for run() to complete.
  MultiHttpServer multi(MakeConfig(2U));
  multi.router().setPath(http::Method::GET, "/stop", [&multi](const HttpRequestView& req) {
    multi.stop();
    return req.makeResponse("stopping");
  });

  auto runResult = std::async(std::launch::async, [&multi] { multi.run(); });
  ASSERT_TRUE(test::WaitForServer(multi));
  RequestStopFromHandler(multi);
  EXPECT_EQ(runResult.wait_for(5s), std::future_status::ready);
  runResult.get();
  EXPECT_FALSE(multi.isRunning());
}

TEST(MultiHttpServer, StartDetachedWithStopTokenStopsOnRequest) {
  MultiHttpServer multi(MakeConfig(1U));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("Token"); });

  std::stop_source stopSource;
  auto handle = multi.startDetachedWithStopToken(stopSource.get_token());

  auto port = multi.port();
  ASSERT_GT(port, 0);
  auto resp = test::simpleGet(port, "/token");
  EXPECT_TRUE(resp.contains("Token"));

  std::promise<void> initialUpdate;
  multi.postRouterUpdate([&initialUpdate](Router&) { initialUpdate.set_value(); });
  EXPECT_EQ(initialUpdate.get_future().wait_for(200ms), std::future_status::ready);

  stopSource.request_stop();
  EXPECT_TRUE(test::WaitForListenerClosed(port, 2s))
      << "MultiHttpServer should close its listener once the stop token fires";

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServer, DefaultStopTokenDoesNotRequestStop) {
  MultiHttpServer multi(MakeConfig(1U));
  multi.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("No token"); });

  auto handle = multi.startDetachedWithStopToken(std::stop_token{});
  const auto resp = test::simpleGet(multi.port(), "/no-token");

  EXPECT_TRUE(resp.contains("No token")) << resp;
  handle.stop();
  handle.rethrowIfError();
}

#ifdef AERONET_ENABLE_GLAZE
TEST(MultiHttpServer, SaveConfigRejectsDirectoryPath) {
  test::ScopedTempDir tmpDir;
  const auto directoryPath = tmpDir.dirPath() / "not-a-file.json";
  ASSERT_TRUE(std::filesystem::create_directory(directoryPath));
  MultiHttpServer multi(MakeConfig(1U));

  EXPECT_THROW(multi.saveConfig(directoryPath), std::runtime_error);
}
#endif

// On Windows, SO_REUSEADDR (always set) allows rebinding to an in-use port,
// so the port-availability pre-check via tryBind() is ineffective.
#ifndef AERONET_WINDOWS
TEST(MultiHttpServer, ExplicitPortWithNoReusePortShouldCheckPortAvailability) {
  HttpServerConfig cfg = MakeConfig(2U);
  cfg.withReusePort(false);

  MultiHttpServer firstServer(cfg);

  auto port = firstServer.port();
  ASSERT_GT(port, 0);

  cfg.withPort(port);   // set explicit port already in use by firstServer
  cfg.withReusePort();  // enable reusePort for second attempt

  cfg.withNbThreads(2U);
  EXPECT_NO_THROW(MultiHttpServer{cfg});  // should succeed due to reusePort true

  cfg.withReusePort(false);  // disable reusePort again

  // Now, attempt to create another MultiHttpServer on the same port without reusePort
  // -> it should throw due to port being in use by firstServer
  cfg.withNbThreads(2U);
  try {
    MultiHttpServer secondServer(cfg);
    FAIL() << "the port is already in use";
  } catch (const std::system_error& ex) {
    EXPECT_EQ(ex.code().value(), EADDRINUSE) << ex.what();
  }

  firstServer.stop();
}
#endif

namespace {
// Grab two currently-free, distinct TCP ports by binding two ephemeral listeners at once, then releasing them.
// REUSEADDR (always set by SingleHttpServer) lets those ports be rebound immediately afterwards.
std::pair<uint16_t, uint16_t> GrabTwoFreePorts() {
  return {SingleHttpServer(HttpServerConfig{}.withPort(0)).port(),
          SingleHttpServer(HttpServerConfig{}.withPort(0)).port()};
}

MultiHttpServer MakeProbeServer(uint16_t appPort, uint16_t probePort, uint16_t nbThreads,
                                std::chrono::milliseconds livenessThreshold, Router router) {
  HttpServerConfig cfg = MakeConfig(nbThreads);
  // The liveness heartbeat is published once per worker event-loop iteration, so an idle worker only refreshes it
  // every pollInterval. Keep pollInterval well below the (deliberately tiny) livenessThreshold used in these tests
  // so an idle-but-healthy worker never looks stale; production keeps the default 10s threshold >> 500ms pollInterval.
  cfg.withPort(appPort);
  BuiltinProbesConfig bp;
  bp.enabled = true;
  bp.withDedicatedPort(probePort).withLivenessStaleThreshold(livenessThreshold);
  cfg.withBuiltinProbes(bp);
  return MultiHttpServer{std::move(cfg), std::move(router)};
}
}  // namespace

TEST(MultiHttpServerDedicatedProbes, ProbesServedOnDedicatedPortAndNotOnAppPort) {
  const auto [appPort, probePort] = GrabTwoFreePorts();

  Router router;
  router.setDefault([](const HttpRequestView& req) { return req.makeResponse("APP"); });

  HttpServerConfig cfg = MakeConfig(2U);
  cfg.withPort(appPort);
  BuiltinProbesConfig bp;
  bp.enabled = true;
  bp.withDedicatedPort(probePort);
  cfg.withBuiltinProbes(bp);

  MultiHttpServer multi(std::move(cfg), std::move(router));
  EXPECT_EQ(multi.probePort(), probePort);

  auto handle = multi.startDetached();
  ASSERT_EQ(multi.port(), appPort);

  test::WaitForServer(multi);

  // The probe endpoints are NOT exposed on the (contended) application port: they hit the default app handler.
  // startDetached() returns before the worker threads have necessarily entered their event loops, so these completed
  // application requests also synchronize with a Running worker before the dedicated readiness probe is queried.
  auto resp = test::simpleGet(appPort, "/livez");
  EXPECT_TRUE(resp.ends_with("APP")) << resp;
  resp = test::simpleGet(appPort, "/readyz");
  EXPECT_TRUE(resp.ends_with("APP")) << resp;

  // Probes answered on the dedicated port.
  resp = test::simpleGet(probePort, "/livez");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  resp = test::simpleGet(probePort, "/readyz");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  resp = test::simpleGet(probePort, "/startupz");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServerDedicatedProbes, ProbeStaysResponsiveWhileWorkerBlockedInHandler) {
  const auto [appPort, probePort] = GrabTwoFreePorts();

  std::mutex mtx;
  std::condition_variable handlerEnteredCv;
  std::condition_variable releaseCv;
  bool handlerEntered = false;
  bool released = false;

  Router router;
  router.setDefault([&](const HttpRequestView& req) {
    if (req.path() == "/slow") {
      std::unique_lock lock(mtx);
      handlerEntered = true;
      handlerEnteredCv.notify_all();
      // Bounded wait: released almost immediately once the test has its probe responses.
      // The timeout is only a safety net against a hang if probes were ever (incorrectly)
      // routed through this same blocked worker.
      releaseCv.wait_for(lock, 2s, [&released] { return released; });
    }
    return req.makeResponse("APP");
  });

  // Single worker on purpose (the scenario where a big query would starve inline probes), generous liveness
  // threshold so the heartbeat never trips: we only assert probe availability here.
  MultiHttpServer multi = MakeProbeServer(appPort, probePort, 1U, 30s, std::move(router));
  auto handle = multi.startDetached();

  test::WaitForServer(multi);

  // Occupy the single worker with a slow request in the background; it will block until we release it below.
  std::thread slow([appPort] { (void)test::simpleGet(appPort, "/slow"); });

  // Wait until the worker has actually entered the handler and is blocked — no more guessing with sleeps.
  {
    std::unique_lock lock(mtx);
    ASSERT_TRUE(handlerEnteredCv.wait_for(lock, 2s, [&handlerEntered] { return handlerEntered; }))
        << "worker never entered the slow handler";
  }

  // The dedicated probe listener must answer promptly while the sole worker is wedged in the handler.
  const auto start = std::chrono::steady_clock::now();
  const std::string live = test::simpleGet(probePort, "/livez");
  const std::string ready = test::simpleGet(probePort, "/readyz");
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_TRUE(live.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(ready.starts_with("HTTP/1.1 200"));
  EXPECT_LT(elapsed, 200ms) << "probe port was starved by the busy worker";

  // Release the handler now that we've captured what we needed.
  {
    std::scoped_lock lock(mtx);
    released = true;
  }
  releaseCv.notify_all();

  slow.join();
  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServerDedicatedProbes, LivenessTripsWhenWorkerWedgedBeyondThreshold) {
  const auto [appPort, probePort] = GrabTwoFreePorts();

  std::mutex mtx;
  std::condition_variable releaseCv;
  bool released = false;

  Router router;
  router.setDefault([&](const HttpRequestView& req) {
    if (req.path() == "/wedge") {
      std::unique_lock lock(mtx);
      // Bounded wait: released as soon as the test has observed the liveness trip (and checked
      // readiness). The timeout is only a safety net against a hang if liveness never trips.
      releaseCv.wait_for(lock, 2s, [&released] { return released; });
    }
    return req.makeResponse("APP");
  });

  // Short liveness threshold: a handler blocking the (only) worker beyond it must report the pod unhealthy.
  MultiHttpServer multi = MakeProbeServer(appPort, probePort, 1U, 100ms, std::move(router));
  auto handle = multi.startDetached();

  ASSERT_TRUE(test::WaitForServer(multi));

  EXPECT_TRUE(test::simpleGet(probePort, "/livez").starts_with("HTTP/1.1 200"));

  std::thread wedger([appPort] { (void)test::simpleGet(appPort, "/wedge"); });

  bool saw503 = false;
  bool readyStayed200 = true;
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (test::simpleGet(probePort, "/livez").starts_with("HTTP/1.1 503")) {
      saw503 = true;
      // Readiness must remain 200 while the worker is merely busy (still Running, not draining).
      readyStayed200 = test::simpleGet(probePort, "/readyz").starts_with("HTTP/1.1 200");
      break;
    }
    std::this_thread::sleep_for(1ms);
  }

  // Release the wedged handler now that we've captured what we needed — no reason to hold it any longer.
  {
    std::scoped_lock lock(mtx);
    released = true;
  }
  releaseCv.notify_all();
  wedger.join();

  EXPECT_TRUE(saw503) << "liveness never reported the wedged worker unhealthy";
  EXPECT_TRUE(readyStayed200) << "readiness should stay 200 for a busy-but-Running worker";

  // Once the handler returns, the heartbeat refreshes and liveness should recover.
  // Poll instead of guessing a fixed delay.
  bool recovered = false;
  const auto recoveryDeadline = std::chrono::steady_clock::now() + 500ms;
  while (std::chrono::steady_clock::now() < recoveryDeadline) {
    if (test::simpleGet(probePort, "/livez").starts_with("HTTP/1.1 200")) {
      recovered = true;
      break;
    }
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_TRUE(recovered) << "liveness never recovered after the wedged handler returned";

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServerDedicatedProbes, ReadinessReportsNotReadyWhileDraining) {
  const auto [appPort, probePort] = GrabTwoFreePorts();

  Router router;
  router.setDefault([](const HttpRequestView& req) { return req.makeResponse("APP"); });

  HttpServerConfig cfg = MakeConfig(2U);
  cfg.withPort(appPort).withKeepAliveTimeout(2000ms);
  BuiltinProbesConfig bp;
  bp.enabled = true;
  bp.withDedicatedPort(probePort);
  cfg.withBuiltinProbes(bp);

  MultiHttpServer multi(std::move(cfg), std::move(router));
  auto handle = multi.startDetached();

  // startDetached() intentionally returns before the worker threads have necessarily entered their event loops.
  // Complete an application request to synchronize with a Running worker, and keep that connection alive so the
  // subsequent drain cannot complete before the dedicated probe assertions run.
  test::ClientConnection cnx(appPort);
  test::sendAll(cnx.fd(), test::SimpleGetRequest("/keep", http::keepalive));
  const std::string keepAliveResponse = test::recvWithTimeout(cnx.fd());
  ASSERT_TRUE(keepAliveResponse.starts_with("HTTP/1.1 200")) << keepAliveResponse;

  const std::string readyBeforeDrain = test::simpleGet(probePort, "/readyz");
  EXPECT_TRUE(readyBeforeDrain.starts_with("HTTP/1.1 200")) << readyBeforeDrain;

  multi.beginDrain(SignalHandler::GetMaxDrainPeriod());

  const std::string readyDuringDrain = test::simpleGet(probePort, "/readyz");
  EXPECT_TRUE(readyDuringDrain.starts_with("HTTP/1.1 503")) << readyDuringDrain;
  // Liveness and startup stay healthy while draining (the loops are progressing and have started).
  EXPECT_TRUE(test::simpleGet(probePort, "/livez").starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(test::simpleGet(probePort, "/startupz").starts_with("HTTP/1.1 200"));

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServerDedicatedProbes, BeginDrainRightAfterStartIsNotLostForStartingWorkers) {
  const auto [appPort, probePort] = GrabTwoFreePorts();

  HttpServerConfig cfg = MakeConfig(4U);
  cfg.withPort(appPort);
  BuiltinProbesConfig bp;
  bp.enabled = true;
  bp.withDedicatedPort(probePort);
  cfg.withBuiltinProbes(bp);

  MultiHttpServer multi(std::move(cfg));
  auto handle = multi.startDetached();

  // No synchronization with the workers: some of them are typically still starting up (in prepareRun()) here. The
  // drain must then wait for their startup to complete instead of being dropped (which left them Running and ready).
  multi.beginDrain();

  // Every worker is now draining, or already drained as there is no connection: the pod is never ready again.
  for (int probeNb = 0; probeNb < 5; ++probeNb) {
    const std::string ready = test::simpleGet(probePort, "/readyz");
    EXPECT_TRUE(ready.starts_with("HTTP/1.1 503")) << ready;
  }
  // Each drained worker closes its listener on the application port.
  EXPECT_TRUE(test::WaitForListenerClosed(appPort, 1s));

  handle.stop();
  handle.rethrowIfError();
}

TEST(MultiHttpServerDedicatedProbes, DedicatedPortEqualToAppPortThrows) {
  const auto [appPort, unused] = GrabTwoFreePorts();

  Router router;
  router.setDefault([](const HttpRequestView&) { return HttpResponse("APP"); });

  HttpServerConfig cfg = MakeConfig(1U);
  cfg.withPort(appPort);
  BuiltinProbesConfig bp;
  bp.enabled = true;
  bp.withDedicatedPort(appPort);  // clashes with the application port
  cfg.withBuiltinProbes(bp);

  MultiHttpServer multi(std::move(cfg), std::move(router));
  EXPECT_THROW((void)multi.startDetached(), std::invalid_argument);
}

TEST(MultiHttpServerDedicatedProbes, ZeroDedicatedPortKeepsInlineProbes) {
  Router router;
  router.setDefault([](const HttpRequestView& req) { return req.makeResponse("APP"); });

  HttpServerConfig cfg = MakeConfig(2U);
  cfg.enableBuiltinProbes(true);  // dedicatedPort stays 0 => inline probes on the app port

  MultiHttpServer multi(std::move(cfg), std::move(router));
  EXPECT_EQ(multi.probePort(), 0);

  auto handle = multi.startDetached();
  const auto appPort = multi.port();

  // Inline probes answered on the application port (legacy behaviour, fully backward compatible).
  EXPECT_TRUE(test::simpleGet(appPort, "/readyz").starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(test::simpleGet(appPort, "/livez").starts_with("HTTP/1.1 200"));

  handle.stop();
  handle.rethrowIfError();
}

}  // namespace aeronet