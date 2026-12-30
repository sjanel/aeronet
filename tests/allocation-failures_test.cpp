// Every allocation of the event loop serving a connection fails in turn: the server goes on, and a connection left open
// gets all its answers, whole.

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/log.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/socket.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/zerocopy-mode.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include <algorithm>

#include "aeronet/test-tls-helper.hpp"
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-endpoint.hpp"
#include "aeronet/websocket-handler.hpp"
#endif

#ifdef AERONET_ENABLE_HTTP2
#include <map>

#include "aeronet/http-header-view.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-connection.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-test-helpers.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#endif

#if AERONET_WANT_MALLOC_OVERRIDES
#include <malloc.h>
#include <nss.h>
#include <sys/uio.h>

namespace {
// Whether the file systems cannot tell which files are in the page cache, as overlayfs: they are loaded in the
// background.
std::atomic<bool> gUnknownLoadStates{false};
}  // namespace

// NOLINTNEXTLINE
extern "C" ssize_t preadv2(int fd, const struct iovec* iov, int iovcnt, off_t offset, int flags) {
  if (gUnknownLoadStates && (flags & RWF_NOWAIT) != 0) {
    errno = EOPNOTSUPP;
    return -1;
  }
  static const auto real =
      aeronet::test::ResolveNext<ssize_t (*)(int, const struct iovec*, int, off_t, int)>("preadv2");
  return real(fd, iov, iovcnt, offset, flags);
}

namespace aeronet {
namespace {

using namespace std::chrono_literals;
using namespace std::string_literals;

// Held while the failures are armed (possibly by deferred work) or disarmed.
std::mutex gInjectionLock;

// The allocations to fail in the current exchange, if any.
struct Injection {
  // A single malloc or realloc, or all the allocations until the end of the exchange.
  enum class Kind : std::uint8_t { Malloc, Realloc, All };

  static constexpr int kAll = std::numeric_limits<int>::max();

  // Fails the allocations following the next 'nbSuccesses' ones, once per exchange.
  void arm() {
    const std::scoped_lock lock(gInjectionLock);
    if (pending) {
      pending = false;
      armed = true;
      if (kind != Kind::Realloc) {
        test::FailNextMalloc(nbSuccesses, kind == Kind::All ? kAll : 1);
      }
      if (kind != Kind::Malloc) {
        test::FailNextRealloc(nbSuccesses, kind == Kind::All ? kAll : 1);
      }
    }
  }

  // Back to the allocations of the system. Returns whether some failed.
  bool disarm() {
    const std::scoped_lock lock(gInjectionLock);
    const auto hasFailed = [this](bool injected, int nbLeft) {
      return armed && injected && nbLeft != (kind == Kind::All ? kAll : 1);
    };
    const bool failed = hasFailed(kind != Kind::Realloc, test::g_malloc_failure_counter) ||
                        hasFailed(kind != Kind::Malloc, test::g_realloc_failure_counter);
    pending = false;
    armed = false;
    test::ResetToSysMalloc();
    test::ResetToSysRealloc();
    return failed;
  }

  int nbSuccesses{0};
  Kind kind{Kind::Malloc};
  bool pending{false};
  bool armed{false};
};

Injection gInjection;

// The requests of a client on a new connection, and what it expects from the server.
class Exchange {
 public:
  explicit Exchange(std::string requests = {}) : input(std::move(requests)) {}

  Exchange(const Exchange&) = delete;
  Exchange& operator=(const Exchange&) = delete;

  virtual ~Exchange() = default;

  // Whether 'received' holds as many answers as requests. Without allocation.
  [[nodiscard]] virtual bool complete(std::string_view received) const = 0;

  // Acts besides the client, between two iterations of the event loop. Without allocation.
  virtual void act() {}

  // The number of requests.
  [[nodiscard]] virtual std::size_t nbAnswers() const = 0;

  // Checks what the client received until the server closed the connection, or completely.
  // Returns the number of successful answers.
  virtual std::size_t check(std::string_view received, bool closed) = 0;

  std::string input;
};

struct Scenario {
  // Returns a new exchange, some of its allocations failing or not.
  std::function<std::unique_ptr<Exchange>(bool failing)> newExchange;
  // The bytes of the input sent first, the rest once they are served. All of it with 0.
  std::size_t splitPos{0};
  // The allocations fail from the first Injection::arm() of a handler (or of its deferred work), instead of from the
  // accept of the connection.
  bool fromHandler{false};
  // The allocations fail once the first request is answered, instead of from the accept of the connection.
  bool fromAnswer{false};
  // Completes the configuration of the server.
  void (*configure)(HttpServerConfig&){nullptr};
};

// Runs exchanges one after the other with a new server, whose event loop runs on this thread: the clients act between
// its iterations, so that the failing allocations are the ones of the server. Those of the exchange 'failingIdx' fail
// as set in gInjection. Returns whether one failed.
bool RunExchanges(Router router, const Scenario& scenario, int failingIdx) {
  static constexpr std::size_t kMaxReceived = std::size_t{4} << 20U;
  static const auto received = std::make_unique<char[]>(kMaxReceived);

  HttpServerConfig config;
  config.withPollInterval(1ms);
  // A connection left without answer is not closed before the deadline.
  config.withKeepAliveTimeout(1min);
  // The large responses wait for the socket.
  config.socketSendBufferBytes = 256U << 10U;
  if (scenario.configure != nullptr) {
    scenario.configure(config);
  }
  SingleHttpServer server(std::move(config), std::move(router));
  if (scenario.fromAnswer) {
    server.setMetricsCallback([](const RequestMetrics&) { gInjection.arm(); });
  }

  std::unique_ptr<Exchange> exchange;
  test::ClientConnection client;
  std::size_t nbSent = 0;
  std::size_t nbReceived = 0;
  int idx = -1;
  bool closed = false;
  bool failed = false;
  std::chrono::steady_clock::time_point deadline;

  // Sends the rest of the input, and receives what is available. Without allocation.
  const auto transfer = [&] {
    if (nbSent != exchange->input.size()) {
      const auto nbBytes = ::send(client.fd(), exchange->input.data() + nbSent, exchange->input.size() - nbSent,
                                  MSG_DONTWAIT | MSG_NOSIGNAL);
      nbSent += nbBytes > 0 ? static_cast<std::size_t>(nbBytes) : 0U;
    }
    ssize_t nbBytes;
    while ((nbBytes = ::recv(client.fd(), received.get() + nbReceived, kMaxReceived - nbReceived, MSG_DONTWAIT)) > 0) {
      nbReceived += static_cast<std::size_t>(nbBytes);
    }
    closed = nbBytes == 0 || !test::IsTransientRecvError(errno);
  };

  // Called between two iterations of the event loop. Returns true at the end.
  const auto step = [&] {
    if (!server.isRunning()) {
      return false;  // not started yet
    }
    if (client.fd() != kInvalidHandle) {
      transfer();
      exchange->act();
      const bool complete = exchange->complete(std::string_view(received.get(), nbReceived));
      if (closed || complete) {
        closed = !complete;
        client.close();  // the allocations of its close by the server fail as well
        return false;
      }
      if (std::chrono::steady_clock::now() < deadline) {
        return false;
      }
    }
    if (exchange) {
      const bool allocationFailed = gInjection.disarm();
      failed = failed || allocationFailed;
      EXPECT_TRUE(client.fd() == kInvalidHandle) << "missing answer";
      const std::size_t nbSuccesses = exchange->check(std::string_view(received.get(), nbReceived), closed);
      EXPECT_TRUE(allocationFailed || nbSuccesses == exchange->nbAnswers()) << nbSuccesses << " successful answers";
    }
    if (idx > failingIdx || testing::Test::HasFailure()) {
      return true;
    }
    ++idx;
    exchange = scenario.newExchange(idx == failingIdx);
    client = test::ClientConnection(server.port());
    // The thousands of connections of the sweeps would otherwise use up the ephemeral ports, in TIME_WAIT.
    EXPECT_TRUE(SetAbortiveClose(client.fd()));
    nbSent = scenario.splitPos == 0 ? exchange->input.size() : scenario.splitPos;
    nbReceived = 0;
    deadline = std::chrono::steady_clock::now() + 5s;
    EXPECT_EQ(::send(client.fd(), exchange->input.data(), nbSent, MSG_NOSIGNAL), static_cast<ssize_t>(nbSent));
    gInjection.pending = idx == failingIdx;
    if (!scenario.fromHandler && !scenario.fromAnswer) {
      gInjection.arm();
    }
    return false;
  };
  EXPECT_NO_THROW(server.runUntil(step));
  gInjection.disarm();
  return failed;
}

// Fails a later allocation in each exchange of 'scenario' until it allocates less than that: the first exchange of its
// server, or the second one. Each one is followed by an exchange without failure.
void SweepAllocationFailures(const Router& router, const Scenario& scenario) {
  const auto level = log::get_level();
  log::set_level(log::level::off);
  // Overwrites the freed memory: a buffer freed while it is still sent corrupts its answer.
  ::mallopt(M_PERTURB, 0x5A);
  int nbFailures = 0;
  for (const Injection::Kind kind : {Injection::Kind::Malloc, Injection::Kind::Realloc, Injection::Kind::All}) {
    for (const int failingIdx : {0, 1}) {
      gInjection = {};
      gInjection.kind = kind;
      SCOPED_TRACE("kind " + std::to_string(static_cast<int>(kind)) + " in the exchange " + std::to_string(failingIdx));
      while (RunExchanges(router, scenario, failingIdx) && !testing::Test::HasFailure()) {
        ++gInjection.nbSuccesses;
        ++nbFailures;
      }
      if (testing::Test::HasFailure()) {
        ADD_FAILURE() << "after " << gInjection.nbSuccesses << " successful allocations";
        break;
      }
    }
  }
  EXPECT_GT(nbFailures, 0);
  ::mallopt(M_PERTURB, 0);
  log::set_level(level);
}

// As SweepAllocationFailures(), with files read at once, then loaded in the background.
void SweepAllocationFailuresWithFiles(const Router& router, const Scenario& scenario) {
  for (const bool unknownLoadStates : {false, true}) {
    SCOPED_TRACE(unknownLoadStates ? "unknown load states" : "known load states");
    gUnknownLoadStates = unknownLoadStates;
    SweepAllocationFailures(router, scenario);
  }
  gUnknownLoadStates = false;
}

constexpr std::size_t kLargeBodySize = std::size_t{2} << 20U;
constexpr std::size_t kFileSize = std::size_t{30} << 10U;

std::string FileContent() {
  std::string content(kFileSize, 'f');
  return content;
}

[[maybe_unused]] std::string AsyncBody() {
  std::string body(4200, 'a');
  return body;
}

Router SweepRouter(const test::ScopedTempFile* pFile = nullptr) {
  Router router;
  router.setPath(http::Method::GET, "/plain", [](const HttpRequestView& req) { return req.makeResponse("plain"); });
  router.setPath(http::Method::GET, "/large",
                 [](const HttpRequestView&) { return HttpResponse(std::string(kLargeBodySize, 'l')); });
  router.setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) { return HttpResponse(req.body()); });
  router.setPath(http::Method::GET, "/stream", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.contentLength(6);
    writer.writeBody("str");
    writer.writeBody("eam");
    writer.end();
  });
  if (pFile != nullptr) {
    router.setPath(http::Method::GET, "/file", [path = pFile->filePath().string()](const HttpRequestView&) {
      return HttpResponse(200).file(File(path));
    });
  }
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  router.setPath(http::Method::GET, "/async", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const std::string body = co_await req.deferWork([] {
      std::string result = AsyncBody();
      gInjection.arm();
      return result;
    });
    // Larger than the buffers of the output: its write is interrupted in the middle.
    co_return std::move(HttpResponse(body).header("x-large", std::string(6000, 'h')));
  });
  // The thread of its deferred work has no memory left once the work completed.
  router.setPath(http::Method::GET, "/async-exhausted", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const std::string body = co_await req.deferWork([] {
      test::g_fail_thread_allocations = false;  // possibly raised by the previous work of this thread
      std::string result = AsyncBody();
      test::g_fail_thread_allocations = true;
      return result;
    });
    co_return HttpResponse(body);
  });
  router.setPath(http::Method::POST, "/async-body", [](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const std::string_view body = co_await req.bodyAwaitable();
    co_return HttpResponse(body);
  });
#endif
#ifdef AERONET_ENABLE_WEBSOCKET
  router.setWebSocket("/ws",
                      WebSocketEndpoint::WithFactory([](const HttpRequestView& /*req*/, std::string_view /*protocol*/) {
                        auto handler = std::make_unique<websocket::WebSocketHandler>();
                        websocket::WebSocketCallbacks callbacks;
                        callbacks.onMessage = [pHandler = handler.get()](std::span<const std::byte> payload, bool) {
                          pHandler->sendText({reinterpret_cast<const char*>(payload.data()), payload.size()});
                        };
                        handler->setCallbacks(std::move(callbacks));
                        return handler;
                      }));
#endif
  return router;
}

struct Http1Answer {
  int status{0};
  std::string_view body;
};

// Takes the first response of 'received' (status 0 if it is not whole).
Http1Answer NextAnswer(std::string_view& received) {
  static constexpr std::string_view kContentLength = "\r\ncontent-length: ";
  const std::size_t headEnd = received.find(http::DoubleCRLF);
  if (headEnd == std::string_view::npos || !received.starts_with("HTTP/1.1 ")) {
    return {};
  }
  const std::string_view head = received.substr(0, headEnd);
  std::size_t length = 0;
  if (const std::size_t pos = head.find(kContentLength); pos != std::string_view::npos) {
    std::from_chars(head.data() + pos + kContentLength.size(), head.data() + head.size(), length);
  }
  const std::size_t bodyPos = headEnd + http::DoubleCRLF.size();
  if (received.size() - bodyPos < length) {
    return {};
  }
  Http1Answer answer;
  std::from_chars(head.data() + std::string_view("HTTP/1.1 ").size(), head.data() + head.size(), answer.status);
  answer.body = received.substr(bodyPos, length);
  received.remove_prefix(bodyPos + length);
  return answer;
}

// Whether 'received' is the beginning of a response (possibly nothing), truncated by the close of the connection.
bool IsTruncatedResponse(std::string_view received) {
  static constexpr std::string_view kStart = "HTTP/1.1 ";
  return received.substr(0, kStart.size()) == kStart.substr(0, received.size()) && NextAnswer(received).status == 0;
}

// HTTP/1.1 requests, answered with 'bodies' in this order.
class Http1Exchange final : public Exchange {
 public:
  // The last request is answered with 'lastStatus'.
  Http1Exchange(std::string requests, std::vector<std::string> bodies, int lastStatus = 200)
      : Exchange(std::move(requests)), _bodies(std::move(bodies)), _lastStatus(lastStatus) {}

  [[nodiscard]] std::size_t nbAnswers() const override { return _bodies.size(); }

  [[nodiscard]] bool complete(std::string_view received) const override {
    for (std::size_t idx = 0; idx < _bodies.size(); ++idx) {
      if (NextAnswer(received).status == 0) {
        return false;
      }
    }
    return true;
  }

  std::size_t check(std::string_view received, bool closed) override {
    std::size_t nbSuccesses = 0;
    for (const std::string& body : _bodies) {
      const std::string_view rest = received;
      const Http1Answer answer = NextAnswer(received);
      if (answer.status == 0) {
        EXPECT_TRUE(closed && IsTruncatedResponse(rest)) << rest.substr(0, 512);
        const std::size_t bodyPos = rest.find(http::DoubleCRLF);
        if (bodyPos != std::string_view::npos && rest.starts_with("HTTP/1.1 200 ")) {
          EXPECT_TRUE(std::string_view(body).starts_with(rest.substr(bodyPos + http::DoubleCRLF.size())));
        }
        return nbSuccesses;
      }
      if (answer.status == (&body == &_bodies.back() ? _lastStatus : 200)) {
        EXPECT_TRUE(answer.body == body) << answer.body.substr(0, 512);
        ++nbSuccesses;
      } else {
        EXPECT_EQ(answer.status, 500) << rest.substr(0, 512);
      }
    }
    EXPECT_TRUE(received.empty()) << received.substr(0, 512);
    return nbSuccesses;
  }

 private:
  std::vector<std::string> _bodies;
  int _lastStatus;
};

std::string Get(std::string_view path) {
  return std::string("GET ").append(path).append(" HTTP/1.1\r\nHost: h\r\n\r\n");
}

std::string Post(std::string_view path, std::string_view body) {
  std::string request("POST ");
  request.append(path).append(" HTTP/1.1\r\nHost: h\r\nContent-Length: ").append(std::to_string(body.size()));
  return request.append("\r\n\r\n").append(body);
}

}  // namespace

TEST(AllocationFailuresTest, Http1PipelinedRequests) {
  const test::ScopedTempDir dir;
  const test::ScopedTempFile file(dir, FileContent());
  const std::string echoed(5000, 'e');
  const std::string chunked =
      "POST /echo HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\nx-t: v\r\n\r\n";
  const std::string requests =
      Get("/plain") + Post("/echo", echoed) + chunked + Get("/stream") + Get("/file") + Get("/large") + Get("/plain");
  const std::vector<std::string> bodies{
      "plain", echoed, "abcde", "stream", FileContent(), std::string(kLargeBodySize, 'l'), "plain",
  };
  SweepAllocationFailuresWithFiles(
      SweepRouter(&file), {.newExchange = [&](bool) { return std::make_unique<Http1Exchange>(requests, bodies); }});
}

// The buffers read by the kernel are kept until their sends complete.
TEST(AllocationFailuresTest, Http1ZerocopyResponses) {
  const std::vector<std::string> bodies{std::string(kLargeBodySize, 'l'), "plain", "plain"};
  SweepAllocationFailures(
      SweepRouter(), {
                         .newExchange =
                             [&](bool) {
                               return std::make_unique<Http1Exchange>(Get("/large") + Get("/plain") + Get("/plain"),
                                                                      bodies);
                             },
                         .configure = [](HttpServerConfig& config) { config.zerocopyMode = ZerocopyMode::Enabled; },
                     });
}

// The connection keeps its input and the state of the request between two reads.
TEST(AllocationFailuresTest, Http1RequestReceivedInTwoReads) {
  const std::string body(5000, 'e');
  const std::string request = Post("/echo", body);
  for (const std::size_t splitPos : {std::size_t{20}, request.size() - 100U}) {
    SweepAllocationFailures(SweepRouter(), {
                                               .newExchange =
                                                   [&](bool) {
                                                     return std::make_unique<Http1Exchange>(
                                                         request + Get("/plain"), std::vector{body, "plain"s});
                                                   },
                                               .splitPos = splitPos,
                                           });
  }
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(AllocationFailuresTest, Http1AsyncHandlerWaitingForItsBody) {
  const std::string body(5000, 'e');
  const std::string request = Post("/async-body", body);
  SweepAllocationFailures(SweepRouter(), {
                                             .newExchange =
                                                 [&](bool) {
                                                   return std::make_unique<Http1Exchange>(request + Get("/plain"),
                                                                                          std::vector{body, "plain"s});
                                                 },
                                             .splitPos = request.size() - 100U,
                                         });
}

TEST(AllocationFailuresTest, Http1ResponseOfDeferredWork) {
  SweepAllocationFailures(SweepRouter(), {
                                             .newExchange =
                                                 [](bool) {
                                                   return std::make_unique<Http1Exchange>(
                                                       Get("/plain") + Get("/async") + Get("/plain"),
                                                       std::vector{"plain"s, AsyncBody(), "plain"s});
                                                 },
                                             .fromHandler = true,
                                         });
}

// Resuming a coroutine takes no memory from the thread of its deferred work.
TEST(AllocationFailuresTest, Http1DeferredWorkEndingWithoutMemory) {
  RunExchanges(SweepRouter(),
               {
                   .newExchange =
                       [](bool) {
                         return std::make_unique<Http1Exchange>(
                             Get("/plain") + Get("/async-exhausted") + Get("/async-exhausted") + Get("/plain"),
                             std::vector{"plain"s, AsyncBody(), AsyncBody(), "plain"s});
                       },
               },
               0);
}
#endif

#ifdef AERONET_ENABLE_HTTP2
namespace {

using http2::ErrorCode;
using http2::Http2Connection;

using PathsAndBodies = std::vector<std::pair<std::string, std::string>>;

// GET requests of an HTTP/2 client with prior knowledge, on the streams 1, 3, 5...
class Http2Exchange : public Exchange {
 public:
  explicit Http2Exchange(const PathsAndBodies& pathsAndBodies = {}) : _client(_config, false), _sink(_client) {
    _client.sendClientPreface();
    for (const auto& [path, body] : pathsAndBodies) {
      addRequest(path, body);
    }
    _sink.onHeadersDecodedFn = [this](uint32_t id, const SvToSvMap& headers, bool endStream) {
      _answers[id].status = headers.find(":status")->second;
      _answers[id].ended = endStream;
    };
    _sink.onDataFn = [this](uint32_t id, std::span<const std::byte> data, bool endStream) {
      _answers[id].body.append(reinterpret_cast<const char*>(data.data()), data.size());
      _answers[id].ended = endStream;
    };
    _sink.onStreamResetFn = [this](uint32_t id, ErrorCode) { _answers[id].reset = true; };
  }

  // Requests 'path', answered with 'body'.
  void addRequest(std::string_view path, std::string body) {
    send({{":method", "GET"}, {":scheme", "http"}, {":authority", "h"}, {":path", path}}, {}, std::move(body));
  }

  // Opens a tunnel to 'target', which sends 'data' back, unless the answer is not 200.
  void addTunnel(std::string_view target, std::string_view data, std::string_view status = "200") {
    send({{":method", "CONNECT"}, {":authority", target}}, data,
         status == "200" ? std::string(data) : "Unable to connect to CONNECT target");
    _answers.rbegin()->second.expectedStatus = status;
  }

  [[nodiscard]] std::size_t nbAnswers() const override { return _answers.size(); }

  [[nodiscard]] bool complete(std::string_view received) const override {
    uint64_t endedStreams = 0;
    while (received.size() >= http2::FrameHeader::kSize) {
      const http2::FrameHeader header = http2::ParseFrameHeader(std::as_bytes(std::span<const char>(received)));
      const std::size_t size = http2::FrameHeader::kSize + header.length();
      if (received.size() < size) {
        break;
      }
      const bool endStream = (header.type() == http2::FrameType::Headers || header.type() == http2::FrameType::Data) &&
                             (header.flags() & http2::FrameFlags::HeadersEndStream) != 0;
      if (endStream || header.type() == http2::FrameType::RstStream) {
        endedStreams |= uint64_t{1} << (header.streamId() / 2U);
      }
      received.remove_prefix(size);
    }
    return static_cast<std::size_t>(std::popcount(endedStreams)) == _answers.size();
  }

  std::size_t check(std::string_view received, bool closed) override {
    std::span<const std::byte> bytes = std::as_bytes(std::span<const char>(received));
    while (!bytes.empty()) {
      const Http2Connection::ProcessResult result = _client.processInput(bytes);
      EXPECT_NE(result.action, Http2Connection::ProcessResult::Action::Error) << "corrupted output";
      if (result.bytesConsumed == 0) {
        break;
      }
      bytes = bytes.subspan(result.bytesConsumed);
    }
    EXPECT_TRUE(closed || bytes.empty());
    std::size_t nbSuccesses = 0;
    for (const auto& [streamId, answer] : _answers) {
      EXPECT_TRUE(closed || answer.ended || answer.reset) << "stream " << streamId;
      if (answer.status == answer.expectedStatus) {
        EXPECT_TRUE(answer.ended ? answer.body == answer.expectedBody : answer.expectedBody.starts_with(answer.body))
            << "stream " << streamId;
        nbSuccesses += answer.ended ? 1U : 0U;
      } else {
        EXPECT_TRUE(answer.status.empty() || answer.status == "500" || answer.status == "502") << answer.status;
      }
    }
    return nbSuccesses;
  }

 private:
  struct Answer {
    std::string expectedStatus{"200"};
    std::string expectedBody;
    std::string status;
    std::string body;
    bool ended{false};
    bool reset{false};
  };

  void send(std::initializer_list<http::HeaderView> fields, std::string_view data, std::string expectedBody) {
    const auto streamId = static_cast<uint32_t>((_answers.size() * 2U) + 1U);
    RawChars headers;
    for (const http::HeaderView field : fields) {
      headers.append(MakeHttp1HeaderLine(field.name, field.value));
    }
    EXPECT_EQ(_client.sendHeaders(streamId, http::StatusCode{}, HeadersView(headers), data.empty()),
              ErrorCode::NoError);
    if (!data.empty()) {
      EXPECT_EQ(_client.sendData(streamId, std::as_bytes(std::span<const char>(data)), true), ErrorCode::NoError);
    }
    _answers[streamId].expectedBody = std::move(expectedBody);
    StringViewBuffer fragments;
    while (_client.hasPendingOutput()) {
      _client.getPendingOutputFragments(fragments);
      std::size_t nbBytes = 0;
      for (const std::string_view fragment : fragments) {
        input.append(fragment);
        nbBytes += fragment.size();
      }
      _client.onOutputWritten(nbBytes);
    }
  }

  Http2Config _config = Http2Config{}.withInitialWindowSize(16U << 20U).withConnectionWindowSize(16U << 20U);
  Http2Connection _client;
  http2::RecordingEventSink _sink;
  std::map<uint32_t, Answer> _answers;
};

}  // namespace

TEST(AllocationFailuresTest, Http2Requests) {
  const test::ScopedTempDir dir;
  const test::ScopedTempFile file(dir, FileContent());
  SweepAllocationFailuresWithFiles(SweepRouter(&file), {
                                                           .newExchange =
                                                               [](bool) {
                                                                 return std::make_unique<Http2Exchange>(PathsAndBodies{
                                                                     {"/plain", "plain"},
                                                                     {"/stream", "stream"},
                                                                     {"/file", FileContent()},
                                                                     {"/plain", "plain"},
                                                                 });
                                                               },
                                                       });
}

// The bodies read by the kernel are kept until their sends complete.
TEST(AllocationFailuresTest, Http2ZerocopyResponses) {
  const std::string body(kLargeBodySize, 'l');
  SweepAllocationFailures(
      SweepRouter(),
      {
          .newExchange =
              [&](bool) {
                return std::make_unique<Http2Exchange>(PathsAndBodies{{"/large", body}, {"/plain", "plain"}});
              },
          .configure = [](HttpServerConfig& config) { config.zerocopyMode = ZerocopyMode::Enabled; },
      });
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(AllocationFailuresTest, Http2ResponseOfDeferredWork) {
  SweepAllocationFailures(
      SweepRouter(), {
                         .newExchange =
                             [](bool) {
                               return std::make_unique<Http2Exchange>(
                                   PathsAndBodies{{"/plain", "plain"}, {"/async", AsyncBody()}, {"/plain", "plain"}});
                             },
                         .fromHandler = true,
                     });
}

TEST(AllocationFailuresTest, Http2DeferredWorkEndingWithoutMemory) {
  RunExchanges(SweepRouter(),
               {
                   .newExchange =
                       [](bool) {
                         return std::make_unique<Http2Exchange>(PathsAndBodies{
                             {"/async-exhausted", AsyncBody()},
                             {"/plain", "plain"},
                             {"/async-exhausted", AsyncBody()},
                         });
                       },
               },
               0);
}
#endif
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
namespace {

void ExpectDestroyedWithRunningWork(const std::string& request) {
  std::atomic<bool> started{false};
  std::atomic<bool> stopped{false};
  std::atomic<int> nbFrames{0};
  struct FrameCounter {
    explicit FrameCounter(std::atomic<int>& nb) : nbFrames(nb) { ++nbFrames; }
    FrameCounter(const FrameCounter&) = delete;
    FrameCounter& operator=(const FrameCounter&) = delete;
    ~FrameCounter() { --nbFrames; }

    std::atomic<int>& nbFrames;
  };

  Router router;
  router.setPath(http::Method::GET, "/held", [&](HttpRequestView& req) -> RequestTask<HttpResponse> {
    const FrameCounter counter(nbFrames);
    co_await req.deferWork([&] {
      started.store(true, std::memory_order_release);
      while (!stopped.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
      }
      test::g_fail_thread_allocations = true;
    });
    co_return HttpResponse("late");
  });
  {
    SingleHttpServer server(HttpServerConfig{}, std::move(router));
    const test::ClientConnection client(server.port());
    test::sendAll(client.fd(), request);
    server.runUntil([&started] { return started.load(std::memory_order_acquire); });
    EXPECT_EQ(nbFrames.load(), 1);
    stopped.store(true, std::memory_order_release);
  }
  EXPECT_EQ(nbFrames.load(), 0);
}

}  // namespace

// Nor does the release of the coroutine of a closed connection, that the destruction of the server waits for.
TEST(AllocationFailuresTest, ServerDestroyedWithDeferredWorkEndingWithoutMemory) {
  ExpectDestroyedWithRunningWork(Get("/held"));
#ifdef AERONET_ENABLE_HTTP2
  ExpectDestroyedWithRunningWork(Http2Exchange(PathsAndBodies{{"/held", ""}}).input);
#endif
}
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
namespace {

// A client upgrading its connection right after some requests, then sending a text message that the server echoes.
class WebSocketExchange final : public Exchange {
 public:
  explicit WebSocketExchange(std::string message) : _message(std::move(message)) {
    // Each answer has its own entry in the output, which grows for the 101 response at the latest.
    for (std::size_t idx = 0; idx < kNbRequests; ++idx) {
      input.append(Post("/echo", std::string(5000, 'e')));
    }
    input.append(
        "GET /ws HTTP/1.1\r\nHost: h\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    input.append("\x81\xFE", 2);
    input.push_back(static_cast<char>(_message.size() >> 8U));
    input.push_back(static_cast<char>(_message.size() & 0xFFU));
    input.append(4, '\0').append(_message);  // null masking key
  }

  [[nodiscard]] std::size_t nbAnswers() const override { return kNbRequests + 1U; }

  [[nodiscard]] bool complete(std::string_view received) const override {
    for (std::size_t idx = 0; idx < kNbRequests; ++idx) {
      (void)NextAnswer(received);
    }
    return NextAnswer(received).status == 500 || received.ends_with(_message);
  }

  std::size_t check(std::string_view received, bool closed) override {
    std::size_t nbSuccesses = 0;
    for (std::size_t idx = 0; idx < kNbRequests; ++idx) {
      nbSuccesses += NextAnswer(received).status == 200 ? 1U : 0U;
    }
    const Http1Answer upgrade = NextAnswer(received);
    if (upgrade.status != 101) {
      EXPECT_TRUE(upgrade.status == 500 || (closed && IsTruncatedResponse(received))) << upgrade.status;
      return 0;
    }
    static constexpr std::size_t kFrameHeaderSize = 4;
    const bool echoed = received.size() >= kFrameHeaderSize + _message.size() && received.starts_with("\x81\x7E");
    if (echoed) {
      EXPECT_EQ(received.substr(kFrameHeaderSize, _message.size()), _message);
      received.remove_prefix(kFrameHeaderSize + _message.size());
    }
    // Possibly followed by a Close frame telling the failure of the server.
    EXPECT_TRUE(received.empty() || (closed && received == "\x88\x02\x03\xF3")) << received.size();
    return nbSuccesses + (echoed ? 1U : 0U);
  }

 private:
  static constexpr std::size_t kNbRequests = 4;

  std::string _message;
};

}  // namespace

TEST(AllocationFailuresTest, WebSocketEcho) {
  for (const std::size_t size : {std::size_t{200}, std::size_t{20000}}) {
    SweepAllocationFailures(
        SweepRouter(),
        {
            .newExchange = [size](bool) { return std::make_unique<WebSocketExchange>(std::string(size, 'w')); },
        });
  }
}
#endif

// Answered by the maintenance sweep.
TEST(AllocationFailuresTest, Http1HeaderReadTimeout) {
  SweepAllocationFailures(SweepRouter(),
                          {
                              .newExchange =
                                  [](bool) {
                                    return std::make_unique<Http1Exchange>(Get("/plain") + "GET /plain HTTP/1.1\r\nHos",
                                                                           std::vector{"plain"s, ""s}, 408);
                                  },
                              .configure = [](HttpServerConfig& config) { config.withHeaderReadTimeout(3ms); },
                          });
}

// A connection taking over the state of one that failed is answered as well: here a client that sends nothing.
TEST(AllocationFailuresTest, Http1IdleClientAfterAFailure) {
  SweepAllocationFailures(SweepRouter(),
                          {
                              .newExchange =
                                  [](bool failing) {
                                    return failing ? std::make_unique<Http1Exchange>(Get("/plain") + Get("/plain"),
                                                                                     std::vector(2, "plain"s))
                                                   : std::make_unique<Http1Exchange>("", std::vector{""s}, 408);
                                  },
                              .configure = [](HttpServerConfig& config) { config.withHeaderReadTimeout(3ms); },
                          });
}

namespace {

// The target of a CONNECT tunnel: sends back what it receives, then ends when its client does.
class EchoTarget {
 public:
  EchoTarget() : _listener(Socket::Type::StreamNonBlock) { _listener.bindAndListen(false, _port); }

  [[nodiscard]] std::string address() const { return "127.0.0.1:" + std::to_string(_port); }

  void act() {
    if (!_connection) {
      _connection = BaseFd(::accept4(_listener.fd(), nullptr, nullptr, SOCK_NONBLOCK));
    }
    if (_connection) {
      char buffer[4096];
      ssize_t nbBytes;
      while ((nbBytes = ::recv(_connection.fd(), buffer, sizeof(buffer), 0)) > 0) {
        ::send(_connection.fd(), buffer, static_cast<std::size_t>(nbBytes), MSG_NOSIGNAL);
      }
      if (nbBytes == 0) {
        ::shutdown(_connection.fd(), SHUT_WR);
      }
    }
  }

 private:
  Socket _listener;
  uint16_t _port{0};
  BaseFd _connection;
};

constexpr std::size_t kTunneledSize = 9000;

void AllowTunnels(HttpServerConfig& config) { config.withConnectAllowlist({"127.0.0.1", "localhost"}); }

// An HTTP/1.1 tunnel to an EchoTarget, whose first bytes follow the CONNECT request.
class Http1TunnelExchange final : public Exchange {
 public:
  Http1TunnelExchange() {
    input = "CONNECT " + _target.address() + " HTTP/1.1\r\nHost: h\r\n\r\n" + std::string(kTunneledSize, 't');
  }

  [[nodiscard]] bool complete(std::string_view received) const override {
    const std::size_t headEnd = received.find(http::DoubleCRLF);
    return headEnd != std::string_view::npos && received.size() == headEnd + http::DoubleCRLF.size() + kTunneledSize;
  }

  void act() override { _target.act(); }

  [[nodiscard]] std::size_t nbAnswers() const override { return 1; }

  std::size_t check(std::string_view received, bool closed) override {
    const std::size_t headEnd = received.find(http::DoubleCRLF);
    if (headEnd == std::string_view::npos) {
      EXPECT_TRUE(closed);
      return 0;
    }
    if (received.starts_with("HTTP/1.1 502 ")) {
      return 0;  // the connection to the target failed
    }
    EXPECT_TRUE(received.starts_with("HTTP/1.1 200 ")) << received.substr(0, 512);
    received.remove_prefix(headEnd + http::DoubleCRLF.size());
    EXPECT_EQ(received.find_first_not_of('t'), std::string_view::npos);
    return closed ? 0 : 1;
  }

 private:
  EchoTarget _target;
};

// Another exchange behind a request to /plain, whose answer is always received.
class ExchangeBehindAnAnswer final : public Exchange {
 public:
  explicit ExchangeBehindAnAnswer(std::unique_ptr<Exchange> next)
      : Exchange(Get("/plain") + next->input), _next(std::move(next)) {}

  [[nodiscard]] bool complete(std::string_view received) const override {
    return NextAnswer(received).status != 0 && _next->complete(received);
  }

  void act() override { _next->act(); }

  [[nodiscard]] std::size_t nbAnswers() const override { return _next->nbAnswers() + 1U; }

  std::size_t check(std::string_view received, bool closed) override {
    const Http1Answer answer = NextAnswer(received);
    EXPECT_EQ(answer.status, 200);
    EXPECT_EQ(answer.body, "plain");
    return _next->check(received, closed) + 1U;
  }

 private:
  std::unique_ptr<Exchange> _next;
};

}  // namespace

TEST(AllocationFailuresTest, Http1Tunnel) {
  SweepAllocationFailures(Router(), {
                                        .newExchange = [](bool) { return std::make_unique<Http1TunnelExchange>(); },
                                        .configure = AllowTunnels,
                                    });
}

// A target refusing the connections. Not an ephemeral port, which a server of the sweep could get.
constexpr std::string_view kRefusedTarget = "127.0.0.1:1";

// The connection to the target is refused, once in progress.
TEST(AllocationFailuresTest, Http1RefusedTunnel) {
  const std::string request = "CONNECT " + std::string(kRefusedTarget) + " HTTP/1.1\r\nHost: h\r\n\r\n";
  SweepAllocationFailures(SweepRouter(), {
                                             .newExchange =
                                                 [&](bool) {
                                                   return std::make_unique<Http1Exchange>(
                                                       Get("/plain") + request,
                                                       std::vector{"plain"s, "Unable to establish CONNECT tunnel"s},
                                                       502);
                                                 },
                                             .configure = AllowTunnels,
                                         });
}

// Not established, a tunnel does not drop the answer to the request before its own.
TEST(AllocationFailuresTest, Http1AnswerBeforeATunnel) {
  SweepAllocationFailures(
      SweepRouter(),
      {
          .newExchange =
              [](bool) { return std::make_unique<ExchangeBehindAnAnswer>(std::make_unique<Http1TunnelExchange>()); },
          .fromAnswer = true,
          .configure = AllowTunnels,
      });
}

TEST(AllocationFailuresTest, Http1AnswerBeforeARefusedTunnel) {
  const auto scenario = [](std::string_view target) {
    return Scenario{
        .newExchange =
            [request = "CONNECT " + std::string(target) + " HTTP/1.1\r\nHost: h\r\n\r\n"](bool) {
              return std::make_unique<ExchangeBehindAnAnswer>(
                  std::make_unique<Http1Exchange>(request, std::vector{"Unable to establish CONNECT tunnel"s}, 502));
            },
        .fromAnswer = true,
        .configure = AllowTunnels,
    };
  };
  SweepAllocationFailures(SweepRouter(), scenario(kRefusedTarget));

  // A host name, resolved by a thread, whose allocations fail as well: from /etc/hosts only, as a failed read of it
  // would fall back to the DNS.
  ASSERT_EQ(::__nss_configure_lookup("hosts", "files"), 0);
  SweepAllocationFailures(SweepRouter(), scenario("localhost:1"));
}

#ifdef AERONET_ENABLE_HTTP2
namespace {

// Same on a stream of an HTTP/2 connection, between two requests.
class Http2TunnelExchange final : public Http2Exchange {
 public:
  Http2TunnelExchange() {
    addRequest("/plain", "plain");
    addTunnel(_target.address(), std::string(kTunneledSize, 't'));
    addRequest("/plain", "plain");
  }

  void act() override { _target.act(); }

 private:
  EchoTarget _target;
};

}  // namespace

TEST(AllocationFailuresTest, Http2Tunnel) {
  SweepAllocationFailures(SweepRouter(),
                          {
                              .newExchange = [](bool) { return std::make_unique<Http2TunnelExchange>(); },
                              .configure = AllowTunnels,
                          });
}

TEST(AllocationFailuresTest, Http2RefusedTunnel) {
  SweepAllocationFailures(
      SweepRouter(), {
                         .newExchange =
                             [&](bool) {
                               auto exchange = std::make_unique<Http2Exchange>(PathsAndBodies{{"/plain", "plain"}});
                               exchange->addTunnel(kRefusedTarget, "data", "502");
                               return exchange;
                             },
                         .configure = AllowTunnels,
                     });
}
#endif

#ifdef AERONET_ENABLE_OPENSSL
namespace {

// The first bytes of a TLS client: its ClientHello.
std::string ClientHello() {
  const std::unique_ptr<SSL_CTX, void (*)(SSL_CTX*)> ctx(::SSL_CTX_new(::TLS_client_method()), ::SSL_CTX_free);
  const std::unique_ptr<SSL, void (*)(SSL*)> ssl(::SSL_new(ctx.get()), ::SSL_free);
  ::SSL_set_bio(ssl.get(), ::BIO_new(::BIO_s_mem()), ::BIO_new(::BIO_s_mem()));
  EXPECT_NE(::SSL_connect(ssl.get()), 1);
  ::ERR_clear_error();
  std::string hello(4096, '\0');
  hello.resize(static_cast<std::size_t>(std::max(::BIO_read(::SSL_get_wbio(ssl.get()), hello.data(), 4096), 0)));
  return hello;
}

// A client that only starts a TLS handshake, answered with a ServerHello, or closed if it does not speak TLS.
class TlsHandshakeExchange final : public Exchange {
 public:
  explicit TlsHandshakeExchange(std::string firstBytes, bool isTls) : Exchange(std::move(firstBytes)), _isTls(isTls) {}

  [[nodiscard]] bool complete(std::string_view received) const override { return _isTls && !received.empty(); }

  [[nodiscard]] std::size_t nbAnswers() const override { return 1; }

  std::size_t check(std::string_view received, bool closed) override {
    static constexpr char kHandshakeRecord = 0x16;
    const bool success = _isTls ? received.starts_with(kHandshakeRecord) : closed;
    return success ? 1U : 0U;
  }

 private:
  bool _isTls;
};

}  // namespace

// The first bytes of the client are already received when its connection is accepted. The failing one does not speak
// TLS: only the start of the handshake is swept, not the thousands of allocations of OpenSSL that follow.
TEST(AllocationFailuresTest, TlsHandshake) {
  SweepAllocationFailures(SweepRouter(), {
                                             .newExchange =
                                                 [hello = ClientHello()](bool failing) {
                                                   return std::make_unique<TlsHandshakeExchange>(
                                                       failing ? Get("/plain") : hello, !failing);
                                                 },
                                             .configure =
                                                 [](HttpServerConfig& config) {
                                                   const auto& [cert, key] = test::SharedEphemeralCertKey();
                                                   config.withTlsCertKeyMemory(cert, key);
                                                 },
                                         });
}
#endif

}  // namespace aeronet

#endif  // AERONET_WANT_MALLOC_OVERRIDES
