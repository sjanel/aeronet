#include <gtest/gtest.h>

#include "aeronet/system-error.hpp"

#ifdef AERONET_LINUX
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "aeronet/access-log-config.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/cors-policy.hpp"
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
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/middleware.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/router-config.hpp"
#include "aeronet/router.hpp"
#include "aeronet/single-http-server.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/stall-tolerant-test-helpers.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/zerocopy-mode.hpp"

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include "aeronet/request-task.hpp"
#endif

// Linux only: the epoll / accept4 / read / write / realloc overrides of sys-test-support.hpp and /proc/self/fd drive
// the fault injection tests. The other tests run on every platform.
#ifdef AERONET_LINUX
#define AERONET_WANT_SOCKET_OVERRIDES
#define AERONET_WANT_READ_WRITE_OVERRIDES
#include "aeronet/base-fd.hpp"
#include "aeronet/sys-test-support.hpp"
#endif

using namespace std::chrono_literals;
using namespace aeronet;

namespace {

HttpServerConfig TestServerConfig() {
  HttpServerConfig cfg;
#ifdef AERONET_ENABLE_OPENTELEMETRY
  cfg.telemetry.otelEnabled = true;
#else
  cfg.telemetry.otelEnabled = false;
#endif
  cfg.pollInterval = std::chrono::milliseconds{1};
  return cfg;
}

test::TestServer ts;
const test::ResetBeforeEachTest resetTs(ts);

#ifdef AERONET_LINUX
struct Ipv4Endpoint {
  uint32_t addr{0};
  uint16_t port{0};
};

bool GetIpv4SockName(int fd, Ipv4Endpoint& out) {
  sockaddr_in addr{};
  socklen_t len = sizeof(addr);  // NOLINT(misc-include-cleaner)
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    return false;
  }
  if (addr.sin_family != AF_INET) {
    return false;
  }
  out.addr = addr.sin_addr.s_addr;
  out.port = addr.sin_port;
  return true;
}

bool GetIpv4PeerName(int fd, Ipv4Endpoint& out) {
  sockaddr_in addr{};
  socklen_t len = sizeof(addr);  // NOLINT(misc-include-cleaner)
  if (::getpeername(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    return false;
  }
  if (addr.sin_family != AF_INET) {
    return false;
  }
  out.addr = addr.sin_addr.s_addr;
  out.port = addr.sin_port;
  return true;
}

int FindServerSideFdForClientOrThrow(int clientFd, std::chrono::milliseconds timeout) {
  Ipv4Endpoint clientLocal{};
  Ipv4Endpoint clientPeer{};
  if (!GetIpv4SockName(clientFd, clientLocal) || !GetIpv4PeerName(clientFd, clientPeer)) {
    throw std::runtime_error("Unable to read client socket endpoints");
  }

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) {
      throw std::runtime_error("Unable to open /proc/self/fd");
    }

    while (auto* ent = ::readdir(dir)) {
      const char* name = ent->d_name;
      if (name == nullptr || name[0] == '.') {
        continue;
      }
      char* endp = nullptr;
      const long parsed = std::strtol(name, &endp, 10);
      if (endp == name || parsed < 0 || parsed > INT32_MAX) {
        continue;
      }
      const int candFd = static_cast<int>(parsed);
      if (candFd == clientFd) {
        continue;
      }

      Ipv4Endpoint candLocal{};
      Ipv4Endpoint candPeer{};
      if (!GetIpv4SockName(candFd, candLocal) || !GetIpv4PeerName(candFd, candPeer)) {
        continue;
      }

      // Server-side accepted socket has local port == server port and peer port == client ephemeral port.
      // Prefer port matching: some platforms/configs can report wildcard local addresses.
      if (candLocal.port == clientPeer.port && candPeer.port == clientLocal.port) {
        ::closedir(dir);
        return candFd;
      }
    }

    ::closedir(dir);
    std::this_thread::sleep_for(1ms);  // NOLINT(misc-include-cleaner)
  }

  // One last pass to provide diagnostics in the failure message.
  int entryCount = 0;
  int ipv4SockCount = 0;
  int connectedIpv4SockCount = 0;
  std::string samples;
  DIR* dir = ::opendir("/proc/self/fd");
  if (dir != nullptr) {
    while (auto* ent = ::readdir(dir)) {
      const char* name = ent->d_name;
      if (name == nullptr || name[0] == '.') {
        continue;
      }
      ++entryCount;
      char* endp = nullptr;
      const long parsed = std::strtol(name, &endp, 10);
      if (endp == name || parsed < 0 || parsed > INT32_MAX) {
        continue;
      }
      const int candFd = static_cast<int>(parsed);
      if (candFd == clientFd) {
        continue;
      }
      Ipv4Endpoint candLocal{};
      if (!GetIpv4SockName(candFd, candLocal)) {
        continue;
      }
      ++ipv4SockCount;
      Ipv4Endpoint candPeer{};
      if (!GetIpv4PeerName(candFd, candPeer)) {
        continue;
      }
      ++connectedIpv4SockCount;
      if (samples.size() < 512) {
        samples.append(" fd=")
            .append(std::to_string(candFd))
            .append(" lp=")
            .append(std::to_string(static_cast<unsigned>(ntohs(candLocal.port))))
            .append(" pp=")
            .append(std::to_string(static_cast<unsigned>(ntohs(candPeer.port))));
      }
    }
    ::closedir(dir);
  }

  throw std::runtime_error(
      std::string("Timed out finding server-side fd for client") +
      " (client local port=" + std::to_string(static_cast<unsigned>(ntohs(clientLocal.port))) +
      ", client peer port=" + std::to_string(static_cast<unsigned>(ntohs(clientPeer.port))) +
      ", /proc/self/fd entries=" + std::to_string(entryCount) + ", ipv4 sockets=" + std::to_string(ipv4SockCount) +
      ", connected ipv4 sockets=" + std::to_string(connectedIpv4SockCount) + ", samples:" + samples + ")");
}

bool WaitForPeerClosedNonBlocking(int fd, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    char tmp = 0;
    const auto ret = ::recv(fd, &tmp, 1, MSG_PEEK | MSG_DONTWAIT);
    if (ret == 0) {
      return true;  // orderly close
    }
    if (ret == -1) {
      if (errno == error::kWouldBlock) {
        std::this_thread::sleep_for(1ms);
        continue;
      }
      if (errno == error::kConnectionReset) {
        return true;  // treated as closed
      }
    }
    std::this_thread::sleep_for(1ms);
  }
  return false;
}
#endif  // AERONET_LINUX

}  // namespace

// RFC 9110 §2.5: an HTTP/1.0 request is answered with the highest version the server conforms to, HTTP/1.1. Such a
// response persists by default (RFC 9112 §9.3): the close of the connection, default for HTTP/1.0, is announced.
TEST(Http10, AnsweredWithHttp11StatusLine) {
  ts.router().setDefault([]([[maybe_unused]] const HttpRequestView& req) { return HttpResponse("A"); });
  for (std::string_view method : {"GET", "HEAD"}) {
    const std::string resp = test::sendAndCollect(ts.port(), Format("{} /x HTTP/1.0\r\nhost: h\r\n\r\n", method));
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 ")) << resp;
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, http::close))) << resp;
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, "1"))) << resp;
    EXPECT_TRUE(resp.ends_with(method == "GET" ? "\r\n\r\nA" : "\r\n\r\n")) << resp;
  }
}

// RFC 9112 §6.1: an HTTP/1.0 response cannot be chunked. Without contentLength(), a streamed body is delimited by the
// close of the connection (RFC 9112 §6.3), even if the client asked to keep it alive: the head announces it, and the
// request pipelined behind it is not served. Its trailers are dropped.
TEST(Http10, StreamedBodyWithoutLengthIsDelimitedByClose) {
  for (std::size_t partSize : {std::size_t{5}, std::size_t{64UL << 10U}}) {
    const std::string part(partSize, 'p');
    ts.resetRouterAndGet().setDefault([part](const HttpRequestView&, HttpResponseWriter& writer) {
      for (int partPos = 0; partPos < 4; ++partPos) {
        writer.writeBody(part);
      }
      writer.trailerAddLine("x-checksum", "abc123");
      writer.end();
    });
    test::ClientConnection cnx(ts.port());
    test::sendAll(cnx.fd(),
                  "GET /s HTTP/1.0\r\nhost: h\r\nconnection: keep-alive\r\n\r\n"
                  "GET /s HTTP/1.0\r\nhost: h\r\nconnection: keep-alive\r\n\r\n");
    const std::string resp = test::recvUntilClosed(cnx.fd());
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp.substr(0, 512);
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1);
    // The head, with the CRLF of its last header line.
    const std::string_view head = std::string_view(resp).substr(0, resp.find(http::DoubleCRLF) + http::CRLF.size());
    EXPECT_FALSE(head.contains(http::TransferEncoding)) << head;
    EXPECT_FALSE(head.contains(http::ContentLength)) << head;
    EXPECT_TRUE(head.contains(MakeHttp1HeaderLine(http::Connection, http::close))) << head;
    EXPECT_FALSE(resp.contains("x-checksum")) << head;
    std::string expectedEnd(http::DoubleCRLF);
    for (int partPos = 0; partPos < 4; ++partPos) {
      expectedEnd += part;
    }
    EXPECT_TRUE(resp.ends_with(expectedEnd)) << head;
  }
}

// With contentLength(), a streamed HTTP/1.0 response keeps its Content-Length, and its connection persists if the
// client asks for it. So does the one of a HEAD request, which has no body.
TEST(Http10, StreamedResponseOfKnownLengthKeepsConnectionAlive) {
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req, HttpResponseWriter& writer) {
    if (req.path() == "/len") {
      writer.contentLength(4);
    }
    writer.writeBody("ab");
    writer.writeBody("cd");
  });
  const RawChars keepAliveLine = MakeHttp1HeaderLine(http::Connection, http::keepalive);
  test::ClientConnection cnx(ts.port());

  test::sendAll(cnx.fd(), "HEAD /unknown-length HTTP/1.0\r\nhost: h\r\nconnection: keep-alive\r\n\r\n");
  const std::string headResp = test::RecvHead(cnx.fd());
  EXPECT_TRUE(headResp.starts_with("HTTP/1.1 200")) << headResp;
  EXPECT_TRUE(headResp.contains(keepAliveLine)) << headResp;
  EXPECT_FALSE(headResp.contains(http::ContentLength)) << headResp;
  EXPECT_FALSE(headResp.contains(http::TransferEncoding)) << headResp;
  EXPECT_TRUE(headResp.ends_with(http::DoubleCRLF)) << headResp;

  test::sendAll(cnx.fd(), "GET /len HTTP/1.0\r\nhost: h\r\nconnection: keep-alive\r\n\r\n");
  const std::string first = test::recvWithTimeout(cnx.fd(), 2s);
  EXPECT_TRUE(first.starts_with("HTTP/1.1 200")) << first;
  EXPECT_TRUE(first.contains(MakeHttp1HeaderLine(http::ContentLength, "4"))) << first;
  EXPECT_TRUE(first.contains(keepAliveLine)) << first;
  EXPECT_TRUE(first.ends_with("\r\n\r\nabcd")) << first;

  // Without keep-alive, the connection is closed after the response, which announces it.
  test::sendAll(cnx.fd(), "GET /len HTTP/1.0\r\nhost: h\r\n\r\n");
  const std::string last = test::recvUntilClosed(cnx.fd());
  EXPECT_TRUE(last.starts_with("HTTP/1.1 200")) << last;
  EXPECT_TRUE(last.contains(MakeHttp1HeaderLine(http::ContentLength, "4"))) << last;
  EXPECT_TRUE(last.contains(MakeHttp1HeaderLine(http::Connection, http::close))) << last;
  EXPECT_TRUE(last.ends_with("\r\n\r\nabcd")) << last;
}

// RFC 9110 §10.1.1: the 100-continue expectation of an HTTP/1.0 request is ignored, as an HTTP/1.0 client cannot
// receive a 1xx response (§15.2).
TEST(Http10, No100ContinueEvenIfHeaderPresent) {
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  for (std::string_view body : {std::string_view{}, std::string_view{"HELLO"}}) {
    const std::string req = Format(
        "POST /p HTTP/1.0\r\nhost: h\r\ncontent-length: {}\r\nexpect: 100-continue\r\nconnection: close\r\n\r\n{}",
        body.size(), body);
    const std::string resp = test::sendAndCollect(ts.port(), req);
    EXPECT_FALSE(resp.contains("100 Continue")) << resp;
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.ends_with(std::string(http::DoubleCRLF) + std::string(body))) << resp;
  }
}

// RFC 9112 §6.1: an HTTP/1.0 response cannot be chunked. Its trailers are dropped, and its body keeps its
// Content-Length, whether it is inline or captured.
TEST(Http10, TrailersAreDroppedAndBodyKeepsItsContentLength) {
  for (std::size_t bodySize : {std::size_t{7}, std::size_t{64} * 1024}) {
    const std::string body(bodySize, 'b');
    ts.router().setDefault([body](const HttpRequestView& req) {
      HttpResponse resp = req.makeResponse(std::string(body));
      resp.trailerAddLine("x-checksum", "abc123");
      return resp;
    });
    for (std::string_view method : {"GET", "HEAD"}) {
      const std::string resp = test::sendAndCollect(ts.port(), Format("{} /t HTTP/1.0\r\nhost: h\r\n\r\n", method));
      EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
      EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(bodySize)))) << resp;
      EXPECT_FALSE(resp.contains(http::TransferEncoding)) << resp;
      EXPECT_FALSE(resp.contains(MakeHttp1HeaderLine(http::Trailer, "x-checksum"))) << resp;
      EXPECT_FALSE(resp.contains("x-checksum: abc123")) << resp;
      EXPECT_TRUE(resp.ends_with(std::string(http::DoubleCRLF) + (method == "GET" ? body : std::string{}))) << method;
    }
  }
}

TEST(Http10, RejectTransferEncoding) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("C"); });
  std::string req = "GET /te HTTP/1.0\r\nhost: h\r\ntransfer-encoding: chunked\r\n\r\n";
  std::string resp = test::sendAndCollect(ts.port(), req);
  // Should return 400 per implementation decision
  ASSERT_TRUE(resp.contains("400"));
}

TEST(Http10, KeepAliveOptInStillWorks) {
  ts.router().setDefault([]([[maybe_unused]] const HttpRequestView& req) { return HttpResponse("D"); });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  ASSERT_GE(fd, 0);
  std::string req1 = "GET /k1 HTTP/1.0\r\nhost: h\r\nconnection: keep-alive\r\n\r\n";
  test::sendAll(fd, req1);
  std::string first = test::recvWithTimeout(fd, 300ms);  // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(first.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(first.contains(MakeHttp1HeaderLine(http::Connection, http::keepalive)));
  std::string req2 = "GET /k2 HTTP/1.0\r\nhost: h\r\nconnection: keep-alive\r\n\r\n";
  test::sendAll(fd, req2);
  std::string second = test::recvWithTimeout(fd, 300ms);  // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(second.starts_with("HTTP/1.1 200"));
}

// RFC 9110 §6.2: a request with a higher HTTP/1 minor version is processed, and answered, as HTTP/1.1.
TEST(Http1HigherMinorVersion, AnsweredAsHttp11AndKeptAlive) {
  ts.router().setDefault(
      [](const HttpRequestView& req) { return HttpResponse(req.version() == http::HTTP_1_1 ? "v11" : "other"); });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  ASSERT_GE(fd, 0);
  test::sendAll(fd, "GET /a HTTP/1.3\r\nhost: h\r\n\r\n");
  std::string first = test::recvWithTimeout(fd, 300ms);  // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(first.starts_with("HTTP/1.1 200")) << first;
  EXPECT_TRUE(first.ends_with("v11")) << first;
  EXPECT_FALSE(first.contains(MakeHttp1HeaderLine(http::Connection, http::close))) << first;
  // Keep-alive by default, as for HTTP/1.1: the same connection serves the next request.
  test::sendAll(fd, "GET /b HTTP/1.9\r\nhost: h\r\n\r\n");
  std::string second = test::recvWithTimeout(fd, 300ms);  // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(second.starts_with("HTTP/1.1 200")) << second;
  EXPECT_TRUE(second.ends_with("v11")) << second;
}

TEST(Http1HigherMinorVersion, MissingHostIsRejected) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("H"); });
  std::string resp = test::sendAndCollect(ts.port(), "GET /x HTTP/1.2\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;
}

TEST(Http1HigherMinorVersion, Interim100ContinueIsSent) {
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  test::ClientConnection cnx(ts.port());
  const std::string resp = test::SendExpectingContinue(
      cnx.fd(), "POST /p HTTP/1.2\r\nhost: h\r\ncontent-length: 5\r\nexpect: 100-continue\r\nconnection: close\r\n\r\n",
      "HELLO");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("HELLO")) << resp;
}

TEST(Http1HigherMinorVersion, StreamingHandlerCanBePicked) {
  ts.resetRouterAndGet().setDefault([]([[maybe_unused]] const HttpRequestView& req, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("streamed");
    writer.end();
  });
  std::string resp = test::sendAndCollect(ts.port(), "GET /x HTTP/1.4\r\nhost: h\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains("streamed")) << resp;
}

TEST(HttpPipeline, TwoRequestsBackToBack) {
  ts.router().setDefault(
      [](const HttpRequestView& req) { return HttpResponse(std::string("E:") + std::string(req.path())); });
  std::string resp = test::sendAndCollect(
      ts.port(),
      "GET /a HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\nGET /b HTTP/1.1\r\nhost: x\r\ncontent-length: "
      "0\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(resp.contains("E:/a"));
  ASSERT_TRUE(resp.contains("E:/b"));
}

namespace {

// Concatenation of the "[...]" fragments of 'raw', in order: the bodies of the responses of the tests below.
std::string BracketedFragments(std::string_view raw) {
  std::string fragments;
  for (auto pos = raw.find('['); pos != std::string_view::npos; pos = raw.find('[', pos + 1)) {
    const auto end = raw.find(']', pos);
    if (end == std::string_view::npos) {
      break;
    }
    fragments.append(raw.substr(pos, end + 1 - pos));
  }
  return fragments;
}

}  // namespace

// Pipelined requests start anywhere in the input buffer, the served ones being erased once per read: fixed-length and
// chunked bodies of requests far from its start, and requests split by the reads, are served in order.
TEST(HttpPipeline, ManyRequestsWithBodiesInOneWrite) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  ts.router().setDefault(
      [](const HttpRequestView& req) { return HttpResponse(Format("[{}={}]", req.path(), req.body())); });
  static constexpr int kNbRequests = 2000;
  std::string requests;
  std::string expected;
  for (int requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    const std::string body = Format("body-{}", requestPos);
    if (requestPos % 2 == 0) {
      requests +=
          Format("POST /p{} HTTP/1.1\r\nhost: x\r\ncontent-length: {}\r\n\r\n{}", requestPos, body.size(), body);
    } else {
      requests += Format("POST /p{} HTTP/1.1\r\nhost: x\r\ntransfer-encoding: chunked\r\n\r\n{:x}\r\n{}\r\n0\r\n\r\n",
                         requestPos, body.size(), body);
    }
    expected += Format("[/p{}={}]", requestPos, body);
  }
  requests += "GET /last HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
  expected += "[/last=]";

  test::ClientConnection clientConnection(ts.port());
  // The responses are received while sending: both directions could otherwise fill their socket buffers.
  std::jthread sender([fd = clientConnection.fd(), &requests] { test::sendAll(fd, requests, 10s); });
  const std::string resp = test::recvUntilClosed(clientConnection.fd());
  sender.join();
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), kNbRequests + 1);
  EXPECT_EQ(BracketedFragments(resp), expected);
}

// A request completed by a later read, behind requests served from the same read, is served once complete: its head,
// and its body.
TEST(HttpPipeline, IncompleteRequestBehindServedOnesIsCompletedLater) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  ts.router().setDefault([](const HttpRequestView& req) {
    return HttpResponse(Format("[{}|{}|{}]", req.path(), req.headerValueOrEmpty("x-dup"), req.body()));
  });
  const auto serve = [](std::initializer_list<std::string_view> parts) {
    test::ClientConnection clientConnection(ts.port());
    const NativeHandle fd = clientConnection.fd();
    for (const std::string_view part : parts) {
      test::sendAll(fd, part);
      std::this_thread::sleep_for(5ms);  // lets the server read each part on its own
    }
    return BracketedFragments(test::recvUntilClosed(fd));
  };
  static constexpr std::string_view kServed = "GET /a HTTP/1.1\r\nhost: x\r\n\r\nGET /b HTTP/1.1\r\nhost: x\r\n\r\n";

  // A head split in the middle of a header line, after duplicate headers merged in place.
  const std::string splitHead =
      std::string(kServed) + "GET /c%2561 HTTP/1.1\r\nhost: x\r\nx-dup: v1\r\nx-dup: v2\r\nconnection: cl";
  EXPECT_EQ(serve({splitHead, "ose\r\n\r\n"}), "[/a||][/b||][/c%61|v1,v2|]");

  // A fixed-length body split, then a chunked one.
  const std::string splitBody =
      std::string(kServed) + "POST /d HTTP/1.1\r\nhost: x\r\nx-dup: v1\r\nx-dup: v2\r\ncontent-length: 10\r\n\r\n01234";
  const std::string splitChunkedBody =
      "56789" + std::string(kServed) +
      "POST /e HTTP/1.1\r\nhost: x\r\ntransfer-encoding: chunked\r\nconnection: close\r\n\r\n3\r\nabc\r\n2\r\nd";
  EXPECT_EQ(serve({splitBody, splitChunkedBody, "e\r\n0\r\n\r\n"}),
            "[/a||][/b||][/d|v1,v2|0123456789][/a||][/b||][/e||abcde]");
}

// The responses to pipelined requests received together are written together, by a single flush: neither a syscall per
// response nor, with Nagle's algorithm, a wait for the acknowledgment of the first one.
TEST(HttpPipeline, ResponsesToRequestsReceivedTogetherAreWrittenTogether) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(Format("[{}]", req.path())); });
  static constexpr int kNbRequests = 16;
  std::string requests;
  std::string expected;
  for (int requestPos = 0; requestPos < kNbRequests; ++requestPos) {
    requests += Format("GET /r{} HTTP/1.1\r\nhost: x\r\n\r\n", requestPos);
    expected += Format("[/r{}]", requestPos);
  }

  test::ClientConnection clientConnection(ts.port());
  const auto before = ts.server.stats();
  test::sendAll(clientConnection.fd(), requests);  // a single segment on loopback: a single read
  std::string resp;
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (BracketedFragments(resp).size() < expected.size() && std::chrono::steady_clock::now() < deadline) {
    resp += test::recvWithTimeout(clientConnection.fd(), 10ms);
  }
  EXPECT_EQ(BracketedFragments(resp), expected);
  // The server counts the written bytes once its write returns, possibly after the client received them.
  auto after = ts.server.stats();
  while (after.totalBytesWrittenFlush - before.totalBytesWrittenFlush < resp.size() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
    after = ts.server.stats();
  }
  EXPECT_EQ(after.totalBytesWrittenImmediate, before.totalBytesWrittenImmediate);
  EXPECT_EQ(after.totalBytesWrittenFlush - before.totalBytesWrittenFlush, resp.size());
  EXPECT_EQ(after.flushCycles - before.flushCycles, 1U);
}

// Batched responses to pipelined requests are written in order with the responses that are not batched: large ones
// (the batch is written along with them), files, streamed ones, and the responses after a request waiting for its body.
TEST(HttpPipeline, BatchedResponsesAreWrittenInOrderWithTheOthers) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  test::ScopedTempDir tmpDir;
  const std::string fileBodies[]{"[small-file]", "[" + std::string(300UL << 10U, 'f') + "]"};
  const test::ScopedTempFile files[]{
      test::ScopedTempFile(tmpDir, fileBodies[0]),
      test::ScopedTempFile(tmpDir, fileBodies[1]),
  };
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/size/{n}", [](const HttpRequestView& req) {
    std::size_t size = 0;
    const std::string_view sizeStr = req.pathParamValueOrEmpty("n");
    std::from_chars(sizeStr.data(), sizeStr.data() + sizeStr.size(), size);
    return HttpResponse("[" + std::string(size, 's') + "]");
  });
  router.setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) { return HttpResponse(req.body()); });
  for (std::size_t filePos = 0; filePos < std::size(files); ++filePos) {
    router.setPath(http::Method::GET, Format("/file/{}", filePos),
                   [path = files[filePos].filePath().string()](const HttpRequestView&) {
                     return HttpResponse(http::StatusCodeOK).file(File(path));
                   });
  }
  router.setPath(http::Method::GET, "/stream", [](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody("[chunk-1]");
    writer.writeBody("[" + std::string(40UL << 10U, 'c') + "]");
    writer.end();
  });

  constexpr std::string_view targets[]{
      "/size/1", "/size/30000", "/size/30000", "/size/30000", "/size/2", "/size/100000", "/size/3",
      "/file/0", "/size/4",     "/file/1",     "/size/5",     "/stream", "/size/6",
  };
  std::string requests;
  std::string expected;
  for (const std::string_view target : targets) {
    requests += Format("GET {} HTTP/1.1\r\nhost: x\r\n\r\n", target);
  }
  for (const std::size_t size : {1UL, 30000UL, 30000UL, 30000UL, 2UL, 100000UL, 3UL}) {
    expected += "[" + std::string(size, 's') + "]";
  }
  expected +=
      fileBodies[0] + "[ssss]" + fileBodies[1] + "[sssss][chunk-1][" + std::string(40UL << 10U, 'c') + "][ssssss]";
  // Then a request whose body is received later, and one behind it.
  requests += "POST /echo HTTP/1.1\r\nhost: x\r\ncontent-length: 8\r\n\r\n[po";
  expected += "[posted][sssssss]";

  test::ClientConnection clientConnection(ts.port());
  const NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, requests, 5s);
  std::this_thread::sleep_for(20ms);
  test::sendAll(fd, "sted]GET /size/7 HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  const std::string resp = test::recvUntilClosed(fd);
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200"), static_cast<int>(std::size(targets)) + 2);
  EXPECT_TRUE(BracketedFragments(resp) == expected) << "received " << resp.size() << " bytes";
}

// A streamed response is written as its handler writes it, even when input follows its request (an empty line after the
// body of a POST request, sent by some clients, or a pipelined request): its first event is received while the handler
// waits for the next one, along with the responses batched before it.
TEST(HttpPipeline, StreamedResponseIsNotHeldByTheInputBehindIt) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  // Set by the client once it received the first event: the handler then writes the second one.
  const auto firstEventReceived = std::make_shared<std::atomic<bool>>(false);
  auto router = ts.resetRouterAndGet();
  router.setPath(http::Method::GET, "/a", [](const HttpRequestView&) { return HttpResponse("[a]"); });
  router.setPath(http::Method::POST, "/events",
                 [firstEventReceived](const HttpRequestView& req, HttpResponseWriter& writer) {
                   writer.writeBody(Format("[event-1-{}]", req.body()));
                   // A held event is not received meanwhile: the wait ends anyway.
                   const auto deadline = std::chrono::steady_clock::now() + 5s;
                   while (!firstEventReceived->load() && std::chrono::steady_clock::now() < deadline) {
                     std::this_thread::sleep_for(1ms);
                   }
                   writer.writeBody(firstEventReceived->load() ? "[event-2]" : "[event-1-held]");
                   writer.end();
                 });

  struct Variant {
    std::string_view requests;
    std::string_view expected;
  };
  static constexpr Variant kVariants[]{
      {
          "POST /events HTTP/1.1\r\nhost: x\r\ncontent-length: 2\r\nconnection: close\r\n\r\nhi\r\n",
          "[event-1-hi][event-2]",
      },
      {
          "GET /a HTTP/1.1\r\nhost: x\r\n\r\nPOST /events HTTP/1.1\r\nhost: x\r\ncontent-length: 2\r\n\r\nhi"
          "GET /a HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n",
          "[a][event-1-hi][event-2][a]",
      },
  };
  for (const Variant& variant : kVariants) {
    SCOPED_TRACE(variant.requests);
    firstEventReceived->store(false);
    test::ClientConnection clientConnection(ts.port());
    const NativeHandle fd = clientConnection.fd();
    test::sendAll(fd, variant.requests);  // a single segment on loopback: a single read
    std::string resp;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!resp.contains("[event-1-hi]") && std::chrono::steady_clock::now() < deadline) {
      resp += test::recvWithTimeout(fd, 10ms);
    }
    firstEventReceived->store(true);
    resp += test::recvUntilClosed(fd);
    EXPECT_EQ(BracketedFragments(resp), variant.expected);
  }
}

// The head of a request is parsed once, even when it is received in several reads: its parsing modifies it in place
// (decoded request-target, merged duplicate headers), and parsing it again would read something else.
TEST(HttpSplitRequest, HeadReceivedInTwoReadsIsParsedOnce) {
  ts.router().setDefault([](const HttpRequestView& req) {
    return HttpResponse(Format("{}|{}|{}|{}", req.path(), req.queryParamValueOrEmpty("a"),
                               req.queryParamValueOrEmpty("b"), req.headerValueOrEmpty("x-dup")));
  });
  static constexpr std::string_view kHead =
      "GET /p%2561th?a=1&b=x+y HTTP/1.1\r\nhost: x\r\nx-dup: v1\r\nuser-agent: t\r\nx-dup: v2\r\n\r\n";
  test::ClientConnection clientConnection(ts.port());
  const NativeHandle fd = clientConnection.fd();
  for (std::size_t cut = 1; cut < kHead.size(); ++cut) {
    SCOPED_TRACE(cut);
    test::sendAll(fd, kHead.substr(0, cut));
    std::this_thread::sleep_for(1ms);  // lets the server read the first part on its own
    test::sendAll(fd, kHead.substr(cut));
    const std::string resp = test::recvWithTimeout(fd, 2s);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    ASSERT_TRUE(resp.ends_with("/p%61th|1|x y|v1,v2")) << resp;
  }
}

// A request whose body is received after its head is served once its body is complete, without parsing its head
// again, and counted once.
TEST(HttpSplitRequest, BodyReceivedInSeveralReadsIsServedAndCountedOnce) {
  ts.router().setDefault([](const HttpRequestView& req) {
    return HttpResponse(Format("{}|{}|{}|{}", req.path(), req.queryParamValueOrEmpty("name"),
                               req.headerValueOrEmpty("x-dup"), req.body().size()));
  });
  static constexpr std::size_t kBodyPartSize = 1000;
  const std::string head =
      Format("POST /upload?id=7&name=a+b HTTP/1.1\r\nhost: x\r\nx-dup: v1\r\nx-dup: v2\r\ncontent-length: {}\r\n\r\n",
             3 * kBodyPartSize);
  const std::string bodyPart(kBodyPartSize, 'b');
  test::ClientConnection clientConnection(ts.port());
  const NativeHandle fd = clientConnection.fd();
  for (int requestPos = 0; requestPos < 2; ++requestPos) {
    SCOPED_TRACE(requestPos);
    const auto requestsServedBefore = ts.server.stats().totalRequestsServed;
    test::sendAll(fd, head);
    for (int partPos = 0; partPos < 3; ++partPos) {
      std::this_thread::sleep_for(2ms);
      test::sendAll(fd, bodyPart);
    }
    const std::string resp = test::recvWithTimeout(fd, 2s);
    ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
    EXPECT_TRUE(resp.ends_with("/upload|a b|v1,v2|3000")) << resp;
    EXPECT_EQ(ts.server.stats().totalRequestsServed, requestsServedBefore + 1);
  }
}

TEST(HttpSplitRequest, ChunkedBodyReceivedInSeveralReads) {
  ts.router().setDefault([](const HttpRequestView& req) {
    return HttpResponse(Format("{}|{}|{}", req.path(), req.queryParamValueOrEmpty("k"), req.body()));
  });
  test::ClientConnection clientConnection(ts.port());
  const NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, "POST /chunks?k=v+w&z HTTP/1.1\r\nhost: x\r\ntransfer-encoding: chunked\r\n\r\n");
  for (const std::string_view part : {"5\r\nhello\r\n", "1\r\n", "-\r\n6\r\nchunks\r\n", "0\r\n\r\n"}) {
    std::this_thread::sleep_for(2ms);
    test::sendAll(fd, part);
  }
  const std::string resp = test::recvWithTimeout(fd, 2s);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("/chunks|v w|hello-chunks")) << resp;
}

TEST(HttpExpect, ZeroLengthNo100) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("Z"); });
  std::string resp = test::sendAndCollect(
      ts.port(),
      "POST /z HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nexpect: 100-continue\r\nconnection: close\r\n\r\n");
  ASSERT_FALSE(resp.contains("100 Continue"));
  ASSERT_TRUE(resp.contains('Z'));
}

// Test empty tokens in Expect header (comma-separated with leading/trailing commas)
// Exercises the token.empty() continue path in handleExpectHeader
TEST(HttpExpect, EmptyTokensInExpectHeader) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("ET"); });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  // Leading comma, trailing comma, double comma -> empty tokens that should be skipped
  std::string headers =
      "POST /et HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: ,100-continue,,\r\nconnection: close\r\n\r\n"
      "hello";
  test::sendAll(fd, headers);
  std::string resp = test::recvUntilClosed(fd);
  // 100-continue should still be recognized despite surrounding empty tokens
  EXPECT_TRUE(resp.contains("ET")) << resp;
}

// Test unknown Expect token without expectation handler -> 417 Expectation Failed
TEST(HttpExpect, UnknownExpectTokenReturns417) {
  ts.server.setExpectationHandler({});
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("never"); });
  std::string resp = test::sendAndCollect(
      ts.port(),
      "POST /unk HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: unknown-token\r\nconnection: close\r\n\r\n"
      "hello");
  EXPECT_TRUE(resp.contains("417")) << resp;
}

TEST(HttpServer, PostConfigUpdateExceptionDoesNotCrash) {
  ts.postConfigUpdate(
      [](HttpServerConfig& /*cfg*/) { throw std::runtime_error("Intentional exception in config update"); });
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  ts.postConfigUpdate([](HttpServerConfig& /*cfg*/) { throw 42; });
  ts.postRouterUpdate([](Router& /*cfg*/) { throw std::runtime_error("Intentional exception in router update"); });
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  ts.postRouterUpdate([](Router& /*cfg*/) { throw 42; });
}

TEST(HttpServer, FailedConfigUpdateRestoresPreviousConfig) {
  const auto previousMaxBodyBytes = ts.server.config().maxBodyBytes;
  const auto previousMaxHeaderBytes = ts.server.config().maxHeaderBytes;
  const auto expectPreviousConfig = [&] {
    EXPECT_EQ(ts.server.config().maxBodyBytes, previousMaxBodyBytes);
    EXPECT_EQ(ts.server.config().maxHeaderBytes, previousMaxHeaderBytes);
  };

  // The changes made by an updater before it throws are discarded.
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxBodyBytes(12).withMaxHeaderBytes(4096);
    throw std::runtime_error("Intentional exception in config update");
  });
  expectPreviousConfig();
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxBodyBytes(12).withMaxHeaderBytes(4096);
    throw 42;  // NOLINT(bugprone-std-exception-baseclass)
  });
  expectPreviousConfig();

  // A config failing validation is rejected as a whole.
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxHeaderBytes(4096);
    cfg.maxBodyBytes = 0;
  });
  expectPreviousConfig();

  // The server keeps serving with its previous config.
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("still-serving"); });
  const auto resp = test::simpleGet(ts.port(), "/after-rejected-updates", {});
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  EXPECT_EQ(resp.body, "still-serving");
}

TEST(HttpServer, RejectedConfigUpdateDoesNotPreventTheNextOnes) {
  const auto previousMaxBodyBytes = ts.server.config().maxBodyBytes;
  const auto previousMaxHeaderBytes = ts.server.config().maxHeaderBytes;

  // Posted together (applied by the same event loop iteration, unless it runs in between): each one stands alone.
  ts.server.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxBodyBytes(13);
    throw std::runtime_error("Intentional exception in config update");
  });
  ts.postConfigUpdate(
      [previousMaxHeaderBytes](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(previousMaxHeaderBytes + 1); });

  EXPECT_EQ(ts.server.config().maxBodyBytes, previousMaxBodyBytes);
  EXPECT_EQ(ts.server.config().maxHeaderBytes, previousMaxHeaderBytes + 1);
  ts.postConfigUpdate(
      [previousMaxHeaderBytes](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(previousMaxHeaderBytes); });
}

TEST(HttpServer, ConfigUpdateWithUnopenableAccessLogFileIsRejected) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxBodyBytes(cfg.maxBodyBytes + 1);
    cfg.accessLog.sink = AccessLogConfig::Sink::File;
    cfg.accessLog.filePath = "/__aeronet_missing_dir__/access.log";
  });
  EXPECT_EQ(ts.server.config().accessLog.sink, AccessLogConfig::Sink::None);
  EXPECT_TRUE(ts.server.config().accessLog.filePath.empty());

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("still-serving"); });
  const auto resp = test::simpleGet(ts.port(), "/after-rejected-access-log", {});
  EXPECT_EQ(resp.statusCode, http::StatusCodeOK);
  EXPECT_EQ(resp.body, "still-serving");
}

TEST(HttpMaxRequests, CloseAfterLimit) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxRequestsPerConnection(2); });
  // parser error callback intentionally left empty in tests
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("Q"); });
  std::string resp = test::sendAndCollect(
      ts.port(),
      "GET /1 HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\nGET /2 HTTP/1.1\r\nhost: x\r\ncontent-length: "
      "0\r\n\r\nGET /3 HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\n");
  ASSERT_EQ(2, test::countOccurrences(resp, "HTTP/1.1 200"));
  ASSERT_EQ(2, test::countOccurrences(resp, "Q"));
}

TEST(HttpPipeline, SecondMalformedAfterSuccess) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });
  std::string resp = test::sendAndCollect(
      ts.port(), "GET /good HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\nBADSECONDREQUEST\r\n\r\n");
  ASSERT_TRUE(resp.contains("OK"));
  ASSERT_TRUE(resp.contains("400"));
}

TEST(HttpContentLength, ExplicitTooLarge413) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(10); });
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("R"); });
  std::string resp = test::sendAndCollect(
      ts.port(), "POST /big HTTP/1.1\r\nhost: x\r\ncontent-length: 20\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(resp.contains("413"));
}

TEST(HttpContentLength, PerRouteMaxBodyBytesRejects) {
  // Global limit is generous, per-route limit is tight
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(1024); });
  ts.router()
      .setPath(http::Method::POST, "/limited", [](const HttpRequestView&) { return HttpResponse("OK"); })
      .maxBodyBytes(10);
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });
  // Send 20 bytes body to /limited → should get 413
  test::ClientConnection cc1(ts.port());
  std::string req1 =
      "POST /limited HTTP/1.1\r\nhost: x\r\ncontent-length: 20\r\nconnection: close\r\n\r\n01234567890123456789";
  test::sendAll(cc1.fd(), req1);
  std::string resp1 = test::recvUntilClosed(cc1.fd());
  EXPECT_TRUE(resp1.contains("413")) << resp1;
}

TEST(HttpContentLength, PerRouteMaxBodyBytesAllowsSmallerBody) {
  // Per-route limit allows this body size
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(1024); });
  ts.router()
      .setPath(http::Method::POST, "/limited2", [](const HttpRequestView&) { return HttpResponse("OK"); })
      .maxBodyBytes(30);
  test::ClientConnection cc(ts.port());
  std::string req =
      "POST /limited2 HTTP/1.1\r\nhost: x\r\ncontent-length: 20\r\nconnection: close\r\n\r\n01234567890123456789";
  test::sendAll(cc.fd(), req);
  std::string resp = test::recvUntilClosed(cc.fd());
  EXPECT_TRUE(resp.contains("200")) << resp;
}

TEST(HttpContentLength, PerRouteMaxBodyBytesDoesNotAffectOtherRoutes) {
  // Only /limited3 has a tight limit; /other should use the global limit
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(1024); });
  ts.router()
      .setPath(http::Method::POST, "/limited3", [](const HttpRequestView&) { return HttpResponse("OK"); })
      .maxBodyBytes(5);
  ts.router().setPath(http::Method::POST, "/other", [](const HttpRequestView&) { return HttpResponse("OK"); });
  // /limited3 should reject 20-byte body
  test::ClientConnection cc1(ts.port());
  std::string req1 =
      "POST /limited3 HTTP/1.1\r\nhost: x\r\ncontent-length: 20\r\nconnection: close\r\n\r\n01234567890123456789";
  test::sendAll(cc1.fd(), req1);
  std::string resp1 = test::recvUntilClosed(cc1.fd());
  EXPECT_TRUE(resp1.contains("413")) << resp1;
  // /other should accept 20-byte body (global limit is 1024)
  test::ClientConnection cc2(ts.port());
  std::string req2 =
      "POST /other HTTP/1.1\r\nhost: x\r\ncontent-length: 20\r\nconnection: close\r\n\r\n01234567890123456789";
  test::sendAll(cc2.fd(), req2);
  std::string resp2 = test::recvUntilClosed(cc2.fd());
  EXPECT_TRUE(resp2.contains("200")) << resp2;
}

TEST(HttpContentLength, PerRouteMaxHeaderBytesRejects) {
  // Global header limit is generous, per-route limit is tight (50 bytes)
  ts.router()
      .setPath(http::Method::GET, "/hdr-limited", [](const HttpRequestView&) { return HttpResponse("OK"); })
      .maxHeaderBytes(50);
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });
  // Headers: "host: x\r\nx-big: <60 chars>\r\nconnection: close\r\n" → well over 50 bytes
  test::ClientConnection cc(ts.port());
  std::string bigHeader(60, 'A');
  std::string req = "GET /hdr-limited HTTP/1.1\r\nhost: x\r\nx-big: " + bigHeader + "\r\nconnection: close\r\n\r\n";
  test::sendAll(cc.fd(), req);
  std::string resp = test::recvUntilClosed(cc.fd());
  EXPECT_TRUE(resp.contains("431")) << resp;
}

TEST(HttpContentLength, PerRouteMaxHeaderBytesAllowsSmaller) {
  // Headers fit within the per-route limit
  ts.router()
      .setPath(http::Method::GET, "/hdr-ok", [](const HttpRequestView&) { return HttpResponse("OK"); })
      .maxHeaderBytes(500);
  test::ClientConnection cc(ts.port());
  std::string req = "GET /hdr-ok HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
  test::sendAll(cc.fd(), req);
  std::string resp = test::recvUntilClosed(cc.fd());
  EXPECT_TRUE(resp.contains("200")) << resp;
}

TEST(HttpContentLength, PerRouteMaxHeaderBytesDoesNotAffectOthers) {
  ts.router()
      .setPath(http::Method::GET, "/hdr-strict", [](const HttpRequestView&) { return HttpResponse("OK"); })
      .maxHeaderBytes(10);
  ts.router().setPath(http::Method::GET, "/hdr-free", [](const HttpRequestView&) { return HttpResponse("OK"); });
  // /hdr-strict should reject (headers > 10 bytes)
  test::ClientConnection cc1(ts.port());
  std::string req1 = "GET /hdr-strict HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
  test::sendAll(cc1.fd(), req1);
  std::string resp1 = test::recvUntilClosed(cc1.fd());
  EXPECT_TRUE(resp1.contains("431")) << resp1;
  // /hdr-free should pass (no per-route limit)
  test::ClientConnection cc2(ts.port());
  std::string req2 = "GET /hdr-free HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
  test::sendAll(cc2.fd(), req2);
  std::string resp2 = test::recvUntilClosed(cc2.fd());
  EXPECT_TRUE(resp2.contains("200")) << resp2;
}

TEST(HttpContentLength, PerRouteTimeoutClosesStaleRequest) {
  // Set a very short per-route timeout (30ms) on one route
  ts.router()
      .setPath(http::Method::POST, "/slow-route", [](const HttpRequestView&) { return HttpResponse("OK"); })
      .timeout(std::chrono::milliseconds{30});
  // Send a request with Content-Length but hold back the body → server waits for body
  test::ClientConnection cc(ts.port());
  std::string req = "POST /slow-route HTTP/1.1\r\nhost: x\r\ncontent-length: 100\r\nconnection: close\r\n\r\n";
  test::sendAll(cc.fd(), req);
  // Wait for the per-route deadline to expire and the sweep to answer 408 and close the connection. The wait ends with
  // the close: its bound only matters on a loaded runner, where the event loop may not run for hundreds of ms.
  std::string resp = test::recvUntilClosed(cc.fd(), std::chrono::seconds{5});
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 408")) << resp;
}

// The per-route deadline counts from the reception of the head: the body bytes received meanwhile do not push it back.
TEST(HttpContentLength, PerRouteTimeoutIsNotPushedBackByTheBody) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  static constexpr int kBodySize = 50;
  ts.resetRouterAndGet()
      .setPath(http::Method::POST, "/trickle", [](const HttpRequestView&) { return HttpResponse("OK"); })
      .timeout(std::chrono::milliseconds{100});
  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), Format("POST /trickle HTTP/1.1\r\nhost: x\r\ncontent-length: {}\r\n\r\n", kBodySize));
  // One body byte every 40 ms: the whole body would take 2 s.
  std::string resp;
  int nbSent = 0;
  for (; nbSent < kBodySize && resp.empty(); ++nbSent) {
    test::sendAll(cc.fd(), "a");
    resp = test::recvWithTimeout(cc.fd(), std::chrono::milliseconds{40});
  }
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 408")) << resp;
  EXPECT_LT(nbSent, kBodySize);
  ts.resetRouterAndGet();
}

// The per-route deadline of a request answered by a streaming handler ends with it: it does not close the connection
// once idle, and the next request starts its own timers.
TEST(HttpContentLength, PerRouteTimeoutEndsWithTheStreamedResponse) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg = TestServerConfig();
    cfg.withHeaderReadTimeout(std::chrono::milliseconds{100});
  });
  ts.resetRouterAndGet()
      .setPath(http::Method::GET, "/streamed",
               [](const HttpRequestView&, HttpResponseWriter& writer) { writer.writeBody("streamed"); })
      .timeout(std::chrono::milliseconds{30});
  test::ClientConnection cc(ts.port());
  test::sendAll(cc.fd(), "GET /streamed HTTP/1.1\r\nhost: x\r\n\r\n");
  const std::string first = test::recvWithTimeout(cc.fd(), std::chrono::seconds{2});
  EXPECT_TRUE(first.starts_with("HTTP/1.1 200")) << first;
  EXPECT_TRUE(first.contains("streamed")) << first;
  // Idle for longer than the route timeout: the sweeps run meanwhile.
  std::this_thread::sleep_for(std::chrono::milliseconds{150});
  test::sendAll(cc.fd(), "GET /streamed HTTP/1.1\r\nhost: x\r\n\r\n");
  const std::string second = test::recvWithTimeout(cc.fd(), std::chrono::seconds{2});
  EXPECT_TRUE(second.starts_with("HTTP/1.1 200")) << second;
  // The head of the third request, received in part, is bounded by the header read timeout.
  test::sendAll(cc.fd(), "GET /streamed HTTP/1.1\r\n");
  const std::string third = test::recvUntilClosed(cc.fd(), std::chrono::seconds{2});
  EXPECT_TRUE(third.starts_with("HTTP/1.1 408")) << third;
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  ts.resetRouterAndGet();
}

TEST(HttpContentLength, PerRouteTimeoutDoesNotAffectFastRequests) {
  // Short per-route timeout, but the request completes quickly
  ts.router()
      .setPath(http::Method::GET, "/fast-route", [](const HttpRequestView&) { return HttpResponse("Fast OK"); })
      .timeout(std::chrono::milliseconds{5000});
  test::ClientConnection cc(ts.port());
  std::string req = "GET /fast-route HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n";
  test::sendAll(cc.fd(), req);
  std::string resp = test::recvUntilClosed(cc.fd());
  EXPECT_TRUE(resp.contains("200")) << resp;
  EXPECT_TRUE(resp.contains("Fast OK")) << resp;
}

TEST(HttpContentLength, GlobalHeaders) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.addGlobalHeader({"X-Global", "gvalue"});
    cfg.addGlobalHeader({"X-Another", "anothervalue"});
    cfg.addGlobalHeader({"X-Custom", "global"});
  });
  ts.router().setDefault([](const HttpRequestView&) {
    HttpResponse respObj;
    // This header should not be overwritten by the global one
    respObj.header("x-custom", "original");
    respObj.body("R");
    return respObj;
  });
  std::string resp = test::sendAndCollect(ts.port(), "POST /big HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine("x-global", "gvalue")));
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine("x-another", "anothervalue")));
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine("x-custom", "original")));
  std::string datePrefix(http::Date);
  datePrefix.append(http::HeaderSep);
  EXPECT_TRUE(resp.contains(datePrefix));
}

TEST(HttpMakeResponse, PrefillsGlobalHeadersHttp11) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.addGlobalHeader({"X-Global", "gvalue"});
    cfg.addGlobalHeader({"X-Another", "anothervalue"});
    cfg.addGlobalHeader({"X-Custom", "from-global"});
  });

  ts.router().setDefault([](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeAccepted, "body-from-make", "text/custom");
    // Local header should override the global one when names collide
    resp.header("x-custom", "local");
    return resp;
  });

  const std::string resp =
      test::sendAndCollect(ts.port(), "GET /make-response HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");

  EXPECT_TRUE(resp.starts_with("HTTP/1.1 202"));
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine("x-global", "gvalue")));
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine("x-another", "anothervalue")));
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine("x-custom", "local")));
  EXPECT_TRUE(resp.contains("body-from-make"));
}

TEST(HttpBasic, LargePayload) {
  const std::string largeBody(1UL << 24U, 'a');

  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxOutboundBufferBytes(1UL << 25U);  // 32 MiB
  });
  ts.router().setDefault([&largeBody](const HttpRequestView&) { return HttpResponse(largeBody); });
  std::string resp = test::sendAndCollect(
      ts.port(), "GET /good HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp.contains(largeBody));
}

TEST(HttpBasic, ManyHeadersRequest) {
  // Test handling a request with thousands of headers
  static constexpr uint32_t kMaxHeaderBytes = 128U * 1024U;
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxHeaderBytes(kMaxHeaderBytes); });
  ts.router().setDefault([](const HttpRequestView& req) {
    int headerCount = 0;
    for (const auto& [key, value] : req.headers()) {
      if (key.starts_with("x-custom-")) {
        ++headerCount;
      }
    }
    return req.makeResponse("Received " + std::to_string(headerCount) + " custom headers");
  });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  // Build request with many custom headers
  static constexpr int kNbHeaders = 3000;
  RawChars req(kMaxHeaderBytes);
  req.unchecked_append("GET /test HTTP/1.1\r\nhost: localhost\r\n");
  for (int headerPos = 0; headerPos < kNbHeaders; ++headerPos) {
    req.append("X-Custom-");
    char headerPosCharStr[std::numeric_limits<decltype(headerPos)>::digits10 + 2];
    const char* pEnd = std::to_chars(headerPosCharStr, headerPosCharStr + sizeof(headerPosCharStr), headerPos).ptr;

    std::string_view headerPosStr(headerPosCharStr, pEnd);

    req.append(headerPosStr);
    req.append(": value");
    req.append(headerPosStr);
    req.append(http::CRLF);
  }
  req.append("content-length: 0\r\nconnection: close");
  req.append(http::DoubleCRLF);

  test::sendAll(fd, req);
  std::string resp = test::recvUntilClosed(fd);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 "));
  EXPECT_TRUE(resp.ends_with("Received " + std::to_string(kNbHeaders) + " custom headers"));
}

TEST(HttpBasic, InvalidContentLength) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("X"); });

  test::ClientConnection clientConnection(ts.port());
  std::string req = "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: invalid-length\r\nconnection: close\r\n\r\nHELLO";
  test::sendAll(clientConnection.fd(), req);
  std::string resp = test::recvUntilClosed(clientConnection.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 400")) << resp;

  // Now try with a negative Content-Length
  test::ClientConnection clientConnection2(ts.port());
  std::string req2 = "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: -5\r\nconnection: close\r\n\r\nHELLO";
  test::sendAll(clientConnection2.fd(), req2);
  std::string resp2 = test::recvUntilClosed(clientConnection2.fd());
  EXPECT_TRUE(resp2.starts_with("HTTP/1.1 400")) << resp2;

  // Now try with an excessively large Content-Length
  test::ClientConnection clientConnection3(ts.port());
  std::string req3 =
      "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 18446744073709551615000000000000\r\nconnection: "
      "close\r\n\r\nHELLO";
  test::sendAll(clientConnection3.fd(), req3);
  std::string resp3 = test::recvUntilClosed(clientConnection3.fd());
  EXPECT_TRUE(resp3.starts_with("HTTP/1.1 400")) << resp3;

  // Try with a partial match of std::from_chars:
  test::ClientConnection clientConnection4(ts.port());
  std::string req4 = "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 123abc\r\nconnection: close\r\n\r\nHELLO";
  test::sendAll(clientConnection4.fd(), req4);
  std::string resp4 = test::recvUntilClosed(clientConnection4.fd());
  EXPECT_TRUE(resp4.starts_with("HTTP/1.1 400")) << resp4;

  // Empty content length is invalid too
  test::ClientConnection clientConnection5(ts.port());
  std::string req5 = "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: \r\nconnection: close\r\n\r\nHELLO";
  test::sendAll(clientConnection5.fd(), req5);
  std::string resp5 = test::recvUntilClosed(clientConnection5.fd());
  EXPECT_TRUE(resp5.starts_with("HTTP/1.1 400")) << resp5;
}

TEST(HttpBasic, ManyHeadersResponse) {
  // Test generating a response with thousands of headers
  ts.router().setDefault([](const HttpRequestView&) {
    HttpResponse respObj;
    // Add 3000 custom headers to response
    for (int i = 0; i < 3000; ++i) {
      respObj.headerAddLine(LowerAsciiKey{"x-response-" + std::to_string(i)}, "value" + std::to_string(i));
    }
    respObj.body("Response with many headers");
    return respObj;
  });
  std::string resp = test::sendAndCollect(
      ts.port(), "GET /test HTTP/1.1\r\nhost: localhost\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(resp.contains("Response with many headers"));

  // Verify some of the custom headers are present
  EXPECT_TRUE(resp.contains("x-response-0: value0"));
  EXPECT_TRUE(resp.contains("x-response-500: value500"));
  EXPECT_TRUE(resp.contains("x-response-999: value999"));
  EXPECT_TRUE(resp.contains("x-response-1499: value1499"));
  EXPECT_TRUE(resp.contains("x-response-1999: value1999"));
  EXPECT_TRUE(resp.contains("x-response-2999: value2999"));
}

TEST(HttpExpectation, UnknownExpectationReturns417) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("X"); });

  std::string resp = test::sendAndCollect(
      ts.port(),
      "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\nexpect: custom-token\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(resp.contains("417")) << resp;
}

TEST(HttpExpectation, MultipleTokensWithUnknownShouldReturn417) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("X"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  ASSERT_GE(fd, 0);
  // Include 100-continue and an unknown token -> RFC requires 417
  std::string req =
      "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: 100-continue, custom-token\r\nconnection: "
      "close\r\n\r\nHELLO";
  test::sendAll(fd, req);
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.contains("417")) << resp;
}

TEST(HttpExpectation, HandlerCanEmit100Continue) {
  // Register handler that emits 100 Continue for token "100-continue-custom"
  ts.server.setExpectationHandler([](const HttpRequestView& /*req*/, std::string_view token) {
    SingleHttpServer::ExpectationResult res;
    if (token == "100-continue-custom") {
      res.kind = SingleHttpServer::ExpectationResultKind::Interim;
      res.interimStatus = 100;
      return res;
    }
    res.kind = SingleHttpServer::ExpectationResultKind::Continue;
    return res;
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  std::string resp = test::sendAndCollect(
      ts.port(),
      "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: 100-continue-custom\r\nconnection: "
      "close\r\n\r\nHELLO");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 100 Continue")) << resp;
  ASSERT_TRUE(resp.contains("200")) << resp;
}

TEST(HttpExpectation, HandlerCanEmit102Interim) {
  // Register handler that emits 102 Processing for token "102-processing"
  ts.server.setExpectationHandler([](const HttpRequestView& /*req*/, std::string_view token) {
    SingleHttpServer::ExpectationResult res;
    if (token == "102-processing") {
      res.kind = SingleHttpServer::ExpectationResultKind::Interim;
      res.interimStatus = 102;
      return res;
    }
    res.kind = SingleHttpServer::ExpectationResultKind::Continue;
    return res;
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  std::string resp = test::sendAndCollect(
      ts.port(),
      "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: 102-processing\r\nconnection: close\r\n\r\nHELLO");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 102 Processing")) << resp;
  ASSERT_TRUE(resp.contains("200")) << resp;
}

TEST(HttpExpectation, HandlerCanEmitArbitraryInterimStatus) {
  // Register handler that emits 103 Early Hints (default case handling)
  ts.server.setExpectationHandler([](const HttpRequestView& /*req*/, std::string_view token) {
    SingleHttpServer::ExpectationResult res;
    if (token == "103-early-hints") {
      res.kind = SingleHttpServer::ExpectationResultKind::Interim;
      res.interimStatus = 103;
      return res;
    }
    res.kind = SingleHttpServer::ExpectationResultKind::Continue;
    return res;
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  std::string resp = test::sendAndCollect(
      ts.port(),
      "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: 103-early-hints\r\nconnection: close\r\n\r\nHELLO");
  // Status line without reason phrase, but with the space before it (RFC 9112 §4), then the empty line.
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 103 \r\n\r\nHTTP/1.1 200")) << resp;
}

// RFC 9110 §15.2: an HTTP/1.0 client cannot receive a 1xx response. The interim responses of the expectation handler
// are not sent, like the 100 Continue, and the request is served.
TEST(HttpExpectation, NoInterimResponseToHttp10Client) {
  ts.server.setExpectationHandler([](const HttpRequestView& /*req*/, std::string_view token) {
    SingleHttpServer::ExpectationResult res;
    res.kind = SingleHttpServer::ExpectationResultKind::Interim;
    res.interimStatus = token == "x-continue" ? 100 : 102;
    return res;
  });
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });

  const std::string resp = test::sendAndCollect(ts.port(),
                                                "POST /x HTTP/1.0\r\nhost: x\r\ncontent-length: 5\r\nexpect: "
                                                "x-continue, 102-processing, 100-continue\r\n\r\nHELLO");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 1) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\nHELLO")) << resp;
}

TEST(HttpExpectation, ExpectationHandlerErrors) {
  // Handler throws an exception
  ts.server.setExpectationHandler([](const HttpRequestView&, std::string_view token) {
    if (token == "throwsStdException") {
      throw std::runtime_error("boom");
    }
    if (token == "throwsCustomException") {
      // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
      throw 42;
    }
    SingleHttpServer::ExpectationResult res;
    if (token == "bad-interim1") {
      res.kind = SingleHttpServer::ExpectationResultKind::Interim;
      res.interimStatus = 250;  // invalid: not 1xx
      return res;
    }
    if (token == "bad-interim2") {
      res.kind = SingleHttpServer::ExpectationResultKind::Interim;
      res.interimStatus = 99;  // invalid: not 1xx
      return res;
    }
    if (token == "bad-interim3") {
      res.kind = SingleHttpServer::ExpectationResultKind::Interim;
      res.interimStatus = 101;  // invalid: Switching Protocols is not an interim response
      return res;
    }
    if (token == "expectation-failure") {
      res.kind = SingleHttpServer::ExpectationResultKind::Reject;
      return res;
    }
    res.kind = SingleHttpServer::ExpectationResultKind::Continue;
    return res;
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("SHOULD NOT SEE"); });

  for (std::string_view token : {
           "throwsStdException",
           "throwsCustomException",
           "bad-interim1",
           "bad-interim2",
           "bad-interim3",
           "expectation-failure",
       }) {
    auto req = Format(
        "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: {}\r\nconnection: close\r\n\r\nHELLO", token);

    test::ClientConnection clientConnection(ts.port());
    NativeHandle fd = clientConnection.fd();
    test::sendAll(fd, req);
    std::string resp = test::recvUntilClosed(fd);
    // Server should return 500 due to exception in handler and not invoke handler body
    if (token.starts_with("throws")) {
      EXPECT_TRUE(resp.starts_with("HTTP/1.1 500")) << resp;
      EXPECT_TRUE(resp.contains("Internal Server Error")) << resp;
    } else if (token.starts_with("bad")) {
      // No interim response is sent before the 500.
      EXPECT_TRUE(resp.starts_with("HTTP/1.1 500")) << resp;
      EXPECT_TRUE(resp.contains("Server Error")) << resp;
    } else {
      EXPECT_EQ(token, "expectation-failure");
      EXPECT_TRUE(resp.starts_with("HTTP/1.1 417")) << resp;
    }
    EXPECT_FALSE(resp.contains("SHOULD NOT SEE")) << resp;
  }
}

TEST(HttpExpectation, HandlerFinalResponseSkipsBody) {
  // Handler returns a final response immediately
  ts.server.setExpectationHandler([](const HttpRequestView& /*req*/, std::string_view token) {
    SingleHttpServer::ExpectationResult res;
    if (token == "auth-check") {
      res.kind = SingleHttpServer::ExpectationResultKind::FinalResponse;
      HttpResponse hr(403, "Forbidden");
      hr.body("nope");
      res.finalResponse = std::move(hr);
      return res;
    }
    res.kind = SingleHttpServer::ExpectationResultKind::Continue;
    return res;
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("SHOULD NOT SEE"); });

  std::string resp = test::sendAndCollect(
      ts.port(),
      "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: auth-check\r\nconnection: close\r\n\r\nHELLO");
  ASSERT_TRUE(resp.contains("403")) << resp;
  ASSERT_TRUE(resp.contains("nope")) << resp;
  ASSERT_FALSE(resp.contains("SHOULD NOT SEE")) << resp;
}

namespace {

void InstallAuthCheckExpectationHandler() {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  ts.server.setExpectationHandler([](const HttpRequestView& /*req*/, std::string_view token) {
    SingleHttpServer::ExpectationResult res;
    res.kind = SingleHttpServer::ExpectationResultKind::Continue;
    if (token == "auth-check") {
      res.kind = SingleHttpServer::ExpectationResultKind::FinalResponse;
      res.finalResponse = HttpResponse(http::StatusCodeForbidden, "[denied]");
    }
    return res;
  });
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(Format("[{}]", req.path())); });
}

}  // namespace

// A final response to the expectations of a request without body, pipelined between other requests, consumes its head:
// the requests behind it are served right away.
TEST(HttpExpectation, HandlerFinalResponseToPipelinedRequestWithoutBody) {
  InstallAuthCheckExpectationHandler();
  const std::string resp = test::sendAndCollect(ts.port(),
                                                "GET /a HTTP/1.1\r\nhost: x\r\n\r\n"
                                                "GET /x HTTP/1.1\r\nhost: x\r\nexpect: auth-check\r\n\r\n"
                                                "GET /b HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  EXPECT_EQ(BracketedFragments(resp), "[/a][denied][/b]");
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 403"), 1) << resp;
}

// A final response to the expectations of a request announcing a body closes the connection: the client may send the
// body anyway, which could not be told apart from the next request.
TEST(HttpExpectation, HandlerFinalResponseToRequestAnnouncingBodyClosesConnection) {
  InstallAuthCheckExpectationHandler();
  for (const std::string_view framing : {"content-length: 5", "transfer-encoding: chunked"}) {
    SCOPED_TRACE(framing);
    const std::string resp =
        test::sendAndCollect(ts.port(), Format("GET /a HTTP/1.1\r\nhost: x\r\n\r\n"
                                               "POST /x HTTP/1.1\r\nhost: x\r\n{}\r\nexpect: auth-check\r\n\r\n"
                                               "GET /b HTTP/1.1\r\nhost: x\r\n\r\n",
                                               framing));
    EXPECT_EQ(BracketedFragments(resp), "[/a][denied]");
    EXPECT_EQ(test::countOccurrences(resp, http::HTTP11SPSv), 2) << resp;
    EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, http::close))) << resp;
  }
}

TEST(HttpExpectation, Mixed100AndCustomWithHandlerContinue) {
  // Handler accepts custom token and returns Continue
  ts.server.setExpectationHandler([](const HttpRequestView& /*req*/, std::string_view token) {
    SingleHttpServer::ExpectationResult res;
    if (token == "custom-ok") {
      res.kind = SingleHttpServer::ExpectationResultKind::Continue;
      return res;
    }
    res.kind = SingleHttpServer::ExpectationResultKind::Continue;
    return res;
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("DONE"); });

  test::ClientConnection clientConnection(ts.port());
  const std::string resp = test::SendExpectingContinue(clientConnection.fd(),
                                                       "POST /x HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: "
                                                       "100-continue, custom-ok\r\nconnection: close\r\n\r\n",
                                                       "HELLO");
  // Should see 100 Continue (the custom token continuing) and final 200
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("DONE")) << resp;
}

TEST(HttpChunked, DecodeBasic) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req) {
    return HttpResponse(http::StatusCodeOK)
        .body(std::string("LEN=") + std::to_string(req.body().size()) + ":" + std::string(req.body()));
  });

  std::string resp =
      test::sendAndCollect(ts.port(),
                           "POST /c HTTP/1.1\r\nhost: x\r\ntransfer-encoding: chunked\r\nconnection: close\r\n\r\n"
                           "4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n");
  ASSERT_TRUE(resp.contains("LEN=9:Wikipedia"));
}

TEST(HttpHead, NoBodyReturned) {
  ts.resetRouterAndGet().setDefault(
      [](const HttpRequestView& req) { return HttpResponse(std::string("DATA-") + std::string(req.path())); });
  std::string resp = test::sendAndCollect(ts.port(), "HEAD /head HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  // Should have Content-Length header referencing length of would-be body (which is 10: DATA-/head)
  ASSERT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentLength, "10")));
  // And not actually contain DATA-/head bytes after header terminator
  auto hdrEnd = resp.find(http::DoubleCRLF);
  ASSERT_NE(std::string::npos, hdrEnd);
  std::string after = resp.substr(hdrEnd + http::DoubleCRLF.size());
  ASSERT_TRUE(after.empty());
}

TEST(HttpExpect, ContinueFlow) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg = TestServerConfig();
    cfg.withMaxBodyBytes(5);
  });
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  test::ClientConnection cnx(ts.port());
  const std::string headers =
      "POST /e HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: 100-continue\r\nconnection: close\r\n\r\n";
  // The body is sent once the interim 100 Continue response is received.
  const std::string full = test::SendExpectingContinue(cnx.fd(), headers, "hello");
  ASSERT_TRUE(full.starts_with(http::HTTP11_100_CONTINUE)) << full;
  ASSERT_TRUE(full.contains("hello")) << full;
}

namespace {

// The head of a request announcing a body of 5 bytes, whose client waits for 100 Continue before sending it. Without
// 'connection: close' among extraHeaders, the client keeps its connection alive.
std::string ExpectContinueHead(std::string_view method, std::string_view target, std::string_view extraHeaders = {}) {
  return Format("{} {} HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nexpect: 100-continue\r\n{}\r\n", method, target,
                extraHeaders);
}

// Checks the response to a request, keeping its connection alive, answered from its head with 'statusCode' (RFC 9110
// §10.1.1): without 100 Continue, the client not sending its body, and announcing the close of the connection (as
// returned by SendExpectingContinue()), since the client may send its body anyway.
void ExpectAnsweredWithout100Continue(std::string_view resp, http::StatusCode statusCode) {
  EXPECT_TRUE(resp.starts_with(Format("HTTP/1.1 {} ", statusCode))) << resp;
  EXPECT_FALSE(resp.contains("100 Continue")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::Connection, http::close))) << resp;
}

}  // namespace

// A request whose final status is known from its method, path and headers is answered without 100 Continue.
TEST(HttpExpectContinue, FinalStatusKnownFromHeadIsSentWithout100Continue) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  std::atomic<int> handlerCalls{0};
  ts.resetRouterAndGet().setPath(http::Method::GET, "/get-only", [&handlerCalls](const HttpRequestView&) {
    ++handlerCalls;
    return HttpResponse("get");
  });

  struct Case {
    std::string head;
    http::StatusCode statusCode;
  };
  for (const Case& tc : {
           Case{ExpectContinueHead("POST", "/missing"), http::StatusCodeNotFound},
           Case{
               "PUT /missing HTTP/1.1\r\nhost: x\r\ntransfer-encoding: chunked\r\nexpect: 100-continue\r\n\r\n",
               http::StatusCodeNotFound,
           },
           Case{ExpectContinueHead("POST", "/get-only"), http::StatusCodeMethodNotAllowed},
           Case{ExpectContinueHead("TRACE", "/get-only"), http::StatusCodeMethodNotAllowed},  // TRACE disabled
           Case{ExpectContinueHead("OPTIONS", "*"), http::StatusCodeOK},
       }) {
    SCOPED_TRACE(tc.head);
    test::ClientConnection cnx(ts.port());
    ExpectAnsweredWithout100Continue(test::SendExpectingContinue(cnx.fd(), tc.head, "hello"), tc.statusCode);
  }
  EXPECT_EQ(handlerCalls.load(), 0);
}

// A TRACE request announcing content is answered 400 when TRACE is enabled: without 100 Continue either.
TEST(HttpExpectContinue, TraceWithContentIsAnswered400Without100Continue) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg = TestServerConfig();
    cfg.withTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainAndTLS);
  });
  ts.resetRouterAndGet();
  test::ClientConnection cnx(ts.port());
  ExpectAnsweredWithout100Continue(test::SendExpectingContinue(cnx.fd(), ExpectContinueHead("TRACE", "/t"), "hello"),
                                   http::StatusCodeBadRequest);
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
}

// The request middleware runs before 100 Continue is sent: when it answers, the client does not send the body.
TEST(HttpExpectContinue, RequestMiddlewareAnswerIsSentWithout100Continue) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  std::atomic<int> handlerCalls{0};
  auto router = ts.resetRouterAndGet();
  router.addRequestMiddleware([](HttpRequestView& req) {
    if (req.headerValueOrEmpty("authorization").empty()) {
      return MiddlewareResult::ShortCircuit(HttpResponse(http::StatusCodeUnauthorized, "authentication required"));
    }
    return MiddlewareResult::Continue();
  });
  router
      .setPath(http::Method::POST, "/upload",
               [&handlerCalls](const HttpRequestView& req) {
                 ++handlerCalls;
                 return HttpResponse(req.body());
               })
      .before([](HttpRequestView& req) {
        if (req.queryParamValueOrEmpty("deny") == "1") {
          return MiddlewareResult::ShortCircuit(HttpResponse(http::StatusCodeForbidden, "denied"));
        }
        return MiddlewareResult::Continue();
      });

  {  // The global middleware answers
    test::ClientConnection cnx(ts.port());
    const std::string resp = test::SendExpectingContinue(cnx.fd(), ExpectContinueHead("POST", "/upload"), "hello");
    ExpectAnsweredWithout100Continue(resp, http::StatusCodeUnauthorized);
    EXPECT_TRUE(resp.ends_with("authentication required")) << resp;
  }
  {  // The middleware of the route answers
    test::ClientConnection cnx(ts.port());
    const std::string resp = test::SendExpectingContinue(
        cnx.fd(), ExpectContinueHead("POST", "/upload?deny=1", "authorization: Bearer t\r\n"), "hello");
    ExpectAnsweredWithout100Continue(resp, http::StatusCodeForbidden);
    EXPECT_TRUE(resp.ends_with("denied")) << resp;
  }
  EXPECT_EQ(handlerCalls.load(), 0);
  {  // Both continue: 100 Continue, then the response of the handler
    test::ClientConnection cnx(ts.port());
    const std::string resp = test::SendExpectingContinue(
        cnx.fd(), ExpectContinueHead("POST", "/upload", "authorization: Bearer t\r\nconnection: close\r\n"), "hello");
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 ")) << resp;
    EXPECT_TRUE(resp.ends_with("hello")) << resp;
  }
  EXPECT_EQ(handlerCalls.load(), 1);
  ts.resetRouterAndGet();
}

// A request answered before its body no longer awaits it: its large response, waiting for a slow reader, is not cut by
// a body read timeout (the connection closes once it is sent).
TEST(HttpExpectContinue, AnswerBeforeBodyIsNotCutByTheBodyReadTimeout) {
  static constexpr std::size_t kResponseBodySize = 16UL << 20U;
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg = TestServerConfig();
    cfg.withBodyReadTimeout(std::chrono::milliseconds{20}).withMaxOutboundBufferBytes(32U << 20U);
  });
  ts.resetRouterAndGet().addRequestMiddleware([](HttpRequestView&) {
    return MiddlewareResult::ShortCircuit(
        HttpResponse(http::StatusCodeUnauthorized, std::string(kResponseBodySize, 'a')));
  });
  std::atomic<int> nbParserErrors{0};
  ts.server.setParserErrorCallback([&nbParserErrors](http::StatusCode) { ++nbParserErrors; });
  test::ClientConnection cnx(ts.port());
  test::sendAll(cnx.fd(), ExpectContinueHead("POST", "/upload"));
  // The response waits for the client, longer than the body read timeout: the sweeps run meanwhile.
  std::this_thread::sleep_for(std::chrono::milliseconds{150});
  const std::string resp = test::recvUntilClosed(cnx.fd());
  ts.server.setParserErrorCallback({});
  ExpectAnsweredWithout100Continue(resp.substr(0, 256), http::StatusCodeUnauthorized);
  const std::size_t headEnd = resp.find(http::DoubleCRLF);
  ASSERT_NE(headEnd, std::string::npos);
  EXPECT_EQ(resp.size() - headEnd - http::DoubleCRLF.size(), kResponseBodySize);
  EXPECT_EQ(nbParserErrors.load(), 0);
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  ts.resetRouterAndGet();
}

// The request middleware of a request whose client waits for 100 Continue runs once, before its body is received; its
// handler, called once the body is received, sees the path and query parameters. The request pipelined behind it goes
// through its own request middleware.
TEST(HttpExpectContinue, RequestMiddlewareRunsOnceBefore100Continue) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  std::atomic<int> globalCalls{0};
  std::atomic<int> routeCalls{0};
  auto router = ts.resetRouterAndGet();
  router.addRequestMiddleware([&globalCalls](HttpRequestView&) {
    ++globalCalls;
    return MiddlewareResult::Continue();
  });
  router
      .setPath(http::Method::POST, "/items/{id}",
               [](const HttpRequestView& req) {
                 return HttpResponse(
                     Format("{}|{}|{}", req.pathParamValueOrEmpty("id"), req.queryParamValueOrEmpty("q"), req.body()));
               })
      .before([&routeCalls](HttpRequestView&) {
        ++routeCalls;
        return MiddlewareResult::Continue();
      });

  test::ClientConnection cnx(ts.port());
  test::sendAll(cnx.fd(), ExpectContinueHead("POST", "/items/42?q=abc"));
  EXPECT_EQ(test::RecvHead(cnx.fd()), http::HTTP11_100_CONTINUE);
  EXPECT_EQ(globalCalls.load(), 1);
  EXPECT_EQ(routeCalls.load(), 1);

  // The body, in two parts, the second one followed by the next request.
  test::sendAll(cnx.fd(), "hel");
  std::this_thread::sleep_for(20ms);
  test::sendAll(cnx.fd(), "loPOST /items/7 HTTP/1.1\r\nhost: x\r\ncontent-length: 2\r\nconnection: close\r\n\r\nhi");
  const std::string resp = test::recvUntilClosed(cnx.fd());
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200 "), 2) << resp;
  EXPECT_TRUE(resp.contains("\r\n\r\n42|abc|helloHTTP/1.1 200 ")) << resp;
  EXPECT_TRUE(resp.ends_with("\r\n\r\n7||hi")) << resp;
  EXPECT_EQ(globalCalls.load(), 2);
  EXPECT_EQ(routeCalls.load(), 2);
  ts.resetRouterAndGet();
}

// The route of a request is matched again once its body is received after 100 Continue: removed meanwhile by a router
// update, the request is answered 404, without calling a handler.
TEST(HttpExpectContinue, RouteRemovedAfter100ContinueIsAnswered404) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  std::atomic<int> handlerCalls{0};
  ts.resetRouterAndGet().setPath(http::Method::POST, "/upload", [&handlerCalls](const HttpRequestView& req) {
    ++handlerCalls;
    return HttpResponse(req.body());
  });

  test::ClientConnection cnx(ts.port());
  test::sendAll(cnx.fd(), ExpectContinueHead("POST", "/upload", "connection: close\r\n"));
  EXPECT_EQ(test::RecvHead(cnx.fd()), http::HTTP11_100_CONTINUE);
  ts.resetRouter();
  test::sendAll(cnx.fd(), "hello");
  const std::string resp = test::recvUntilClosed(cnx.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 404 ")) << resp;
  EXPECT_EQ(handlerCalls.load(), 0);
}

// What is kept while a request is served in several passes (its expectations answered, its request middleware run
// before 100 Continue, its parsed head waiting for its body) is forgotten once it ends: on a keep-alive connection,
// each request waiting for 100 Continue gets it, and each request goes through its own request middleware and is parsed
// from its head, whatever the previous one.
TEST(HttpExpectContinue, EachRequestOfAKeepAliveConnectionIsServedFromItsStart) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  std::atomic<int> middlewareCalls{0};
  auto router = ts.resetRouterAndGet();
  router.addRequestMiddleware([&middlewareCalls](HttpRequestView&) {
    ++middlewareCalls;
    return MiddlewareResult::Continue();
  });
  router.setPath(http::Method::POST, "/items/{id}", [](const HttpRequestView& req) {
    return HttpResponse(Format("{}|{}", req.pathParamValueOrEmpty("id"), req.body()));
  });

  test::ClientConnection cnx(ts.port());
  for (int requestPos = 1; requestPos <= 4; ++requestPos) {
    SCOPED_TRACE(requestPos);
    const std::string target = Format("/items/{}", requestPos);
    const bool expectsContinue = requestPos % 2 == 1;
    test::sendAll(cnx.fd(), expectsContinue
                                ? ExpectContinueHead("POST", target)
                                : Format("POST {} HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\n\r\n", target));
    if (expectsContinue) {
      ASSERT_EQ(test::RecvHead(cnx.fd()), http::HTTP11_100_CONTINUE);
    }
    // The body in two parts: the request is served again for the second one.
    test::sendAll(cnx.fd(), "hel");
    std::this_thread::sleep_for(20ms);
    test::sendAll(cnx.fd(), "lo");
    const std::string resp = test::recvWithTimeout(cnx.fd(), 2s);
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 ")) << resp;
    EXPECT_TRUE(resp.ends_with(Format("\r\n\r\n{}|hello", requestPos))) << resp;
    EXPECT_EQ(middlewareCalls.load(), requestPos);
  }
  ts.resetRouterAndGet();
}

// The CORS policy of the route denying the origin of the request: answered 403 without 100 Continue.
TEST(HttpExpectContinue, CorsDenialIsSentWithout100Continue) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  std::atomic<int> handlerCalls{0};
  CorsPolicy policy(CorsPolicy::Active::On);
  policy.allowOrigin("https://app.example").allowMethods(http::Method::POST);
  ts.resetRouterAndGet()
      .setPath(http::Method::POST, "/cors",
               [&handlerCalls](const HttpRequestView&) {
                 ++handlerCalls;
                 return HttpResponse("side effect");
               })
      .cors(std::move(policy));

  test::ClientConnection cnx(ts.port());
  ExpectAnsweredWithout100Continue(
      test::SendExpectingContinue(cnx.fd(), ExpectContinueHead("POST", "/cors", "origin: https://evil.example\r\n"),
                                  "hello"),
      http::StatusCodeForbidden);
  EXPECT_EQ(handlerCalls.load(), 0);
}

// The body of a request with a streaming handler is received before its call: 100 Continue is sent.
TEST(HttpExpectContinue, StreamingHandlerGets100Continue) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  ts.resetRouterAndGet().setPath(http::Method::POST, "/stream",
                                 [](const HttpRequestView& req, HttpResponseWriter& writer) {
                                   writer.status(http::StatusCodeOK);
                                   writer.writeBody(req.body());
                                   writer.end();
                                 });
  test::ClientConnection cnx(ts.port());
  const std::string resp =
      test::SendExpectingContinue(cnx.fd(), ExpectContinueHead("POST", "/stream", "connection: close\r\n"), "hello");
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 ")) << resp;
  EXPECT_TRUE(resp.contains("hello")) << resp;
}

// A body received along with its head does not need 100 Continue (RFC 9110 §10.1.1): the connection stays open.
TEST(HttpExpectContinue, BodyReceivedWithHeadGetsNo100Continue) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  const std::string resp =
      test::sendAndCollect(ts.port(), ExpectContinueHead("POST", "/a") + "hello" +
                                          ExpectContinueHead("POST", "/b", "connection: close\r\n") + "world");
  EXPECT_FALSE(resp.contains("100 Continue")) << resp;
  EXPECT_EQ(test::countOccurrences(resp, "HTTP/1.1 200 "), 2) << resp;
  EXPECT_TRUE(resp.ends_with("world")) << resp;
}

// A CONNECT request is not routed: its tunnel is established once its body is received, after 100 Continue.
TEST(HttpExpectContinue, ConnectGets100Continue) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  test::ClientConnection cnx(ts.port());
  const std::string resp = test::SendExpectingContinue(
      cnx.fd(), ExpectContinueHead("CONNECT", "example.com:443", "connection: close\r\n"), "hello");
  // No CONNECT target is allowed by default.
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 403 ")) << resp;
}

TEST(HttpChunked, RejectTooLarge) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg = TestServerConfig();
    cfg.withMaxBodyBytes(4);  // very small limit
  });
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  test::ClientConnection cnx(ts.port());
  NativeHandle fd = cnx.fd();
  // Single 5-byte chunk exceeds limit 4
  std::string req =
      "POST /big HTTP/1.1\r\nhost: x\r\ntransfer-encoding: chunked\r\nconnection: close\r\n\r\n5\r\nabcde\r\n0\r\n\r\n";
  test::sendAll(fd, req);
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.contains("413"));
}

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
TEST(HttpAsync, FlushPendingResponseAfterBody) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg = TestServerConfig(); });
  // Handler completes immediately but body wasn't ready when started.
  ts.resetRouterAndGet().setPath(http::Method::POST, "/async-flush",
                                 []([[maybe_unused]] HttpRequestView& req) -> RequestTask<HttpResponse> {
                                   // Return a response immediately; if the request body
                                   // wasn't ready the server will hold it as pending.
                                   co_return HttpResponse("async-ok");
                                 });

  test::ClientConnection cnx(ts.port());
  NativeHandle fd = cnx.fd();

  // Send headers first without body so server marks async.needsBody=true
  std::string hdrs = "POST /async-flush HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nconnection: close\r\n\r\n";
  test::sendAll(fd, hdrs);

  // Give server a short moment to start handler and mark response pending.
  std::this_thread::sleep_for(20ms);  // NOLINT(misc-include-cleaner)

  // Now send the body which should trigger tryFlushPendingAsyncResponse and send the response.
  test::sendAll(fd, "hello");

  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.contains("async-ok")) << resp;
}
#endif

TEST(HttpHead, MaxRequestsApplied) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withMaxRequestsPerConnection(3); });
  auto port = ts.port();
  ts.router().setDefault([]([[maybe_unused]] const HttpRequestView& req) { return HttpResponse("IGNORED"); });
  test::ClientConnection clientConnection(port);
  NativeHandle fd = clientConnection.fd();
  // 4 HEAD requests pipelined; only 3 responses expected then close
  std::string reqs;
  for (int i = 0; i < 4; ++i) {
    reqs += "HEAD /h" + std::to_string(i) + " HTTP/1.1\r\nhost: x\r\ncontent-length: 0\r\n\r\n";
  }
  test::sendAll(fd, reqs);
  std::string resp = test::recvUntilClosed(fd);
  int statusCount = 0;
  std::size_t pos = 0;
  while ((pos = resp.find("HTTP/1.1 200", pos)) != std::string::npos) {
    ++statusCount;
    pos += 11;
  }
  ASSERT_EQ(3, statusCount) << resp;
  // HEAD responses must not include body; ensure no accidental body token present
  ASSERT_FALSE(resp.contains("IGNORED"));
}

// Test immutable config changes are rejected at runtime (nbThreads)
TEST(SingleHttpServer, ImmutableConfigChangeNbThreadsIgnored) {
  auto origThreadCount = ts.server.config().nbThreads;
  ts.postConfigUpdate([origThreadCount](HttpServerConfig& cfg) { cfg.nbThreads = origThreadCount + 1; });
  // Give the server time to process the config update
  std::this_thread::sleep_for(10ms);  // NOLINT(misc-include-cleaner)
  ASSERT_EQ(origThreadCount, ts.server.config().nbThreads);
}

// Test immutable config changes are rejected at runtime (port)
TEST(SingleHttpServer, ImmutableConfigChangePortIgnored) {
  auto origPort = ts.server.config().port;
  ts.postConfigUpdate([origPort](HttpServerConfig& cfg) { cfg.port = origPort + 1; });
  std::this_thread::sleep_for(10ms);
  ASSERT_EQ(origPort, ts.server.config().port);
}

// Test immutable config changes are rejected at runtime (reusePort)
TEST(SingleHttpServer, ImmutableConfigChangeReusePortIgnored) {
  auto origReusePort = ts.server.config().reusePort;
  ts.postConfigUpdate([origReusePort](HttpServerConfig& cfg) { cfg.reusePort = !origReusePort; });
  std::this_thread::sleep_for(10ms);
  ASSERT_EQ(origReusePort, ts.server.config().reusePort);
}

namespace {

// Copyable on its creation thread only: elsewhere, its copy throws an exception which is not a std::exception.
class ThrowingCopyHandler {
 public:
  ThrowingCopyHandler() noexcept = default;
  // NOLINTNEXTLINE(bugprone-exception-escape)
  ThrowingCopyHandler(const ThrowingCopyHandler& other) : _threadId(other._threadId) {
    if (std::this_thread::get_id() != _threadId) {
      throw 42;  // NOLINT(bugprone-std-exception-baseclass)
    }
  }
  ThrowingCopyHandler& operator=(const ThrowingCopyHandler&) = delete;
  ~ThrowingCopyHandler() = default;

  HttpResponse operator()([[maybe_unused]] const HttpRequestView& req) const { return HttpResponse("OK"); }

 private:
  std::thread::id _threadId{std::this_thread::get_id()};
};

}  // namespace

// router() waits for the update, and rethrows its exception to the caller.
TEST(SingleHttpServer, SynchronousRouterUpdateExceptionRethrown) {
  EXPECT_THROW(
      ts.router().setPath(http::Method::GET, "no-slash", [](const HttpRequestView&) { return HttpResponse(); }),
      std::invalid_argument);
  // The handler is copied for each method, by the event loop.
  EXPECT_THROW(ts.router().setPath(http::Method::GET | http::Method::POST, "/copied", ThrowingCopyHandler{}), int);

  EXPECT_NO_THROW(ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); }));
  EXPECT_TRUE(test::simpleGet(ts.port(), "/").starts_with("HTTP/1.1 200"));
}

// Test request handler exception in normal handler
TEST(SingleHttpServer, RequestHandlerStdException) {
  ts.router().setDefault([](const HttpRequestView&) -> HttpResponse { throw std::runtime_error("Handler error"); });
  std::string resp = test::sendAndCollect(ts.port(), "GET /test HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(resp.contains("500")) << resp;
  EXPECT_FALSE(resp.contains("Handler error")) << resp;
}

// Test request handler non-std exception
TEST(SingleHttpServer, RequestHandlerNonStdException) {
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  ts.router().setDefault([](const HttpRequestView&) -> HttpResponse { throw 42; });
  std::string resp = test::sendAndCollect(ts.port(), "GET /test HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  ASSERT_TRUE(resp.contains("500")) << resp;
  EXPECT_FALSE(resp.contains("Unknown error")) << resp;
}

TEST(SingleHttpServer, StreamingHandlerExceptionBeforeBodyAnswers500) {
  ts.resetRouterAndGet().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    throw std::runtime_error("streaming failure");
  });
  test::ClientConnection clientConnection(ts.port());
  test::sendAll(clientConnection.fd(), "GET /test HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  const std::string resp = test::recvUntilClosed(clientConnection.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 500")) << resp;
  EXPECT_FALSE(resp.contains("streaming failure")) << resp;
}

TEST(SingleHttpServer, StreamingHandlerExceptionAfterBodyClosesWithoutCompletingIt) {
  ts.resetRouterAndGet().setDefault([](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    writer.writeBody(std::string(64UL * 1024UL, 'x'));
    throw std::runtime_error("streaming failure");
  });
  test::ClientConnection clientConnection(ts.port());
  // Keep-alive request: the server closes the connection to signal the truncation.
  test::sendAll(clientConnection.fd(), "GET /test HTTP/1.1\r\nhost: x\r\n\r\n");
  const std::string resp = test::recvUntilClosed(clientConnection.fd());
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp.substr(0, 256);
  EXPECT_TRUE(resp.contains("xxxx"));
  // Neither the last chunk of a complete chunked body, nor a second response.
  EXPECT_FALSE(resp.ends_with("0\r\n\r\n"));
  EXPECT_FALSE(resp.contains("HTTP/1.1 500"));
}

#if defined(AERONET_ENABLE_ZSTD) && AERONET_WANT_MALLOC_OVERRIDES
// A streamed response whose compression fails once its head was sent is incomplete: the connection closes after it,
// even on keep-alive, so that the client does not take the next response for the rest of its body. The compression
// fails at the first compressed write of the server, which allocates the zstd workspace (megabytes for the default
// level): the only allocation of the request to fail.
TEST(SingleHttpServer, StreamingCompressionFailureAfterHeadClosesConnection) {
  static constexpr std::size_t kMinZstdWorkspaceSize = 1UL << 20U;
  ts.resetConfigAndPostUpdate([](HttpServerConfig& config) { config.compression.minBytes = 16; });
  std::atomic<bool> writerFailed{false};
  ts.resetRouterAndGet().setDefault([&writerFailed](const HttpRequestView&, HttpResponseWriter& writer) {
    test::FailReallocsOfAtLeast(kMinZstdWorkspaceSize);
    const bool written = writer.writeBody(std::string(64, 'z'));
    test::ResetToSysRealloc();
    writerFailed = !written && writer.failed();
  });

  test::ClientConnection clientConnection(ts.port());
  test::sendAll(clientConnection.fd(), "GET /zstd HTTP/1.1\r\nhost: x\r\naccept-encoding: zstd\r\n\r\n");
  const std::string resp = test::recvUntilClosed(clientConnection.fd(), 2s);
  EXPECT_TRUE(writerFailed);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.contains(MakeHttp1HeaderLine(http::ContentEncoding, "zstd"))) << resp;
  // The head only: no chunk, the encoder failed before producing any.
  EXPECT_EQ(resp.find(http::DoubleCRLF) + http::DoubleCRLF.size(), resp.size()) << resp;
  EXPECT_TRUE(test::WaitForPeerClose(clientConnection.fd(), 500ms));
}
#endif

// Test body read timeout is set when configured and body not ready
TEST(SingleHttpServer, BodyReadTimeoutSetWhenNotReady) {
  ts.resetConfigAndPostUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxBodyBytes(256UL << 20U).withBodyReadTimeout(1s);  // NOLINT(misc-include-cleaner)
  });
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  // Send headers indicating body but don't send body yet
  constexpr std::string_view req = "POST /test HTTP/1.1\r\nhost: x\r\ncontent-length: 10\r\n\r\n";
  test::sendAll(fd, req);
  std::this_thread::sleep_for(50ms);  // NOLINT(misc-include-cleaner)
  // Now send body
  test::sendAll(fd, "1234567890");
  std::string resp = test::recvWithTimeout(fd, 1000ms, 187);  // NOLINT(misc-include-cleaner)
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Test body read timeout cleared when body is ready
TEST(SingleHttpServer, BodyReadTimeoutClearedWhenReady) {
  ts.resetConfigAndPostUpdate(
      [](HttpServerConfig& cfg) { cfg.withMaxBodyBytes(256UL << 20U).withBodyReadTimeout(1s); });
  ts.resetRouterAndGet().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  // Send complete request with body
  constexpr std::string_view req =
      "POST /test HTTP/1.1\r\nhost: x\r\ncontent-length: 5\r\nconnection: close\r\n\r\nHELLO";
  test::sendAll(fd, req);
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("HELLO")) << resp;
}

// A body awaited while bodyReadTimeout was enabled stops being awaited once received, even if the timeout was disabled
// meanwhile: enabling it again does not time out the idle keep-alive connection.
TEST(SingleHttpServer, BodyReadTimeoutDisabledWhileBodyIsReceived) {
  test::TestServer server(HttpServerConfig{}.withBodyReadTimeout(1s).withPollInterval(5ms));
  server.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  test::ClientConnection clientConnection(server.port());
  const NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "POST /test HTTP/1.1\r\nhost: x\r\ncontent-length: 10\r\n\r\n12345");
  std::this_thread::sleep_for(50ms);  // the head is read, the body awaited
  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withBodyReadTimeout(std::chrono::milliseconds::max()); });

  test::sendAll(fd, "67890");
  std::string resp = test::recvWithTimeout(fd, 1000ms);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  EXPECT_TRUE(resp.ends_with("1234567890")) << resp;

  server.postConfigUpdate([](HttpServerConfig& cfg) { cfg.withBodyReadTimeout(50ms); });
  std::this_thread::sleep_for(150ms);

  test::sendAll(fd, test::SimpleGetRequest("/next", "keep-alive"));
  resp = test::recvWithTimeout(fd, 1000ms);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

TEST(SingleHttpServer, KeepAliveTimeoutNotTiedToPollInterval) {
  const auto oldPollInterval = ts.server.config().pollInterval;

  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withKeepAliveMode(true);
    cfg.withKeepAliveTimeout(5ms);  // NOLINT(misc-include-cleaner)
    cfg.withPollInterval(std::chrono::milliseconds{100});
  });

  test::ClientConnection cnx(ts.port());

  // The server should proactively close the idle keep-alive connection quickly.
  EXPECT_TRUE(test::WaitForPeerClose(cnx.fd(), 500ms));  // NOLINT(misc-include-cleaner)

  ts.postConfigUpdate([oldPollInterval](HttpServerConfig& cfg) { cfg.withPollInterval(oldPollInterval); });
}

// Test request decompression when Content-Encoding is identity (no decompression needed)
TEST(SingleHttpServer, RequestBodyIdentityEncodingNoDecompression) {
  ts.router().setDefault([](const HttpRequestView& req) { return HttpResponse(req.body()); });
  std::string resp = test::sendAndCollect(
      ts.port(),
      "POST /test HTTP/1.1\r\nhost: x\r\ncontent-encoding: identity\r\ncontent-length: 4\r\nconnection: "
      "close\r\n\r\ntest");
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("test")) << resp;
}

// Test request decompression disabled (passthrough mode)
TEST(SingleHttpServer, RequestBodyDecompressionDisabledPassthrough) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxBodyBytes(256UL << 20U);
    cfg.decompression.enable = false;
  });
  ts.router().setDefault([](const HttpRequestView& req) {
    // Body will still be compressed since decompression is disabled
    return req.makeResponse(req.headerValueOrEmpty(http::ContentEncoding));
  });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  // Send with gzip encoding header
  std::string req =
      "POST /test HTTP/1.1\r\nhost: x\r\ncontent-encoding: gzip\r\ncontent-length: 5\r\nconnection: close\r\n\r\nDUMMY";
  test::sendAll(fd, req);
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
  ASSERT_TRUE(resp.contains("gzip")) << resp;
}

// Test unknown exception in router update without completion ptr
TEST(SingleHttpServer, RouterUpdateUnknownExceptionNoCompletion) {
  // Exception that doesn't inherit from std::exception
  ts.postRouterUpdate([](Router&) {
    // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
    throw 999;  // Triggers catch(...) path
  });

  // Server should still be functional
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

#ifdef AERONET_ENABLE_OPENSSL
// Test TLS config modification attempt at runtime (should be ignored)
TEST(SingleHttpServer, TLSConfigModificationIgnored) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    // Attempt to modify immutable TLS config - should be logged and ignored
    cfg.tls.withCertFile("/some/path");
  });

  // Server should still work
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}
#endif

// Test telemetry config modification attempt at runtime (should be ignored)
TEST(SingleHttpServer, TelemetryConfigModificationIgnored) {
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    // Attempt to modify immutable telemetry config - should be logged and ignored
    cfg.telemetry.otelEnabled = !cfg.telemetry.otelEnabled;
  });

  // Server should still work
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });
  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Test decompression enabled with large body
TEST(SingleHttpServer, DecompressionConfigurable) {
  // Update decompression limit
  ts.postConfigUpdate([](HttpServerConfig& cfg) {
    cfg.withMaxBodyBytes(256UL << 20U);
    cfg.decompression.maxDecompressedBytes = 1024;
  });

  ts.router().setDefault([](const HttpRequestView& req) {
    std::string body(req.body().begin(), req.body().end());
    return HttpResponse("size:" + std::to_string(body.size()));
  });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, "POST / HTTP/1.1\r\nhost: x\r\nconnection: close\r\ncontent-length: 10\r\n\r\n0123456789");
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200")) << resp;
}

// Test HEAD method doesn't send body
TEST(SingleHttpServer, HeadMethodNoBody) {
  ts.router().setDefault([](const HttpRequestView&) {
    HttpResponse resp("This is the body content");
    resp.headerAddLine("x-custom", "value");
    return resp;
  });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, "HEAD / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  std::string resp = test::recvUntilClosed(fd);
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200"));
  ASSERT_TRUE(resp.contains("x-custom"));
  // Body should not be present for HEAD
  ASSERT_FALSE(resp.contains("This is the body content"));
}

// Test OPTIONS method
TEST(SingleHttpServer, OptionsMethod) {
  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, "OPTIONS / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  std::string resp = test::recvUntilClosed(fd);
  // Should handle OPTIONS (typically returns 200 or 204)
  ASSERT_TRUE(resp.starts_with("HTTP/1.1 200") || resp.starts_with("HTTP/1.1 204")) << resp;
}

// Test exception in request middleware
TEST(SingleHttpServer, MiddlewareExceptionHandling) {
  ts.router().addRequestMiddleware([](HttpRequestView&) -> MiddlewareResult {
    // Test just that adding a middleware that throws doesn't crash
    throw std::runtime_error("middleware failure");
  });

  ts.router().addRequestMiddleware([](HttpRequestView&) -> MiddlewareResult {
    // Test just that adding a middleware that throws doesn't crash
    // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
    throw 42;
  });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("should not reach"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  std::string resp = test::recvUntilClosed(fd);

  // Response should handle the error gracefully
  ASSERT_FALSE(resp.empty());

  ts.router() = Router();  // Clear middlewares for other tests
}

TEST(SingleHttpServer, RequestMiddlewareStdExceptionInGlobalMiddleware) {
  ts.resetRouterAndGet().addRequestMiddleware(
      [](const HttpRequestView&) -> MiddlewareResult { throw std::runtime_error("request middleware error"); });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  auto resp = test::recvUntilClosed(fd);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 500"));
}

TEST(SingleHttpServer, RequestMiddlewareCustomExceptionInGlobalMiddleware) {
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  ts.resetRouterAndGet().addRequestMiddleware([](const HttpRequestView&) -> MiddlewareResult { throw 42; });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  auto resp = test::recvUntilClosed(fd);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 500"));
}

TEST(SingleHttpServer, ResponseMiddlewareStdExceptionInGlobalMiddleware) {
  ts.resetRouterAndGet().addResponseMiddleware(
      [](const HttpRequestView&, HttpResponse&) { throw std::runtime_error("response middleware error"); });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  ts.router().setPath(http::Method::GET, "/test",
                      [](const HttpRequestView&, HttpResponseWriter& writer) { writer.writeBody("test"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  EXPECT_FALSE(test::recvUntilClosed(fd).empty());
}

TEST(SingleHttpServer, ResponseMiddlewareCustomExceptionInGlobalMiddleware) {
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  ts.resetRouterAndGet().addResponseMiddleware([](const HttpRequestView&, HttpResponse&) { throw 42; });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  ts.router().setPath(http::Method::GET, "/test",
                      [](const HttpRequestView&, HttpResponseWriter& writer) { writer.writeBody("test"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  EXPECT_FALSE(test::recvUntilClosed(fd).empty());
}

TEST(SingleHttpServer, RequestMiddlewareStdExceptionInPathMiddleware) {
  auto entry = ts.resetRouterAndGet().setPath(
      http::Method::GET, "/test", [](const HttpRequestView&, HttpResponseWriter& writer) { writer.writeBody("test"); });
  entry.before(
      [](const HttpRequestView&) -> MiddlewareResult { throw std::runtime_error("request middleware error"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "GET /test HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  auto resp = test::recvUntilClosed(fd);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 500"));
}

TEST(SingleHttpServer, RequestMiddlewareCustomExceptionInPathMiddleware) {
  auto entry = ts.resetRouterAndGet().setPath(
      http::Method::GET, "/test", [](const HttpRequestView&, HttpResponseWriter& writer) { writer.writeBody("test"); });
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  entry.before([](const HttpRequestView&) -> MiddlewareResult { throw 42; });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "GET /test HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  auto resp = test::recvUntilClosed(fd);
  EXPECT_TRUE(resp.starts_with("HTTP/1.1 500"));
}

TEST(SingleHttpServer, ResponseMiddlewareStdExceptionInPathMiddleware) {
  auto entry = ts.resetRouterAndGet().setPath(
      http::Method::GET, "/test", [](const HttpRequestView&, HttpResponseWriter& writer) { writer.writeBody("test"); });

  entry.after([](const HttpRequestView&, HttpResponse&) { throw std::runtime_error("response middleware error"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "GET /test HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  EXPECT_FALSE(test::recvUntilClosed(fd).empty());
}

TEST(SingleHttpServer, ResponseMiddlewareCustomExceptionInPathMiddleware) {
  auto entry = ts.resetRouterAndGet().setPath(http::Method::GET, "/test",
                                              [](const HttpRequestView&) { return HttpResponse("OK"); });
  // NOLINTNEXTLINE(bugprone-std-exception-baseclass)
  entry.after([](const HttpRequestView&, HttpResponse&) { throw 42; });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "GET /test HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  EXPECT_FALSE(test::recvUntilClosed(fd).empty());
}

// Test multiple response middleware
TEST(SingleHttpServer, MultipleResponseMiddleware) {
  ts.resetRouterAndGet().addResponseMiddleware(
      [](const HttpRequestView&, HttpResponse& resp) { resp.headerAddLine("x-middleware-1", "first"); });

  ts.router().addResponseMiddleware(
      [](const HttpRequestView&, HttpResponse& resp) { resp.headerAddLine("x-middleware-2", "second"); });

  ts.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();
  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");
  std::string resp = test::recvUntilClosed(fd);

  ASSERT_TRUE(resp.contains("\r\nx-middleware-1"));
  ASSERT_TRUE(resp.contains("\r\nx-middleware-2"));

  ts.router() = Router();  // Clear middlewares for other tests
}

#ifdef AERONET_LINUX
// Test epoll_ctl MOD failure handling - simulates EBADF (benign) error
// This test verifies that when epoll_ctl MOD operations fail, the server handles
// them gracefully. While the normal HTTP request/response flow may not always trigger
// MOD operations, this test infrastructure can be used for more complex scenarios
// This test exercises the RecordModFailure code path in single-http-server.cpp.
// RecordModFailure is called when epoll_ctl MOD fails during write interest management.
TEST(SingleHttpServer, EpollCtlModBenignFailure) {
  test::EventLoopHookGuard guard;
  test::FailAllEpollCtlMod(EBADF);

  ts.router().setDefault(
      [](const HttpRequestView& req) { return req.makeResponse(std::string(24UL * 1024 * 1024, 'Y')); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  // Send the request with Connection: close for clean termination
  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");

  auto data = test::recvUntilClosed(fd);

  // Should have received data
  EXPECT_GT(data.size(), 0UL);
}

// Test epoll_ctl MOD failure with EACCES (serious) error
TEST(SingleHttpServer, EpollCtlModEaccesFailure) {
  test::EventLoopHookGuard guard;
  test::FailAllEpollCtlMod(EACCES);

  ts.router().setDefault(
      [](const HttpRequestView& req) { return req.makeResponse(std::string(24UL * 1024 * 1024, 'Y')); });

  test::ClientConnection clientConnection(ts.port());
  NativeHandle fd = clientConnection.fd();

  test::sendAll(fd, "GET / HTTP/1.1\r\nhost: x\r\nconnection: close\r\n\r\n");

  auto data = test::recvUntilClosed(fd);

  EXPECT_GT(data.size(), 0UL);
}

TEST(SingleHttpServer, EpollPollFailure) {
  SingleHttpServer server(TestServerConfig());

  test::EventLoopHookGuard guard;
  // The shared background server must not race this test for the process-wide epoll hooks.
  test::g_epoll_wait_thread.store(std::this_thread::get_id(), std::memory_order_release);
  test::SetEpollWaitActions({
      test::WaitError(error::kInterrupted),
      test::WaitError(EACCES),
      test::WaitError(EACCES),
      test::WaitError(error::kInterrupted),
      test::WaitError(EBADF),
      test::WaitError(EBADF),
  });

  // A fatal poll error must stop the event loop and make the synchronous run return.
  server.run();
  EXPECT_FALSE(server.isRunning());
}

// The stop wakeup closes the listener in the middle of a batch that polled it too: a slow batch, restarting the idle
// windows of its connections at its end, must not take the listener's event for the one of a connection (its fd, past
// every connection slot here, was read out of bounds).
TEST(SingleHttpServer, StopWakeupClosingListenerInSlowBatch) {
  // Free fds below the listener: the connections take them, the listener's fd stays past their slots.
  static constexpr std::size_t kNbPlaceholders = 8;
  std::vector<BaseFd> placeholders;
  placeholders.reserve(kNbPlaceholders);
  for (std::size_t idx = 0; idx < kNbPlaceholders; ++idx) {
    placeholders.emplace_back(::dup(STDERR_FILENO));
  }
  // Batches of 640 / 64 = 10 ms or more restart the idle windows. The maintenance timer ticks every 500 ms.
  SingleHttpServer server(TestServerConfig().withKeepAliveTimeout(640ms));
  auto nbHandled = std::make_shared<std::atomic<int>>(0);
  server.router().setDefault([nbHandled](const HttpRequestView&) {
    nbHandled->fetch_add(1);
    std::this_thread::sleep_for(50ms);
    return HttpResponse("OK");
  });
  // run() on a thread of its own: stop() then has no stop token ending the loop before its wakeup is served.
  std::jthread loop([&server] { server.run(); });
  ASSERT_TRUE(test::WaitForServer(server));
  placeholders.clear();

  static constexpr std::string_view kRequest = "GET / HTTP/1.1\r\nhost: x\r\n\r\n";
  test::ClientConnection clientA(server.port());
  std::this_thread::sleep_for(20ms);  // accepted: its request is then served in a batch of its own
  test::sendAll(clientA.fd(), kRequest);
  for (const auto deadline = std::chrono::steady_clock::now() + 5s;
       nbHandled->load() == 0 && std::chrono::steady_clock::now() < deadline;) {
    std::this_thread::sleep_for(1ms);
  }
  // While the handler of A blocks the loop, B connects with its request (served at its accept), then stop() wakes the
  // loop: the next batch is [listener, wakeup], slow enough to restart the idle windows after the listener closed.
  test::ClientConnection clientB(server.port());
  test::sendAll(clientB.fd(), kRequest);
  server.stop();
  loop.join();
  EXPECT_FALSE(server.isRunning());
  EXPECT_GE(nbHandled->load(), 1);
}

namespace {
// The event loop of the shared server would otherwise take the actions injected for 'server'. Reset by
// EventLoopHookGuard.
void PlayEpollWaitActionsOnlyOn(test::TestServer& server) {
  server.postConfigUpdate([](HttpServerConfig&) {
    test::g_epoll_wait_thread.store(std::this_thread::get_id(), std::memory_order_release);
  });
}
}  // namespace

TEST(SingleHttpServer, EpollRdhupWithoutInTriggersClose) {
  test::EventLoopHookGuard hookGuard;

  // Keep router simple; no request is sent.
  test::TestServer localTs(TestServerConfig(), RouterConfig(), std::chrono::milliseconds{5});
  localTs.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  test::ClientConnection clientConnection(localTs.port());
  const int clientFd = clientConnection.fd();
  ASSERT_GE(clientFd, 0);

  const int serverFd = FindServerSideFdForClientOrThrow(clientFd, 1s);

  // Make the RDHUP event consistent: half-close client write end so server read observes EOF.
  ASSERT_TRUE(ShutdownWrite(clientFd));

  // Inject EPOLLRDHUP WITHOUT EPOLLIN. The server should still drive the read path and close.
  PlayEpollWaitActionsOnlyOn(localTs);
  test::PushEpollWaitAction(test::WaitReturn(1, {test::MakeEvent(serverFd, EPOLLRDHUP)}));

  ASSERT_TRUE(WaitForPeerClosedNonBlocking(clientFd, 1s));
}

TEST(SingleHttpServer, EpollHupWithoutInTriggersClose) {
  test::EventLoopHookGuard hookGuard;
  test::TestServer localTs(TestServerConfig(), RouterConfig(), std::chrono::milliseconds{5});
  localTs.router().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  test::ClientConnection clientConnection(localTs.port());
  const int clientFd = clientConnection.fd();
  ASSERT_GE(clientFd, 0);

  const int serverFd = FindServerSideFdForClientOrThrow(clientFd, 1s);

  ASSERT_TRUE(ShutdownWrite(clientFd));

  // Inject EPOLLHUP WITHOUT EPOLLIN.
  PlayEpollWaitActionsOnlyOn(localTs);
  test::PushEpollWaitAction(test::WaitReturn(1, {test::MakeEvent(serverFd, EPOLLHUP)}));

  ASSERT_TRUE(WaitForPeerClosedNonBlocking(clientFd, 1s));
}

TEST(SingleHttpServer, EpollErrWithoutInTriggersCloseOnReadError) {
  test::EventLoopHookGuard hookGuard;
  test::TestServer localTs(TestServerConfig(), RouterConfig(), std::chrono::milliseconds{5});
  localTs.resetRouterAndGet().setDefault([](const HttpRequestView&) { return HttpResponse("OK"); });

  test::ClientConnection clientConnection(localTs.port());
  const int clientFd = clientConnection.fd();
  ASSERT_GE(clientFd, 0);

  const int serverFd = FindServerSideFdForClientOrThrow(clientFd, 1s);

  // Force the next server-side read to fail fatally, then inject EPOLLERR WITHOUT EPOLLIN.
  test::SetReadActions(serverFd, {{-1, error::kConnectionReset}});
  PlayEpollWaitActionsOnlyOn(localTs);
  test::PushEpollWaitAction(test::WaitReturn(1, {test::MakeEvent(serverFd, EPOLLERR)}));

  ASSERT_TRUE(WaitForPeerClosedNonBlocking(clientFd, 1s));
  test::ResetIoActions();
}

// =============================================================================
// Http1WriterTransport coverage tests
// =============================================================================

// Test enqueue when connection has a transport error during streaming write.
// This exercises the enqueue() returning false path when isAnyCloseRequested()
// is true (http1-writer-transport.hpp lines 156-157).
// After a write error marks the connection for drain+close, subsequent writeBody calls
// should return false.
TEST(Http1WriterTransport, WriteBodyReturnsFalseAfterTransportError) {
  test::QueueResetGuard<decltype(test::g_write_actions)> guardWrite(test::g_write_actions);
  test::QueueResetGuard<decltype(test::g_writev_actions)> guardWritev(test::g_writev_actions);
  test::QueueResetGuard<decltype(test::g_on_accept_install_actions)> guardOnAccept(test::g_on_accept_install_actions);

  // Written by the server thread: the close of the connection, seen by the client, does not synchronize with it.
  std::atomic<bool> secondWriteOk{true};

  test::TestServer localTs(TestServerConfig());
  localTs.router().setDefault([&secondWriteOk](const HttpRequestView&, HttpResponseWriter& writer) {
    writer.status(http::StatusCodeOK);
    (void)writer.writeBody("first-chunk");
    // After the first write triggers a transport error, writeBody should return false
    secondWriteOk = writer.writeBody("second-chunk");
    writer.end();
  });

  // Inject write failure after the first writev (headers + first chunk)
  test::g_on_accept_install_actions.push(test::AcceptInstallActions{
      .writeActions = {{-1, error::kBrokenPipe}},
      .writevActions = {{-1, error::kBrokenPipe}},
      .sendfileActions = {},
  });

  test::ClientConnection client(localTs.port());
  NativeHandle fd = client.fd();
  test::sendAll(fd, test::SimpleGetRequest("/writer-error", http::keepalive));

  (void)test::recvWithTimeout(fd, 1000ms);
  EXPECT_TRUE(test::WaitForPeerClose(fd, 2000ms));

  // First write attempt includes headers which triggers the write error
  // Second write should see the connection marked for close
  EXPECT_FALSE(secondWriteOk);
}
#endif  // AERONET_LINUX

// ============================
// keepAliveTimeout of the output waiting for its client
// ============================

// These tests observe the server through the flow control of loopback sockets with small buffers, as Linux applies it:
// a client that does not read blocks the output of the server, a client reading slowly lets it progress at its pace.
// Other kernels do otherwise, the server code covered being the same: on the macOS CI runners, a client reading 8 KiB
// every 20 ms (a receive buffer below the 16 KiB loopback MSS) received 850 KB in about 10 s before its connection
// ended, and on Windows, clients that read nothing for 2 s still received a whole 4 MiB response.
#ifdef AERONET_LINUX

namespace {

constexpr std::chrono::milliseconds kStallKeepAliveTimeout{200};

// Receive buffer sizes: the minimal one (raised to the kernel minimum), set before connecting, keeps the advertised
// window small, so that the server output stalls. The large one lets a client then receive the rest quickly.
constexpr int kMinimalReceiveBufferSize = 1;
constexpr int kLargeReceiveBufferSize = 65536;

// A server whose responses quickly fill the socket of a client that does not read them.
HttpServerConfig StalledReaderConfig(bool keepAlive) {
  HttpServerConfig cfg;
  cfg.withZerocopyMode(ZerocopyMode::Disabled)
      .withKeepAliveMode(keepAlive)
      .withKeepAliveTimeout(kStallKeepAliveTimeout)
      .withSocketSendBufferBytes(4096);
  return cfg;
}

// Answers /buffered with 'body' (kept alive by the caller), and /file with the file at 'filePath'.
void AddBufferedAndFileRoutes(test::TestServer& server, const std::string& body, std::string filePath) {
  auto router = server.router();
  router.setPath(http::Method::GET, "/buffered",
                 [&body](const HttpRequestView& req) { return req.makeResponse(body); });
  router.setPath(http::Method::GET, "/file", [path = std::move(filePath)](const HttpRequestView&) {
    return HttpResponse(http::StatusCodeOK).file(File(path));
  });
}

}  // namespace

// keepAliveTimeout also bounds the time a response waits for a client that stopped reading it, whether the response is
// buffered or a file, and whether keep-alive is enabled or not: after keepAliveTimeout without any write progress, the
// connection is closed and the rest of the response dropped. Otherwise a client that never reads would hold its
// connection, with the output of its response and its open file, forever.
TEST(HttpKeepAlive, StalledReaderIsClosedAfterKeepAliveTimeout) {
  const std::string body(4UL << 20U, 'f');
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, body);
  test::TestServer keepAliveServer(StalledReaderConfig(true));
  test::TestServer closeServer(StalledReaderConfig(false));

  struct StalledClient {
    std::string name;
    test::ClientConnection cnx;
  };
  std::vector<StalledClient> clients;
  for (test::TestServer* pServer : {&keepAliveServer, &closeServer}) {
    AddBufferedAndFileRoutes(*pServer, body, file.filePath().string());
    for (const std::string_view target : {"/buffered", "/file"}) {
      clients.emplace_back(Format("keep-alive {}, {}", pServer == &keepAliveServer, target),
                           test::ClientConnection(pServer->port(), 500ms, kMinimalReceiveBufferSize));
      test::sendAll(clients.back().cnx.fd(), Format("GET {} HTTP/1.1\r\nHost: x\r\n\r\n", target));
    }
  }

  for (StalledClient& client : clients) {
    SCOPED_TRACE(client.name);
    // Reading nothing meanwhile: the server closes the connection once keepAliveTimeout elapsed, long before the bound.
    EXPECT_TRUE(test::WaitForPeerToLeaveEstablished(client.cnx.fd(), 10 * kStallKeepAliveTimeout));
    test::SetReceiveBufferSize(client.cnx.fd(), kLargeReceiveBufferSize);
    // Closed during the stall: the rest of the response was dropped. Kept open: the whole response comes once the
    // client reads again.
    const test::ReceivedUntilEnd received = test::RecvUntilEnd(client.cnx.fd(), 1s);
    EXPECT_LT(received.data.size(), body.size())
        << "connection kept through 10 keepAliveTimeouts without reading: the whole response came afterwards";
    EXPECT_NE(received.end, test::ReceivedUntilEnd::End::TimedOut);
  }
}

namespace {

// A client reading the response to 'target' by 'readSize' bytes, pausing for 'pause' after each read.
struct SlowReader {
  SlowReader(std::string name, std::string_view target, std::size_t readSize, std::chrono::milliseconds pause,
             uint16_t port)
      : name(std::move(name)), target(target), readSize(readSize), pause(pause), port(port) {}

  void run() {
    test::ClientConnection cnx(port, 500ms, static_cast<int>(readSize));
    test::sendAll(cnx.fd(), Format("GET {} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", target));
    test::setRecvTimeout(cnx.fd(), 2s);
    while (test::RecvAppend(cnx.fd(), received, readSize) > 0) {
      const auto pauseStart = std::chrono::steady_clock::now();
      std::this_thread::sleep_for(pause);
      maxPause = std::max(maxPause, std::chrono::steady_clock::now() - pauseStart);
    }
  }

  std::string name;
  std::string_view target;
  std::size_t readSize;
  std::chrono::milliseconds pause;
  uint16_t port;
  std::string received;
  // The longest pause actually made: a loaded runner may not schedule the client thread for a while.
  std::chrono::steady_clock::duration maxPause{};
};

}  // namespace

// keepAliveTimeout bounds the idleness of a connection, not the duration of a response: a client reading a large
// response slowly but steadily is never closed, however long the response takes. Such a client produces few writable
// events (Linux reports one once a third of the send buffer drained, and the maintenance retry of the writes, refilling
// the socket in between, prevents even those): the writes themselves count as activity. The second server polls once
// per keepAliveTimeout, and its clients drain much less than a third of its send buffer per tick (no writable event):
// the deadline then expires at about every tick before the maintenance retry of that tick writes again.
TEST(HttpKeepAlive, SteadySlowReaderIsNotClosedAsIdle) {
  const std::string body(1UL << 20U, 'r');
  const std::string slowTickBody(192UL << 10U, 's');
  test::ScopedTempDir tmpDir;
  const test::ScopedTempFile file(tmpDir, body);
  const test::ScopedTempFile slowTickFile(tmpDir, slowTickBody);

  test::RunStallTolerant([&](std::chrono::milliseconds keepAliveTimeout) -> test::StallOutcome {
    HttpServerConfig cfg;
    cfg.withZerocopyMode(ZerocopyMode::Disabled).withKeepAliveTimeout(keepAliveTimeout);
    test::TestServer server(HttpServerConfig(cfg).withSocketSendBufferBytes(512U << 10U));
    test::TestServer slowTickServer(HttpServerConfig(cfg).withSocketSendBufferBytes(32U << 10U), RouterConfig(),
                                    keepAliveTimeout);
    AddBufferedAndFileRoutes(server, body, file.filePath().string());
    AddBufferedAndFileRoutes(slowTickServer, slowTickBody, slowTickFile.filePath().string());

    std::vector<SlowReader> readers;
    for (const std::string_view target : {"/buffered", "/file"}) {
      // About 400 KB/s: ~2.5 s for the whole response.
      readers.emplace_back(Format("{}, polling every ms", target), target, 8UL << 10U, 20ms, server.port());
      // 10 KiB per tick: ~2 s for the whole response at the first attempt.
      readers.emplace_back(Format("{}, polling once per keepAliveTimeout", target), target, 2UL << 10U,
                           keepAliveTimeout / 5, slowTickServer.port());
    }
    {
      std::vector<std::jthread> threads;
      threads.reserve(readers.size());
      for (SlowReader& reader : readers) {
        threads.emplace_back([&reader] { reader.run(); });
      }
    }

    test::StallOutcome outcome{true, false, {}};
    for (const SlowReader& reader : readers) {
      const std::string& expected = reader.port == server.port() ? body : slowTickBody;
      if (!reader.received.ends_with(expected)) {
        outcome.ok = false;
        // Paused for about keepAliveTimeout: the server may legitimately have closed the connection.
        outcome.stalled = outcome.stalled || reader.maxPause > keepAliveTimeout * 4 / 5;
        outcome.detail += Format(
            "{}: received {} bytes (longest pause {} ms, timeout {} ms)\n", reader.name, reader.received.size(),
            std::chrono::duration_cast<std::chrono::milliseconds>(reader.maxPause).count(), keepAliveTimeout.count());
      }
    }
    return outcome;
  });
}

#endif  // AERONET_LINUX
