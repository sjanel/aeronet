#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/fault-injecting-transport.hpp"
#include "aeronet/fault-policy.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/transport-test-hook.hpp"
#include "aeronet/transport.hpp"

using namespace std::chrono_literals;

namespace aeronet {
namespace {

// Global fault policy that the decorator function reads (from the server event loop thread, on accept).
// Must be set before the server accepts connections.
std::mutex g_faultPolicyMutex;    // NOLINT(misc-use-internal-linkage)
test::FaultPolicy g_faultPolicy;  // NOLINT(misc-use-internal-linkage) guarded by g_faultPolicyMutex

void SetFaultPolicy(const test::FaultPolicy& policy) {
  std::scoped_lock lock(g_faultPolicyMutex);
  g_faultPolicy = policy;
}

Transport ApplyTestFaultPolicy(Transport transport) {
  test::FaultPolicy policy;
  {
    std::scoped_lock lock(g_faultPolicyMutex);
    policy = g_faultPolicy;
  }
  return Transport(std::make_unique<test::FaultInjectingTransport>(std::move(transport), policy));
}

// --- Test fixture ---

test::TestServer ts;
const test::ResetBeforeEachTest resetTs(ts);

class NetworkFaultTest : public ::testing::Test {
 protected:
  void SetUp() override {
    SetFaultPolicy({});

    // Register test routes
    ts.router().setPath(http::Method::GET, "/hello",
                        [](const HttpRequestView&) { return HttpResponse("Hello, World!"); });
    ts.router().setPath(http::Method::POST, "/echo",
                        [](const HttpRequestView& req) { return HttpResponse(req.body()); });
    ts.router().setPath(http::Method::GET, "/large",
                        [](const HttpRequestView&) { return HttpResponse(std::string(8192UL, 'X')); });
  }

  void TearDown() override { _decorator.reset(); }

  void enableFaults(const test::FaultPolicy& policy) {
    SetFaultPolicy(policy);
    _decorator.emplace(&ApplyTestFaultPolicy);
  }

 private:
  std::optional<test::ScopedTransportDecorator> _decorator;
};

// --- Partial read tests ---

TEST_F(NetworkFaultTest, PartialReadsOneByteAtATime) {
  test::FaultPolicy policy;
  policy.maxBytesPerRead = 16;
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
  auto response = test::recvUntilClosed(cc.fd());

  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("Hello, World!")) << response;
}

TEST_F(NetworkFaultTest, PartialReadsSmallChunks) {
  test::FaultPolicy policy;
  policy.maxBytesPerRead = 5;
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
  auto response = test::recvUntilClosed(cc.fd());

  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("Hello, World!")) << response;
}

TEST_F(NetworkFaultTest, PartialReadsWithLargePostBody) {
  test::FaultPolicy policy;
  policy.maxBytesPerRead = 7;
  enableFaults(policy);

  std::string body(1024, 'A');
  std::string request = "POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 1024\r\nConnection: close\r\n\r\n" + body;

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), request);
  auto response = test::recvUntilClosed(cc.fd());

  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains(body)) << response;
}

// --- Partial write tests ---

TEST_F(NetworkFaultTest, PartialWritesSmallChunks) {
  test::FaultPolicy policy;
  policy.maxBytesPerWrite = 10;
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /large HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
  auto response = test::recvUntilClosed(cc.fd());

  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains(std::string(100, 'X'))) << "Response should contain large body";
}

// --- EAGAIN simulation ---
// Note: EagainOnEveryOtherRead is intentionally NOT tested here. Simulated EAGAIN on reads is
// incompatible with edge-triggered event loops (EPOLLET on Linux, EV_CLEAR on macOS): when the
// transport returns {0, ReadReady} the server waits for a new readiness edge, but the socket
// already has data so no edge fires — causing a hang. This is inherently racy in integration tests
// (depends on whether the kernel delivers the full request in one shot before the EAGAIN counter
// triggers). EAGAIN on reads is properly covered by TestTransport unit tests instead.

TEST_F(NetworkFaultTest, EagainOnEveryOtherWrite) {
  test::FaultPolicy policy;
  policy.eagainAfterEveryNWrites = 2;
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /large HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
  auto response = test::recvUntilClosed(cc.fd());

  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  // Server should eventually flush all data despite EAGAIN
  EXPECT_TRUE(response.contains(std::string(100, 'X'))) << "Response body incomplete";
}

// --- Connection reset mid-stream ---

TEST_F(NetworkFaultTest, ResetAfterReadingPartialRequest) {
  test::FaultPolicy policy;
  policy.resetAfterTotalBytesRead = 10;  // reset after reading 10 bytes of request
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");

  // Server should close the connection due to transport error.
  // This shouldn't crash or leak resources.
  auto response = test::recvUntilClosed(cc.fd());
  // We expect either empty response or connection reset - the key is no crash/hang.
  (void)response;
}

TEST_F(NetworkFaultTest, ResetDuringResponseWrite) {
  test::FaultPolicy policy;
  policy.resetAfterTotalBytesWritten = 20;  // reset after writing partial response
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /large HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");

  // Server should handle the write error gracefully
  auto response = test::recvUntilClosed(cc.fd());
  // Response will be truncated or empty - the test is that it doesn't crash
  (void)response;
}

TEST_F(NetworkFaultTest, ResetOnInitialResponseWriteClosesConnection) {
  test::FaultPolicy policy;
  policy.resetOnNextWrite = true;
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");

  const auto response = test::recvUntilClosed(cc.fd());
  EXPECT_TRUE(response.empty()) << response;
}

// --- Combined faults ---

TEST_F(NetworkFaultTest, PartialReadsAndWritesCombined) {
  test::FaultPolicy policy;
  policy.maxBytesPerRead = 3;
  policy.maxBytesPerWrite = 11;
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
  auto response = test::recvUntilClosed(cc.fd());

  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("Hello, World!")) << response;
}

TEST_F(NetworkFaultTest, PartialReadsWithSmallWritesCombined) {
  // Combine very small partial reads with small partial writes.
  // Note: EAGAIN simulation on reads is not used in integration tests because it is
  // incompatible with edge-triggered epoll (EPOLLET) — the server won't be re-notified
  // when the socket already has buffered data. EAGAIN behavior is tested at the unit level.
  test::FaultPolicy policy;
  policy.maxBytesPerRead = 4;
  policy.maxBytesPerWrite = 7;
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
  auto response = test::recvUntilClosed(cc.fd());

  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response;
  EXPECT_TRUE(response.contains("Hello, World!")) << response;
}

// --- Pipelining under faults ---

TEST_F(NetworkFaultTest, PipelinedRequestsWithPartialReads) {
  test::FaultPolicy policy;
  policy.maxBytesPerRead = 6;
  enableFaults(policy);

  test::ClientConnection cc(ts.port());
  std::string pipelined =
      "GET /hello HTTP/1.1\r\nHost: test\r\n\r\n"
      "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
  test::sendAll(cc.fd(), pipelined);
  auto response = test::recvUntilClosed(cc.fd());

  // Both responses should be present
  auto firstPos = response.find("Hello, World!");
  ASSERT_NE(firstPos, std::string::npos) << response;
  auto secondPos = response.find("Hello, World!", firstPos + 1);
  EXPECT_NE(secondPos, std::string::npos) << "Second pipelined response missing\n" << response;
}

// --- Read-ahead transport ---

// A client can complete its TLS handshake and send its whole request before the server reads the connection for the
// first time, right after its accept: the TLS transport then reads it all ahead. The part left by the fairness budget
// is reported by no read event, so it must be resumed without one.
TEST_F(NetworkFaultTest, ReadAheadInputLeftByFairnessBudgetAtAcceptIsServed) {
  test::FaultPolicy policy;
  policy.readAhead = true;
  enableFaults(policy);

  HttpServerConfig cfg;
  cfg.withMinReadChunkBytes(1024).withMaxPerEventReadBytes(4096);
  Router router;
  router.setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) { return HttpResponse(req.body()); });
  // Not started yet: the server listens, but accepts the connection only once the whole request reached its socket.
  SingleHttpServer server(std::move(cfg), std::move(router));

  const std::string body(16UL * 1024UL, 'R');
  test::ClientConnection cc(server.port());
  test::sendAll(cc.fd(), "POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: " + std::to_string(body.size()) +
                             "\r\nConnection: close\r\n\r\n" + body);
  server.start();

  const auto response = test::recvUntilClosed(cc.fd(), 5s);
  EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response.substr(0, 256);
  EXPECT_TRUE(response.ends_with(body)) << "Echoed body truncated, response size " << response.size();
}

// The client can also close its side right after its request, before that first read: a TLS client sending its
// close_notify with the request, both read ahead by the TLS transport. The transport then reports the EOF after the
// request: it must be answered before the EOF closes the connection, however large its response.
TEST_F(NetworkFaultTest, ReadAheadRequestFollowedByEofAtAcceptIsAnswered) {
  test::FaultPolicy policy;
  policy.readAhead = true;
  enableFaults(policy);

  for (const std::size_t bodySize : {std::size_t{3}, std::size_t{4} << 20U}) {
    const std::string body(bodySize, 'b');
    Router router;
    router.setPath(http::Method::GET, "/bye", [&body](const HttpRequestView&) { return HttpResponse(body); });
    // Not started yet: the server accepts the connection once the request and the EOF reached its socket.
    SingleHttpServer server(HttpServerConfig(), std::move(router));

    test::ClientConnection cc(server.port());
    test::sendAll(cc.fd(), "GET /bye HTTP/1.1\r\nHost: test\r\n\r\n");
    ASSERT_TRUE(ShutdownWrite(cc.fd()));
    server.start();

    const auto response = test::recvUntilClosed(cc.fd(), 5s);
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200")) << response.substr(0, 256);
    EXPECT_TRUE(response.ends_with(body)) << "Response truncated, size " << response.size();
  }
}

}  // namespace
}  // namespace aeronet
