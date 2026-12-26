#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

#include "aeronet/builtin-probes-config.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/features.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/signal-handler.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"

using namespace std::chrono_literals;

namespace aeronet {

using test::SimpleGetRequest;

TEST(SingleHttpServer, DefaultConstructor) {
  SingleHttpServer server;
  EXPECT_EQ(server.port(), 0);
  server.beginDrain();  // should do nothing
  EXPECT_FALSE(server.isDraining());
  EXPECT_FALSE(server.isRunning());
  server.setExpectationHandler({});
}

// What test::ResetBeforeEachTest relies on.
TEST(TestServer, RestoreBringsBackAStoppedServerToItsSnapshot) {
  test::TestServer ts;
  ts.router().setPath(http::Method::GET, "/kept", [](const HttpRequestView&) { return HttpResponse(200); });
  const test::TestServer::Snapshot initialState = ts.snapshot();

  std::atomic<int> nbMetrics{0};
  ts.server.setMetricsCallback([&nbMetrics](const RequestMetrics&) { ++nbMetrics; });
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(1); });
  ts.router().setPath(http::Method::GET, "/added", [](const HttpRequestView&) { return HttpResponse(200); });
  EXPECT_TRUE(test::simpleGet(ts.port(), "/added").starts_with("HTTP/1.1 200"));
  const auto port = ts.port();
  ts.stop();

  ts.restore(initialState);
  EXPECT_EQ(ts.port(), port);
  EXPECT_TRUE(test::simpleGet(ts.port(), "/kept").starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(test::simpleGet(ts.port(), "/added").starts_with("HTTP/1.1 404"));
  EXPECT_EQ(ts.snapshot().config.maxBodyBytes, initialState.config.maxBodyBytes);
  EXPECT_EQ(nbMetrics.load(), 1);
}

#ifdef AERONET_ENABLE_GLAZE
TEST(SingleHttpServer, ConfigPathAndRouterConstructorKeepsProvidedRoutes) {
  const test::ScopedTempDir tmpDir;
  const auto filePath = tmpDir.dirPath() / "aeronet_single_with_router_test.yaml";
  {
    std::ofstream ofs(filePath);
    ofs << "server:\n  port: 0\n";
  }

  Router router;
  router.setPath(http::Method::GET, "/from-router",
                 [](const HttpRequestView&) { return HttpResponse(200).body("ok"); });

  SingleHttpServer server(filePath, std::move(router));
  std::filesystem::remove(filePath);

  std::atomic_bool stop{false};
  std::jthread th([&] { server.runUntil([&] { return stop.load(); }); });
  test::WaitForServer(server);

  const std::string resp = test::simpleGet(server.port(), "/from-router");
  stop.store(true);

  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains("ok"));
}

TEST(SingleHttpServer, SaveConfigRejectsDirectoryPath) {
  test::ScopedTempDir tmpDir;
  const auto directoryPath = tmpDir.dirPath() / "not-a-file.json";
  ASSERT_TRUE(std::filesystem::create_directory(directoryPath));
  SingleHttpServer server(HttpServerConfig{});

  EXPECT_THROW(server.saveConfig(directoryPath), std::runtime_error);
}
#endif

TEST(SingleHttpServer, ShouldHaveOnlyOneThread) {
  HttpServerConfig config;
  config.withNbThreads(2);
  EXPECT_THROW(SingleHttpServer(std::move(config)), std::invalid_argument);
}

TEST(HttpServerMove, MoveConstructAndServe) {
  std::atomic_bool stop{false};
  SingleHttpServer original(HttpServerConfig{}.withPollInterval(5ms));  // the stop predicate is checked once per poll
  original.router().setDefault(
      [](const HttpRequestView& req) { return HttpResponse("ORIG:" + std::string(req.path())); });

  // Move construct server before running
  SingleHttpServer moved(std::move(original));

  std::jthread th([&] { moved.runUntil([&] { return stop.load(); }); });

  test::WaitForServer(moved);

  std::string resp = test::simpleGet(moved.port(), "/mv");

  stop.store(true);

  ASSERT_TRUE(resp.contains("ORIG:/mv"));
}

// The zlib streams of a server stay initialized after a response, to be reused by the next ones: they cannot follow the
// server when it moves, and must initialize again.
TEST(HttpServerMove, MoveAfterCompressingKeepsCompressing) {
  if constexpr (!zlibEnabled()) {
    GTEST_SKIP();
  }
  HttpServerConfig config;
  config.compression.minBytes = 1;
  config.compression.preferredFormats = {Encoding::gzip};
  // The event loop checks its stop predicate after each poll: a short poll interval stops it soon after the request.
  config.withPollInterval(1ms);
  SingleHttpServer original(std::move(config));
  const std::string payload = test::MakePatternedPayload(8192);
  original.router().setDefault([&payload](const HttpRequestView&) { return HttpResponse(payload, "text/plain"); });

  const auto getCompressed = [](SingleHttpServer& server) {
    std::jthread thread(
        [&server](const std::stop_token& token) { server.runUntil([&token] { return token.stop_requested(); }); });
    EXPECT_TRUE(test::WaitForServer(server));
    auto response = test::simpleGet(server.port(), "/z", {{"Accept-Encoding", "gzip"}});
    thread.request_stop();
    return response;
  };
  const auto expectGzipPayload = [&payload](const test::ParsedResponse& response) {
    EXPECT_EQ(response.statusCode, http::StatusCodeOK);
    const auto it = response.headers.find(http::ContentEncoding.get());
    ASSERT_NE(it, response.headers.end());
    EXPECT_EQ(it->second, "gzip");
    const auto decompressed = test::Decompress(Encoding::gzip, response.body);
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), payload);
  };

  expectGzipPayload(getCompressed(original));

  SingleHttpServer moved(std::move(original));
  expectGzipPayload(getCompressed(moved));

  SingleHttpServer assigned;
  assigned = std::move(moved);
  expectGzipPayload(getCompressed(assigned));
}

TEST(HttpServerMove, MoveAssignWhileStopped) {
  // The event loop checks its stop predicate after each poll: a short poll interval stops it soon after the request.
  SingleHttpServer s1(HttpServerConfig{}.withReusePort(false).withPollInterval(1ms));
  SingleHttpServer s2(HttpServerConfig{}.withReusePort(false).withPollInterval(1ms));
  auto port1 = s1.port();
  auto port2 = s2.port();

  EXPECT_NE(port1, port2);

  s1.router().setDefault([]([[maybe_unused]] const HttpRequestView& req) { return HttpResponse("S1"); });
  s2.router().setDefault([]([[maybe_unused]] const HttpRequestView& req) { return HttpResponse("S2"); });

  // Move assign s1 <- s2 (both stopped)
  s1 = std::move(s2);
  EXPECT_EQ(s1.port(), port2);

  std::atomic_bool stop{false};
  std::jthread th([&] { s1.runUntil([&] { return stop.load(); }); });
  test::WaitForServer(s1);
  std::string resp = test::simpleGet(port2, "/x");
  stop.store(true);
  ASSERT_TRUE(resp.contains("S2"));

  // self move-assign should do nothing
  auto& s1Ref = s1;
  s1 = std::move(s1Ref);
  EXPECT_EQ(s1.port(), port2);
}

// The components serving the connections point to the internal state of their server: a move points those of the
// destination to its own state. The source is destroyed (heap-allocated) before the destination serves: a component
// still pointing to it would touch freed memory.
TEST(HttpServerMove, ServesAfterMovedFromServerIsDestroyed) {
  const auto serve = [](SingleHttpServer& server) {
    std::jthread thread(
        [&server](const std::stop_token& token) { server.runUntil([&token] { return token.stop_requested(); }); });
    EXPECT_TRUE(test::WaitForServer(server));
    // A request answered by a handler, then one answered by an error (the connection closes after it).
    std::string responses = test::simpleGet(server.port(), "/moved");
    responses += test::sendAndCollect(server.port(), "GET /bad HTTP/1.1\r\nHost: h\r\nContent-Length: x\r\n\r\n");
    thread.request_stop();
    return responses;
  };

  auto source = std::make_unique<SingleHttpServer>(HttpServerConfig{});
  source->router().setDefault(
      [](const HttpRequestView& req) { return HttpResponse("MOVED:" + std::string(req.path())); });
  SingleHttpServer moved(std::move(*source));
  source.reset();
  std::string responses = serve(moved);
  EXPECT_TRUE(responses.contains("MOVED:/moved")) << responses;
  EXPECT_TRUE(responses.contains("HTTP/1.1 400")) << responses;

  source = std::make_unique<SingleHttpServer>(std::move(moved));
  SingleHttpServer assigned;
  assigned = std::move(*source);
  source.reset();
  responses = serve(assigned);
  EXPECT_TRUE(responses.contains("MOVED:/moved")) << responses;
  EXPECT_TRUE(responses.contains("HTTP/1.1 400")) << responses;
}

TEST(HttpServerMove, MoveConstructProbesCapturesThis) {
  std::atomic_bool stop{false};
  // Construct original with builtin probes enabled so they get registered and capture 'this'. The event loop checks its
  // stop predicate after each poll: a short poll interval stops it soon after the request.
  SingleHttpServer original(HttpServerConfig{}.enableBuiltinProbes(true).withPollInterval(1ms));
  auto port = original.port();

  // Move construct server before running; handlers were registered on the original and captured its 'this'
  SingleHttpServer moved(std::move(original));

  std::jthread th([&] { moved.runUntil([&] { return stop.load(); }); });
  test::WaitForServer(moved);

  // Probe startup path. Correct behavior: after moved.runUntil started, startup probe should return 200.
  std::string resp = test::simpleGet(port, "/startupz");

  stop.store(true);

  // Expect HTTP status 200 — if the probe handler captured the moved-from 'this' it will read the reset lifecycle
  // and likely return Service Unavailable (503), causing this assertion to fail and reveal the bug.
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
}

TEST(HttpServerMove, SingleHttpServerMove) {
  std::atomic_bool stop{false};
  // The event loop checks its stop predicate after each poll: a short poll interval stops it soon after the request.
  SingleHttpServer original(HttpServerConfig{}.withPollInterval(1ms));
  auto port = original.port();

  // initial handler registered on original
  original.router().setDefault([](const HttpRequestView&) { return HttpResponse("ORIG"); });

  // Move server (handlers are moved too)
  SingleHttpServer moved(std::move(original));

  // Re-register handlers on the moved instance to new behavior
  moved.router().setDefault([](const HttpRequestView&) { return HttpResponse("MOVED"); });

  std::jthread th([&] { moved.runUntil([&] { return stop.load(); }); });
  test::WaitForServer(moved);

  std::string resp = test::simpleGet(port, "/x");

  ASSERT_TRUE(resp.contains("MOVED"));

  // Attempting to moved from a running server should throw
  EXPECT_THROW(SingleHttpServer(std::move(moved)), std::logic_error);

  stop.store(true);
}

// Disabled by default: demonstrates the hazard when a handler captures `this` and is not re-registered
TEST(HttpServerMove, DISABLED_CapturedThisAfterMoveHazard) {
  std::atomic_bool stop{false};
  SingleHttpServer original(HttpServerConfig{});
  auto port = original.port();

  // handler captures raw this pointer and returns it as string
  original.router().setDefault([&original](const HttpRequestView& req) {
    // print the pointer value (implementation detail) to observe which 'this' is used
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%p", static_cast<void*>(&original));
    return req.makeResponse(buf);
  });

  // Move construct (do not re-register handler)
  SingleHttpServer moved(std::move(original));

  std::jthread th([&] { moved.runUntil([&] { return stop.load(); }); });
  test::WaitForServer(moved);

  std::string resp = test::simpleGet(port, "/y");
  stop.store(true);

  // The safe expectation is that handler, when invoked on moved server, observes the moved-to 'this'.
  // If it doesn't, this illustrates the hazard.
  ASSERT_TRUE(resp.contains(""));
}

// Validates that moving a running SingleHttpServer (move-construction or move-assignment) throws std::runtime_error
// per the documented semantics (moves only allowed while stopped).
// Note: move-construction now performs the running-state check before transferring members, so attempting to
// move-construct from a running server deterministically throws without partially moving internal state.

TEST(SingleHttpServer, MoveAssignOrDoubleRunWhileRunningThrows) {
  HttpServerConfig cfg;
  SingleHttpServer serverA(cfg);
  SingleHttpServer serverB(cfg);
  serverA.router().setDefault([](const HttpRequestView&) { return HttpResponse("a"); });
  serverB.router().setDefault([](const HttpRequestView&) { return HttpResponse("b"); });
  std::jthread thr([&] { serverA.run(); });
  test::WaitForServer(serverA);
  ASSERT_TRUE(serverA.isRunning());
  EXPECT_THROW(serverA.run(), std::logic_error);
  EXPECT_THROW({ serverB = std::move(serverA); }, std::logic_error);
}

TEST(HttpServerCopy, CopyConstruct) {
  // Copy-constructing from a stopped server should duplicate configuration/router but not runtime state.
  HttpServerConfig cfg;
  cfg.withReusePort();

  Router router;
  router.setDefault([](const HttpRequestView& req) {
    HttpResponse resp;
    resp.body(std::string("ORIG:") + std::string(req.path()));
    return resp;
  });

  SingleHttpServer origin(cfg, std::move(router));

  auto origPort = origin.port();

  // Copy construct while stopped is fine.
  SingleHttpServer copy(origin);

  origin.stop();  // ensure we stop listener on the original server to avoid queries reaching this server

  copy.start();

  // Start the copy in background and exercise the handler on the original port.
  std::string resp = test::simpleGet(origPort, "/copy");
  ASSERT_TRUE(resp.contains("ORIG:/copy"));

  EXPECT_THROW(SingleHttpServer{copy}, std::logic_error) << "Copy-constructing from a running server should throw";
}

TEST(HttpServerRestart, RestartPossible) {
  HttpServerConfig config;
  config.withPollInterval(1ms);
  SingleHttpServer server(std::move(config));
  const auto port = server.port();
  server.router().setDefault(
      [](const HttpRequestView& req) { return HttpResponse(std::string("ORIG:") + std::string(req.path())); });

  const auto runOnce = [&](std::string_view path) {
    std::jthread thread([&](const std::stop_token& token) { server.runUntil([&] { return token.stop_requested(); }); });
    EXPECT_TRUE(test::WaitForServer(server));
    std::string response = test::simpleGet(port, path);
    thread.request_stop();
    return response;
  };

  const std::string resp1 = runOnce("/mv");
  ASSERT_TRUE(resp1.contains("ORIG:/mv"));

  // The first thread was joined by runOnce, so teardown is complete before rebinding the same port.
  EXPECT_EQ(port, server.port());

  const std::string resp2 = runOnce("/mv2");
  ASSERT_TRUE(resp2.contains("ORIG:/mv2"));
}

#ifdef AERONET_LINUX
TEST(HttpServerRestart, EphemeralReusePortStaysReservedWhileStopped) {
  // The ephemeral port is rebound on restart: while stopped, it must not be obtainable by another process (which the
  // restart would then silently share incoming connections with, thanks to SO_REUSEPORT).
  HttpServerConfig config;
  config.withReusePort().withPollInterval(1ms);
  SingleHttpServer server(std::move(config));
  const auto port = server.port();
  server.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.path()); });

  // No request before the checks: the server closes 'Connection: close' connections first, and their TIME_WAIT state
  // would then also prevent the plain bind.
  for (int cycle = 0; cycle < 2; ++cycle) {
    server.start();
    ASSERT_TRUE(test::WaitForServer(server));
    server.stop();
    EXPECT_FALSE(test::PortIsFreeForPlainBind(port));
  }

  server.start();
  ASSERT_TRUE(test::WaitForServer(server));
  EXPECT_EQ(server.port(), port);
  EXPECT_TRUE(test::simpleGet(port, "/restarted").contains("/restarted"));
  server.stop();
}
#endif

TEST(HttpServerCopy, CopyAssignWhileStopped) {
  HttpServerConfig config;
  config.compression.minBytes = 64;

  std::string payload(128, 'x');

  SingleHttpServer destination(config);
  destination.router().setDefault([&payload]([[maybe_unused]] const HttpRequestView&) {
    HttpResponse resp(payload);
    resp.header("x-who", "destination");
    return resp;
  });

  auto launchSomeQueries = [&payload](SingleHttpServer& server, std::string_view expectedHeaderValue) {
    server.start();
    test::WaitForServer(server);

    for (std::underlying_type_t<Encoding> i = 0; i < kNbContentEncodings; ++i) {
      const auto enc = static_cast<Encoding>(i);
      if (!IsEncodingEnabled(enc)) {
        continue;
      }

      test::RequestOptions opts;
      opts.headers = {{http::AcceptEncoding, GetEncodingStr(enc)}, {http::ContentEncoding, GetEncodingStr(enc)}};
      opts.body = test::Compress(enc, payload);

      for (int nbConsecutiveReq = 0; nbConsecutiveReq < 3; ++nbConsecutiveReq) {
        auto optResp = test::request(server.port(), opts);
        ASSERT_TRUE(optResp.has_value());
        auto resp = optResp.value_or("");

        EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
        EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine("x-who", expectedHeaderValue)));
        auto bodyStart = resp.find(http::DoubleCRLF);
        ASSERT_NE(bodyStart, std::string::npos);
        bodyStart += http::DoubleCRLF.size();
        auto body = resp.substr(bodyStart);
        auto decodedBody = test::Decompress(enc, body);
        EXPECT_EQ(std::string_view(decodedBody), payload);
      }
    }

    server.stop();
    test::WaitForServer(server, false);
  };

  launchSomeQueries(destination, "destination");

  {
    SingleHttpServer source(config);
    source.router().setDefault([&]([[maybe_unused]] const HttpRequestView&) {
      HttpResponse resp(payload);
      resp.header("x-who", "source");
      return resp;
    });

    launchSomeQueries(source, "source");

    // NOLINTNEXTLINE(performance-use-std-move)
    destination = source;

    launchSomeQueries(destination, "source");
  }
}

TEST(HttpServerCopy, SelfCopyAssignmentIsNoOp) {
  SingleHttpServer server(HttpServerConfig{});
  const auto originalPort = server.port();
  auto& alias = server;

  server = alias;

  EXPECT_EQ(server.port(), originalPort);
}

TEST(HttpServerCopy, CopyAssignWhileRunningThrows) {
  HttpServerConfig cfg;
  cfg.withReusePort();
  SingleHttpServer running(cfg);
  running.router().setDefault([]([[maybe_unused]] const HttpRequestView&) { return HttpResponse("OK"); });

  SingleHttpServer target(cfg);

  std::jthread worker([&] { running.run(); });
  ASSERT_TRUE(test::WaitForServer(running));

  EXPECT_THROW({ target = running; }, std::logic_error);

  running.stop();
  worker.join();
}

TEST(HttpDrain, StopsNewConnections) {
  HttpServerConfig cfg;
  cfg.enableKeepAlive = true;
  test::TestServer ts(std::move(cfg));

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  const auto port = ts.port();

  ASSERT_TRUE(test::AttemptConnect(port));

  // Keep a connection alive across beginDrain() so the server does not auto-stop
  // (draining with 0 active connections exits the event loop immediately).
  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(), SimpleGetRequest("/pre", http::keepalive));
  const auto resp = test::recvWithTimeout(cnx.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));

  ts.server.beginDrain();

  // During drain, connections are still accepted (for health probes), but responses include Connection: close
  ASSERT_TRUE(test::AttemptConnect(port));

  ts.stop();
}

TEST(HttpDrain, KeepAliveConnectionsCloseAfterDrain) {
  HttpServerConfig cfg;
  cfg.enableKeepAlive = true;
  test::TestServer ts(std::move(cfg));

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  const auto port = ts.port();
  test::ClientConnection cnx(port);
  const auto fd = cnx.fd();

  test::sendAll(fd, SimpleGetRequest("/one", http::keepalive));
  auto firstResponse = test::recvWithTimeout(fd);
  ASSERT_FALSE(firstResponse.contains(MakeHttp1HeaderLine(http::Connection, http::close)));

  ts.server.beginDrain();

  test::sendAll(fd, SimpleGetRequest("/two", http::keepalive));
  auto drainedResponse = test::recvWithTimeout(fd);
  EXPECT_TRUE(drainedResponse.contains(MakeHttp1HeaderLine(http::Connection, http::close)));

  EXPECT_TRUE(test::WaitForPeerClose(fd, 500ms));

  ts.stop();
}

// RFC 9112 §9.6: the head of a streaming response announces the close of the connection by a drain that began before
// it was sent. A drain beginning once it was sent, while the body is streamed, closes the connection after the complete
// response, without announcing it.
TEST(HttpDrain, StreamingResponseAnnouncesCloseOfDrainBeganBeforeItsHead) {
  for (const bool drainBeforeHead : {true, false}) {
    SCOPED_TRACE(drainBeforeHead);
    test::TestServer ts(HttpServerConfig{});
    ts.router().setDefault([&ts, drainBeforeHead](const HttpRequestView&, HttpResponseWriter& writer) {
      if (drainBeforeHead) {
        ts.server.beginDrain();
      }
      writer.writeBody("head-");
      if (!drainBeforeHead) {
        ts.server.beginDrain();
      }
      writer.writeBody("body");
    });

    test::ClientConnection cnx(ts.port());
    test::sendAll(cnx.fd(), SimpleGetRequest("/stream", http::keepalive));
    const std::string resp = test::recvWithTimeout(cnx.fd(), 2s);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_EQ(resp.contains(MakeHttp1HeaderLine(http::Connection, http::close)), drainBeforeHead) << resp;
    EXPECT_TRUE(resp.ends_with("5\r\nhead-\r\n4\r\nbody\r\n0\r\n\r\n")) << resp;
    EXPECT_TRUE(test::WaitForPeerClose(cnx.fd(), 500ms));
  }
}

TEST(HttpDrain, DeadlineForcesIdleConnectionsToClose) {
  HttpServerConfig cfg;
  cfg.keepAliveTimeout = 5s;  // ensure default timeout does not interfere with the test window
  test::TestServer ts(std::move(cfg));

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  const auto port = ts.port();
  test::ClientConnection idle(port);
  const auto fd = idle.fd();

  ASSERT_TRUE(test::WaitForServer(ts.server));
  ts.server.beginDrain(std::chrono::milliseconds{500});
  ts.server.beginDrain(std::chrono::milliseconds{50});
  ASSERT_TRUE(ts.server.isDraining());

  EXPECT_TRUE(test::WaitForPeerClose(fd, 500ms));

  ts.stop();
}

TEST(HttpDrain, BeginDrainRightAfterStartIsNotLost) {
  HttpServerConfig cfg;
  cfg.withPollInterval(5ms);
  SingleHttpServer server(std::move(cfg));
  const auto port = server.port();
  auto handle = server.startDetached();

  // No synchronization with the event loop: it is typically still starting up (in prepareRun()) here. The drain must
  // then wait for the startup to complete instead of being dropped (which left the server Running, as if never
  // drained).
  server.beginDrain(5s);

  // From now on the server is never Running, and as it has no connection, its drain completes by itself well before the
  // deadline.
  EXPECT_FALSE(test::WaitForServer(server, true, 50ms));
  EXPECT_TRUE(test::WaitForListenerClosed(port, 1s));

  handle.stop();
}

TEST(HttpConfigUpdate, InlineApplyWhenStopped) {
  // Post an update while server is stopped; it should be stored and applied when
  // the event loop next runs. The event loop checks its stop predicate after each poll: a short poll interval stops it
  // soon after.
  SingleHttpServer server(HttpServerConfig{}.withPollInterval(1ms));
  std::atomic_bool applied{false};
  server.postConfigUpdate([&applied](HttpServerConfig& cfg) {
    cfg.withMaxRequestsPerConnection(12345);
    applied.store(true);
  });
  EXPECT_NE(server.config().maxRequestsPerConnection, 12345U);

  // Start the server briefly to allow eventLoop to run and apply pending updates.
  std::atomic_bool stop{false};
  std::jthread th([&] { server.runUntil([&] { return stop.load(); }); });
  test::WaitForServer(server);

  // isRunning() flips true in prepareRun(), before the event loop's first tick applies the posted
  // update: stopping right after WaitForServer races the very first eventLoop() call. Wait for the update to be
  // applied instead of assuming one tick has already happened (the config itself may only be read once the event loop
  // is done with it).
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
  while (!applied.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }

  stop.store(true);
  th.join();

  EXPECT_EQ(server.config().maxRequestsPerConnection, 12345U);
}

TEST(HttpConfigUpdate, CoalesceWhileRunning) {
  test::TestServer ts;
  auto& server = ts.server;

  // register a handler that returns current config value
  server.router().setPath(aeronet::http::Method::GET, "/cfg", [&server](const HttpRequestView&) {
    return HttpResponse(std::to_string(server.config().maxRequestsPerConnection));
  });

  // Post multiple updates rapidly; only the last should be observed when applied
  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxRequestsPerConnection(1); });
  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxRequestsPerConnection(2); });
  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxRequestsPerConnection(3); });

  // small sleep to allow event loop to process wakeup
  std::this_thread::sleep_for(20ms);

  auto raw = test::simpleGet(ts.port(), "/cfg");
  // response contains full HTTP response, parse body substring
  EXPECT_TRUE(raw.contains('3'));
}

TEST(HttpRouterUpdate, RuntimeChangeObserved) {
  // Ensure router proxy updates applied while server runs are observed by clients.
  test::TestServer ts;

  // initial handler returns v1
  ts.router().setPath(aeronet::http::Method::GET, "/dyn", [](const HttpRequestView&) { return HttpResponse("v1"); });

  // verify baseline response
  auto raw1 = test::simpleGet(ts.port(), "/dyn");
  EXPECT_TRUE(raw1.contains("v1"));

  // From another thread, post an update to change the handler to v2 after a small delay
  std::jthread updater([&ts] {
    std::this_thread::sleep_for(25ms);
    ts.router().setPath(aeronet::http::Method::GET, "/dyn", [](const HttpRequestView&) { return HttpResponse("v2"); });
  });

  // Poll for the updated behavior for a short while
  const auto deadline = std::chrono::steady_clock::now() + 500ms;
  bool sawV2 = false;
  while (std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
    auto raw = test::simpleGet(ts.port(), "/dyn");
    if (raw.contains("v2")) {
      sawV2 = true;
      break;
    }
  }

  EXPECT_TRUE(sawV2) << "Did not observe runtime router update within timeout";
}

// An update posted after the last iteration of the event loop: router() must not wait for the next start.
TEST(HttpRouterUpdate, StopWhileUpdateIsPending) {
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);
  std::jthread updater;
  // Called by the event loop, between its iterations (except the first time).
  server.runUntil([&server, &updater, nbCalls = 0]() mutable {
    if (++nbCalls == 1) {
      return false;
    }
    updater = std::jthread([&server] {
      server.router().setPath(http::Method::GET, "/late", [](const HttpRequestView&) { return HttpResponse("late"); });
    });
    std::this_thread::sleep_for(20ms);  // lets it queue its update (applied at once if it comes after the stop)
    return true;
  });
  updater.join();

  server.start();
  EXPECT_TRUE(test::simpleGet(server.port(), "/late").contains("late"));
}

// The updates still queued when the event loop exits do not override the ones made on the stopped server.
TEST(HttpRouterUpdate, UpdatesQueuedAtStopAreAppliedInOrder) {
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);
  const auto setRoute = [&server](std::string_view path, std::string_view body) {
    server.router().setPath(http::Method::GET, path,
                            [body = std::string(body)](const HttpRequestView&) { return HttpResponse(body); });
  };
  server.runUntil([&setRoute, nbCalls = 0]() mutable {
    if (++nbCalls == 1) {
      return false;
    }
    setRoute("/kept", "from-event-loop");
    setRoute("/overridden", "from-event-loop");
    return true;
  });
  setRoute("/overridden", "when-stopped");

  server.start();
  EXPECT_TRUE(test::simpleGet(server.port(), "/kept").contains("from-event-loop"));
  EXPECT_TRUE(test::simpleGet(server.port(), "/overridden").contains("when-stopped"));
}

TEST(HttpRouterUpdate, UpdaterPostingItselfDoesNotPreventStop) {
  std::atomic<int> nbCalls{0};
  std::function<void(Router&)> updater;
  SingleHttpServer server(HttpServerConfig{});
  updater = [&server, &updater, &nbCalls](Router&) {
    ++nbCalls;
    server.postRouterUpdate(updater);
  };
  server.start();
  server.postRouterUpdate(updater);
  while (nbCalls.load() < 3) {
    std::this_thread::yield();
  }
  server.stop();
  EXPECT_FALSE(server.isRunning());
}

TEST(HttpProbes, ReadinessProbleShouldReturn503WhenDrainingIfSomeConnectionsAlive) {
  HttpServerConfig cfg{};
  cfg.enableBuiltinProbes(true);
  cfg.withKeepAliveTimeout(500ms);

  test::TestServer ts(std::move(cfg));

  ts.postRouterUpdate(
      [](Router& router) { router.setDefault([](const HttpRequestView&) { return HttpResponse("OK"); }); });

  auto readyResp = test::simpleGet(ts.port(), "/readyz");
  EXPECT_TRUE(readyResp.starts_with("HTTP/1.1 200"));

  auto liveResp = test::simpleGet(ts.port(), "/livez");
  EXPECT_TRUE(liveResp.starts_with("HTTP/1.1 200"));

  // Launch a keep-alive connection to observe readiness probe change during drain
  test::ClientConnection cnx(ts.port());
  const auto fd = cnx.fd();
  test::sendAll(fd, SimpleGetRequest("/some-path", http::keepalive));

  std::this_thread::sleep_for(20ms);  // ensure request is processed

  // Keep-alive connection should be kept open
  ts.server.beginDrain(500ms);
  ts.server.beginDrain(SignalHandler::GetMaxDrainPeriod());

  std::this_thread::sleep_for(20ms);  // ensure drain has been initiated

  auto raw = test::simpleGet(ts.port(), "/readyz");
  EXPECT_TRUE(raw.starts_with("HTTP/1.1 503"));
}

TEST(HttpProbes, OverridePaths) {
  HttpServerConfig cfg{};
  BuiltinProbesConfig bp;
  bp.enabled = true;
  bp.withLivenessPath("/liv");
  bp.withReadinessPath("/rdy");
  bp.withStartupPath("/start");
  cfg.withBuiltinProbes(bp);

  test::TestServer ts(std::move(cfg));

  auto rResp = test::simpleGet(ts.port(), "/rdy");
  EXPECT_TRUE(rResp.contains("200"));
  auto lResp = test::simpleGet(ts.port(), "/liv");
  EXPECT_TRUE(lResp.contains("200"));
  auto sResp = test::simpleGet(ts.port(), "/start");
  EXPECT_TRUE(sResp.contains("200"));
}

TEST(HttpConfigUpdate, ImmutableFieldsProtected) {
  HttpServerConfig cfg{};
  cfg.withReusePort(false);

  test::TestServer ts(std::move(cfg));

  const auto originalPort = ts.port();
  const auto originalReusePort = ts.server.config().reusePort;

  // Handler that echoes current config values
  ts.router().setDefault([&ts](const HttpRequestView& req) {
    HttpResponse resp;
    if (req.path() == "/port") {
      resp.body(std::to_string(ts.server.config().port));
    } else if (req.path() == "/reuseport") {
      resp.body(ts.server.config().reusePort ? "true" : "false");
    } else if (req.path() == "/maxbody") {
      resp.body(std::to_string(ts.server.config().maxBodyBytes));
    }
    return resp;
  });

  // Attempt to modify immutable fields (should be silently restored)
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.port = 9999;                     // immutable - will be restored
    cfg.reusePort = true;                // immutable - will be restored
    cfg.maxBodyBytes = 1024UL * 1024UL;  // mutable - will take effect
  });

  auto portResp = test::simpleGet(originalPort, "/port");
  auto reusePortResp = test::simpleGet(originalPort, "/reuseport");
  auto maxBodyResp = test::simpleGet(originalPort, "/maxbody");

  // Immutable fields should remain unchanged
  EXPECT_TRUE(portResp.contains(std::to_string(originalPort)));
  EXPECT_EQ(ts.port(), originalPort);
  EXPECT_TRUE(reusePortResp.contains(originalReusePort ? "true" : "false"));

  // Mutable field should have changed
  EXPECT_TRUE(maxBodyResp.contains("1048576"));  // 1024*1024
}

class SignalHandlerGlobalTest : public ::testing::Test {
 protected:
  void TearDown() override {
    SignalHandler::ResetStopRequest();
    SignalHandler::Disable();
  }
};

TEST_F(SignalHandlerGlobalTest, AutoDrainOnStopRequest) {
  // Verify that the global signal handler mechanism triggers drain on all servers

  // Install global signal handler with 2s drain timeout
  SignalHandler::Enable(2000ms);

  test::TestServer ts;

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("alive"); });

  // Verify server is running and responsive
  auto resp1 = test::simpleGet(ts.port(), "/");
  EXPECT_TRUE(resp1.contains("alive"));
  EXPECT_FALSE(ts.server.isDraining());
  EXPECT_FALSE(SignalHandler::IsStopRequested());

  // Simulate signal delivery by directly raising SIGINT (safe in test context)
  // Note: raise() is synchronous in the calling thread, so the handler runs immediately
  ::raise(SIGINT);

  // IsStopRequested should now be true
  EXPECT_TRUE(SignalHandler::IsStopRequested());

  // Server should have initiated drain (may have already completed if no connections)
  // We can't reliably check isDraining() because with 0 connections the drain completes immediately
  // Instead, verify the server stopped accepting new connections
  EXPECT_TRUE(test::WaitForServer(ts.server, false));
}

TEST_F(SignalHandlerGlobalTest, MultiServerCoordination) {
  // Verify that multiple HttpServers in the same process all respond to the global signal
  SignalHandler::Enable(3000ms);

  test::TestServer ts1(HttpServerConfig{});
  test::TestServer ts2(HttpServerConfig{});

  ts1.router().setDefault([](const HttpRequestView&) { return HttpResponse("server1"); });
  ts2.router().setDefault([](const HttpRequestView&) { return HttpResponse("server2"); });

  // Both servers running
  EXPECT_FALSE(ts1.server.isDraining());
  EXPECT_FALSE(ts2.server.isDraining());
  EXPECT_FALSE(SignalHandler::IsStopRequested());

  // Simulate signal
  ::raise(SIGTERM);
  EXPECT_TRUE(SignalHandler::IsStopRequested());

  EXPECT_TRUE(test::WaitForServer(ts1.server, false));
  EXPECT_TRUE(test::WaitForServer(ts2.server, false));
}

// Tests for SingleHttpServer::AsyncHandle and start() methods
TEST(HttpServerAsyncHandle, BasicStartAndStop) {
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);
  auto port = server.port();

  server.router().setDefault(
      [](const HttpRequestView& req) { return HttpResponse("async:" + std::string(req.path())); });

  auto handle = server.startDetached();
  EXPECT_TRUE(handle.started());

  test::WaitForServer(server);

  // Make a request
  auto resp = test::simpleGet(port, "/test");
  EXPECT_TRUE(resp.contains("async:/test"));

  // Stop the server
  handle.stop();
  EXPECT_FALSE(handle.started());

  // Check no errors occurred
  EXPECT_NO_THROW(handle.rethrowIfError());
}

TEST(HttpServerAsyncHandle, RAIIAutoStop) {
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);
  auto port = server.port();

  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("raii-test"); });

  {
    auto handle = server.startDetached();
    test::WaitForServer(server);

    auto resp = test::simpleGet(port, "/");
    EXPECT_TRUE(resp.contains("raii-test"));

    // handle goes out of scope - should auto-stop
  }

  EXPECT_TRUE(test::WaitForServer(server, false));
}

TEST(HttpServerAsyncHandle, StartAndStopWhen) {
  std::atomic<bool> done{false};
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);
  auto port = server.port();

  server.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.path()); });

  auto handle = server.startDetachedAndStopWhen([&] { return done.load(); });
  EXPECT_TRUE(test::WaitForServer(server, true));

  auto resp = test::simpleGet(port, "/predicate");
  EXPECT_TRUE(resp.contains("/predicate"));

  // Trigger predicate
  done.store(true);

  // Predicate-driven exit must close the listener before the worker finishes.
  EXPECT_TRUE(test::WaitForListenerClosed(port, 2s));
  EXPECT_TRUE(test::WaitForServer(server, false));
  handle.stop();
  EXPECT_NO_THROW(handle.rethrowIfError());
}

TEST(HttpServerAsyncHandle, StartWithStopToken) {
  std::stop_source source;
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);
  auto port = server.port();

  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("token-test"); });

  auto handle = server.startDetachedWithStopToken(source.get_token());
  EXPECT_TRUE(test::WaitForServer(server, true));

  auto resp = test::simpleGet(port, "/");
  EXPECT_TRUE(resp.contains("token-test"));

  // Request stop via token
  source.request_stop();

  // Stop-token exit must close the listener before the worker finishes.
  EXPECT_TRUE(test::WaitForListenerClosed(port, 2s));
  EXPECT_TRUE(test::WaitForServer(server, false));
  handle.stop();
  EXPECT_NO_THROW(handle.rethrowIfError());
}

TEST(HttpServerAsyncHandle, MoveHandle) {
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);
  auto port = server.port();

  server.router().setDefault([](const HttpRequestView&) { return HttpResponse(200).body("move-test"); });

  auto handle1 = server.startDetached();
  EXPECT_TRUE(test::WaitForServer(server, true));

  // Move construct
  SingleHttpServer::AsyncHandle handle2(std::move(handle1));
  EXPECT_TRUE(handle2.started());
  EXPECT_FALSE(handle1.started());            // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_NO_THROW(handle1.rethrowIfError());  // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  auto resp = test::simpleGet(port, "/");
  EXPECT_TRUE(resp.contains("move-test"));

  handle2.stop();
  EXPECT_NO_THROW(handle2.rethrowIfError());
}

TEST(SingleHttpServer, RunUntilDoesNotStartWhenPredicateIsInitiallyTrue) {
  SingleHttpServer server(HttpServerConfig{});
  bool predicateCalled = false;

  server.runUntil([&predicateCalled] {
    predicateCalled = true;
    return true;
  });

  EXPECT_TRUE(predicateCalled);
  EXPECT_FALSE(server.isRunning());
}

TEST(HttpServerAsyncHandle, RestartAfterStop) {
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);
  auto port = server.port();

  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("restart"); });

  // First run
  {
    auto handle = server.startDetached();

    EXPECT_TRUE(test::WaitForServer(server, true));
    auto resp = test::simpleGet(port, "/");
    EXPECT_TRUE(resp.contains("restart"));

    handle.stop();
    auto handle2 = server.startDetached();
    EXPECT_TRUE(handle2.started());

    handle = std::move(handle2);  // test move assignment
  }

  EXPECT_TRUE(test::WaitForServer(server, false));

  // Second run - server should be restartable
  {
    auto handle = server.startDetached();
    EXPECT_TRUE(test::WaitForServer(server, true));
    auto resp = test::simpleGet(port, "/");
    EXPECT_TRUE(resp.contains("restart"));
  }
}

// Test stop() called while already in Stopping state (else-if branch line 437)
// Exercises the path where stop() is called twice - the second call should be a no-op.
TEST(SingleHttpServer, StopLeavesTeardownToEventLoopRunByAnotherThread) {
  // stop() on a server run by another thread used to close its listener and reset its lifecycle under its running event
  // loop: the server could then even be restarted while that loop was still running. stop() now only requests the
  // termination (it is not blocking), the event loop performing its own teardown.
  HttpServerConfig config;
  config.withPollInterval(1ms);
  SingleHttpServer server(std::move(config));
  std::promise<void> handlerEntered;
  std::promise<void> handlerReleased;
  std::atomic<bool> handlerDone{false};
  server.router().setPath(http::Method::GET, "/slow", [&](const HttpRequestView&) {
    handlerEntered.set_value();
    // Bounded: a blocking stop() fails the test instead of hanging it.
    static_cast<void>(handlerReleased.get_future().wait_for(5s));
    handlerDone.store(true, std::memory_order_relaxed);
    return HttpResponse("slow");
  });
  server.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.path()); });

  std::jthread runner([&server] { server.run(); });
  ASSERT_TRUE(test::WaitForServer(server));
  std::jthread client([port = server.port()] {
    try {
      static_cast<void>(test::simpleGet(port, "/slow"));
    } catch (const std::exception& ex) {
      log::info("Exception caught while performing simpleGet to /slow: {}", ex.what());
    }
  });

  handlerEntered.get_future().wait();
  server.stop();
  EXPECT_FALSE(handlerDone.load(std::memory_order_relaxed));  // not blocking
  EXPECT_THROW(server.start(), std::logic_error);             // its event loop has not exited yet
  handlerReleased.set_value();

  runner.join();  // run() returns once the event loop completed its teardown
  EXPECT_TRUE(handlerDone.load(std::memory_order_relaxed));

  server.start();
  ASSERT_TRUE(test::WaitForServer(server));
  EXPECT_TRUE(test::simpleGet(server.port(), "/restarted").contains("/restarted"));
  server.stop();
}

TEST(SingleHttpServer, StopFromHandler) {
  // From the event-loop thread, stop() must neither wait for nor join its own thread (start() used to std::terminate).
  HttpServerConfig config;
  config.withPollInterval(1ms);
  SingleHttpServer server(std::move(config));
  server.router().setPath(http::Method::GET, "/stop", [&server](const HttpRequestView&) {
    server.stop();
    return HttpResponse("stopping");
  });

  server.start();
  ASSERT_TRUE(test::WaitForServer(server));
  try {
    static_cast<void>(test::simpleGet(server.port(), "/stop"));
  } catch (const std::exception& ex) {
    // The response may be cut by the stop.
    log::info("Exception caught while performing simpleGet to /stop: {}", ex.what());
  }
  EXPECT_TRUE(test::WaitForServer(server, false));
  server.stop();  // joins the event-loop thread, which already stopped by itself
}

TEST(SingleHttpServer, StopWithConnectionPendingOnListener) {
  // The wakeup of stop() closes the listener: an event polled for it in the same batch must not be taken for the event
  // of a connection (with none accepted yet, looking it up as one read the unallocated connection storage).
  SingleHttpServer server(HttpServerConfig{});
  const auto port = server.port();
  std::promise<void> updateEntered;
  std::promise<void> updateRelease;
  auto release = updateRelease.get_future();
  auto handle = server.startDetached();
  // Holds the event loop, so that the wakeup of stop() and the listener event are polled together, in this order.
  server.postRouterUpdate([&updateEntered, &release](Router&) {
    updateEntered.set_value();
    release.wait();
  });
  updateEntered.get_future().wait();

  server.stop();
  test::ClientConnection cnx(port);
  updateRelease.set_value();

  handle.stop();
  EXPECT_NO_THROW(handle.rethrowIfError());
  EXPECT_FALSE(server.isRunning());
}

TEST(SingleHttpServer, DoubleStopIsNoOp) {
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);

  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("double-stop"); });

  auto handle = server.startDetached();
  EXPECT_TRUE(test::WaitForServer(server, true));

  auto resp = test::simpleGet(server.port(), "/");
  EXPECT_TRUE(resp.contains("double-stop"));

  // First stop
  handle.stop();
  EXPECT_TRUE(test::WaitForServer(server, false));

  // Second stop on an already stopped handle should be a no-op
  EXPECT_NO_THROW(handle.stop());
  EXPECT_NO_THROW(handle.rethrowIfError());
}

// Test rethrowIfError propagates exceptions from startDetached.
// Calling startDetached() on an already-running server should throw immediately
// on the calling thread (no background thread is created).
TEST(HttpServerAsyncHandle, RethrowIfErrorPropagatesException) {
  HttpServerConfig cfg;
  cfg.withPollInterval(1ms);

  SingleHttpServer server(cfg);
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  // Start the server normally
  auto handle = server.startDetached();
  EXPECT_TRUE(test::WaitForServer(server, true));

  // Trying to start AGAIN on the same server should throw immediately
  EXPECT_THROW((void)server.startDetached(), std::logic_error);

  // Original server should still be operational
  auto resp = test::simpleGet(server.port(), "/");
  EXPECT_TRUE(resp.contains("OK")) << resp;

  handle.stop();
  EXPECT_TRUE(test::WaitForServer(server, false));
}

// Test startup probe returns "Starting\n" before server is fully started.
// This exercises the uncovered _lifecycle.started() == false branch in registerBuiltInProbes.
// NOTE: This is tricky to test because the server needs to be running to accept probe requests
// but the probe checks if the server is "started". The "Starting" response would only happen
// if the probe handler is invoked before _lifecycle.enterRunning(), which doesn't happen in
// normal flow. This path may be reachable only in edge cases with multi-http-server sequencing.
// Instead, we verify that when the server IS started, the startup probe returns "OK".
TEST(SingleHttpServer, BuiltinStartupProbeReturnsOKWhenRunning) {
  HttpServerConfig cfg;
  cfg.enableBuiltinProbes(true);
  cfg.withPollInterval(1ms);
  SingleHttpServer server(cfg);
  auto port = server.port();

  auto handle = server.startDetached();
  ASSERT_TRUE(test::WaitForServer(server, true));

  auto resp = test::simpleGet(port, "/startupz");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;

  // Also test readiness probe
  auto readResp = test::simpleGet(port, "/readyz");
  EXPECT_TRUE(readResp.starts_with("HTTP/1.1 200")) << readResp;

  // Also test liveness probe
  auto liveResp = test::simpleGet(port, "/livez");
  EXPECT_TRUE(liveResp.starts_with("HTTP/1.1 200")) << liveResp;

  // Now start draining and check readiness probe returns 503.
  // Hold a connection open so the drain does not complete immediately
  // (zero active connections would cause the maintenance tick to stop the server
  // before the probe request can connect).
  // Send a request and read the response to guarantee the server has accepted the connection
  // before we begin draining (otherwise the event loop may not have registered it yet).
  test::ClientConnection keepAlive(port);
  ASSERT_NE(keepAlive.fd(), aeronet::kInvalidHandle);
  test::sendAll(keepAlive.fd(), SimpleGetRequest("/livez", http::keepalive));
  auto keepAliveResp = test::recvWithTimeout(keepAlive.fd());
  ASSERT_TRUE(keepAliveResp.starts_with("HTTP/1.1 200")) << keepAliveResp;

  server.beginDrain();
  auto drainResp = test::simpleGet(port, "/readyz");
  EXPECT_TRUE(drainResp.starts_with("HTTP/1.1 503")) << drainResp;
  EXPECT_TRUE(drainResp.ends_with("Not Ready")) << drainResp;

  handle.stop();
}

TEST(SingleHttpServer, DedicatedProbePortIsIgnoredOutsideMultiServer) {
  HttpServerConfig cfg;
  BuiltinProbesConfig probes;
  probes.enabled = true;
  probes.withDedicatedPort(12345);
  cfg.withBuiltinProbes(probes).withPollInterval(1ms);
  SingleHttpServer server(std::move(cfg));
  auto handle = server.startDetached();
  ASSERT_TRUE(test::WaitForServer(server, true));

  const auto resp = test::simpleGet(server.port(), "/readyz");

  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  handle.stop();
  handle.rethrowIfError();
}

}  // namespace aeronet
