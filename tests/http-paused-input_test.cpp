#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/router.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

using namespace std::chrono_literals;
using namespace aeronet;

// The HTTP/1.1 connections that the server does not read for now, on every platform: a level-triggered poller (Windows)
// reported what their clients did meanwhile at each poll, keeping the event loop busy.

namespace {

// What a client does while the server does not read its connection.
enum class ClientAction : uint8_t { SendsARequest, EndsItsSide, Resets };

constexpr std::string_view ToString(ClientAction action) {
  switch (action) {
    case ClientAction::SendsARequest:
      return "the client sends another request";
    case ClientAction::EndsItsSide:
      return "the client ends its side";
    default:
      return "the client resets its connection";
  }
}

constexpr ClientAction kClientActions[]{ClientAction::SendsARequest, ClientAction::EndsItsSide, ClientAction::Resets};

void Do(ClientAction action, test::ClientConnection& client) {
  switch (action) {
    case ClientAction::SendsARequest:
      test::sendAll(client.fd(), "GET /next HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
      break;
    case ClientAction::EndsItsSide:
      ASSERT_TRUE(ShutdownWrite(client.fd()));
      break;
    default:
      ASSERT_TRUE(SetAbortiveClose(client.fd()));
      client.close();
      break;
  }
}

template <class Predicate>
[[nodiscard]] bool WaitFor(const Predicate& predicate) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

void SetNextRoute(test::PollCountingServer& server) {
  server.router().setPath(http::Method::GET, "/next",
                          [](const HttpRequestView& req) { return req.makeResponse("next"); });
}

// Checks that the client receives the end of 'body', then the answer to its other request if it sent one, and that the
// connection closes.
void ExpectResponses(ClientAction action, const test::ClientConnection& client, std::string_view body) {
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(client.fd(), 5s);
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
  const std::size_t bodyPos = received.data.find("\r\n\r\n") + 4U;
  EXPECT_TRUE(std::string_view(received.data).substr(bodyPos).starts_with(body)) << received.data.size();
  EXPECT_EQ(received.data.ends_with("\r\n\r\nnext"), action == ClientAction::SendsARequest) << received.data.size();
}

}  // namespace

TEST(HttpPausedInput, SlowReaderDoesNotKeepTheEventLoopBusy) {
  const std::string body(16UL << 20U, 'b');  // more than what the socket buffers take
  for (const ClientAction action : kClientActions) {
    SCOPED_TRACE(ToString(action));
    test::PollCountingServer server;
    server.router().setPath(http::Method::GET, "/large",
                            [&body](const HttpRequestView&) { return HttpResponse(body); });
    SetNextRoute(server);

    test::ClientConnection client(server.port(), 5s, 64 * 1024);
    test::sendAll(client.fd(), "GET /large HTTP/1.1\r\nhost: x\r\n\r\n");
    ASSERT_TRUE(WaitFor([&server] { return server.server.stats().deferredWriteEvents != 0; }));
    ASSERT_NO_FATAL_FAILURE(Do(action, client));
    EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);

    if (action != ClientAction::Resets) {
      ExpectResponses(action, client, body);
    }
    EXPECT_TRUE(test::DrainEndsWithin(server.server, 2s));
  }
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
namespace {

// The deferred work of the route "/async", which runs until released.
class HeldWork {
 public:
  void addRoute(test::PollCountingServer& server) {
    server.router().setPath(http::Method::GET, "/async", [this](HttpRequestView& req) -> RequestTask<HttpResponse> {
      co_await req.deferWork([this] {
        _started.store(true, std::memory_order_release);
        return WaitFor([this] { return _released.load(std::memory_order_acquire); });
      });
      co_return HttpResponse("async");
    });
  }

  [[nodiscard]] bool waitUntilStarted() const {
    return WaitFor([this] { return _started.load(std::memory_order_acquire); });
  }

  void release() { _released.store(true, std::memory_order_release); }

 private:
  std::atomic<bool> _started{false};
  std::atomic<bool> _released{false};
};

}  // namespace

TEST(HttpPausedInput, AsyncHandlerDoesNotKeepTheEventLoopBusy) {
  for (const ClientAction action : kClientActions) {
    SCOPED_TRACE(ToString(action));
    HeldWork work;
    test::PollCountingServer server;
    work.addRoute(server);
    SetNextRoute(server);

    test::ClientConnection client(server.port(), 5s);
    test::sendAll(client.fd(), "GET /async HTTP/1.1\r\nhost: x\r\n\r\n");
    ASSERT_TRUE(work.waitUntilStarted());
    ASSERT_NO_FATAL_FAILURE(Do(action, client));
    EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);

    work.release();
    if (action != ClientAction::Resets) {
      ExpectResponses(action, client, "async");
    }
    EXPECT_TRUE(test::DrainEndsWithin(server.server, 2s));
  }
}

// The input left in the socket is discarded by the lingering close, which ends with it.
TEST(HttpPausedInput, IsReadAgainByALingeringClose) {
  HeldWork work;
  test::PollCountingServer server;
  work.addRoute(server);

  test::ClientConnection client(server.port(), 5s);
  test::sendAll(client.fd(), "GET /async HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(work.waitUntilStarted());
  test::sendAll(client.fd(), std::string(1000, 'u'));
  EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);

  work.release();
  EXPECT_TRUE(test::RecvUntilEnd(client.fd(), 5s).data.ends_with("\r\n\r\nasync"));
  test::sendAll(client.fd(), std::string(1000, 'u'));
  EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);
  client.close();
  EXPECT_TRUE(test::DrainEndsWithin(server.server, 2s));  // before lingeringCloseTimeout (5 s)
}

// A CONNECT request received meanwhile, with the first bytes of its tunnel.
TEST(HttpPausedInput, TunnelOpenedOnceItIsReadAgain) {
  HeldWork work;
  test::LoopbackPeer target;
  test::PollCountingServer server(HttpServerConfig{}.withConnectAllowlist({"127.0.0.1"}));
  work.addRoute(server);

  const test::ClientConnection client(server.port(), 5s);
  test::sendAll(client.fd(), "GET /async HTTP/1.1\r\nhost: x\r\n\r\n");
  ASSERT_TRUE(work.waitUntilStarted());
  const std::string authority = "127.0.0.1:" + std::to_string(target.port());
  test::sendAll(client.fd(), "CONNECT " + authority + " HTTP/1.1\r\nhost: " + authority + "\r\n\r\nfirst");
  EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);

  work.release();
  const NativeHandle targetFd = target.accept();
  EXPECT_EQ(test::recvWithTimeout(targetFd, 2000ms, 5), "first");
  test::sendAll(client.fd(), "second");
  EXPECT_EQ(test::recvWithTimeout(targetFd, 2000ms, 6), "second");
  test::sendAll(targetFd, "reply");
  std::string received;
  while (!received.ends_with("reply") && test::RecvAppend(client.fd(), received, 1024) > 0) {
  }
  EXPECT_TRUE(received.contains("\r\n\r\nasyncHTTP/1.1 200")) << received;
  EXPECT_TRUE(received.ends_with("\r\n\r\nreply")) << received;
  EXPECT_LT(server.countPolls(), test::PollCountingServer::kMaxIdlePolls);
}
#endif
