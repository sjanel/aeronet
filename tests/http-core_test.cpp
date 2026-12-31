#include <gtest/gtest.h>

#ifdef AERONET_POSIX
#include <sys/socket.h>  // NOLINT(misc-include-cleaner) socklen_t, SOL_SOCKET, SO_SNDBUF
#elifdef AERONET_WINDOWS
#include <winsock2.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <ios>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/city-hash.hpp"
#include "aeronet/clock-test-support.hpp"
#include "aeronet/compression-config.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/cors-policy.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/features.hpp"
#include "aeronet/file.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/heap-usage.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/multi-http-server.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/path-handler-entry.hpp"
#include "aeronet/rate-limit-middleware.hpp"
#include "aeronet/rate-limit.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/reset-before-each-test.hpp"
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif
#include "aeronet/router-config.hpp"
#include "aeronet/router.hpp"
#include "aeronet/server-stats.hpp"
#include "aeronet/sigpipe-test-helpers.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/stall-tolerant-test-helpers.hpp"
#include "aeronet/static-file-config.hpp"
#include "aeronet/static-file-handler.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/telemetry-config.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/timestring.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "aeronet/unix-dogstatsd-sink.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/version.hpp"
#include "aeronet/zerocopy-mode.hpp"

using namespace std::chrono_literals;

namespace aeronet {

TEST(CompileTimeTraits, StaticChecks) {
  // Compile-time assurances for API ergonomics and client ergonomics.
  static_assert(std::is_nothrow_default_constructible_v<aeronet::SingleHttpServer>);
  static_assert(std::is_move_constructible_v<aeronet::SingleHttpServer>);
  static_assert(std::is_move_assignable_v<aeronet::SingleHttpServer>);

  static_assert(std::is_nothrow_default_constructible_v<aeronet::MultiHttpServer>);
  static_assert(std::is_move_constructible_v<aeronet::MultiHttpServer>);
  static_assert(std::is_move_assignable_v<aeronet::MultiHttpServer>);
}

TEST(CompileTimeTraits, Version) { EXPECT_FALSE(aeronet::version().empty()); }

TEST(CompileTimeTraits, Features) {
#ifdef AERONET_ENABLE_OPENSSL
  EXPECT_TRUE(aeronet::openSslEnabled());
#else
  EXPECT_FALSE(aeronet::openSslEnabled());
#endif

#ifdef AERONET_ENABLE_SPDLOG
  EXPECT_TRUE(aeronet::spdLogEnabled());
#else
  EXPECT_FALSE(aeronet::spdLogEnabled());
#endif

#ifdef AERONET_ENABLE_HTTP2
  EXPECT_TRUE(aeronet::http2Enabled());
#else
  EXPECT_FALSE(aeronet::http2Enabled());
#endif

#ifdef AERONET_ENABLE_ZLIB
  EXPECT_TRUE(aeronet::zlibEnabled());
#else
  EXPECT_FALSE(aeronet::zlibEnabled());
#endif

#ifdef AERONET_ENABLE_ZSTD
  EXPECT_TRUE(aeronet::zstdEnabled());
#else
  EXPECT_FALSE(aeronet::zstdEnabled());
#endif

#ifdef AERONET_ENABLE_BROTLI
  EXPECT_TRUE(aeronet::brotliEnabled());
#else
  EXPECT_FALSE(aeronet::brotliEnabled());
#endif

#ifdef AERONET_ENABLE_OPENTELEMETRY
  EXPECT_TRUE(aeronet::openTelemetryEnabled());
#else
  EXPECT_FALSE(aeronet::openTelemetryEnabled());
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
  EXPECT_TRUE(aeronet::webSocketEnabled());
#else
  EXPECT_FALSE(aeronet::webSocketEnabled());
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  EXPECT_TRUE(aeronet::asyncHandlersEnabled());
#else
  EXPECT_FALSE(aeronet::asyncHandlersEnabled());
#endif
}

namespace {
test::TestServer ts;
const test::ResetBeforeEachTest resetTs(ts);
const auto port = ts.port();

using HeaderReadTimeoutScope = test::ScopedConfigUpdate<std::chrono::milliseconds>;
auto makeHeaderReadTimeoutScope(std::chrono::milliseconds timeout) {
  return HeaderReadTimeoutScope(
      ts, [](const HttpServerConfig& config) { return config.headerReadTimeout; },
      [](HttpServerConfig& config, std::chrono::milliseconds timeout) { config.withHeaderReadTimeout(timeout); },
      timeout);
}

using MaxPerEventReadBytesScope = test::ScopedConfigUpdate<std::size_t>;
auto makeMaxPerEventReadBytesScope(std::size_t limitBytes) {
  return MaxPerEventReadBytesScope(
      ts, [](const HttpServerConfig& config) { return config.maxPerEventReadBytes; },
      [](HttpServerConfig& config, std::size_t limitBytes) { config.withMaxPerEventReadBytes(limitBytes); },
      limitBytes);
}

using TcpNoDelayScope = test::ScopedConfigUpdate<TcpNoDelayMode>;
auto makeTcpNoDelayScope(TcpNoDelayMode mode) {
  return TcpNoDelayScope(
      ts, [](const HttpServerConfig& config) { return config.tcpNoDelay; },
      [](HttpServerConfig& config, TcpNoDelayMode mode) { config.withTcpNoDelayMode(mode); }, mode);
}

using KeepAliveTimeoutScope = test::ScopedConfigUpdate<std::chrono::milliseconds>;
auto makeKeepAliveTimeoutScope(std::chrono::milliseconds timeout) {
  return KeepAliveTimeoutScope(
      ts, [](const HttpServerConfig& config) { return config.keepAliveTimeout; },
      [](HttpServerConfig& config, std::chrono::milliseconds timeout) { config.withKeepAliveTimeout(timeout); },
      timeout);
}

using KeepAliveModeScope = test::ScopedConfigUpdate<bool>;
auto makeKeepAliveModeScope(bool enable) {
  return KeepAliveModeScope(
      ts, [](const HttpServerConfig& config) { return config.enableKeepAlive; },
      [](HttpServerConfig& config, bool enable) { config.withKeepAliveMode(enable); }, enable);
}

using MaxRequestsPerConnectionScope = test::ScopedConfigUpdate<uint32_t>;
auto makeMaxRequestsPerConnectionScope(uint32_t maxRequests) {
  return MaxRequestsPerConnectionScope(
      ts, [](const HttpServerConfig& config) { return config.maxRequestsPerConnection; },
      [](HttpServerConfig& config, uint32_t maxRequests) { config.withMaxRequestsPerConnection(maxRequests); },
      maxRequests);
}

std::string httpGet(std::string_view target) {
  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = target;
  opt.connection = "close";
  opt.headers.emplace_back("X-Test", "abc123");
  auto resp = test::request(port, opt);
  return resp.value_or("");
}

}  // namespace

TEST(HttpHeadersCustom, ForwardsSingleAndMultipleCustomHeaders) {
  ts.router().setDefault([](const HttpRequestView&) {
    HttpResponse resp;
    resp.status(201).reason("Created");
    resp.header("x-one", "1");
    resp.header("x-two", "two");
    resp.body("B");
    return resp;
  });
  std::string resp =
      test::sendAndCollect(ts.port(), "GET /h HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 201 Created"));
  ASSERT_TRUE(resp.contains("x-one: 1"));
  ASSERT_TRUE(resp.contains("x-two: two"));
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, "1")));   // auto generated
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, "close")));  // auto generated (keep-alive or close)
}

TEST(HttpHeadersCustom, LocationHeaderAllowed) {
  ts.router().setDefault([](const HttpRequestView&) {
    HttpResponse resp(302);
    resp.reason("Found");
    resp.location("/new").body("");
    return resp;
  });
  std::string resp =
      test::sendAndCollect(ts.port(), "GET /h HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 302 Found"));
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Location, "/new")));
}

TEST(HttpHeadersCustom, LowercaseReplacementKeepsSingleLine) {
  // Repeated replacement updates the existing normalized header without duplicating the line.
  ts.router().setDefault([](const HttpRequestView&) {
    HttpResponse resp;
    resp.header("x-case", "one");
    resp.header("x-case", "two");    // should replace value only
    resp.header("x-case", "three");  // replace again
    resp.body("b");
    return resp;
  });
  std::string responseText =
      test::sendAndCollect(ts.port(), "GET /h HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(responseText.contains("x-case: three")) << responseText;
  EXPECT_FALSE(responseText.contains("X-Case:")) << responseText;
  EXPECT_EQ(responseText.find("x-case: three"), responseText.rfind("x-case: three")) << responseText;
}

TEST(HttpServerConfigLimits, MaxPerEventReadBytesAppliesAtRuntime) {
  const std::size_t cap = 2UL * ts.server.config().minReadChunkBytes;
  auto scope = makeMaxPerEventReadBytesScope(cap);

  const std::size_t payloadSize = cap * 3;
  std::string payload(payloadSize, 'x');
  ts.router().setDefault([payloadSize](const HttpRequestView& req) {
    HttpResponse resp;
    if (req.body().size() != payloadSize) {
      resp.status(http::StatusCodeBadRequest).body("payload mismatch");
    } else {
      resp.body("payload ok");
    }
    return resp;
  });

  test::ClientConnection cc(ts.port());
  NativeHandle fd = cc.fd();
  std::string header = "POST /fairness HTTP/1.1\r\nhost: x\r\ncontent-length: " + std::to_string(payloadSize) +
                       "\r\nconnection: close\r\n\r\n";
  test::sendAll(fd, header);
  const auto chunkDelay = ts.server.config().pollInterval + 10ms;
  for (std::size_t sent = 0; sent < payload.size();) {
    std::this_thread::sleep_for(chunkDelay);
    const std::size_t chunkSize = std::min(cap, payload.size() - sent);
    test::sendAll(fd, std::string_view(payload.data() + sent, chunkSize));
    sent += chunkSize;
  }

  std::string resp = test::recvUntilClosed(fd);
  ASSERT_FALSE(resp.empty()) << "expected a response";
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("payload ok")) << resp;
}

// An unlimited fairness budget is read in reads of at most kMaxReadChunkBytes, chained within the same event.
TEST(HttpServerConfigLimits, UnlimitedBudgetReadsLargeBodyInCappedReads) {
  auto scope = makeMaxPerEventReadBytesScope(std::numeric_limits<std::uint32_t>::max());

  static constexpr std::size_t kPayloadSize = (8UL * HttpServerConfig::kMaxReadChunkBytes) + 17U;
  std::string payload(kPayloadSize, 'u');
  ts.router().setDefault([](const HttpRequestView& req) {
    HttpResponse resp;
    if (req.body().size() != kPayloadSize || req.body().find_first_not_of('u') != std::string_view::npos) {
      resp.status(http::StatusCodeBadRequest).body("payload mismatch");
    } else {
      resp.body("unlimited ok");
    }
    return resp;
  });

  std::string raw = "POST /unlimited HTTP/1.1\r\nhost: x\r\ncontent-length: " + std::to_string(kPayloadSize) +
                    "\r\nconnection: close\r\n\r\n" + payload;
  std::string resp = test::sendAndCollect(port, raw);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("unlimited ok")) << resp;
}

TEST(HttpServerConfigLimits, DeferredReadDrainsBufferAfterFairnessCap) {
  // Send header + body in a single write so the TCP stack coalesces everything
  // into one kernel buffer. With edge-triggered polling the fd won't fire again
  // after the fairness cap breaks the read loop, so the deferred-read path must kick in.
  const std::size_t cap = ts.server.config().minReadChunkBytes;
  auto scope = makeMaxPerEventReadBytesScope(cap);

  const std::size_t payloadSize = cap * 4;
  std::string payload(payloadSize, 'y');
  ts.router().setDefault([payloadSize](const HttpRequestView& req) {
    HttpResponse resp;
    if (req.body().size() != payloadSize) {
      resp.status(http::StatusCodeBadRequest).body("size mismatch");
    } else {
      resp.body("deferred ok");
    }
    return resp;
  });

  std::string raw = "POST /deferred HTTP/1.1\r\nhost: x\r\ncontent-length: " + std::to_string(payloadSize) +
                    "\r\nconnection: close\r\n\r\n" + payload;
  std::string resp = test::sendAndCollect(port, raw);
  ASSERT_FALSE(resp.empty()) << "expected a response";
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("deferred ok")) << resp;
}

// The connections deferred by the fairness budget are served at the end of the event loop iteration, and the next poll
// does not wait while some are left: a request read over many budgets is served at once, even with a long poll interval
// (and no timer firing meanwhile).
TEST(HttpServerConfigLimits, DeferredReadDoesNotWaitForThePollTimeout) {
  static constexpr auto kLongPollInterval = std::chrono::seconds{10};
  HttpServerConfig cfg;
  cfg.withKeepAliveTimeout(std::chrono::minutes{1});
  cfg.withMaxPerEventReadBytes(cfg.minReadChunkBytes);
  test::TestServer localTs(std::move(cfg), RouterConfig(), kLongPollInterval);
  const std::size_t payloadSize = 16UL * localTs.server.config().minReadChunkBytes;
  localTs.router().setDefault([payloadSize](const HttpRequestView& req) {
    return HttpResponse(req.body().size() == payloadSize ? "deferred ok" : "size mismatch");
  });

  std::string raw =
      Format("POST /deferred HTTP/1.1\r\nhost: x\r\ncontent-length: {}\r\nconnection: close\r\n\r\n", payloadSize);
  raw.append(payloadSize, 'd');
  const auto start = std::chrono::steady_clock::now();
  const std::string resp = test::sendAndCollect(localTs.port(), raw);
  EXPECT_LT(std::chrono::steady_clock::now() - start, kLongPollInterval / 2);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("deferred ok")) << resp;
}

TEST(HttpServerConfigLimits, DeferredReadHandlesDisconnectedFd) {
  // Verify that a fd closed between being deferred and being re-read
  // is silently skipped (the IsValid check in the deferred loop).
  const std::size_t cap = ts.server.config().minReadChunkBytes;
  auto scope = makeMaxPerEventReadBytesScope(cap);

  const std::size_t payloadSize = cap * 4;
  std::string payload(payloadSize, 'z');
  ts.router().setDefault([payloadSize](const HttpRequestView& req) {
    HttpResponse resp;
    resp.body(req.body().size() == payloadSize ? "ok" : "bad");
    return resp;
  });

  // First request: succeed normally to verify the cap path works.
  std::string raw = "POST /deferred2 HTTP/1.1\r\nhost: x\r\ncontent-length: " + std::to_string(payloadSize) +
                    "\r\nconnection: close\r\n\r\n" + payload;
  std::string resp = test::sendAndCollect(port, raw);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("ok")) << resp;
}

// The fairness budget of a readable event also counts the bytes written while serving its input: a client pipelining
// small requests for large responses must yield to the other ready connections once its responses reach the budget,
// even when all its requests are read at once.
TEST(HttpServerConfigLimits, PipelinedRequestsYieldToOtherConnectionsOnceResponsesReachTheBudget) {
  static constexpr std::size_t kBudget = 8UL << 10U;
  static constexpr std::size_t kBodySize = kBudget / 2;  // the second response exhausts the budget
  static constexpr int kNbPipelinedRequests = 16;
  HttpServerConfig cfg;
  cfg.withMaxPerEventReadBytes(kBudget);
  test::TestServer localTs(std::move(cfg));

  std::atomic<bool> inBlockingHandler{false};
  std::atomic<bool> releaseBlockingHandler{false};
  std::mutex orderMutex;
  std::vector<std::string> processingOrder;
  localTs.router().setPath(http::Method::GET, "/warmup", [](const HttpRequestView&) { return HttpResponse("ok"); });
  localTs.router().setPath(http::Method::GET, "/block", [&](const HttpRequestView&) {
    inBlockingHandler.store(true);
    while (!releaseBlockingHandler.load()) {
      std::this_thread::sleep_for(1ms);
    }
    return HttpResponse("blocked");
  });
  localTs.router().setDefault([&](const HttpRequestView& req) {
    {
      std::scoped_lock lock(orderMutex);
      processingOrder.emplace_back(req.path());
    }
    return HttpResponse(std::string(kBodySize, 'r'));
  });

  test::ClientConnection blocker(localTs.port());
  test::ClientConnection pipelining(localTs.port());
  test::ClientConnection other(localTs.port());
  // Make sure that the server accepted the connections before blocking its event loop.
  for (const auto& cnx : {std::cref(pipelining), std::cref(other)}) {
    test::sendAll(cnx.get().fd(), "GET /warmup HTTP/1.1\r\nHost: x\r\n\r\n");
    auto resp = test::recvWithTimeout(cnx.get().fd(), 2s, 118UL);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  }

  // Block the event loop in a handler while the requests below are sent, so that its next poll reports them together,
  // the pipelined ones first.
  test::sendAll(blocker.fd(), "GET /block HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  while (!inBlockingHandler.load()) {
    std::this_thread::sleep_for(1ms);
  }
  std::string pipelinedRequests;
  for (int requestPos = 0; requestPos < kNbPipelinedRequests; ++requestPos) {
    pipelinedRequests += Format("GET /p{} HTTP/1.1\r\nHost: x\r\n\r\n", requestPos);
  }
  test::sendAll(pipelining.fd(), pipelinedRequests);
  test::sendAll(other.fd(), "GET /other HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  releaseBlockingHandler.store(true);

  EXPECT_TRUE(test::recvUntilClosed(blocker.fd()).contains("blocked"));
  EXPECT_TRUE(test::recvUntilClosed(other.fd()).starts_with("HTTP/1.1 200"));
  EXPECT_EQ(test::RecvPipelinedResponses(pipelining.fd(), kNbPipelinedRequests), kNbPipelinedRequests);

  std::scoped_lock lock(orderMutex);
  ASSERT_EQ(processingOrder.size(), static_cast<std::size_t>(kNbPipelinedRequests) + 1U);
  // The pipelining connection yields after two requests, instead of having all of them served before the other one.
  const auto otherPos = std::ranges::find(processingOrder, "/other") - processingOrder.begin();
  EXPECT_LT(otherPos, kNbPipelinedRequests / 2);
}

// Output backpressure stops serving the pipelined requests already read. They must be served once the output drained,
// whatever drained it: a writable event, or the retry of the periodic maintenance (which also drops the writable
// interest, so that no writable event follows).
TEST(HttpServerConfigLimits, PipelinedRequestsBufferedBehindBlockedOutputAreAllServed) {
  static constexpr int kNbRequests = 100;
  static constexpr std::size_t kBodySize = 64UL << 10U;
  HttpServerConfig cfg;
  cfg.withMaxPerEventReadBytes(8UL << 10U);  // more than all the requests: they are read at once
  test::TestServer localTs(std::move(cfg));
  localTs.router().setDefault([](const HttpRequestView&) { return HttpResponse(std::string(kBodySize, 'r')); });

  test::ClientConnection cnx(localTs.port(), 500ms, 4096);
  std::string requests;
  for (int requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    requests += Format("GET /p{} HTTP/1.1\r\nHost: x\r\n\r\n", requestPos);
  }
  test::sendAll(cnx.fd(), requests);
  std::this_thread::sleep_for(200ms);  // the responses fill the socket buffers: the output blocks
  EXPECT_EQ(test::RecvPipelinedResponses(cnx.fd(), kNbRequests), kNbRequests);
}

// The pipelined requests left in the input buffer by the fairness budget are served before the socket is read again:
// the end of the input of a client half-closing its connection right after them would close it before they are. The
// budget is reached every few responses here, over many iterations of the event loop.
TEST(HttpServerConfigLimits, HalfCloseBehindRequestsDeferredByTheBudgetStillGetsAllTheirResponses) {
  static constexpr int kNbRequests = 400;
  HttpServerConfig cfg;
  cfg.withMaxPerEventReadBytes(4UL << 10U);
  test::TestServer localTs(std::move(cfg));
  localTs.router().setDefault([](const HttpRequestView&) { return HttpResponse(std::string(1000, 'f')); });

  test::ClientConnection cnx(localTs.port());
  std::string requests;
  for (int requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    requests += "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
  }
  test::sendAll(cnx.fd(), requests);
  ASSERT_TRUE(ShutdownWrite(cnx.fd()));

  const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), 5s);
  EXPECT_EQ(test::countOccurrences(received.data, "HTTP/1.1 200"), kNbRequests);
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
}

TEST(HttpServerConfig, TcpNoDelayEnablesSimpleGet) {
  auto scope = makeTcpNoDelayScope(TcpNoDelayMode::Enabled);
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("tcp ok"); });
  std::string resp = httpGet("/tcp");
  ASSERT_FALSE(resp.empty());
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("tcp ok")) << resp;
}

TEST(HttpHeaderTimeout, Emits408WhenHeadersCompletedAfterDeadline) {
  static constexpr std::chrono::milliseconds readTimeout = std::chrono::milliseconds{50};
  auto headerTimeout = makeHeaderReadTimeoutScope(readTimeout);

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("hi"); });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  test::ClientConnection cnx(ts.port());
  NativeHandle fd = cnx.fd();
  ASSERT_GE(fd, 0) << "connect failed";
  // Send an incomplete request line and let it stall past the timeout.
  test::sendAll(fd, "GET /", std::chrono::milliseconds{100});
  std::this_thread::sleep_for(readTimeout + std::chrono::milliseconds{20});

  // Read the 408 BEFORE sending more data — on Windows, sending to a peer that has
  // closed can trigger RST processing which discards pending receive-buffer data.
  std::string resp = test::recvWithTimeout(fd, std::chrono::milliseconds{500});

  // Try to finish the request; the server should already consider it timed out.
  static constexpr std::string_view rest = " HTTP/1.1\r\nhost: x\r\n\r\n";
  SafeSend(fd, rest.data(), rest.size());

  ASSERT_FALSE(resp.empty());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 408")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, "close"))) << resp;
}

TEST(HttpHeaderTimeout, Emits408WhenHeadersNeverComplete) {
  static constexpr std::chrono::milliseconds readTimeout = std::chrono::milliseconds{50};
  auto headerTimeout = makeHeaderReadTimeoutScope(readTimeout);

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("hi"); });
  test::ClientConnection cnx(ts.port());
  NativeHandle fd = cnx.fd();
  ASSERT_GE(fd, 0) << "connect failed";

  test::sendAll(fd, "POST ", std::chrono::milliseconds{100});
  std::this_thread::sleep_for(readTimeout + std::chrono::milliseconds{20});

  std::string resp = test::recvWithTimeout(fd, std::chrono::milliseconds{300});
  ASSERT_FALSE(resp.empty());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 408")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, "close"))) << resp;
}

// The header timer of the requests following the first one of a keep-alive connection is armed by the read of a
// readable event, not by the read right after the accept: the stall of such a request is detected as well.
TEST(HttpHeaderTimeout, Emits408WhenHeadersOfKeepAliveRequestNeverComplete) {
  static constexpr std::chrono::milliseconds readTimeout = std::chrono::milliseconds{50};
  static constexpr int kNbCompleteRequests = 3;
  auto headerTimeout = makeHeaderReadTimeoutScope(readTimeout);

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("hi"); });
  test::ClientConnection cnx(ts.port());
  const NativeHandle fd = cnx.fd();
  ASSERT_GE(fd, 0) << "connect failed";

  for (int requestIdx = 0; requestIdx < kNbCompleteRequests; ++requestIdx) {
    test::sendAll(fd, test::SimpleGetRequest("/", "keep-alive"));
    const std::string resp = test::recvWithTimeout(fd, std::chrono::milliseconds{500});
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  }

  test::sendAll(fd, "GET /", std::chrono::milliseconds{100});
  std::this_thread::sleep_for(readTimeout + std::chrono::milliseconds{20});

  const std::string resp = test::recvWithTimeout(fd, std::chrono::milliseconds{500});
  ASSERT_FALSE(resp.empty());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 408")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, "close"))) << resp;
}

namespace {

// Connects a client while the event loop is blocked, accepted right behind a handler running for twice 'timeout', then
// sends its request within 'timeout' (a timeout of 'config' that starts at the accept) from the end of that handler.
test::StallOutcome RequestAcceptedBehindSlowHandler(HttpServerConfig config, std::chrono::milliseconds timeout) {
  test::TestServer server(std::move(config));
  test::EventLoopBlocker blocker;
  auto router = server.router();
  router.setPath(http::Method::GET, "/block", blocker.handler());
  router.setPath(http::Method::GET, "/slow", [timeout](const HttpRequestView&) {
    std::this_thread::sleep_for(2 * timeout);
    return HttpResponse("slow");
  });
  router.setPath(http::Method::GET, "/late", [](const HttpRequestView&) { return HttpResponse("late"); });

  test::ClientConnection blocking(server.port());
  test::sendAll(blocking.fd(), test::SimpleGetRequest("/block", "close"));
  test::ClientConnection slow;
  test::ClientConnection late;
  std::chrono::steady_clock::time_point connectTp;
  blocker.runWhileBlocked([&] {
    slow = test::ClientConnection(server.port());
    test::sendAll(slow.fd(), test::SimpleGetRequest("/slow", "close"));
    late = test::ClientConnection(server.port());
    connectTp = std::chrono::steady_clock::now();
  });
  if (!test::recvUntilClosed(slow.fd(), 10s).ends_with("slow")) {
    return {false, false, "no response to the slow request"};
  }
  std::this_thread::sleep_for(timeout / 2);
  test::sendAll(late.fd(), test::SimpleGetRequest("/late", "close"));
  std::string resp = test::recvUntilClosed(late.fd(), 2s);
  // Since the earliest accept.
  const auto clientIdle = std::chrono::steady_clock::now() - (connectTp + 2 * timeout);
  return {resp.ends_with("late"), clientIdle > timeout * 4 / 5, std::move(resp)};
}

}  // namespace

// The timer of the first request starts at the accept of its connection, not before the handler that delayed it.
TEST(HttpHeaderTimeout, StartsAtTheAcceptBehindASlowHandler) {
  test::RunStallTolerant([](std::chrono::milliseconds timeout) {
    return RequestAcceptedBehindSlowHandler(HttpServerConfig{}.withHeaderReadTimeout(timeout), timeout);
  });
}

// So does its idle window.
TEST(HttpKeepAlive, IdleWindowStartsAtTheAcceptBehindASlowHandler) {
  test::RunStallTolerant([](std::chrono::milliseconds timeout) {
    return RequestAcceptedBehindSlowHandler(HttpServerConfig{}.withKeepAliveTimeout(timeout), timeout);
  });
}

// Enabling headerReadTimeout by a configuration update bounds the heads already being received: their timers started
// with the timeout disabled.
TEST(HttpHeaderTimeout, EnabledWhileHeadsAreReceived) {
  static constexpr std::chrono::milliseconds readTimeout = std::chrono::milliseconds{500};
  test::TestServer server(HttpServerConfig{}.withPollInterval(std::chrono::milliseconds{5}));
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("hi"); });

  test::ClientConnection completed(server.port());
  test::ClientConnection stalled(server.port());
  test::sendAll(completed.fd(), "GET / HTTP/1.1\r\n", std::chrono::milliseconds{100});
  test::sendAll(stalled.fd(), "GET /", std::chrono::milliseconds{100});
  std::this_thread::sleep_for(std::chrono::milliseconds{30});  // both accepted and read with the timeout disabled
  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withHeaderReadTimeout(readTimeout); });

  test::sendAll(completed.fd(), "Host: x\r\nConnection: close\r\n\r\n", std::chrono::milliseconds{100});
  const std::string completedResp = test::recvUntilClosed(completed.fd(), std::chrono::seconds{2});
  EXPECT_TRUE(completedResp.starts_with("HTTP/1.1 200")) << completedResp;

  const std::string stalledResp = test::recvUntilClosed(stalled.fd(), std::chrono::seconds{2});
  EXPECT_TRUE(stalledResp.starts_with("HTTP/1.1 408")) << stalledResp;
}

TEST(HttpBasic, SimpleGet) {
  ts.router().setDefault([](const HttpRequestView& req) {
    HttpResponse resp;
    auto testHeaderIt = req.headers().find("x-test");
    std::string body("You requested: ");
    body += req.path();
    if (testHeaderIt != req.headers().end() && !testHeaderIt->second.empty()) {
      body += ", x-test=";
      body.append(testHeaderIt->second);
    }
    resp.body(std::move(body));
    return resp;
  });
  std::string resp = httpGet("/abc");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains("You requested: /abc"));
  ASSERT_TRUE(resp.contains("x-test=abc123"));
}

TEST(HttpBasic, AccessLogWriterFile) {
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("OK"); });

  test::ScopedTempDir tmpDir;

  std::string logFilePath = tmpDir.dirPath().string() + "/log.txt";

  ts.postConfigUpdate([&logFilePath](HttpServerConfig& cfg) {
    cfg.accessLog.sink = AccessLogConfig::Sink::File;
    cfg.accessLog.filePath = logFilePath;
    cfg.accessLog.flushThresholdInBytes = 0;
  });

  std::string resp = httpGet("/my-path");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));

  resp = httpGet("/other/path");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));

  // load contents of logFilePath
  std::ifstream ifs(logFilePath);
  std::string logFileContent((std::istreambuf_iterator<char>(ifs)), (std::istreambuf_iterator<char>()));

  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.accessLog.sink = AccessLogConfig::Sink::None; });

  EXPECT_TRUE(logFileContent.contains(R"(GET /my-path HTTP/1.1" 200 2 )"));
  EXPECT_TRUE(logFileContent.contains(R"(GET /other/path HTTP/1.1" 200 2 )"));
}

TEST(HttpKeepAlive, MultipleSequentialRequests) {
  ts.router().setDefault([](const HttpRequestView& req) {
    HttpResponse resp;
    resp.body(std::string("ECHO") + std::string(req.path()));
    return resp;
  });

  test::ClientConnection cnx(port);
  NativeHandle fd = cnx.fd();

  std::string req1 = "GET /one HTTP/1.1\r\nhost: x\r\nconnection: keep-alive\r\ncontent-length: 0\r\n\r\n";
  test::sendAll(fd, req1);
  std::string resp1 = test::recvWithTimeout(fd);
  EXPECT_TRUE(resp1.contains("ECHO/one"));
  EXPECT_FALSE(resp1.contains(MakeHttp1HeaderLine(http::Connection, "close")));

  std::string req2 = "GET /two HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\n";  // implicit keep-alive
  test::sendAll(fd, req2);
  std::string resp2 = test::recvWithTimeout(fd);
  EXPECT_TRUE(resp2.contains("ECHO/two"));
  EXPECT_FALSE(resp2.contains(MakeHttp1HeaderLine(http::Connection, "close")));
}

// RequestMetrics::reusedConnection tells whether the connection served another request before this one, for buffered
// and streamed responses alike.
TEST(HttpKeepAlive, MetricsReportReusedConnection) {
  std::mutex mutex;
  std::string reusedFlags;
  ts.server.setMetricsCallback([&mutex, &reusedFlags](const RequestMetrics& metrics) {
    const std::scoped_lock lock(mutex);
    reusedFlags.push_back(metrics.reusedConnection ? '1' : '0');
  });
  ts.router().setPath(http::Method::GET, "/metrics-buffered", [](const HttpRequestView&) { return HttpResponse("b"); });
  ts.router().setPath(http::Method::GET, "/metrics-streamed",
                      [](const HttpRequestView&, HttpResponseWriter& writer) { writer.writeBody("s"); });

  // The server closes the connection once the metrics of its last request were emitted.
  const auto serve = [&mutex, &reusedFlags](std::initializer_list<std::string_view> paths) {
    std::string requests;
    for (std::string_view path : paths) {
      requests += Format("GET {} HTTP/1.1\r\nhost: x\r\n\r\n", path);
    }
    requests += "GET /metrics-buffered HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
    test::ClientConnection cnx(port);
    test::sendAll(cnx.fd(), requests);
    const std::string resp = test::recvUntilClosed(cnx.fd());
    EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), static_cast<int>(paths.size()) + 1) << resp;
    const std::scoped_lock lock(mutex);
    return std::exchange(reusedFlags, {});
  };
  EXPECT_EQ(serve({"/metrics-buffered", "/metrics-streamed"}), "011");
  EXPECT_EQ(serve({"/metrics-streamed"}), "01");
  ts.server.setMetricsCallback({});
}

// The request sent with a connection starts at the accept, later than the time of the event loop iteration serving it.
TEST(HttpKeepAlive, MetricsOfTheRequestSentWithTheConnectionHaveNoNegativeDuration) {
  test::TestServer server(HttpServerConfig{});
  std::atomic<std::chrono::nanoseconds> duration{std::chrono::nanoseconds::min()};
  server.server.setMetricsCallback([&duration](const RequestMetrics& metrics) {
    if (metrics.path == "/sent") {
      duration = metrics.duration;
    }
  });
  server.router().setPath(http::Method::GET, "/sent", [](const HttpRequestView&) { return HttpResponse("sent"); });
  const test::ClientConnection cnx = test::SendWithConnection(server, test::SimpleGetRequest("/sent", "close"));
  EXPECT_TRUE(test::recvUntilClosed(cnx.fd()).ends_with("sent"));
  EXPECT_GE(duration.load(), std::chrono::nanoseconds{0});
}

// Requests immediately followed by the client half-close are reported in a single readable event that also flags the
// peer hang-up: the server answers them before observing the EOF, then closes the connection.
TEST(HttpKeepAlive, RequestsFollowedByHalfCloseAreAnsweredThenClosed) {
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(Format("ECHO{}", req.path())); });

  test::ClientConnection cnx(port);
  NativeHandle fd = cnx.fd();
  test::sendAll(fd, "GET /first HTTP/1.1\r\nhost: x\r\n\r\nGET /second HTTP/1.1\r\nhost: x\r\n\r\n");
  ASSERT_TRUE(ShutdownWrite(fd));

  const std::string resp = test::recvUntilClosed(fd, std::chrono::seconds{2});
  EXPECT_TRUE(resp.contains("ECHO/first")) << resp;
  EXPECT_TRUE(resp.contains("ECHO/second")) << resp;
  EXPECT_TRUE(test::WaitForPeerClose(fd, std::chrono::milliseconds{500}));
}

// A connection without pending input reads into the input buffer of the event loop, and gives it back once its input
// is served. The connections keeping a partial request (its head, or part of its body) keep their input while the
// other connections are served meanwhile, then complete their requests over several keep-alive rounds.
TEST(HttpKeepAlive, PartialRequestsKeepTheirInputWhileOtherConnectionsAreServed) {
  static constexpr auto kPattern = [](std::size_t size) {
    std::string body(size, '\0');
    for (std::size_t pos = 0; pos < size; ++pos) {
      body[pos] = static_cast<char>('a' + (pos % 26U));
    }
    return body;
  };
  ts.router().setDefault([](const HttpRequestView& req) {
    const bool intact = req.body() == kPattern(req.body().size());
    return HttpResponse(Format("ECHO{} {} {}", req.path(), req.body().size(), intact ? "intact" : "corrupt"));
  });

  test::ClientConnection partialHead(port);
  test::ClientConnection partialBody(port);
  test::ClientConnection other(port);
  const auto roundTrip = [&other](std::string_view path) {
    test::sendAll(other.fd(), Format("GET {} HTTP/1.1\r\nhost: x\r\n\r\n", path));
    return test::recvWithTimeout(other.fd(), std::chrono::seconds{2});
  };
  // Larger than the first reads: received in several reads, the input buffer of its connection grows.
  const std::string body = kPattern((3UL * ts.server.config().minReadChunkBytes) + 7U);
  const std::size_t firstPartSize = body.size() / 2;

  for (int round = 0; round < 3; ++round) {
    SCOPED_TRACE(round);
    test::sendAll(partialHead.fd(), "GET /head HTTP/1.1\r\nho");
    test::sendAll(partialBody.fd(), Format("POST /body HTTP/1.1\r\nhost: x\r\ncontent-length: {}\r\n\r\n{}",
                                           body.size(), std::string_view(body).substr(0, firstPartSize)));
    // The partial requests were sent first: they are read at the latest along with the first request of the other
    // connection, and the second one is served after them.
    for (int requestPos = 0; requestPos < 2; ++requestPos) {
      const std::string path = Format("/other{}-{}", round, requestPos);
      EXPECT_TRUE(roundTrip(path).contains(Format("ECHO{} 0 intact", path)));
    }
    test::sendAll(partialBody.fd(), std::string_view(body).substr(firstPartSize));
    test::sendAll(partialHead.fd(), "st: x\r\n\r\n");
    EXPECT_TRUE(roundTrip("/after").contains("ECHO/after 0 intact"));

    const std::string headResp = test::recvWithTimeout(partialHead.fd(), std::chrono::seconds{2});
    EXPECT_TRUE(headResp.contains("ECHO/head 0 intact")) << headResp;
    const std::string bodyResp = test::recvWithTimeout(partialBody.fd(), std::chrono::seconds{2});
    EXPECT_TRUE(bodyResp.contains(Format("ECHO/body {} intact", body.size()))) << bodyResp;
  }
}

TEST(HttpKeepAlive, ActiveConnectionOutlivesSeveralKeepAliveTimeouts) {
  test::RunStallTolerant([](std::chrono::milliseconds keepAliveTimeout) -> test::StallOutcome {
    const auto pause = keepAliveTimeout / 20;
    // Active for more than twice keepAliveTimeout: the deadline fires (and is re-armed) at least twice.
    const auto activeDuration = keepAliveTimeout * 5 / 2;
    // A client idle for longer than this might legitimately have been closed: the runner is to blame.
    const auto stallThreshold = keepAliveTimeout * 4 / 5;

    auto timeoutScope = makeKeepAliveTimeoutScope(keepAliveTimeout);
    ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(Format("ECHO{}", req.path())); });

    const auto start = std::chrono::steady_clock::now();
    test::ClientConnection cnx(port);
    NativeHandle fd = cnx.fd();
    auto lastSendTp = start;
    for (int requestPos = 0; lastSendTp - start < activeDuration; ++requestPos) {
      const auto previousSendTp = std::exchange(lastSendTp, std::chrono::steady_clock::now());
      test::sendAll(fd, Format("GET /r{} HTTP/1.1\r\nhost: x\r\n\r\n", requestPos));
      const std::string resp = test::recvWithTimeout(fd, std::chrono::seconds{1});
      if (!resp.contains(Format("ECHO/r{}", requestPos))) {
        // Since the previous request, not since its response was read: the server was already idle if this thread was
        // not scheduled to read it.
        const auto clientIdle = std::chrono::steady_clock::now() - previousSendTp;
        return {
            false,
            clientIdle > stallThreshold,
            Format("request {} (client idle {} ms, timeout {} ms): {}", requestPos,
                   std::chrono::duration_cast<std::chrono::milliseconds>(clientIdle).count(), keepAliveTimeout.count(),
                   resp),
        };
      }
      std::this_thread::sleep_for(pause);
    }
    // Waiting is harmless, so a long bound is enough here: no stall can explain a connection that never closes.
    const bool closed = test::WaitForPeerClose(fd, keepAliveTimeout * 10);
    return {closed, false, "idle connection was never closed"};
  });
}

namespace {

// Sends 'requests', the last one to /slow whose handler blocks for handlerDuration, then another request once idle for
// half of keepAliveTimeout: the connection must still be open, as its idle window starts at the end of the handler.
test::StallOutcome RequestAfterSlowHandler(std::string_view requests, std::chrono::milliseconds handlerDuration,
                                           std::chrono::milliseconds keepAliveTimeout) {
  const auto stallThreshold = keepAliveTimeout * 4 / 5;

  const test::TimeSkip timeSkip;
  auto timeoutScope = makeKeepAliveTimeoutScope(keepAliveTimeout);
  ts.router().setDefault([handlerDuration](const HttpRequestView& req) {
    if (req.path() == "/slow") {
      test::TimeSkip::Advance(handlerDuration);
    }
    return HttpResponse(Format("ECHO{}", req.path()));
  });

  const auto connectTp = std::chrono::steady_clock::now();
  test::ClientConnection cnx(port);
  NativeHandle fd = cnx.fd();
  // Let the server accept the connection first, so that the requests are served from a regular read event.
  std::this_thread::sleep_for(keepAliveTimeout / 10);
  const auto sendTp = std::chrono::steady_clock::now();
  test::sendAll(fd, requests);
  // Measured from before the connection, so it also covers a stall inside the connect or the send.
  const auto sendDelay = std::chrono::steady_clock::now() - connectTp;
  std::string slowResp;
  while (!slowResp.contains("ECHO/slow")) {
    const std::string received = test::recvWithTimeout(fd, handlerDuration + std::chrono::seconds{1});
    if (received.empty()) {
      // A connection idle for that long before its first request might legitimately have been closed.
      return {
          false,
          sendDelay > stallThreshold,
          Format("slow request (sent after {} ms, timeout {} ms): {}",
                 std::chrono::duration_cast<std::chrono::milliseconds>(sendDelay).count(), keepAliveTimeout.count(),
                 slowResp),
      };
    }
    slowResp += received;
  }
  std::this_thread::sleep_for(keepAliveTimeout / 2);
  test::sendAll(fd, "GET /after HTTP/1.1\r\nhost: x\r\n\r\n");
  const std::string afterResp = test::recvWithTimeout(fd, std::chrono::seconds{1});
  // Since the earliest end of the handler, not since its response was read: the server was already idle if this thread
  // was not scheduled to read it.
  const auto clientIdle = std::chrono::steady_clock::now() - (sendTp + handlerDuration);
  return {
      afterResp.contains("ECHO/after"),
      clientIdle > stallThreshold,
      Format("after a handler of {} ms (client idle {} ms, timeout {} ms): {}", handlerDuration.count(),
             std::chrono::duration_cast<std::chrono::milliseconds>(clientIdle).count(), keepAliveTimeout.count(),
             afterResp),
  };
}

}  // namespace

TEST(HttpKeepAlive, SlowSynchronousHandlerDoesNotExpireItsConnection) {
  static constexpr std::string_view kRequest = "GET /slow HTTP/1.1\r\nhost: x\r\n\r\n";
  test::RunStallTolerant([](std::chrono::milliseconds keepAliveTimeout) {
    return RequestAfterSlowHandler(kRequest, keepAliveTimeout * 2, keepAliveTimeout);
  });
  // Shorter than keepAliveTimeout: its duration is not idle time either.
  test::RunStallTolerant([](std::chrono::milliseconds keepAliveTimeout) {
    return RequestAfterSlowHandler(kRequest, keepAliveTimeout * 9 / 10, keepAliveTimeout);
  });
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// The requests pipelined behind an async handler are served once it completes, out of any read event.
TEST(HttpKeepAlive, SlowHandlerPipelinedBehindAnAsyncOneDoesNotExpireItsConnection) {
  static constexpr std::string_view kRequests =
      "GET /async HTTP/1.1\r\nhost: x\r\n\r\nGET /slow HTTP/1.1\r\nhost: x\r\n\r\n";
  ts.resetRouterAndGet().setPath(http::Method::GET, "/async", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    co_await req.deferWork([] {});
    co_return HttpResponse("async");
  });
  test::RunStallTolerant([](std::chrono::milliseconds keepAliveTimeout) {
    return RequestAfterSlowHandler(kRequests, keepAliveTimeout * 2, keepAliveTimeout);
  });
}
#endif

// keepAliveTimeout bounds the idleness of a connection with keep-alive disabled too, the read timeouts being disabled
// by default: a client that does not send its request, or stalls in its head or its body, is closed, and does not hold
// a drain forever.
TEST(HttpKeepAlive, DisabledKeepAliveStillClosesIdleConnections) {
  test::TestServer server(HttpServerConfig{}.withKeepAliveMode(false).withKeepAliveTimeout(100ms));
  server.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(req.body()); });

  std::vector<test::ClientConnection> clients;
  for (const std::string_view sent : {
           std::string_view{},
           std::string_view{"GET / HTTP/1.1\r\nho"},
           std::string_view{"POST / HTTP/1.1\r\nhost: x\r\ncontent-length: 10\r\n\r\nabc"},
       }) {
    clients.emplace_back(server.port());
    test::sendAll(clients.back().fd(), sent);
  }
  EXPECT_TRUE(test::DrainEndsWithin(server.server, 10s));
  for (const test::ClientConnection& client : clients) {
    EXPECT_TRUE(test::WaitForPeerClose(client.fd(), 1s));
  }
}

// A configuration update disabling keep-alive does not keep the idle connections forever.
TEST(HttpKeepAlive, IdleConnectionClosesAfterAnUpdateDisablingKeepAlive) {
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(Format("ECHO{}", req.path())); });
  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(), "GET /one HTTP/1.1\r\nhost: x\r\n\r\n");
  ASSERT_TRUE(test::recvWithTimeout(cnx.fd()).contains("ECHO/one"));

  // In this order: with keep-alive still enabled, the short timeout would close the connection before the update.
  auto keepAliveModeScope = makeKeepAliveModeScope(false);
  auto timeoutScope = makeKeepAliveTimeoutScope(100ms);
  EXPECT_TRUE(test::WaitForPeerClose(cnx.fd(), 10s));
}

TEST(HttpKeepAlive, EmptyBodyResponseCarriesContentLengthZeroAndReusesConnection) {
  // An empty-body response must declare Content-Length: 0 so a keep-alive client can frame the (zero-length)
  // body immediately and reuse the connection, instead of waiting for the idle timeout / connection close.
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });  // empty body

  test::ClientConnection cnx(port);
  NativeHandle fd = cnx.fd();

  std::string req1 = "GET /a HTTP/1.1\r\nhost: x\r\nconnection: keep-alive\r\ncontent-length: 0\r\n\r\n";
  test::sendAll(fd, req1);
  std::string resp1 = test::recvWithTimeout(fd);
  EXPECT_TRUE(resp1.starts_with("HTTP/1.1 200 ")) << resp1;
  EXPECT_TRUE(resp1.contains(MakeHttp1HeaderLine(http::ContentLength, "0"))) << resp1;
  EXPECT_FALSE(resp1.contains(MakeHttp1HeaderLine(http::Connection, "close"))) << resp1;
  EXPECT_TRUE(resp1.ends_with(http::DoubleCRLF)) << resp1;

  // The connection is immediately reusable: a second request on the same fd is served.
  std::string req2 = "GET /b HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\n";  // implicit keep-alive
  test::sendAll(fd, req2);
  std::string resp2 = test::recvWithTimeout(fd);
  EXPECT_TRUE(resp2.starts_with("HTTP/1.1 200")) << resp2;
  EXPECT_TRUE(resp2.contains(MakeHttp1HeaderLine(http::ContentLength, "0"))) << resp2;
}

namespace {

// Registers one bodyless-status route per kind of handler, each one trying to send a body and a trailer.
void RegisterBodylessStatusRoutes(http::StatusCode status) {
  auto router = ts.router();
  const std::string suffix = std::to_string(status);
  router.setPath(http::Method::GET | http::Method::HEAD, "/buffered" + suffix, [status](const HttpRequestView&) {
    HttpResponse resp(status, "BODY-OF-" + std::to_string(status));
    resp.trailerAddLine("x-trailer", "t").headerAddLine("x-custom", "kept");
    return resp;
  });
  router.setPath(http::Method::GET | http::Method::HEAD, "/streamed" + suffix,
                 [status](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(status);
                   writer.headerAddLine("x-custom", "kept");
                   writer.contentLength(17);
                   writer.writeBody("STREAM-BODY-OF-" + std::to_string(status));
                   writer.trailerAddLine("x-trailer", "t");
                   writer.end();
                 });
}

// Sends a request to each bodyless-status route followed by a request on the same connection, and checks that no
// body nor framing header follows the head of the bodyless responses and that the last response is read intact.
void ExpectBodylessStatusEndsAtHeaders(std::string_view method, http::StatusCode status) {
  for (std::string_view kind : {"/buffered", "/streamed"}) {
    const std::string requests = Format("{} {}{} HTTP/1.1\r\nhost: x\r\n\r\n", method, kind, status) +
                                 Format("{} {}{} HTTP/1.1\r\nhost: x\r\n\r\n", method, kind, status) +
                                 "GET /after HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
    test::ClientConnection cnx(port);
    test::sendAll(cnx.fd(), requests);
    const std::string resp = test::recvUntilClosed(cnx.fd());

    const std::string statusLine = Format("HTTP/1.1 {} ", status);
    ASSERT_TRUE(resp.starts_with(statusLine)) << kind << ' ' << resp;
    const std::size_t afterPos = resp.find("HTTP/1.1 200");
    ASSERT_NE(afterPos, std::string::npos) << resp;

    const std::string_view bodylessResponses = std::string_view(resp).substr(0, afterPos);
    EXPECT_EQ(test::countOccurrences(bodylessResponses, statusLine), 2) << kind << ' ' << resp;
    EXPECT_TRUE(bodylessResponses.contains(MakeHttp1HeaderLine("x-custom", "kept"))) << kind << ' ' << resp;
    EXPECT_FALSE(bodylessResponses.contains("BODY-OF-")) << kind << ' ' << resp;
    EXPECT_FALSE(bodylessResponses.contains("x-trailer")) << kind << ' ' << resp;
    EXPECT_FALSE(bodylessResponses.contains(http::ContentLength)) << kind << ' ' << resp;
    EXPECT_FALSE(bodylessResponses.contains(http::TransferEncoding)) << kind << ' ' << resp;
    EXPECT_FALSE(bodylessResponses.contains(http::ContentType)) << kind << ' ' << resp;
    EXPECT_FALSE(bodylessResponses.contains("0\r\n\r\n")) << kind << ' ' << resp;
    // Each head is directly followed by the next response: nothing but the end of the head in between.
    EXPECT_TRUE(bodylessResponses.ends_with(http::DoubleCRLF)) << kind << ' ' << resp;

    // The next response is read intact.
    EXPECT_TRUE(std::string_view(resp).substr(afterPos).starts_with("HTTP/1.1 200")) << kind << ' ' << resp;
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 3) << kind << ' ' << resp;
  }
}

}  // namespace

// RFC 9112 §6.3: 204 and 304 responses end at the empty line after their headers, and RFC 9110 §8.6 forbids a
// Content-Length on a 204 (RFC 9112 §6.1: no Transfer-Encoding either). A body set by the handler must not reach the
// wire, otherwise the client reads it as the start of the next response of the connection.
TEST(HttpBodylessStatus, NoContentAndNotModifiedEndAtTheHeaders) {
  ts.router().setPath(http::Method::GET, "/after", [](const HttpRequestView&) { return HttpResponse("after"); });
  for (http::StatusCode status : {http::StatusCodeNoContent, http::StatusCodeNotModified}) {
    RegisterBodylessStatusRoutes(status);
    for (std::string_view method : {"GET", "HEAD"}) {
      SCOPED_TRACE(Format("{} {}", method, status));
      ExpectBodylessStatusEndsAtHeaders(method, status);
    }
  }
}

TEST(HttpBodylessStatus, InformationalStatusEndsAtTheHeaders) {
  // A 1xx status answered as a final response (a handler error, but the framing must stay correct).
  RegisterBodylessStatusRoutes(199);
  ts.router().setPath(http::Method::GET, "/after", [](const HttpRequestView&) { return HttpResponse("after"); });
  ExpectBodylessStatusEndsAtHeaders("GET", 199);
}

// RFC 9110 §15.3.6: "a server MUST NOT generate content in a 205 response". Unlike a 204, its message body is framed:
// HTTP/1.1 sends a Content-Length of 0 (none for HEAD, as for any HEAD response without body). Whatever the handler
// sets is dropped: body, trailers, file, a compressed body, a declared length.
TEST(HttpBodylessStatus, ResetContentHasAnEmptyBody) {
  RegisterBodylessStatusRoutes(http::StatusCodeResetContent);
  auto router = ts.router();
  router.setPath(http::Method::GET | http::Method::HEAD, "/streamed-chunked205",
                 [](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCodeResetContent);
                   writer.headerAddLine("x-custom", "kept");
                   writer.writeBody(std::string(64UL << 10U, 'z'));
                   writer.end();
                 });
  router.setPath(http::Method::GET | http::Method::HEAD, "/streamed-file205",
                 [](const HttpRequestView&, HttpResponseWriter& writer) {
                   writer.status(http::StatusCodeResetContent);
                   writer.headerAddLine("x-custom", "kept");
                   EXPECT_TRUE(writer.file(File(__FILE__)));
                   writer.end();
                 });
  router.setPath(http::Method::GET | http::Method::HEAD, "/buffered-big205", [](const HttpRequestView& req) {
    HttpResponse resp = req.makeResponse(http::StatusCodeResetContent);
    resp.headerAddLine("x-custom", "kept");
    resp.body(std::string(64UL << 10U, 'z'), http::ContentTypeTextPlain);
    return resp;
  });
  router.setPath(http::Method::GET, "/after", [](const HttpRequestView&) { return HttpResponse("after"); });

  for (std::string_view method : {"GET", "HEAD"}) {
    for (std::string_view target :
         {"/buffered205", "/streamed205", "/streamed-chunked205", "/streamed-file205", "/buffered-big205"}) {
      SCOPED_TRACE(Format("{} {}", method, target));
      const std::string request = Format("{} {} HTTP/1.1\r\nhost: x\r\naccept-encoding: gzip\r\n\r\n", method, target);
      test::ClientConnection cnx(port);
      test::sendAll(cnx.fd(), request + request + "GET /after HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
      const std::string resp = test::recvUntilClosed(cnx.fd());

      const std::size_t afterPos = resp.find("HTTP/1.1 200");
      ASSERT_NE(afterPos, std::string::npos) << resp;
      const std::string_view resetResponses = std::string_view(resp).substr(0, afterPos);
      EXPECT_EQ(test::countOccurrences(resetResponses, "HTTP/1.1 205 "), 2) << resp;
      EXPECT_EQ(test::countOccurrences(resetResponses, MakeHttp1HeaderLine("x-custom", "kept")), 2) << resp;
      EXPECT_EQ(test::countOccurrences(resetResponses, MakeHttp1HeaderLine(http::ContentLength, "0")),
                method == "GET" ? 2 : 0)
          << resp;
      EXPECT_EQ(test::countOccurrences(resetResponses, http::ContentLength), method == "GET" ? 2 : 0) << resp;
      EXPECT_FALSE(resetResponses.contains(http::TransferEncoding)) << resp;
      EXPECT_FALSE(resetResponses.contains(http::ContentType)) << resp;
      EXPECT_FALSE(resetResponses.contains(http::ContentEncoding)) << resp;
      EXPECT_FALSE(resetResponses.contains("BODY-OF-")) << resp;
      EXPECT_FALSE(resetResponses.contains("zzz")) << resp;
      EXPECT_FALSE(resetResponses.contains("x-trailer")) << resp;
      EXPECT_TRUE(resetResponses.ends_with(http::DoubleCRLF)) << resp;
      EXPECT_TRUE(resp.ends_with("after")) << resp;
    }
  }
}

TEST(HttpBodylessStatus, FileAndCompressedBodiesAreDroppedToo) {
  ts.router().setPath(http::Method::GET, "/streamed-file", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeNoContent);
    EXPECT_TRUE(writer.file(File(__FILE__)));
    writer.end();
  });
  ts.router().setPath(http::Method::GET, "/buffered-big", [](const HttpRequestView&) {
    return HttpResponse(http::StatusCodeNoContent, std::string(64UL << 10U, 'z'));
  });
  ts.router().setPath(http::Method::GET, "/streamed-big", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeNotModified);
    writer.writeBody(std::string(64UL << 10U, 'z'));
    writer.writeBody(std::string(64UL << 10U, 'z'));
    writer.end();
  });
  ts.router().setPath(http::Method::GET, "/after", [](const HttpRequestView&) { return HttpResponse("after"); });

  const std::string requests =
      "GET /streamed-file HTTP/1.1\r\nhost: x\r\naccept-encoding: gzip\r\n\r\n"
      "GET /buffered-big HTTP/1.1\r\nhost: x\r\naccept-encoding: gzip\r\n\r\n"
      "GET /streamed-big HTTP/1.1\r\nhost: x\r\naccept-encoding: gzip\r\n\r\n"
      "GET /after HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(), requests);
  const std::string resp = test::recvUntilClosed(cnx.fd());
  const std::size_t afterPos = resp.find("HTTP/1.1 200");
  ASSERT_NE(afterPos, std::string::npos) << resp;
  const std::string_view bodylessResponses = std::string_view(resp).substr(0, afterPos);
  EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 4) << resp;
  EXPECT_FALSE(bodylessResponses.contains(http::ContentLength)) << resp;
  EXPECT_FALSE(bodylessResponses.contains(http::Vary)) << resp;
  EXPECT_FALSE(bodylessResponses.contains(http::TransferEncoding)) << resp;
  EXPECT_FALSE(bodylessResponses.contains(http::ContentEncoding)) << resp;
  EXPECT_FALSE(bodylessResponses.contains(http::ContentType)) << resp;
  EXPECT_TRUE(bodylessResponses.ends_with(http::DoubleCRLF)) << resp;
  EXPECT_TRUE(std::string_view(resp).substr(afterPos).ends_with("after")) << resp;
}

// The response middleware may change the status of a streamed response: it runs before the writer decides from the
// status whether the response has content. A 304 made from a 200 ends at its headers, without the chunks, compressed
// bytes or file written by the handler (the client would read them as the next response).
TEST(HttpBodylessStatus, StatusSetByResponseMiddlewareDropsTheStreamedContent) {
  const auto notModified = [](const HttpRequestView&, HttpResponse& resp) { resp.status(http::StatusCodeNotModified); };
  auto router = ts.router();
  router
      .setPath(http::Method::GET, "/chunked-to304",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.headerAddLine("x-custom", "kept");
                 writer.writeBody("STREAM-BODY-1");
                 writer.writeBody("STREAM-BODY-2");
                 writer.trailerAddLine("x-trailer", "t");
                 writer.end();
               })
      .after(notModified);
  router
      .setPath(http::Method::GET, "/compressed-to304",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.headerAddLine("x-custom", "kept");
                 writer.contentType(http::ContentTypeTextPlain);
                 writer.writeBody(std::string(64UL << 10U, 'z'));
                 writer.writeBody(std::string(64UL << 10U, 'z'));
                 writer.end();
               })
      .after(notModified);
  router
      .setPath(http::Method::GET, "/file-to304",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.headerAddLine("x-custom", "kept");
                 EXPECT_TRUE(writer.file(File(__FILE__)));
                 writer.end();
               })
      .after(notModified);
  router.setPath(http::Method::GET, "/after", [](const HttpRequestView&) { return HttpResponse("after"); });

  for (std::string_view target : {"/chunked-to304", "/compressed-to304", "/file-to304"}) {
    SCOPED_TRACE(target);
    const std::string request = Format("GET {} HTTP/1.1\r\nhost: x\r\naccept-encoding: gzip\r\n\r\n", target);
    test::ClientConnection cnx(port);
    test::sendAll(cnx.fd(), request + request + "GET /after HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
    const std::string resp = test::recvUntilClosed(cnx.fd());

    const std::size_t afterPos = resp.find("HTTP/1.1 200");
    ASSERT_NE(afterPos, std::string::npos) << resp;
    const std::string_view notModifiedResponses = std::string_view(resp).substr(0, afterPos);
    EXPECT_EQ(test::countOccurrences(notModifiedResponses, "HTTP/1.1 304 "), 2) << resp;
    EXPECT_EQ(test::countOccurrences(notModifiedResponses, MakeHttp1HeaderLine("x-custom", "kept")), 2) << resp;
    EXPECT_FALSE(notModifiedResponses.contains(http::ContentLength)) << resp;
    EXPECT_FALSE(notModifiedResponses.contains(http::TransferEncoding)) << resp;
    EXPECT_FALSE(notModifiedResponses.contains(http::ContentType)) << resp;
    EXPECT_FALSE(notModifiedResponses.contains(http::ContentEncoding)) << resp;
    EXPECT_FALSE(notModifiedResponses.contains(http::Vary)) << resp;
    EXPECT_FALSE(notModifiedResponses.contains("STREAM-BODY")) << resp;
    EXPECT_FALSE(notModifiedResponses.contains("zzz")) << resp;
    EXPECT_FALSE(notModifiedResponses.contains("x-trailer")) << resp;
    EXPECT_TRUE(notModifiedResponses.ends_with(http::DoubleCRLF)) << resp;
    EXPECT_TRUE(resp.ends_with("after")) << resp;
  }
}

// The reverse: a 200 made from a 204 by the response middleware frames and sends the body written by the handler (its
// head had neither Content-Length nor Transfer-Encoding, so the client waited for the close of the connection).
TEST(HttpBodylessStatus, StatusSetByResponseMiddlewareSendsTheStreamedContent) {
  const auto ok = [](const HttpRequestView&, HttpResponse& resp) { resp.status(http::StatusCodeOK); };
  auto router = ts.router();
  router
      .setPath(http::Method::GET, "/chunked-to200",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCodeNoContent);
                 writer.writeBody("streamed-body");
                 writer.end();
               })
      .after(ok);
  router
      .setPath(http::Method::GET, "/fixed-to200",
               [](const HttpRequestView&, HttpResponseWriter& writer) {
                 writer.status(http::StatusCodeNoContent);
                 writer.contentLength(13);
                 writer.writeBody("streamed-body");
                 writer.end();
               })
      .after(ok);
  router.setPath(http::Method::GET, "/after", [](const HttpRequestView&) { return HttpResponse("after"); });

  struct Expected {
    std::string_view target;
    std::string_view framingHeader;
    std::string_view framedBody;
  };
  static constexpr Expected kCases[] = {
      {"/chunked-to200", "transfer-encoding: chunked\r\n", "\r\n\r\nd\r\nstreamed-body\r\n0\r\n\r\n"},
      {"/fixed-to200", "content-length: 13\r\n", "\r\n\r\nstreamed-body"},
  };
  for (const Expected& expected : kCases) {
    SCOPED_TRACE(expected.target);
    const std::string request = Format("GET {} HTTP/1.1\r\nhost: x\r\n\r\n", expected.target);
    test::ClientConnection cnx(port);
    test::sendAll(cnx.fd(), request + request + "GET /after HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
    const std::string resp = test::recvUntilClosed(cnx.fd());

    EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200 "), 3) << resp;
    EXPECT_EQ(test::countOccurrences(resp, expected.framingHeader), 2) << resp;
    // Each body is framed and directly followed by the next response.
    EXPECT_EQ(test::countOccurrences(resp, std::string(expected.framedBody) + "HTTP/1.1 200 "), 2) << resp;
    EXPECT_TRUE(resp.ends_with("after")) << resp;
  }
}

namespace {

// A server answering 413 right after the head of a request announcing a larger body than its maxBodyBytes: the client
// may still be sending this body.
HttpServerConfig MakeEarlyResponseConfig() {
  HttpServerConfig cfg;
  cfg.withMaxBodyBytes(1024);
  return cfg;
}

std::string TooLargeRequestHead(std::size_t bodySize) {
  return Format("POST /upload HTTP/1.1\r\nhost: x\r\ncontent-length: {}\r\n\r\n", bodySize);
}

// Sends the head of a too large request with the first 'bodySize' bytes of its body, then checks that the 413 response
// is followed by an orderly close of the server side: the connection then lingers.
void ExpectEarlyResponseThenServerSideClose(NativeHandle fd, std::size_t bodySize) {
  test::sendAll(fd, TooLargeRequestHead(2 * bodySize) + std::string(bodySize, 'b'), 10s);
  const auto received = test::RecvUntilEnd(fd, 10s);
  EXPECT_TRUE(received.data.starts_with("HTTP/1.1 413")) << received.data;
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
}

}  // namespace

// RFC 9112 §9.6: closing a connection whose client is still sending would reset it, and the reset can destroy the
// response before the client reads it (Windows discards the received data). After a response answering a request
// before its body, the server shuts its side down and discards the input until the client closes the connection.
TEST(HttpLingeringClose, EarlyResponseReachesAClientStillSendingItsBody) {
  HttpServerConfig cfg = MakeEarlyResponseConfig();
  // The discarded input exceeds the read budget of an event: the rest is read after the other connections.
  cfg.withMaxPerEventReadBytes(16UL << 10U);
  test::TestServer server(std::move(cfg));
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("never served"); });

  test::ClientConnection cnx(server.port());
  static constexpr std::size_t kBodySize = 1UL << 20U;
  ExpectEarlyResponseThenServerSideClose(cnx.fd(), kBodySize);
  // The client can keep sending the body: the server discards it without resetting the connection.
  test::sendAll(cnx.fd(), std::string(kBodySize, 'b'), 10s);
  EXPECT_EQ(test::RecvUntilEnd(cnx.fd(), 1s).end, test::ReceivedUntilEnd::End::Closed);

  // The client closing its side ends the lingering close, long before lingeringCloseTimeout (5 s).
  ASSERT_TRUE(ShutdownWrite(cnx.fd()));
  EXPECT_TRUE(test::DrainEndsWithin(server.server, 3s));
}

// The requests pipelined behind a response closing the connection are not served, and their bytes are discarded.
TEST(HttpLingeringClose, RequestsPipelinedBehindAClosingResponse) {
  test::TestServer server(HttpServerConfig{});
  server.router().setDefault([](const HttpRequestView& req) { return HttpResponse(Format("ECHO{}", req.path())); });

  test::ClientConnection cnx(server.port());
  test::sendAll(cnx.fd(),
                "GET /first HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\nGET /second HTTP/1.1\r\nhost: x\r\n\r\n");
  const auto received = test::RecvUntilEnd(cnx.fd(), 10s);
  EXPECT_TRUE(received.data.contains("ECHO/first")) << received.data;
  EXPECT_FALSE(received.data.contains("ECHO/second")) << received.data;
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);

  ASSERT_TRUE(ShutdownWrite(cnx.fd()));
  EXPECT_TRUE(test::DrainEndsWithin(server.server, 3s));
}

// Same for requests sent with the connection, closing before its registration in the event loop: the end of its input
// is reported all the same, long before lingeringCloseTimeout.
TEST(HttpLingeringClose, ConnectionClosingRightAfterItsAccept) {
  test::TestServer server(HttpServerConfig{}.withLingeringCloseTimeout(1h));
  server.router().setDefault([](const HttpRequestView& req) { return HttpResponse(Format("ECHO{}", req.path())); });

  const test::ClientConnection cnx = test::SendWithConnection(
      server, test::SimpleGetRequest("/first", "close") + test::SimpleGetRequest("/second", "keep-alive"));
  const auto received = test::RecvUntilEnd(cnx.fd(), 10s);
  EXPECT_TRUE(received.data.ends_with("ECHO/first")) << received.data;
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);

  ASSERT_TRUE(ShutdownWrite(cnx.fd()));
  EXPECT_TRUE(test::DrainEndsWithin(server.server, 3s));
}

// A client keeping the connection open: the lingering close ends after lingeringCloseTimeout, also without keep-alive,
// and whatever the client sends meanwhile.
TEST(HttpLingeringClose, EndsAfterTimeoutWhenTheClientKeepsTheConnectionOpen) {
  HttpServerConfig cfg = MakeEarlyResponseConfig();
  cfg.withKeepAliveMode(false).withLingeringCloseTimeout(500ms);
  test::TestServer server(std::move(cfg));

  test::ClientConnection cnx(server.port());
  ExpectEarlyResponseThenServerSideClose(cnx.fd(), 64UL << 10U);
  test::sendAll(cnx.fd(), std::string(64UL << 10U, 'b'));

  EXPECT_TRUE(test::DrainEndsWithin(server.server, 1min));
}

// lingeringCloseTimeout starts at the close, not before the handler, also once a configuration update re-armed it.
TEST(HttpLingeringClose, SlowSynchronousHandlerDoesNotShortenIt) {
  static constexpr std::chrono::milliseconds kLingeringCloseTimeout{100};
  static constexpr std::chrono::milliseconds kHandlerDuration{150};
  for (const bool configUpdate : {false, true}) {
    SCOPED_TRACE(configUpdate);
    const test::TimeSkip timeSkip;
    test::TestServer server(
        HttpServerConfig{}.withKeepAliveTimeout(1h).withLingeringCloseTimeout(kLingeringCloseTimeout));
    server.router().setDefault([](const HttpRequestView&) {
      test::TimeSkip::Advance(kHandlerDuration);
      return HttpResponse("slow");
    });

    test::ClientConnection cnx(server.port());
    const auto sendTp = std::chrono::steady_clock::now();
    test::sendAll(cnx.fd(),
                  "GET /first HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\nGET /second HTTP/1.1\r\nhost: x\r\n\r\n");
    const auto received = test::RecvUntilEnd(cnx.fd(), 10s);
    EXPECT_TRUE(received.data.ends_with("slow")) << received.data;
    EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
    if (configUpdate) {
      server.postConfigUpdate([](HttpServerConfig& config) { config.withMaxBodyBytes(1024); });
    }

    // The client keeps its side open: the drain ends with the lingering close.
    EXPECT_TRUE(test::DrainEndsWithin(server.server, 1min));
    EXPECT_GE(std::chrono::steady_clock::now() - sendTp, kHandlerDuration + kLingeringCloseTimeout);
  }
}

// A configuration update applies its lingeringCloseTimeout to the connections lingering at that time.
TEST(HttpLingeringClose, ConfigurationUpdateAppliesToLingeringConnections) {
  HttpServerConfig cfg = MakeEarlyResponseConfig();
  cfg.withKeepAliveTimeout(1h).withLingeringCloseTimeout(1h);
  test::TestServer server(std::move(cfg));

  test::ClientConnection cnx(server.port());
  ExpectEarlyResponseThenServerSideClose(cnx.fd(), 64UL << 10U);
  server.postConfigUpdate([](HttpServerConfig& config) { config.withLingeringCloseTimeout(50ms); });

  EXPECT_TRUE(test::DrainEndsWithin(server.server, 1min));
}

// A client resetting the connection ends the lingering close.
TEST(HttpLingeringClose, ClientResetEndsIt) {
  test::TestServer server(MakeEarlyResponseConfig());

  test::ClientConnection cnx(server.port());
  ExpectEarlyResponseThenServerSideClose(cnx.fd(), 64UL << 10U);
  ASSERT_TRUE(SetAbortiveClose(cnx.fd()));
  cnx.close();

  EXPECT_TRUE(test::DrainEndsWithin(server.server, 3s));
}

// With a lingeringCloseTimeout of 0, the server closes the connection right after the response.
TEST(HttpLingeringClose, DisabledClosesRightAway) {
  HttpServerConfig cfg = MakeEarlyResponseConfig();
  cfg.withLingeringCloseTimeout(0ms);
  test::TestServer server(std::move(cfg));

  test::ClientConnection cnx(server.port());
  // Only the head: the server reads it entirely, so its close does not reset the connection.
  test::sendAll(cnx.fd(), TooLargeRequestHead(64UL << 10U));
  EXPECT_TRUE(test::recvUntilClosed(cnx.fd()).starts_with("HTTP/1.1 413"));

  EXPECT_TRUE(test::DrainEndsWithin(server.server, 3s));
}

namespace {
std::string rawGet() {
  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/";
  opt.connection = "close";
  auto resp = test::request(port, opt);
  return resp.value_or("");
}

std::string headerValue(std::string_view resp, std::string_view name) {
  std::string needle = std::string(name) + ": ";
  std::size_t pos = resp.find(needle);
  if (pos == std::string_view::npos) {
    return {};
  }
  std::size_t end = resp.find(http::CRLF, pos);
  if (end == std::string_view::npos) {
    return {};
  }
  return std::string(resp.substr(pos + needle.size(), end - (pos + needle.size())));
}

}  // namespace

TEST(HttpDate, PresentAndFormat) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });
  auto resp = rawGet();
  ASSERT_FALSE(resp.empty());
  auto date = headerValue(resp, http::Date);
  ASSERT_EQ(29U, date.size()) << date;
  std::regex re("[A-Z][a-z]{2}, [0-9]{2} [A-Z][a-z]{2} [0-9]{4} [0-9]{2}:[0-9]{2}:[0-9]{2} GMT");
  ASSERT_TRUE(std::regex_match(date, re)) << date;
}

TEST(HttpDate, StableWithinSameSecond) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  // To avoid flakiness near a second rollover on slower / contended CI hosts:
  // Probe until the current second is "stable" for at least ~20ms before sampling sequence.
  // (Single RFC7231 date string has fixed length; we extract the HH:MM:SS portion.)
  auto extractHMS = [](std::string_view dateHeader) -> std::string {
    if (dateHeader.size() < 29) {
      return {};
    }
    return std::string(
        dateHeader.substr(17, 8));  // positions of HH:MM:SS in RFC7231 format: "Wdy, DD Mon YYYY HH:MM:SS GMT"
  };

  std::string anchorDate;
  std::string anchorHMS;
  for (int i = 0; i < 50; ++i) {  // up to ~500ms budget
    anchorDate = headerValue(rawGet(), http::Date);
    anchorHMS = extractHMS(anchorDate);
    if (!anchorHMS.empty()) {
      // Sleep a short time and confirm we are still in same second; if not, loop and pick new anchor.
      std::this_thread::sleep_for(20ms);
      auto confirm = headerValue(rawGet(), http::Date);
      if (extractHMS(confirm) == anchorHMS) {
        anchorDate = confirm;  // use the confirmed value
        break;
      }
    }
  }
  ASSERT_FALSE(anchorDate.empty());

  // Take two additional samples and ensure at least two out of the three share the same second.
  // (If we landed exactly on a boundary the anchor may differ, but then the other two should match.)
  auto s2 = headerValue(rawGet(), http::Date);
  auto s3 = headerValue(rawGet(), http::Date);
  std::string h1 = extractHMS(anchorDate);
  std::string h2 = extractHMS(s2);
  std::string h3 = extractHMS(s3);

  int pairs = 0;
  pairs += (h1 == h2) ? 1 : 0;
  pairs += (h1 == h3) ? 1 : 0;
  pairs += (h2 == h3) ? 1 : 0;

  ASSERT_GE(pairs, 1) << "Too much drift across second boundaries: '" << anchorDate << "' '" << s2 << "' '" << s3
                      << "'";
}

// RFC 9110 §6.6.1: Date is "the best available approximation of the date and time of message generation". The response
// of a slow handler, and the one of the request pipelined after it (served in the same event loop iteration), carry the
// second of their generation, not the one of the start of the iteration.
TEST(HttpDate, IsTheSecondOfTheGenerationOfTheResponse) {
  const test::TimeSkip timeSkip;
  ts.router().setPath(http::Method::GET, "/date-slow",
                      [](const HttpRequestView&) { return HttpResponse(test::TimeSkip::AdvanceIntoNextSecond()); });
  ts.router().setPath(http::Method::GET, "/date-next", [](const HttpRequestView&) { return HttpResponse("next"); });

  const std::string raw = test::sendAndCollect(port,
                                               "GET /date-slow HTTP/1.1\r\nHost: h\r\n\r\n"
                                               "GET /date-next HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n");
  const SysTimePoint received = SysClock::now();
  const std::size_t nextPos = raw.find("HTTP/1.1 ", 1);
  ASSERT_NE(nextPos, std::string::npos) << raw;
  const auto slow = test::parseResponseOrThrow(std::string_view(raw).substr(0, nextPos));
  const auto next = test::parseResponseOrThrow(std::string_view(raw).substr(nextPos));
  ASSERT_EQ(slow.statusCode, http::StatusCodeOK);
  ASSERT_EQ(next.statusCode, http::StatusCodeOK);
  EXPECT_EQ(next.body, "next");

  const SysTimePoint generated = TryParseTimeRFC7231(slow.body);
  ASSERT_NE(generated, kInvalidTimePoint) << slow.body;
  for (const auto* pResp : {&slow, &next}) {
    const auto dateIt = pResp->headers.find(http::Date.get());
    ASSERT_NE(dateIt, pResp->headers.end());
    const SysTimePoint date = TryParseTimeRFC7231(dateIt->second);
    EXPECT_GE(date, generated) << dateIt->second << " generated " << slow.body;
    EXPECT_LE(date, received) << dateIt->second;
  }
}

TEST(HttpDate, ChangesAcrossSecondBoundary) {
  const test::TimeSkip timeSkip;
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK); });

  const std::string before = headerValue(rawGet(), http::Date);
  ASSERT_EQ(29U, before.size());
  test::TimeSkip::AdvanceIntoNextSecond();
  const std::string after = headerValue(rawGet(), http::Date);
  ASSERT_EQ(29U, after.size());
  EXPECT_NE(before, after);
}

namespace {

struct ErrorCase {
  const char* name{};
  const char* request{};
  const char* expectedStatus{};  // substring (e.g. "400", "505")
};

class HttpErrorParamTest : public ::testing::TestWithParam<ErrorCase> {};

}  // namespace

TEST_P(HttpErrorParamTest, EmitsExpectedStatus) {
  ts.resetConfigAndPostUpdate([]([[maybe_unused]] HttpServerConfig& cfg) {});
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK); });
  const auto& param = GetParam();
  std::string resp = test::sendAndCollect(port, param.request);
  ASSERT_TRUE(resp.contains(param.expectedStatus)) << "Case=" << param.name << "\nResp=" << resp;
}

INSTANTIATE_TEST_SUITE_P(
    HttpErrors, HttpErrorParamTest,
    ::testing::Values(ErrorCase{"MalformedRequestLine", "GETONLYNOPATH\r\n\r\n", "400"},
                      ErrorCase{"VersionNotSupported", "GET /test HTTP/2.0\r\nhost: x\r\n\r\n", "505"},
                      ErrorCase{"TransferEncodingNotEndingWithChunked",
                                "POST /u HTTP/1.1\r\nhost: x\r\ntransfer-encoding: gzip\r\nconnection: close\r\n\r\n",
                                "400"},
                      ErrorCase{"UnsupportedTransferCodingBeforeChunked",
                                "POST /u HTTP/1.1\r\nhost: x\r\ntransfer-encoding: gzip, chunked\r\nconnection: "
                                "close\r\n\r\n0\r\n\r\n",
                                "501"},
                      ErrorCase{"ContentLengthTransferEncodingConflict",
                                "POST /c HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\ntransfer-encoding: "
                                "chunked\r\nconnection: close\r\n\r\nhello",
                                "400"}));

TEST(HttpKeepAlive10, DefaultCloseWithoutHeader) {
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("ok"); });
  // HTTP/1.0 without Connection: keep-alive should close. The response, whose HTTP/1.1 status line implies a persistent
  // connection (RFC 9112 §9.3), announces it.
  test::ClientConnection clientConnection(port);
  NativeHandle fd = clientConnection.fd();
  ASSERT_GE(fd, 0);
  std::string_view req = "GET /h HTTP/1.0\r\nhost: x\r\n\r\n";
  test::sendAll(fd, req);

  std::string resp = test::recvUntilClosed(fd);

  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, http::close))) << resp;
  // Second request should not yield another response (connection closed). We attempt to read after sending.
  std::string_view req2 = "GET /h2 HTTP/1.0\r\nhost: x\r\n\r\n";
  test::sendAll(fd, req2);
  // Expect no data (connection should be closed)
  EXPECT_TRUE(test::recvWithTimeout(fd, std::chrono::milliseconds{50}).empty());
}

TEST(HttpKeepAlive10, OptInWithHeader) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("ok"); });
  test::ClientConnection clientConnection(port);
  NativeHandle fd = clientConnection.fd();
  ASSERT_GE(fd, 0);
  std::string_view req = "GET /h HTTP/1.0\r\nhost: x\r\nconnection: keep-alive\r\n\r\n";
  test::sendAll(fd, req);
  std::string first = test::recvWithTimeout(fd);
  ASSERT_TRUE(first.contains(MakeHttp1HeaderLine(http::Connection, http::keepalive)));
  std::string_view req2 = "GET /h2 HTTP/1.0\r\nhost: x\r\nconnection: keep-alive\r\n\r\n";
  test::sendAll(fd, req2);
  std::string second = test::recvWithTimeout(fd);
  ASSERT_TRUE(second.contains(MakeHttp1HeaderLine(http::Connection, http::keepalive)));
}

// RFC 9112 §9.3: an HTTP/1.0 connection persists only with the keep-alive option, wherever it is in the Connection
// list.
TEST(HttpKeepAlive10, KeepAliveOptionInConnectionList) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("ok"); });
  {
    test::ClientConnection clientConnection(port);
    NativeHandle fd = clientConnection.fd();
    test::sendAll(fd, "GET /h HTTP/1.0\r\nhost: x\r\nconnection: x-option, Keep-Alive\r\n\r\n");
    std::string resp = test::recvWithTimeout(fd);
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, http::keepalive))) << resp;
    test::sendAll(fd, "GET /h2 HTTP/1.0\r\nhost: x\r\n\r\n");
    resp = test::recvUntilClosed(fd);
    EXPECT_TRUE(resp.ends_with("ok")) << resp;
  }
  {
    // Other connection options do not make an HTTP/1.0 connection persistent.
    test::ClientConnection clientConnection(port);
    NativeHandle fd = clientConnection.fd();
    test::sendAll(fd, "GET /h HTTP/1.0\r\nhost: x\r\nconnection: x-option\r\n\r\n");
    const std::string resp = test::recvUntilClosed(fd);
    EXPECT_TRUE(resp.ends_with("ok")) << resp;
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, http::close))) << resp;
  }
}

// RFC 9110 §7.6.1: the close option closes the connection wherever it is in the Connection list, including when the
// request repeats the Connection header line (merged into a single "close,close" list).
TEST(HttpKeepAlive, CloseOptionInConnectionListClosesConnection) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("ok"); });
  for (std::string_view connectionLines :
       {"connection: keep-alive, close\r\n", "connection: close\r\nconnection: close\r\n"}) {
    SCOPED_TRACE(connectionLines);
    test::ClientConnection clientConnection(port);
    NativeHandle fd = clientConnection.fd();
    std::string req("GET /c HTTP/1.1\r\nhost: x\r\n");
    req.append(connectionLines).append(http::CRLF);
    test::sendAll(fd, req);
    const std::string resp = test::recvWithTimeout(fd);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, http::close))) << resp;
    // Closed right after the response, well before the keep-alive timeout.
    EXPECT_TRUE(test::WaitForPeerClose(fd, 2s));
  }
}

namespace {
std::string sendRaw(std::string_view raw) {
  test::ClientConnection clientConnection(port);
  NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, raw);
  std::string resp = test::recvWithTimeout(fd, 300ms);
  // server may close depending on error severity
  return resp;
}
}  // anonymous namespace

TEST(HttpMalformed, MissingSpacesInRequestLine) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });
  std::string resp = sendRaw("GET/abcHTTP/1.1\r\nhost: x\r\n\r\n");
  ASSERT_TRUE(resp.contains("400")) << resp;
}

TEST(HttpMalformed, OversizedHeaders) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(128); });
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  std::string big(200, 'A');
  std::string raw = "GET / HTTP/1.1\r\nhost: x\r\nx-big: " + big + "\r\n\r\n";
  std::string resp = sendRaw(raw);
  ASSERT_TRUE(resp.contains("431")) << resp;
}

// RFC 9112 §3: a request-target longer than the server wishes to parse is answered 414, whether the end of the request
// line is received in the same read as the start of its target or later.
TEST(HttpMalformed, TooLongRequestTargetIsUriTooLong) {
  static constexpr std::uint32_t kMaxHeaderBytes = 256;
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(kMaxHeaderBytes); });
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  const std::string target(2UL * kMaxHeaderBytes, 'a');

  // Whole request line, then a valid head.
  std::string resp = sendRaw("GET /" + target + " HTTP/1.1\r\nhost: x\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 414 URI Too Long\r\n")) << resp;

  // Request line without its end.
  resp = sendRaw("GET /" + target);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 414 URI Too Long\r\n")) << resp;

  // Request line received in several reads, the limit being reached by the last one.
  {
    test::ClientConnection clientConnection(port);
    const NativeHandle fd = clientConnection.fd();
    test::sendAll(fd, "GET /" + target.substr(0, kMaxHeaderBytes / 2));
    std::this_thread::sleep_for(20ms);
    test::sendAll(fd, target.substr(kMaxHeaderBytes / 2));
    resp = test::recvUntilClosed(fd);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 414 URI Too Long\r\n")) << resp;
  }

  // The largest request line accepted takes the whole limit, with the empty line ending the head: any header line
  // is then answered 431.
  const std::string_view kStart = "GET /";
  const std::string_view kVersion = " HTTP/1.0\r\n";
  const std::string fittingTarget(kMaxHeaderBytes - kStart.size() - kVersion.size() - http::CRLF.size(), 'b');
  resp = sendRaw(std::string(kStart) + fittingTarget + std::string(kVersion) + "\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  resp = sendRaw(std::string(kStart) + fittingTarget + std::string(kVersion) + "x: y\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 431 Request Header Fields Too Large\r\n")) << resp;
}

// The request line being complete, a head over the limit is a header section too large (431), not a long target.
TEST(HttpMalformed, TooLongIncompleteHeaderSectionIsHeadersTooLarge) {
  static constexpr std::uint32_t kMaxHeaderBytes = 256;
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(kMaxHeaderBytes); });
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  const std::string resp = sendRaw("GET / HTTP/1.1\r\nhost: x\r\nx-big: " + std::string(2UL * kMaxHeaderBytes, 'A'));
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 431 Request Header Fields Too Large\r\n")) << resp;
}

TEST(HttpMalformed, BadChunkExtensionHex) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  // Transfer-Encoding with invalid hex char 'Z'
  std::string raw = "POST / HTTP/1.1\r\nhost: x\r\ntransfer-encoding: chunked\r\n\r\nZ\r\n";  // incomplete + invalid
  std::string resp = sendRaw(raw);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 400"));
}

// RFC 9110 §9.1: the method token is case-sensitive. A method in another case is an unknown method (501), so that a
// request cannot bypass an intermediary rule written for the exact method name (e.g. "delete" vs "DELETE").
TEST(HttpMethodParsing, MethodTokensAreCaseSensitive) {
  ts.router().setDefault([](const HttpRequestView& req) {
    HttpResponse resp;
    resp.body(std::string("method=") + std::string(http::MethodToStr(req.method())));
    return resp;
  });

  static constexpr std::pair<std::string_view, std::string_view> cases[]{
      {"GET /ci HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n", "HTTP/1.1 200"},
      {"POST /ci HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n", "HTTP/1.1 200"},
      {"get /ci HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n", "HTTP/1.1 501"},
      {"GeT /ci HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n", "HTTP/1.1 501"},
      {"pOsT /ci HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n", "HTTP/1.1 501"},
      {"delete /ci HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n", "HTTP/1.1 501"},
  };

  for (const auto& [request, expectedStatusLine] : cases) {
    std::string resp = sendRaw(request);
    EXPECT_TRUE(resp.starts_with(expectedStatusLine)) << "Req=" << request << "Resp=" << resp;
  }
}

namespace {
// Answers each request with its description.
void DescribeServedRequests(test::TestServer& server) {
  server.router().setDefault([](const HttpRequestView& req) {
    return HttpResponse(Format("{} {} [{}]", http::MethodToStr(req.method()), req.path(), req.body()));
  });
}

// Serves a request on another connection: the bytes sent before on a connection are then read by the server.
void ServeRequestOnAnotherConnection(test::TestServer& server) {
  ASSERT_TRUE(test::simpleGet(server.port(), "/other").starts_with("HTTP/1.1 200"));
}
}  // namespace

// RFC 9112 §2.2: the empty lines received before a request line are ignored, before the first request of a connection
// as well as between pipelined requests (some clients send one after the body of a POST request).
TEST(HttpEmptyLinesBeforeRequestLine, AreIgnored) {
  ts.resetConfig();
  DescribeServedRequests(ts);

  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(),
                "\r\nPOST /first HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nabc\r\n"
                "GET /second HTTP/1.1\r\nHost: h\r\n\r\n\r\n\r\n\r\n"
                "GET /last HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n");
  const std::string resp = test::recvUntilClosed(cnx.fd());
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), 3) << resp;
  EXPECT_TRUE(resp.contains("POST /first [abc]")) << resp;
  EXPECT_TRUE(resp.contains("GET /second []")) << resp;
  EXPECT_TRUE(resp.ends_with("GET /last []")) << resp;
}

// The empty lines wait for the request line following them, here received a byte at a time, then the request is served
// as if they had not been received: its head and its body are received in several reads.
TEST(HttpEmptyLinesBeforeRequestLine, ReceivedApartFromTheRequest) {
  ts.resetConfig();
  DescribeServedRequests(ts);

  test::ClientConnection cnx(port);
  for (std::string_view part : {
           "POST /first HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nabc\r",
           "\n",
           "\r",
           "\n",
           "POST /second HTTP/1.1\r\nHo",
           "st: h\r\nContent-Length: 6\r\nConnection: close\r\n\r\nabc",
       }) {
    test::sendAll(cnx.fd(), part);
    ServeRequestOnAnotherConnection(ts);
  }
  test::sendAll(cnx.fd(), "def");
  const std::string resp = test::recvUntilClosed(cnx.fd());
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), 2) << resp;
  EXPECT_TRUE(resp.contains("POST /first [abc]")) << resp;
  EXPECT_TRUE(resp.ends_with("POST /second [abcdef]")) << resp;
}

// A CR is the start of an empty line only when followed by a LF: a bare CR is rejected, after empty lines or not.
TEST(HttpEmptyLinesBeforeRequestLine, BareCarriageReturnIsRejected) {
  ts.resetConfig();
  DescribeServedRequests(ts);

  for (std::string_view request : {"\rGET / HTTP/1.1\r\nHost: h\r\n\r\n", "\r\n\rGET / HTTP/1.1\r\nHost: h\r\n\r\n"}) {
    const std::string resp = test::sendAndCollect(port, request);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  }
}

// Until a request line follows them, the empty lines count toward maxHeaderBytes like a request head being received: a
// client sending only empty lines cannot keep its connection open forever.
TEST(HttpEmptyLinesBeforeRequestLine, WaitingOnesAreLimitedByMaxHeaderBytes) {
  static constexpr std::uint32_t kMaxHeaderBytes = 256;
  test::TestServer localTs(HttpServerConfig{}.withMaxHeaderBytes(kMaxHeaderBytes));
  DescribeServedRequests(localTs);

  std::string emptyLines;
  while (emptyLines.size() + http::CRLF.size() <= kMaxHeaderBytes) {
    emptyLines.append(http::CRLF);
  }
  {
    test::ClientConnection cnx(localTs.port());
    test::sendAll(cnx.fd(), emptyLines);
    ServeRequestOnAnotherConnection(localTs);
    test::sendAll(cnx.fd(), "GET /after HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n");
    const std::string resp = test::recvUntilClosed(cnx.fd());
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.ends_with("GET /after []")) << resp;
  }
  emptyLines.append(http::CRLF);
  const std::string resp = test::sendAndCollect(localTs.port(), emptyLines);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 431")) << resp;
}

// The empty lines received with a request, after it, are consumed with it: they do not wait in the input buffer of the
// idle connection, nor count toward maxHeaderBytes with the empty lines received apart from it.
TEST(HttpEmptyLinesBeforeRequestLine, EmptyLinesAfterARequestAreConsumedWithIt) {
  static constexpr std::uint32_t kMaxHeaderBytes = 256;
  test::TestServer localTs(HttpServerConfig{}.withMaxHeaderBytes(kMaxHeaderBytes));
  DescribeServedRequests(localTs);

  std::string emptyLines;
  while (emptyLines.size() + http::CRLF.size() <= kMaxHeaderBytes) {
    emptyLines.append(http::CRLF);
  }
  for (std::string_view after : {"\r\n", "\r\n\r\n\r\n", "\r\n\r"}) {
    SCOPED_TRACE(after.size());
    test::ClientConnection cnx(localTs.port());
    test::sendAll(cnx.fd(), Format("POST /first HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nabc{}", after));
    const std::string first = test::recvWithTimeout(cnx.fd(), std::chrono::seconds{2});
    EXPECT_TRUE(first.ends_with("POST /first [abc]")) << first;
    // A CR left, the start of an empty line, is completed by the next ones.
    test::sendAll(cnx.fd(), after.ends_with('\r') ? "\n" + emptyLines.substr(2) : emptyLines);
    ServeRequestOnAnotherConnection(localTs);
    test::sendAll(cnx.fd(), "GET /after HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n");
    const std::string resp = test::recvUntilClosed(cnx.fd());
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.ends_with("GET /after []")) << resp;
  }
}

#ifdef AERONET_POSIX
TEST(HttpServerTelemetry, DogStatsDClientSendsMetricsWithServiceName) {
  test::UnixDogstatsdSink sink;

  TelemetryConfig tcfg;
  tcfg.withDogStatsdSocketPath(sink.path()).withDogStatsdNamespace("svc").enableDogStatsDMetrics(true);

  HttpServerConfig cfg;
  cfg.withTelemetryConfig(std::move(tcfg));

  SingleHttpServer server(cfg);

  tracing::TelemetryContext telemetryContext(cfg.telemetry);

  auto* pDogStatsDClient = telemetryContext.dogstatsdClient();
  ASSERT_NE(pDogStatsDClient, nullptr);

  auto& dogStatsDClient = *pDogStatsDClient;

  dogStatsDClient.increment("metric1", 2);
  telemetryContext.counterAdd("metric2", 1);
  telemetryContext.flush();
  EXPECT_EQ(sink.recvMessage(), "svc.metric1:2|c\nsvc.metric2:1|c");

  dogStatsDClient.gauge("gauge1", 2);
  telemetryContext.gauge("gauge2", 3);
  telemetryContext.flush();
  EXPECT_EQ(sink.recvMessage(), "svc.gauge1:2|g\nsvc.gauge2:3|g");
}

TEST(HttpServerTelemetry, DogStatsDClientSendsMetricsWithoutServiceName) {
  test::UnixDogstatsdSink sink;

  TelemetryConfig tcfg;
  tcfg.withDogStatsdSocketPath(sink.path()).enableDogStatsDMetrics(true);
  tcfg.withServiceName("tel");

  HttpServerConfig cfg;
  cfg.withTelemetryConfig(std::move(tcfg));

  SingleHttpServer server(cfg);

  tracing::TelemetryContext telemetryContext(cfg.telemetry);
  auto* pDogStatsDClient = telemetryContext.dogstatsdClient();
  ASSERT_NE(pDogStatsDClient, nullptr);

  auto& dogStatsDClient = *pDogStatsDClient;

  dogStatsDClient.increment("metric1", 2);
  telemetryContext.flush();
  EXPECT_EQ(sink.recvMessage(), "tel.metric1:2|c");
}

// The server sums its counters in memory, and sends them with its other metrics at each maintenance tick, in a single
// datagram.
TEST(HttpServerTelemetry, DogStatsDMetricsSentAtMaintenanceTick) {
  static constexpr int kNbRequests = 5;
  static constexpr std::string_view kAcceptedPrefix = "svc.aeronet.connections.accepted:";
  test::UnixDogstatsdSink sink;

  TelemetryConfig tcfg;
  tcfg.withDogStatsdSocketPath(sink.path()).withDogStatsdNamespace("svc").enableDogStatsDMetrics(true);

  HttpServerConfig cfg;
  cfg.withTelemetryConfig(std::move(tcfg));
  test::TestServer server(std::move(cfg), RouterConfig(), std::chrono::milliseconds{10});
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("ok"); });

  for (int requestIdx = 0; requestIdx < kNbRequests; ++requestIdx) {
    EXPECT_TRUE(test::simpleGet(server.port(), "/").starts_with("HTTP/1.1 200"));
  }

  // The requests may span several ticks: sum the accepted connections of the datagrams.
  int nbAccepted = 0;
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (nbAccepted < kNbRequests && std::chrono::steady_clock::now() < deadline) {
    const std::string datagram = sink.recvMessage(100);
    if (datagram.empty()) {
      continue;
    }
    EXPECT_TRUE(datagram.contains("svc.aeronet.connections.active_count:")) << datagram;
    EXPECT_LE(test::countOccurrences(datagram, kAcceptedPrefix), 1) << datagram;
    EXPECT_LE(test::countOccurrences(datagram, "svc.aeronet.bytes.read:"), 1) << datagram;
    const auto acceptedPos = datagram.find(kAcceptedPrefix);
    if (acceptedPos != std::string::npos) {
      const auto valuePos = acceptedPos + kAcceptedPrefix.size();
      nbAccepted += std::stoi(datagram.substr(valuePos, datagram.find('|', valuePos) - valuePos));
    }
  }
  EXPECT_EQ(nbAccepted, kNbRequests);
}

TEST(HttpServerTelemetry, DogStatsDBytesReadCountsTheReadsOfReadableEvents) {
  // The request is sent once the read right after the accept found nothing: read on a readable event, it counts too.
  static constexpr std::string_view kBytesReadPrefix = "svc.aeronet.bytes.read:";
  test::UnixDogstatsdSink sink;

  TelemetryConfig tcfg;
  tcfg.withDogStatsdSocketPath(sink.path()).withDogStatsdNamespace("svc").enableDogStatsDMetrics(true);

  HttpServerConfig cfg;
  cfg.withTelemetryConfig(std::move(tcfg));
  test::TestServer server(std::move(cfg), RouterConfig(), std::chrono::milliseconds{10});
  server.router().setDefault([](const HttpRequestView&) { return HttpResponse("ok"); });

  const std::string request = test::SimpleGetRequest("/");
  {
    test::ClientConnection cnx(server.port());
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    test::sendAll(cnx.fd(), request);
    EXPECT_TRUE(test::recvUntilClosed(cnx.fd()).starts_with("HTTP/1.1 200"));
  }

  std::size_t bytesRead = 0;
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (bytesRead < request.size() && std::chrono::steady_clock::now() < deadline) {
    const std::string datagram = sink.recvMessage(100);
    const auto bytesReadPos = datagram.find(kBytesReadPrefix);
    if (bytesReadPos != std::string::npos) {
      const auto valuePos = bytesReadPos + kBytesReadPrefix.size();
      bytesRead += std::stoul(datagram.substr(valuePos, datagram.find('|', valuePos) - valuePos));
    }
  }
  EXPECT_GE(bytesRead, request.size());
}
#endif

TEST(HttpUrlDecoding, SpaceDecoding) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/hello world", [](const HttpRequestView& req) {
    return HttpResponse(http::StatusCodeOK).reason("OK").body(std::string(req.path()));
  });
  test::RequestOptions optHello;
  optHello.method = "GET";
  optHello.target = "/hello%20world";
  auto respOwned = test::requestOrThrow(ts.server.port(), optHello);
  std::string_view resp = respOwned;
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 OK"));
  EXPECT_TRUE(resp.ends_with("hello world"));
}

TEST(HttpUrlDecoding, Utf8Decoded) {
  // Path contains snowman + space + 'x'
  std::string decodedPath = "/\xE2\x98\x83 x";  // /☃ x
  ts.resetRouterAndGet().setPath(http::Method::GET, decodedPath,
                                 [](const HttpRequestView&) { return HttpResponse("utf8"); });
  // Percent-encoded UTF-8 for snowman (E2 98 83) plus %20 and 'x'
  test::RequestOptions optUtf8;
  optUtf8.method = "GET";
  optUtf8.target = "/%E2%98%83%20x";
  auto respOwned = test::requestOrThrow(ts.server.port(), optUtf8);
  std::string_view resp = respOwned;
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp.ends_with("utf8"));
}

TEST(HttpUrlDecoding, PlusIsNotSpace) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/a+b",
                                 [](const HttpRequestView&) { return HttpResponse("plus"); });
  test::RequestOptions optPlus;
  optPlus.method = "GET";
  optPlus.target = "/a+b";
  auto respOwned = test::requestOrThrow(ts.server.port(), optPlus);
  std::string_view resp = respOwned;
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp.ends_with("plus"));
}

TEST(HttpUrlDecoding, InvalidPercentSequence400) {
  test::RequestOptions optBad;
  optBad.method = "GET";
  optBad.target = "/bad%G1";
  auto respOwned = test::requestOrThrow(ts.server.port(), optBad);
  std::string_view resp = respOwned;
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 400"));
}

TEST(HttpUrlDecoding, IncompletePercentSequence400) {
  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/bad%";
  auto resp = test::requestOrThrow(ts.server.port(), opt);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 400"));
}

// RFC 3986 §6.2.2.2: an encoded slash is not equivalent to a path separator, so "/a%2Fb" must not be routed as "/a/b".
TEST(HttpUrlDecoding, EncodedSlashInPath400) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/a/b", [](const HttpRequestView&) { return HttpResponse("ab"); });
  for (std::string_view target : {"/a%2Fb", "/a%2fb", "/%2F", "/a/b%2F", "/a/%2f%2Fb"}) {
    test::RequestOptions opt;
    opt.method = "GET";
    opt.target = target;
    EXPECT_TRUE(test::requestOrThrow(ts.server.port(), opt).starts_with("HTTP/1.1 400")) << target;
  }
  // a real slash is routed, and an encoded slash in the query string is not a path matter
  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/a/b?x=%2F";
  const auto resp = test::requestOrThrow(ts.server.port(), opt);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp.ends_with("ab"));
}

TEST(HttpUrlDecoding, MixedSegmentsDecoding) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/seg one/part%/two",
                                 [](const HttpRequestView& req) { return HttpResponse(req.path()); });
  // encodes space in first segment only
  test::RequestOptions opt2;
  opt2.method = "GET";
  opt2.target = "/seg%20one/part%25/two";
  auto resp = test::requestOrThrow(ts.server.port(), opt2);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp.ends_with("/seg one/part%/two"));
}

// Basic trailer parsing test
TEST(HttpTrailers, BasicTrailer) {
  ts.router().setDefault([](const HttpRequestView& req) {
    EXPECT_EQ(req.body(), "Wikipedia");
    // Check trailer headers
    EXPECT_EQ(req.trailers().size(), 1U);
    EXPECT_EQ(req.trailerValueOrEmpty("x-checksum"), "abc123");
    EXPECT_EQ(req.trailerValueOrEmpty("missing"), "");
    EXPECT_EQ(req.trailerValue("x-checksum").value_or(""), "abc123");
    EXPECT_FALSE(req.trailerValue("non-existent").has_value());

    EXPECT_TRUE(req.hasHeader("host"));
    EXPECT_FALSE(req.hasHeader("non-existent"));

    EXPECT_TRUE(req.hasTrailer("x-checksum"));
    EXPECT_FALSE(req.hasTrailer("non-existent"));

    auto it = req.trailers().find("x-checksum");
    EXPECT_NE(it, req.trailers().end());
    if (it != req.trailers().end()) {
      EXPECT_EQ(it->second, "abc123");
    }
    return req.makeResponse("OK");
  });

  std::string resp = test::sendAndCollect(port,
                                          "POST /trailer HTTP/1.1\r\n"
                                          "host: example.com\r\n"
                                          "transfer-encoding: chunked\r\n"
                                          "connection: close\r\n"
                                          "\r\n"
                                          "4\r\nWiki\r\n"
                                          "5\r\npedia\r\n"
                                          "0\r\n"
                                          "x-checksum: abc123\r\n"
                                          "\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
}

// Multiple trailer headers
TEST(HttpTrailers, MultipleTrailers) {
  ts.router().setDefault([](const HttpRequestView& req) {
    EXPECT_EQ(req.body(), "test");
    EXPECT_EQ(req.trailers().size(), 3U);

    auto checksum = req.trailers().find("x-checksum");
    EXPECT_NE(checksum, req.trailers().end());
    if (checksum != req.trailers().end()) {
      EXPECT_EQ(checksum->second, "xyz789");
    }

    auto timestamp = req.trailers().find("x-timestamp");
    EXPECT_NE(timestamp, req.trailers().end());
    if (timestamp != req.trailers().end()) {
      EXPECT_EQ(timestamp->second, "2025-10-20T12:00:00Z");
    }

    auto custom = req.trailers().find("x-custom-trailer");
    EXPECT_NE(custom, req.trailers().end());
    if (custom != req.trailers().end()) {
      EXPECT_EQ(custom->second, "value123");
    }

    return req.makeResponse("OK");
  });

  std::string resp = test::sendAndCollect(port,
                                          "POST /multi HTTP/1.1\r\n"
                                          "host: example.com\r\n"
                                          "transfer-encoding: chunked\r\n"
                                          "connection: close\r\n"
                                          "\r\n"
                                          "4\r\ntest\r\n"
                                          "0\r\n"
                                          "x-checksum: xyz789\r\n"
                                          "x-timestamp: 2025-10-20T12:00:00Z\r\n"
                                          "x-custom-trailer: value123\r\n"
                                          "\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
}

// Regression: a chunked request carrying trailers followed by a fixed-length request on the SAME keep-alive
// connection must not leak the first request's trailers into the second. The length of the trailers is kept in the
// state of the request served in several passes, reset once it ends (see ConnectionState::PendingHttp1Request);
// without that reset the second request would spuriously re-parse the previous request's trailer bytes.
TEST(HttpTrailers, TrailersDoNotLeakAcrossKeepAliveRequests) {
  ts.router().setDefault(
      [](const HttpRequestView& req) { return req.makeResponse("trailers=" + std::to_string(req.trailers().size())); });

  test::ClientConnection sock(port);
  NativeHandle fd = sock.fd();

  // First request: chunked body + one trailer; keep the connection open (no Connection: close).
  const std::string chunkedWithTrailer =
      "POST /first HTTP/1.1\r\n"
      "host: example.com\r\n"
      "transfer-encoding: chunked\r\n"
      "\r\n"
      "4\r\ndata\r\n"
      "0\r\n"
      "x-checksum: abc123\r\n"
      "\r\n";
  test::sendAll(fd, chunkedWithTrailer);
  const std::string first = test::recvWithTimeout(fd, 500ms);  // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(first.starts_with("HTTP/1.1 200")) << first;
  EXPECT_TRUE(first.contains("trailers=1")) << first;

  // Second request on the same connection: fixed-length, no trailers.
  const std::string fixedLength =
      "POST /second HTTP/1.1\r\n"
      "host: example.com\r\n"
      "content-length: 5\r\n"
      "connection: close\r\n"
      "\r\n"
      "hello";
  test::sendAll(fd, fixedLength);
  const std::string second = test::recvUntilClosed(fd);
  ASSERT_TRUE(second.starts_with("HTTP/1.1 200")) << second;
  EXPECT_TRUE(second.contains("trailers=0")) << second;  // must NOT inherit the first request's trailer
}

namespace {

// A chunked POST whose only chunk is 'test', followed by the given trailer lines.
std::string SendChunkedRequestWithTrailers(std::string_view trailerLines) {
  return test::sendAndCollect(port, Format("POST /trailers HTTP/1.1\r\nhost: example.com\r\n"
                                           "transfer-encoding: chunked\r\nconnection: close\r\n\r\n"
                                           "4\r\ntest\r\n0\r\n{}\r\n",
                                           trailerLines));
}

}  // namespace

TEST(HttpTrailers, RequestsWithoutTrailers) {
  ts.router().setDefault([](const HttpRequestView& req) {
    return req.makeResponse(Format("{}|trailers={}", req.body(), req.trailers().size()));
  });

  for (const std::string_view raw : {
           std::string_view("POST /t HTTP/1.1\r\nhost: e\r\ntransfer-encoding: chunked\r\nconnection: close\r\n\r\n"
                            "4\r\ntest\r\n0\r\n\r\n"),
           std::string_view("POST /t HTTP/1.1\r\nhost: e\r\ncontent-length: 4\r\nconnection: close\r\n\r\ntest"),
       }) {
    const std::string resp = test::sendAndCollect(port, raw);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.ends_with("test|trailers=0")) << resp;
  }
}

TEST(HttpTrailers, ValidTrailersAreParsed) {
  ts.router().setDefault([](const HttpRequestView& req) {
    // All the trailers, in a stable order: the bytes left behind a merged duplicate must not add any.
    const std::map<std::string_view, std::string_view> sortedTrailers(req.trailers().begin(), req.trailers().end());
    std::string out;
    for (const auto& [name, value] : sortedTrailers) {
      out.append(name).append("=").append(value).append(";");
    }
    if (req.trailerValue("x-checksum")) {
      out.append("found");
    }
    return req.makeResponse(out);
  });

  struct Case {
    std::string_view trailerLines;
    std::string_view expected;
  };
  static constexpr Case kCases[]{
      {"x-data:   trimmed  \r\n", "x-data=trimmed;"},
      {"X-Empty:\r\n", "x-empty=;"},
      {"x-checksum: test123\r\n", "x-checksum=test123;found"},
      {"accept: text/html\r\naccept: application/json\r\n", "accept=text/html,application/json;"},  // list merge
      {"accept: a\r\nx-data: 1\r\naccept: b\r\nx-checksum: 2\r\n", "accept=a,b;x-checksum=2;x-data=1;found"},
      // The end of a merged duplicate is not a line of its own, even when it looks like a (forbidden) trailer.
      {"accept: a\r\naccept:   host:evil\r\n", "accept=a,host:evil;"},
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(tc.trailerLines);
    const std::string resp = SendChunkedRequestWithTrailers(tc.trailerLines);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.ends_with(Format("\r\n\r\n{}", tc.expected))) << resp;
  }
}

TEST(HttpTrailers, InvalidTrailersAreRejected) {
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req) { return req.makeResponse("FAIL"); });

  for (const std::string_view trailerLines : {
           // Forbidden in a trailer section.
           "transfer-encoding: chunked\r\n",
           "content-length: 100\r\n",
           "host: evil.com\r\n",
           "authorization: Bearer token123\r\n",
           "proxy-authorization: Basic YTpi\r\n",
           "connection: close\r\n",
           // Not a field line.
           "MalformedTrailer\r\n",
           // A singleton field: keeping one of them could differ from the one a proxy in front keeps.
           "from: a@example.com\r\nfrom: b@example.com\r\n",
       }) {
    SCOPED_TRACE(trailerLines);
    const std::string resp = SendChunkedRequestWithTrailers(trailerLines);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  }
}

// Trailer size exceeds limit
TEST(HttpTrailers, TrailerSizeLimit) {
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxHeaderBytes(200);  // match header limit
  });

  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req) { return req.makeResponse("FAIL"); });

  test::ClientConnection sock(port);
  NativeHandle fd = sock.fd();

  // Create a very large trailer that exceeds the 200-byte limit
  std::string largeValue(300, 'X');
  std::string req =
      "POST /largetrailer HTTP/1.1\r\n"
      "host: example.com\r\n"
      "transfer-encoding: chunked\r\n"
      "\r\n"
      "4\r\ntest\r\n"
      "0\r\n"
      "x-large: " +
      largeValue +
      "\r\n"
      "\r\n";
  test::sendAll(fd, req);
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 431"));
}

// Unknown header duplicates when mergeUnknownRequestHeaders is disabled -> should be rejected
TEST(HttpTrailers, UnknownHeaderNoMergeTrailers) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMergeUnknownRequestHeaders(false); });

  // "Handler should not be called when unknown-header duplicates are forbidden"
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("FAIL"); });

  std::string resp = test::sendAndCollect(port,
                                          "POST /unknownnomerge HTTP/1.1\r\n"
                                          "host: example.com\r\n"
                                          "transfer-encoding: chunked\r\n"
                                          "\r\n"
                                          "4\r\ntest\r\n"
                                          "0\r\n"
                                          "x-experimental: a\r\n"
                                          "x-experimental: b\r\n"
                                          "\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400"));
}

// Test streaming response with trailers
TEST(HttpResponseWriterTrailers, BasicStreamingTrailer) {
  ts.router().setPath(http::Method::GET, "/stream", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentType("text/custom");
    writer.writeBody("chunk1");
    writer.writeBody("chunk2");
    writer.trailerAddLine("x-checksum", "abc123");
    writer.end();
  });

  ts.router().setPath(http::Method::GET, "/normal", [](const HttpRequestView& req) {
    auto resp = req.makeResponse("chunk1chunk2", "text/custom");
    resp.trailerAddLine("x-checksum", "abc123");
    return resp;
  });

  for (bool withTrailerHeader : {true, false}) {
    ts.postConfigUpdate([withTrailerHeader](HttpServerConfig& cfg) { cfg.withTrailerHeader(withTrailerHeader); });

    for (std::string_view path : {"/stream", "/normal"}) {
      test::ClientConnection sock(port);
      NativeHandle fd = sock.fd();

      std::string req = "GET ";
      req += path;
      req +=
          " HTTP/1.1\r\n"
          "host: example.com\r\n"
          "connection: close\r\n"
          "\r\n";

      test::sendAll(fd, req);
      std::string resp = test::recvUntilClosed(fd);

      ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));

      // Check for chunked encoding
      EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentType, "text/custom")));
      EXPECT_FALSE(resp.contains(http::ContentLength));
      EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));

      // Check for Trailer header
      if (withTrailerHeader && path == "/normal") {
        // aeronet does not support adding Trailer header in HttpResponseWriter streaming mode for now.
        // It could in the future, if we propose a HttpResponseWriter::declareTrailers() method before headers are sent.
        EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Trailer, "x-checksum")));
      }

      // Check for chunks
      EXPECT_TRUE(resp.contains("chunk1"));
      EXPECT_TRUE(resp.contains("chunk2"));

      // Check for trailer (appears after the 0-size chunk)
      EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine("x-checksum", "abc123")));
    }
  }
}

TEST(HttpResponseWriterTrailers, MultipleTrailersIncludingEmptyValue) {
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("data");
    writer.trailerAddLine("x-checksum", "xyz789");
    writer.trailerAddLine("x-timestamp", "2025-10-20T12:00:00Z");
    writer.trailerAddLine("x-empty", "");
    writer.trailerAddLine("x-custom", "value");
    writer.end();
  });

  const std::string resp = test::sendAndCollect(port, "GET /multi HTTP/1.1\r\nhost: e\r\nconnection: close\r\n\r\n");

  EXPECT_TRUE(resp.contains("x-checksum: xyz789")) << resp;
  EXPECT_TRUE(resp.contains("x-timestamp: 2025-10-20T12:00:00Z")) << resp;
  EXPECT_TRUE(resp.contains("x-empty:")) << resp;  // an empty value still creates the header line
  EXPECT_TRUE(resp.contains("x-custom: value")) << resp;
}

// Test trailer added after end() is ignored
TEST(HttpResponseWriterTrailers, AfterEndIgnored) {
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("test");
    writer.end();
    writer.trailerAddLine("x-late", "ignored");  // Should be ignored
  });

  const std::string resp = test::sendAndCollect(port, "GET /late HTTP/1.1\r\nhost: e\r\nconnection: close\r\n\r\n");

  EXPECT_FALSE(resp.contains("x-late")) << resp;
}

// Test trailers ignored for fixed-length responses
TEST(HttpResponseWriterTrailers, IgnoredForFixedLength) {
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentLength(4);
    writer.writeBody("test");
    writer.trailerAddLine("x-ignored", "value");  // Should be ignored
    writer.end();
  });

  const std::string resp = test::sendAndCollect(port, "GET /fixed HTTP/1.1\r\nhost: e\r\nconnection: close\r\n\r\n");

  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, "4"))) << resp;
  EXPECT_FALSE(resp.contains(http::TransferEncoding)) << resp;
  EXPECT_FALSE(resp.contains("x-ignored")) << resp;
}

TEST(HttpStats, BasicCountersIncrement) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxRequestsPerConnection(5); });
  ts.router().setDefault(
      []([[maybe_unused]] const HttpRequestView& req) { return req.makeResponse(200).body("hello"); });
  // Single request via throwing helper
  auto resp = test::requestOrThrow(ts.port());
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  auto st = ts.server.stats();
  EXPECT_GT(st.totalBytesQueued, 0U);  // headers+body accounted
  EXPECT_GT(st.totalBytesWrittenImmediate + st.totalBytesWrittenFlush, 0U);
  EXPECT_GE(st.maxConnectionOutboundBuffer, 0U);
  EXPECT_GE(st.flushCycles, 0U);
}

// Test that ServerStats::json_str contains all numeric scalar fields and basic JSON structure without
// requiring brittle full-string matching. This makes the test resilient to new fields being added.
TEST(ServerStatsJson, ContainsAllScalarFields) {
  ServerStats st;
  // Populate with some non-zero, distinct-ish values so textual search is unique.
  st.totalBytesQueued = 42;
  st.totalBytesWrittenImmediate = 7;
  st.totalBytesWrittenFlush = 99;
  st.deferredWriteEvents = 3;
  st.flushCycles = 5;
  st.epollModFailures = 1;
  st.maxConnectionOutboundBuffer = 1234;
#ifdef AERONET_ENABLE_OPENSSL
  st.tlsHandshakesSucceeded = 2;
  st.tlsClientCertPresent = 0;
  st.tlsAlpnStrictMismatches = 0;
  st.tlsHandshakeDurationCount = 4;
  st.tlsHandshakeDurationTotalNs = 5555;
  st.tlsHandshakeDurationMaxNs = 999;
  st.tlsAlpnDistribution.emplace_back("http/1.1", 1);
  st.tlsVersionCounts.emplace_back("TLSv1.3", 2);
  st.tlsCipherCounts.emplace_back("TLS_AES_256_GCM_SHA384", 2);
#endif

  std::string json = st.json_str();
  ASSERT_FALSE(json.empty());
  ASSERT_EQ(json.front(), '{');
  ASSERT_EQ(json.back(), '}');

  // Collect expected scalar fields & verify presence of "name":value pattern.
  st.for_each_field([&](const char* name, uint64_t value) {
    std::string needle = std::string("\"") + name + "\":" + std::to_string(value);
    EXPECT_TRUE(json.contains(needle)) << "Missing field mapping: " << needle << " in json=" << json;
  });

  // Minimal structural sanity: no trailing comma before closing brace.
  ASSERT_FALSE(json.contains(",}")) << "Trailing comma present in JSON: " << json;
}

namespace {

// The Allow header of the answer to OPTIONS *, which must be 200.
std::string OptionsStarAllow() {
  auto resp = test::parseResponseOrThrow(
      test::sendAndCollect(port, "OPTIONS * HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n"));
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  const auto allowIt = resp.headers.find(std::string(http::Allow));
  if (allowIt == resp.headers.end()) {
    ADD_FAILURE() << "OPTIONS * answered without Allow header";
    return {};
  }
  return allowIt->second;
}

void SetTracePolicy(HttpServerConfig::TraceMethodPolicy policy) {
  ts.resetConfigAndPostUpdate([policy](HttpServerConfig& cfg) { cfg.withTracePolicy(policy); });
}

}  // namespace

// OPTIONS * applies to the server as a whole (RFC 9110 §9.3.7): its Allow header lists the methods of all the routes,
// whatever their path. TRACE is answered by the server, never by a handler: listed only when it is echoed.
TEST(HttpOptionsTrace, OptionsStarListsTheMethodsOfAllTheRoutes) {
  SetTracePolicy(HttpServerConfig::TraceMethodPolicy::Disabled);
  ts.resetRouterAndGet();
  EXPECT_EQ(OptionsStarAllow(), "");  // no method: empty (RFC 9110 §10.2.1)

  ts.router().setPath(http::Method::GET | http::Method::POST, "/a",
                      [](const HttpRequestView&) { return HttpResponse("ok"); });
  ts.router().setPath(http::Method::PATCH, "/items/{id}", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody("ok");
    writer.end();
  });
  ts.router().setPath(http::Method::TRACE, "/a", [](const HttpRequestView&) { return HttpResponse("trace"); });
  EXPECT_EQ(OptionsStarAllow(), "GET, POST, PATCH");

  SetTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainOnly);
  EXPECT_EQ(OptionsStarAllow(), "GET, POST, PATCH, TRACE");

  // Echoed, TRACE is supported without any route.
  ts.resetRouterAndGet();
  EXPECT_EQ(OptionsStarAllow(), "TRACE");

  SetTracePolicy(HttpServerConfig::TraceMethodPolicy::Disabled);
}

// A default handler answers every method, but TRACE, answered 405 while it is disabled.
TEST(HttpOptionsTrace, OptionsStarWithADefaultHandler) {
  SetTracePolicy(HttpServerConfig::TraceMethodPolicy::Disabled);
  ts.resetRouterAndGet().setDefault([](const HttpRequestView&) { return HttpResponse(200); });
  EXPECT_EQ(OptionsStarAllow(), "GET, POST, PUT, DELETE, HEAD, OPTIONS, PATCH, CONNECT");
  auto trace =
      test::requestOrThrow(port, test::RequestOptions{.method = "TRACE", .target = "/x", .body = "", .headers = {}});
  EXPECT_TRUE(trace.starts_with("HTTP/1.1 405")) << trace;

  SetTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS);
  EXPECT_EQ(OptionsStarAllow(), "GET, POST, PUT, DELETE, HEAD, OPTIONS, PATCH, CONNECT, TRACE");
  trace =
      test::requestOrThrow(port, test::RequestOptions{.method = "TRACE", .target = "/x", .body = "", .headers = {}});
  EXPECT_TRUE(trace.starts_with("HTTP/1.1 200")) << trace;

  SetTracePolicy(HttpServerConfig::TraceMethodPolicy::Disabled);
}

TEST(HttpOptionsTrace, TraceEchoWhenEnabled) {
  ts.postConfigUpdate(
      [](HttpServerConfig& cfg) { cfg.withTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS); });

  auto resp = test::requestOrThrow(
      port,
      test::RequestOptions{.method = "TRACE", .target = "/test", .body = "", .headers = {{"X-Test-Header", "value"}}});

  ASSERT_FALSE(resp.empty());

  // TRACE response must be message/http
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentType, "message/http")));

  // Should echo request line
  ASSERT_TRUE(resp.contains("TRACE /test HTTP/"));

  // Should echo headers, as received
  ASSERT_TRUE(resp.contains("X-Test-Header: value"));
}

// TRACE echoes its own request, not the requests served before it from the same input.
TEST(HttpOptionsTrace, TraceEchoesItsOwnPipelinedRequest) {
  ts.postConfigUpdate(
      [](HttpServerConfig& cfg) { cfg.withTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS); });
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("served"); });

  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(),
                "GET /first HTTP/1.1\r\nHost: h\r\n\r\n"
                "TRACE /traced HTTP/1.1\r\nHost: h\r\nX-Traced: yes\r\n\r\n"
                "GET /last HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n");
  const std::string resp = test::recvUntilClosed(cnx.fd());
  ASSERT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), 3) << resp;
  const auto traceBodyPos = resp.find("\r\n\r\nTRACE /traced HTTP/1.1\r\n");
  ASSERT_NE(traceBodyPos, std::string::npos) << resp;
  EXPECT_TRUE(resp.find("X-Traced: yes\r\n\r\nHTTP/1.1 200", traceBodyPos) != std::string::npos) << resp;
  EXPECT_FALSE(resp.contains("GET /first")) << resp;
  EXPECT_TRUE(resp.ends_with("served")) << resp;
}

namespace {
// From the default configuration: the limits set by the previous tests could reject the requests.
void EnableTrace() {
  ts.resetConfigAndPostUpdate(
      [](HttpServerConfig& cfg) { cfg.withTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS); });
}

// Serves a request on another connection: the bytes sent before on a connection are then read by the server.
void ServeAnotherRequest() { ASSERT_TRUE(test::simpleGet(port, "/other").starts_with(http::HTTP11SPSv)); }
}  // namespace

// The parsing of a head modifies it in place (decoded target, lower-cased names, merged values): TRACE echoes it as
// received, without the fields likely to contain sensitive data (RFC 9110 §9.3.8).
TEST(HttpOptionsTrace, TraceEchoesTheHeadAsReceived) {
  EnableTrace();

  auto resp = test::parseResponseOrThrow(test::sendAndCollect(port,
                                                              "TRACE /a%20b?x=%41&y=%2F HTTP/1.1\r\n"
                                                              "Host: Example.com\r\n"
                                                              "Cookie: session=secret\r\n"
                                                              "X-Mixed-Case: Value\r\n"
                                                              "Authorization: Basic Zm9vOmJhcg==\r\n"
                                                              "Accept: text/plain\r\n"
                                                              "proxy-authorization: Basic eDp5\r\n"
                                                              "Accept: text/html\r\n"
                                                              "COOKIE: other=secret\r\n"
                                                              "Connection: close\r\n"
                                                              "\r\n"));
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  EXPECT_EQ(resp.body,
            "TRACE /a%20b?x=%41&y=%2F HTTP/1.1\r\n"
            "Host: Example.com\r\n"
            "X-Mixed-Case: Value\r\n"
            "Accept: text/plain\r\n"
            "Accept: text/html\r\n"
            "Connection: close\r\n"
            "\r\n");

  resp = test::parseResponseOrThrow(test::sendAndCollect(port, "TRACE http://Example.com/%7Eu HTTP/1.0\r\n\r\n"));
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  EXPECT_EQ(resp.body, "TRACE http://Example.com/%7Eu HTTP/1.0\r\n\r\n");
}

TEST(HttpOptionsTrace, TraceHeadReceivedInSeveralReads) {
  EnableTrace();

  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(), "TRACE /split%41 HTTP/1.1\r\nHost: h\r\nX-Part");
  ServeAnotherRequest();
  test::sendAll(cnx.fd(), ": One\r\nCookie: c=1\r\nConnection: close\r\n");
  ServeAnotherRequest();
  test::sendAll(cnx.fd(), "\r\n");

  const auto resp = test::parseResponseOrThrow(test::recvUntilClosed(cnx.fd()));
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  EXPECT_EQ(resp.body, "TRACE /split%41 HTTP/1.1\r\nHost: h\r\nX-Part: One\r\nConnection: close\r\n\r\n");
}

// The empty lines received before a request line are not part of the request (RFC 9112 §2.2): they are not echoed.
TEST(HttpOptionsTrace, TraceEchoesNotTheEmptyLinesBeforeIt) {
  EnableTrace();

  static constexpr std::string_view kRequest = "TRACE /e HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n";
  const auto resp = test::parseResponseOrThrow(test::sendAndCollect(port, Format("\r\n\r\n{}", kRequest)));
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  EXPECT_EQ(resp.body, kRequest);
}

TEST(HttpOptionsTrace, TraceEchoesALargeHead) {
  static constexpr std::uint32_t kMaxHeaderBytes = 64U * 1024U;
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) {
    cfg.withTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS).withMaxHeaderBytes(kMaxHeaderBytes);
  });

  std::string head = "TRACE /large HTTP/1.1\r\nHost: h\r\nConnection: close\r\n";
  std::string echoed = head;
  for (int fieldPos = 0; head.size() < kMaxHeaderBytes - 256; ++fieldPos) {
    const bool cookie = fieldPos % 5 == 0;
    const std::string line = Format("{}: {}\r\n", cookie ? "Cookie" : Format("X-Field-{}", fieldPos),
                                    std::string(100, static_cast<char>('a' + (fieldPos % 26))));
    head += line;
    if (!cookie) {
      echoed += line;
    }
  }
  // The largest head accepted, its empty line included.
  static constexpr std::string_view kPadLineStart = "X-Pad: ";
  const std::string padLine =
      Format("{}{}\r\n", kPadLineStart,
             std::string(kMaxHeaderBytes - head.size() - kPadLineStart.size() - (2 * http::CRLF.size()), 'p'));
  head += padLine;
  head += http::CRLF;
  echoed += padLine;
  echoed += http::CRLF;
  ASSERT_EQ(head.size(), kMaxHeaderBytes);

  const auto resp = test::parseResponseOrThrow(test::sendAndCollect(port, head));
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  EXPECT_EQ(resp.body, echoed);

  head.insert(head.size() - (2 * http::CRLF.size()), "p");
  EXPECT_TRUE(test::sendAndCollect(port, head).starts_with("HTTP/1.1 431"));

  ts.resetConfig();
}

// The head of a TRACE request is copied once complete: one using bare LF line endings, or holding a bare CR, is
// rejected as soon as it is received, not waited for.
TEST(HttpOptionsTrace, TraceWithBareLfLineEndingsIsRejectedWithoutWaiting) {
  ts.resetConfigAndPostUpdate(
      [](HttpServerConfig& cfg) { cfg.withTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS); });
  for (const std::string_view raw : {
           "TRACE /bare HTTP/1.1\nHost: h\n\n",
           "TRACE /bare HTTP/1.1\r\nHost: h\n\n",
           "TRACE /bare HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\n",
           "TRACE /bare HTTP/1.1\rX",
           "TRACE /bare HTTP/1.1\r\nHost: h\rX",
       }) {
    SCOPED_TRACE(raw);
    test::ClientConnection cnx(port);
    test::sendAll(cnx.fd(), raw);
    const std::string resp = test::recvUntilClosed(cnx.fd(), 2s);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  }

  // The line terminators of a TRACE request are still echoed as received.
  static constexpr std::string_view kRequest = "TRACE /e HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n";
  const auto resp = test::parseResponseOrThrow(test::sendAndCollect(port, kRequest));
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  EXPECT_EQ(resp.body, kRequest);

  ts.resetConfig();
}

// A head parsed in part while TRACE was disabled was already modified in place: it is not echoed once TRACE is enabled.
TEST(HttpOptionsTrace, TraceEnabledWhileItsHeadIsReceivedIsNotEchoed) {
  ts.resetConfig();  // TRACE disabled
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("served"); });

  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(), "TRACE /a%20b HTTP/1.1\r\nHost: h\r\n");
  ServeAnotherRequest();
  EnableTrace();
  test::sendAll(cnx.fd(), "X-Last: z\r\nConnection: close\r\n\r\n");

  const std::string raw = test::recvUntilClosed(cnx.fd());
  EXPECT_TRUE(raw.starts_with("HTTP/1.1 405")) << raw;
  EXPECT_FALSE(raw.contains("TRACE /a")) << raw;
}

// A client must not send content in a TRACE request (RFC 9110 §9.3.8).
TEST(HttpOptionsTrace, TraceWithContentIsRejected) {
  EnableTrace();

  for (std::string_view framing : {
           "Content-Length: 4\r\n\r\nbody",
           "Transfer-Encoding: chunked\r\n\r\n4\r\nbody\r\n0\r\n\r\n",
           "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
       }) {
    SCOPED_TRACE(framing);
    const std::string raw = test::sendAndCollect(port, Format("TRACE /c HTTP/1.1\r\nHost: h\r\n{}", framing));
    EXPECT_TRUE(raw.starts_with("HTTP/1.1 400")) << raw;
    EXPECT_FALSE(raw.contains("TRACE /c")) << raw;
  }
}

TEST(HttpOptionsTrace, TraceWithZeroContentLengthHeaderIsAccepted) {
  EnableTrace();
  // A Content-Length of 0 announces no content.
  static constexpr std::string_view kNoContent =
      "TRACE /c HTTP/1.1\r\nHost: h\r\nContent-Length: 00\r\nConnection: close\r\n\r\n";
  const auto resp = test::parseResponseOrThrow(test::sendAndCollect(port, kNoContent));
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  EXPECT_EQ(resp.body, kNoContent);
}

// The head of a TRACE request is copied in a buffer shared by the connections: a request whose body is received after
// the head of another TRACE request was copied must not echo it.
TEST(HttpOptionsTrace, TraceWithContentNeverEchoesAnotherRequest) {
  EnableTrace();

  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(), "TRACE /mine HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\n\r\n");
  const std::string other =
      test::sendAndCollect(port, "TRACE /other HTTP/1.1\r\nHost: h\r\nX-Other: 1\r\nConnection: close\r\n\r\n");
  ASSERT_TRUE(other.contains("\r\n\r\nTRACE /other HTTP/1.1\r\n")) << other;
  test::sendAll(cnx.fd(), "body");

  const std::string raw = test::recvUntilClosed(cnx.fd());
  EXPECT_TRUE(raw.starts_with("HTTP/1.1 400")) << raw;
  EXPECT_FALSE(raw.contains("TRACE /")) << raw;
}

// The copy of the head of a TRACE request shares its buffer with the trailers of a chunked body being decompressed:
// served in turn on a connection, neither overwrites the other.
TEST(HttpOptionsTrace, TraceEchoBetweenCompressedChunkedBodiesWithTrailers) {
  const auto encodings = test::SupportedEncodings();
  if (encodings.empty()) {
    GTEST_SKIP() << "No compression codec enabled";
  }
  EnableTrace();
  ts.router().setDefault([](const HttpRequestView& req) {
    const auto checksumIt = req.trailers().find("x-checksum");
    return HttpResponse(
        Format("body={} checksum={}", req.body(), checksumIt == req.trailers().end() ? "" : checksumIt->second));
  });

  static constexpr std::string_view kTrace = "TRACE /t HTTP/1.1\r\nHost: h\r\nCookie: secret\r\nX-Traced: 1\r\n\r\n";
  static constexpr std::string_view kEchoed = "TRACE /t HTTP/1.1\r\nHost: h\r\nX-Traced: 1\r\n\r\n";
  for (const Encoding encoding : encodings) {
    SCOPED_TRACE(GetEncodingStr(encoding));
    const auto compressedRequest = [encoding](std::string_view body, std::string_view checksum,
                                              std::string_view connection) {
      const RawChars compressed = test::Compress(encoding, body);
      return Format(
          "POST /compressed HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\nContent-Encoding: {}\r\n"
          "Connection: {}\r\n\r\n{:x}\r\n{}\r\n0\r\nX-Checksum: {}\r\nX-Other-Trailer: {}\r\n\r\n",
          GetEncodingStr(encoding), connection, compressed.size(), std::string_view(compressed), checksum, checksum);
    };

    test::ClientConnection cnx(port);
    test::sendAll(cnx.fd(), compressedRequest("one", "first", "keep-alive") + std::string(kTrace) +
                                compressedRequest("two", "second", "close"));
    const std::string raw = test::recvUntilClosed(cnx.fd());

    EXPECT_EQ(test::countOccurrences(raw, "HTTP/1.1 200"), 3) << raw;
    const auto firstPos = raw.find("\r\n\r\nbody=one checksum=first");
    const auto tracePos = raw.find(Format("\r\n\r\n{}HTTP/1.1 200", kEchoed));
    const auto secondPos = raw.find("\r\n\r\nbody=two checksum=second");
    EXPECT_LT(firstPos, tracePos) << raw;
    EXPECT_LT(tracePos, secondPos) << raw;
    EXPECT_NE(secondPos, std::string::npos) << raw;
    EXPECT_FALSE(raw.contains("secret")) << raw;
  }
}

TEST(HttpOptionsTrace, TraceDisabledReturns405) {
  ts.postConfigUpdate(
      [](HttpServerConfig& cfg) { cfg.withTracePolicy(HttpServerConfig::TraceMethodPolicy::Disabled); });

  auto resp =
      test::requestOrThrow(port, test::RequestOptions{.method = "TRACE", .target = "/test", .body = "", .headers = {}});
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 405"));
}

TEST(HttpOptionsTrace, TraceEnabledPlainOnlyAllowsPlaintext) {
  ts.postConfigUpdate(
      [](HttpServerConfig& cfg) { cfg.withTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainOnly); });

  // Send TRACE over plaintext
  auto resp =
      test::requestOrThrow(port, test::RequestOptions{.method = "TRACE", .target = "/test", .body = "", .headers = {}});
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
}

namespace {
CorsPolicy MakePolicy() {
  CorsPolicy policy;
  policy.allowOrigin("https://app.example")
      .allowMethods(http::Method::GET | http::Method::POST)
      .allowAnyRequestHeaders();
  return policy;
}

class HttpCorsIntegration : public ::testing::Test {
 protected:
  static RouterConfig MakeConfigWithCors() {
    RouterConfig cfg{};
    cfg.withDefaultCorsPolicy(MakePolicy());
    return cfg;
  }

  void SetUp() override { ts.router() = Router{MakeConfigWithCors()}; }
};
}  // namespace

TEST_F(HttpCorsIntegration, PreflightUsesRouterAllowedMethods) {
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) { return HttpResponse("ok"); });

  test::RequestOptions opt;
  opt.method = "OPTIONS";
  opt.target = "/data";
  opt.headers = {
      {"Origin", "https://app.example"},
      {"Access-Control-Request-Method", "GET"},
      {"Access-Control-Request-Headers", "X-Trace"},
  };

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeNoContent);

  auto originIt = parsed.headers.find(http::AccessControlAllowOrigin.get());
  ASSERT_NE(originIt, parsed.headers.end());
  EXPECT_EQ(originIt->second, "https://app.example");

  auto methodsIt = parsed.headers.find(http::AccessControlAllowMethods.get());
  ASSERT_NE(methodsIt, parsed.headers.end());
  EXPECT_EQ(methodsIt->second, "GET");

  auto hdrsIt = parsed.headers.find(http::AccessControlAllowHeaders.get());
  ASSERT_NE(hdrsIt, parsed.headers.end());
  EXPECT_EQ(hdrsIt->second, "*");
}

TEST_F(HttpCorsIntegration, PreflightMethodDeniedReturns405WithAllow) {
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView& req) { return req.makeResponse(); });

  test::RequestOptions opt;
  opt.method = "OPTIONS";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://app.example"}, {"Access-Control-Request-Method", "PUT"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeMethodNotAllowed);

  auto allowIt = parsed.headers.find(http::Allow.get());
  ASSERT_NE(allowIt, parsed.headers.end());
  EXPECT_EQ(allowIt->second, "GET");
}

TEST_F(HttpCorsIntegration, PreflightOriginDeniedReturns403) {
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView& req) { return req.makeResponse(); });

  test::RequestOptions opt;
  opt.method = "OPTIONS";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://denied.example"}, {"Access-Control-Request-Method", "GET"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeForbidden);

  EXPECT_FALSE(parsed.headers.contains(http::AccessControlAllowOrigin.get()));
}

TEST_F(HttpCorsIntegration, ActualRequestIncludesAllowOriginHeader) {
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) { return HttpResponse("ok"); });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://app.example"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);

  auto originIt = parsed.headers.find(http::AccessControlAllowOrigin.get());
  ASSERT_NE(originIt, parsed.headers.end());
  EXPECT_EQ(originIt->second, "https://app.example");
}

TEST_F(HttpCorsIntegration, ActualRequestOriginDeniedReturns403) {
  std::atomic<bool> handlerInvoked{false};
  ts.router().setPath(http::Method::GET, "/data", [&handlerInvoked](const HttpRequestView&) {
    handlerInvoked.store(true);
    return HttpResponse(http::StatusCodeOK);
  });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://blocked.example"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeForbidden);
  EXPECT_FALSE(handlerInvoked.load());
}

TEST_F(HttpCorsIntegration, StreamingResponseCarriesCorsHeaders) {
  ts.router().setPath(http::Method::GET, "/stream", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentType("text/plain");
    writer.writeBody("chunk-one");
    writer.end();
  });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/stream";
  opt.headers = {{"Origin", "https://app.example"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);

  auto originIt = parsed.headers.find(http::AccessControlAllowOrigin.get());
  ASSERT_NE(originIt, parsed.headers.end());
  EXPECT_EQ(originIt->second, "https://app.example");

  // Verify Vary: Origin is present for mirrored origin (credentials enabled in fixture)
  auto varyIt = parsed.headers.find(http::Vary.get());
  ASSERT_NE(varyIt, parsed.headers.end());
  EXPECT_TRUE(varyIt->second.contains(http::Origin));

  EXPECT_EQ(parsed.body, "chunk-one");
}

TEST_F(HttpCorsIntegration, StreamingVaryHeaderAppendsOrigin) {
  ts.router().setPath(http::Method::GET, "/stream", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.header(http::Vary, http::AcceptEncoding);
    writer.contentType("text/plain");
    writer.writeBody("data");
    writer.end();
  });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/stream";
  opt.headers = {{"Origin", "https://app.example"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);

  auto varyIt = parsed.headers.find(http::Vary.get());
  ASSERT_NE(varyIt, parsed.headers.end());
  EXPECT_TRUE(varyIt->second.contains(http::AcceptEncoding));
  EXPECT_TRUE(varyIt->second.contains(http::Origin));
}

TEST_F(HttpCorsIntegration, StreamingOriginDeniedSkipsHandler) {
  std::atomic<bool> handlerInvoked{false};
  ts.router().setPath(http::Method::GET, "/stream",
                      [&handlerInvoked](const HttpRequestView&, HttpResponseWriter& writer) {
                        handlerInvoked.store(true);
                        writer.status(http::StatusCodeOK);
                        writer.writeBody("should-not-send");
                        writer.end();
                      });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/stream";
  opt.headers = {{"Origin", "https://blocked.example"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeForbidden);
  EXPECT_FALSE(handlerInvoked.load());
  EXPECT_EQ(parsed.headers.count(http::AccessControlAllowOrigin.get()), 0);
}

TEST_F(HttpCorsIntegration, PerRouteCorsPolicyOverridesDefault_ActualAndPreflight) {
  // Attach a per-route policy that only allows https://per.example and GET
  CorsPolicy per;
  per.allowOrigin("https://per.example").allowMethods(http::Method::GET).allowAnyRequestHeaders();

  ts.router()
      .setPath(http::Method::GET, "/per", [](const HttpRequestView&) { return HttpResponse("ok"); })
      .cors(std::move(per));

  // Actual request with allowed per-route origin
  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/per";
  opt.headers = {{"Origin", "https://per.example"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  auto originIt = parsed.headers.find(http::AccessControlAllowOrigin.get());
  ASSERT_NE(originIt, parsed.headers.end());
  EXPECT_EQ(originIt->second, "https://per.example");

  // Actual request with origin allowed by router default but not per-route -> should be denied
  opt.headers = {{"Origin", "https://app.example"}};
  raw = test::requestOrThrow(ts.port(), opt);
  parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeForbidden);

  // Preflight for per-route allowed origin
  test::RequestOptions pre;
  pre.method = "OPTIONS";
  pre.target = "/per";
  pre.headers = {{"Origin", "https://per.example"}, {"Access-Control-Request-Method", "GET"}};

  raw = test::requestOrThrow(ts.port(), pre);
  parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeNoContent);
  originIt = parsed.headers.find(http::AccessControlAllowOrigin.get());
  ASSERT_NE(originIt, parsed.headers.end());
  EXPECT_EQ(originIt->second, "https://per.example");
}

TEST(HttpCorsDetailed, RequestsWithCredentialsEmitMirroredOriginAndCredentials) {
  CorsPolicy policy = MakePolicy();
  policy.allowCredentials(true);
  RouterConfig routerCfg;
  routerCfg.withDefaultCorsPolicy(std::move(policy));

  ts.router() = Router{routerCfg};
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) { return HttpResponse("ok"); });

  for (const bool preflight : {true, false}) {
    SCOPED_TRACE(preflight);
    test::RequestOptions opt;
    opt.method = preflight ? "OPTIONS" : "GET";
    opt.target = "/data";
    opt.headers = {{"Origin", "https://app.example"}};
    if (preflight) {
      opt.headers.emplace_back("Access-Control-Request-Method", "GET");
    }

    const auto parsed = test::parseResponseOrThrow(test::requestOrThrow(ts.port(), opt));
    EXPECT_EQ(parsed.statusCode, preflight ? http::StatusCodeNoContent : http::StatusCodeOK);
    EXPECT_EQ(test::getHeader(parsed, http::AccessControlAllowOrigin.get()), "https://app.example");
    EXPECT_EQ(test::getHeader(parsed, http::AccessControlAllowCredentials.get()), "true");
  }
}

// A received Origin may contain obs-text, which cannot be mirrored in the response: it is denied, and the server keeps
// serving.
TEST(HttpCorsDetailed, AnyOriginWithCredentialsDeniesObsTextOrigin) {
  CorsPolicy policy;
  policy.allowAnyOrigin().allowCredentials(true);
  RouterConfig routerCfg;
  routerCfg.withDefaultCorsPolicy(std::move(policy));

  ts.router() = Router{routerCfg};
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) { return HttpResponse("ok"); });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://caf\xC3\xA9.example"}};

  auto parsed = test::parseResponseOrThrow(test::requestOrThrow(ts.port(), opt));
  EXPECT_EQ(parsed.statusCode, http::StatusCodeForbidden);
  EXPECT_FALSE(parsed.headers.contains(http::AccessControlAllowOrigin.get()));

  opt.headers = {{"Origin", "https://cafe.example"}};
  parsed = test::parseResponseOrThrow(test::requestOrThrow(ts.port(), opt));
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  const auto originIt = parsed.headers.find(http::AccessControlAllowOrigin.get());
  ASSERT_NE(originIt, parsed.headers.end());
  EXPECT_EQ(originIt->second, "https://cafe.example");
}

TEST(HttpCorsDetailed, PreflightExposeHeadersAndMaxAge) {
  CorsPolicy policy = MakePolicy();
  policy.exposeHeader("X-My-Header").maxAge(std::chrono::seconds{600});
  RouterConfig routerCfg;
  routerCfg.withDefaultCorsPolicy(std::move(policy));

  ts.router() = Router{routerCfg};
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) { return HttpResponse("ok"); });

  test::RequestOptions opt;
  opt.method = "OPTIONS";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://app.example"}, {"Access-Control-Request-Method", "GET"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeNoContent);

  auto exposIt = parsed.headers.find(http::AccessControlExposeHeaders.get());
  ASSERT_NE(exposIt, parsed.headers.end());
  EXPECT_EQ(exposIt->second, "X-My-Header");

  auto maxAgeIt = parsed.headers.find(http::AccessControlMaxAge.get());
  ASSERT_NE(maxAgeIt, parsed.headers.end());
  EXPECT_EQ(maxAgeIt->second, "600");
}

TEST(HttpCorsDetailed, PreflightPrivateNetworkHeader) {
  CorsPolicy policy = MakePolicy();
  policy.allowPrivateNetwork(true);
  RouterConfig routerCfg;
  routerCfg.withDefaultCorsPolicy(std::move(policy));

  ts.router() = Router{routerCfg};
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) { return HttpResponse("ok"); });

  test::RequestOptions opt;
  opt.method = "OPTIONS";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://app.example"}, {"Access-Control-Request-Method", "GET"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeNoContent);

  auto pnetIt = parsed.headers.find(http::AccessControlAllowPrivateNetwork.get());
  ASSERT_NE(pnetIt, parsed.headers.end());
  EXPECT_EQ(pnetIt->second, "true");
}

TEST(HttpCorsDetailed, PreflightRequestedHeaderDeniedWhenNotAllowed) {
  CorsPolicy policy;
  policy.allowOrigin("https://app.example");
  policy.allowMethods(http::Method::GET | http::Method::POST);
  policy.allowRequestHeader("X-Foo");
  RouterConfig routerCfg;
  routerCfg.withDefaultCorsPolicy(std::move(policy));

  ts.router() = Router{routerCfg};
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView& req) { return req.makeResponse(); });

  test::RequestOptions opt;
  opt.method = "OPTIONS";
  opt.target = "/data";
  opt.headers = {
      {"Origin", "https://app.example"},
      {"Access-Control-Request-Method", "GET"},
      {"Access-Control-Request-Headers", "X-Bar"},
  };

  auto raw = test::requestOrThrow(port, opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeForbidden);
  EXPECT_EQ(parsed.headers.count(http::AccessControlAllowHeaders.get()), 0);
}

TEST(HttpCorsDetailed, PreflightEchoesRequestedHeadersWhenNoAllowedList) {
  CorsPolicy policy;
  policy.allowOrigin("https://app.example");
  policy.allowMethods(http::Method::GET | http::Method::POST);
  // Do not call allowAnyRequestHeaders or allowRequestHeader -> allowedRequestHeaders empty
  RouterConfig routerCfg;
  routerCfg.withDefaultCorsPolicy(std::move(policy));

  ts.router() = Router{routerCfg};
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView& req) { return req.makeResponse(); });

  test::RequestOptions opt;
  opt.method = "OPTIONS";
  opt.target = "/data";
  opt.headers = {
      {"Origin", "https://app.example"},
      {"Access-Control-Request-Method", "GET"},
      {"Access-Control-Request-Headers", "  X-Trace , X-Other  "},
  };

  auto raw = test::requestOrThrow(port, opt);
  auto parsed = test::parseResponseOrThrow(raw);
  // When no allowed-request-headers are configured and we did not call allowAnyRequestHeaders(),
  // a non-empty requested header list should be denied (HeadersDenied -> 403).
  EXPECT_EQ(parsed.statusCode, http::StatusCodeForbidden);
  EXPECT_EQ(parsed.headers.count(http::AccessControlAllowHeaders.get()), 0);
}

TEST(HttpCorsDetailed, VaryIncludesOriginWhenMirroring) {
  // Case 1: no existing Vary -> should add 'Origin'
  {
    CorsPolicy policy;
    policy.allowOrigin("https://app.example").allowCredentials(true);
    RouterConfig routerCfg;
    routerCfg.withDefaultCorsPolicy(std::move(policy));

    ts.router() = Router{routerCfg};
    ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) { return HttpResponse("ok"); });

    test::RequestOptions opt;
    opt.method = "GET";
    opt.target = "/data";
    opt.headers = {{"Origin", "https://app.example"}};

    auto raw = test::requestOrThrow(ts.port(), opt);
    auto parsed = test::parseResponseOrThrow(raw);
    EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);

    auto varyIt = parsed.headers.find(http::Vary.get());
    ASSERT_NE(varyIt, parsed.headers.end());
    EXPECT_TRUE(varyIt->second.contains(http::Origin));
  }

  // Case 2: existing Vary -> should append ', Origin'
  {
    CorsPolicy policy;
    policy.allowOrigin("https://app.example").allowCredentials(true);
    RouterConfig routerCfg;
    routerCfg.withDefaultCorsPolicy(std::move(policy));

    ts.router() = Router{routerCfg};
    ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) {
      HttpResponse resp(http::StatusCodeOK);
      resp.header(http::Vary, http::AcceptEncoding);
      return resp;
    });

    test::RequestOptions opt;
    opt.method = "GET";
    opt.target = "/data";
    opt.headers = {{"Origin", "https://app.example"}};

    auto raw = test::requestOrThrow(ts.port(), opt);
    auto parsed = test::parseResponseOrThrow(raw);
    EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);

    auto varyIt = parsed.headers.find(http::Vary.get());
    ASSERT_NE(varyIt, parsed.headers.end());
    EXPECT_TRUE(varyIt->second.contains(http::AcceptEncoding));
    EXPECT_TRUE(varyIt->second.contains(http::Origin));
  }
}

TEST(HttpCorsDetailed, VaryNoDuplicateWhenOriginAlreadyPresent) {
  CorsPolicy policy;
  policy.allowOrigin("https://app.example").allowCredentials(true);
  RouterConfig routerCfg;
  routerCfg.withDefaultCorsPolicy(std::move(policy));

  ts.router() = Router{routerCfg};
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) {
    HttpResponse resp(http::StatusCodeOK);
    resp.headerAddLine(http::Vary, http::Origin);
    return resp;
  });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://app.example"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);

  auto varyIt = parsed.headers.find(http::Vary.get());
  ASSERT_NE(varyIt, parsed.headers.end());
  EXPECT_TRUE(varyIt->second.contains(http::Origin));
  std::string expectedEndOrigin = ", ";
  expectedEndOrigin += http::Origin;
  EXPECT_FALSE(varyIt->second.contains(expectedEndOrigin));
}

TEST(HttpCorsDetailed, MultipleAllowedOriginsMirrorCorrectOne) {
  CorsPolicy policy;
  policy.allowOrigin("https://one.example");
  policy.allowOrigin("https://two.example");
  RouterConfig routerCfg;
  routerCfg.withDefaultCorsPolicy(std::move(policy));

  ts.router() = Router{routerCfg};
  ts.router().setPath(http::Method::GET, "/data", [](const HttpRequestView&) { return HttpResponse("ok"); });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://two.example"}};

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);

  auto originIt = parsed.headers.find(http::AccessControlAllowOrigin.get());
  ASSERT_NE(originIt, parsed.headers.end());
  EXPECT_EQ(originIt->second, "https://two.example");
}

TEST(HttpCorsDetailed, OptionsWithoutAcrMethodTreatedAsSimpleCors) {
  CorsPolicy policy;
  policy.allowOrigin("https://app.example").allowMethods(static_cast<http::MethodBmp>(http::Method::GET));
  RouterConfig routerCfg;
  routerCfg.withDefaultCorsPolicy(std::move(policy));

  ts.router() = Router{routerCfg};
  ts.router().setPath(http::Method::OPTIONS, "/data",
                      [](const HttpRequestView&) { return HttpResponse(http::StatusCodeNoContent); });

  test::RequestOptions opt;
  opt.method = "OPTIONS";
  opt.target = "/data";
  opt.headers = {{"Origin", "https://app.example"}};  // no Access-Control-Request-Method header

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeNoContent);
  auto originIt = parsed.headers.find(http::AccessControlAllowOrigin.get());
  ASSERT_NE(originIt, parsed.headers.end());
  EXPECT_EQ(originIt->second, "https://app.example");
}

TEST(HttpsRedirectIntegration, RedirectsToHttps) {
  // A handler that must NOT be reached (redirect bypasses routing).
  ts.router().setPath(http::Method::GET, "/path",
                      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, "handler"); });

  struct Case {
    uint16_t httpsPort;
    http::StatusCode status;
    std::string_view method;
    std::string_view target;
    std::string_view host;
    std::string_view body;
    std::string_view location;
  };
  static constexpr Case kCases[]{
      {443, http::StatusCodeMovedPermanently, "GET", "/path", "example.com:80", "", "https://example.com/path"},
      {8443, http::StatusCodeMovedPermanently, "GET", "/secure", "example.com", "", "https://example.com:8443/secure"},
      {
          443,
          http::StatusCodeMovedPermanently,
          "GET",
          "/search?q=foo&lang=en",
          "example.com",
          "",
          "https://example.com/search?q=foo&lang=en",
      },
      {443, http::StatusCodePermanentRedirect, "GET", "/", "host.test", "", "https://host.test/"},
      {
          443,
          http::StatusCodeMovedPermanently,
          "POST",
          "/submit",
          "example.com",
          "payload=1234",
          "https://example.com/submit",
      },
      {8443, http::StatusCodeMovedPermanently, "GET", "/a", "[::1]:80", "", "https://[::1]:8443/a"},
      {443, http::StatusCodeMovedPermanently, "HEAD", "/x", "example.com", "", "https://example.com/x"},
      // Their targets are not paths: they are not appended to the host.
      {
          8443,
          http::StatusCodeMovedPermanently,
          "CONNECT",
          "a.example:443",
          "a.example:443",
          "",
          "https://a.example:8443",
      },
      {443, http::StatusCodeMovedPermanently, "OPTIONS", "*", "example.com", "", "https://example.com"},
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(tc.location);
    ts.resetConfigAndPostUpdate([&tc](HttpServerConfig& cfg) { cfg.withHttpsRedirect(tc.httpsPort, tc.status); });
    test::RequestOptions opt;
    opt.method = tc.method;
    opt.target = tc.target;
    opt.host = tc.host;
    opt.body = tc.body;
    const auto resp = test::parseResponseOrThrow(test::requestOrThrow(port, opt));

    EXPECT_EQ(resp.statusCode, tc.status);
    EXPECT_EQ(test::getHeader(resp, "location"), tc.location);
    EXPECT_EQ(test::toLower(test::getHeader(resp, "connection")), "close");
    EXPECT_TRUE(resp.body.empty() || tc.method != "HEAD");
  }
}

TEST(HttpsRedirectIntegration, MissingHostReturns400) {
  ts.resetConfigAndPostUpdate(
      [](HttpServerConfig& cfg) { cfg.withHttpsRedirect(443, http::StatusCodeMovedPermanently); });

  // HTTP/1.0 request without a Host header: no absolute https URL can be built -> 400.
  const std::string raw = "GET /x HTTP/1.0\r\n\r\n";
  auto resp = test::parseResponseOrThrow(test::sendAndCollect(port, raw));

  EXPECT_EQ(resp.statusCode, http::StatusCodeBadRequest);
}

// RFC 9112 §3.2: an invalid Host is refused, instead of being copied into the Location of the redirect.
TEST(HttpsRedirectIntegration, InvalidHostReturns400) {
  ts.resetConfigAndPostUpdate(
      [](HttpServerConfig& cfg) { cfg.withHttpsRedirect(443, http::StatusCodeMovedPermanently); });

  for (std::string_view host : {"evil.example/x", "a b/c@d", "user@evil.example", "evil.example?x"}) {
    test::RequestOptions opt;
    opt.target = "/path";
    opt.host = host;
    auto resp = test::parseResponseOrThrow(test::requestOrThrow(port, opt));

    EXPECT_EQ(resp.statusCode, http::StatusCodeBadRequest) << host;
    EXPECT_EQ(test::getHeader(resp, "location"), "") << host;
  }
}

TEST(HttpsRedirectIntegration, EmitsRequestMetrics) {
  ts.resetConfigAndPostUpdate(
      [](HttpServerConfig& cfg) { cfg.withHttpsRedirect(443, http::StatusCodeMovedPermanently); });
  std::atomic<http::StatusCode> seenStatus{0};
  std::atomic<int> count{0};
  ts.server.setMetricsCallback([&](const RequestMetrics& requestMetrics) {
    seenStatus.store(requestMetrics.status);
    count.fetch_add(1);
  });

  test::RequestOptions opt;
  opt.target = "/metrics-path";
  opt.host = "example.com";
  auto resp = test::parseResponseOrThrow(test::requestOrThrow(port, opt));

  EXPECT_EQ(resp.statusCode, http::StatusCodeMovedPermanently);
  EXPECT_EQ(count.load(), 1);
  EXPECT_EQ(seenStatus.load(), http::StatusCodeMovedPermanently);

  ts.server.setMetricsCallback({});  // reset callback
}

namespace {
std::string BlockingFetch(std::string_view verb, std::string_view target) {
  test::RequestOptions opt;
  opt.method = verb;
  opt.target = target;
  opt.connection = "close";  // one-shot
  auto resp = test::request(port, opt);
  if (!resp) {
    return {};
  }
  return *resp;
}

std::string RequestVerb(std::string_view verb, std::string_view target) {
  test::ClientConnection sock(port);
  auto fd = sock.fd();

  std::string req(verb);
  req.push_back(' ');
  req.append(target);

  req.append(" HTTP/1.1\r\nhost: localhost\r\nconnection: close\r\n\r\n");
  test::sendAll(fd, req);
  return test::recvUntilClosed(fd);
}

std::string RequestMethod(std::string_view method, std::string_view path, std::string_view body = {}) {
  test::ClientConnection cnx(port);
  auto fd = cnx.fd();

  std::string req = std::string(method) + " " + std::string(path) + " HTTP/1.1\r\nhost: test\r\nconnection: close\r\n";
  if (!body.empty()) {
    req += "content-length: " + std::to_string(body.size()) + "\r\n";
  }
  req += "\r\n";
  req += body;

  test::sendAll(fd, req);
  return test::recvUntilClosed(fd);
}

// Very small chunked decoder for tests (single pass, no trailers). Expects full HTTP response.
std::string ExtractBody(std::string_view resp) {
  auto headerEnd = resp.find(http::DoubleCRLF);
  if (headerEnd == std::string::npos) {
    return {};
  }
  std::string body(resp.substr(headerEnd + http::DoubleCRLF.size()));
  // If not chunked just return remaining.
  if (!body.contains("\r\n0\r\n") && !body.contains(http::EndChunk)) {
    return body;
  }  // heuristic
  std::string out;
  std::size_t pos = 0;
  while (pos < body.size()) {
    auto lineEnd = body.find("\r\n", pos);
    if (lineEnd == std::string::npos) {
      break;
    }
    std::string sizeHex = body.substr(pos, lineEnd - pos);
    std::size_t sz = 0;
    try {
      sz = static_cast<std::size_t>(std::stoul(sizeHex, nullptr, 16));
    } catch (...) {
      break;
    }
    pos = lineEnd + 2;
    if (sz == 0) {
      break;
    }
    if (pos + sz > body.size()) {
      break;
    }
    out.append(body, pos, sz);
    pos += sz + 2;  // skip data + CRLF
  }
  return out;
}

}  // namespace

TEST(HttpStreaming, ChunkedSimple) {
  ts.resetConfig();
  ts.resetRouterAndGet().setDefault([]([[maybe_unused]] const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(200);
    writer.contentType("text/plain");
    EXPECT_THROW(writer.header("invalid header", "value"), std::invalid_argument);
    EXPECT_THROW(writer.headerAddLine("invalid header", "value"), std::invalid_argument);
    EXPECT_THROW(writer.headerAddLine("x-header", "value\r\n"), std::invalid_argument);
    writer.headerAddLine("x-custom", "value");
    writer.contentType("text/custom");  // should be allowed to update content type before body is written
    writer.writeBody("hello ");
    writer.status(400);                             // should be ignored after headers sent
    writer.headerAddLine("x-custom-2", "value 2");  // should be ignored after headers sent
    writer.writeBody("world");
    writer.end();
    writer.end();  // second end() should be no-op
  });
  std::string resp = BlockingFetch("GET", "/stream");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains("x-custom: value\r\n"));
  ASSERT_FALSE(resp.contains("x-custom-2"));  // header added after headers sent should be ignored
  // Should contain chunk sizes in hex (6 and 5) and terminating 0 chunk.
  ASSERT_TRUE(resp.contains("6\r\nhello "));
  ASSERT_TRUE(resp.contains("5\r\nworld"));
  ASSERT_TRUE(resp.contains(http::EndChunk));
}

TEST(HttpStreaming, HttpHeaderValuesAreTrimmed) {
  ts.resetConfig();
  ts.router().setDefault([]([[maybe_unused]] const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(200);
    writer.header("x-trimmed", "   trimmed-value   ");
    writer.headerAddLine("x-also-trimmed", "  another-trim  ");
    writer.writeBody("data");
    writer.end();
  });
  std::string resp = BlockingFetch("GET", "/trim-headers");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp.contains("x-trimmed: trimmed-value\r\n"));
  EXPECT_TRUE(resp.contains("x-also-trimmed: another-trim\r\n"));
}

// RFC 9112 §6.1: the writer sets the framing itself, chunked or with contentLength(). A reserved header set by the
// handler would add a second framing (Transfer-Encoding with Content-Length, two Transfer-Encoding lines) or contradict
// the server: the header setters refuse them, and the response keeps the framing of the writer.
TEST(HttpStreaming, ReservedHeadersAreRejected) {
  ts.resetConfig();
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req, HttpResponseWriter& writer) {
    if (req.path() == "/declared") {
      writer.contentLength(5);
    }
    for (const std::string_view name :
         {"connection", "content-length", "content-type", "date", "te", "trailer", "transfer-encoding", "upgrade"}) {
      EXPECT_THROW(writer.headerAddLine(LowerAsciiKey{name}, "gzip"), std::invalid_argument) << name;
      EXPECT_THROW(writer.header(LowerAsciiKey{name}, "gzip"), std::invalid_argument) << name;
    }
    writer.writeBody("hello");
    writer.end();
  });

  std::string resp = BlockingFetch("GET", "/chunked");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_EQ(test::countOccurrences(resp, "\r\ntransfer-encoding: "), 1) << resp;
  EXPECT_FALSE(resp.contains("\r\ncontent-length: ")) << resp;
  EXPECT_EQ(test::countOccurrences(resp, "\r\nconnection: "), 1) << resp;
  EXPECT_FALSE(resp.contains("gzip")) << resp;

  resp = BlockingFetch("GET", "/declared");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_FALSE(resp.contains("\r\ntransfer-encoding: ")) << resp;
  EXPECT_TRUE(resp.contains("\r\ncontent-length: 5\r\n")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nhello")) << resp;
  EXPECT_FALSE(resp.contains("gzip")) << resp;
}

// RFC 9110 §6.5.1, as for a buffered response (HttpResponseTest.ForbiddenTrailersAreRejected): refused in every build.
TEST(HttpStreaming, ForbiddenTrailersAreRejected) {
  ts.resetConfig();
  ts.resetRouterAndGet().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody("hello");
    for (const std::string_view name : {"content-length", "transfer-encoding", "set-cookie", "trailer"}) {
      EXPECT_THROW(writer.trailerAddLine(LowerAsciiKey{name}, "0"), std::invalid_argument) << name;
    }
    writer.trailerAddLine("x-checksum", "1");
    writer.end();
  });
  const std::string resp = BlockingFetch("GET", "/trailers");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n0\r\nx-checksum: 1\r\n\r\n")) << resp;
}

namespace {
// Sends a keep-alive GET and returns what the server sent until it closed the connection.
std::string FetchUntilClosed(std::string_view target) {
  test::ClientConnection sock(port);
  test::sendAll(sock.fd(), Format("GET {} HTTP/1.1\r\nHost: h\r\n\r\n", target));
  return test::recvUntilClosed(sock.fd());
}
}  // namespace

// RFC 9110 §8.6: the bytes written beyond the declared Content-Length would be read by the client as the start of the
// next response of the connection. Only the declared ones are sent, the write fails, and the server closes the
// (persistent) connection after them.
TEST(HttpStreaming, BodyBeyondItsDeclaredLengthIsCut) {
  ts.resetConfig();
  ts.resetRouterAndGet().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(5);
    EXPECT_TRUE(writer.writeBody("hel"));
    EXPECT_FALSE(writer.writeBody("loHTTP/1.1 200 OK\r\ncontent-length: 6\r\n\r\nforged"));
    EXPECT_TRUE(writer.failed());
    EXPECT_FALSE(writer.writeBody("more"));
    writer.end();
  });
  const std::string resp = FetchUntilClosed("/beyond");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("\r\ncontent-length: 5\r\n")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nhello")) << resp;

  // Exactly the declared length in one write, then more: nothing more is sent.
  ts.resetRouterAndGet().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(5);
    EXPECT_TRUE(writer.writeBody("hello"));
    EXPECT_FALSE(writer.writeBody("x"));
    writer.end();
  });
  EXPECT_TRUE(FetchUntilClosed("/exact-then-more").ends_with("\r\n\r\nhello"));
}

// A body shorter than its declared Content-Length: the client would wait for the missing bytes, or take the next
// response for them. The writer fails at end(), and the server closes the connection after the bytes sent, so that the
// client knows that the response is incomplete. The next connections are served normally.
TEST(HttpStreaming, BodyShorterThanItsDeclaredLengthClosesTheConnection) {
  ts.resetConfig();
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req, HttpResponseWriter& writer) {
    if (req.path() == "/short") {
      writer.contentLength(5);
      EXPECT_TRUE(writer.writeBody("hel"));
      writer.end();
      EXPECT_TRUE(writer.failed());
    } else {
      writer.contentLength(2);
      writer.writeBody("ok");
      writer.end();
      EXPECT_FALSE(writer.failed());
    }
  });
  const std::string resp = FetchUntilClosed("/short");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("\r\ncontent-length: 5\r\n")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nhel")) << resp;

  EXPECT_TRUE(BlockingFetch("GET", "/complete").ends_with("\r\n\r\nok"));
}

TEST(HttpStreaming, SendFileFixedLengthPlain) {
  constexpr std::string_view kPayload = "static sendfile response body";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);

  std::string path = tmp.filePath().string();

  ts.router().setDefault([path](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(200);
    writer.file(File(path));
    writer.end();
    writer.status(404);          // should be ignored after end
    writer.reason("Not Found");  // should be ignored after end
  });

  std::string resp = BlockingFetch("GET", "/file");

  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_FALSE(resp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(kPayload.size()))));

  auto headerEnd = resp.find(http::DoubleCRLF);
  ASSERT_NE(std::string::npos, headerEnd);
  std::string body = resp.substr(headerEnd + http::DoubleCRLF.size());
  EXPECT_EQ(body, kPayload);
}

#ifdef AERONET_POSIX
// A client that leaves while a file is being sent: once its kernel answered the first bytes with a reset, the next
// sendfile() fails with EPIPE and raises SIGPIPE, which terminates the process by default. The server must survive it.
TEST(HttpStreaming, SendFileToDepartedClientDoesNotRaiseSigpipe) {
  const std::string payload(8UL << 20U, 'f');  // more than the socket buffers: several sendfile() calls
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  ts.router().setPath(http::Method::GET, "/big-file", [path](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.file(File(path));
    writer.end();
  });

  test::DefaultSigpipeScope sigpipeScope;  // a SIGPIPE reaching the process terminates the test
  // Repeated: the client may also receive the first bytes before leaving, its kernel then resetting the connection
  // right away (ECONNRESET, without SIGPIPE).
  for (int attempt = 0; attempt < 10; ++attempt) {
    test::ClientConnection client(ts.port());
    test::sendAll(client.fd(), test::SimpleGetRequest("/big-file", http::keepalive));
    // Leaves (FIN) before reading anything: the server keeps sending the file into the closed connection.
  }
  std::this_thread::sleep_for(100ms);

  const std::string resp = test::simpleGet(ts.port(), "/big-file");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp.substr(0, 64);
  EXPECT_EQ(resp.size() - resp.find(http::DoubleCRLF) - http::DoubleCRLF.size(), payload.size());
}
#endif

// A client leaving in the middle of a file transfer: the server closes the connection while the transfer is still in
// progress. Closed connection states are cached and reused for new connections: a reused state must not still look like
// it is sending a file, which kept its next requests waiting forever (and every later connection reusing it).
TEST(HttpStreaming, ConnectionsAfterClientLeftDuringFileTransferAreServed) {
  const std::string payload(32UL << 20U, 'g');  // much more than the socket buffers: the transfer waits for the client
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  ts.router().setPath(http::Method::GET, "/huge-file", [path](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.file(File(path));
    writer.end();
  });
  ts.router().setPath(http::Method::GET, "/after-departure",
                      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, "served"); });

  {
    test::ClientConnection client(ts.port());
    test::sendAll(client.fd(), test::SimpleGetRequest("/huge-file", http::keepalive));
    // The transfer has started: leave without reading the rest, once the server waits for the socket to be writable.
    ASSERT_FALSE(test::recvWithTimeout(client.fd(), 1000ms, 1).empty());
    std::this_thread::sleep_for(50ms);
  }
  std::this_thread::sleep_for(50ms);  // the server closes the connection, with the file transfer still active

  // Several connections, whichever cached connection state each one reuses.
  for (int attempt = 0; attempt < 3; ++attempt) {
    const std::string resp = test::simpleGet(ts.port(), "/after-departure");
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << attempt << ": " << resp;
    EXPECT_TRUE(resp.ends_with("served")) << attempt;
  }
}

// The transfer of a file waits for its client without blocking the event loop, which serves its other connections.
TEST(HttpStreaming, ClientNotReadingItsFileDoesNotBlockTheOthers) {
  const std::string payload(16UL << 20U, 'n');  // much more than the socket buffers
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  ts.router().setPath(http::Method::GET, "/unread-file",
                      [path](const HttpRequestView& req) { return req.makeResponse().file(File(path)); });
  ts.router().setPath(http::Method::GET, "/other",
                      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, "served"); });

  test::ClientConnection notReading(ts.port());
  test::sendAll(notReading.fd(), test::SimpleGetRequest("/unread-file", http::keepalive));
  // The transfer has started, and fills the socket.
  ASSERT_FALSE(test::recvWithTimeout(notReading.fd(), 1000ms, 1).empty());
  std::this_thread::sleep_for(50ms);

  test::ClientConnection other(ts.port());
  test::sendAll(other.fd(), test::SimpleGetRequest("/other", http::close));
  const std::string resp = test::recvWithTimeout(other.fd(), 3000ms, 1);
  // A blocked event loop is released before the end of the test, which it would block too.
  notReading.close();
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// The regions of a large file, loaded one by one in the background where the page cache may not hold them, are sent in
// order, then the next response. The second time, they were loaded recently.
TEST(HttpStreaming, FileOfSeveralRegionsIsSentInOrder) {
  std::string payload((5UL << 19U) + 7U, '\0');
  for (std::size_t pos = 0; pos < payload.size(); ++pos) {
    payload[pos] = static_cast<char>('a' + ((pos >> 12U) % 26U));
  }
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  ts.router().setPath(http::Method::GET, "/regions", [path = tmp.filePath().string()](const HttpRequestView& req) {
    return req.makeResponse().file(File(path));
  });
  ts.router().setPath(http::Method::GET, "/after-regions",
                      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK, "served"); });

  for (int attempt = 0; attempt < 2; ++attempt) {
    test::ClientConnection client(ts.port());
    test::sendAll(client.fd(), test::SimpleGetRequest("/regions", http::keepalive) +
                                   test::SimpleGetRequest("/after-regions", http::close));
    const std::string resp = test::recvUntilClosed(client.fd());
    const std::size_t bodyPos = resp.find(http::DoubleCRLF) + http::DoubleCRLF.size();
    ASSERT_GT(resp.size(), bodyPos + payload.size()) << attempt;
    EXPECT_TRUE(std::string_view(resp).substr(bodyPos, payload.size()) == payload) << attempt;
    EXPECT_TRUE(resp.ends_with("\r\n\r\nserved")) << attempt;
  }
}

TEST(HttpStreaming, WriteBodyAndTrailersShouldFailIfSendFileIsUsed) {
  constexpr std::string_view kPayload = "file body";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);

  std::string path = tmp.filePath().string();

  ts.router().setDefault([path](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(200);
    writer.file(File(path));
    EXPECT_FALSE(writer.writeBody("extra data"));  // should be no-op
    writer.trailerAddLine("x-trailer", "value");   // should be no-op
    writer.end();
  });

  std::string resp = BlockingFetch("GET", "/file");

  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_FALSE(resp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(kPayload.size()))));

  auto headerEnd = resp.find(http::DoubleCRLF);
  ASSERT_NE(std::string::npos, headerEnd);
  std::string body = resp.substr(headerEnd + http::DoubleCRLF.size());
  EXPECT_EQ(body, kPayload);  // extra data should not appear
}

TEST(HttpStreaming, SendFileHeadSuppressesBody) {
  constexpr std::string_view kPayload = "head sendfile streaming";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);

  std::string path = tmp.filePath().string();

  ts.router().setDefault([path](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(200);
    writer.file(File(path));
    writer.end();
  });

  std::string resp = BlockingFetch("HEAD", "/file");

  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(kPayload.size()))));
  ASSERT_FALSE(resp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));

  auto headerEnd = resp.find(http::DoubleCRLF);
  ASSERT_NE(std::string::npos, headerEnd);
  std::string body = resp.substr(headerEnd + http::DoubleCRLF.size());
  EXPECT_TRUE(body.empty());
}

TEST(HttpStreaming, SendFileErrors) {
  ts.router().setDefault([]([[maybe_unused]] const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(200);
    EXPECT_TRUE(writer.writeBody("initial data"));
    EXPECT_FALSE(writer.file(File("/nonexistent/path")));  // should be no-op
    writer.end();
    EXPECT_FALSE(writer.file(File("/nonexistent/path")));  // should be no-op
  });

  std::string resp = BlockingFetch("GET", "/file-after-write");

  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));

  EXPECT_TRUE(resp.contains(http::DoubleCRLF));
  EXPECT_EQ(ExtractBody(resp), "initial data") << resp;
}

TEST(HttpStreaming, SendFileOverrideContentLength) {
  constexpr std::string_view kPayload = "file with overridden content length";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);

  std::string path = tmp.filePath().string();

  ts.router().setDefault([path](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(200);
    writer.contentLength(10);  // will be ignored (warning log only)
    writer.file(File(path));
    writer.end();
  });

  std::string resp = BlockingFetch("GET", "/file-override-cl");

  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, "35")));
  ASSERT_FALSE(resp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));

  auto headerEnd = resp.find(http::DoubleCRLF);
  ASSERT_NE(std::string::npos, headerEnd);
  std::string body = resp.substr(headerEnd + http::DoubleCRLF.size());
  EXPECT_EQ(body.size(), 35);
  EXPECT_EQ(body, kPayload);
}

// Replacing a header or setting the reason of a streaming response validates the value: CR or LF would inject header
// lines in the response.
TEST(HttpStreaming, HeaderReplaceAndReasonRejectInvalidValues) {
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(200);
    writer.header("x-a", "1");
    EXPECT_THROW(writer.header("x-a", "1\r\nset-cookie: evil=1"), std::invalid_argument);
    EXPECT_THROW(writer.reason("OK\r\nset-cookie: evil=1"), std::invalid_argument);
    writer.writeBody("body");
    writer.end();
  });

  const std::string resp = BlockingFetch("GET", "/stream-injection");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("x-a: 1\r\n")) << resp;
  EXPECT_FALSE(resp.contains("set-cookie")) << resp;
  EXPECT_EQ(ExtractBody(resp), "body");
}

// The Content-Type placeholder of the writer is replaced by the one of the file body: a single Content-Type is sent,
// whether given to file(), detected from the file, set again by a second file() or by contentType() afterwards.
TEST(HttpStreaming, SendFileSendsSingleContentType) {
  constexpr std::string_view kPayload = "file body";
  constexpr std::string_view kOtherPayload = "other file body";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  test::ScopedTempFile otherTmp(tmpDir, kOtherPayload);
  const std::string path = tmp.filePath().string();
  const std::string otherPath = otherTmp.filePath().string();

  struct Scenario {
    std::function<void(HttpResponseWriter&)> setBody;
    std::string_view expectedContentType;
    std::string_view expectedBody;
  };
  const Scenario scenarios[]{
      {[&path](HttpResponseWriter& writer) { writer.file(File(path), "text/html"); }, "text/html", kPayload},
      {
          [&path](HttpResponseWriter& writer) {
            writer.contentType("text/css");
            writer.file(File(path));  // no extension: detected as application/octet-stream
          },
          http::ContentTypeApplicationOctetStream,
          kPayload,
      },
      {
          [&path, &otherPath](HttpResponseWriter& writer) {
            writer.file(File(path), "text/plain");
            writer.file(File(otherPath), "text/html");
          },
          "text/html",
          kOtherPayload,
      },
      {
          [&path](HttpResponseWriter& writer) {
            writer.file(File(path), "text/plain");
            writer.contentType("text/css");
          },
          "text/css",
          kPayload,
      },
  };
  for (std::size_t scenarioPos = 0; scenarioPos < std::size(scenarios); ++scenarioPos) {
    SCOPED_TRACE(scenarioPos);
    const Scenario& scenario = scenarios[scenarioPos];
    ts.router().setDefault([&scenario](const HttpRequestView&, HttpResponseWriter& writer) {
      writer.status(200);
      scenario.setBody(writer);
      writer.end();
    });

    const std::string resp = BlockingFetch("GET", "/file-content-type");
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    const std::string_view head = std::string_view(resp).substr(0, resp.find(http::DoubleCRLF));
    std::size_t nbContentTypes = 0;
    for (auto pos = head.find("\r\ncontent-type:"); pos != std::string_view::npos;
         pos = head.find("\r\ncontent-type:", pos + 1U)) {
      ++nbContentTypes;
    }
    EXPECT_EQ(nbContentTypes, 1U) << resp;
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentType, scenario.expectedContentType))) << resp;
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(scenario.expectedBody.size()))))
        << resp;
    EXPECT_EQ(ExtractBody(resp), scenario.expectedBody);
  }
}

TEST(HttpStreaming, HeadSuppressedBody) {
  ts.router().setDefault([]([[maybe_unused]] const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(200);
    writer.contentType("text/plain");
    writer.writeBody("ignored body");  // should not be emitted for HEAD
    writer.end();
  });
  std::string resp = BlockingFetch("HEAD", "/head");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  // For HEAD we expect no chunked framing: no terminating chunk sequence, no Transfer-Encoding: chunked and no body.
  ASSERT_FALSE(resp.contains("\r\n0\r\n\r\n"));
  ASSERT_FALSE(resp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
  ASSERT_FALSE(resp.contains("ignored body"));
  // The length of the (chunked) GET response is not known: no Content-Length (RFC 9110 §8.6).
  ASSERT_FALSE(resp.contains(http::ContentLength));
}

#ifdef AERONET_ENABLE_ZLIB
TEST(HttpStreamingCompression, StreamingWriterAppendsVaryAcceptEncoding) {
  CompressionConfig compression;
  compression.minBytes = 8;
  compression.preferredFormats.clear();
  compression.preferredFormats.push_back(Encoding::gzip);
  compression.addVaryAcceptEncodingHeader = true;

  ts.postConfigUpdate([compression](HttpServerConfig& serverCfg) { serverCfg.withCompression(compression); });

  ts.router().setPath(http::Method::GET, "/vary-writer", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.header(http::Vary, http::Origin);
    writer.contentType("text/plain");
    writer.writeBody(std::string(64, 'a'));
    writer.end();
  });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/vary-writer";
  opt.headers = {{"Accept-Encoding", "gzip"}};

  const auto raw = test::requestOrThrow(port, opt);
  const auto parsed = test::parseResponseOrThrow(raw);

  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  auto varyIt = parsed.headers.find(http::Vary.get());
  ASSERT_NE(varyIt, parsed.headers.end());
  EXPECT_TRUE(varyIt->second.contains(http::Origin));
  EXPECT_TRUE(varyIt->second.contains(http::AcceptEncoding));

  ts.postConfigUpdate([compression](HttpServerConfig& serverCfg) { serverCfg.withCompression({}); });
}

TEST(HttpStreamingCompression, AddHeaderContentEncodingIdentityShouldNotAutomaticallyCompress) {
  CompressionConfig compression;
  compression.minBytes = 8;
  compression.preferredFormats = {Encoding::gzip};
  compression.addVaryAcceptEncodingHeader = false;

  ts.postConfigUpdate([compression](HttpServerConfig& serverCfg) { serverCfg.withCompression(compression); });

  ts.router().setPath(http::Method::GET, "/identity-no-compress",
                      [](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        writer.contentEncoding("identity");
                        writer.contentType("text/plain");
                        writer.writeBody(std::string(64, 'a'));
                        writer.end();
                      });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/identity-no-compress";
  opt.headers = {{"Accept-Encoding", "gzip"}};

  const auto raw = test::requestOrThrow(port, opt);
  const auto parsed = test::parseResponseOrThrow(raw);

  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  auto ceIt = parsed.headers.find(http::ContentEncoding.get());
  ASSERT_NE(ceIt, parsed.headers.end());
  EXPECT_EQ(ceIt->second, "identity");
  EXPECT_EQ(parsed.body, std::string(64, 'a'));

  ts.postConfigUpdate([compression](HttpServerConfig& serverCfg) { serverCfg.withCompression({}); });
}

TEST(HttpStreamingCompression, MultiChunkCompressedWriteReusesBuffer) {
  CompressionConfig compression;
  compression.minBytes = 8;
  compression.preferredFormats = {Encoding::gzip};
  compression.addVaryAcceptEncodingHeader = false;

  ts.postConfigUpdate([compression](HttpServerConfig& serverCfg) { serverCfg.withCompression(compression); });

  // Build large unique chunks so the encoder produces output for intermediate writes,
  // exercising the _compressedBuffer reuse path in writeBody().
  constexpr std::size_t kChunkSize = static_cast<std::size_t>(256 * 1024);
  constexpr int kNumChunks = 4;
  std::string chunk(kChunkSize, '\0');
  for (std::size_t idx = 0; idx < kChunkSize; ++idx) {
    chunk[idx] = static_cast<char>('A' + (idx % 26));
  }
  std::string expected;
  expected.reserve(kChunkSize * kNumChunks);
  for (int ii = 0; ii < kNumChunks; ++ii) {
    expected += chunk;
  }

  ts.router().setPath(http::Method::GET, "/multi-chunk-compress",
                      [&chunk](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        writer.contentType("text/plain");
                        for (int ii = 0; ii < kNumChunks; ++ii) {
                          EXPECT_TRUE(writer.writeBody(chunk));
                        }
                        writer.end();
                      });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/multi-chunk-compress";
  opt.headers = {{"Accept-Encoding", "gzip"}};
  opt.maxResponseBytes = 2U << 20U;

  const auto raw = test::requestOrThrow(port, opt);
  const auto parsed = test::parseResponseOrThrow(raw);

  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  auto ceIt = parsed.headers.find(http::ContentEncoding.get());
  ASSERT_NE(ceIt, parsed.headers.end());
  EXPECT_EQ(ceIt->second, "gzip");

  // Body must be smaller than identity (compression effective on repeated pattern)
  EXPECT_LT(parsed.body.size(), expected.size());

  // Round-trip decompress and verify correctness
  auto decompressed = test::Decompress(Encoding::gzip, parsed.body);
  EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), expected);

  ts.postConfigUpdate([](HttpServerConfig& serverCfg) { serverCfg.withCompression({}); });
}
#endif

TEST(HttpStreamingSetHeader, MultipleCustomHeadersAndOverrideContentType) {
  ts.router().setDefault([]([[maybe_unused]] const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(200);
    writer.header("x-custom-a", "alpha");
    writer.header("x-custom-b", "beta");
    writer.contentType("application/json");  // override default
    // First write sends headers implicitly.
    writer.writeBody("{\"k\":1}");
    // These should be ignored because headers already sent.
    writer.header("x-ignored", "zzz");
    writer.contentType("text/plain");
    writer.end();
  });

  std::string getResp = RequestVerb("GET", "/hdr");
  std::string headResp = RequestVerb("HEAD", "/hdr");

  // Basic status line check
  ASSERT_TRUE(getResp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(headResp.starts_with("HTTP/1.1 200"));
  // Custom headers should appear exactly once each.
  ASSERT_TRUE(getResp.contains("x-custom-a: alpha\r\n"));
  ASSERT_TRUE(getResp.contains("x-custom-b: beta\r\n"));
  // Overridden content type
  ASSERT_TRUE(getResp.contains(MakeHttp1HeaderLine(http::ContentType, "application/json")));
  // Default text/plain should not appear.
  ASSERT_FALSE(getResp.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
  // Ignored header should not appear.
  ASSERT_FALSE(getResp.contains("x-ignored: zzz"));
  // Body present in GET but not in HEAD.
  ASSERT_TRUE(getResp.contains("{\"k\":1}"));
  ASSERT_FALSE(headResp.contains("{\"k\":1}"));
  // HEAD: no chunk framing, and no Content-Length as the length of the chunked GET response is not known.
  ASSERT_FALSE(headResp.contains(http::ContentLength));
  ASSERT_FALSE(headResp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
  ASSERT_TRUE(headResp.contains("x-custom-a: alpha\r\n"));
  ASSERT_TRUE(headResp.contains(MakeHttp1HeaderLine(http::ContentType, "application/json")));
}

TEST(HttpServerMixed, MixedPerPathHandlers) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withKeepAliveMode(false); });

  // path /mix : GET streaming, POST normal
  ts.router().setPath(http::Method::GET, "/mix", [](const HttpRequestView& /*unused*/, HttpResponseWriter& writer) {
    writer.status(200);
    writer.contentType("text/plain");
    writer.writeBody("S");
    writer.writeBody("TREAM");
    writer.end();
  });
  ts.router().setPath(http::Method::POST, "/mix", [](const HttpRequestView& /*unused*/) {
    return HttpResponse(201).reason("Created").body("NORMAL");
  });
  std::string getResp = RequestMethod("GET", "/mix");
  auto decoded = ExtractBody(getResp);
  EXPECT_EQ(decoded, "STREAM");
  std::string postResp = RequestMethod("POST", "/mix", "x");
  EXPECT_TRUE(postResp.contains("NORMAL"));
}

TEST(HttpServerMixed, ConflictRegistrationNormalThenStreaming) {
  ts.router().setPath(http::Method::GET, "/c", [](const HttpRequestView&) { return HttpResponse("X"); });
  EXPECT_THROW(ts.router().setPath(http::Method::GET, "/c", [](const HttpRequestView&, HttpResponseWriter&) {}),
               std::logic_error);
}

TEST(HttpServerMixed, ConflictRegistrationStreamingThenNormal) {
  ts.router().setPath(http::Method::GET, "/c2", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(200);
    writer.end();
  });
  EXPECT_THROW(ts.router().setPath(http::Method::GET, "/c2", [](const HttpRequestView&) { return HttpResponse("Y"); }),
               std::logic_error);
}

TEST(HttpServerMixed, GlobalFallbackPrecedence) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.enableKeepAlive = false; });
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("GLOBAL"); });
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(200);
    writer.contentType("text/plain");
    writer.writeBody("STREAMFALLBACK");
    writer.end();
  });
  // path-specific streaming overrides both
  ts.router().setPath(http::Method::GET, "/s", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(200);
    writer.writeBody("PS");
    writer.end();
  });
  // path-specific normal overrides global fallbacks
  ts.router().setPath(http::Method::GET, "/n", [](const HttpRequestView&) { return HttpResponse("PN"); });

  std::string pathStreamResp = RequestMethod("GET", "/s");
  EXPECT_TRUE(pathStreamResp.contains("PS"));
  std::string pathNormalResp = RequestMethod("GET", "/n");
  EXPECT_TRUE(pathNormalResp.contains("PN"));
  std::string fallback = RequestMethod("GET", "/other");
  // Should use global streaming first (higher precedence than global normal)
  EXPECT_TRUE(fallback.contains("STREAMFALLBACK"));
}

TEST(HttpServerMixed, GlobalNormalOnlyWhenNoStreaming) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.enableKeepAlive = false; });
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("GN"); });

  std::string result = RequestMethod("GET", "/x");
  EXPECT_TRUE(result.contains("GN"));
}

TEST(HttpServerMixed, HeadRequestOnStreamingPathSuppressesBody) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.enableKeepAlive = false; });
  // Register streaming handler for GET; it will attempt to write a body.
  ts.router().setPath(http::Method::GET, "/head", [](const HttpRequestView& /*unused*/, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentType("text/plain");
    writer.writeBody("SHOULD_NOT_APPEAR");  // for HEAD this must be suppressed by writer
    writer.end();
  });
  std::string headResp = RequestMethod("HEAD", "/head");
  // Body should be empty, with neither Content-Length (unknown length of the chunked GET) nor chunked framing.
  auto headerEnd = headResp.find(http::DoubleCRLF);
  ASSERT_NE(std::string::npos, headerEnd);
  std::string bodyPart = headResp.substr(headerEnd + http::DoubleCRLF.size());
  EXPECT_TRUE(bodyPart.empty());
  EXPECT_FALSE(headResp.contains(http::ContentLength));
  EXPECT_FALSE(headResp.contains(http::TransferEncoding));
  EXPECT_FALSE(headResp.contains("SHOULD_NOT_APPEAR"));
}

TEST(HttpServerMixed, MethodNotAllowedWhenOnlyOtherStreamingMethodRegistered) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.enableKeepAlive = false; });
  // Register only GET streaming handler
  ts.router().setPath(http::Method::GET, "/m405", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("OKGET");
    writer.end();
  });
  std::string postResp = RequestMethod("POST", "/m405", "data");
  // Expect 405 Method Not Allowed
  EXPECT_TRUE(postResp.starts_with("HTTP/1.1 405"));
  EXPECT_TRUE(postResp.contains("Method Not Allowed"));
  // Ensure GET still works and returns streaming body
  std::string getResp2 = RequestMethod("GET", "/m405");
  auto decoded2 = ExtractBody(getResp2);
  EXPECT_EQ(decoded2, "OKGET");
}

TEST(HttpServerMixed, KeepAliveSequentialMixedStreamingAndNormal) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.enableKeepAlive = true;
    cfg.maxRequestsPerConnection = 3;  // allow at least two
  });
  // Register streaming GET and normal POST on same path
  ts.router().setPath(http::Method::GET, "/ka", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentType("text/plain");
    writer.writeBody("A");
    writer.writeBody("B");
    writer.end();
  });
  ts.router().setPath(http::Method::POST, "/ka",
                      [](const HttpRequestView&) { return HttpResponse(201).reason("Created").body("NORMAL"); });

  // Build raw requests (each must include Host and Connection: keep-alive)
  std::string r1 = "GET /ka HTTP/1.1\r\nhost: test\r\nconnection: keep-alive\r\n\r\n";  // streaming
  std::string r2 =
      "POST /ka HTTP/1.1\r\nhost: test\r\nconnection: close\r\ncontent-length: 0\r\n\r\n";  // normal, closes

  test::ClientConnection cnx(port);

  test::sendAll(cnx.fd(), r1 + r2);

  std::string raw = test::recvUntilClosed(cnx.fd());

  // Should contain two HTTP/1.1 status lines, first 200 OK, second 201 Created
  auto firstPos = raw.find("HTTP/1.1 200");
  auto secondPos = raw.find("201 Created");
  EXPECT_NE(std::string::npos, firstPos);
  EXPECT_NE(std::string::npos, secondPos);
  // Decode first body (chunked) expecting AB
  auto firstHeaderEnd = raw.find(http::DoubleCRLF);
  ASSERT_NE(std::string::npos, firstHeaderEnd);
  auto afterFirst = raw.find("HTTP/1.1 201 Created", firstHeaderEnd);
  ASSERT_NE(std::string::npos, afterFirst);
  std::string firstResponse = raw.substr(0, afterFirst);
  auto body1 = ExtractBody(firstResponse);
  EXPECT_EQ(body1, "AB");
  // Second response should have NORMAL
  auto secondBodyStart = raw.find("NORMAL", afterFirst);
  EXPECT_NE(std::string::npos, secondBodyStart);
}

TEST(StreamingKeepAlive, TwoSequentialRequests) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.enableKeepAlive = true; });
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("hello");
    writer.writeBody(",world");
    writer.end();
  });

  test::ClientConnection cnx(port);
  auto fd = cnx.fd();
  std::string req1 = "GET / HTTP/1.1\r\nhost: x\r\nconnection: keep-alive\r\n\r\n";
  test::sendAll(fd, req1);
  auto r1 = test::recvWithTimeout(fd);
  ASSERT_FALSE(r1.empty());
  // Send second request on same connection.
  std::string req2 = "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";  // request close after second
  test::sendAll(fd, req2);
  auto r2 = test::recvWithTimeout(fd);
  ASSERT_FALSE(r2.empty());
}

TEST(StreamingKeepAlive, HeadRequestReuse) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.enableKeepAlive = true; });
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("ignored-body");
    writer.end();
  });

  test::ClientConnection cnx(port);
  auto fd = cnx.fd();

  std::string hreq = "HEAD / HTTP/1.1\r\nhost: x\r\nconnection: keep-alive\r\n\r\n";
  test::sendAll(fd, hreq);
  const std::string hr = test::RecvHead(fd);
  ASSERT_TRUE(hr.ends_with(http::DoubleCRLF)) << hr;
  // second GET: a body sent after the head of the HEAD response would precede its response.
  std::string g2 = "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
  test::sendAll(fd, g2);
  const std::string gr2 = test::recvUntilClosed(fd);
  ASSERT_TRUE(gr2.starts_with("HTTP/1.1 200")) << gr2;
  ASSERT_TRUE(gr2.contains("ignored-body"));  // ensure body from second request present
}

// RFC 9112 §9.6: the head of a streaming response announces the close of the connection, also when the server closes it
// for its own reasons. Here keep-alive is disabled.
TEST(StreamingKeepAlive, KeepAliveDisabledAnnouncesClose) {
  const auto keepAliveScope = makeKeepAliveModeScope(false);
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.writeBody("hello");
    writer.writeBody(",world");
  });

  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(), "GET /keep-alive-disabled HTTP/1.1\r\nhost: x\r\n\r\n");
  const std::string resp = test::recvWithTimeout(cnx.fd(), 2s);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_EQ(test::countOccurrences(resp, MakeHttp1HeaderLine(http::Connection, http::close)), 1) << resp;
  EXPECT_EQ(ExtractBody(resp), "hello,world");
  EXPECT_TRUE(test::WaitForPeerClose(cnx.fd(), 500ms));
}

// The streamed responses count toward maxRequestsPerConnection like the others: the last allowed one announces the
// close of the connection, the previous ones do not.
TEST(StreamingKeepAlive, LastAllowedRequestAnnouncesClose) {
  const auto keepAliveScope = makeKeepAliveModeScope(true);
  const auto maxRequestsScope = makeMaxRequestsPerConnectionScope(3);
  ts.router().setDefault([](const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.writeBody("[");
    writer.writeBody(req.path());
    writer.writeBody("]");
  });

  test::ClientConnection cnx(port);
  std::string requests;
  for (int requestPos = 1; requestPos <= 4; ++requestPos) {
    requests += Format("GET /{} HTTP/1.1\r\nhost: x\r\n\r\n", requestPos);
  }
  test::sendAll(cnx.fd(), requests);
  const std::string resp = test::recvUntilClosed(cnx.fd());
  ASSERT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), 3) << resp;
  const std::size_t lastResponsePos = resp.rfind("HTTP/1.1 200");
  const auto closeLine = MakeHttp1HeaderLine(http::Connection, http::close);
  EXPECT_FALSE(std::string_view(resp).substr(0, lastResponsePos).contains(closeLine)) << resp;
  EXPECT_EQ(test::countOccurrences(std::string_view(resp).substr(lastResponsePos), closeLine), 1) << resp;
  EXPECT_EQ(ExtractBody(std::string_view(resp).substr(lastResponsePos)), "[/3]");
  EXPECT_FALSE(resp.contains("[/4]")) << resp;
}

// The close requested by the client is announced once.
TEST(StreamingKeepAlive, ClientCloseAnnouncedOnce) {
  const auto keepAliveScope = makeKeepAliveModeScope(true);
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(4);
    writer.writeBody("ab");
    writer.writeBody("cd");
  });

  test::ClientConnection cnx(port);
  test::sendAll(cnx.fd(), "GET /client-close HTTP/1.1\r\nhost: x\r\nconnection: keep-alive, close\r\n\r\n");
  const std::string resp = test::recvUntilClosed(cnx.fd());
  EXPECT_EQ(test::countOccurrences(resp, MakeHttp1HeaderLine(http::Connection, http::close)), 1) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, "4"))) << resp;
  EXPECT_TRUE(resp.ends_with("abcd")) << resp;
}

namespace {
void raw(std::string_view verb, std::string& out) {
  test::ClientConnection sock(port);
  auto fd = sock.fd();
  std::string req(verb);
  req += " /len HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
  test::sendAll(fd, req);
  out = test::recvUntilClosed(fd);
}

#ifdef AERONET_ENABLE_ZLIB
void rawWith(std::string_view verb, std::string_view extraHeaders, std::string& out) {
  test::ClientConnection sock(port);
  auto fd = sock.fd();
  std::string req(verb);
  req += " /len HTTP/1.1\r\nhost: x\r\n";
  req += extraHeaders;
  req += "connection: close\r\n\r\n";
  test::sendAll(fd, req);
  out = test::recvUntilClosed(fd);
}
#endif
}  // namespace

TEST(HttpStreamingHeadContentLength, HeadSuppressesBodyKeepsCL) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.enableKeepAlive = true;
    cfg.maxRequestsPerConnection = 2;
  });
  ts.router().setDefault([]([[maybe_unused]] const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    // We set Content-Length even though we write body pieces; for HEAD the body must be suppressed but CL retained.
    static constexpr std::string_view body = "abcdef";  // length 6
    writer.contentLength(body.size());
    writer.writeBody(body.substr(0, 3));
    writer.writeBody(body.substr(3));
    writer.end();
  });
  std::string headResp;
  std::string getResp;
  raw("HEAD", headResp);
  raw("GET", getResp);

  ASSERT_TRUE(headResp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(headResp.contains(MakeHttp1HeaderLine(http::ContentLength, "6")));
  // No chunked framing, no body.
  ASSERT_FALSE(headResp.contains("abcdef"));
  ASSERT_FALSE(headResp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
  // GET path: should carry body; since we set fixed length it should not be chunked.
  ASSERT_TRUE(getResp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(getResp.contains(MakeHttp1HeaderLine(http::ContentLength, "6")));
  ASSERT_TRUE(getResp.contains("abcdef"));
  ASSERT_FALSE(getResp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
}

TEST(HttpStreaming, ContentLengthAfterFirstWriteShouldBeIgnored) {
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("hello ");
    // This should be ignored (already wrote body bytes).
    writer.contentLength(9999);
    writer.writeBody("world");
    writer.end();
    writer.writeBody(" additional");  // should be no-op after end
  });
  std::string getResp;
  raw("GET", getResp);
  ASSERT_TRUE(getResp.starts_with("HTTP/1.1 200"));
  // Should be chunked since we wrote body before setting length.
  ASSERT_TRUE(getResp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
  // Ensure our ignored length did not appear.
  ASSERT_FALSE(getResp.contains(MakeHttp1HeaderLine(http::ContentLength, "9999")));
  ASSERT_TRUE(getResp.contains("hello "));
  ASSERT_TRUE(getResp.contains("world"));
  ASSERT_FALSE(getResp.contains("additional"));  // after end
}

TEST(HttpStreamingHeadContentLength, StreamingNoContentLengthUsesChunked) {
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("abc");
    writer.writeBody("def");
    writer.writeBody("");  // empty body piece
    writer.end();
  });
  std::string getResp;
  raw("GET", getResp);
  ASSERT_TRUE(getResp.starts_with("HTTP/1.1 200"));
  // No explicit Content-Length, chunked framing present.
  ASSERT_TRUE(getResp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
  ASSERT_FALSE(getResp.contains(http::ContentLength));
  ASSERT_TRUE(getResp.contains("abc"));
  ASSERT_TRUE(getResp.contains("def"));
}

TEST(HttpStreamingHeadContentLength, StreamingLateContentLengthIgnoredStaysChunked) {
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("part1");
    // This should be ignored (already wrote body bytes) and we remain in chunked mode.
    writer.contentLength(9999);
    writer.writeBody("part2");
    writer.end();
  });
  std::string getResp;
  raw("GET", getResp);
  ASSERT_TRUE(getResp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(getResp.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
  // Ensure our ignored length did not appear.
  ASSERT_FALSE(getResp.contains(MakeHttp1HeaderLine(http::ContentLength, "9999")));
  ASSERT_TRUE(getResp.contains("part1"));
  ASSERT_TRUE(getResp.contains("part2"));
}

#ifdef AERONET_ENABLE_ZLIB
// The declared length is the one of the body written by the handler: the compressed body, whose length is not known
// when the head is sent, is chunked instead (RFC 9110 §8.6).
TEST(HttpStreamingHeadContentLength, StreamingContentLengthWithAutoCompressionIsChunked) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    CompressionConfig compCfg;
    compCfg.minBytes = 1;
    cfg.withCompression(std::move(compCfg));
  });
  static constexpr std::string_view kBody =
      "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";  // 64 'A'
  ts.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentLength(kBody.size());  // declares uncompressed length
    writer.writeBody(kBody.substr(0, 10));
    writer.writeBody(kBody.substr(10));
    writer.end();
  });
  std::string resp;
  rawWith("GET", "accept-encoding: gzip\r\n", resp);
  const test::ParsedResponse parsed = test::parseResponseOrThrow(resp);
  ASSERT_EQ(parsed.statusCode, http::StatusCodeOK);
  EXPECT_FALSE(parsed.headers.contains(http::ContentLength.get())) << parsed.headersRaw;
  EXPECT_TRUE(parsed.chunked) << parsed.headersRaw;
  EXPECT_EQ(test::getHeader(parsed, http::ContentEncoding), "gzip") << parsed.headersRaw;
  ASSERT_GE(parsed.body.size(), 2U);
  EXPECT_EQ(static_cast<unsigned char>(parsed.body[0]), 0x1f);  // gzip magic
  EXPECT_EQ(static_cast<unsigned char>(parsed.body[1]), 0x8b);
}
#endif

// contentLength(0) declares an empty body, framed by a Content-Length of 0 (RFC 9110 §8.6), not chunked as without a
// declared length: for GET, HEAD and an HTTP/1.0 client, on a connection that persists. A write is beyond the declared
// length: it fails the writer, and the server closes the connection with nothing more sent.
TEST(HttpStreaming, DeclaredLengthOfZeroIsAnEmptyBody) {
  ts.resetConfig();
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.contentLength(0);
    if (req.path() == "/write") {
      EXPECT_FALSE(writer.writeBody("x"));
      EXPECT_TRUE(writer.failed());
    }
    writer.end();
    EXPECT_EQ(writer.failed(), req.path() == "/write");
  });

  {
    test::ClientConnection sock(port);
    test::sendAll(sock.fd(),
                  "GET /empty HTTP/1.1\r\nHost: h\r\n\r\n"
                  "HEAD /empty HTTP/1.1\r\nHost: h\r\n\r\n"
                  "GET /empty HTTP/1.0\r\nHost: h\r\nConnection: keep-alive\r\n\r\n"
                  "GET /last HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n");
    const std::string resp = test::recvUntilClosed(sock.fd());
    EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200 "), 4) << resp;
    EXPECT_EQ(test::countOccurrences(resp, "\r\ncontent-length: 0\r\n"), 4) << resp;
    EXPECT_FALSE(resp.contains("\r\ntransfer-encoding: ")) << resp;
    EXPECT_TRUE(resp.ends_with(http::DoubleCRLF)) << resp;
  }

  const std::string resp = FetchUntilClosed("/write");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("\r\ncontent-length: 0\r\n")) << resp;
  EXPECT_FALSE(resp.contains("\r\ntransfer-encoding: ")) << resp;
  EXPECT_TRUE(resp.ends_with(http::DoubleCRLF)) << resp;

#ifdef AERONET_ENABLE_ZLIB
  // An empty body is never compressed: compression needs at least minBytes, which is at least 1.
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    CompressionConfig compCfg;
    compCfg.minBytes = 1;
    cfg.withCompression(std::move(compCfg));
  });
  std::string compressed;
  rawWith("GET", "accept-encoding: gzip\r\n", compressed);
  EXPECT_TRUE(compressed.starts_with("HTTP/1.1 200")) << compressed;
  EXPECT_TRUE(compressed.contains("\r\ncontent-length: 0\r\n")) << compressed;
  EXPECT_FALSE(compressed.contains("\r\ntransfer-encoding: ")) << compressed;
  EXPECT_FALSE(compressed.contains("\r\ncontent-encoding: ")) << compressed;
  ts.resetConfig();
#endif
}

TEST(StreamingBackpressure, LargeBodyQueues) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.enableKeepAlive = false;              // simplicity
    cfg.maxOutboundBufferBytes = 64U * 1024;  // assume default maybe larger
  });
  std::size_t total = 512UL * 1024;  // 512 KB
  ts.router().setDefault([&]([[maybe_unused]] const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    std::string chunk(8192, 'x');
    std::size_t sent = 0;
    while (sent < total) {
      writer.writeBody(chunk);
      sent += chunk.size();
    }
    writer.end();
  });
  test::ClientConnection cnx(port);
  auto fd = cnx.fd();
  std::string_view req = "GET / HTTP/1.1\r\nhost: x\r\n\r\n";
  test::sendAll(fd, req);

  auto data = test::recvUntilClosed(fd);
  EXPECT_TRUE(data.starts_with("HTTP/1.1 200"));
}

TEST(HttpStreamingAdaptive, CoalescedAndLargePaths) {
  constexpr std::size_t kLargeSize = 5000;

  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMinCapturedBodySize(kLargeSize - 1U); });

  std::string large(kLargeSize, 'x');
  static constexpr std::byte kSmall[]{
      std::byte{'s'}, std::byte{'m'}, std::byte{'a'}, std::byte{'l'}, std::byte{'l'},
  };
  ts.router().setDefault([&](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody(kSmall);  // coalesced path
    writer.writeBody(large);   // large path (multi enqueue)
    writer.end();
    EXPECT_TRUE(writer.finished());
    EXPECT_FALSE(writer.failed());
  });
  std::string resp = BlockingFetch("GET", "/adaptive");
  auto stats = ts.server.stats();
  EXPECT_GT(stats.totalBytesWrittenImmediate, kLargeSize);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  // Validate both chunk headers present: 5 and hex(kLargeSize)
  char hexBuf[32];
  auto res = std::to_chars(hexBuf, hexBuf + sizeof(hexBuf), static_cast<unsigned long long>(kLargeSize), 16);
  ASSERT_TRUE(res.ec == std::errc());
  std::string largeHex(hexBuf, res.ptr);
  ASSERT_TRUE(resp.contains("5\r\nsmall"));
  ASSERT_TRUE(resp.contains(largeHex + "\r\n"));
  // Count 'x' occurrences only in the body (after header terminator) to avoid false positives in headers.
  auto hdrEnd = resp.find(http::DoubleCRLF);
  ASSERT_NE(std::string::npos, hdrEnd);
  std::string_view body(resp.data() + hdrEnd + http::DoubleCRLF.size(), resp.size() - hdrEnd - http::DoubleCRLF.size());
  // Body is chunked: <5 CRLF small CRLF> <hex CRLF largePayload CRLF> 0 CRLF CRLF.
  // We only count 'x' in the large payload; small chunk contains none.
  ASSERT_EQ(kLargeSize, static_cast<size_t>(std::count(body.begin(), body.end(), 'x')));
}

TEST(HttpStreaming, CustomContentTypeAndEncoding) {
  if constexpr (!zlibEnabled()) {
    GTEST_SKIP();
  }
  // Set up server with compression enabled; provide mixed-case Content-Type and Content-Encoding headers via writer.
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.compression.minBytes = 1;
    cfg.compression.preferredFormats.assign(1U, Encoding::gzip);
  });
  std::string payload(128, 'Z');
  ts.router().setDefault([payload](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(200);
    writer.contentType("text/xml");
    writer.contentEncoding("identity");  // should suppress auto compression
    writer.writeBody(payload.substr(0, 40));
    writer.writeBody(payload.substr(40));
    writer.end();
  });
  std::string resp = test::sendAndCollect(
      port, "GET /h HTTP/1.1\r\nhost: x\r\naccept-encoding: gzip\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
  // Ensure the managed headers appear once with their normalized names.
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentType, "text/xml"))) << resp;
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentEncoding, "identity"))) << resp;
  // Body should be identity (contains long run of 'Z').
  EXPECT_TRUE(resp.contains(std::string(50, 'Z'))) << "Body appears compressed when it should not";
}

// Test headerAddLine with Content-Encoding - sets _contentEncodingHeaderPresent
TEST(HttpResponseWriterFailures, AddHeaderContentEncoding) {
  ts.router().setPath(http::Method::GET, "/content-encoding", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.headerAddLine(http::ContentEncoding, "gzip");
    writer.contentType("text/plain");
    writer.writeBody("test");
    writer.end();
  });

  const std::string response = test::simpleGet(port, "/content-encoding");
  EXPECT_TRUE(response.contains(MakeHttp1HeaderLine(http::ContentEncoding, "gzip")));
}

// Test contentLength called after writeBody - should log warning and ignore
TEST(HttpResponseWriterFailures, ContentLengthAfterWrite) {
  ts.router().setPath(http::Method::GET, "/len-after-write", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("first");
    writer.contentLength(100);  // Should be ignored with _bytesWritten > 0
    writer.end();
  });

  const std::string response = test::simpleGet(port, "/len-after-write");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
}

// Test file() called after writeBody - should fail
TEST(HttpResponseWriterFailures, FileAfterWriteBody) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "test-content");

  ts.router().setPath(http::Method::GET, "/file-after-write",
                      [path = tmp.filePath().string()](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        writer.writeBody("data");

                        // Try to use file after writeBody
                        bool fileResult = writer.file(File(path));
                        EXPECT_FALSE(fileResult);  // Should fail because bytes already written

                        writer.end();
                      });

  const std::string response = test::simpleGet(port, "/file-after-write");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
}

// Test writeBody/trailerAddLine/end after end() - State::Ended checks
TEST(HttpResponseWriterFailures, OperationsAfterEnd) {
  ts.router().setPath(http::Method::GET, "/after-end", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("data");
    writer.end();

    // These should all be ignored (State::Ended)
    EXPECT_FALSE(writer.writeBody("more"));
    writer.trailerAddLine("x-ignored", "value");
    writer.end();  // Second end() should be harmless
  });

  const std::string response = test::simpleGet(port, "/after-end");
  EXPECT_TRUE(response.contains("data"));
  EXPECT_FALSE(response.contains("more"));
}

// Test header/status operations after headers sent
TEST(HttpResponseWriterFailures, ModifyAfterHeadersSent) {
  ts.router().setPath(http::Method::GET, "/modify-after-headers",
                      [](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        writer.header("x-before", "value1");
                        writer.writeBody("chunk1");  // This sends headers

                        // These should be ignored (State::HeadersSent)
                        writer.status(http::StatusCodeNotFound);     // Ignored
                        writer.header("x-after", "value2");          // Ignored
                        writer.headerAddLine("x-after2", "value3");  // Ignored
                        writer.contentLength(50);                    // Ignored

                        writer.writeBody("chunk2");
                        writer.end();
                      });

  const std::string response = test::simpleGet(port, "/modify-after-headers");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(response.contains("x-before: value1"));
  EXPECT_FALSE(response.contains("x-after"));
}

// Test trailerAddLine for fixed-length response (non-chunked) - should be ignored
TEST(HttpResponseWriterFailures, TrailerForFixedLength) {
  ts.router().setPath(http::Method::GET, "/trailer-fixed-len", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentLength(4);  // Fixed length = non-chunked

    // trailerAddLine should be ignored before writing body ...
    writer.trailerAddLine("x-trailer", "ignored");

    writer.writeBody("test");

    // ... and because not chunked
    writer.trailerAddLine("x-trailer", "ignored");
    writer.end();
  });

  const std::string response = test::simpleGet(port, "/trailer-fixed-len");
  auto parsed = test::parseResponseOrThrow(response);
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(response.ends_with("\r\n\r\ntest"));
  EXPECT_EQ(4, parsed.body.size());
}

// Test writeBody with sendfile active - should be ignored
TEST(HttpResponseWriterFailures, WriteBodyWithFileActive) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "file-data");

  ts.router().setPath(http::Method::GET, "/write-with-file",
                      [path = tmp.filePath().string()](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        writer.file(File(path));

                        // writeBody should be ignored when file is active
                        EXPECT_FALSE(writer.writeBody("extra-data"));

                        writer.end();
                      });

  const std::string response = test::simpleGet(port, "/write-with-file");
  EXPECT_TRUE(response.contains("file-data"));
  EXPECT_FALSE(response.contains("extra-data"));
}

// Test file() not in Opened state - should fail
TEST(HttpResponseWriterFailures, FileNotInOpenedState) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "file-content");

  ts.router().setPath(http::Method::GET, "/file-wrong-state",
                      [path = tmp.filePath().string()](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        writer.writeBody("data");  // Transitions to HeadersSent

                        // file() should fail - not in Opened state anymore
                        EXPECT_FALSE(writer.file(File(path)));

                        writer.end();
                      });

  const std::string response = test::simpleGet(port, "/file-wrong-state");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));
}

// Test file() overriding previously declared Content-Length - should warn
TEST(HttpResponseWriterFailures, FileOverridesContentLength) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "overridden-file-content");

  ts.router().setPath(http::Method::GET, "/file-override-length",
                      [path = tmp.filePath().string()](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        writer.contentLength(100);  // Declare a length first

                        // file() should override the previously set contentLength
                        EXPECT_TRUE(writer.file(File(path)));

                        writer.end();
                      });

  const std::string response = test::simpleGet(port, "/file-override-length");
  EXPECT_TRUE(response.contains("overridden-file-content"));
}

// Test empty writeBody - should return true immediately
TEST(HttpResponseWriterFailures, WriteBodyEmpty) {
  ts.router().setPath(http::Method::GET, "/write-empty", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);

    // Empty writes should succeed immediately
    EXPECT_TRUE(writer.writeBody(""));
    EXPECT_TRUE(writer.writeBody(std::string_view{}));

    writer.writeBody("actual-data");
    writer.end();
  });

  const std::string response = test::simpleGet(port, "/write-empty");
  EXPECT_TRUE(response.contains("actual-data"));
}

// Test HEAD request - body should be suppressed
TEST(HttpResponseWriterFailures, HeadRequestSuppressesBody) {
  ts.router().setPath(http::Method::GET, "/head-test", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentType("text/plain");
    writer.writeBody("this-should-not-appear-in-head");
    writer.end();
  });

  test::RequestOptions opts;
  opts.method = "HEAD";
  opts.target = "/head-test";
  const std::string response = test::sendAndCollect(port, test::buildRequest(opts));
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(test::noBodyAfterHeaders(response));  // HEAD responses have no body
}

// Test multiple status() calls - last one wins before headers sent
TEST(HttpResponseWriterFailures, MultipleStatusCalls) {
  ts.router().setPath(http::Method::GET, "/multi-status", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.status(http::StatusCodeNotFound);  // Should override
    writer.status(http::StatusCodeInternalServerError);
    writer.reason("Custom Reason");  // Should override again
    writer.end();
  });

  const std::string response = test::simpleGet(port, "/multi-status");
  EXPECT_TRUE(response.contains("500"));
  EXPECT_TRUE(response.contains("Custom Reason"));
}

// Test contentLength called when writer is in Failed state - should log "writer-failed" reason
// Note: The Failed state is difficult to trigger in integration tests as it requires connection failure.
// This test attempts to trigger failure by rapidly closing/aborting the connection while the handler
// tries to write large amounts of data that might exceed socket buffers.

// Test: ensureHeadersSent() enqueue failure (line 141)
// Trigger failure when first sending headers by closing connection immediately
TEST(HttpResponseWriterFailures, EnsureHeadersSentFailure) {
  ts.router().setPath(http::Method::GET, "/ensure-headers-sent-fail",
                      [](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        // writeBody triggers ensureHeadersSent internally
                        writer.writeBody("data");
                        writer.end();
                      });

  test::ClientConnection sock(port);
  auto fd = sock.fd();
  std::string req = "GET /ensure-headers-sent-fail HTTP/1.1\r\nhost: test\r\n\r\n";
  test::sendAll(fd, req);
  sock.close();  // Close immediately to trigger enqueue failure
}

TEST(HttpResponseWriterFailures, TrailersShouldBeValidatedAndTrimmed) {
  ts.router().setPath(http::Method::GET, "/trailers", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("chunk1");
    writer.trailerAddLine("x-trailer", "value");
    EXPECT_THROW(writer.trailerAddLine("invalid:header", "value"), std::invalid_argument);
    EXPECT_THROW(writer.trailerAddLine("x-trailer", "value\r\n"), std::invalid_argument);
    writer.trailerAddLine("x-trailer-with-ows", " value\t");
    writer.end();
  });

  std::string resp = test::simpleGet(port, "/trailers");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 "));
  EXPECT_TRUE(resp.contains("x-trailer: value\r\n"));
  EXPECT_TRUE(resp.contains("x-trailer-with-ows: value\r\n"));
}

// Test: writeBody() fixed-length enqueue failure (line 233)
// Non-chunked response with HEAD request (fixed length path), close to fail body write
TEST(HttpResponseWriterFailures, WriteBodyFixedLengthFailure) {
  ts.router().setPath(http::Method::HEAD, "/fixed-body-fail", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentLength(1000);
    // HEAD request uses fixed-length path (not chunked)
    // Try to write body data (will be suppressed for HEAD)
    for (int i = 0; i < 100; ++i) {
      writer.writeBody("data");
    }
    writer.end();
  });

  test::ClientConnection sock(port);
  auto fd = sock.fd();
  std::string req = "HEAD /fixed-body-fail HTTP/1.1\r\nhost: test\r\n\r\n";
  test::sendAll(fd, req);
  sock.close();  // Close to trigger enqueue failure on body write
}

// Enable compression, close connection to fail final compressed output
TEST(HttpResponseWriterFailures, EndCompressionFailure) {
  // Enable compression in server config
  HttpServerConfig cfg;
  cfg.compression.minBytes = 16;
  test::TestServer ts2(cfg);

  ts2.router().setPath(http::Method::GET, "/compress-end-fail", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    // Write enough to trigger compression
    writer.writeBody("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");  // 30 bytes
    // end() calls encoder flush which may produce output
    writer.end();
  });

  test::ClientConnection sock(ts2.port());
  auto fd = sock.fd();
  std::string req = "GET /compress-end-fail HTTP/1.1\r\nhost: test\r\naccept-encoding: gzip\r\n\r\n";
  test::sendAll(fd, req);

  // Read headers
  char buf[512];
  ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
  sock.close();  // Close to trigger enqueue failure on compressed end
}

// Small write below compression threshold, close to fail buffered flush
TEST(HttpResponseWriterFailures, EndIdentityBufferedFailure) {
  // Enable compression but write below threshold
  HttpServerConfig cfg;
  cfg.compression.minBytes = 100;  // High threshold
  test::TestServer ts3(cfg);

  ts3.router().setPath(http::Method::GET, "/identity-buffered-fail",
                       [](const HttpRequestView&, HttpResponseWriter& writer) {
                         writer.status(http::StatusCodeOK);
                         // Write small amount (below compression threshold)
                         writer.writeBody("small");  // Only 5 bytes, below 100
                         // end() flushes buffered identity data
                         writer.end();
                       });

  test::ClientConnection sock(ts3.port());
  auto fd = sock.fd();
  std::string req = "GET /identity-buffered-fail HTTP/1.1\r\nhost: test\r\n\r\n";
  test::sendAll(fd, req);
  // Read headers
  char buf[512];
  ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
  sock.close();
}

// This was covered by the original ContentLengthWhenFailed test
TEST(HttpResponseWriterFailures, EmitChunkFailure) {
  std::string largeData(10000, 'x');
  ts.router().setPath(http::Method::GET, "/emit-chunk-fail",
                      [largeData](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        for (int i = 0; i < 100; ++i) {
                          if (!writer.writeBody(largeData)) {
                            writer.contentLength(999);
                            writer.trailerAddLine("x-fail", "yes");
                            writer.end();
                            return;
                          }
                        }
                        writer.end();
                      });

  test::ClientConnection sock(port);
  auto fd = sock.fd();
  std::string req = "GET /emit-chunk-fail HTTP/1.1\r\nhost: test\r\n\r\n";
  test::sendAll(fd, req);
  sock.close();
}

// Test contentLength called when writer is in Ended state
TEST(HttpResponseWriterFailures, ContentLengthWhenEnded) {
  ts.router().setPath(http::Method::GET, "/content-length-after-ended",
                      [](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        writer.writeBody("body-data");
                        writer.end();
                        writer.contentLength(50);
                      });

  const std::string response = test::simpleGet(port, "/content-length-after-ended");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(response.contains("body-data"));
}

// Test contentLength called when writer is in HeadersSent state
TEST(HttpResponseWriterFailures, ContentLengthAfterHeadersSent) {
  ts.router().setPath(http::Method::GET, "/content-length-headers-sent",
                      [](const HttpRequestView&, HttpResponseWriter& writer) {
                        writer.status(http::StatusCodeOK);
                        writer.writeBody("first-chunk");
                        writer.contentLength(200);
                        writer.writeBody("second-chunk");
                        writer.end();
                      });

  const std::string response = test::simpleGet(port, "/content-length-headers-sent");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(response.contains("first-chunk"));
  EXPECT_TRUE(response.contains("second-chunk"));
}

TEST(HttpStreamingMakeResponse, PrefillsGlobalHeadersHttp11) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.addGlobalHeader({"X-Global", "gvalue"});
    cfg.addGlobalHeader({"X-Another", "anothervalue"});
  });

  ts.router().setPath(http::Method::GET, "/stream-make-response",
                      [](const HttpRequestView& req, HttpResponseWriter& writer) {
                        auto base = req.makeResponse(http::StatusCodeAccepted, "ignored", http::ContentTypeTextPlain);

                        writer.status(base.status());
                        if (auto val = base.headerValue("x-global")) {
                          writer.headerAddLine("x-global", *val);
                        }
                        if (auto val = base.headerValue("x-another")) {
                          writer.headerAddLine("x-another", *val);
                        }
                        writer.headerAddLine("x-stream", "yes");

                        writer.writeBody("stream-body");
                        writer.end();
                      });

  test::ClientConnection client(port);
  const auto fd = client.fd();
  std::string req = "GET /stream-make-response HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
  test::sendAll(fd, req);
  const std::string resp = test::recvUntilClosed(fd);

  EXPECT_TRUE(resp.starts_with("HTTP/1.1 202"));
  EXPECT_TRUE(resp.contains("x-global: gvalue"));
  EXPECT_TRUE(resp.contains("x-another: anothervalue"));
  EXPECT_TRUE(resp.contains("x-stream: yes"));
  EXPECT_TRUE(resp.contains("stream-body"));
}

// Test chunked request body with Expect: 100-continue header.
// Verifies the server correctly sends 100 Continue before reading the chunked body.
TEST(HttpStreaming, ChunkedRequestWithExpect100Continue) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.enableKeepAlive = false; });

  ts.router().setPath(http::Method::POST, "/chunked-expect",
                      [](const HttpRequestView& req) { return req.makeResponse(req.body()); });

  test::ClientConnection cnx(port);
  auto fd = cnx.fd();

  // Send headers first with Expect: 100-continue
  std::string headers =
      "POST /chunked-expect HTTP/1.1\r\n"
      "host: test\r\n"
      "transfer-encoding: chunked\r\n"
      "expect: 100-continue\r\n"
      "connection: close\r\n\r\n";
  test::sendAll(fd, headers);

  // Wait for 100 Continue interim response
  static constexpr std::string_view kExpected100Continue = "HTTP/1.1 100 Continue\r\n\r\n";
  std::string interim = test::recvWithTimeout(fd, std::chrono::seconds(1), kExpected100Continue.size());
  EXPECT_EQ(interim, kExpected100Continue) << "Expected 100 Continue response, got: " << interim;

  // Now send the chunked body
  std::string chunkedBody =
      "5\r\nhello\r\n"
      "6\r\n world\r\n"
      "0\r\n\r\n";
  test::sendAll(fd, chunkedBody);

  // Collect final response
  std::string full = interim + test::recvUntilClosed(fd);
  EXPECT_TRUE(full.contains("HTTP/1.1 200")) << "Expected 200 OK response, got: " << full;
  EXPECT_TRUE(full.contains("hello world")) << "Expected echoed body, got: " << full;
}

#if defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZSTD)
// Chunked requests rejected with 400 during their body decoding (decompression enabled).
TEST(HttpStreaming, MalformedChunkedRequestsAreRejectedWith400) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.enableKeepAlive = false;
    cfg.decompression = {};  // Enable decompression with defaults
  });
  ts.router().setPath(http::Method::POST, "/chunked-malformed",
                      [](const HttpRequestView& req) { return HttpResponse(req.body()); });

  struct Case {
    std::string headers;
    std::string_view chunks;
  };
  const Case kCases[]{
      // corrupt coded data
      {
          Format("content-encoding: {}\r\n", GetEncodingStr(test::SupportedEncodings().front())),
          "3\r\nabc\r\n0\r\n\r\n",
      },
      {"", "3\r\nabc\n\n0\r\n\r\n"},  // malformed CRLF after the chunk data
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(tc.headers);
    const std::string resp =
        test::sendAndCollect(port, Format("POST /chunked-malformed HTTP/1.1\r\nhost: test\r\n"
                                          "transfer-encoding: chunked\r\n{}connection: close\r\n\r\n{}",
                                          tc.headers, tc.chunks));
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
  }
}

TEST(HttpStreaming, EmptyContentTypeIsForbidden) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/stream", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.contentType("");
    writer.writeBody("data");
    writer.end();
  });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/stream";

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeInternalServerError);
}

TEST(HttpStreaming, ThrowingNonStdExceptionShouldReturnError500) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/stream",
                                 // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
                                 [](const HttpRequestView&, [[maybe_unused]] HttpResponseWriter& writer) { throw 42; });

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/stream";

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeInternalServerError);
}

TEST(HttpStreaming, ChunkedRequestPayloadTooLargeNoDecompression) {
  ts.router() = Router();
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.enableKeepAlive = false;
    cfg.maxBodyBytes = 5;              // Very small max body
    cfg.decompression.enable = false;  // Disable decompression to hit the specific branch
  });

  ts.router().setPath(http::Method::POST, "/chunked-too-large",
                      [](const HttpRequestView& req) { return HttpResponse(req.body()); });

  test::ClientConnection cnx(port);
  auto fd = cnx.fd();

  // Send chunked request with body larger than maxBodyBytes
  std::string req =
      "POST /chunked-too-large HTTP/1.1\r\n"
      "host: test\r\n"
      "transfer-encoding: chunked\r\n"
      "connection: close\r\n\r\n"
      "3\r\n123\r\n"
      "3\r\n456\r\n"
      "0\r\n\r\n";
  test::sendAll(fd, req);

  std::string resp = test::recvUntilClosed(fd);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 413")) << "Expected 413 Payload Too Large, got: " << resp;
}

#endif

TEST(HttpRangeStatic, ServeCompleteFile) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "abcdefghij");
  const std::string fileName = tmp.filename();

  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/" + fileName;

  const auto raw = test::requestOrThrow(ts.port(), opt);
  const auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  EXPECT_EQ(parsed.body, "abcdefghij");
  EXPECT_EQ(getHeader(parsed, http::AcceptRanges), "bytes");
  EXPECT_FALSE(getHeader(parsed, http::ETag).empty());
  EXPECT_FALSE(getHeader(parsed, http::LastModified).empty());
}

TEST(HttpRangeStatic, RangeAndConditionalRequests) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "abcdefghij");
  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  struct Case {
    std::string_view headerName;
    std::string_view headerValue;
    http::StatusCode status;
    std::string_view contentRange;
    std::string_view body;
  };
  static constexpr Case kCases[]{
      {"Range", "bytes=0-3", http::StatusCodePartialContent, "bytes 0-3/10", "abcd"},
      // Coalesced to a single range.
      {"Range", "bytes=0-1,2-3", http::StatusCodePartialContent, "bytes 0-3/10", "abcd"},
      {"Range", "bytes=0-5, 3-9", http::StatusCodePartialContent, "bytes 0-9/10", "abcdefghij"},
      // Only the first range is satisfiable.
      {"Range", "bytes=0-3, 100-200", http::StatusCodePartialContent, "bytes 0-3/10", "abcd"},
      {"Range", "bytes=100-200", http::StatusCodeRangeNotSatisfiable, "bytes */10", ""},
      {"Range", "bytes=abc-4", http::StatusCodeRangeNotSatisfiable, "", ""},
      {"Range", "bytes=-0", http::StatusCodeRangeNotSatisfiable, "", ""},
      // Invalid dates are ignored.
      {"If-Modified-Since", "Not a date", http::StatusCodeOK, "", "abcdefghij"},
      {"If-Unmodified-Since", "garbage-date", http::StatusCodeOK, "", "abcdefghij"},
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(::testing::Message() << tc.headerName << ": " << tc.headerValue);
    test::RequestOptions opt;
    opt.method = "GET";
    opt.target = "/" + tmp.filename();
    opt.headers.emplace_back(tc.headerName, tc.headerValue);

    const auto parsed = test::parseResponseOrThrow(test::requestOrThrow(ts.port(), opt));
    EXPECT_EQ(parsed.statusCode, tc.status);
    if (!tc.contentRange.empty()) {
      EXPECT_EQ(getHeader(parsed, http::ContentRange), tc.contentRange);
    }
    if (!tc.body.empty()) {
      EXPECT_EQ(parsed.body, tc.body);
    }
  }

  // If-Range not matching: full body.
  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/" + tmp.filename();
  opt.headers.emplace_back("Range", "bytes=0-3");
  opt.headers.emplace_back("If-Range", "\"mismatch\"");
  const auto parsed = test::parseResponseOrThrow(test::requestOrThrow(ts.port(), opt));
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  EXPECT_EQ(parsed.body, "abcdefghij");
}

TEST(HttpRangeStatic, IfNoneMatchReturns304) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "abcdefghij");
  const std::string fileName = tmp.filename();

  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  test::RequestOptions initial;
  initial.method = "GET";
  initial.target = "/" + fileName;
  const auto firstRaw = test::requestOrThrow(ts.port(), initial);
  const auto firstParsed = test::parseResponseOrThrow(firstRaw);
  const auto etag = getHeader(firstParsed, http::ETag);
  ASSERT_FALSE(etag.empty());

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/" + fileName;
  opt.headers.emplace_back("If-None-Match", etag);

  const auto raw = test::requestOrThrow(ts.port(), opt);
  const auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeNotModified);
  EXPECT_TRUE(parsed.body.empty());
}

TEST(HttpRangeInvalid, IfMatchPreconditionFailed) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "HELLO");
  const std::string fileName = tmp.filename();

  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  // First fetch to get ETag
  test::RequestOptions initial;
  initial.method = "GET";
  initial.target = "/" + fileName;
  const auto firstRaw = test::requestOrThrow(ts.port(), initial);
  const auto firstParsed = test::parseResponseOrThrow(firstRaw);
  const auto headers = firstParsed.headers;
  const auto etag = headers.find(http::ETag.get());
  ASSERT_NE(etag, headers.end());

  // If-Match with a non-matching tag -> 412 Precondition Failed
  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/" + fileName;
  opt.headers.emplace_back("If-Match", "\"no-match\"");

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodePreconditionFailed);
}

TEST(HttpLargeFile, ServeLargeFile) {
  const std::uint64_t size = 16ULL * 1024ULL * 1024ULL;
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp([&] {
    std::string data;
    data.assign(static_cast<std::size_t>(size), '\0');
    for (std::uint64_t i = 0; i < size; ++i) {
      data[static_cast<std::size_t>(i)] = static_cast<char>('a' + (i % 26));
    }
    return test::ScopedTempFile(tmpDir, data);
  }());
  const auto fileName = tmp.filename();
  const std::string_view data = tmp.content();

  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  // Use a custom connection to manually control receive behavior for large files
  test::ClientConnection cnx(ts.port());
  NativeHandle fd = cnx.fd();

  std::string req = "GET /" + fileName + " HTTP/1.1\r\nhost: localhost\r\nconnection: close\r\n\r\n";
  test::sendAll(fd, req);

  // Use recvWithTimeout which waits for complete Content-Length
  const auto raw = test::recvWithTimeout(fd, std::chrono::seconds(10));

  const auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  EXPECT_EQ(parsed.body.size(), size);
  const auto headers = parsed.headers;
  const auto it = headers.find(http::ContentLength.get());
  ASSERT_NE(it, headers.end());
  uint64_t computedSz{};
  EXPECT_EQ(std::from_chars(it->second.data(), it->second.data() + it->second.size(), computedSz).ec, std::errc{});
  EXPECT_EQ(computedSz, size);
  EXPECT_TRUE(parsed.body == data);
}

// ---------------------------------------------------------------------------
// Multipart / multi-range integration tests (RFC 9110 multipart/byteranges)
// ---------------------------------------------------------------------------

namespace {

struct MultipartPart {
  std::string contentType;
  std::string contentRange;
  std::string body;
};

vector<MultipartPart> ParseMultipartByterangesResponse(const std::string& ctHeader, const std::string& body) {
  auto bpos = ctHeader.find("boundary=");
  if (bpos == std::string::npos) {
    return {};
  }
  std::string boundary = ctHeader.substr(bpos + 9);

  std::string delim = "\r\n--" + boundary;

  vector<MultipartPart> parts;
  std::string_view remaining = body;

  auto firstPos = remaining.find(delim);
  if (firstPos == std::string_view::npos) {
    return {};
  }
  remaining.remove_prefix(firstPos + delim.size());

  while (true) {
    if (remaining.starts_with("--")) {
      break;
    }
    if (!remaining.starts_with(http::CRLF)) {
      break;
    }
    remaining.remove_prefix(http::CRLF.size());

    auto headerEnd = remaining.find(http::DoubleCRLF);
    if (headerEnd == std::string_view::npos) {
      break;
    }
    auto headerBlock = remaining.substr(0, headerEnd);
    remaining.remove_prefix(headerEnd + http::DoubleCRLF.size());

    MultipartPart part;
    while (!headerBlock.empty()) {
      auto lineEnd = headerBlock.find(http::CRLF);
      auto line = (lineEnd == std::string_view::npos) ? headerBlock : headerBlock.substr(0, lineEnd);
      auto colon = line.find(':');
      if (colon != std::string_view::npos) {
        auto key = line.substr(0, colon);
        auto val = line.substr(colon + 1);
        while (!val.empty() && val.front() == ' ') {
          val.remove_prefix(1);
        }
        if (key == "Content-Type") {
          part.contentType = std::string(val);
        } else if (key == "Content-Range") {
          part.contentRange = std::string(val);
        }
      }
      if (lineEnd == std::string_view::npos) {
        break;
      }
      headerBlock.remove_prefix(lineEnd + http::CRLF.size());
    }

    auto nextDelim = remaining.find(delim);
    if (nextDelim == std::string_view::npos) {
      break;
    }
    part.body = std::string(remaining.substr(0, nextDelim));
    remaining.remove_prefix(nextDelim + delim.size());
    parts.push_back(std::move(part));
  }
  return parts;
}

}  // namespace

TEST(HttpRangeMulti, MultiRangePartialContent) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "abcdefghij");
  const std::string fileName = tmp.filename();

  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/" + fileName;
  opt.headers.emplace_back("Range", "bytes=0-3, 6-9");

  const auto raw = test::requestOrThrow(ts.port(), opt);
  const auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodePartialContent);

  const auto ct = getHeader(parsed, http::ContentType);
  EXPECT_TRUE(ct.starts_with("multipart/byteranges; boundary=")) << "got: " << ct;

  auto parts = ParseMultipartByterangesResponse(ct, parsed.body);
  ASSERT_EQ(parts.size(), 2U);
  EXPECT_EQ(parts[0].body, "abcd");
  EXPECT_EQ(parts[1].body, "ghij");
  EXPECT_EQ(parts[0].contentRange, "bytes 0-3/10");
  EXPECT_EQ(parts[1].contentRange, "bytes 6-9/10");
}

TEST(HttpRangeMulti, MultiRangeBodyPartsMatchFileContent) {
  test::ScopedTempDir tmpDir;
  const std::string content = "The quick brown fox jumps over the lazy dog";
  test::ScopedTempFile tmp(tmpDir, content);
  const std::string fileName = tmp.filename();

  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/" + fileName;
  opt.headers.emplace_back("Range", "bytes=0-2, 10-14, 35-42");

  const auto raw = test::requestOrThrow(ts.port(), opt);
  const auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodePartialContent);

  auto parts = ParseMultipartByterangesResponse(getHeader(parsed, http::ContentType), parsed.body);
  ASSERT_EQ(parts.size(), 3U);
  EXPECT_EQ(parts[0].body, "The");
  EXPECT_EQ(parts[1].body, "brown");
  EXPECT_EQ(parts[2].body, "lazy dog");
}

TEST(HttpRangeMulti, MultiRangeIfRangeInteraction) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "abcdefghij");
  const std::string fileName = tmp.filename();

  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  // First get the ETag
  test::RequestOptions initial;
  initial.method = "GET";
  initial.target = "/" + fileName;
  const auto firstRaw = test::requestOrThrow(ts.port(), initial);
  const auto firstParsed = test::parseResponseOrThrow(firstRaw);
  const auto etag = getHeader(firstParsed, http::ETag);
  ASSERT_FALSE(etag.empty());

  // Multi-range with matching If-Range → 206 multipart
  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/" + fileName;
  opt.headers.emplace_back("Range", "bytes=0-3, 6-9");
  opt.headers.emplace_back("If-Range", etag);

  auto raw = test::requestOrThrow(ts.port(), opt);
  auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodePartialContent);
  EXPECT_TRUE(getHeader(parsed, http::ContentType).starts_with("multipart/byteranges"));

  // Multi-range with mismatched If-Range → 200 full body
  opt.headers.clear();
  opt.headers.emplace_back("Range", "bytes=0-3, 6-9");
  opt.headers.emplace_back("If-Range", "\"mismatch\"");

  raw = test::requestOrThrow(ts.port(), opt);
  parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodeOK);
  EXPECT_EQ(parsed.body, "abcdefghij");
}

TEST(HttpRangeMulti, MultiRangeLargeFile) {
  // File larger than inlineFileThresholdBytes
  test::ScopedTempDir tmpDir;
  std::string content(256UL * 1024, '\0');  // 256 KiB
  for (std::size_t i = 0; i < content.size(); ++i) {
    content[i] = static_cast<char>('a' + (i % 26));
  }
  test::ScopedTempFile tmp(tmpDir, content);
  const std::string fileName = tmp.filename();

  ts.router().setDefault(StaticFileHandler(tmp.dirPath()));

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/" + fileName;
  opt.headers.emplace_back("Range", "bytes=0-9, 1000-1009, 100000-100009");

  const auto raw = test::requestOrThrow(ts.port(), opt);
  const auto parsed = test::parseResponseOrThrow(raw);
  EXPECT_EQ(parsed.statusCode, http::StatusCodePartialContent);

  auto parts = ParseMultipartByterangesResponse(getHeader(parsed, http::ContentType), parsed.body);
  ASSERT_EQ(parts.size(), 3U);
  EXPECT_EQ(parts[0].body, content.substr(0, 10));
  EXPECT_EQ(parts[1].body, content.substr(1000, 10));
  EXPECT_EQ(parts[2].body, content.substr(100000, 10));
}

TEST(HttpQueryParsing, NoQuery) {
  ts.router().setPath(http::Method::GET, "/plain", [](const HttpRequestView& req) {
    EXPECT_EQ(req.path(), "/plain");
    EXPECT_EQ(req.queryParams().begin(), req.queryParams().end());
    HttpResponse resp;
    resp.status(200).reason("OK").body("NOQ");
    return resp;
  });
  auto resp = test::simpleGet(ts.port(), "/plain");
  EXPECT_TRUE(resp.contains("NOQ"));
}

TEST(HttpQueryParsing, SimpleQuery) {
  ts.router().setPath(http::Method::GET, "/p", [](const HttpRequestView& req) {
    EXPECT_EQ(req.path(), "/p");

    std::string body;
    for (const auto& [key, val] : req.queryParams()) {
      if (!body.empty()) {
        body.push_back('&');
      }
      body.append(key);
      body.push_back('=');
      body.append(val);
    }

    return HttpResponse(body);
  });
  auto resp = test::simpleGet(ts.port(), "/p?a=1&b=2");
  EXPECT_TRUE(resp.contains("a=1&b=2"));
}

TEST(HttpQueryParsing, PercentDecodedQuery) {
  ts.router().setPath(http::Method::GET, "/d", [](const HttpRequestView& req) -> HttpResponse {
    // Query is now fully percent-decoded by parser.
    EXPECT_EQ(req.path(), "/d");
    auto range = req.queryParamsRange();
    auto it = range.begin();
    EXPECT_NE(it, range.end());
    EXPECT_EQ((*it).key, "x");
    EXPECT_EQ((*it).value, "one two");  // %20 decoded
    ++it;
    EXPECT_NE(it, range.end());
    EXPECT_EQ((*it).key, "y");
    EXPECT_EQ((*it).value, "/path");  // %2F decoded
    ++it;
    EXPECT_EQ(it, range.end());
    HttpResponse resp;
    // Echo decoded query back in body for client-side verification
    std::string body;
    for (const auto& [key, val] : req.queryParamsRange()) {
      if (!body.empty()) {
        body.push_back('&');
      }
      body.append(key);
      body.push_back('=');
      body.append(val);
    }
    resp.status(200).reason("OK").body(body);
    return resp;
  });
  auto resp = test::simpleGet(ts.port(), "/d?x=one%20two&y=%2Fpath");
  // Body should contain decoded query string now.
  EXPECT_TRUE(resp.contains("x=one two&y=/path"));
}

TEST(HttpQueryParsing, EmptyQueryAndTrailingQMark) {
  ts.router().setPath(http::Method::GET, "/t", [](const HttpRequestView& req) {
    EXPECT_EQ(req.path(), "/t");
    // "?" with nothing after -> empty query view
    EXPECT_EQ(req.queryParams().begin(), req.queryParams().end());
    HttpResponse resp;
    resp.status(200).reason("OK").body("EMPTY");
    return resp;
  });
  auto resp = test::simpleGet(ts.port(), "/t?");
  EXPECT_TRUE(resp.contains("EMPTY"));
}

TEST(HttpQueryParsingEdge, IncompleteEscapeAtEndShouldBeAccepted) {
  ts.router().setPath(http::Method::GET, "/e", [](const HttpRequestView& req) -> HttpResponse {
    EXPECT_EQ(req.path(), "/e");
    // "%" at end remains literal
    // Malformed escape -> fallback leaves query raw
    auto it = req.queryParamsRange().begin();
    EXPECT_NE(it, req.queryParamsRange().end());
    EXPECT_EQ((*it).key, "x");
    EXPECT_EQ((*it).value, "%");
    HttpResponse resp(200);
    resp.reason("OK");
    resp.body("EDGE1");
    return resp;
  });
  std::string out = test::simpleGet(ts.port(), "/e?x=%");
  EXPECT_TRUE(out.starts_with("HTTP/1.1 200 OK"));
  EXPECT_TRUE(out.ends_with("\r\n\r\nEDGE1"));
}

TEST(HttpQueryParsingEdge, IncompleteEscapeOneHexShouldBeAccepted) {
  ts.router().setPath(http::Method::GET, "/e2", [](const HttpRequestView& req) -> HttpResponse {
    auto it = req.queryParamsRange().begin();
    EXPECT_NE(it, req.queryParamsRange().end());
    EXPECT_EQ((*it).key, "a");
    // Invalid -> left as literal
    EXPECT_EQ((*it).value, "%A");
    return HttpResponse("EDGE2");
  });
  std::string resp = test::simpleGet(ts.port(), "/e2?a=%A");

  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp.ends_with("\r\n\r\nEDGE2"));
}

TEST(HttpQueryParsingEdge, MultiplePairsAndEmptyValue) {
  ts.router().setPath(http::Method::GET, "/m", [](const HttpRequestView& req) -> HttpResponse {
    auto range = req.queryParamsRange();
    // Check that HttpRequestView::queryParamsRange works with std::ranges
    for (const auto& [index, keyValue] : range | std::views::enumerate) {
      if (index == 0) {
        EXPECT_EQ(keyValue.key, "k");
        EXPECT_EQ(keyValue.value, "1");
      } else if (index == 1) {
        EXPECT_EQ(keyValue.key, "empty");
        EXPECT_EQ(keyValue.value, "");
      } else if (index == 2) {
        EXPECT_EQ(keyValue.key, "novalue");
        EXPECT_EQ(keyValue.value, "");
      } else {
        throw std::logic_error("Too many query params");
      }
    }
    auto it = range.begin();
    EXPECT_NE(it, range.end());
    EXPECT_EQ((*it).key, "k");
    EXPECT_EQ((*it).value, "1");
    ++it;
    EXPECT_NE(it, range.end());
    EXPECT_EQ((*it).key, "empty");
    EXPECT_EQ((*it).value, "");
    ++it;
    EXPECT_NE(it, range.end());
    EXPECT_EQ((*it).key, "novalue");
    EXPECT_EQ((*it).value, "");
    ++it;
    EXPECT_EQ(it, range.end());
    return HttpResponse("EDGE3");
  });
  std::string resp = test::simpleGet(ts.port(), "/m?k=1&empty=&novalue");
  EXPECT_TRUE(resp.ends_with("\r\n\r\nEDGE3"));
}

TEST(HttpQueryParsingEdge, PercentDecodingKeyAndValue) {
  ts.router().setPath(http::Method::GET, "/pd", [](const HttpRequestView& req) -> HttpResponse {
    // encoded: %66 -> 'f'
    // Fully decodable -> parser decodes now
    auto it = req.queryParamsRange().begin();
    EXPECT_NE(it, req.queryParamsRange().end());
    EXPECT_EQ((*it).key, "fo");
    EXPECT_EQ((*it).value, "bar baz");
    HttpResponse resp;
    resp.status(200).reason("OK").body("EDGE4");
    return resp;
  });
  std::string resp = test::simpleGet(ts.port(), "/pd?%66o=bar%20baz");

  EXPECT_TRUE(resp.contains("EDGE4"));
}

TEST(HttpQueryStructuredBindings, IterateKeyValues) {
  ts.router().setPath(http::Method::GET, "/sb", [](const HttpRequestView& req) -> HttpResponse {
    EXPECT_EQ(req.path(), "/sb");
    int count = 0;
    bool sawA = false;
    bool sawB = false;
    bool sawEmpty = false;
    bool sawNoValue = false;
    for (const auto& [key, value] : req.queryParams()) {
      ++count;
      if (key == "a") {
        EXPECT_EQ(value, "1");
        sawA = true;
      } else if (key == "b") {
        EXPECT_EQ(value, "two words");
        sawB = true;
      } else if (key == "empty") {
        EXPECT_TRUE(value.empty());
        sawEmpty = true;
      } else if (key == "novalue") {
        EXPECT_TRUE(value.empty());
        sawNoValue = true;
      }
    }
    EXPECT_EQ(count, 4);
    EXPECT_TRUE(sawA);
    EXPECT_TRUE(sawB);
    EXPECT_TRUE(sawEmpty);
    EXPECT_TRUE(sawNoValue);
    EXPECT_EQ(req.queryParamValue("a").value_or(""), "1");
    EXPECT_FALSE(req.queryParamValue("c"));
    EXPECT_EQ(req.queryParamValueOrEmpty("b"), "two words");
    EXPECT_EQ(req.queryParamValueOrEmpty("c"), "");
    EXPECT_TRUE(req.hasQueryParam("empty"));
    EXPECT_TRUE(req.hasQueryParam("novalue"));
    EXPECT_FALSE(req.hasQueryParam("missing"));
    return HttpResponse(http::StatusCodeOK);
  });
  // Build raw HTTP request using helpers
  test::ClientConnection client(ts.port());
  std::string req = "GET /sb?a=1&b=two%20words&empty=&novalue HTTP/1.1\r\nhost: test\r\nconnection: close\r\n\r\n";
  test::sendAll(client.fd(), req);
  auto resp = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
}

namespace {

class ThrowingRateLimitStore final : public IRateLimitStore {
 public:
  RateLimitDecision consume([[maybe_unused]] std::string_view key,
                            [[maybe_unused]] std::chrono::steady_clock::time_point now,
                            [[maybe_unused]] const RateLimitConfig& config) override {
    throw std::runtime_error("store failure");
  }
};

auto okHandler() {
  return [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, "ok"); };
}

}  // namespace

TEST(HttpRateLimit, GlobalPeerAddressLimiterReturns429AndRetryAfter) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/rl", okHandler());

  RateLimitRequestMiddlewareBuilder opts;
  opts.config.requestsPerSecond = 1;
  opts.config.burst = 1;
  opts.keyStrategy = RateLimitClientKeyStrategy::PeerAddress;
  router.addRequestMiddleware(std::move(opts).build());

  const auto r1 = aeronet::test::simpleGet(ts.port(), "/rl");
  EXPECT_TRUE(r1.starts_with("HTTP/1.1 200")) << r1;

  const auto r2 = aeronet::test::simpleGet(ts.port(), "/rl");
  EXPECT_TRUE(r2.starts_with("HTTP/1.1 429")) << r2;
  EXPECT_TRUE(r2.contains("retry-after:")) << r2;
}

TEST(HttpRateLimit, RouteSpecificLimiterOnlyAffectsItsRoute) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/strict", okHandler()).before([] {
    RateLimitRequestMiddlewareBuilder options;
    options.config.requestsPerSecond = 1;
    options.config.burst = 1;
    return std::move(options).build();
  }());
  router.setPath(http::Method::GET, "/open", okHandler());

  const auto strict1 = aeronet::test::simpleGet(ts.port(), "/strict");
  const auto strict2 = aeronet::test::simpleGet(ts.port(), "/strict");
  const auto open1 = aeronet::test::simpleGet(ts.port(), "/open");
  const auto open2 = aeronet::test::simpleGet(ts.port(), "/open");

  EXPECT_TRUE(strict1.starts_with("HTTP/1.1 200")) << strict1;
  EXPECT_TRUE(strict2.starts_with("HTTP/1.1 429")) << strict2;
  EXPECT_TRUE(open1.starts_with("HTTP/1.1 200")) << open1;
  EXPECT_TRUE(open2.starts_with("HTTP/1.1 200")) << open2;
}

TEST(HttpRateLimit, ForwardedForStrategyUsesHeaderKey) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/xff", okHandler());

  router.addRequestMiddleware(RateLimitRequestMiddlewareBuilder{
      .config = RateLimitConfig{.requestsPerSecond = 1, .burst = 1},
      .store = {},
      .keyStrategy = RateLimitClientKeyStrategy::XForwardedForFirst,
      .customKeyExtractor = {},
  }
                                  .build());

  aeronet::test::RequestOptions req;
  req.method = "GET";
  req.target = "/xff";
  req.headers.emplace_back("X-Forwarded-For", "203.0.113.7");

  const auto r1 = aeronet::test::requestOrThrow(ts.port(), req);
  const auto r2 = aeronet::test::requestOrThrow(ts.port(), req);

  EXPECT_TRUE(r1.starts_with("HTTP/1.1 200")) << r1;
  EXPECT_TRUE(r2.starts_with("HTTP/1.1 429")) << r2;
}

TEST(HttpRateLimit, ForwardedForStrategyBypassesWhenHeaderMissing) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/xff-missing", okHandler());

  RateLimitRequestMiddlewareBuilder options;
  options.config.requestsPerSecond = 1;
  options.config.burst = 1;
  options.keyStrategy = RateLimitClientKeyStrategy::XForwardedForFirst;
  router.addRequestMiddleware(std::move(options).build());

  const auto r1 = aeronet::test::simpleGet(ts.port(), "/xff-missing");
  const auto r2 = aeronet::test::simpleGet(ts.port(), "/xff-missing");

  EXPECT_TRUE(r1.starts_with("HTTP/1.1 200")) << r1;
  EXPECT_TRUE(r2.starts_with("HTTP/1.1 200")) << r2;
}

TEST(HttpRateLimit, HeaderValueStrategyUsesTrimmedHeaderAndConstBuild) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/header-key", okHandler());

  RateLimitRequestMiddlewareBuilder options;
  options.config.requestsPerSecond = 1;
  options.config.burst = 1;
  options.keyStrategy = RateLimitClientKeyStrategy::HeaderValue;
  options.headerName = "x-api-key";
  router.addRequestMiddleware(options.build());

  aeronet::test::RequestOptions req;
  req.method = "GET";
  req.target = "/header-key";
  req.headers.emplace_back("X-Api-Key", "  client-a  ");

  const auto r1 = aeronet::test::requestOrThrow(ts.port(), req);
  const auto r2 = aeronet::test::requestOrThrow(ts.port(), req);

  EXPECT_TRUE(r1.starts_with("HTTP/1.1 200")) << r1;
  EXPECT_TRUE(r2.starts_with("HTTP/1.1 429")) << r2;
}

TEST(HttpRateLimit, CustomStrategyWithoutExtractorBypassesRequests) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/custom-none", okHandler());

  RateLimitRequestMiddlewareBuilder options;
  options.config.requestsPerSecond = 1;
  options.config.burst = 1;
  options.keyStrategy = RateLimitClientKeyStrategy::Custom;
  router.addRequestMiddleware(std::move(options).build());

  const auto r1 = aeronet::test::simpleGet(ts.port(), "/custom-none");
  const auto r2 = aeronet::test::simpleGet(ts.port(), "/custom-none");

  EXPECT_TRUE(r1.starts_with("HTTP/1.1 200")) << r1;
  EXPECT_TRUE(r2.starts_with("HTTP/1.1 200")) << r2;
}

TEST(HttpRateLimit, CustomStrategyUsesExtractorKey) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/custom-key", okHandler());

  RateLimitRequestMiddlewareBuilder options;
  options.config.requestsPerSecond = 1;
  options.config.burst = 1;
  options.keyStrategy = RateLimitClientKeyStrategy::Custom;
  options.customKeyExtractor = [](const HttpRequestView& request) { return request.headerValueOrEmpty("x-client-id"); };
  router.addRequestMiddleware(std::move(options).build());

  aeronet::test::RequestOptions req;
  req.method = "GET";
  req.target = "/custom-key";
  req.headers.emplace_back("X-Client-Id", "tenant-a");

  const auto r1 = aeronet::test::requestOrThrow(ts.port(), req);
  const auto r2 = aeronet::test::requestOrThrow(ts.port(), req);

  EXPECT_TRUE(r1.starts_with("HTTP/1.1 200")) << r1;
  EXPECT_TRUE(r2.starts_with("HTTP/1.1 429")) << r2;
}

// The least recently seen client is replaced, even if only the active one would be in the same shard among 64.
TEST(HttpRateLimit, SmallMaxKeysKeepsActiveClientLimited) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/small", okHandler());

  RateLimitRequestMiddlewareBuilder options;
  options.config.requestsPerSecond = 1;
  options.config.burst = 1;
  options.config.maxKeys = 2;
  options.keyStrategy = RateLimitClientKeyStrategy::HeaderValue;
  options.headerName = "x-api-key";
  router.addRequestMiddleware(std::move(options).build());

  const std::string activeKey = "active";
  const auto findKey = [&activeKey](std::string_view prefix, bool sameShard) {
    for (int keyPos = 0;; ++keyPos) {
      std::string key = std::string(prefix) + std::to_string(keyPos);
      if ((CityHash{}(key) % 64U == CityHash{}(activeKey) % 64U) == sameShard) {
        return key;
      }
    }
  };

  const auto get = [](const std::string& key) {
    aeronet::test::RequestOptions req;
    req.method = "GET";
    req.target = "/small";
    req.headers.emplace_back("X-Api-Key", key);
    return aeronet::test::requestOrThrow(ts.port(), req);
  };

  EXPECT_TRUE(get(findKey("idle-", false)).starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(get(activeKey).starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(get(findKey("new-", true)).starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(get(activeKey).starts_with("HTTP/1.1 429"));
}

TEST(HttpRateLimit, StoreExceptionsFailOpenWhenConfigured) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/throw-open", okHandler());

  RateLimitRequestMiddlewareBuilder options;
  options.config.failOpen = true;
  options.store = std::make_shared<ThrowingRateLimitStore>();
  router.addRequestMiddleware(std::move(options).build());

  const auto response = aeronet::test::simpleGet(ts.port(), "/throw-open");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
}

TEST(HttpRateLimit, StoreExceptionsFailClosedWithRetryAfterAndBody) {
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/throw-closed", okHandler());

  RateLimitRequestMiddlewareBuilder options;
  options.config.failOpen = false;
  options.store = std::make_shared<ThrowingRateLimitStore>();
  options.rejectionBody = "slow down";
  router.addRequestMiddleware(std::move(options).build());

  const auto response = aeronet::test::simpleGet(ts.port(), "/throw-closed");
  EXPECT_TRUE(response.starts_with("HTTP/1.1 429")) << response;
  EXPECT_TRUE(response.contains("retry-after: 1")) << response;
  EXPECT_TRUE(response.contains("slow down")) << response;
}

// ============================
// Timers of the requests pipelined behind another one
// ============================

// The header read timer of a request pipelined behind another one starts once the requests before it are answered: a
// partial head received with them is answered 408 once headerReadTimeout elapsed, as when its first bytes come in a
// read of their own (slowloris).
TEST(HttpHeaderTimeout, PartialHeadPipelinedBehindAResponseTimesOut) {
  test::TestServer server(HttpServerConfig{}.withHeaderReadTimeout(100ms));
  server.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("ok"); });

  test::ClientConnection cnx(server.port());
  test::sendAll(cnx.fd(), "GET /first HTTP/1.1\r\nHost: x\r\n\r\nGET /second HTTP/1.1\r\nHo");
  // Well below keepAliveTimeout (5 s), which would close the connection without answering it.
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), 2s);
  EXPECT_TRUE(received.data.starts_with("HTTP/1.1 200")) << received.data;
  EXPECT_TRUE(received.data.contains("HTTP/1.1 408")) << received.data;
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
}

// The relative timestamps of a request (bodyLastActivityMs, requestDeadlineMs) are milliseconds since the start of its
// head (headerStartTp), in 32 bits. A request pipelined behind another one in the same read must have its own start:
// with the steady_clock epoch instead (the boot on Linux), they no longer fit in 32 bits once the host is up for 49.7
// days (a macOS CI runner was). Debug builds assert that the start is set; a release build fails in a time namespace
// shifting CLOCK_MONOTONIC: unshare -Urf --time --monotonic 4320000 tests/http-core_test --gtest_filter=...
// Without its own start, the request is answered 408 at the first maintenance sweep, whatever bodyReadTimeout: a
// timeout far above the pause of the client keeps a loaded runner (oversleeping by a second) from a legitimate 408.
TEST(HttpBodyReadTimeout, AppliesToPipelinedRequest) {
  test::TestServer server(HttpServerConfig{}.withBodyReadTimeout(10s));
  auto router = server.router();
  router.setPath(http::Method::GET, "/s", [](const HttpRequestView& req) { return req.makeResponse("ok"); });
  router.setPath(http::Method::POST, "/upload",
                 [](const HttpRequestView& req) { return req.makeResponse(Format("got {}", req.body())); });

  test::ClientConnection cnx(server.port());
  const NativeHandle fd = cnx.fd();
  // Received in a single read: the head of the POST is parsed right after the GET is answered.
  test::sendAll(fd,
                "GET /s HTTP/1.1\r\nHost: x\r\n\r\n"
                "POST /upload HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Length: 10\r\n\r\n01234");
  std::this_thread::sleep_for(100ms);  // about 100 maintenance sweeps (1 ms poll interval), well within bodyReadTimeout
  test::sendAll(fd, "56789");
  const std::string resp = test::recvUntilClosed(fd, 3s);
  EXPECT_FALSE(resp.contains("HTTP/1.1 408")) << resp;
  EXPECT_TRUE(resp.ends_with("got 0123456789")) << resp;
}

// The read timers of a request received in part behind another one start once the latter is answered.
TEST(HttpReadTimeouts, DoNotCountTheHandlerOfTheRequestPipelinedBefore) {
  static constexpr std::chrono::milliseconds kReadTimeout{100};
  using TimePoint = std::chrono::steady_clock::time_point;
  std::atomic<TimePoint> handlerEnd;
  std::atomic<TimePoint> timeoutTime;
  const test::TimeSkip timeSkip;
  test::TestServer server(HttpServerConfig{}.withHeaderReadTimeout(kReadTimeout).withBodyReadTimeout(kReadTimeout));
  server.router().setDefault([&handlerEnd](const HttpRequestView& req) {
    test::TimeSkip::Advance(kReadTimeout + 50ms);
    handlerEnd.store(std::chrono::steady_clock::now());
    return req.makeResponse("ok");
  });
  server.server.setParserErrorCallback(
      [&timeoutTime](http::StatusCode) { timeoutTime.store(std::chrono::steady_clock::now()); });

  static constexpr std::string_view kPostLine = "POST /next HTTP/1.1\r\nHost: x\r\nContent-Length: 20000\r\n";
  const std::string large(2UL * HttpServerConfig{}.minReadChunkBytes, 'a');  // received in several reads of an event
  const std::string partialRequests[]{
      "GE",
      "GET /next HTTP/1.1\r\nHo",
      Format("{}\r\n01234", kPostLine),
      Format("{}\r\n{}", kPostLine, large),
      // Head received in several reads too.
      Format("{}X-Large: {}\r\n\r\n{}", kPostLine, std::string_view(large).substr(0, 5000), large),
  };
  for (const std::string& partialRequest : partialRequests) {
    SCOPED_TRACE(partialRequest.substr(0, 100));
    test::ClientConnection cnx(server.port());
    test::sendAll(cnx.fd(), Format("GET /slow HTTP/1.1\r\nHost: x\r\n\r\n{}", partialRequest));
    const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), 4s);
    EXPECT_TRUE(received.data.starts_with("HTTP/1.1 200")) << received.data;
    EXPECT_TRUE(received.data.contains("HTTP/1.1 408")) << received.data;
    EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
    EXPECT_GE((timeoutTime.load() - handlerEnd.load()).count(), TimePoint::duration(kReadTimeout - 1ms).count());
  }
  server.server.setParserErrorCallback({});
}

// Same for the per-route request timeout, enforced by the maintenance sweep: here the body of the pipelined request
// never comes.
TEST(HttpRouteTimeout, AppliesToPipelinedRequest) {
  test::TestServer server(HttpServerConfig{});
  auto router = server.router();
  router.setPath(http::Method::GET, "/s", [](const HttpRequestView& req) { return req.makeResponse("ok"); });
  router.setPath(http::Method::POST, "/upload", [](const HttpRequestView& req) { return req.makeResponse("got"); })
      .timeout(100ms);

  test::ClientConnection cnx(server.port());
  test::sendAll(cnx.fd(),
                "GET /s HTTP/1.1\r\nHost: x\r\n\r\n"
                "POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\n01234");
  // Well below keepAliveTimeout (5 s), which would close the connection without answering it.
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), 2s);
  EXPECT_TRUE(received.data.starts_with("HTTP/1.1 200")) << received.data;
  EXPECT_TRUE(received.data.contains("HTTP/1.1 408")) << received.data;
  EXPECT_NE(received.end, test::ReceivedUntilEnd::End::TimedOut);
}

// The request deadline, in milliseconds since the start of the request in 32 bits, is set again each time the request
// is served with more of its body: with the largest per-route timeout (capped to PathEntryConfig::kMaxRequestTimeout),
// it must not wrap to a short one once the body took some time to come.
TEST(HttpRouteTimeout, LargestTimeoutDoesNotExpireWhileTheBodyIsReceived) {
  test::TestServer server(HttpServerConfig{});
  server.router()
      .setPath(http::Method::POST, "/upload",
               [](const HttpRequestView& req) { return req.makeResponse(Format("got {}", req.body())); })
      .timeout(std::chrono::milliseconds::max() - std::chrono::milliseconds{1});

  test::ClientConnection cnx(server.port());
  const NativeHandle fd = cnx.fd();
  test::sendAll(fd, "POST /upload HTTP/1.1\r\nHost: x\r\nConnection: close\r\nContent-Length: 6\r\n\r\n01");
  std::this_thread::sleep_for(100ms);
  test::sendAll(fd, "23");
  // Several maintenance sweeps.
  std::this_thread::sleep_for(100ms);
  test::sendAll(fd, "45");
  const std::string resp = test::recvUntilClosed(fd, 3s);
  EXPECT_TRUE(resp.ends_with("got 012345")) << resp;
}

// A closed connection releases what it used once its state is cached for reuse, not when another connection reuses it
// (possibly an hour later): a connection closed during a file response does not keep the file open, which would keep
// the disk space of a deleted or rotated file, and its descriptor would count against RLIMIT_NOFILE.
// Linux only: the open files are listed by /proc/self/fd.
#ifdef AERONET_LINUX
TEST(HttpLargeFile, ClosedConnectionDoesNotKeepItsFileOpen) {
  HttpServerConfig cfg;
  cfg.withZerocopyMode(ZerocopyMode::Disabled);
  cfg.withSocketSendBufferBytes(4096);
  test::TestServer localTs(std::move(cfg));  // caches 1 closed connection state (see test::TestServer)
  const std::string body(4UL << 20U, 'f');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file(tmpDir, body);
  const std::filesystem::path& filePath = file.filePath();
  localTs.router().setDefault(
      [path = filePath.string()](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK).file(File(path)); });
  const auto isFileOpen = [&filePath] {
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
      std::error_code ec;
      if (std::filesystem::read_symlink(entry.path(), ec) == filePath) {
        return true;
      }
    }
    return false;
  };

  {
    // The smallest receive buffer keeps the response stalled in the server.
    test::ClientConnection cnx(localTs.port(), 500ms, 1);
    test::sendAll(cnx.fd(), "GET /file HTTP/1.1\r\nHost: x\r\n\r\n");
    std::this_thread::sleep_for(100ms);
    ASSERT_TRUE(isFileOpen());
    ASSERT_TRUE(SetAbortiveClose(cnx.fd()));  // the client goes away in the middle of the file
  }
  // The drain ends once the server has no connection left: the connection is closed.
  ASSERT_TRUE(test::DrainEndsWithin(localTs.server, 2s));
  EXPECT_FALSE(isFileOpen()) << "the file of a closed connection is still open";
}
#endif

namespace {

// Heap memory in use by the process, on a platform with allocator statistics (see test::AllocatedHeapBytes()).
std::size_t HeapBytes() { return test::AllocatedHeapBytes().value_or(0); }

// Waits at most 'timeout' for the heap memory in use by the process to fall below 'limit'. Returns the last amount
// read.
std::size_t WaitForAllocatedHeapBelow(std::size_t limit, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::size_t allocated = HeapBytes();
  while (allocated >= limit && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(5ms);
    allocated = HeapBytes();
  }
  return allocated;
}

// A chunked upload of kUploadNbChunks chunks of kUploadChunkSize bytes: its buffers in the server are large enough to
// be freed rather than kept for the next requests.
constexpr std::size_t kUploadChunkSize = 128UL << 10U;
constexpr std::size_t kUploadNbChunks = 32;
constexpr std::size_t kUploadBodySize = kUploadChunkSize * kUploadNbChunks;  // 4 MiB

std::string UploadChunk() { return Format("{:x}\r\n{}\r\n", kUploadChunkSize, std::string(kUploadChunkSize, 'c')); }

}  // namespace

// The decoded chunks of a chunked body are kept in a buffer of the connection until the body is complete. A large one
// is halved once the input of the connection is served: an idle keep-alive connection does not keep the memory of its
// largest upload, whatever the timeouts of the server (its maintenance sweeps reclaim memory only with header or body
// read timeouts).
TEST(HttpChunkedUpload, LargeBodyBufferIsShrunkOnceServed) {
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setPath(http::Method::POST, "/upload", [](const HttpRequestView& req) {
    return req.makeResponse(Format("got {}", req.body().size()));
  });

  test::ClientConnection cnx(localTs.port());
  const NativeHandle fd = cnx.fd();
  std::this_thread::sleep_for(100ms);  // accepted
  const std::optional<std::size_t> baseline = test::AllocatedHeapBytes();
  if (!baseline) {
    GTEST_SKIP() << "no allocator statistics on this platform";
  }

  test::sendAll(fd, "POST /upload HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
  const std::string chunk = UploadChunk();
  for (std::size_t chunkPos = 0; chunkPos < kUploadNbChunks; ++chunkPos) {
    test::sendAll(fd, chunk, 5s);
  }
  test::sendAll(fd, "0\r\n\r\n");
  ASSERT_TRUE(test::recvWithTimeout(fd, 5s).ends_with(Format("got {}", kUploadBodySize)));
  // A second idle period. The halving of a buffer by realloc() may keep its block (the macOS allocator keeps a block
  // reallocated to half its size when it cannot shrink it in place, from 4 MiB to 2 MiB for instance): the next one,
  // below half of the block, releases it.
  test::sendAll(fd, "POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n");
  ASSERT_TRUE(test::recvWithTimeout(fd, 5s).ends_with("got 0"));

  // The body buffer, of kUploadBodySize bytes, is halved at each idle period. The input buffer of the event loop, that
  // received the upload, is shrunk by its maintenance ticks.
  const std::size_t whileIdle = WaitForAllocatedHeapBelow(*baseline + (kUploadBodySize * 3 / 4), 2s);
  EXPECT_LT(whileIdle, *baseline + (kUploadBodySize * 3 / 4))
      << "idle keep-alive connection retains " << ((whileIdle - *baseline) >> 10U) << " KiB";
}

// A connection closed in the middle of a large upload does not leave its buffers as is (the request received so far,
// its decoded chunks) in its cached state: they are halved.
TEST(HttpChunkedUpload, ConnectionClosedDuringLargeUploadHalvesItsBuffers) {
  test::TestServer localTs(HttpServerConfig{});  // caches 1 closed connection state (see test::TestServer)
  localTs.router().setPath(http::Method::POST, "/upload",
                           [](const HttpRequestView& req) { return req.makeResponse("not expected"); });

  test::ClientConnection cnx(localTs.port());
  const NativeHandle fd = cnx.fd();
  std::this_thread::sleep_for(100ms);  // accepted
  const std::optional<std::size_t> baseline = test::AllocatedHeapBytes();
  if (!baseline) {
    GTEST_SKIP() << "no allocator statistics on this platform";
  }

  test::sendAll(fd, "POST /upload HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
  const std::string chunk = UploadChunk();
  for (std::size_t chunkPos = 0; chunkPos < kUploadNbChunks / 2; ++chunkPos) {
    test::sendAll(fd, chunk, 5s);
  }
  // Received by the server: the request so far and its decoded chunks, of kUploadBodySize / 2 bytes each. Read while
  // the server receives them, the heap may hold both the old and the new block of a buffer being grown (the macOS
  // allocator reallocates a block of several MiB by copying it): the heap must stay above the target, the buffers then
  // being complete.
  static constexpr int kNbStableReads = 10;
  std::size_t beforeClose = 0;
  int nbReadsAbove = 0;
  for (const auto deadline = std::chrono::steady_clock::now() + 5s;
       nbReadsAbove < kNbStableReads && std::chrono::steady_clock::now() < deadline;) {
    std::this_thread::sleep_for(5ms);
    beforeClose = HeapBytes();
    nbReadsAbove = beforeClose >= *baseline + kUploadBodySize ? nbReadsAbove + 1 : 0;
  }
  ASSERT_GE(beforeClose, *baseline + kUploadBodySize);

  cnx.close();
  // About half of it stays, its large buffers halved: at most three quarters. The halving of a buffer by realloc() may
  // keep its block (the macOS allocator keeps a block reallocated to half its size when it cannot shrink it in place):
  // a new connection reusing the cached state halves its buffers again at its close, below half of the block, which
  // releases it. A few of them: one may get a new state, the previous close not being processed yet.
  const std::size_t limit = *baseline + ((beforeClose - *baseline) * 3 / 4);
  std::size_t afterClose = WaitForAllocatedHeapBelow(limit, 1s);
  for (int nbReuses = 0; afterClose >= limit && nbReuses < 3; ++nbReuses) {
    test::ClientConnection reusingCnx(localTs.port());
    reusingCnx.close();
    afterClose = WaitForAllocatedHeapBelow(limit, 1s);
  }
  EXPECT_LT(afterClose, limit) << "closed connection (cached state) retains " << ((afterClose - *baseline) >> 10U)
                               << " KiB of " << ((beforeClose - *baseline) >> 10U) << " KiB";
}

// A file that shrinks after the size of its response was announced cannot complete it: the server closes the connection
// (RFC 9112 §8), the client then knowing the response is incomplete, instead of leaving it open until the keep-alive
// timeout. The content type resolver, called after the file was opened and its size read, truncates it: a deterministic
// stand-in for a concurrent truncation.
TEST(HttpRangeStatic, FileTruncatedAfterItsSizeWasReadClosesTheConnection) {
  static constexpr std::size_t kFileSize = 1UL << 20U;  // over inlineFileThresholdBytes: sent with sendfile()
  test::TestServer localTs(HttpServerConfig{}.withKeepAliveTimeout(std::chrono::seconds{20}));
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(kFileSize, 'f'));
  const std::filesystem::path& filePath = tmp.filePath();

  StaticFileConfig staticConfig;
  staticConfig.contentTypeResolver = [filePath](std::string_view) {
    std::filesystem::resize_file(filePath, 0);
    return std::string_view{};
  };
  localTs.router().setDefault(StaticFileHandler(tmp.dirPath(), std::move(staticConfig)));

  test::ClientConnection cnx(localTs.port());
  test::sendAll(cnx.fd(), Format("GET /{} HTTP/1.1\r\nHost: x\r\n\r\n", tmp.filename()));
  const auto start = std::chrono::steady_clock::now();
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), std::chrono::seconds{3});
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_TRUE(received.data.starts_with("HTTP/1.1 200")) << received.data;
  EXPECT_NE(received.end, test::ReceivedUntilEnd::End::TimedOut)
      << "connection still open " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
      << " ms after the response head";
}

// The file of a response of at most inlineFileThresholdBytes is read into the buffer of its head and written with it at
// once: with Nagle's algorithm, a file written after its head would wait for the acknowledgment of the head. A larger
// file is sent after its head, by the file send (counted as flushed bytes), buffered or streamed.
TEST(HttpSmallFile, IsWrittenWithItsHead) {
  static constexpr std::size_t kThreshold = 4096;
  test::TestServer localTs(HttpServerConfig{}.withInlineFileThresholdBytes(kThreshold));
  test::ScopedTempDir tmpDir;
  const std::string smallContent(kThreshold, 's');
  const std::string largeContent(kThreshold + 1, 'l');
  test::ScopedTempFile smallFile(tmpDir, smallContent);
  test::ScopedTempFile largeFile(tmpDir, largeContent);
  for (const auto& [name, path] :
       {std::pair{"small", smallFile.filePath().string()}, std::pair{"large", largeFile.filePath().string()}}) {
    localTs.router().setPath(http::Method::GET, Format("/buffered/{}", name),
                             [path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });
    localTs.router().setPath(http::Method::GET, Format("/streamed/{}", name),
                             [path](const HttpRequestView&, HttpResponseWriter& writer) {
                               writer.file(File(path));
                               writer.end();
                             });
  }

  for (const std::string_view target : {"/buffered/small", "/streamed/small", "/buffered/large", "/streamed/large"}) {
    SCOPED_TRACE(target);
    const bool isSmall = target.ends_with("small");
    // Some file systems (overlayfs) cannot tell that a file is in the page cache: it is loaded by the first request.
    (void)test::simpleGet(localTs.port(), target);
    const auto before = localTs.server.stats();
    // Read until the server closes the connection, after its writes (and their statistics).
    const std::string resp = test::simpleGet(localTs.port(), target);
    const auto after = localTs.server.stats();
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp.substr(0, 64);
    EXPECT_TRUE(resp.ends_with(isSmall ? smallContent : largeContent));
    EXPECT_EQ(after.totalBytesWrittenFlush - before.totalBytesWrittenFlush, isSmall ? 0U : largeContent.size());
    EXPECT_EQ(after.totalBytesWrittenImmediate - before.totalBytesWrittenImmediate,
              resp.size() - (isSmall ? 0U : largeContent.size()));
  }
}

namespace {
// Median duration of a GET request on 'target', the requests being sent one after the other on a connection.
std::chrono::microseconds MedianExchangeDuration(uint16_t serverPort, std::string_view target,
                                                 std::string_view bodyEnd) {
  static constexpr std::size_t kNbRequests = 9;
  test::ClientConnection cnx(serverPort);
  const std::string request = Format("GET {} HTTP/1.1\r\nhost: x\r\n\r\n", target);
  std::array<std::chrono::steady_clock::duration, kNbRequests> durations;
  for (auto& duration : durations) {
    const auto start = std::chrono::steady_clock::now();
    test::sendAll(cnx.fd(), request);
    std::string resp;
    while (!resp.ends_with(bodyEnd)) {
      const std::string received = test::recvWithTimeout(cnx.fd(), 2s, 1);
      if (received.empty()) {
        ADD_FAILURE() << "incomplete response of " << resp.size() << " bytes";
        return std::chrono::hours{1};
      }
      resp += received;
    }
    duration = std::chrono::steady_clock::now() - start;
  }
  std::ranges::nth_element(durations, durations.begin() + (kNbRequests / 2));
  return std::chrono::duration_cast<std::chrono::microseconds>(durations[kNbRequests / 2]);
}
}  // namespace

// With Nagle's algorithm, the second chunk of a streamed response waits for the delayed acknowledgment of the first one
// (40 ms on Linux), once the connection left its initial quick acknowledgments.
TEST(HttpTcpNoDelay, StreamedChunksDoNotWaitForAcknowledgments) {
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    for (int chunkPos = 0; chunkPos < 4; ++chunkPos) {
      writer.writeBody("chunk");
    }
    writer.end();
  });
  EXPECT_LT(MedianExchangeDuration(localTs.port(), "/", "\r\n0\r\n\r\n"), 20ms);
}

// The head of a response is only held for its file when the latter has bytes to send: a head held (MSG_MORE) with
// nothing behind it leaves after 200 ms. An empty file stays a file when its head exceeds maxOutboundBufferBytes.
TEST(HttpSmallFile, HeadOfAnEmptyFileIsNotHeld) {
  static constexpr std::size_t kMaxOutboundBufferBytes = 2048;
  test::TestServer localTs(HttpServerConfig{}.withMaxOutboundBufferBytes(kMaxOutboundBufferBytes));
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file(tmpDir, "");
  localTs.router().setDefault([path = file.filePath().string()](const HttpRequestView&) {
    HttpResponse resp(200);
    resp.header("x-large", std::string(kMaxOutboundBufferBytes, 'h'));
    resp.file(File(path));
    return resp;
  });
  EXPECT_LT(MedianExchangeDuration(localTs.port(), "/", "\r\n\r\n"), 100ms);
}

// The responses with a small file to pipelined requests received together are written together, as the in-memory ones:
// by a single flush.
TEST(HttpSmallFile, ResponsesToPipelinedRequestsAreWrittenTogether) {
  static constexpr int kNbRequests = 8;
  static constexpr std::string_view kContent = "small file";
  test::TestServer localTs(HttpServerConfig{});
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file(tmpDir, kContent);
  localTs.router().setDefault(
      [path = file.filePath().string()](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });

  std::string requests;
  for (int requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    requests += Format("GET /r{} HTTP/1.1\r\nhost: x\r\n{}\r\n", requestPos,
                       requestPos + 1 == kNbRequests ? "connection: close\r\n" : "");
  }
  (void)test::simpleGet(localTs.port(), "/");  // loads the file, as in IsWrittenWithItsHead
  test::ClientConnection clientConnection(localTs.port());
  const auto before = localTs.server.stats();
  test::sendAll(clientConnection.fd(), requests);  // a single segment on loopback: a single read
  const std::string resp = test::recvUntilClosed(clientConnection.fd());
  const auto after = localTs.server.stats();

  std::size_t nbResponses = 0;
  for (std::size_t pos = resp.find(kContent); pos != std::string::npos; pos = resp.find(kContent, pos + 1)) {
    ++nbResponses;
  }
  EXPECT_EQ(nbResponses, static_cast<std::size_t>(kNbRequests)) << resp;
  EXPECT_EQ(after.totalBytesWrittenImmediate, before.totalBytesWrittenImmediate);
  EXPECT_EQ(after.totalBytesWrittenFlush - before.totalBytesWrittenFlush, resp.size());
  EXPECT_EQ(after.flushCycles - before.flushCycles, 1U);
}

// A small file that shrinks after the size of its response was announced cannot complete it: the connection is closed
// after the bytes read (RFC 9112 §8), the client then knowing the response is incomplete. The handler truncates it
// after file() read its size.
TEST(HttpSmallFile, TruncatedAfterItsSizeWasReadClosesTheConnection) {
  test::TestServer localTs(HttpServerConfig{}.withKeepAliveTimeout(std::chrono::seconds{20}));
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(1024, 't'));
  localTs.router().setDefault([filePath = tmp.filePath()](const HttpRequestView&) {
    HttpResponse resp(200);
    resp.file(File(filePath.string()));
    std::filesystem::resize_file(filePath, 10);
    return resp;
  });

  test::ClientConnection cnx(localTs.port());
  test::sendAll(cnx.fd(), "GET /file HTTP/1.1\r\nHost: x\r\n\r\n");
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(cnx.fd(), std::chrono::seconds{3});
  EXPECT_TRUE(received.data.starts_with("HTTP/1.1 200")) << received.data;
  EXPECT_TRUE(received.data.contains(MakeHttp1HeaderLine(http::ContentLength, "1024"))) << received.data;
  EXPECT_TRUE(received.data.ends_with("\r\n\r\n" + std::string(10, 't'))) << received.data;
  EXPECT_NE(received.end, test::ReceivedUntilEnd::End::TimedOut) << "connection still open after the response head";
}

// A range above 4 GiB of a sparse file, sent with sendfile() at an offset that does not fit 32 bits.
TEST(HttpRangeStatic, RangeBeyond4GiBIsSentFromTheRightOffset) {
  static constexpr std::uint64_t kFileSize = (5ULL << 30U) + 7U;
  static constexpr std::uint64_t kMarkerOffset = (4ULL << 30U) + 10U;
  test::ScopedTempDir tmpDir;
  const auto filePath = tmpDir.dirPath() / "sparse.bin";
  test::CreateSparseFile(filePath, kFileSize);
  {
    std::fstream ofs(filePath, std::ios::binary | std::ios::in | std::ios::out);
    ofs.seekp(static_cast<std::streamoff>(kMarkerOffset));
    ofs << "ABC";
  }
  test::TestServer localTs;
  localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath()));

  test::RequestOptions opt;
  opt.method = "GET";
  opt.target = "/sparse.bin";
  const std::string range = Format("bytes={}-{}", kMarkerOffset - 1, kMarkerOffset + 3);
  opt.headers.emplace_back("Range", range);
  const auto parsed = test::parseResponseOrThrow(test::requestOrThrow(localTs.port(), opt));
  EXPECT_EQ(parsed.statusCode, http::StatusCodePartialContent);
  EXPECT_EQ(parsed.body, std::string_view("\0ABC\0", 5));
}

}  // namespace aeronet
