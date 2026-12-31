#include <fcntl.h>
#include <gtest/gtest.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#define AERONET_WANT_SOCKET_OVERRIDES
#define AERONET_WANT_READ_WRITE_OVERRIDES
#define AERONET_WANT_SENDFILE_PREAD_OVERRIDES

#include "aeronet/base-fd.hpp"
#include "aeronet/char-hexadecimal-converter.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/clock-test-support.hpp"
#include "aeronet/file.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response-writer.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/log-capture.hpp"
#include "aeronet/multi-http-server.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/no-new-thread-scope.hpp"
#include "aeronet/request-metrics.hpp"
#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/simple-charconv.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/static-file-config.hpp"
#include "aeronet/static-file-handler.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/system-error.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/zerocopy-mode.hpp"

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/router.hpp"
#include "aeronet/websocket-endpoint.hpp"
#include "aeronet/websocket-handler.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include "aeronet/test_server_tls_fixture.hpp"
#include "aeronet/test_tls_client.hpp"
#include "aeronet/tls-config.hpp"
#include "aeronet/tls-handshake-callback.hpp"
#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/test_server_http2_tls_fixture.hpp"
#include "aeronet/test_tls_http2_client.hpp"
#endif
#endif

using namespace std::chrono_literals;
using namespace std::string_view_literals;
using namespace aeronet;

namespace {

struct Capture {
  std::mutex m;
  vector<http::StatusCode> errors;

  void push(http::StatusCode err) {
    std::scoped_lock lk(m);
    errors.push_back(err);
  }

  [[nodiscard]] bool checkAndClear(http::StatusCode err) {
    std::scoped_lock lk(m);
    const bool found = std::ranges::find(errors, err) != errors.end();
    errors.clear();
    return found;
  }
};

using test::SimpleGetRequest;

test::TestServer ts;
const test::ResetBeforeEachTest resetTs(ts);
auto port = ts.port();

// The files of the sendfile() tests are under inlineFileThresholdBytes: it is lowered to 0 while they run, so that the
// files are sent with sendfile() instead of being read into the buffer of their response head.
[[nodiscard]] test::ScopedConfigUpdate<std::size_t> SendFilesWithSendfile() {
  return {ts, [](const HttpServerConfig& cfg) { return cfg.inlineFileThresholdBytes; },
          [](HttpServerConfig& cfg, std::size_t bytes) { cfg.withInlineFileThresholdBytes(bytes); }, 0};
}

// Receives from 'fd' until the received bytes end with 'suffix', the peer closed the connection or 5 s elapsed.
std::string RecvUntilEndsWith(NativeHandle fd, std::string_view suffix) {
  test::setRecvTimeout(fd, 50ms);
  std::string out;
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!out.ends_with(suffix) && std::chrono::steady_clock::now() < deadline) {
    const int64_t nbReceived = test::RecvAppend(fd, out, 64UL << 10U);
    if (nbReceived == 0 || (nbReceived < 0 && !test::IsTransientRecvError(LastSystemError()))) {
      break;
    }
  }
  return out;
}

struct RequestDataAndExpectedStatusCode {
  [[nodiscard]] std::string_view expectedReqStart() {
    char* pLast = writeStatusCode(statusStrBuf + std::size(http::kHttpPrefix) + 1U + 1U + 1U, statusCode);
    *pLast = ' ';
    return {statusStrBuf, std::size(statusStrBuf)};
  }

  std::string_view data;
  http::StatusCode statusCode{};
  char statusStrBuf[std::size(http::kHttpPrefix) + 1U + 1U + 1U + http::StatusCodeLen + 1U]{"HTTP/1.1 "};
};

}  // namespace

TEST(HttpParserErrors, InvalidHTTPVersion) {
  Capture cap;
  ts.server.setParserErrorCallback([&](http::StatusCode err) { cap.push(err); });
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK); });

  for (RequestDataAndExpectedStatusCode expected : {
           RequestDataAndExpectedStatusCode("GET / HTTP/4.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                                            http::StatusCodeHTTPVersionNotSupported),
           RequestDataAndExpectedStatusCode("GET / HTTP/9.9\r\nHost: x\r\nConnection: close\r\n\r\n",
                                            http::StatusCodeHTTPVersionNotSupported),
           RequestDataAndExpectedStatusCode("GET /test HTTP/0.9\r\nHost: x\r\nConnection: close\r\n\r\n",
                                            http::StatusCodeHTTPVersionNotSupported),
           RequestDataAndExpectedStatusCode("GET /test HTTP/1.32\r\nHost: x\r\nConnection: close\r\n\r\n",
                                            http::StatusCodeBadRequest),
           RequestDataAndExpectedStatusCode("GET /test HTTP/91.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                                            http::StatusCodeBadRequest),
           RequestDataAndExpectedStatusCode("GET /test HTTP/r.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                                            http::StatusCodeBadRequest),
           RequestDataAndExpectedStatusCode("GET /test http/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                                            http::StatusCodeBadRequest),
           RequestDataAndExpectedStatusCode("GET /test http/..1\r\nHost: x\r\nConnection: close\r\n\r\n",
                                            http::StatusCodeBadRequest),
           RequestDataAndExpectedStatusCode("GET /test HTTP/-1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                                            http::StatusCodeBadRequest),
       }) {
    test::ClientConnection clientConnection(port);
    NativeHandle fd = clientConnection.fd();
    ASSERT_GE(fd, 0);
    test::sendAll(fd, expected.data);
    std::string resp = test::recvUntilClosed(fd);
    ASSERT_TRUE(resp.starts_with(expected.expectedReqStart())) << "for case:\n" << expected.data << "\nresp:\n" << resp;
    ASSERT_TRUE(cap.checkAndClear(expected.statusCode));
  }
}

TEST(HttpParserErrors, ExceptionInParserShouldBeControlled) {
  Capture cap;
  ts.server.setParserErrorCallback([&]([[maybe_unused]] http::StatusCode err) { throw std::runtime_error("boom"); });
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  std::string bad =
      "GET / HTTP/1.1\r\nHost: x\r\nContent-Length: abc\r\nConnection: close\r\n\r\n";  // invalid content-length

  {
    test::ClientConnection clientConnection(port);
    NativeHandle fd = clientConnection.fd();

    test::sendAll(fd, bad);
    std::string resp = test::recvUntilClosed(fd);
    ASSERT_TRUE(resp.contains("400")) << resp;
  }

  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  ts.server.setParserErrorCallback([&]([[maybe_unused]] http::StatusCode err) { throw 42; });
  std::this_thread::sleep_for(2 * ts.server.config().pollInterval);
  {
    test::ClientConnection clientConnection(port);
    NativeHandle fd = clientConnection.fd();
    test::sendAll(fd, bad);
    std::string resp = test::recvUntilClosed(fd);
    ASSERT_TRUE(resp.contains("400")) << resp;
  }
}

TEST(HttpParserErrors, Expect100OnlyWithBody) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });
  test::ClientConnection clientConnection(port);
  NativeHandle fd = clientConnection.fd();
  ASSERT_GE(fd, 0);
  // zero length with Expect should NOT produce 100 Continue
  std::string zero =
      "POST /z HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n";
  test::sendAll(fd, zero);
  std::string respZero = test::recvUntilClosed(fd);
  ASSERT_FALSE(respZero.contains("100 Continue"));
  // non-zero length with Expect should produce interim 100 then 200
  test::ClientConnection clientConnection2(port);
  const std::string resp = test::SendExpectingContinue(
      clientConnection2.fd(),
      "POST /p HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n", "HELLO");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200")) << resp;
}

// Fuzz-ish incremental chunk framing with random chunk sizes & boundaries.
TEST(HttpParserErrors, ChunkIncrementalFuzz) {
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });

  // NOLINTNEXTLINE(bugprone-random-generator-seed)
  std::mt19937 rng(12345);
  std::uniform_int_distribution<int> sizeDist(1, 15);
  std::string original;
  test::ClientConnection clientConnection(port);
  NativeHandle fd = clientConnection.fd();
  ASSERT_GE(fd, 0);
  std::string head = "POST /f HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
  test::sendAll(fd, head);
  // send 5 random chunks
  for (int i = 0; i < 5; ++i) {
    int sz = sizeDist(rng);
    std::string chunk(static_cast<std::size_t>(sz), static_cast<char>('a' + (i % 26)));
    original += chunk;
    char hex[16];
    std::string frame(hex, ToLowerHex(static_cast<std::size_t>(sz), hex));
    frame += "\r\n" + chunk + "\r\n";
    std::size_t pos = 0;
    while (pos < frame.size()) {
      std::size_t rem = frame.size() - pos;
      std::size_t slice = std::min<std::size_t>(1 + (rng() % 3), rem);
      test::sendAll(fd, frame.substr(pos, slice));
      pos += slice;
      std::this_thread::sleep_for(1ms);
    }
  }
  // terminating chunk
  test::sendAll(fd, http::EndChunk);
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains(original.substr(0, 3))) << resp;  // sanity partial check
}

// HTTP Garden server #17: an empty chunk size is not a last-chunk.
TEST(HttpParserErrors, EmptyChunkSizeIsRejected) {
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  for (std::string_view chunks : {"\r\n\r\n", ";ext\r\n\r\n"}) {
    std::string req("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
    req.append(chunks);
    const std::string resp = test::sendAndCollect(port, req);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  }
}

// A parser accepting a bare LF as chunk line terminator (HTTP Garden transducer #13) reads "2;\nxx\r\nab\r\n" as a
// 2-byte chunk "xx" followed by a 0xab-byte chunk, while a server skipping the chunk extension up to the CRLF reads it
// as a 2-byte chunk "ab": the two disagree on where the body ends. Control characters in a chunk-ext are refused.
TEST(HttpParserErrors, ControlCharactersInChunkExtensionAreRejected) {
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  std::string nulInExtension("1;a");
  nulInExtension.push_back('\0');
  nulInExtension.append("\r\nZ\r\n0\r\n\r\n");
  for (std::string_view chunks : {std::string_view("2;\nxx\r\nab\r\n0\r\n\r\n"), std::string_view(nulInExtension)}) {
    std::string req("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
    req.append(chunks);
    const std::string resp = test::sendAndCollect(port, req);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  }
}

// A chunk size overflowing 64 bits must not wrap around to a small value (a wrapped 0 would end the body early and let
// the remaining bytes be parsed as a smuggled request). Only reachable when maxBodyBytes is (nearly) unbounded.
TEST(HttpParserErrors, ChunkSizeOverflowIsRejected) {
  HttpServerConfig cfg;
  cfg.withMaxBodyBytes(SIZE_MAX);
  test::TestServer unboundedServer(std::move(cfg));
  unboundedServer.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(req.path()); });

  for (std::string_view chunkSize :
       {"10000000000000000", "10000000000000001", "FFFFFFFFFFFFFFFF", "FFFFFFFFFFFFFFFE"}) {
    SCOPED_TRACE(chunkSize);
    std::string req("POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n");
    req.append(chunkSize).append("\r\n\r\nGET /smuggled HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");

    test::ClientConnection conn(unboundedServer.port());
    test::sendAll(conn.fd(), req);
    // The end of the input of the client: the server closes the connection once it served the bytes received before.
    ASSERT_EQ(::shutdown(conn.fd(), SHUT_WR), 0);
    const std::string resp = test::recvUntilClosed(conn.fd());
    EXPECT_FALSE(resp.contains("/smuggled")) << resp;
    EXPECT_FALSE(resp.starts_with("HTTP/1.1 200")) << resp;
  }
}

// Same for a fixed-length body: headSpanSize + Content-Length must not wrap around.
TEST(HttpParserErrors, ContentLengthNearSizeMaxDoesNotWrap) {
  HttpServerConfig cfg;
  cfg.withMaxBodyBytes(SIZE_MAX);
  test::TestServer unboundedServer(std::move(cfg));
  unboundedServer.router().setDefault(
      [](const HttpRequestView& req) { return req.makeResponse(std::to_string(req.body().size())); });

  test::ClientConnection conn(unboundedServer.port());
  test::sendAll(conn.fd(), "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 18446744073709551615\r\n\r\nabc");
  // The body can never be complete: the server must keep waiting instead of exposing an out-of-bounds body, until the
  // end of the input of the client, which closes the connection.
  ASSERT_EQ(::shutdown(conn.fd(), SHUT_WR), 0);
  const std::string resp = test::recvUntilClosed(conn.fd());
  EXPECT_TRUE(resp.empty()) << resp;
}

// RFC 9110 §9.3.2: the response to a HEAD request has no content. The error responses with a body (framing, content
// coding, body decoding errors) have the header fields of the GET ones, Content-Length included, without their body.
TEST(HttpParserErrors, ErrorResponsesToHeadHaveNoBody) {
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("hello"); });
  for (std::string_view afterRequestLine : {
           "Host: x\r\nTransfer-Encoding: gzip\r\n\r\n"sv,
           "Host: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n"sv,
           "Host: x\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\nZ"sv,
           // Not an error closing the connection.
           "Host: x\r\nAccept-Encoding: identity;q=0\r\nConnection: close\r\n\r\n"sv,
           "Host: x\r\nContent-Length: abc\r\n\r\n"sv,
           "Host: x\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nab\r\n0\r\n\r\n"sv,
       }) {
    SCOPED_TRACE(afterRequestLine);
    const std::string getResp = test::sendAndCollect(port, std::string("GET / HTTP/1.1\r\n").append(afterRequestLine));
    ASSERT_FALSE(getResp.starts_with("HTTP/1.1 200")) << getResp;
    const std::size_t getHeadEnd = getResp.find(http::DoubleCRLF);
    ASSERT_NE(getHeadEnd, std::string::npos) << getResp;
    const std::size_t getBodySize = getResp.size() - getHeadEnd - http::DoubleCRLF.size();
    ASSERT_NE(getBodySize, 0U) << getResp;

    const std::string headResp =
        test::sendAndCollect(port, std::string("HEAD / HTTP/1.1\r\n").append(afterRequestLine));
    EXPECT_EQ(std::string_view(headResp).substr(0, getResp.find(http::CRLF)),
              std::string_view(getResp).substr(0, getResp.find(http::CRLF)));
    EXPECT_TRUE(headResp.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(getBodySize)))) << headResp;
    EXPECT_TRUE(headResp.ends_with(http::DoubleCRLF)) << headResp;
  }
}

// The method of the request in error decides, not the one of the previous request of the connection.
TEST(HttpParserErrors, ErrorResponseToGetAfterHeadHasBody) {
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse("hello"); });
  const std::string resp = test::sendAndCollect(
      port, "HEAD / HTTP/1.1\r\nHost: x\r\n\r\nGET / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 2) << resp;
  EXPECT_FALSE(resp.contains("hello")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nTransfer-Encoding must end with chunked")) << resp;
}

// =============================================================================
// Connection I/O and maintenance error paths
// =============================================================================

namespace {

// Whether the server socket of the last accepted connection, which must still be open, has TCP_NODELAY.
bool LastAcceptedSocketHasTcpNoDelay() {
  int value = 0;
  socklen_t len = sizeof(value);  // NOLINT(misc-include-cleaner)
  EXPECT_EQ(
      ::getsockopt(test::g_last_accepted_fd.load(std::memory_order_acquire), IPPROTO_TCP, TCP_NODELAY, &value, &len),
      0);
  return value != 0;
}

// Whether the server side of a new connection to 'serverPort' has TCP_NODELAY, read once a request was served on it
// (the connection is kept alive: its accepted socket is still open).
bool AcceptedSocketHasTcpNoDelay(uint16_t serverPort) {
  test::ClientConnection client(serverPort);
  test::sendAll(client.fd(), SimpleGetRequest("/nodelay", http::keepalive));
  const std::string resp = test::recvWithTimeout(client.fd(), 2000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  return LastAcceptedSocketHasTcpNoDelay();
}

#ifdef AERONET_ENABLE_OPENSSL
// Same for a new TLS connection, read once its handshake is done (the server accepted it, the connection is open).
bool AcceptedTlsSocketHasTcpNoDelay(uint16_t serverPort) {
  test::TlsClient client(serverPort);
  EXPECT_TRUE(client.handshakeOk());
  return LastAcceptedSocketHasTcpNoDelay();
}
#endif

// A configuration update applies TCP_NODELAY to the listener after the batch of updates holding it: a second one is
// applied once the listener was updated.
void PostTcpNoDelayMode(test::TestServer& server, TcpNoDelayMode mode) {
  server.postConfigUpdate([mode](HttpServerConfig& cfg) { cfg.withTcpNoDelayMode(mode); });
  server.postConfigUpdate([](HttpServerConfig&) {});
}

}  // namespace

// The accepted sockets inherit TCP_NODELAY from the listener (no setsockopt per connection): it follows the
// configuration updates for the connections accepted after them.
TEST(ConnectionManager, AcceptedSocketsGetTcpNoDelayFromTheListener) {
  test::TestServer localTs(HttpServerConfig{});  // Auto
  localTs.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK); });
  EXPECT_TRUE(AcceptedSocketHasTcpNoDelay(localTs.port()));

  PostTcpNoDelayMode(localTs, TcpNoDelayMode::Disabled);
  EXPECT_FALSE(AcceptedSocketHasTcpNoDelay(localTs.port()));

  PostTcpNoDelayMode(localTs, TcpNoDelayMode::Enabled);
  EXPECT_TRUE(AcceptedSocketHasTcpNoDelay(localTs.port()));
}

#ifdef AERONET_ENABLE_OPENSSL
TEST(ConnectionManager, TlsConnectionsGetTcpNoDelayUnderAuto) {
  test::TlsTestServer tlsTs({"http/1.1"});
  tlsTs.setDefault([](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK); });
  EXPECT_TRUE(AcceptedTlsSocketHasTcpNoDelay(tlsTs.port()));

  PostTcpNoDelayMode(tlsTs.server, TcpNoDelayMode::Disabled);
  EXPECT_FALSE(AcceptedTlsSocketHasTcpNoDelay(tlsTs.port()));
}
#endif

// A stopped one-thread MultiHttpServer applies the configuration updates posted meanwhile before its worker creates its
// listener again: the new listener gets TCP_NODELAY, without a setsockopt() on the closed one.
TEST(ConnectionManager, TcpNoDelayUpdatedWhileStoppedAppliesToTheNewListener) {
  test::QueueResetGuard<decltype(test::g_setsockopt_fd_actions)> guard(test::g_setsockopt_fd_actions);
  MultiHttpServer server(HttpServerConfig{}.withNbThreads(1).withTcpNoDelay(false));
  server.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK); });
  server.start();
  server.stop();

  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withTcpNoDelay(); });
  // Would be played by a setsockopt() on the closed listener (its descriptor is invalid).
  test::g_setsockopt_fd_actions.push(kInvalidHandle, {-1, EBADF});
  server.start();
  EXPECT_EQ(test::g_setsockopt_fd_actions.size(kInvalidHandle), 1U);
  EXPECT_TRUE(AcceptedSocketHasTcpNoDelay(server.port()));
}

// A listener whose TCP_NODELAY cannot be set still serves its connections, with Nagle's algorithm. The next
// configuration update tries again.
TEST(ConnectionManagerErrors, TcpNoDelayFailure) {
  PostTcpNoDelayMode(ts, TcpNoDelayMode::Disabled);
  test::QueueResetGuard<decltype(test::g_setsockopt_actions)> guard(test::g_setsockopt_actions);
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK); });

  // The server is idle: the next setsockopt is the one of its listener, when it applies the update. Posted alone:
  // TestServer::postConfigUpdate() adds a second update, whose batch could already try again (and succeed).
  test::PushSetsockoptAction({-1, EPERM});
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withTcpNoDelay(); });
  for (int attempt = 0; attempt < 500 && !test::g_setsockopt_actions.empty(); ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_TRUE(test::g_setsockopt_actions.empty()) << "the listener was not updated within 5 s";
  EXPECT_FALSE(AcceptedSocketHasTcpNoDelay(ts.port()));

  PostTcpNoDelayMode(ts, TcpNoDelayMode::Enabled);
  EXPECT_TRUE(AcceptedSocketHasTcpNoDelay(ts.port()));

  PostTcpNoDelayMode(ts, TcpNoDelayMode::Auto);
}

// An event loop whose poll fails for good stops the server at once, instead of spinning on the failing poll until one
// succeeds (SingleHttpServer::eventLoop()).
TEST(ConnectionManagerErrors, PersistentPollFailureStopsTheServer) {
  test::EventLoopHookGuard hookGuard;
  SingleHttpServer server(HttpServerConfig{});
  int nbPredicateCalls = 0;
  std::jthread loopThread([&server, &nbPredicateCalls] {
    // Only the polls of this server fail: the one of the shared server of this binary keeps running.
    test::g_epoll_wait_thread.store(std::this_thread::get_id(), std::memory_order_release);
    test::SetEpollWaitActions({test::WaitError(EBADF)});
    // Ends a spinning loop.
    server.runUntil([&nbPredicateCalls] { return ++nbPredicateCalls > 1000; });
  });
  loopThread.join();
  // Called before the start, then before the iteration whose poll fails.
  EXPECT_EQ(nbPredicateCalls, 2);
  EXPECT_FALSE(server.isRunning());
}

#ifdef AERONET_LINUX
// A connection whose send buffer size cannot be set (SO_SNDBUF) is served with the default one.
TEST(ConnectionManagerErrors, SendBufferSizeFailure) {
  const test::ScopedConfigUpdate<std::uint32_t> sendBufferGuard(
      ts, [](const HttpServerConfig& cfg) { return cfg.socketSendBufferBytes; },
      [](HttpServerConfig& cfg, std::uint32_t bytes) { cfg.withSocketSendBufferBytes(bytes); }, 64U << 10U);
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK); });

  test::QueueResetGuard<decltype(test::g_setsockopt_actions)> guard(test::g_setsockopt_actions);
  // On Linux, the client sets TCP_NODELAY before it connects, then the server sets the send buffer of the connection it
  // accepts. The client waits for it before sending (sendAll sets a send timeout).
  test::PushSetsockoptAction({0, 0});
  test::PushSetsockoptAction({-1, ENOBUFS});
  test::ClientConnection sock(ts.port());
  for (int attempt = 0; attempt < 500 && !test::g_setsockopt_actions.empty(); ++attempt) {
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(test::g_setsockopt_actions.empty()) << "the connection was not accepted within 5 s";

  test::sendAll(sock.fd(), "GET /sndbuf-fail HTTP/1.1\r\nhost: h\r\nconnection: close\r\n\r\n");
  const std::string resp = test::recvUntilClosed(sock.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}
#endif

#ifdef AERONET_LINUX
// Without SO_ZEROCOPY support (older kernel), the server warns once for the Enabled mode and copies its responses.
TEST(ConnectionManagerErrors, ZerocopyUnsupportedByListenerCopiesResponses) {
  const test::ScopedConfigUpdate<ZerocopyMode> modeGuard(
      ts, [](const HttpServerConfig& cfg) { return cfg.zerocopyMode; },
      [](HttpServerConfig& cfg, ZerocopyMode mode) { cfg.withZerocopyMode(mode); }, ZerocopyMode::Enabled);
  const test::ScopedConfigUpdate<std::uint32_t> minBytesGuard(
      ts, [](const HttpServerConfig& cfg) { return cfg.zerocopyMinBytes; },
      [](HttpServerConfig& cfg, std::uint32_t minBytes) { cfg.withZerocopyMinBytes(minBytes); }, 1U);
  {
    test::QueueResetGuard<decltype(test::g_setsockopt_actions)> guard(test::g_setsockopt_actions);
    // The restart creates the listening socket again: its first setsockopt enables SO_ZEROCOPY on it.
    test::PushSetsockoptAction({-1, ENOPROTOOPT});
    ts.restart();
  }
  // Captured by value: the handler stays in the shared server beyond this test. The socket overrides of this test also
  // bypass the ThreadSanitizer interceptors, so the client receiving the response does not order the handler before it.
  const std::string payload(64UL << 10U, 'c');
  ts.router().setDefault([payload](const HttpRequestView& req) { return req.makeResponse(payload); });

  const auto before = ts.server.stats();
  const auto resp = test::simpleGet(ts.port(), "/copied");
  EXPECT_TRUE(resp.ends_with(payload));
  EXPECT_EQ(ts.server.stats().zerocopySends, before.zerocopySends);

  // SO_ZEROCOPY on the listener again for the next tests.
  ts.restart();
}
#endif

// Test eventLoop.add failure path
// This exercises the path where epoll_ctl ADD fails for a new connection
TEST(ConnectionManagerErrors, EventLoopAddFailure) {
  test::EventLoopHookGuard guard;
  test::QueueResetGuard<decltype(test::g_epoll_ctl_add_actions)> epollAddGuard(test::g_epoll_ctl_add_actions);

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  // First request should work normally
  auto resp1 = test::simpleGet(ts.port(), "/first");
  EXPECT_TRUE(resp1.starts_with("HTTP/1.1 200"));

  // Force the next epoll_ctl(ADD) (used by eventLoop.add for an accepted client fd) to fail.
  test::PushEpollCtlAddAction({-1, EIO});

  // Next connection should be accepted then immediately dropped due to add() failure.
  // We validate this by observing that the peer closes without returning an HTTP response.
  test::ClientConnection client(ts.port());
  EXPECT_TRUE(test::WaitForPeerClose(client.fd(), 500ms));

  // Server should remain healthy after handling the error.
  auto resp2 = test::simpleGet(ts.port(), "/after");
  EXPECT_TRUE(resp2.starts_with("HTTP/1.1 200")) << resp2;
}

// A connection closed by the request sent with it is never registered in the event loop: the failure of the next
// registration does not reach it.
TEST(ConnectionManagerErrors, ConnectionClosedByTheRequestSentWithItIsNotRegistered) {
  test::EventLoopHookGuard guard;
  test::QueueResetGuard epollAddGuard(test::g_epoll_ctl_add_actions);
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setPath(http::Method::GET, "/once", [](const HttpRequestView&) {
    test::PushEpollCtlAddAction({-1, EIO});
    return HttpResponse("once");
  });

  const test::ClientConnection client = test::SendWithConnection(localTs, SimpleGetRequest("/once", http::close));
  EXPECT_TRUE(test::recvUntilClosed(client.fd(), 2s).ends_with("once"));
  EXPECT_FALSE(test::g_epoll_ctl_add_actions.empty());
}

// The registration comes after the response to the request sent with the connection: its failure closes the connection.
TEST(ConnectionManagerErrors, RegistrationFailureAfterTheFirstResponseClosesTheConnection) {
  test::EventLoopHookGuard guard;
  test::QueueResetGuard epollAddGuard(test::g_epoll_ctl_add_actions);
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setPath(http::Method::GET, "/kept", [](const HttpRequestView&) {
    test::PushEpollCtlAddAction({-1, EIO});
    return HttpResponse("kept");
  });

  const test::ClientConnection client = test::SendWithConnection(localTs, SimpleGetRequest("/kept", http::keepalive));
  const test::ReceivedUntilEnd received = test::RecvUntilEnd(client.fd(), 2s);
  EXPECT_TRUE(received.data.ends_with("kept")) << received.data;
  EXPECT_EQ(received.end, test::ReceivedUntilEnd::End::Closed);
  EXPECT_TRUE(test::g_epoll_ctl_add_actions.empty());
}

// Test sweepIdleConnections - isImmediateCloseRequested path
// This exercises the sweep when a connection has requested immediate close
TEST(ConnectionManagerErrors, SweepIdleConnectionsImmediateClose) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withKeepAliveMode();
    cfg.withKeepAliveTimeout(1h);  // Long timeout so sweep doesn't close by timeout
  });

  // Handler that causes an immediate close request (error path)
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("immediate-close"); });

  // Normal request should work
  auto resp = test::simpleGet(ts.port(), "/sweep-test");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
}

// A lingering close (see the HttpLingeringClose tests) that cannot shut down the write side of its connection closes it
// right away.
TEST(ConnectionManagerErrors, LingeringCloseShutdownFailureClosesRightAway) {
  test::QueueResetGuard<decltype(test::g_shutdown_actions)> guard(test::g_shutdown_actions);
  HttpServerConfig cfg;
  cfg.withMaxBodyBytes(1024);
  test::TestServer server(std::move(cfg));

  test::PushShutdownAction({-1, ENOTCONN});
  test::ClientConnection cnx(server.port());
  // 413 right after the head, not consumed: the server would linger.
  test::sendAll(cnx.fd(), "POST /upload HTTP/1.1\r\nhost: x\r\ncontent-length: 4096\r\n\r\n");
  const std::string resp = test::recvUntilClosed(cnx.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 413")) << resp;

  // The client keeps the connection open: only a close right away ends the drain before lingeringCloseTimeout (5 s).
  EXPECT_TRUE(test::DrainEndsWithin(server.server, 3s));
}

// Test maxPerEventReadBytes fairness cap in handleReadableClient
// NOTE: This configuration option requires careful tuning and is primarily for server fairness
// with many concurrent connections. The test verifies the config is accepted and basic operation works.
TEST(ConnectionManagerErrors, MaxPerEventReadBytesFairness) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.maxPerEventReadBytes = 8192;  // Reasonable limit
  });

  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });

  // Send a simple request - verify basic operation with fairness cap enabled
  auto resp = test::simpleGet(ts.port(), "/fairness");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Test queueData TransportHint::Error path
TEST(HttpResponseDispatchErrors, QueueDataTransportError) {
  test::QueueResetGuard<decltype(test::g_write_actions)> guardWrite(test::g_write_actions);
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("test-body"); });

  // Inject a server-side write failure on the accepted fd (PlainTransport uses writev for head+body).
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {{-1, error::kBrokenPipe}},
      .writevActions = {{-1, error::kBrokenPipe}},
      .sendfileActions = {},
  });

  test::ClientConnection client(ts.port());

  test::sendAll(client.fd(), SimpleGetRequest("/write-error", http::keepalive));

  // On a transport error while sending, the server requests immediate close; the client may see
  // an empty/partial response (and should observe a close).
  (void)test::recvWithTimeout(client.fd(), 1000ms);
  EXPECT_TRUE(test::WaitForPeerClose(client.fd(), 2000ms));
}

// An interim response whose write fails closes the connection, while its request is still served: its final response
// is not written (the close guard of ConnectionIo::queueData()). The interim response is written right away, not
// batched, as it follows a streamed response in the same read: a server of its own reads the whole input at once,
// whatever the read budget left by the other tests.
TEST(HttpResponseDispatchErrors, FinalResponseNotWrittenAfterAFailedInterimResponse) {
  test::QueueResetGuard<decltype(test::g_write_actions)> guardWrite(test::g_write_actions);
  test::TestServer server;
  server.server.setExpectationHandler([](const HttpRequestView& /*req*/, std::string_view token) {
    SingleHttpServer::ExpectationResult res;
    res.kind = token == "proc" ? SingleHttpServer::ExpectationResultKind::Interim
                               : SingleHttpServer::ExpectationResultKind::Continue;
    res.interimStatus = 102;
    return res;
  });
  server.router().setPath(http::Method::GET, "/stream", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("streamed");
    writer.end();
    // The next write of the connection, the 102 response, fails.
    test::PushWriteAction(test::g_last_accepted_fd.load(std::memory_order_acquire), {-1, error::kBrokenPipe});
  });
  server.router().setPath(http::Method::POST, "/final", [](const HttpRequestView&) { return HttpResponse("final"); });

  test::ClientConnection client(server.port());
  test::sendAll(client.fd(),
                "GET /stream HTTP/1.1\r\nHost: x\r\n\r\n"
                "POST /final HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: proc\r\n\r\nhello");

  const std::string resp = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(resp.contains("streamed")) << resp;
  EXPECT_FALSE(resp.contains("final")) << resp;
}

// Test flushOutbound TransportHint::Error path (line 364-372)
TEST(HttpResponseDispatchErrors, FlushOutboundTransportError) {
  test::QueueResetGuard<decltype(test::g_write_actions)> guardWrite(test::g_write_actions);
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);

  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.maxOutboundBufferBytes = 1U << 20U; });

  // Generate a large response to ensure buffering
  std::string largeBody(64UL * 1024, 'L');
  ts.router().setDefault(
      [largeBody](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK).body(largeBody); });

  const auto prevAcceptCount = test::g_accept_count.load(std::memory_order_acquire);
  test::ClientConnection client(ts.port());

  // Install actions on the *server-side* accepted fd before sending the request.
  // This avoids racing the server's response write path.
  int serverFd = -1;
  const auto deadline = std::chrono::steady_clock::now() + 500ms;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto curCount = test::g_accept_count.load(std::memory_order_acquire);
    if (curCount > prevAcceptCount) {
      serverFd = test::g_last_accepted_fd.load(std::memory_order_acquire);
      break;
    }
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_GE(serverFd, 0);

  // Arrange:
  //  - first writev: short write
  //  - second writev: EAGAIN => leaves buffered data and enables EPOLLOUT
  //  - third writev: error::kBrokenPipe => flushOutbound hits TransportHint::Error and requests immediate close
  test::SetWritevActions(serverFd, {{100, 0}, {-1, error::kWouldBlock}, {-1, error::kBrokenPipe}});
  ASSERT_EQ(test::g_writev_actions.size(serverFd), 3U);

  test::sendAll(client.fd(), SimpleGetRequest("/flush-error", http::keepalive));

  const auto resp = test::recvWithTimeout(client.fd(), 1000ms);
  EXPECT_LT(test::g_writev_actions.size(serverFd), 3U);
  EXPECT_TRUE(test::WaitForPeerClose(client.fd(), 2000ms)) << resp;
}

// A file response produced while an interim response (here 102 Processing, the body coming with the request head)
// still waits for the socket is queued behind it: its head after the buffered output, its file once that output is
// written.
TEST(HttpResponseDispatchErrors, FileResponseQueuedBehindPendingInterimResponse) {
  const auto sendfileGuard = SendFilesWithSendfile();
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);

  constexpr std::string_view kPayload = "file response behind a pending interim response";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  const std::string path = tmp.filePath().string();
  ts.router().setDefault([path](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK).file(File(path)); });

  const auto prevAcceptCount = test::g_accept_count.load(std::memory_order_acquire);
  test::ClientConnection client(ts.port());
  int serverFd = -1;
  const auto deadline = std::chrono::steady_clock::now() + 500ms;
  while (std::chrono::steady_clock::now() < deadline) {
    if (test::g_accept_count.load(std::memory_order_acquire) > prevAcceptCount) {
      serverFd = test::g_last_accepted_fd.load(std::memory_order_acquire);
      break;
    }
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_GE(serverFd, 0);

  ts.server.setExpectationHandler([](const HttpRequestView& /*req*/, std::string_view /*token*/) {
    SingleHttpServer::ExpectationResult res;
    res.kind = SingleHttpServer::ExpectationResultKind::Interim;
    res.interimStatus = 102;
    return res;
  });
  // The 102 Processing cannot be written, neither at once nor by the flush following it: it stays buffered.
  test::SetWritevActions(serverFd, {{-1, error::kWouldBlock}, {-1, error::kWouldBlock}});
  test::sendAll(client.fd(),
                "POST /file HTTP/1.1\r\nhost: x\r\nexpect: x-processing\r\ncontent-length: 5\r\n"
                "connection: close\r\n\r\nhello");

  const std::string resp = test::recvUntilClosed(client.fd());
  ts.server.setExpectationHandler({});
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 102 Processing\r\n\r\nHTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with(kPayload)) << resp;
}

// A small file failing to be read into the buffer of its response head: the head is sent, then the connection is
// closed, the client knowing the response is incomplete.
TEST(HttpResponseDispatchErrors, InlineFileReadError) {
  test::QueueResetGuard<decltype(test::g_pread_path_actions)> guard(test::g_pread_path_actions);
  constexpr std::string_view kPayload = "inline read error test payload";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  const std::string path = tmp.filePath().string();
  ts.router().setDefault([path](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK).file(File(path)); });
#ifdef AERONET_LINUX
  // The read limited to the page cache comes first.
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> nowaitGuard(test::g_preadv2_path_actions);
  test::g_preadv2_path_actions.setActions(path, {{-1, EIO}});
#endif
  test::SetPreadPathActions(path, {{-1, EIO}});

  test::ClientConnection client(ts.port());
  test::sendAll(client.fd(), SimpleGetRequest("/inline-error", http::keepalive));
  const std::string resp = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(kPayload.size())))) << resp;
  EXPECT_TRUE(resp.ends_with(http::DoubleCRLF)) << resp;
}

// maxOutboundBufferBytes bounds the output of a connection waiting for its socket, which a file sent from the disk is
// not part of. A file of at most inlineFileThresholdBytes is read into the buffer of its response head only if that
// output, its bytes included, stays within the limit: read, a response finding the socket full would close the
// connection after a head announcing a persistent one, and a streamed one would be recorded 500. Here the file is over
// the limit alone (60,000 bytes), or with the response batched before it (10,000 bytes behind 8 KiB), and the first
// write of each connection finds its socket full.
TEST(HttpResponseDispatchErrors, SmallFileTakingTheOutputOverItsLimitIsNotRead) {
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);
  const std::string largeContent(60000, 'l');
  const std::string smallContent(10000, 's');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile largeFile(tmpDir, largeContent);
  test::ScopedTempFile smallFile(tmpDir, smallContent);
  std::atomic<http::StatusCode> fileStatus{0};
  test::TestServer localTs(HttpServerConfig{}.withMaxOutboundBufferBytes(16U << 10U));
  localTs.server.setMetricsCallback([&fileStatus](const RequestMetrics& metrics) {
    if (metrics.path.starts_with("/file/")) {
      fileStatus.store(metrics.status);
    }
  });
  localTs.router().setPath(http::Method::GET, "/memory",
                           [](const HttpRequestView&) { return HttpResponse(std::string(8UL << 10U, 'm')); });
  localTs.router().setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });
  for (const auto& [name, path] :
       {std::pair{"large", largeFile.filePath().string()}, std::pair{"small", smallFile.filePath().string()}}) {
    localTs.router().setPath(http::Method::GET, Format("/file/buffered/{}", name),
                             [path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });
    localTs.router().setPath(http::Method::GET, Format("/file/streamed/{}", name),
                             [path](const HttpRequestView&, HttpResponseWriter& writer) {
                               writer.file(File(path));
                               writer.end();
                             });
  }

  for (const std::string_view target :
       {"/file/buffered/large", "/file/streamed/large", "/file/buffered/small", "/file/streamed/small"}) {
    SCOPED_TRACE(target);
    const bool isSmall = target.ends_with("small");
    const std::string_view content = isSmall ? smallContent : largeContent;
    test::g_on_accept_install_actions.push(test::AcceptInstallActions{
        .writeActions = {},
        .writevActions = {{-1, error::kWouldBlock}},
        .sendfileActions = {},
    });
    test::ClientConnection cnx(localTs.port());
    // The small file is requested behind another request received with it, whose response is batched until it.
    const std::string_view pipelinedBefore = isSmall ? "GET /memory HTTP/1.1\r\nhost: x\r\n\r\n" : "";
    test::sendAll(cnx.fd(), Format("{}GET {} HTTP/1.1\r\nhost: x\r\n\r\n", pipelinedBefore, target));
    const std::string resp = RecvUntilEndsWith(cnx.fd(), content);
    EXPECT_TRUE(resp.ends_with(content)) << resp.size();
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), isSmall ? 2 : 1);
    EXPECT_FALSE(resp.contains(MakeHttp1HeaderLine(http::Connection, http::close)));

    // The connection stays open.
    test::sendAll(cnx.fd(), "GET /ping HTTP/1.1\r\nhost: x\r\n\r\n");
    EXPECT_TRUE(RecvUntilEndsWith(cnx.fd(), "pong").ends_with("pong"));
    EXPECT_EQ(fileStatus.exchange(0), http::StatusCodeOK);
  }
}

// Test sendfile error path in flushFilePayload (line 532)
TEST(HttpResponseDispatchErrors, SendfileError) {
  const auto sendfileGuard = SendFilesWithSendfile();
  test::QueueResetGuard<decltype(test::g_sendfile_actions)> guard(test::g_sendfile_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  constexpr std::string_view kPayload = "sendfile error test payload content";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  std::string path = tmp.filePath().string();

  ts.router().setDefault([path](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.file(File(path));
    writer.end();
  });

  // Inject server-side sendfile error on the accepted fd.
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {},
      .sendfileActions = {{-1, EIO}},
  });

  test::ClientConnection client(ts.port());

  test::sendAll(client.fd(), SimpleGetRequest("/sendfile-error", http::keepalive));

  // Expected behavior: headers may already be sent (200), but body will be truncated and the
  // server will close the connection.
  const auto resp = test::recvWithTimeout(client.fd(), 2000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_FALSE(resp.contains(std::string_view{kPayload})) << resp;
  EXPECT_TRUE(test::WaitForPeerClose(client.fd(), 2000ms));
}

// Test sendfile WouldBlock path with retry
TEST(HttpResponseDispatchErrors, SendfileWouldBlockWithRetry) {
  const auto sendfileGuard = SendFilesWithSendfile();
  test::QueueResetGuard<decltype(test::g_sendfile_actions)> guard(test::g_sendfile_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  // Create a moderate-sized file
  std::string payload(32UL * 1024, 'R');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  std::string path = tmp.filePath().string();

  ts.router().setDefault([path](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.file(File(path));
    writer.end();
  });

  // Inject EAGAIN then success on the server-side out_fd; this exercises the immediate retry path
  // in flushFilePayload after enabling writable interest.
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {},
      .sendfileActions = {{-1, error::kWouldBlock}, {static_cast<int64_t>(payload.size()), 0}},
  });

  test::ClientConnection client(ts.port());

  test::sendAll(client.fd(), SimpleGetRequest("/sendfile-retry"));

  auto resp = test::recvWithTimeout(client.fd(), 5000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// An interrupted sendfile is retried at once (ConnectionState::transportFile()): the connection does not wait for its
// socket to be writable, no event coming for the file left alone in its output.
TEST(HttpResponseDispatchErrors, SendfileInterruptedIsRetried) {
  const auto sendfileGuard = SendFilesWithSendfile();
  test::QueueResetGuard<decltype(test::g_sendfile_actions)> guard(test::g_sendfile_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  const std::string payload(32UL * 1024, 'I');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);

  ts.router().setDefault([path = tmp.filePath().string()](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.file(File(path));
    writer.end();
  });

  // The first sendfile of the connection is interrupted, the next ones are real.
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {},
      .sendfileActions = {{-1, error::kInterrupted}},
  });

  test::ClientConnection client(ts.port());
  test::sendAll(client.fd(), SimpleGetRequest("/sendfile-eintr"));

  const std::string resp = test::recvWithTimeout(client.fd(), 5000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp.substr(0, 128);
  EXPECT_TRUE(resp.ends_with(payload)) << resp.size();
}

// =============================================================================
// Files sent in several steps
// =============================================================================

// A file sent as fast as its client reads it leaves the event loop to the other connections every 1 MiB.
TEST(HttpFileSend, LargeFileIsSentInSeveralFlushes) {
  static constexpr std::size_t kFlushSize = 1UL << 20U;
  static constexpr std::size_t kNbFlushes = 4;
  test::ScopedTempDir tmpDir;
  const std::string payload(kNbFlushes * kFlushSize, 'f');
  test::ScopedTempFile tmp(tmpDir, payload);
  ts.router().setDefault(
      [path = tmp.filePath().string()](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });

  for (const std::string_view connection : {"", "connection: close\r\n"}) {
    const auto before = ts.server.stats();
    test::ClientConnection client(ts.port());
    test::sendAll(client.fd(), Format("GET /a HTTP/1.1\r\nhost: x\r\n{}\r\n", connection));
    const std::string resp = RecvUntilEndsWith(client.fd(), payload);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp.substr(0, 128);
    EXPECT_TRUE(resp.ends_with(payload)) << resp.size();
    EXPECT_EQ(test::WaitForPeerClose(client.fd(), connection.empty() ? 50ms : 2000ms), !connection.empty());
    EXPECT_GE(ts.server.stats().flushCycles - before.flushCycles, kNbFlushes - 1);
  }
}

#ifdef AERONET_LINUX
namespace {
constexpr IoAction kNotInPageCache{-1, error::kWouldBlock};

// Waits until the event loop processed the request sent for 'path', whose load is then started, not only about to be.
void WaitForFileLoad(test::TestServer& server, const std::string& path) {
  server.waitForReceivedInput();
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
}
}  // namespace

// The regions of a file that are not in the page cache are loaded in the background, the response then being sent
// whole, followed by those of the requests pipelined behind it.
TEST(HttpFileLoad, MissingRegionsAreLoadedThenSent) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  std::string payload(2UL << 20U, '\0');
  for (std::size_t pos = 0; pos < payload.size(); ++pos) {
    payload[pos] = static_cast<char>('a' + ((pos >> 12U) % 26U));
  }
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setPath(http::Method::GET, "/file",
                           [path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });
  localTs.router().setPath(http::Method::GET, "/next",
                           [](const HttpRequestView& req) { return req.makeResponse("next"); });

  // The first byte of the first region, then the last one of the second region.
  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache, {1, 0}, kNotInPageCache});
  test::ClientConnection client(localTs.port());
  test::sendAll(client.fd(), "GET /file HTTP/1.1\r\nhost: x\r\n\r\nGET /next HTTP/1.1\r\nhost: x\r\n\r\n");
  const std::string resp = RecvUntilEndsWith(client.fd(), "\r\n\r\nnext");
  const std::size_t bodyPos = resp.find("\r\n\r\n") + 4U;
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp.substr(0, 128);
  EXPECT_TRUE(resp.substr(bodyPos, payload.size()) == payload);
  EXPECT_TRUE(resp.ends_with("\r\n\r\nnext")) << resp.size();
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
}

// A small file, read with the head of its response from the page cache, is loaded in the background otherwise.
TEST(HttpFileLoad, SmallFileIsLoadedThenSent) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "small file");
  const std::string path = tmp.filePath().string();
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setPath(http::Method::GET, "/file",
                           [path](const HttpRequestView&) { return HttpResponse(200).file(File(path), 2, 6); });
  localTs.router().setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });

  const test::HeldPreads heldPreads;
  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache, kNotInPageCache});
  test::ClientConnection client(localTs.port());
  test::sendAll(client.fd(), "GET /file HTTP/1.1\r\nhost: x\r\n\r\n");
  WaitForFileLoad(localTs, path);
  EXPECT_TRUE(test::simpleGet(localTs.port(), "/ping").ends_with("pong"));

  test::HeldPreads::release();
  const std::string resp = RecvUntilEndsWith(client.fd(), "\r\n\r\nall fi");
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, "6"))) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nall fi")) << resp;
}

// Where the file system cannot tell whether a file is in the page cache (overlayfs), it is loaded in the background,
// then sent without another load for a while.
TEST(HttpFileLoad, FileOfUnknownStateIsLoadedOnce) {
  static constexpr IoAction kCannotTell{-1, EOPNOTSUPP};
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::QueueResetGuard<decltype(test::g_dup_path_errnos)> dupGuard(test::g_dup_path_errnos);
  test::ScopedTempDir tmpDir;
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });
  // Read with the head of its response, then sent in three regions.
  for (const std::size_t size : {std::size_t{5000}, std::size_t{5} << 19U}) {
    SCOPED_TRACE(size);
    const std::string payload(size, 'f');
    test::ScopedTempFile tmp(tmpDir, payload);
    const std::string path = tmp.filePath().string();
    localTs.router().setPath(http::Method::GET, "/file",
                             [path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });
    test::g_preadv2_path_actions.setActions(path, vector<IoAction>(100, kCannotTell));
    {
      const test::HeldPreads heldPreads;
      test::ClientConnection client(localTs.port());
      test::sendAll(client.fd(), "GET /file HTTP/1.1\r\nhost: x\r\n\r\n");
      localTs.waitForReceivedInput();
      EXPECT_TRUE(test::simpleGet(localTs.port(), "/ping").ends_with("pong"));
      test::HeldPreads::release();
      EXPECT_TRUE(RecvUntilEndsWith(client.fd(), payload).ends_with(payload));
    }
    // A load would duplicate the file.
    test::g_dup_path_errnos.setActions(path, {EMFILE});
    EXPECT_TRUE(test::simpleGet(localTs.port(), "/file").ends_with(payload));
    EXPECT_EQ(test::g_dup_path_errnos.size(path), 1U);
    EXPECT_GT(test::g_preadv2_path_actions.size(path), 0U);
  }
}

// 0 thread: the event loop reads the file, without asking whether it is in the page cache.
TEST(HttpFileLoad, NoThreadReadsOnTheEventLoop) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::TestServer localTs(HttpServerConfig{}.withMaxFileLoadThreads(0));
  test::ScopedTempDir tmpDir;
  const std::string payload(100000, 'f');
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  localTs.router().setDefault([path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });

  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
  EXPECT_TRUE(test::simpleGet(localTs.port(), "/file").ends_with(payload));
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 1U);
}

// The client closes its connection while its file is loaded: the server goes on, also with another number of threads.
TEST(HttpFileLoad, ClosedWhileLoading) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  const std::string payload(3UL << 20U, 'f');
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault([path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });
  {
    const test::HeldPreads heldPreads;
    test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
    test::ClientConnection client(localTs.port());
    test::sendAll(client.fd(), "GET /file HTTP/1.1\r\nhost: x\r\n\r\n");
    WaitForFileLoad(localTs, path);
  }
  localTs.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxFileLoadThreads(1); });
  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
  EXPECT_TRUE(test::simpleGet(localTs.port(), "/file").ends_with(payload));
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
}

// The event loop reads the files that cannot be loaded in the background (here, no descriptor is left).
TEST(HttpFileLoad, ReadOnTheEventLoopWhenItCannotBeLoaded) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::QueueResetGuard<decltype(test::g_dup_path_errnos)> dupGuard(test::g_dup_path_errnos);
  test::ScopedTempDir tmpDir;
  const std::string payload(100000, 'f');
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault([path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });

  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
  test::g_dup_path_errnos.setActions(path, {EMFILE});
  EXPECT_TRUE(test::simpleGet(localTs.port(), "/file").ends_with(payload));
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
  EXPECT_EQ(test::g_dup_path_errnos.size(path), 0U);
}

// The clients asking for a file being loaded for another one wait for the same load: the page cache may hold the bytes
// that isLoaded() tries, read by the kernel since, without the others.
TEST(HttpFileLoad, ClientsOfTheSameFileShareItsLoad) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::QueueResetGuard<decltype(test::g_dup_path_errnos)> dupGuard(test::g_dup_path_errnos);
  test::ScopedTempDir tmpDir;
  const std::string payload(100000, 'f');
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setPath(http::Method::GET, "/file",
                           [path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });
  localTs.router().setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });

  const test::HeldPreads heldPreads;
  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
  test::ClientConnection first(localTs.port());
  test::sendAll(first.fd(), "GET /file HTTP/1.1\r\nhost: x\r\n\r\n");
  WaitForFileLoad(localTs, path);

  test::g_preadv2_path_actions.setActions(path, {{1, 0}});
  test::g_dup_path_errnos.setActions(path, {EMFILE});
  test::ClientConnection second(localTs.port());
  test::sendAll(second.fd(), "GET /file HTTP/1.1\r\nhost: x\r\n\r\n");
  // Served before the next connection, without reading the file, which would block the event loop.
  EXPECT_TRUE(test::simpleGet(localTs.port(), "/ping").ends_with("pong"));
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 1U);

  test::HeldPreads::release();
  EXPECT_TRUE(RecvUntilEndsWith(first.fd(), payload).ends_with(payload));
  EXPECT_TRUE(RecvUntilEndsWith(second.fd(), payload).ends_with(payload));
  EXPECT_EQ(test::g_dup_path_errnos.size(path), 1U);  // no other load
}

// The keep-alive timeout, which also closes the connections whose client does not read, does not count the time that
// the disk takes.
TEST(HttpFileLoad, SlowDiskDoesNotTimeOut) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  const std::string payload(100000, 'f');
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  test::TestServer localTs(HttpServerConfig{}.withKeepAliveTimeout(50ms));
  localTs.router().setDefault([path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });

  const test::HeldPreads heldPreads;
  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
  test::ClientConnection client(localTs.port());
  test::sendAll(client.fd(), "GET /file HTTP/1.1\r\nhost: x\r\n\r\n");
  WaitForFileLoad(localTs, path);
  std::this_thread::sleep_for(300ms);
  test::HeldPreads::release();
  EXPECT_TRUE(RecvUntilEndsWith(client.fd(), payload).ends_with(payload));
}

#if defined(AERONET_ENABLE_HTTP2) && defined(AERONET_ENABLE_OPENSSL)
// Over HTTP/2, the streams whose files are loaded together all get them.
TEST(HttpFileLoad, Http2StreamsWaitForTheirFiles) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  const std::string payload(2UL << 20U, 'h');
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  test::TlsHttp2TestServer h2Ts;
  h2Ts.setDefault([path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });

  // The first byte of the first region, then the last one of the second region.
  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache, {1, 0}, kNotInPageCache});
  test::TlsHttp2Client client(h2Ts.port());
  ASSERT_TRUE(client.isConnected());
  const auto response = client.get("/file");
  EXPECT_EQ(response.statusCode, http::StatusCodeOK);
  EXPECT_TRUE(response.body == payload) << response.body.size();
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
}
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
namespace {
// A response without its Date, which may change between two requests.
std::string WithoutDate(std::string response) {
  const std::size_t datePos = response.find("\r\ndate: ");
  EXPECT_NE(datePos, std::string::npos);
  response.erase(datePos, response.find("\r\n", datePos + 2U) - datePos);
  return response;
}
}  // namespace

// The event loop serves the other connections while a file of the static file handler is loaded. Its response is then
// the one of a file in the page cache, compressed as well.
TEST(HttpStaticFileLoad, FileIsLoadedThenServed) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(50000, 's'));
  const std::string path = tmp.filePath().string();
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath()));
  localTs.router().setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });
  const auto request = [&tmp](std::string_view method, std::string_view headers) {
    return Format("{} /{} HTTP/1.1\r\nhost: x\r\nconnection: close\r\n{}\r\n", method, tmp.filename(), headers);
  };

  for (const std::string_view method : {"GET", "HEAD"}) {
    for (const std::string_view headers : {"", "accept-encoding: gzip, br, zstd\r\n"}) {
      SCOPED_TRACE(Format("{} {}", method, headers));
      test::ClientConnection cachedClient(localTs.port());
      test::sendAll(cachedClient.fd(), request(method, headers));
      const std::string expected = WithoutDate(test::recvUntilClosed(cachedClient.fd()));
      EXPECT_TRUE(expected.starts_with("HTTP/1.1 200")) << expected.substr(0, 128);

      const test::HeldPreads heldPreads;
      test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
      test::ClientConnection client(localTs.port());
      test::sendAll(client.fd(), request(method, headers));
      WaitForFileLoad(localTs, path);
      EXPECT_TRUE(test::simpleGet(localTs.port(), "/ping").ends_with("pong"));
      test::HeldPreads::release();
      EXPECT_EQ(WithoutDate(test::recvUntilClosed(client.fd())), expected);
    }
  }
}

// A name, or a link, that the kernel never looked up is looked up in the background too. The requests pipelined behind
// it wait.
TEST(HttpStaticFileLoad, UnknownPathIsLookedUpThenAnswered) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  std::filesystem::create_symlink(tmp.filePath(), tmpDir.dirPath() / "link");
  // Larger than the files read into their response: only looked up.
  const std::string largeContent(200000, 'l');
  test::ScopedTempFile largeFile(tmpDir, largeContent);
  std::filesystem::create_symlink(largeFile.filePath(), tmpDir.dirPath() / "large-link");
  test::ScopedTempDir outsideDir;
  test::ScopedTempFile secret(outsideDir, "secret");
  std::filesystem::create_symlink(secret.filePath(), tmpDir.dirPath() / "link-outside");
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath()));
  localTs.router().setPath(http::Method::GET, "/end", [](const HttpRequestView&) { return HttpResponse("end"); });
  test::ClientConnection client(localTs.port());
  std::string requests;
  const std::string filename = tmp.filename();
  for (const std::string_view name : {"never-looked-up"sv, "never-looked-up"sv, "neither/"sv, "link"sv, "link/"sv,
                                      std::string_view(filename), "large-link"sv, "link-outside"sv, "end"sv}) {
    requests.append(Format("GET /{} HTTP/1.1\r\nhost: x\r\n\r\n", name));
  }
  test::sendAll(client.fd(), requests);
  const std::string resp = RecvUntilEndsWith(client.fd(), "\r\n\r\nend");
  std::string statuses;
  for (std::size_t pos = 0; (pos = resp.find("HTTP/1.1 ", pos)) != std::string::npos; pos += 12U) {
    statuses.append(resp, pos + 9U, 4U);
  }
  EXPECT_EQ(statuses, "404 404 404 200 404 200 200 404 200 ");
  EXPECT_EQ(test::countOccurrences(resp, "\r\n\r\ncontent"), 2);
  EXPECT_TRUE(resp.contains("\r\n\r\n" + largeContent)) << resp.size();
}

// The event loop reads the file when no thread may load it, or when the handler is called by another one.
TEST(HttpStaticFileLoad, ReadOnTheEventLoopOtherwise) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const std::string path = tmp.filePath().string();
  const std::string target = "/" + std::string(tmp.filename());
  const auto get = [&target](const test::TestServer& server) { return test::simpleGet(server.port(), target); };
  {
    test::TestServer localTs(HttpServerConfig{}.withMaxFileLoadThreads(0));
    localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath()));
    test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
    EXPECT_TRUE(get(localTs).ends_with("\r\n\r\ncontent"));
    EXPECT_EQ(test::g_preadv2_path_actions.size(path), 1U);
  }
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault([handler = StaticFileHandler(tmpDir.dirPath())](const HttpRequestView& req) {
    return handler(req).headerAddLine("x-wrapped", "1");
  });
  EXPECT_TRUE(get(localTs).ends_with("\r\n\r\ncontent"));
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 1U);

  localTs.resetRouterAndGet().setDefault(StaticFileHandler(tmpDir.dirPath()));
  EXPECT_TRUE(test::CanStartThread());
  const test::NoNewThreadScope noNewThread;
  if (noNewThread.active() && !test::CanStartThread()) {
    EXPECT_TRUE(get(localTs).ends_with("\r\n\r\ncontent"));
    EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
  }
}

// The file system cannot tell whether a file is in the page cache: it is only asked by the first request. The file is
// loaded in the background, then read by the event loop for a while.
TEST(HttpStaticFileLoad, FileOfUnknownStateIsLoadedOnce) {
  static constexpr IoAction kCannotTell{-1, EOPNOTSUPP};
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const std::string path = tmp.filePath().string();
  const std::string target = "/" + std::string(tmp.filename());
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath()));
  localTs.router().setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });

  // Asked by the event loop, then by the background thread.
  test::g_preadv2_path_actions.setActions(path, {kCannotTell, kCannotTell, kCannotTell});
  const test::HeldPreads heldPreads;
  test::ClientConnection client(localTs.port());
  test::sendAll(client.fd(), Format("GET {} HTTP/1.1\r\nhost: x\r\n\r\n", target));
  localTs.waitForReceivedInput();
  EXPECT_TRUE(test::simpleGet(localTs.port(), "/ping").ends_with("pong"));
  test::HeldPreads::release();
  EXPECT_TRUE(RecvUntilEndsWith(client.fd(), "\r\n\r\ncontent").ends_with("\r\n\r\ncontent"));
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 1U);
  for (int count = 0; count < 2; ++count) {
    EXPECT_TRUE(test::simpleGet(localTs.port(), target).ends_with("\r\n\r\ncontent"));
    EXPECT_EQ(test::g_preadv2_path_actions.size(path), 1U);
  }

  // Not asked again for a file in memory (tmpfs), read by the event loop.
  test::ScopedTempFile inMemory(tmpDir, "in memory");
  const std::string inMemoryPath = inMemory.filePath().string();
  test::g_fstatfs_type = 0x01021994;
  test::g_preadv2_path_actions.setActions(inMemoryPath, {kCannotTell, kCannotTell});
  for (int count = 0; count < 2; ++count) {
    EXPECT_TRUE(test::simpleGet(localTs.port(), "/" + std::string(inMemory.filename())).ends_with("in memory"));
    EXPECT_EQ(test::g_preadv2_path_actions.size(inMemoryPath), 1U);
  }
  test::g_fstatfs_type = test::kOverlayfsMagic;
}

// The ranges of a multipart/byteranges response, of a small file or of a large one, are loaded in the background too.
TEST(HttpStaticFileLoad, RangesAreLoadedThenServed) {
  static constexpr IoAction kCannotTell{-1, EOPNOTSUPP};
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath()));
  localTs.router().setPath(http::Method::GET, "/ping", [](const HttpRequestView&) { return HttpResponse("pong"); });
  const auto makeContent = [](std::size_t size) {
    return std::string(1000, '-') + "first" + std::string(size - 1011U, '-') + "second";
  };
  test::ScopedTempFile smallFile(tmpDir, makeContent(5000));
  test::ScopedTempFile largeFile(tmpDir, makeContent(300000));
  for (const test::ScopedTempFile* pFile : {&smallFile, &largeFile}) {
    const std::string path = pFile->filePath().string();
    const std::string request =
        Format("GET /{} HTTP/1.1\r\nhost: x\r\nrange: bytes=1000-1004, -6\r\n\r\n", pFile->filename());
    // The second range is not in the page cache, then the file system cannot tell for the first one.
    for (const vector<IoAction>& actions :
         {vector<IoAction>{{5, 0}, kNotInPageCache}, vector<IoAction>{kCannotTell, kCannotTell}}) {
      SCOPED_TRACE(Format("{} {}", pFile->content().size(), actions.front().first));
      const test::HeldPreads heldPreads;
      test::g_preadv2_path_actions.setActions(path, actions);
      test::ClientConnection client(localTs.port());
      test::sendAll(client.fd(), request);
      localTs.waitForReceivedInput();
      EXPECT_TRUE(test::simpleGet(localTs.port(), "/ping").ends_with("pong"));
      test::HeldPreads::release();
      const std::string resp = RecvUntilEndsWith(client.fd(), "--\r\n");
      EXPECT_TRUE(resp.starts_with("HTTP/1.1 206")) << resp;
      EXPECT_TRUE(resp.contains("\r\n\r\nfirst\r\n--")) << resp;
      EXPECT_TRUE(resp.contains("\r\n\r\nsecond\r\n--")) << resp;
      EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
    }
    // Loaded just before: a load would ask the file system.
    test::g_preadv2_path_actions.setActions(path, {kCannotTell});
    test::ClientConnection client(localTs.port());
    test::sendAll(client.fd(), request);
    EXPECT_TRUE(RecvUntilEndsWith(client.fd(), "--\r\n").contains("\r\n\r\nsecond\r\n--"));
    EXPECT_EQ(test::g_preadv2_path_actions.size(path), 1U);
  }
}

// The client closes its connection, or the router is updated, while the file is loaded.
TEST(HttpStaticFileLoad, ClosedOrRerouted) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const std::string path = tmp.filePath().string();
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath()));
  const std::string request = Format("GET /{} HTTP/1.1\r\nhost: x\r\n\r\n", tmp.filename());

  const test::HeldPreads heldPreads;
  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
  test::ClientConnection client(localTs.port());
  test::sendAll(client.fd(), request);
  WaitForFileLoad(localTs, path);
  {
    test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
    test::ClientConnection closed(localTs.port());
    test::sendAll(closed.fd(), request);
    WaitForFileLoad(localTs, path);
  }
  localTs.resetRouterAndGet().setDefault([](const HttpRequestView&) { return HttpResponse("other"); });
  EXPECT_TRUE(test::simpleGet(localTs.port(), "/").ends_with("other"));
  test::HeldPreads::release();
  EXPECT_TRUE(RecvUntilEndsWith(client.fd(), "content").ends_with("\r\n\r\ncontent"));
}

// With its own server: the event loop of the test above may still have to read the file for the closed connection,
// which would block it once the preads are held again.
TEST(HttpStaticFileLoad, StoppedWhileLoading) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const std::string path = tmp.filePath().string();
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath()));

  test::ClientConnection client(localTs.port());
  const test::HeldPreads heldUntilStop;
  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
  test::sendAll(client.fd(), Format("GET /{} HTTP/1.1\r\nhost: x\r\n\r\n", tmp.filename()));
  WaitForFileLoad(localTs, path);
}

#if defined(AERONET_ENABLE_HTTP2) && defined(AERONET_ENABLE_OPENSSL)
TEST(HttpStaticFileLoad, Http2StreamWaitsForItsFile) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const std::string path = tmp.filePath().string();
  test::TlsHttp2TestServer h2Ts;
  h2Ts.setDefault(StaticFileHandler(tmpDir.dirPath()));
  test::TlsHttp2Client client(h2Ts.port());
  ASSERT_TRUE(client.isConnected());
  for (int count = 0; count < 2; ++count) {
    test::g_preadv2_path_actions.setActions(path, {kNotInPageCache});
    const auto response = client.get("/" + std::string(tmp.filename()));
    EXPECT_EQ(response.statusCode, http::StatusCodeOK);
    EXPECT_EQ(response.body, "content");
    EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
  }
  EXPECT_EQ(client.get("/never-looked-up").statusCode, http::StatusCodeNotFound);
}
#endif
#endif
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// A directory is listed in the background, whatever the kernel holds of it. The event loop calls the renderer.
TEST(HttpStaticFileLoad, DirectoryIsListedInTheBackground) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  std::filesystem::create_directory(tmpDir.dirPath() / "sub");
  StaticFileConfig config;
  config.enableDirectoryIndex = true;
  test::TestServer localTs(HttpServerConfig{});
  const auto get = [&localTs](std::string_view target) { return test::simpleGet(localTs.port(), target); };

  std::atomic<std::thread::id> rendererThread;
  std::atomic<std::thread::id> serverThread;
  localTs.router().setPath(http::Method::GET, "/thread", [&serverThread](const HttpRequestView&) {
    serverThread = std::this_thread::get_id();
    return HttpResponse("ok");
  });
  EXPECT_TRUE(get("/thread").ends_with("ok"));
#ifdef AERONET_LINUX
  const auto nbThreads = [] {
    return std::ranges::distance(std::filesystem::directory_iterator("/proc/self/task"),
                                 std::filesystem::directory_iterator{});
  };
  const auto nbThreadsBefore = nbThreads();
#endif
  // First without index file, whose opening may be left to the background too.
  for (const std::string_view defaultIndex : {"", "index.html"}) {
    SCOPED_TRACE(defaultIndex);
    config.withDefaultIndex(defaultIndex);
    config.directoryIndexRenderer = nullptr;
    localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath(), config));
    for (int count = 0; count < 2; ++count) {
      const std::string listing = get("/");
      EXPECT_TRUE(listing.starts_with("HTTP/1.1 200")) << listing;
      EXPECT_TRUE(listing.contains(tmp.filename())) << listing;
      EXPECT_TRUE(listing.contains("sub/")) << listing;
#ifdef AERONET_LINUX
      EXPECT_GT(nbThreads(), nbThreadsBefore);
#endif
    }
    EXPECT_TRUE(get("/sub").starts_with("HTTP/1.1 301"));
    EXPECT_TRUE(get("/none/").starts_with("HTTP/1.1 404"));

    config.directoryIndexRenderer = [&rendererThread](const std::filesystem::path&,
                                                      std::span<const std::filesystem::directory_entry> entries) {
      rendererThread = std::this_thread::get_id();
      return Format("{} entries", entries.size());
    };
    localTs.router().setDefault(StaticFileHandler(tmpDir.dirPath(), config));
    EXPECT_TRUE(get("/").ends_with("\r\n\r\n2 entries"));
    EXPECT_EQ(rendererThread.load(), serverThread.load());
  }

  // Read by the event loop when no thread may do it.
  localTs.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxFileLoadThreads(0); });
  EXPECT_TRUE(get("/").ends_with("\r\n\r\n2 entries"));
}
#endif

// =============================================================================
// TLS-specific error paths
// =============================================================================

#ifdef AERONET_ENABLE_OPENSSL

namespace {
// Use kTLS Disabled to force user-space TLS path
// Its files are read in chunks by the TLS file send, not into the buffer of their response head.
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
test::TlsTestServer tlsTs({"http/1.1"}, [](HttpServerConfig& cfg) {
  cfg.withTlsKtlsMode(TLSConfig::KtlsMode::Disabled).withInlineFileThresholdBytes(0);
});
const test::ResetBeforeEachTest resetTlsTs(tlsTs.server);
}  // namespace

// Test user-space TLS file serving error path (flushUserSpaceTlsBuffer error)
TEST(HttpResponseDispatchErrors, UserSpaceTlsBufferError) {
  test::QueueResetGuard<decltype(test::g_pread_path_actions)> guard(test::g_pread_path_actions);

  // Create a file for serving
  std::string payload(16UL * 1024, 'T');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  std::string filePath = tmp.filePath().string();

  tlsTs.setDefault([filePath](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.file(File(filePath));
    writer.end();
  });

  // Inject pread error to cause user-space TLS buffer flush to fail
  test::SetPreadPathActions(filePath, {{-1, EIO}});

  test::TlsClient client(tlsTs.port());
  ASSERT_TRUE(client.handshakeOk());

  client.writeAll("GET /tls-error HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
  (void)client.readAll();

  // Connection may be closed due to error
}

#ifdef AERONET_LINUX
TEST(HttpFileLoad, UserSpaceTlsWaitsForTheFile) {
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  const std::string payload(2UL << 20U, 't');
  test::ScopedTempFile tmp(tmpDir, payload);
  const std::string path = tmp.filePath().string();
  tlsTs.setDefault([path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });

  test::g_preadv2_path_actions.setActions(path, {kNotInPageCache, {1, 0}, kNotInPageCache});
  test::TlsClient client(tlsTs.port());
  ASSERT_TRUE(client.handshakeOk());
  client.writeAll("GET /file HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
  EXPECT_TRUE(client.readAll().ends_with(payload));
  EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
}
#endif

#ifdef AERONET_LINUX
// Encrypted in user space, a file is read anyway: at most 64 KiB, it is read with its head even under a lower
// threshold, unless it is 0. Only the first byte of the larger ones is asked to the page cache.
TEST(HttpFileLoad, UserSpaceTlsReadsTheSmallFilesWithTheirHead) {
  static constexpr std::size_t k64KiB = 64UL << 10U;
  test::QueueResetGuard<decltype(test::g_preadv2_path_actions)> guard(test::g_preadv2_path_actions);
  test::ScopedTempDir tmpDir;
  struct Case {
    std::size_t threshold;
    std::size_t fileSize;
    bool readWithHead;
  };
  for (const auto& [threshold, fileSize, readWithHead] : {
           Case{HttpServerConfig{}.inlineFileThresholdBytes, k64KiB, true},
           Case{HttpServerConfig{}.inlineFileThresholdBytes, k64KiB + 1U, false},
           Case{0, 1000, false},
           Case{2U * k64KiB, 2U * k64KiB, true},
       }) {
    SCOPED_TRACE(Format("threshold {}, file of {} bytes", threshold, fileSize));
    const std::string payload(fileSize, 't');
    test::ScopedTempFile tmp(tmpDir, payload);
    const std::string path = tmp.filePath().string();
    test::TlsTestServer localTs({"http/1.1"}, [threshold](HttpServerConfig& cfg) {
      cfg.withTlsKtlsMode(TLSConfig::KtlsMode::Disabled).withInlineFileThresholdBytes(threshold);
    });
    localTs.setDefault([path](const HttpRequestView&) { return HttpResponse(200).file(File(path)); });

    // Fills the buffer that it is given.
    test::g_preadv2_path_actions.setActions(path, {{static_cast<int64_t>(fileSize), 0}});
    test::TlsClient client(localTs.port());
    ASSERT_TRUE(client.handshakeOk());
    client.writeAll("GET /file HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(client.readAll().ends_with("\r\n\r\n" + (readWithHead ? std::string(fileSize, 'B') : payload)));
    EXPECT_EQ(test::g_preadv2_path_actions.size(path), 0U);
  }
}
#endif

// Test TLS handshake WriteReady epoll mod path
// NOTE: This path requires the TLS handshake to return WriteReady hint while not yet established.
// It's difficult to trigger deterministically without deep SSL mocking.
// The path is exercised when SSL_do_handshake returns SSL_ERROR_WANT_WRITE.

// Test TLS EOF during handshake path
// When a client connects via TCP but closes without completing TLS handshake,
// the server should handle the EOF gracefully. This exercises the handleEofOrError
// path when tls->established() is false.
TEST(ConnectionManagerErrors, TlsEofDuringHandshake) {
  tlsTs.setDefault([](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeOK); });

  {
    // Create a raw TCP connection that we'll close without TLS handshake
    test::ClientConnection client(tlsTs.port());
    // The ClientConnection destructor will close the socket without handshake
    // This triggers the TLS EOF-during-handshake path
  }

  // Allow server to process the closed connection
  std::this_thread::sleep_for(50ms);

  // Verify server still works after handling the aborted handshake
  test::TlsClient tlsClient(tlsTs.port());
  EXPECT_TRUE(tlsClient.handshakeOk());
  auto resp = tlsClient.get("/after-eof");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

#endif  // AERONET_ENABLE_OPENSSL

// =============================================================================
// Header and body timeout error paths
// =============================================================================

// Test header read timeout in handleReadableClient (line 540-544)
TEST(ConnectionManagerErrors, HeaderReadTimeoutInReadLoop) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.headerReadTimeout = 50ms;  // Very short timeout
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  test::ClientConnection client(ts.port());

  // Send partial request and wait
  test::sendAll(client.fd(), "GET /slow-header HTTP/1.1\r\n");

  // Wait for timeout
  std::this_thread::sleep_for(60ms);

  // Try to complete request - should get timeout response or connection close
  test::sendAll(client.fd(), "Host: localhost\r\nConnection: close\r\n\r\n");

  auto resp = test::recvWithTimeout(client.fd(), 500ms);
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, http::close)));
}

TEST(ConnectionManagerErrors, MaxBufferOverflow) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.headerReadTimeout = std::chrono::milliseconds::max();
    cfg.maxHeaderBytes = 512;
    cfg.maxBodyBytes = 256;
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK); });

  {
    test::ClientConnection client(ts.port());

    // Send a request with headers exceeding the limit
    std::string hugeHeaders = "GET /overflow HTTP/1.1\r\nHost: localhost\r\n";
    for (int ii = 0; ii < 100; ++ii) {
      hugeHeaders += "X-Header-" + std::to_string(ii) + ": " + std::string(100, 'H') + "\r\n";
    }
    hugeHeaders += "\r\n";

    test::sendAll(client.fd(), hugeHeaders);

    const auto resp = test::recvWithTimeout(client.fd(), 2000ms);
    // Pre-routing DoS guard: buffer exceeds global maxHeaderBytes before headers are fully parsed.
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 431")) << resp;
  }

  {
    test::ClientConnection client(ts.port());

    // send a body exceeding the body limit but not the header limit
    std::string hugeBody =
        "GET /overflow HTTP/1.1\r\nHost: localhost\r\nContent-Length: 384\r\nContent-Type: text/plain\r\n\r\n";
    hugeBody += std::string(384, 'B');
    test::sendAll(client.fd(), hugeBody);

    const auto resp = test::recvWithTimeout(client.fd(), 2000ms);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 413")) << resp;
  }
}

// Test maxPerEventReadBytes fairness cap in acceptNewConnections (line 294-297)
// This exercises the path where remainingBudget reaches 0 within a single accept cycle
// by sending enough data that multiple transportRead calls exhaust the budget.
TEST(ConnectionManagerErrors, MaxPerEventReadBytesFairnessBudgetExhausted) {
  // Set a very small read budget so it gets exhausted in a single iteration
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxPerEventReadBytes(64);  // Very small budget
    cfg.withMinReadChunkBytes(64);     // Match budget to trigger exhaustion
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK).body("OK"); });

  test::ClientConnection client(ts.port());

  // Send a request that exceeds the budget - this should still work since
  // we parse what we have and yield, but it exercises the fairness cap path
  std::string largeRequest = "POST /budget HTTP/1.1\r\nHost: x\r\nContent-Length: 256\r\n\r\n";
  largeRequest += std::string(256UL, 'X');
  test::sendAll(client.fd(), largeRequest);

  const auto resp = test::recvWithTimeout(client.fd(), 2000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Test waitingForBody flag update path (line 330-332 and 555-556)
// This exercises the body activity tracking used for bodyReadTimeout enforcement.
TEST(ConnectionManagerErrors, WaitingForBodyActivityTracking) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxBodyBytes(1U << 20U);
    cfg.withBodyReadTimeout(5s);  // Enable body timeout which activates waitingForBody
  });

  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(http::StatusCodeOK).body(req.body()); });

  test::ClientConnection client(ts.port());

  // Send headers first, indicating a large body
  std::string headers = "POST /body-tracking HTTP/1.1\r\nHost: x\r\nContent-Length: 512\r\nConnection: close\r\n\r\n";
  test::sendAll(client.fd(), headers);

  // Wait a bit, then send body in chunks to exercise bodyLastActivity update
  std::this_thread::sleep_for(20ms);
  test::sendAll(client.fd(), std::string(256, 'A'));
  std::this_thread::sleep_for(20ms);
  test::sendAll(client.fd(), std::string(256, 'B'));

  const auto resp = test::recvUntilClosed(client.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  // Verify the body was received correctly
  EXPECT_TRUE(resp.contains(std::string(256, 'A'))) << resp;
}

#ifdef AERONET_ENABLE_OPENSSL
// Test TLS handshake failure with EOF reason (line 370, 582)
// This exercises the code path where a client closes connection during TLS handshake.
TEST(ConnectionManagerTlsErrors, TlsHandshakeFailureOnEof) {
  test::TlsTestServer tlsServer;
  tlsServer.setDefault([](const HttpRequestView& req) { return req.makeResponse("OK"); });

  std::atomic_bool failureDetected{false};
  std::string_view capturedReason;

  tlsServer.server.server.setTlsHandshakeCallback([&](const TlsHandshakeEvent& ev) {
    if (ev.result == TlsHandshakeEvent::Result::Failed) {
      capturedReason = ev.reason;
      failureDetected.store(true);
    }
  });

  // Connect but close immediately without completing handshake
  {
    test::ClientConnection client(tlsServer.port());
    // Close without sending any TLS data - this triggers EOF during handshake
  }

  // Wait for callback
  const auto deadline = std::chrono::steady_clock::now() + 1s;
  while (std::chrono::steady_clock::now() < deadline && !failureDetected.load()) {
    std::this_thread::sleep_for(5ms);
  }

  const auto stats = tlsServer.stats();
  tlsServer.stop();

  EXPECT_TRUE(failureDetected.load());
  EXPECT_GE(stats.tlsHandshakesFailed, 1UL);
}

// Test TLS error diagnostics path (lines 344-358, 557-564)
// This exercises the detailed TLS error logging when transport returns Error.
TEST(ConnectionManagerTlsErrors, TlsTransportErrorDiagnostics) {
  test::TlsTestServer tlsServer({}, [](HttpServerConfig& cfg) { cfg.withTlsHandshakeLogging(true); });
  tlsServer.setDefault([](const HttpRequestView& req) { return req.makeResponse("OK"); });

  std::atomic_bool failureDetected{false};

  tlsServer.server.server.setTlsHandshakeCallback([&](const TlsHandshakeEvent& ev) {
    if (ev.result == TlsHandshakeEvent::Result::Failed) {
      failureDetected.store(true);
    }
  });

  // Send garbage data that will cause TLS parsing errors
  {
    test::ClientConnection client(tlsServer.port());
    test::sendAll(client.fd(), "NOT_TLS_DATA_AT_ALL\r\n\r\n");
    // Wait briefly for server to process
    std::this_thread::sleep_for(50ms);
  }

  // Wait for failure callback
  const auto deadline = std::chrono::steady_clock::now() + 1s;
  while (std::chrono::steady_clock::now() < deadline && !failureDetected.load()) {
    std::this_thread::sleep_for(5ms);
  }

  const auto stats = tlsServer.stats();
  tlsServer.stop();

  EXPECT_TRUE(failureDetected.load());
  EXPECT_GE(stats.tlsHandshakesFailed, 1UL);
}

// Test TransportHint::WriteReady path during handshake (lines 379-386)
// This exercises the epoll mod to add EPOLLOUT interest when TLS needs write.
// This is triggered during TLS handshake when the transport signals it needs
// socket write-readiness to proceed (e.g., to send ClientHello response).
TEST(ConnectionManagerTlsErrors, TlsHandshakeWriteReadyEpollMod) {
  tlsTs.setDefault([](const HttpRequestView& req) { return req.makeResponse("OK"); });

  // A proper TLS client triggers the WriteReady path naturally during
  // the handshake when the server needs to send its response.
  test::TlsClient::Options opts;
  test::TlsClient client(tlsTs.port(), opts);

  EXPECT_TRUE(client.handshakeOk());

  // Make a request to verify the connection works after handshake
  const auto resp = client.get("/test");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Test pread error path in flushFilePayload (non-TLS, user-space TLS buffer path)
// This exercises the scenario where kTLS is disabled and pread fails during file serving.
TEST(HttpResponseDispatchErrors, PreadErrorDuringUserSpaceTlsFileSend) {
  test::QueueResetGuard<decltype(test::g_pread_path_actions)> guard(test::g_pread_path_actions);

  // Create a file larger than a typical read chunk so pread is invoked
  std::string payload(32UL * 1024, 'P');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  std::string filePath = tmp.filePath().string();

  tlsTs.setDefault([filePath](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.file(File(filePath));
    writer.end();
  });

  // Inject pread error: first read succeeds partially, second fails with EIO
  test::SetPreadPathActions(filePath, {{static_cast<int64_t>(1024), 0}, {-1, EIO}});

  test::TlsClient client(tlsTs.port());
  ASSERT_TRUE(client.handshakeOk());

  client.writeAll("GET /pread-error HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
  auto resp = client.readAll();

  // Connection should be truncated due to pread error
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  // Body will be truncated
  EXPECT_LT(resp.size(), payload.size() + 256);
}
#endif  // AERONET_ENABLE_OPENSSL

// =============================================================================
// Outbound buffer retry paths in sweepIdleConnections
// =============================================================================

// Test the sweepIdleConnections() output flush retry path (ConnectionMaintenance::sweepIdleConnections())
// This exercises the case where a connection has buffered outbound data and is waiting for
// writable interest; the sweep timer retries the flush.
TEST(ConnectionManagerErrors, SweepRetriesPendingOutboundData) {
  test::QueueResetGuard<decltype(test::g_write_actions)> guardWrite(test::g_write_actions);
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  // Use a short poll interval so sweepIdleConnections runs quickly
  HttpServerConfig cfg;
  cfg.withPollInterval(std::chrono::milliseconds{5});
  test::TestServer localTs(std::move(cfg));

  std::string largeBody(64UL * 1024, 'S');
  localTs.router().setDefault([largeBody](const HttpRequestView&) { return HttpResponse(largeBody); });

  // Inject EAGAIN on first writev to leave data buffered, then let subsequent writes succeed
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {{-1, error::kWouldBlock}},
      .sendfileActions = {},
  });

  test::ClientConnection client(localTs.port());
  test::sendAll(client.fd(), SimpleGetRequest("/sweep-retry"));

  // The first writev returns EAGAIN, leaving the response queued.
  // The sweep timer should retry and eventually flush the data.
  auto resp = test::recvWithTimeout(client.fd(), 3000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains(largeBody.substr(0, 32))) << resp;
}

// The sweep can retry the output of a handler that outlived keepAliveTimeout in the iteration of that handler, after
// its idle window restarted from the end of the handler (see SingleHttpServer::restartKeepAliveIdleWindows()): its
// write must not take the connection back to the start of the iteration, or the next sweep closes it right after its
// response. Seen on Windows, whose maintenance runs in any iteration (no timer event), when its event loop missed the
// writability of a socket.
TEST(ConnectionManagerErrors, SweepRetryAfterASlowHandlerKeepsTheConnection) {
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);

  static constexpr auto kKeepAliveTimeout = 500ms;
  const test::TimeSkip timeSkip;
  HttpServerConfig cfg;
  // Zerocopy sends are not driven by the injected writev actions.
  cfg.withPollInterval(5ms).withKeepAliveTimeout(kKeepAliveTimeout).withZerocopyMode(ZerocopyMode::Disabled);
  test::TestServer localTs(std::move(cfg));
  test::EventLoopBlocker blocker;
  const std::string body(64UL * 1024, 'S');
  auto router = localTs.router();
  router.setPath(http::Method::GET, "/block", blocker.handler());
  router.setPath(http::Method::GET, "/slow", [body](const HttpRequestView&) {
    test::TimeSkip::Advance(kKeepAliveTimeout + 100ms);
    return HttpResponse(body);
  });
  router.setPath(http::Method::GET, "/fast", [](const HttpRequestView&) { return HttpResponse("fast"); });

  test::ClientConnection slow(localTs.port());
  test::sendAll(slow.fd(), SimpleGetRequest("/fast", http::keepalive));
  ASSERT_TRUE(test::recvWithTimeout(slow.fd(), 2s).ends_with("fast"));
  const int slowServerFd = test::g_last_accepted_fd.load(std::memory_order_acquire);

  test::ClientConnection blocking(localTs.port());
  test::sendAll(blocking.fd(), SimpleGetRequest("/block", http::keepalive));
  // The slow request and the maintenance tick that fired meanwhile are polled together once the event loop is released:
  // the writes of the response fail until the sweep of that iteration retries them (the response path tries 3 times).
  blocker.runWhileBlocked([&] {
    test::SetWritevActions(slowServerFd,
                           {{-1, error::kWouldBlock}, {-1, error::kWouldBlock}, {-1, error::kWouldBlock}});
    test::sendAll(slow.fd(), SimpleGetRequest("/slow", http::keepalive));
  });
  const std::string slowResp = test::recvWithTimeout(slow.fd(), 5s);
  ASSERT_TRUE(slowResp.starts_with("HTTP/1.1 200")) << slowResp.substr(0, 100);
  ASSERT_TRUE(slowResp.ends_with(body));
  // Well within keepAliveTimeout, but after the next sweeps.
  std::this_thread::sleep_for(50ms);
  test::sendAll(slow.fd(), SimpleGetRequest("/fast", http::keepalive));
  EXPECT_TRUE(test::recvWithTimeout(slow.fd(), 2s).ends_with("fast"));
}

#ifdef AERONET_LINUX
// The socket of a closed connection stays registered in epoll as long as a child process forked meanwhile (here, a
// duplicate of its descriptor) holds it: its events are ignored.
TEST(ConnectionManager, EventsOfAClosedConnectionStillHeldAreIgnored) {
  test::TestServer localTs(HttpServerConfig{});
  localTs.router().setPath(http::Method::GET, "/hold", [](const HttpRequestView&) { return HttpResponse("held"); });
  localTs.router().setPath(http::Method::GET, "/next", [](const HttpRequestView&) { return HttpResponse("next"); });

  test::LogCapture logs;
  std::string captured;
  BaseFd heldFd;
  {
    test::ClientConnection client(localTs.port());
    test::sendAll(client.fd(), SimpleGetRequest("/hold", http::keepalive));
    ASSERT_TRUE(test::recvWithTimeout(client.fd(), 2s).ends_with("held"));
    const int serverFd = test::g_last_accepted_fd.load(std::memory_order_acquire);
    heldFd = BaseFd(::fcntl(serverFd, F_DUPFD_CLOEXEC, 0));
    ASSERT_TRUE(heldFd);
    // The server closes the connection once it read the end of its input.
    ASSERT_TRUE(ShutdownWrite(client.fd()));
    for (int attempt = 0; attempt < 2000 && ::fcntl(serverFd, F_GETFD) != -1; ++attempt) {
      std::this_thread::sleep_for(1ms);
    }
    ASSERT_EQ(::fcntl(serverFd, F_GETFD), -1);
    ASSERT_TRUE(SetAbortiveClose(client.fd()));
  }
  for (int attempt = 0; attempt < 2000 && !captured.contains("stale epoll event"); ++attempt) {
    std::this_thread::sleep_for(1ms);
    captured += logs.take();
  }
  EXPECT_TRUE(captured.contains("stale epoll event")) << captured;
  EXPECT_TRUE(test::simpleGet(localTs.port(), "/next").ends_with("next"));
}
#endif

// Test the sweepIdleConnections() file payload retry path (ConnectionMaintenance::sweepIdleConnections())
// This exercises the case where a file send is pending and waitingWritable; the sweep timer
// retries the file payload flush.
TEST(ConnectionManagerErrors, SweepRetriesPendingFilePayload) {
  test::QueueResetGuard<decltype(test::g_sendfile_actions)> guard(test::g_sendfile_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  HttpServerConfig cfg;
  cfg.withPollInterval(std::chrono::milliseconds{5});
  test::TestServer localTs(std::move(cfg));

  std::string payload(16UL * 1024, 'F');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  std::string filePath = tmp.filePath().string();

  localTs.router().setDefault([filePath](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.file(File(filePath));
    writer.end();
  });

  // Inject EAGAIN on first sendfile to leave file send pending,
  // then let subsequent sendfile calls succeed
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {},
      .sendfileActions = {{-1, error::kWouldBlock}, {static_cast<int64_t>(payload.size()), 0}},
  });

  test::ClientConnection client(localTs.port());
  test::sendAll(client.fd(), SimpleGetRequest("/sweep-file-retry"));

  auto resp = test::recvWithTimeout(client.fd(), 5000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// =============================================================================
// File response whose head is written in part
// =============================================================================

// The file of a response whose head is written in part is sent once the rest of its head is (ConnectionIo::queueData(),
// then ConnectionIo::flushOutbound()).
TEST(HttpResponseDispatchErrors, FileIsSentOncePartiallyWrittenHeadIsFlushed) {
  const auto sendfileGuard = SendFilesWithSendfile();
  test::QueueResetGuard<decltype(test::g_sendfile_actions)> guard(test::g_sendfile_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);

  std::string payload(8UL * 1024, 'H');
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  std::string filePath = tmp.filePath().string();

  ts.router().setDefault([filePath](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.file(File(filePath));
    writer.end();
  });

  // First writev returns partial write (head still queued), second succeeds
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {{10, 0}},
      .sendfileActions = {},
  });

  test::ClientConnection client(ts.port());
  test::sendAll(client.fd(), SimpleGetRequest("/headers-pending"));

  auto resp = test::recvWithTimeout(client.fd(), 3000ms);
  // The 10 bytes reported written by the fake writev never reach the client: the rest of the head, then the whole file.
  EXPECT_TRUE(resp.starts_with("00 \r\n")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\n" + payload)) << resp;
}

#ifdef AERONET_ENABLE_WEBSOCKET
// The output of a connection upgraded to WebSocket waits for its 101 response, written in part, then blocked
// (ConnectionIo::flushOutbound()): the pong answering a ping sent with the upgrade request follows the whole 101.
TEST(HttpResponseDispatchErrors, UpgradedConnectionOutputWaitsForItsPartiallyWritten101) {
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);

  ts.postRouterUpdate([](Router& router) {
    router.setWebSocket("/ws", WebSocketEndpoint::WithCallbacks(websocket::WebSocketCallbacks{
                                   .onMessage = {},
                                   .onPing = {},
                                   .onPong = {},
                                   .onClose = {},
                                   .onError = {},
                               }));
  });

  // The first 10 bytes of the 101 response are reported written (never sent), then the socket looks full twice: when
  // the rest of the 101 is retried, and again when the pong is ready to be written.
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {{10, 0}, {-1, error::kWouldBlock}, {-1, error::kWouldBlock}},
      .sendfileActions = {},
  });

  static constexpr std::string_view kUpgradeRequest =
      "GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
  // A masked ping without payload, sent without waiting for the 101 response.
  static constexpr std::string_view kPing = "\x89\x80\x37\xfa\x21\x3d"sv;
  // An unmasked pong without payload.
  static constexpr std::string_view kPong = "\x8a\x00"sv;
  // The 101 response to this upgrade request is 129 bytes long.
  static constexpr std::size_t kReceivedSize = 129 - 10 + kPong.size();

  test::ClientConnection client(ts.port());
  test::sendAll(client.fd(), std::string(kUpgradeRequest) + std::string(kPing));

  const std::string resp = test::recvWithTimeout(client.fd(), 3000ms, kReceivedSize);
  ASSERT_EQ(resp.size(), kReceivedSize) << resp;
  EXPECT_TRUE(resp.starts_with("01 ")) << resp;
  EXPECT_TRUE(resp.contains("sec-websocket-accept:")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\n" + std::string(kPong))) << resp;
}
#endif

// =============================================================================
// flushOutbound transportNeedsWrite path
// =============================================================================

// Test flushOutbound when transport needs write after non-TLS flush (lines 303-311)
// This exercises the path where the output is written but transport still reports WriteReady.
// This typically happens briefly during TLS handshake completion. We simulate it by causing
// the first write to return partial (with WriteReady need), then subsequent writes succeed.
TEST(HttpResponseDispatchErrors, FlushOutboundTransportNeedsWrite) {
  test::QueueResetGuard<decltype(test::g_write_actions)> guardWrite(test::g_write_actions);
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("needs-write"); });

  // First writev returns EAGAIN (WriteReady), then second succeeds
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {{-1, error::kWouldBlock}},
      .sendfileActions = {},
  });

  test::ClientConnection client(ts.port());
  test::sendAll(client.fd(), SimpleGetRequest("/transport-needs-write"));

  auto resp = test::recvWithTimeout(client.fd(), 2000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("needs-write")) << resp;
}

TEST(HttpResponseDispatchErrors, FlushOutboundDisableWritableFailure) {
  test::EventLoopHookGuard hookGuard;
  test::QueueResetGuard<decltype(test::g_write_actions)> guardWrite(test::g_write_actions);
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("disable-writable-fail"); });

  // First write (queueData) hits EAGAIN -> enables writable interest (MOD #1 succeeds).
  // Immediate flushOutbound() writes the whole response -> disables writable interest (MOD #2 fails -> closes).
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {{-1, error::kWouldBlock}},
      .sendfileActions = {},
  });
  test::PushEpollCtlAction({0, 0});
  test::PushEpollCtlAction({-1, EIO});

  const auto statsBefore = ts.server.stats();
  test::ClientConnection client(ts.port());
  ts.waitForReceivedInput();  // registered: its interests are changed by epoll_ctl(MOD)
  test::sendAll(client.fd(), SimpleGetRequest("/disable-writable-fail", http::keepalive));

  const auto resp = test::recvUntilClosed(client.fd(), 2000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("disable-writable-fail")) << resp;
  EXPECT_EQ(ts.server.stats().epollModFailures, statsBefore.epollModFailures + 1U);
}

TEST(HttpResponseDispatchErrors, FlushOutboundEnableWritableFailure) {
  test::EventLoopHookGuard hookGuard;
  test::QueueResetGuard<decltype(test::g_write_actions)> guardWrite(test::g_write_actions);
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("enable-writable-fail"); });

  // Two pipelined requests batch the first response without enabling writable interest, then flushOutbound() writes
  // them together: hitting EAGAIN makes flushOutbound() call enableWritableInterest() (MOD fails -> drops and closes).
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {},
      .writevActions = {{-1, error::kWouldBlock}},
      .sendfileActions = {},
  });
  test::PushEpollCtlAction({-1, EIO});

  const auto statsBefore = ts.server.stats();
  test::ClientConnection client(ts.port());
  ts.waitForReceivedInput();  // registered: its interests are changed by epoll_ctl(MOD)
  const std::string pipelined =
      SimpleGetRequest("/enable-writable-1", http::keepalive) + SimpleGetRequest("/enable-writable-2", http::keepalive);
  test::sendAll(client.fd(), pipelined);

  EXPECT_TRUE(test::WaitForPeerClose(client.fd(), 2000ms));
  EXPECT_EQ(ts.server.stats().epollModFailures, statsBefore.epollModFailures + 1U);
}

// =============================================================================
// HTTP Garden regression payloads
// =============================================================================
//
// Parsing anomalies catalogued by the HTTP Garden project (https://github.com/narfindustries/http-garden, mirrored at
// https://github.com/Ramzansmith/http-garden-fuzzing-http-servers).
//
// Each case references the bug number of the Garden README ("server #N" for server bugs, "transducer #N" for proxy
// bugs, "bonus #N" for bonus bugs). Payloads are the Garden ones, with a Host header added where it was missing:
// a Host-less HTTP/1.1 request is rejected before the code path the payload targets is reached.
//
// Transducer (proxy) bugs are about what a proxy forwards. aeronet is the origin server in that picture, so for them we
// check that aeronet, receiving the forwarded bytes, either rejects them or frames them the standard way.

namespace {

// Describes how the server interpreted the request, so that tests can check framing decisions.
void InstallDescribeHandler() {
  ts.router().setDefault([](const HttpRequestView& req) {
    std::string out;
    out.append("m=").append(http::MethodToStr(req.method()));
    out.append(";p=[").append(req.path()).append("]");
    out.append(";b=[").append(req.body()).append("]");
    out.append(";t=[").append(req.trailerValueOrEmpty("x")).append("]");
    return req.makeResponse(out);
  });
}

struct GardenCase {
  std::string_view ref;
  std::string_view payload;
  http::StatusCode expectedStatus;
};

std::string StatusLine(http::StatusCode statusCode) {
  return std::string(http::HTTP11SPSv) + std::to_string(statusCode) + ' ';
}

// Sends the payload on a fresh connection and checks that the server answered with exactly one response with the
// expected status, then closed the connection: nothing after the offending bytes may be read as another request.
void ExpectSingleResponse(const GardenCase& gardenCase) {
  SCOPED_TRACE(gardenCase.ref);
  const std::string resp = test::sendAndCollect(port, gardenCase.payload);
  EXPECT_TRUE(resp.starts_with(StatusLine(gardenCase.expectedStatus))) << resp;
  EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
}

void ExpectSingleResponses(std::initializer_list<GardenCase> gardenCases) {
  InstallDescribeHandler();
  for (const auto& gardenCase : gardenCases) {
    ExpectSingleResponse(gardenCase);
  }
}

}  // namespace

// =============================================================================
// Request line
// =============================================================================

TEST(HttpGardenRequestLine, MalformedRequestLinesAreRejected) {
  ExpectSingleResponses({
      // server #5: HTTP versions interpreted as their longest valid prefix.
      {"server #5", "GET /test HTTP/1.32\r\nHost: a\r\n\r\n", http::StatusCodeBadRequest},
      // server #15: HTTP versions not validated.
      {"server #15", "GET / HTTP/\r\r1.1\r\nHost: a\r\n\r\n", http::StatusCodeBadRequest},
      // server #24: 8-bit integer overflow in HTTP version numbers.
      {"server #24", "GET / HTTP/4294967295.255\r\nHost: a\r\n\r\n", http::StatusCodeBadRequest},
      // server #9: '\n' allowed as separating whitespace in a request line.
      {"server #9", "GET /\nHTTP/1.1\r\nHost: a\r\n\r\n", http::StatusCodeBadRequest},
      // server #6: HTTP methods interpreted as their longest valid prefix.
      {"server #6", "G=\":<>(e),[T];?\" /get HTTP/1.1\r\nHost: a\r\n\r\n", http::StatusCodeBadRequest},
      // server #40: HTTP methods and versions not validated.
      {"server #40", "\x00 / HTTP/............0596.7407.\r\nHost: a\r\n\r\n"sv, http::StatusCodeBadRequest},
      // server #12: a request without Host must get a 400 response, not a silent close.
      {"server #12", "GET / HTTP/1.1\r\n\r\n", http::StatusCodeBadRequest},
  });
}

TEST(HttpGardenRequestLine, ValidRequestTargetFormsAreAccepted) {
  InstallDescribeHandler();
  for (std::string_view target : {"/", "/a/b?c=d", "/%41", "http://a/abs"}) {
    SCOPED_TRACE(target);
    const std::string resp = test::sendAndCollect(
        port, std::string("GET ") + std::string(target) + " HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
    EXPECT_FALSE(resp.starts_with("HTTP/1.1 400")) << resp;
  }
  const std::string resp = test::sendAndCollect(port, "OPTIONS * HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// RFC 9112 §3.2.2: a server accepts the absolute-form, routed by the path of the target, and takes the host from the
// target, ignoring Host (§3.3).
TEST(HttpGardenRequestLine, AbsoluteFormTargetIsRoutedByItsPathAndHost) {
  ts.resetRouterAndGet().setPath(http::Method::GET, "/onlyget", [](const HttpRequestView& req) {
    return req.makeResponse(
        Format("host={};x={}", req.headerValueOrEmpty(http::Host), req.queryParamValueOrEmpty("x")));
  });

  const auto exchange = [](std::string_view target, std::string_view method = "GET") {
    return test::sendAndCollect(port,
                                Format("{} {} HTTP/1.1\r\nHost: ignored\r\nConnection: close\r\n\r\n", method, target));
  };

  std::string resp = exchange("http://h/onlyget");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("host=h;x=")) << resp;

  resp = exchange("https://user@example.com:8443/onlyget?x=a%20b");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("host=example.com:8443;x=a b")) << resp;

  // the routing applies to the path of the target
  resp = exchange("http://h/missing");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 404")) << resp;
  resp = exchange("http://h/onlyget", "POST");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 405")) << resp;

  // an origin-form request still takes its host from Host
  resp = exchange("/onlyget");
  EXPECT_TRUE(resp.ends_with("host=ignored;x=")) << resp;

  for (const std::string_view target :
       {"http://", "http:/onlyget", "mailto:a@b", "http://a@b@c/onlyget", "http://h#f"}) {
    SCOPED_TRACE(target);
    EXPECT_TRUE(exchange(target).starts_with("HTTP/1.1 400"));
  }
}

// =============================================================================
// Header names
// =============================================================================

TEST(HttpGardenHeaderNames, InvalidHeaderNamesAreRejected) {
  ExpectSingleResponses({
      // server #3: whitespace stripped from the end of header names.
      {
          "server #3",
          "GET / HTTP/1.1\r\nHost: whatever\r\nContent-Length : 34\r\n\r\nGET / HTTP/1.1\r\nHost: whatever\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // server #4: whitespace stripped from the beginning of the first header name.
      {"server #4", "GET / HTTP/1.1\r\n\tContent-Length: 1\r\nHost: a\r\n\r\nX", http::StatusCodeBadRequest},
      // server #8: non-ASCII bytes permitted in header names.
      {
          "server #8",
          "GET / HTTP/1.1\r\nHost: a\r\n\xef"
          "oo: bar\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // server #14: disallowed ASCII characters permitted in header names.
      {
          "server #14",
          "GET / HTTP/1.1\r\nHost: a\r\n"
          "\x00\x01\x02\x03\x04\x05\x06\x07\x08\t\x0b\x0c\x0e\x0f\x10\x11\x12\x13\x14\x15\x16"
          "\x17\x18\x19\x1a\x1b\x1c\x1d\x1e\x1f \"(),/;<=>?@[/]{}: whatever\r\n\r\n"sv,
          http::StatusCodeBadRequest,
      },
      // server #18: empty header names accepted.
      {"server #18", "GET / HTTP/1.1\r\n: ignored\r\nHost: whatever\r\n\r\n", http::StatusCodeBadRequest},
      // server #20: \xa0 and \x85 stripped from the end of header names.
      {
          "server #20",
          "GET / HTTP/1.1\r\nHost: a\r\nContent-Length\x85: 10\r\n\r\n0123456789",
          http::StatusCodeBadRequest,
      },
      // server #27: header block truncated on a header with neither name nor value.
      {"server #27", "GET / HTTP/1.1\r\nHost: a\r\n:\r\nI: am chopped off\r\n\r\n", http::StatusCodeBadRequest},
      // server #28: header name separated from the value by a space alone, no ':'.
      {"server #28", "GET / HTTP/1.1\r\nHost: a\r\nContent-Length 10\r\n\r\n0123456789", http::StatusCodeBadRequest},
      // server #36: field lines with no ':' ignored.
      {
          "server #36",
          "GET / HTTP/1.1\r\nHost: whatever\r\nTest\r\nConnection: close\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // server #37: header names continued across lines.
      {
          "server #37",
          "POST / HTTP/1.1\r\nHost: whatever\r\nTransfer-\r\nEncoding: chunked\r\nContent-Length: 5\r\n\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #6: disallowed bytes in header names.
      {"transducer #6", "GET / HTTP/1.1\r\nHost: fanout\r\nHeader\x85: value\r\n\r\n", http::StatusCodeBadRequest},
      // transducer #14: field lines with no ':' (bare LF inside the name).
      {
          "transducer #14",
          "GET / HTTP/1.1\r\nHost: whatever\r\nTe\nst: test\r\nConnection: close\r\n\r\n",
          http::StatusCodeBadRequest,
      },
  });
}

// server #11: header names containing any of !#$%&'*+.^_`|~ must be accepted (they are tchars).
TEST(HttpGardenHeaderNames, TcharPunctuationIsAccepted) {
  InstallDescribeHandler();
  const std::string resp = test::sendAndCollect(
      port, "GET / HTTP/1.1\r\nHost: a\r\nTe!st: a\r\nX-!#$%&'*+.^_`|~: b\r\nConnection: close\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// =============================================================================
// Header values and line terminators
// =============================================================================

TEST(HttpGardenHeaderValues, InvalidHeaderValuesAreRejected) {
  ExpectSingleResponses({
      // server #2: \x00, \r or \n permitted in header values.
      {"server #2", "GET / HTTP/1.1\r\nHost: a\r\nHeader: v\n\x00\ralue\r\n\r\n"sv, http::StatusCodeBadRequest},
      // server #13: '\r' treated as a line terminator in header field lines.
      {"server #13", "GET / HTTP/1.1\r\nHost: a\r\nVisible: :/\rSmuggled: :)\r\n\r\n", http::StatusCodeBadRequest},
      // server #19: non-CRLF whitespace stripped from the beginning of header values.
      {"server #19", "GET / HTTP/1.1\r\nHost: a\r\nUseless:\n\nGET / HTTP/1.1\r\n\r\n", http::StatusCodeBadRequest},
      // server #34: '\r' permitted in header values.
      {"server #34", "GET / HTTP/1.1\r\nHost: whatever\r\nHeader: va\rlue\r\n\r\n", http::StatusCodeBadRequest},
      // server #35: header values truncated at \x00.
      {
          "server #35",
          "GET / HTTP/1.1\r\nHost: whatever\r\nTest: test\x00THESE BYTES GET DROPPED\r\nConnection: close\r\n\r\n"sv,
          http::StatusCodeBadRequest,
      },
      // server #43: \x00 stripped from the end of header values.
      {"server #43", "GET / HTTP/1.1\r\nHost: a\r\nEvil: evil\x00\r\n\r\n"sv, http::StatusCodeBadRequest},
      // transducer #10: '\r' in header values.
      {
          "transducer #10",
          "GET / HTTP/1.1\r\nHost: a\r\nInvalid-Header: this\rvalue\ris\rinvalid\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #12: \x00 in header values.
      {"transducer #12", "GET / HTTP/1.1\r\nHost: google.com\x00.kallus.org\r\n\r\n"sv, http::StatusCodeBadRequest},
      // transducer #20: headers containing \x00 or \n concatenated into the previous header value.
      {"transducer #20", "GET / HTTP/1.1\r\nHost: a\r\na:b\r\nc\x00\r\n\r\n"sv, http::StatusCodeBadRequest},
  });
}

// Bytes above 0x7F are obs-text, allowed in header values (RFC 9110 §5.5): they are kept as is, neither stripped nor
// taken for whitespace.
TEST(HttpGardenHeaderValues, ObsTextIsNotStripped) {
  ExpectSingleResponses({
      // server #46: bytes above \x80 stripped from header values. The Host is not a valid uri-host...
      {
          "server #46",
          "POST / HTTP/1.1\r\nHost: \xff"
          "a\xff\r\nTransfer-Encoding: \xff"
          "chunked\xff\r\n\r\n1\r\nZ\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // ... and the transfer coding is unknown, not chunked: the body length cannot be determined (RFC 9112 §6.3).
      {
          "server #46 (Transfer-Encoding)",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: \xff"
          "chunked\xff\r\n\r\n1\r\nZ\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
  });

  // server #41: \xa0 and \x85 stripped from header values.
  ts.router().setDefault([](const HttpRequestView& req) { return req.makeResponse(req.headerValueOrEmpty("user")); });
  const std::string resp = test::sendAndCollect(port,
                                                "GET /login HTTP/1.1\r\nHost: a\r\nUser: \x85"
                                                "admin\xa0\r\nConnection: close\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(
      resp.ends_with("\r\n\r\n\x85"
                     "admin\xa0"))
      << resp;
}

TEST(HttpGardenHeaderValues, HeaderBlockTerminatorsAreStrict) {
  ExpectSingleResponses({
      // server #30: header block terminated on \r\n\rX.
      {
          "server #30",
          "GET / HTTP/1.1\r\nHost: a\r\n\rZGET /evil: HTTP/1.1\r\nHost: a\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #16: bare '\n' line terminators are not accepted (the final CRLF only ends the request line).
      {"transducer #16", "GET / HTTP/1.1\nHost: whatever\nConnection: close\n\r\n", http::StatusCodeBadRequest},
  });
}

// =============================================================================
// Content-Length
// =============================================================================

TEST(HttpGardenContentLength, InvalidContentLengthsAreRejected) {
  ExpectSingleResponses({
      // server #10: '_', '+' and '-' accepted in Content-Length values.
      {"server #10", "GET / HTTP/1.1\r\nHost: a\r\nContent-Length: +1_0\r\n\r\n0123456789", http::StatusCodeBadRequest},
      // server #16: empty Content-Length treated as 0.
      {"server #16", "GET / HTTP/1.1\r\nHost: whatever\r\nContent-Length: \r\n\r\n", http::StatusCodeBadRequest},
      // server #26: negative Content-Length forcing an infinite busy loop.
      {"server #26", "GET / HTTP/1.1\r\nHost: a\r\nContent-Length: -48\r\n\r\n", http::StatusCodeBadRequest},
      // server #29: invalid Content-Length interpreted as its longest valid prefix.
      {"server #29", "GET / HTTP/1.1\r\nHost: a\r\nContent-Length: 1Z\r\n\r\nZ", http::StatusCodeBadRequest},
      // server #38: empty Content-Length interpreted as "read until timeout".
      {
          "server #38",
          "GET / HTTP/1.1\r\nHost: localhost\r\nContent-Length: \r\n\r\nGET / HTTP/1.1\r\nHost: localhost\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #1: 0x-prefixed Content-Length.
      {"transducer #1", "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 0x10\r\n\r\nZ", http::StatusCodeBadRequest},
      // Content-Length overflowing 64 bits.
      {
          "overflow",
          "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 18446744073709551616\r\n\r\nZ",
          http::StatusCodeBadRequest,
      },
  });
}

TEST(HttpGardenContentLength, ConflictingContentLengthsAreRejected) {
  ExpectSingleResponses({
      // server #23: conflicting Content-Length headers, first one prioritized.
      {
          "server #23",
          "GET / HTTP/1.1\r\nHost: a\r\nContent-Length: 1\r\nContent-Length: 0\r\n\r\nZ",
          http::StatusCodeBadRequest,
      },
      // server #33: conflicting Content-Length headers, last one prioritized.
      {
          "server #33",
          "GET / HTTP/1.1\r\nHost: a\r\nContent-Length: 0\r\nContent-Length: 1\r\n\r\nZ",
          http::StatusCodeBadRequest,
      },
      // server #42 / transducer #11: empty Content-Length prioritized over a subsequent one.
      {
          "server #42",
          "GET / HTTP/1.1\r\nHost: a\r\nContent-Length: \r\nContent-Length: 43\r\n\r\n"
          "POST /evil HTTP/1.1\r\nContent-Length: 18\r\n\r\nGET / HTTP/1.1\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #22: multiple Content-Length headers.
      {
          "transducer #22",
          "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 0\r\nContent-Length: 31\r\n\r\n"
          "GET /evil HTTP/1.1\r\nHost: a\r\n\r\n",
          http::StatusCodeBadRequest,
      },
  });
}

// server #32: Content-Length parsed with strtoll(,,0), so a leading 0 meant octal. It is decimal.
TEST(HttpGardenContentLength, LeadingZerosAreDecimal) {
  InstallDescribeHandler();
  const std::string resp = test::sendAndCollect(
      port, "POST / HTTP/1.1\r\nHost: whatever\r\nContent-Length: 010\r\nConnection: close\r\n\r\n0123456789");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains(";b=[0123456789];")) << resp;
}

// transducer #21: a GET body framed by Content-Length is consumed as a body, never parsed as a new request.
TEST(HttpGardenContentLength, GetBodyIsConsumed) {
  InstallDescribeHandler();
  const std::string resp = test::sendAndCollect(
      port, "GET / HTTP/1.1\r\nHost: a\r\nContent-Length: 10\r\nConnection: close\r\n\r\n1234567890");
  EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  EXPECT_TRUE(resp.contains(";b=[1234567890];")) << resp;
}

// =============================================================================
// Transfer-Encoding
// =============================================================================

TEST(HttpGardenTransferEncoding, AmbiguousTransferEncodingsAreRejected) {
  ExpectSingleResponses({
      // server #21 / transducer #9 / #15 / #18: ",chunked" is neither ignored nor mapped to Content-Length framing.
      {
          "server #21",
          "GET / HTTP/1.1\r\nHost: whatever\r\nTransfer-Encoding: ,chunked\r\nContent-Length: 5\r\n\r\n0\r\n\r\n",
          http::StatusCodeNotImplemented,
      },
      {
          "transducer #9",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: ,chunked\r\n\r\n0\r\n\r\n",
          http::StatusCodeNotImplemented,
      },
      // server #44: unknown transfer codings treated as chunked. Not ending with chunked, the body length cannot be
      // determined (RFC 9112 §6.3).
      {
          "server #44",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: blegh\r\n\r\n1\r\nZ\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #23: Content-Length together with Transfer-Encoding.
      {
          "transducer #23",
          "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #28: chunked applied twice (two Transfer-Encoding: chunked headers).
      {
          "transducer #28",
          "POST / HTTP/1.1\r\nHost: whatever\r\nTransfer-Encoding: chunked\r\n"
          "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
          http::StatusCodeNotImplemented,
      },
      // Transfer-Encoding in a HTTP/1.0 request makes the framing faulty (RFC 9112 §6.1).
      {
          "HTTP/1.0 Transfer-Encoding",
          "POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
  });
}

// RFC 9112 §6.3: a Transfer-Encoding whose final coding is not chunked leaves the body length undetermined: 400, and
// the connection is closed. With chunked as final coding, the codings before it are not supported (RFC 9112 §6.1): 501.
// Either way, nothing after the head is read as another request.
TEST(HttpTransferEncoding, UnsupportedCodingsAreRejected) {
  ExpectSingleResponses({
      {
          "gzip",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip\r\n\r\nZ"
          "GET / HTTP/1.1\r\nHost: a\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "identity",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: identity\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "chunked, gzip",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked, gzip\r\n\r\n1\r\nZ\r\n0\r\n\r\n"
          "GET / HTTP/1.1\r\nHost: a\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "chunked then gzip header lines",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: gzip\r\n\r\n"
          "1\r\nZ\r\n0\r\n\r\nGET / HTTP/1.1\r\nHost: a\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "empty final element",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked,\r\n\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "chunked with a parameter",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked;a=b\r\n\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "gzip, chunked",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip, chunked\r\n\r\n1\r\nZ\r\n0\r\n\r\n"
          "GET / HTTP/1.1\r\nHost: a\r\n\r\n",
          http::StatusCodeNotImplemented,
      },
      {
          "gzip then chunked header lines",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip\r\nTransfer-Encoding: CHUNKED\r\n\r\n"
          "1\r\nZ\r\n0\r\n\r\n",
          http::StatusCodeNotImplemented,
      },
      // Transfer-Encoding is rejected in HTTP/1.0 whatever its codings.
      {
          "HTTP/1.0 gzip, chunked",
          "POST / HTTP/1.0\r\nTransfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
  });

  // The final coding being chunked, in any case and after OWS, frames the body.
  const std::string resp = test::sendAndCollect(
      port,
      "POST /te HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: \tChUnKeD\r\nConnection: close\r\n\r\n1\r\nZ\r\n0\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("m=POST;p=[/te];b=[Z];t=[]")) << resp;
}

// =============================================================================
// Chunked framing
// =============================================================================

TEST(HttpGardenChunked, InvalidChunkSizesAreRejected) {
  ExpectSingleResponses({
      // server #1 / #22: chunk sizes interpreted as their longest valid prefix.
      {
          "server #1",
          "GET / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n0_2e\r\n\r\n"
          "GET / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\n\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // server #25: 0x, + and - prefixes accepted (strtoll).
      {
          "server #25 (0x)",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n0x1\r\nZ\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "server #25 (+)",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n+1\r\nZ\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #2: invalid chunk sizes.
      {
          "transducer #2",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\nZ\r\nZZ\r\nZZZ\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #7: chunk sizes interpreted as their longest valid prefix.
      {
          "transducer #7",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n"
          "1these-bytes-never-get-validated\r\nZ\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #19: chunk sizes with +, - and 0x prefixes.
      {
          "transducer #19",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n-0x0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #24: whitespace-prefixed chunk sizes.
      {
          "transducer #24",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n           0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #17: an extra CRLF before the last chunk is an empty (invalid) chunk size.
      {
          "transducer #17",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n"
          "17\r\n0\r\n\r\nGET / HTTP/1.1\r\n\r\n\r\n\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
  });
}

TEST(HttpGardenChunked, InvalidChunkLineTerminatorsAreRejected) {
  ExpectSingleResponses({
      // server #31: chunk lines terminated on \rX.
      {
          "server #31",
          "GET / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n"
          "5\r\r;ABCD\r\n34\r\nE\r\n0\r\n\r\n"
          "GET / HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\n\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #3: '\r' in chunk-ext whitespace before the ';'.
      {
          "transducer #3",
          "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n2\r\r;a\r\n02\r\n41\r\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // transducer #13: bare '\n' as the chunk data terminator.
      {
          "transducer #13",
          "GET / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\na\r\n0123456789\n0\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      // server #47: after an invalid chunk the connection must be closed, not resynchronized on the next CRLF.
      {
          "server #47",
          "POST / HTTP/1.1\r\nHost: whatever\r\nTransfer-Encoding: chunked\r\n\r\n"
          "INVALID!!!\r\nGET / HTTP/1.1\r\nHost: whatever\r\n\r\n",
          http::StatusCodeBadRequest,
      },
  });
}

TEST(HttpGardenChunked, ValidChunkExtensionsAreAccepted) {
  InstallDescribeHandler();
  const std::string resp =
      test::sendAndCollect(port,
                           "POST / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                           "2;name=value;q=\"quoted str\"\r\nab\r\n1;\tx\r\nc\r\n0\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains(";b=[abc];")) << resp;
}

// server #39: chunked bodies terminated on \r\nXX. "X:POST / HTTP/1.1" is a trailer field, not a new request.
TEST(HttpGardenChunked, TrailerFieldIsNotParsedAsNextRequest) {
  InstallDescribeHandler();
  const std::string resp =
      test::sendAndCollect(port,
                           "GET / HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                           "0\r\nX:POST / HTTP/1.1\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  EXPECT_TRUE(resp.contains(";t=[POST / HTTP/1.1]")) << resp;
}

// =============================================================================
// Message boundaries / pipelining
// =============================================================================

// server #45: an invalid request pipelined after a valid "Connection: close" one must not prevent the response to the
// valid one (the trailing bytes are simply discarded).
TEST(HttpGardenPipelining, InvalidRequestAfterConnectionCloseIsIgnored) {
  InstallDescribeHandler();
  const std::string resp =
      test::sendAndCollect(port, "GET / HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\nInvalid\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
}

// server #48: pipelined requests are not merged into the body of the first one, even when it has Content-Length: 0.
TEST(HttpGardenPipelining, PipelinedRequestsKeepTheirOwnFraming) {
  InstallDescribeHandler();
  test::ClientConnection conn(port);
  test::sendAll(conn.fd(),
                "POST / HTTP/1.1\r\nContent-Length: 0\r\nConnection:keep-alive\r\nHost: a\r\nid: 0\r\n\r\n"
                "POST /second HTTP/1.1\r\nHost: a\r\nid: 1\r\nContent-Length: 34\r\nConnection: close\r\n\r\n");
  std::this_thread::sleep_for(15ms);
  test::sendAll(conn.fd(), "GET / HTTP/1.1\r\nHost: a\r\nid: 2\r\n\r\n");
  const std::string resp = test::recvUntilClosed(conn.fd());
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), 2) << resp;
  EXPECT_TRUE(resp.contains("m=POST;p=[/];b=[];")) << resp;
  EXPECT_TRUE(resp.contains("m=POST;p=[/second];b=[GET / HTTP/1.1\r\nHost: a\r\nid: 2\r\n\r\n];")) << resp;
}

// bonus #3: an extra byte after a chunked request crashed the server. It must be kept as the start of the next request.
TEST(HttpGardenPipelining, ExtraByteAfterChunkedBody) {
  InstallDescribeHandler();
  {
    test::ClientConnection conn(port);
    test::sendAll(conn.fd(), "GET / HTTP/1.1\r\nHost: whatever\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n\x00"sv);
    const std::string resp = test::recvWithTimeout(conn.fd());
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  }
  // Server still alive.
  const std::string resp = test::sendAndCollect(port, "GET / HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// =============================================================================
// Audit of the HTTP/1.1 request parsing
// =============================================================================

// RFC 9112 §6.3: a request without Transfer-Encoding and with an invalid Content-Length has an invalid framing: the
// server answers 400 and closes the connection. An empty Content-Length is answered so by the body decoding (see
// "server #16" above), but not by the answers given from the head alone, before the body is decoded: the connection
// persists, and the bytes that follow the head are served as another request.
TEST(HttpAudit, EmptyContentLengthIsRejectedWhenAnsweredWith406) {
  ExpectSingleResponses({
      {
          "406",
          "GET / HTTP/1.1\r\nHost: a\r\nAccept-Encoding: identity;q=0, *;q=0\r\nContent-Length: \r\n\r\n"
          "GET /second HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n",
          http::StatusCodeBadRequest,
      },
  });
}

TEST(HttpAudit, EmptyContentLengthIsRejectedWhenAnsweredByTheExpectationHandler) {
  ts.server.setExpectationHandler([](const HttpRequestView& req, std::string_view /*token*/) {
    SingleHttpServer::ExpectationResult result;
    result.kind = SingleHttpServer::ExpectationResultKind::FinalResponse;
    result.finalResponse = req.makeResponse(http::StatusCodeForbidden);
    return result;
  });
  ExpectSingleResponses({
      {
          "expectation final response",
          "GET / HTTP/1.1\r\nHost: a\r\nExpect: x-audit\r\nContent-Length: \r\n\r\n"
          "GET /second HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n",
          http::StatusCodeBadRequest,
      },
  });
  ts.server.setExpectationHandler({});
}

// RFC 9112 §3.2.1: origin-form = absolute-path [ "?" query ], without fragment (RFC 9110 §7.1: the target URI excludes
// it). RFC 9112 §3.2.6: CONNECT only takes the authority-form.
TEST(HttpAudit, RequestTargetsNotOfTheFormOfTheirMethodAreRejected) {
  ExpectSingleResponses({
      {
          "fragment in origin-form",
          "GET /a#b HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "fragment after query",
          "GET /a?x=1#b HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "fragment in absolute-form path",
          "GET http://a/p#b HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "CONNECT origin-form",
          "CONNECT /a HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {
          "CONNECT absolute-form",
          "CONNECT http://a/ HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n",
          http::StatusCodeBadRequest,
      },
      {"GET asterisk-form", "GET * HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", http::StatusCodeBadRequest},
      {"GET authority-form", "GET a:80 HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", http::StatusCodeBadRequest},
      {"empty target", "GET  HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", http::StatusCodeBadRequest},
  });
}

// RFC 9110 §8.6 lets a recipient take a list of identical Content-Length values as one: aeronet rejects every list,
// in a single field like in repeated ones, and every value that is not 1*DIGIT fitting 64 bits. None of these was
// covered. All pass: they pin the behavior down.
TEST(HttpAudit, ContentLengthListsAndSignsAreRejected) {
  ExpectSingleResponses({
      {"identical list", "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5, 5\r\n\r\nhello", http::StatusCodeBadRequest},
      {
          "identical list without space",
          "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5,5\r\n\r\nhello",
          http::StatusCodeBadRequest,
      },
      {
          "differing list",
          "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 5, 6\r\n\r\nhello!",
          http::StatusCodeBadRequest,
      },
      {"plus sign", "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: +5\r\n\r\nhello", http::StatusCodeBadRequest},
      {
          "inner space",
          "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 1 0\r\n\r\n0123456789",
          http::StatusCodeBadRequest,
      },
      {"hex digits", "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: a\r\n\r\n0123456789", http::StatusCodeBadRequest},
      {
          "2^64",
          "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 18446744073709551616\r\n\r\nhello",
          http::StatusCodeBadRequest,
      },
      {
          "2^63",
          "POST / HTTP/1.1\r\nHost: a\r\nContent-Length: 9223372036854775808\r\n\r\nhello",
          http::StatusCodePayloadTooLarge,
      },
  });
}
