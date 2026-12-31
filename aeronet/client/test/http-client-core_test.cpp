#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef AERONET_POSIX
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers) POSIX API: sigaction, pthread_kill
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#elifdef AERONET_WINDOWS
#include <process.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "aeronet/char-hexadecimal-converter.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/client-connection.hpp"
#include "aeronet/client-protocol.hpp"
#include "aeronet/clock-test-support.hpp"
#include "aeronet/close-native-handle.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/cookie-jar.hpp"
#include "aeronet/direct-compression-mode.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client-exception.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/reset-before-each-test.hpp"
#include "aeronet/response-body-sink.hpp"
#include "aeronet/retry-config.hpp"
#include "aeronet/router.hpp"
#include "aeronet/sigpipe-test-helpers.hpp"
#include "aeronet/socket-ops.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/test_server_fixture.hpp"
#include "aeronet/test_util.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/toupperlower.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "aeronet/unix-dogstatsd-sink.hpp"
#include "aeronet/vector.hpp"
#include "collecting-body-sink.hpp"
#include "first-read-recording-transport.hpp"
#include "http-client-test-access.hpp"
#include "raw-test-server.hpp"

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/upgraded-connection.hpp"
#include "aeronet/websocket-endpoint.hpp"
#endif

#ifdef AERONET_ENABLE_OPENSSL
#include <fstream>

#include "aeronet/test-tls-helper.hpp"
#include "aeronet/tls-config.hpp"
#endif

namespace aeronet {

using test::RawServer;
using test::StopAcceptThread;
using test::WaitReadable;

class HttpRequestTest {
 public:
  // The bytes of the request: its origin key, its head and its inline body, if any.
  static std::string_view Data(const HttpRequest& req) { return req._data; }
};

namespace {

constexpr std::string_view kScriptedResponse = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\nconnection: close\r\n\r\nok";

// Response of a server rejecting a request before its end, keeping the connection open (no 'Connection: close').
constexpr std::string_view kScriptedEarlyRejection = "HTTP/1.1 413 Content Too Large\r\ncontent-length: 0\r\n\r\n";

// Serve `response` from `offset` (advanced by the read), then the closing of the connection.
TransportResult ServeScriptedResponse(std::string_view response, std::size_t& offset, char* buf, std::size_t len) {
  if (offset == response.size()) {
    return {0, TransportHint::None};
  }
  const std::size_t size = std::min(len, response.size() - offset);
  std::char_traits<char>::copy(buf, response.data() + offset, size);
  offset += size;
  return {size, TransportHint::None};
}

class ScriptedHttp11Transport final : public TransportBackend<ScriptedHttp11Transport> {
 public:
  enum class WriteMode : uint8_t { SplitAfterHead, Error, ReadReady, WriteReady, ReadWriteReady };

  explicit ScriptedHttp11Transport(WriteMode writeMode) : _writeMode(writeMode) {}

  TransportResult read(char* buf, std::size_t len) {
    if (_writeMode == WriteMode::ReadWriteReady) {
      return {0, TransportHint::WriteReady};
    }
    return ServeScriptedResponse(kScriptedResponse, _responseOffset, buf, len);
  }

  TransportResult write(std::string_view data) {
    _written.append(data);
    _pLastSingleWrite = data.data();
    ++_singleWriteCalls;
    return {data.size(), TransportHint::None};
  }

  TransportResult write(std::string_view head, [[maybe_unused]] std::string_view body) {
    switch (_writeMode) {
      case WriteMode::SplitAfterHead:
        _written.append(head);
        return {head.size(), TransportHint::None};
      case WriteMode::Error:
        return {0, TransportHint::Error};
      case WriteMode::ReadReady:
        return {0, TransportHint::ReadReady};
      case WriteMode::WriteReady:
        return {0, TransportHint::WriteReady};
      case WriteMode::ReadWriteReady:
        _written.append(head);
        _written.append(body);
        return {head.size() + body.size(), TransportHint::None};
      default:
        throw std::logic_error("Unexpected WriteMode");
    }
  }

  // The scripted response is held in memory, like bytes decrypted by TLS: no readiness of the socket signals it.
  [[nodiscard]] bool hasPendingReadData() const noexcept { return _responseOffset < kScriptedResponse.size(); }

  [[nodiscard]] std::string_view written() const noexcept { return _written; }
  [[nodiscard]] std::size_t singleWriteCalls() const noexcept { return _singleWriteCalls; }
  // The bytes given to the last write of a single buffer, nullptr without any.
  [[nodiscard]] const char* lastSingleWriteData() const noexcept { return _pLastSingleWrite; }

 private:
  WriteMode _writeMode;
  std::string _written;
  std::size_t _responseOffset{0};
  std::size_t _singleWriteCalls{0};
  const char* _pLastSingleWrite{nullptr};
};

// Reflects a handful of request headers back so a test can observe exactly what the request builder put
// on the wire (which framing headers it injected, and which user-supplied ones suppressed the injection).
HttpResponse ReflectRequestHeaders(const HttpRequestView& req) {
  auto resp = req.makeResponse(http::StatusCodeOK, "reflect", "text/plain");
  resp.header("echo-host", req.headerValueOrEmpty("host"));
  resp.header("echo-ua-present", req.hasHeader("user-agent") ? "yes" : "no");
  return resp;
}

const std::string& LargeIdentityResponseBody() {
  static const std::string body = test::MakePatternedPayload((1UL << 20U) + 123U);
  return body;
}

test::TestServer CreateTestServer() {
  // Generous server keep-alive idle timeout: a short one reaps a freshly-accepted connection whose client
  // is descheduled (heavy parallel-test load) between the TCP handshake and sending its request, which
  // surfaces as a rare terminal failure of the in-flight request. See the compression e2e test for detail.

  HttpServerConfig serverConfig;

  serverConfig.withPort(0)
      .withKeepAliveTimeout(std::chrono::seconds{5})
      .withPollInterval(std::chrono::milliseconds{20});

  test::TestServer testServer(std::move(serverConfig));

  auto routerProxy = testServer.router();
  routerProxy.setPath(http::Method::GET | http::Method::POST, "/reflect", ReflectRequestHeaders);
  routerProxy.setPath(http::Method::GET, "/hello", [](const HttpRequestView& req) {
    return req.makeResponse(http::StatusCodeOK, "world", "text/plain");
  });
  // Late enough that a read right after the request surely finds nothing.
  routerProxy.setPath(http::Method::GET, "/delayed-hello", [](const HttpRequestView& req) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    return req.makeResponse(http::StatusCodeOK, "world", "text/plain");
  });
  routerProxy.setPath(http::Method::GET, "/headers", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeOK);
    // Add many headers
    for (int i = 0; i < 100; ++i) {
      std::string headerName = "x-custom-" + std::to_string(i);
      resp.headerAddLine(LowerAsciiKey{headerName}, "value");
    }
    return resp;
  });
  routerProxy.setPath(http::Method::GET, "/large-identity", [](const HttpRequestView& req) {
    return req.makeResponse(http::StatusCodeOK, LargeIdentityResponseBody(), "application/octet-stream");
  });
  routerProxy.setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) {
    return req.makeResponse(http::StatusCodeOK, req.body(), "application/test");
  });
  routerProxy.setPath(http::Method::GET, "/redirect", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location("/hello");
    return resp;
  });
  routerProxy.setPath(http::Method::GET, "/loop", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location("/loop");
    return resp;
  });
  // 303 See Other forces a redirect rewrite to GET with the request body dropped.
  routerProxy.setPath(http::Method::POST, "/see-other", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeSeeOther);
    resp.location("/hello");
    return resp;
  });
  // 302 Found from a POST -> rewrite to GET (method rewriting for 301/302 non-GET/HEAD).
  routerProxy.setPath(http::Method::POST, "/found", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location("/hello");
    return resp;
  });
  // A redirect of every method to /method-echo, with the status of the 'status' query parameter.
  static constexpr http::MethodBmp kRedirectedMethods = http::Method::GET | http::Method::HEAD | http::Method::POST |
                                                        http::Method::PUT | http::Method::PATCH | http::Method::DELETE;
  routerProxy.setPath(kRedirectedMethods, "/method-redirect", [](const HttpRequestView& req) {
    auto resp =
        req.makeResponse(static_cast<http::StatusCode>(std::stoi(std::string(req.queryParamValueOrEmpty("status")))));
    resp.location("/method-echo");
    return resp;
  });
  // The method of the request in x-method, its body as the body.
  routerProxy.setPath(kRedirectedMethods, "/method-echo", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeOK, req.body(), "text/plain");
    resp.headerAddLine("x-method", http::MethodToStr(req.method()));
    return resp;
  });
  // A 3xx with no Location header: the client gives up redirecting and returns the 3xx as-is.
  routerProxy.setPath(http::Method::GET, "/redirect-no-location",
                      [](const HttpRequestView& req) { return req.makeResponse(http::StatusCodeFound); });
  // A 3xx whose Location cannot be resolved (unsupported scheme): returned as-is.
  routerProxy.setPath(http::Method::GET, "/redirect-bad-location", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location("ftp://unsupported/x");
    return resp;
  });
  routerProxy.setPath(http::Method::GET, "/redirect-url-in-query", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location("/hello?next=https://other.example.com/y");
    return resp;
  });
  routerProxy.setPath(http::Method::GET, "/dir/sub/redirect-dot-segments", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location("../.././hello");
    return resp;
  });
  routerProxy.setPath(http::Method::GET, "/redirect-invalid-path", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location("/bad%zz-escape");
    return resp;
  });
  // A 303 that would turn the POST into a GET, but whose Location cannot be followed.
  routerProxy.setPath(http::Method::POST, "/see-other-invalid-path", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeSeeOther);
    resp.location("/bad%zz-escape");
    return resp;
  });
  routerProxy.setPath(http::Method::PUT, "/put", [](const HttpRequestView& req) {
    return req.makeResponse(http::StatusCodeOK, req.body(), "text/plain");
  });
  routerProxy.setPath(http::Method::PATCH, "/patch", [](const HttpRequestView& req) {
    return req.makeResponse(http::StatusCodeOK, req.body(), "text/plain");
  });
  routerProxy.setPath(http::Method::DELETE, "/resource", [](const HttpRequestView& req) {
    return req.makeResponse(http::StatusCodeOK, "deleted", "text/plain");
  });
  // The remaining redirect status codes a GET follows to /hello. 301 keeps the method (the method
  // rewrite only fires for a POST); 307/308 always preserve the method + body.
  routerProxy.setPath(http::Method::GET, "/moved-permanently", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeMovedPermanently);
    resp.location("/hello");
    return resp;
  });
  routerProxy.setPath(http::Method::GET, "/temporary-redirect", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeTemporaryRedirect);
    resp.location("/hello");
    return resp;
  });
  routerProxy.setPath(http::Method::GET, "/permanent-redirect", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodePermanentRedirect);
    resp.location("/hello");
    return resp;
  });

  return testServer;
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
test::TestServer ts = CreateTestServer();
const test::ResetBeforeEachTest resetTs(ts);
auto port = ts.port();

// Spins up a plain-HTTP aeronet server on an ephemeral port with a handful of routes.
class HttpClientE2ETest : public ::testing::Test {
 protected:
  [[nodiscard]] static std::string Url(std::string_view path) {
    return "http://127.0.0.1:" + std::to_string(port) + std::string(path);
  }
};

}  // namespace

// The source is destroyed before the moved client is used: the moved client must not refer to it anymore.
TEST_F(HttpClientE2ETest, MoveConstructor) {
  auto client = std::make_unique<HttpClient>();
  HttpClient movedClient(std::move(*client));
  client.reset();
  auto resp = movedClient.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, MoveAssignment) {
  auto client = std::make_unique<HttpClient>();
  HttpClient assignedClient;
  assignedClient = std::move(*client);
  client.reset();
  auto resp = assignedClient.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");

  auto& self = assignedClient;
  // Self move-assignment shouldn't do anything harmful.
  assignedClient = std::move(self);
  auto resp2 = assignedClient.get(Url("/hello")).value();
  EXPECT_EQ(resp2.status(), 200);
  EXPECT_EQ(resp2.bodyInMemory(), "world");
}

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
// A moved client uses its own configuration, not the one of the moved-from client, which is then assigned another one.
TEST_F(HttpClientE2ETest, MovedClientUsesItsOwnCompressionConfig) {
  const auto makeClient = [](DirectCompressionMode mode) {
    HttpClientConfig config;
    config.requestCompression.codec.defaultDirectCompressionMode = mode;
    return HttpClient(std::move(config));
  };

  HttpClient source = makeClient(DirectCompressionMode::Off);
  HttpClient movedClient(std::move(source));
  source = makeClient(DirectCompressionMode::On);
  EXPECT_EQ(movedClient.makeRequest(http::Method::GET, Url("/hello")).directCompressionMode(),
            DirectCompressionMode::Off);

  HttpClient assignSource = makeClient(DirectCompressionMode::On);
  HttpClient assignedClient = makeClient(DirectCompressionMode::Off);
  assignedClient = std::move(assignSource);
  assignSource = makeClient(DirectCompressionMode::Off);
  EXPECT_EQ(assignedClient.makeRequest(http::Method::GET, Url("/hello")).directCompressionMode(),
            DirectCompressionMode::On);
}
#endif

TEST_F(HttpClientE2ETest, CopyConstructorShouldCopyConfig) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http1_1);
  config.addGlobalHeader({"x-custom", "value"});

  HttpClient client(std::move(config));
  HttpClient copiedClient(client);
  EXPECT_TRUE(copiedClient.config().globalHeaders.contains("x-custom: value"));
  auto resp = copiedClient.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, CopyAssignmentShouldCopyConfig) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http1_1);
  config.addGlobalHeader({"x-custom", "value"});

  HttpClient client(std::move(config));
  HttpClient assignedClient;
  EXPECT_FALSE(assignedClient.config().globalHeaders.contains("x-custom: value"));
  assignedClient = client;
  EXPECT_TRUE(assignedClient.config().globalHeaders.contains("x-custom: value"));
  auto resp = assignedClient.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");

  // Self copy-assignment shouldn't do anything harmful.
  auto& self = assignedClient;
  assignedClient = self;
  auto resp2 = assignedClient.get(Url("/hello")).value();
  EXPECT_EQ(resp2.status(), 200);
  EXPECT_EQ(resp2.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, SimpleGet) {
  HttpClient client;
  auto resp = client.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_GE(resp.status(), 200);
  EXPECT_LT(resp.status(), 300);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, MakeRequestCapturesOwnedBodiesWithoutCopy) {
  static constexpr std::size_t kSize = 1024;
  HttpClient client;
  const std::string url = Url("/echo");

  // Checks that 'req' captured the 'kSize' bytes at 'pData' and has the global headers of the client.
  const auto check = [](const HttpRequest& req, std::string_view contentType, const void* pData) {
    EXPECT_EQ(req.method(), http::Method::POST);
    EXPECT_TRUE(req.hasBodyCaptured());
    EXPECT_EQ(static_cast<const void*>(req.bodyInMemory().data()), pData);
    EXPECT_EQ(req.bodyLength(), kSize);
    EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), contentType);
    EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), "1024");
    EXPECT_EQ(req.headerValueOrEmpty("user-agent"), "aeronet");
  };

  std::string str(kSize, 's');
  const void* pData = str.data();
  check(client.makeRequest(http::Method::POST, url, std::move(str)), http::ContentTypeTextPlain, pData);

  std::vector<char> vecChar(kSize, 'v');
  pData = vecChar.data();
  check(client.makeRequest(http::Method::POST, url, std::move(vecChar), "text/x-chars"), "text/x-chars", pData);

  std::vector<std::byte> vecByte(kSize, std::byte{'b'});
  pData = vecByte.data();
  check(client.makeRequest(http::Method::POST, url, std::move(vecByte)), http::ContentTypeApplicationOctetStream,
        pData);

  auto charBuf = std::make_unique<char[]>(kSize);
  pData = charBuf.get();
  check(client.makeRequest(http::Method::POST, url, std::move(charBuf), kSize), http::ContentTypeApplicationOctetStream,
        pData);

  auto bytesBuf = std::make_unique<std::byte[]>(kSize);
  pData = bytesBuf.get();
  check(client.makeRequest(http::Method::POST, url, std::move(bytesBuf), kSize, "image/png"), "image/png", pData);

  // Additional capacity lets a header be added without reallocating the request buffer.
  static constexpr std::size_t kAdditionalCapacity = http::HeaderSize(std::string_view("x-trace").size(), 6U);
  std::string withCapacity(kSize, 'c');
  pData = withCapacity.data();
  auto req = client.makeRequest(kAdditionalCapacity, http::Method::POST, url, std::move(withCapacity));
  check(req, http::ContentTypeTextPlain, pData);
  const std::size_t capacity = req.capacityInlined();
  req.headerAddLine("x-trace", "abc123");
  EXPECT_EQ(req.capacityInlined(), capacity);
  EXPECT_EQ(req.headerValueOrEmpty("x-trace"), "abc123");
}

TEST_F(HttpClientE2ETest, MakeRequestFromCStringCopiesTheBody) {
  HttpClient client;
  const char* body = "copied";
  auto req = client.makeRequest(http::Method::POST, Url("/echo"), body);
  EXPECT_TRUE(req.hasBodyInlined());
  EXPECT_EQ(req.bodyInMemory(), "copied");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);

  const char* nullBody = nullptr;
  auto empty = client.makeRequest(16, http::Method::POST, Url("/echo"), nullBody, "text/html");
  EXPECT_FALSE(empty.hasBody());
  EXPECT_FALSE(empty.hasHeader(http::ContentType));
}

TEST_F(HttpClientE2ETest, CapturedRequestBodiesAreSent) {
  HttpClient client(HttpClientConfig{}.withMinCapturedBodySize(64));
  // Random: the echoed response may be compressed, and a too compressible one would exceed the decompression limits.
  const RawChars largeBody = test::MakeRandomPayload(256UL * 1024UL);
  // Below and above the minimum captured body size, as a std::string and as a char buffer.
  for (std::string_view body : {std::string_view("small"), std::string_view(largeBody)}) {
    SCOPED_TRACE(body.size());
    auto resp = client.request(client.makeRequest(http::Method::POST, Url("/echo"), std::string(body))).value();
    EXPECT_EQ(resp.status(), http::StatusCodeOK);
    EXPECT_EQ(resp.bodyInMemory(), body);

    auto buf = std::make_unique<char[]>(body.size());
    std::ranges::copy(body, buf.get());
    resp = client.request(client.makeRequest(http::Method::POST, Url("/echo"), std::move(buf), body.size())).value();
    EXPECT_EQ(resp.status(), http::StatusCodeOK);
    EXPECT_EQ(resp.bodyInMemory(), body);
  }
}

TEST_F(HttpClientE2ETest, LargeIdentityResponsesTransferReceiveOwnershipAndSurviveReuse) {
  HttpClientConfig config;
  config.withHttpVersion(HttpVersionMode::Http1_1).withDecompression(false);
  HttpClient client(config);

  auto first = client.get(Url("/large-identity")).value();
  EXPECT_EQ(first.bodyInMemory(), LargeIdentityResponseBody());
  EXPECT_TRUE(first.hasBodyCaptured());
  const char* const firstAllocation = first.bodyInMemory().data();

  // A small response copies out of the retained high-water scratch instead of transferring it too.
  auto smallResponse = client.get(Url("/hello")).value();
  EXPECT_EQ(smallResponse.bodyInMemory(), "world");
  EXPECT_FALSE(smallResponse.hasBodyCaptured());
  EXPECT_EQ(first.bodyInMemory(), LargeIdentityResponseBody());

  // The replacement allocation is filled directly and transferred by the next large response.
  auto second = client.get(Url("/large-identity")).value();
  EXPECT_EQ(second.bodyInMemory(), LargeIdentityResponseBody());
  EXPECT_TRUE(second.hasBodyCaptured());
  EXPECT_NE(second.bodyInMemory().data(), firstAllocation);
  EXPECT_EQ(first.bodyInMemory(), LargeIdentityResponseBody());
}

TEST_F(HttpClientE2ETest, Http11PartialScatterWriteContinuesWithBodyOnly) {
  HttpClient client(HttpClientConfig{}.withMinCapturedBodySize(64));
  const std::string payload(128, 'p');
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).body(std::string(payload), "text/plain");
  ScriptedHttp11Transport transport(ScriptedHttp11Transport::WriteMode::SplitAfterHead);
  test::ClientConnection socket(ts.port());
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, socket.fd(), req, SteadyClock::now() + std::chrono::seconds{1},
                                    requestSent);

  ASSERT_TRUE(result);
  EXPECT_EQ(result->bodyInMemory(), "ok");
  EXPECT_TRUE(requestSent);
  EXPECT_EQ(transport.singleWriteCalls(), 1U);
  EXPECT_TRUE(transport.written().ends_with(payload));
}

// The response takes a round trip at least: the client waits for it instead of trying a read first, which would fail
// with EAGAIN (a wasted system call per exchange).
TEST_F(HttpClientE2ETest, Http11FirstReadWaitsForTheResponse) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::GET, Url("/delayed-hello"));
  test::ClientConnection socket(ts.port());
  ASSERT_TRUE(SetNonBlocking(socket.fd()));
  test::FirstReadRecordingTransport transport(socket.fd());
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, socket.fd(), req, SteadyClock::now() + std::chrono::seconds{5},
                                    requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), "world");
  EXPECT_EQ(transport.wouldBlockReadsBeforeData(), 0U);
}

namespace {

// Plain transport over a non-blocking socket, counting the moves of the buffer that the reads fill: a read that does
// not start where the previous one ended fills another allocation.
class ReadBufferMovesTransport final : public TransportBackend<ReadBufferMovesTransport> {
 public:
  explicit ReadBufferMovesTransport(NativeHandle fd) noexcept : _plain(fd) {}

  TransportResult read(char* buf, std::size_t len) {
    if (_pNextRead != nullptr && buf != _pNextRead) {
      ++_moves;
    }
    const TransportResult res = _plain.read(buf, len);
    _pNextRead = buf + res.bytesProcessed;
    return res;
  }

  TransportResult write(std::string_view data) { return _plain.write(data); }

  TransportResult write(std::string_view firstBuf, std::string_view secondBuf) {
    return _plain.write(firstBuf, secondBuf);
  }

  TransportResult write(std::span<const std::string_view> buffers) { return _plain.write(buffers); }

  [[nodiscard]] std::size_t moves() const noexcept { return _moves; }

 private:
  PlainTransport _plain;
  const char* _pNextRead{nullptr};
  std::size_t _moves{0};
};

}  // namespace

// The receive buffer grows at once for a body of known length (twice when the first read ends before the body, 123
// bytes above the largest room made at once), without capacity beyond the response and the room of a read.
TEST_F(HttpClientE2ETest, Http11ReceiveBufferGrowsToTheBodyLength) {
  HttpClient client(HttpClientConfig{}.withDecompression(false));
  auto req = client.makeRequest(http::Method::GET, Url("/large-identity"));
  test::ClientConnection socket(ts.port());
  ASSERT_TRUE(SetNonBlocking(socket.fd()));
  ReadBufferMovesTransport transport(socket.fd());
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;
  const std::size_t scratchBefore = HttpClientTest::ScratchCapacity(client);

  auto result = connection.exchange(client, transport, socket.fd(), req, SteadyClock::now() + std::chrono::seconds{10},
                                    requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  const std::string& body = LargeIdentityResponseBody();
  EXPECT_EQ(result->bodyInMemory(), body);
  const std::size_t readBytes = client.config().minReadChunkBytes;
  EXPECT_LE(transport.moves(), 2U);
  // The client keeps a receive buffer of the capacity of the one that the body took over.
  EXPECT_LE(HttpClientTest::ScratchCapacity(client) - scratchBefore, body.size() + (2U * readBytes));
}

TEST_F(HttpClientE2ETest, Http11WriteErrorBeforeAnyBytesLeavesRequestUnsent) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::GET, Url("/hello"));
  ScriptedHttp11Transport transport(ScriptedHttp11Transport::WriteMode::Error);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::writeError);
  EXPECT_FALSE(requestSent);
}

// The head of a request with the 100-continue expectation, written alone, fails like any request head.
TEST_F(HttpClientE2ETest, Http11ExpectContinueHeadWriteErrorLeavesRequestUnsent) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo"));
  req.headerAddLine(http::Expect, http::h100_continue).body("payload");
  ScriptedHttp11Transport transport(ScriptedHttp11Transport::WriteMode::Error);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::writeError);
  EXPECT_FALSE(requestSent);
}

// With keep-alive disabled, 'Connection: close' is spliced as the last header line of the wire head, followed by the
// body: copied with the head when it is inline and small, else written straight from the request.
TEST_F(HttpClientE2ETest, Http11KeepAliveOffSplicesConnectionCloseBeforeBody) {
  static constexpr std::string_view kCloseThenBlankLine = "\r\nconnection: close\r\n\r\n";
  HttpClientConfig cfg;
  cfg.keepAlive = false;
  HttpClient client(cfg);

  struct BodyCase {
    std::size_t size;
    bool captured;
    bool copied;
  };
  for (const BodyCase& bodyCase :
       {BodyCase{.size = 5, .captured = false, .copied = true},
        BodyCase{.size = HttpClientTest::kMaxCopiedBodySize, .captured = false, .copied = true},
        BodyCase{.size = HttpClientTest::kMaxCopiedBodySize + 1, .captured = false, .copied = false},
        BodyCase{.size = 128, .captured = true, .copied = false}}) {
    SCOPED_TRACE(bodyCase.size);
    const std::string payload(bodyCase.size, 'p');
    auto req = client.makeRequest(http::Method::POST, Url("/echo"));
    if (bodyCase.captured) {
      req.body(std::string(payload), "text/plain");
    } else {
      req.body(std::string_view(payload), "text/plain");
    }
    ASSERT_EQ(req.hasBodyCaptured(), bodyCase.captured);
    ASSERT_EQ(req.hasBodyInlined(), !bodyCase.captured);
    ScriptedHttp11Transport transport(ScriptedHttp11Transport::WriteMode::SplitAfterHead);
    test::ClientConnection socket(ts.port());
    internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, socket.fd(), req, SteadyClock::now() + std::chrono::seconds{1},
                                      requestSent);

    ASSERT_TRUE(result);
    EXPECT_TRUE(requestSent);
    const std::string_view written = transport.written();
    EXPECT_TRUE(written.starts_with("POST /echo HTTP/1.1\r\n")) << written;
    EXPECT_TRUE(written.ends_with(std::string(kCloseThenBlankLine) + payload)) << written;
    EXPECT_EQ(test::countOccurrences(written, "connection:"), 1) << written;
    EXPECT_EQ(transport.lastSingleWriteData(), bodyCase.copied ? nullptr : req.bodyInMemory().data());
    EXPECT_FALSE(req.hasHeader(http::Connection));
  }
}

TEST_F(HttpClientE2ETest, Http11KeepAliveOffWriteErrorFailsExchange) {
  HttpClientConfig cfg;
  cfg.keepAlive = false;
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::GET, Url("/hello"));
  ScriptedHttp11Transport transport(ScriptedHttp11Transport::WriteMode::Error);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::writeError);
  EXPECT_FALSE(requestSent);
}

TEST_F(HttpClientE2ETest, Http11ReadAndWriteReadinessCanTimeoutBeforeSend) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::GET, Url("/hello"));

  for (const auto mode :
       {ScriptedHttp11Transport::WriteMode::ReadReady, ScriptedHttp11Transport::WriteMode::WriteReady}) {
    ScriptedHttp11Transport transport(mode);
    internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
    bool requestSent = false;

    auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), HttpClientErrc::timeout);
    EXPECT_FALSE(requestSent);
  }
}

TEST_F(HttpClientE2ETest, Http11ReadWriteReadinessCanTimeoutAfterSend) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::GET, Url("/hello"));
  ScriptedHttp11Transport transport(ScriptedHttp11Transport::WriteMode::ReadWriteReady);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
  EXPECT_TRUE(requestSent);
}

TEST_F(HttpClientE2ETest, NotFound) {
  HttpClient client;
  auto resp = client.get(Url("/does-not-exist")).value();
  EXPECT_EQ(resp.status(), 404);
  EXPECT_FALSE(resp.status() >= 200 && resp.status() < 300);
}

TEST_F(HttpClientE2ETest, SurfacesReservedResponseHeadersLosslessly) {
  HttpClient client;
  auto resp = client.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  // aeronet always emits Date / Server.
  EXPECT_FALSE(resp.headerValueOrEmpty(http::Date).empty());
  EXPECT_EQ(resp.headerValueOrEmpty(http::Server), "aeronet");
}

TEST_F(HttpClientE2ETest, PostEchoesBody) {
  HttpClient client;
  auto resp = client.post(Url("/echo"), "payload-data", "application/test").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "payload-data");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "application/test");
}

// post() and put() send a large body from the buffer of the caller, also to the target of a redirect.
TEST_F(HttpClientE2ETest, PostAndPutViewLargeBodies) {
  HttpClient client;
  static constexpr std::size_t kMaxCopied = HttpClientTest::kMaxCopiedBodySize;
  const RawChars payload = test::MakeRandomPayload(256UL * 1024UL);
  for (const std::size_t size :
       {std::size_t{0}, kMaxCopied, kMaxCopied + 1U, static_cast<std::size_t>(payload.size())}) {
    SCOPED_TRACE(size);
    const std::string_view body = std::string_view(payload).substr(0, size);
    const HttpRequest req = HttpClientTest::MakeViewingRequest(client, body);
    EXPECT_EQ(req.bodyInMemory(), body);
    EXPECT_EQ(req.bodyInMemory().data() == body.data(), size > kMaxCopied);

    const auto posted = client.post(Url("/echo"), body, "application/test").value();
    EXPECT_EQ(posted.status(), http::StatusCodeOK);
    EXPECT_EQ(posted.bodyInMemory(), body);
    EXPECT_EQ(client.put(Url("/put"), body).value().bodyInMemory(), body);
    const auto redirected = client.post(Url("/method-redirect?status=307"), body).value();
    EXPECT_EQ(redirected.headerValueOrEmpty("x-method"), "POST");
    EXPECT_EQ(redirected.bodyInMemory(), body);
  }
}

TEST_F(HttpClientE2ETest, HeadHasNoBody) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::HEAD, Url("/hello"));
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());
}

TEST_F(HttpClientE2ETest, MakeRequestWithConcatenatedGlobalHeaders) {
  HttpClient client;
  auto req = client.makeRequest(512, http::Method::GET, Url("/hello"), "");
  EXPECT_GT(req.capacityInlined(), 512);
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, FollowsRedirect) {
  HttpClient client;
  auto resp = client.get(Url("/redirect")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, RequestUpdatingLeavesTheLastRequestSent) {
  HttpClient client;
  HttpRequest req = client.makeRequest(http::Method::GET, Url("/redirect"));
  const HttpClientResult resp = client.requestUpdating(req);
  ASSERT_TRUE(resp);
  EXPECT_EQ(resp->bodyInMemory(), "world");
  // The URL of the response, after the redirect.
  EXPECT_EQ(req.target(), "/hello");
  EXPECT_EQ(req.originKey(), Url(""));

  HttpRequest direct = client.makeRequest(http::Method::GET, Url("/hello"));
  ASSERT_TRUE(client.requestUpdating(direct));
  EXPECT_EQ(direct.target(), "/hello");
}

TEST_F(HttpClientE2ETest, RequestUpdatingBypassesTheResponseCache) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::minutes{1}));
  // The final response of the redirect is cached under the URL of the request.
  ASSERT_EQ(client.get(Url("/redirect")).value().bodyInMemory(), "world");
  HttpRequest req = client.makeRequest(http::Method::GET, Url("/redirect"));
  ASSERT_TRUE(client.requestUpdating(req));
  EXPECT_EQ(req.target(), "/hello");
}

#ifdef AERONET_POSIX
// The client has no maintenance tick: the counters of a request are sent when it ends.
TEST_F(HttpClientE2ETest, TelemetryCountersSentAfterEachRequest) {
  test::UnixDogstatsdSink sink;
  HttpClientConfig config;
  config.telemetry.withDogStatsdSocketPath(sink.path()).withDogStatsdNamespace("cli").enableDogStatsDMetrics(true);
  HttpClient client(std::move(config));

  ASSERT_EQ(client.get(Url("/redirect")).value().status(), 200);
  EXPECT_EQ(sink.recvMessage(), "cli.aeronet.http_requests.redirects:1|c");

  // Nothing to send for a request without counters
  ASSERT_EQ(client.get(Url("/hello")).value().status(), 200);
  EXPECT_TRUE(sink.recvMessage(50).empty());

  ASSERT_EQ(client.get(Url("/redirect")).value().status(), 200);
  EXPECT_EQ(sink.recvMessage(), "cli.aeronet.http_requests.redirects:1|c");
}
#endif

TEST_F(HttpClientE2ETest, CrossOriginRedirectRetargetsRequestAndHost) {
  Router destinationRouter;
  destinationRouter.setPath(http::Method::GET, "/landed", [](const HttpRequestView& req) {
    return req.makeResponse(http::StatusCodeOK, req.headerValueOrEmpty(http::Host), "text/plain");
  });
  SingleHttpServer destinationServer(HttpServerConfig{}.withPort(0).withPollInterval(std::chrono::milliseconds{20}),
                                     std::move(destinationRouter));
  const uint16_t destinationPort = destinationServer.port();
  destinationServer.start();

  const std::string destinationUrl = "http://127.0.0.1:" + std::to_string(destinationPort) + "/landed";
  Router redirectRouter;
  redirectRouter.setPath(http::Method::GET, "/start", [destinationUrl](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location(destinationUrl);
    return resp;
  });
  SingleHttpServer redirectServer(HttpServerConfig{}.withPort(0).withPollInterval(std::chrono::milliseconds{20}),
                                  std::move(redirectRouter));
  const uint16_t redirectPort = redirectServer.port();
  redirectServer.start();

  HttpClient client;
  auto resp = client.get("http://127.0.0.1:" + std::to_string(redirectPort) + "/start").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "127.0.0.1:" + std::to_string(destinationPort));
}

TEST_F(HttpClientE2ETest, CredentialsOnlyFollowSameOriginRedirects) {
  // Echo the credentials and a custom header received by the server.
  const auto echoHeaders = [](const HttpRequestView& req) {
    std::string body(req.headerValueOrEmpty(http::Authorization));
    body.append("|").append(req.headerValueOrEmpty(http::Cookie));
    body.append("|").append(req.headerValueOrEmpty("x-custom"));
    return req.makeResponse(http::StatusCodeOK, body, "text/plain");
  };

  Router destinationRouter;
  destinationRouter.setPath(http::Method::GET, "/landed", echoHeaders);
  SingleHttpServer destinationServer(HttpServerConfig{}.withPort(0).withPollInterval(std::chrono::milliseconds{20}),
                                     std::move(destinationRouter));
  const std::string destinationUrl = "http://127.0.0.1:" + std::to_string(destinationServer.port()) + "/landed";
  destinationServer.start();

  Router redirectRouter;
  redirectRouter.setPath(http::Method::GET, "/cross", [destinationUrl](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location(destinationUrl);
    return resp;
  });
  redirectRouter.setPath(http::Method::GET, "/same", [](const HttpRequestView& req) {
    auto resp = req.makeResponse(http::StatusCodeFound);
    resp.location("/landed");
    return resp;
  });
  redirectRouter.setPath(http::Method::GET, "/landed", echoHeaders);
  SingleHttpServer redirectServer(HttpServerConfig{}.withPort(0).withPollInterval(std::chrono::milliseconds{20}),
                                  std::move(redirectRouter));
  const std::string redirectOrigin = "http://127.0.0.1:" + std::to_string(redirectServer.port());
  redirectServer.start();

  vector<HttpVersionMode> versionModes{HttpVersionMode::Http1_1};
#ifdef AERONET_ENABLE_HTTP2
  versionModes.push_back(HttpVersionMode::Http2);
#endif
  for (const HttpVersionMode versionMode : versionModes) {
    HttpClientConfig cfg;
    cfg.withHttpVersion(versionMode);
    // Global headers are part of every request, and are dropped as well.
    cfg.addGlobalHeader({http::Cookie, "session=global"});
    HttpClient client(cfg);

    auto crossReq = client.makeRequest(http::Method::GET, redirectOrigin + "/cross");
    crossReq.header(http::Authorization, "Bearer secret").header(http::Cookie, "session=request");
    crossReq.header("x-custom", "kept");
    auto crossResp = client.request(crossReq).value();
    EXPECT_EQ(crossResp.status(), 200);
    EXPECT_EQ(crossResp.bodyInMemory(), "||kept");

    auto sameReq = client.makeRequest(http::Method::GET, redirectOrigin + "/same");
    sameReq.header(http::Authorization, "Bearer secret").header("x-custom", "kept");
    auto sameResp = client.request(sameReq).value();
    EXPECT_EQ(sameResp.status(), 200);
    EXPECT_EQ(sameResp.bodyInMemory(), "Bearer secret|session=global|kept");
  }
}

TEST_F(HttpClientE2ETest, RedirectDisabledReturns3xx) {
  HttpClientConfig cfg;
  cfg.followRedirects = false;
  HttpClient client(cfg);
  auto resp = client.get(Url("/redirect")).value();
  EXPECT_EQ(resp.status(), 302);
  EXPECT_EQ(resp.headerValueOrEmpty("location"), "/hello");
}

TEST_F(HttpClientE2ETest, RedirectLoopHitsLimit) {
  HttpClientConfig cfg;
  cfg.maxRedirects = 3;
  HttpClient client(cfg);
  // After exhausting the redirect budget, the last 3xx is returned (not an error).
  auto resp = client.get(Url("/loop")).value();
  EXPECT_EQ(resp.status(), 302);
}

TEST_F(HttpClientE2ETest, KeepAliveReusesConnection) {
  HttpClient client;  // keep-alive enabled by default
  for (int i = 0; i < 5; ++i) {
    auto resp = client.get(Url("/hello")).value();
    EXPECT_EQ(resp.status(), 200);
    EXPECT_EQ(resp.bodyInMemory(), "world");
  }
}

TEST_F(HttpClientE2ETest, ConnectionCloseStillWorks) {
  HttpClientConfig cfg;
  cfg.keepAlive = false;
  HttpClient client(cfg);
  auto resp = client.get(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, InvalidUrlReturnsError) {
  HttpClient client;
  // NOLINTNEXTLINE(bugprone-unused-return-value)
  EXPECT_THROW((void)client.get("not-a-url"), std::invalid_argument);
}

TEST_F(HttpClientE2ETest, ConnectionRefusedReturnsError) {
  HttpClient client;
  // Port 1 is almost certainly closed; connect should fail.
  auto result = client.get("http://127.0.0.1:1/");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectFailed);
}

TEST_F(HttpClientE2ETest, MaxResponseBytesExceededReturnsErrorInHeaders) {
  HttpClientConfig cfg;
  cfg.maxResponseBytes = 128;
  for (HttpVersionMode httpVersion : {
           HttpVersionMode::Http1_1,
#ifdef AERONET_ENABLE_HTTP2
           HttpVersionMode::Http2,
#endif
       }) {
    cfg.httpVersion = httpVersion;

    HttpClient client(cfg);
    auto result = client.get(Url("/headers"));
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), HttpClientErrc::responseTooLarge);
  }
}

TEST_F(HttpClientE2ETest, MaxResponseBytesExceededReturnsErrorInBody) {
  HttpClientConfig cfg;
  cfg.maxResponseBytes = 24;
  HttpClient client(cfg);
  auto result = client.get(Url("/hello"));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::responseTooLarge);
}

TEST_F(HttpClientE2ETest, CustomRequestHeaderIsSent) {
  HttpClient client;
  // The /echo route echoes the body; here we just assert a custom header does not break the round-trip
  // and that an explicit Host override is honoured by the builder.
  auto req = client.makeRequest(50UL, http::Method::GET, Url("/hello"));
  req.headerAddLine("x-test", "1").header("user-agent", "custom-agent/1.0");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, SeeOtherRewritesPostToGetAndDropsBody) {
  HttpClient client;
  // POST with a body + a custom header -> 303 -> GET /hello with the body (and its CT/CL) dropped but the
  // user header preserved (exercises the redirect "dropBody" header-rewrite path).
  auto req = client.makeRequest(http::Method::POST, Url("/see-other"));
  req.body("discarded-payload", "text/plain").headerAddLine("x-keep", "kept");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, SeeOtherRewritesBodylessPostToGet) {
  HttpClient client;
  auto resp = client.request(client.makeRequest(http::Method::POST, Url("/see-other"))).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, BodylessPostSendsContentLengthZero) {
  HttpClient client;
  // A POST without any body still frames correctly: the builder injects "content-length: 0".
  auto req = client.makeRequest(http::Method::POST, Url("/echo"));
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());
}

TEST_F(HttpClientE2ETest, FoundFromPostRewritesToGet) {
  HttpClient client;
  auto resp = client.post(Url("/found"), "body", "text/plain").value();
  EXPECT_EQ(resp.status(), 200);  // 302 -> GET /hello
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

// A 303 turns every method but HEAD into a GET, a 301 or 302 only a POST (RFC 9110 §15.4, Fetch Standard): the other
// methods are redirected with their body.
TEST_F(HttpClientE2ETest, RedirectRewritesTheMethodAsTheFetchStandard) {
  struct Redirect {
    http::Method method;
    http::StatusCode status;
    http::Method sentMethod;
    std::string_view sentBody;
  };
  static constexpr std::string_view kBody = "payload";
  static constexpr Redirect kRedirects[] = {
      {http::Method::HEAD, http::StatusCodeSeeOther, http::Method::HEAD, ""},
      {http::Method::GET, http::StatusCodeSeeOther, http::Method::GET, ""},
      {http::Method::PUT, http::StatusCodeSeeOther, http::Method::GET, ""},
      {http::Method::DELETE, http::StatusCodeSeeOther, http::Method::GET, ""},
      {http::Method::POST, http::StatusCodeMovedPermanently, http::Method::GET, ""},
      {http::Method::POST, http::StatusCodeFound, http::Method::GET, ""},
      {http::Method::HEAD, http::StatusCodeFound, http::Method::HEAD, ""},
      {http::Method::GET, http::StatusCodeFound, http::Method::GET, kBody},
      {http::Method::PUT, http::StatusCodeMovedPermanently, http::Method::PUT, kBody},
      {http::Method::PUT, http::StatusCodeFound, http::Method::PUT, kBody},
      {http::Method::PATCH, http::StatusCodeFound, http::Method::PATCH, kBody},
      {http::Method::DELETE, http::StatusCodeMovedPermanently, http::Method::DELETE, kBody},
  };
  HttpClient client;
  for (const Redirect& redirect : kRedirects) {
    SCOPED_TRACE(std::string(http::MethodToStr(redirect.method)) + ' ' + std::to_string(redirect.status));
    auto req = client.makeRequest(redirect.method, Url("/method-redirect?status=" + std::to_string(redirect.status)));
    if (redirect.method != http::Method::HEAD) {
      req.body(kBody, "text/plain");
    }
    auto resp = client.requestUpdating(req).value();
    EXPECT_EQ(resp.status(), http::StatusCodeOK);
    EXPECT_EQ(resp.headerValueOrEmpty("x-method"), http::MethodToStr(redirect.sentMethod));
    EXPECT_EQ(resp.bodyInMemory(), redirect.sentBody);
    EXPECT_EQ(req.method(), redirect.sentMethod);
    EXPECT_EQ(req.bodyInMemory(), redirect.sentBody);
  }
}

// A request given as a const reference is sent from its own buffers, and copied by the redirects that rewrite it: the
// next calls send the same request again.
TEST_F(HttpClientE2ETest, RedirectsLeaveAReusedRequestUnchanged) {
  HttpClient client;
  for (const bool captured : {false, true}) {
    for (const std::string_view status : {"303", "302", "307"}) {
      const std::string url = Url("/method-redirect?status=").append(status);
      HttpRequest made = captured ? client.makeRequest(http::Method::POST, url, std::string("payload"))
                                  : client.makeRequest(http::Method::POST, url, "payload");
      made.headerAddLine("x-custom", "value");
      const HttpRequest req = std::move(made);
      const std::string data(HttpRequestTest::Data(req));
      const char* const pData = HttpRequestTest::Data(req).data();
      for (const bool withSink : {false, true, false}) {
        SCOPED_TRACE(std::string(status) + (captured ? " captured" : " inline") + (withSink ? " sink" : ""));
        test::CollectingBodySink sink;
        const auto result = withSink ? client.request(req, sink) : client.request(req);
        ASSERT_TRUE(result) << ErrcToStr(result.error());
        EXPECT_EQ(result->status(), http::StatusCodeOK);
        EXPECT_EQ(result->headerValueOrEmpty("x-method"), status == "307" ? "POST" : "GET");
        EXPECT_EQ(withSink ? std::string_view(sink.body) : result->bodyInMemory(), status == "307" ? "payload" : "");
        EXPECT_EQ(HttpRequestTest::Data(req).data(), pData);
        if (!captured) {
          EXPECT_EQ(HttpRequestTest::Data(req), data);
        }
        EXPECT_EQ(req.method(), http::Method::POST);
        EXPECT_TRUE(req.target().starts_with("/method-redirect"));
        EXPECT_EQ(req.bodyInMemory(), "payload");
      }
    }
  }
}

// Clients of several threads send the same request at the same time: connecting (a connection per request here) only
// reads it, its host being null-terminated in a copy.
TEST_F(HttpClientE2ETest, RequestSharedByTheClientsOfSeveralThreads) {
  static constexpr int kNbThreads = 4;
  static constexpr int kNbRequests = 25;
  HttpClientConfig cfg;
  cfg.keepAlive = false;
  HttpClient maker(cfg);
  const HttpRequest req = maker.makeRequest(http::Method::POST, Url("/echo"), "payload");
  std::atomic<int> nbEchoes{0};
  {
    vector<std::jthread> threads;
    for (int idx = 0; idx < kNbThreads; ++idx) {
      threads.emplace_back([&req, &cfg, &nbEchoes] {
        HttpClient client(cfg);
        for (int nth = 0; nth < kNbRequests; ++nth) {
          const auto result = client.request(req);
          if (result && result->bodyInMemory() == "payload") {
            ++nbEchoes;
          }
        }
      });
    }
  }
  EXPECT_EQ(nbEchoes, kNbThreads * kNbRequests);
}

TEST_F(HttpClientE2ETest, RedirectWithoutLocationReturnsAsIs) {
  HttpClient client;
  auto resp = client.get(Url("/redirect-no-location")).value();
  EXPECT_EQ(resp.status(), 302);
}

TEST_F(HttpClientE2ETest, RedirectWithUnresolvableLocationReturnsError) {
  HttpClient client;
  // A 3xx whose Location uses an unsupported scheme cannot be followed: the malformed redirect target
  // surfaces as HttpClientErrc::invalidUrl rather than silently handing back the 3xx response.
  auto result = client.get(Url("/redirect-bad-location"));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::invalidUrl);
}

TEST_F(HttpClientE2ETest, RedirectToRelativeLocationHoldingAUrlInItsQuery) {
  HttpClient client;
  auto resp = client.get(Url("/redirect-url-in-query")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, RedirectToRelativeLocationWithDotSegments) {
  HttpClient client;
  auto resp = client.get(Url("/dir/sub/redirect-dot-segments")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, RedirectWithInvalidAbsolutePathReturnsError) {
  HttpClient client;
  // An absolute-path Location that is not a valid request-target (bad percent-escape) cannot be followed either: it
  // surfaces as HttpClientErrc::invalidUrl instead of an exception thrown out of request().
  auto result = client.get(Url("/redirect-invalid-path"));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::invalidUrl);
}

TEST_F(HttpClientE2ETest, RejectedSeeOtherLeavesTheRequestUnchanged) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/see-other-invalid-path"));
  req.body("kept-payload", "text/plain");
  auto result = client.request(std::move(req));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::invalidUrl);

  // The request given to request(HttpRequest&&) is not rewritten to a body-less GET for a redirect it does not follow.
  EXPECT_EQ(req.method(), http::Method::POST);  // NOLINT(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
  EXPECT_EQ(req.target(), "/see-other-invalid-path");
  EXPECT_EQ(req.bodyInMemory(), "kept-payload");

  // It can be sent again.
  req.target("/echo");
  auto resp = client.request(std::move(req)).value();
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.bodyInMemory(), "kept-payload");
}

TEST_F(HttpClientE2ETest, PutEchoes) {
  HttpClient client;
  auto resp = client.put(Url("/put"), "put-payload", "text/plain").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "put-payload");
}

TEST_F(HttpClientE2ETest, DeleteWorks) {
  HttpClient client;
  auto resp = client.del(Url("/resource")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "deleted");
}

namespace {
// Deterministic, position-dependent payload so a mis-ordered / truncated file upload is caught.
std::string MakeFilePayload(std::size_t size) {
  std::string payload(size, '\0');
  for (std::size_t idx = 0; idx < size; ++idx) {
    payload[idx] = static_cast<char>('A' + (idx % 61));
  }
  return payload;
}

// Advertises sendfile support and scripts the sendFile() outcomes so the HTTP/1.1 file-body sendfile loop
// can be exercised deterministically (would-block -> retry, fatal error, and a persistent would-block that
// times out) without depending on socket buffer sizing. The head write is accepted verbatim and a canned
// 200 response is served on read(). After a fatal error, nothing was received (Error), or a rejection of the request
// (ErrorAfterResponse).
class ScriptedSendfileTransport final : public TransportBackend<ScriptedSendfileTransport> {
 public:
  enum class Mode : uint8_t { WouldBlockThenSuccess, Error, ErrorAfterResponse, AlwaysWouldBlock };

  explicit ScriptedSendfileTransport(Mode mode) : _mode(mode) {}

  TransportResult read(char* buf, std::size_t len) {
    if (_mode == Mode::Error) {
      return {0, TransportHint::ReadReady};
    }
    return ServeScriptedResponse(response(), _responseOffset, buf, len);
  }

  // The scripted response is held in memory, like bytes decrypted by TLS: no readiness of the socket signals it.
  [[nodiscard]] bool hasPendingReadData() const noexcept {
    return _mode != Mode::Error && _responseOffset < response().size();
  }

  static TransportResult write(std::string_view data) { return {data.size(), TransportHint::None}; }

  static TransportResult write(std::string_view head, std::string_view body) {
    return {head.size() + body.size(), TransportHint::None};
  }

  static bool supportsSendfile() noexcept { return true; }

  TransportResult sendFile(const File& /*file*/, std::size_t& offset, std::size_t count) {
    ++_sendFileCalls;
    if (_mode == Mode::Error || _mode == Mode::ErrorAfterResponse) {
      return {0, TransportHint::Error};
    }
    if (_mode == Mode::AlwaysWouldBlock) {
      return {0, TransportHint::WriteReady};
    }
    // WouldBlockThenSuccess: report a full send buffer once, then complete the transfer.
    if (_sendFileCalls == 1) {
      return {0, TransportHint::WriteReady};
    }
    offset += count;  // mirror Sendfile advancing the offset by the bytes sent
    return {count, TransportHint::None};
  }

  [[nodiscard]] std::size_t sendFileCalls() const noexcept { return _sendFileCalls; }

 private:
  [[nodiscard]] std::string_view response() const noexcept {
    return _mode == Mode::ErrorAfterResponse ? kScriptedEarlyRejection : kScriptedResponse;
  }

  Mode _mode;
  std::size_t _responseOffset{0};
  std::size_t _sendFileCalls{0};
};

// A transport that reports no sendfile support, so a file body takes the read-into-buffer + write fallback
// (the TLS path in production). The head write is accepted verbatim; the body write() is scripted so the
// fallback's write-error and write-would-block branches can be reached deterministically. After a write error, nothing
// was received (WriteError), or a rejection of the request (WriteErrorAfterResponse). The rejection may also be held by
// the transport while the writes would block (WriteWouldBlockResponseHeld), like the records that TLS read ahead: no
// readiness of the socket signals it.
class ScriptedFallbackTransport final : public TransportBackend<ScriptedFallbackTransport> {
 public:
  enum class Mode : uint8_t {
    AcceptWrites,
    WriteError,
    WriteErrorAfterResponse,
    WriteWouldBlock,
    WriteWouldBlockResponseHeld,
  };

  explicit ScriptedFallbackTransport(Mode mode) : _mode(mode) {}

  TransportResult read(char* buf, std::size_t len) {
    switch (_mode) {
      case Mode::WriteError:
        return {0, TransportHint::ReadReady};
      case Mode::WriteErrorAfterResponse:
      case Mode::WriteWouldBlockResponseHeld:
        return ServeScriptedResponse(kScriptedEarlyRejection, _responseOffset, buf, len);
      default:
        return ServeScriptedResponse(kScriptedResponse, _responseOffset, buf, len);
    }
  }

  // The head (first write, a file body request has no captured body) is accepted verbatim so the body phase is reached,
  // the body chunk writes are scripted per mode.
  TransportResult write(std::string_view data) {
    if (!std::exchange(_headWritten, true)) {
      return {data.size(), TransportHint::None};
    }
    switch (_mode) {
      case Mode::WriteError:
      case Mode::WriteErrorAfterResponse:
        return {0, TransportHint::Error};
      case Mode::WriteWouldBlock:
      case Mode::WriteWouldBlockResponseHeld:
        return {0, TransportHint::WriteReady};
      default:
        return {data.size(), TransportHint::None};
    }
  }

  [[nodiscard]] bool hasPendingReadData() const noexcept {
    return _mode == Mode::WriteWouldBlockResponseHeld && _responseOffset < kScriptedEarlyRejection.size();
  }

  // supportsSendfile() intentionally not overridden -> inherits false (read + write fallback path).

 private:
  std::size_t _responseOffset{0};
  Mode _mode;
  bool _headWritten{false};
};
}  // namespace

// The sendfile loop must pump the event loop when the socket send buffer is full (sendFile reports
// WriteReady) and resume once it drains, completing the upload.
TEST_F(HttpClientE2ETest, FileBodySendfileWouldBlockThenResumes) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string_view{"sendfile-payload"});
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  ScriptedSendfileTransport transport(ScriptedSendfileTransport::Mode::WouldBlockThenSuccess);
  test::ClientConnection socket(ts.port());  // a real, writable fd so WaitIo(EventOut) returns promptly
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, socket.fd(), req, SteadyClock::now() + std::chrono::seconds{1},
                                    requestSent);

  ASSERT_TRUE(result);
  EXPECT_EQ(result->bodyInMemory(), "ok");
  EXPECT_TRUE(requestSent);
  EXPECT_GE(transport.sendFileCalls(), 2U);  // at least one would-block + one successful send
}

// A fatal sendfile error, after which no response was received, aborts the exchange with a write error.
TEST_F(HttpClientE2ETest, FileBodySendfileErrorFailsExchange) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string_view{"sendfile-payload"});
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  ScriptedSendfileTransport transport(ScriptedSendfileTransport::Mode::Error);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::writeError);
}

// RFC 9112 §9.5: a server rejecting a request may close the connection before its end, making the next write fail.
// The response it sent before is returned instead of the write error, and the connection is not reused: the server
// expects the rest of the request.
TEST_F(HttpClientE2ETest, FileBodySendfileErrorReturnsTheResponseAlreadyReceived) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string_view{"sendfile-payload"});
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  ScriptedSendfileTransport transport(ScriptedSendfileTransport::Mode::ErrorAfterResponse);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->status(), http::StatusCodePayloadTooLarge);
  EXPECT_TRUE(requestSent);
  EXPECT_FALSE(connection.keepAlive());
}

// A sendfile that never drains (persistent would-block) must eventually surface a timeout when the event
// loop wait cannot make progress before the deadline.
TEST_F(HttpClientE2ETest, FileBodySendfileTimesOut) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string_view{"sendfile-payload"});
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  ScriptedSendfileTransport transport(ScriptedSendfileTransport::Mode::AlwaysWouldBlock);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  // kInvalidHandle + an already-elapsed deadline: WaitIo(EventOut) cannot succeed -> timeout.
  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
}

// The read + write fallback (non-sendfile transports, e.g. TLS) must abort when the file cannot be fully
// read: truncating the file after the request is built makes readAt() hit EOF before the declared
// Content-Length, which is unfulfillable framing.
TEST_F(HttpClientE2ETest, FileBodyFallbackReadErrorFailsExchange) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, MakeFilePayload(4096));
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  ASSERT_EQ(file.size(), 4096U);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  // Truncate under us: the open fd now reads 0 bytes though Content-Length was 4096.
  std::filesystem::resize_file(tmp.filePath(), 0);

  ScriptedFallbackTransport transport(ScriptedFallbackTransport::Mode::AcceptWrites);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::writeError);
}

// The read + write fallback must surface a fatal transport write error, after which no response was received.
TEST_F(HttpClientE2ETest, FileBodyFallbackWriteErrorFailsExchange) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, MakeFilePayload(1024));
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  ScriptedFallbackTransport transport(ScriptedFallbackTransport::Mode::WriteError);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::writeError);
}

// Like FileBodySendfileErrorReturnsTheResponseAlreadyReceived, for the read + write fallback.
TEST_F(HttpClientE2ETest, FileBodyFallbackWriteErrorReturnsTheResponseAlreadyReceived) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, MakeFilePayload(1024));
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  ScriptedFallbackTransport transport(ScriptedFallbackTransport::Mode::WriteErrorAfterResponse);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->status(), http::StatusCodePayloadTooLarge);
  EXPECT_FALSE(connection.keepAlive());
}

// A file-body request must surface a failure to write the request head (before any body byte is streamed);
// nothing reached the transport, so the request stays retriable.
TEST_F(HttpClientE2ETest, FileBodyHeadWriteErrorFailsExchange) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string_view{"file-head-write-error"});
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  ScriptedHttp11Transport transport(ScriptedHttp11Transport::WriteMode::Error);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::writeError);
  EXPECT_FALSE(requestSent);
}

// The read + write fallback must time out when the body write never drains before the deadline.
TEST_F(HttpClientE2ETest, FileBodyFallbackWriteTimesOut) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, MakeFilePayload(1024));
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  ScriptedFallbackTransport transport(ScriptedFallbackTransport::Mode::WriteWouldBlock);
  internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
  bool requestSent = false;

  auto result = connection.exchange(client, transport, kInvalidHandle, req, SteadyClock::now(), requestSent);

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
}

// A response held by the transport (records that TLS read ahead) is read before waiting for the socket, which does not
// signal it: a rejection stops the upload that its server no longer reads, or the wait for a 100 (Continue).
TEST_F(HttpClientE2ETest, ResponseHeldByTheTransportStopsTheUpload) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, MakeFilePayload(1024));
  const test::RawServer server([](NativeHandle fd, int) {
    test::WaitReadable(fd, 5000);  // sends nothing, until the client closes the connection
  });
  for (const bool expectContinue : {false, true}) {
    SCOPED_TRACE(expectContinue ? "expect" : "upload");
    File file(tmp.filePath().string());
    ASSERT_TRUE(file);
    const test::ClientConnection socket(server.port());
    HttpClientConfig cfg;
    cfg.expectContinueTimeout = std::chrono::seconds{30};
    HttpClient client(cfg);  // destroyed before the socket that its event loop watches
    auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
    if (expectContinue) {
      req.header(http::Expect, http::h100_continue);
    }
    ScriptedFallbackTransport transport(ScriptedFallbackTransport::Mode::WriteWouldBlockResponseHeld);
    internal::ClientConnection connection(internal::ClientConnection::Type::Http11);
    bool requestSent = false;

    const auto result = connection.exchange(client, transport, socket.fd(), req,
                                            SteadyClock::now() + std::chrono::seconds{2}, requestSent);

    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->status(), http::StatusCodePayloadTooLarge);
    EXPECT_FALSE(connection.keepAlive());
  }
}

// A request whose body is a captured file must stream the file contents on the wire (the head declares
// the file's Content-Length): the server echoes back exactly the file bytes.
TEST_F(HttpClientE2ETest, PostFileBodySmall) {
  const std::string payload = MakeFilePayload(37);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/test");
  auto resp = client.request(std::move(req)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), payload);
}

// With keep-alive disabled, the 'Connection: close' header is spliced into the wire head only: the file body must still
// be streamed intact after it, and the request stays unmodified, so it can be sent again.
TEST_F(HttpClientE2ETest, PostFileBodyWithKeepAliveOff) {
  const std::string payload = MakeFilePayload(4096);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClientConfig cfg;
  cfg.keepAlive = false;
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/test");
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto resp = client.request(req).value();
    EXPECT_EQ(resp.status(), 200);
    EXPECT_EQ(resp.bodyInMemory(), payload);
    EXPECT_EQ(resp.headerValueOrEmpty(http::Connection), http::close);  // the server received the close option
  }
  EXPECT_FALSE(req.hasHeader(http::Connection));
}

// Same with in-memory bodies, inlined in the head (small) or captured (large): they must be sent intact after the
// spliced 'Connection: close' header.
TEST_F(HttpClientE2ETest, PostInMemoryBodiesWithKeepAliveOff) {
  HttpClientConfig cfg;
  cfg.keepAlive = false;
  HttpClient client(cfg);

  const std::string inlinedPayload = MakeFilePayload(17);
  auto inlinedReq = client.makeRequest(http::Method::POST, Url("/echo")).body(inlinedPayload, "application/test");
  ASSERT_TRUE(inlinedReq.hasBodyInlined());

  const std::string capturedPayload = MakeFilePayload(cfg.minCapturedBodySize * 8);
  auto capturedReq =
      client.makeRequest(http::Method::POST, Url("/echo")).body(std::string(capturedPayload), "application/test");
  ASSERT_TRUE(capturedReq.hasBodyCaptured());

  struct RequestCase {
    const HttpRequest& req;
    std::string_view payload;
  };
  for (const RequestCase& requestCase :
       {RequestCase{inlinedReq, inlinedPayload}, RequestCase{capturedReq, capturedPayload}}) {
    for (int attempt = 0; attempt < 2; ++attempt) {
      auto resp = client.request(requestCase.req).value();
      EXPECT_EQ(resp.status(), 200);
      EXPECT_EQ(resp.bodyInMemory(), requestCase.payload);
      EXPECT_EQ(resp.headerValueOrEmpty(http::Connection), http::close);
    }
    EXPECT_FALSE(requestCase.req.hasHeader(http::Connection));
  }
}

// A file larger than the 64 KiB read/write chunk must be streamed across several read + write iterations
// and reassembled intact by the server.
TEST_F(HttpClientE2ETest, PostFileBodyLargeMultiChunk) {
  const std::string payload = MakeFilePayload((256UL * 1024) + 123);  // > 64 KiB chunk, non-aligned tail
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  HttpClientConfig clientConfig;
  clientConfig.decompression.maxExpansionRatio = 10000.0;
  HttpClient client(clientConfig);
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
  auto optValue = client.request(std::move(req));
  ASSERT_TRUE(optValue.has_value());
  auto resp = std::move(optValue.value());
  EXPECT_EQ(resp.status(), 200);
  ASSERT_EQ(resp.bodyInMemory().size(), payload.size());
  EXPECT_EQ(resp.bodyInMemory(), payload);
}

// An empty file body frames as Content-Length: 0 with no body bytes on the wire.
TEST_F(HttpClientE2ETest, PostEmptyFileBody) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string_view{});
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  ASSERT_EQ(file.size(), 0U);

  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/test");
  auto resp = client.request(std::move(req)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());
}

// A file body restricted to a [offset, offset+length) sub-range must upload only that slice.
TEST_F(HttpClientE2ETest, PutFileBodyWithOffsetAndLength) {
  const std::string payload = MakeFilePayload(500);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  constexpr std::size_t kOffset = 100;
  constexpr std::size_t kLength = 250;
  HttpClient client;
  auto req = client.makeRequest(http::Method::PUT, Url("/put")).file(std::move(file), kOffset, kLength, "text/plain");
  auto resp = client.request(std::move(req)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), std::string_view(payload).substr(kOffset, kLength));
}

// A file body must survive keep-alive connection reuse: two successive file uploads on the same client
// (pooled connection) each frame and echo correctly.
TEST_F(HttpClientE2ETest, FileBodyOverKeepAliveConnection) {
  const std::string first = MakeFilePayload(80UL * 1024);   // multi-chunk
  const std::string second = MakeFilePayload(12UL * 1024);  // single-chunk
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFirst(tmpDir, first);
  test::ScopedTempFile tmpSecond(tmpDir, second);

  HttpClientConfig cfg;
  cfg.decompression.maxExpansionRatio = 10000;
  cfg.keepAlive = true;
  HttpClient client(std::move(cfg));
  {
    File file(tmpFirst.filePath().string());
    ASSERT_TRUE(file);
    auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
    auto resp = client.request(std::move(req)).value();
    EXPECT_EQ(resp.status(), 200);
    EXPECT_EQ(resp.bodyInMemory(), first);
  }
  {
    File file(tmpSecond.filePath().string());
    ASSERT_TRUE(file);
    auto req = client.makeRequest(http::Method::POST, Url("/echo")).file(std::move(file), "application/octet-stream");
    auto resp = client.request(std::move(req)).value();
    EXPECT_EQ(resp.status(), 200);
    EXPECT_EQ(resp.bodyInMemory(), second);
  }
}

TEST_F(HttpClientE2ETest, HeadConvenienceVerb) {
  HttpClient client;
  auto resp = client.head(Url("/hello")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());
  // They describe the body of a GET (RFC 9110 §9.3.2).
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/plain");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "5");
}

TEST_F(HttpClientE2ETest, ZeroIdlePoolDropsConnection) {
  HttpClientConfig cfg;
  cfg.keepAlive = true;
  cfg.maxIdleConnectionsPerHost = 0;  // never retain a connection (bucket is always "full")
  HttpClient client(cfg);
  for (int i = 0; i < 3; ++i) {
    auto resp = client.get(Url("/hello")).value();
    EXPECT_EQ(resp.status(), 200);
    EXPECT_EQ(resp.bodyInMemory(), "world");
  }
}

TEST_F(HttpClientE2ETest, BodylessPutSendsContentLengthZero) {
  HttpClient client;
  // A PUT without a body still frames correctly: the builder injects "content-length: 0".
  auto req = client.makeRequest(http::Method::PUT, Url("/put"));
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());
}

TEST_F(HttpClientE2ETest, BodylessPatchSendsContentLengthZero) {
  HttpClient client;
  // PATCH is also a body-bearing method, so an empty PATCH is framed with "content-length: 0".
  auto req = client.makeRequest(http::Method::PATCH, Url("/patch"));
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());
}

TEST_F(HttpClientE2ETest, FollowsMovedPermanently) {
  HttpClient client;
  // 301 from a GET keeps the method (no rewrite) and is followed to /hello.
  auto resp = client.get(Url("/moved-permanently")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, FollowsTemporaryRedirect) {
  HttpClient client;
  auto resp = client.get(Url("/temporary-redirect")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, FollowsPermanentRedirect) {
  HttpClient client;
  auto resp = client.get(Url("/permanent-redirect")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "world");
}

// A single client keeps only one fd registered in its event loop at a time (the connection it is currently
// driving). Alternating between two distinct keep-alive origins must swap that registration back and forth
// (drop the previous fd, add the new one) without leaking state between the two pooled connections. This
// exercises armLoop's different-fd path in both directions and guards against a stale/mismatched
// registration corrupting a later exchange.
TEST_F(HttpClientE2ETest, AlternatingOriginsSwapLoopRegistration) {
  Router router2;
  router2.setPath(http::Method::GET, "/hello",
                  [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, "planet", "text/plain"); });
  SingleHttpServer server2(HttpServerConfig{}.withPort(0).withPollInterval(std::chrono::milliseconds{20}),
                           std::move(router2));
  const uint16_t port2 = server2.port();
  server2.start();
  const std::string url2 = "http://127.0.0.1:" + std::to_string(port2) + "/hello";

  HttpClient client;  // keep-alive on by default: both origins stay pooled across the alternation
  for (int i = 0; i < 5; ++i) {
    auto respA = client.get(Url("/hello")).value();
    EXPECT_EQ(respA.status(), 200);
    EXPECT_EQ(respA.bodyInMemory(), "world");
    auto respB = client.get(url2).value();
    EXPECT_EQ(respB.status(), 200);
    EXPECT_EQ(respB.bodyInMemory(), "planet");
  }
}

// A request body large enough to overflow the kernel socket buffers forces the write path to block
// (EventOut) on the very fd it will then read the response from (EventIn). This exercises armLoop's
// same-fd re-arm branch (interest change without a full re-register) and round-trips the payload intact
// across the partial-write / event-loop pump.
TEST_F(HttpClientE2ETest, LargePostBlocksWriteThenReadsBack) {
  HttpClientConfig cfg;
  cfg.decompression.maxExpansionRatio = 1000000;
  HttpClient client(std::move(cfg));
  const std::string body(16UL << 20U, 'x');  // 16 MiB: far exceeds socket buffers, so the write must block
  auto resp = client.post(Url("/echo"), body, "application/test").value();
  EXPECT_EQ(resp.status(), 200);
  ASSERT_EQ(resp.bodyInMemory().size(), body.size());
  EXPECT_EQ(resp.bodyInMemory(), body);
}

// clearIdleConnections() over a live pool must unregister the pooled connection's fd from the event loop
// (not merely forget it), so a subsequent request registers a fresh fd cleanly rather than colliding with a
// stale registration. Covers dropIdleBucket over a still-registered pooled entry.
TEST_F(HttpClientE2ETest, ClearIdleConnectionsDropsRegisteredPooledFd) {
  HttpClient client;
  auto first = client.get(Url("/hello")).value();  // pools a keep-alive connection (its fd is registered)
  EXPECT_EQ(first.status(), 200);
  EXPECT_EQ(first.bodyInMemory(), "world");
  client.clearIdleConnections();                    // must unregister + close the pooled fd
  auto second = client.get(Url("/hello")).value();  // reconnects and re-registers a fresh fd
  EXPECT_EQ(second.status(), 200);
  EXPECT_EQ(second.bodyInMemory(), "world");
}

// --- Request-builder header injection decisions -----------------------------

// A user-supplied Host header replaces the auto-injected one and is sent verbatim (the builder emits the
// user's Host rather than deriving it from the URL authority).
TEST_F(HttpClientE2ETest, ExplicitHostHeaderSuppressesInjected) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::GET, Url("/reflect"));
  req.header("host", "custom-authority.example:1234");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.headerValueOrEmpty("echo-host"), "custom-authority.example:1234");
}

// With keep-alive off the builder would inject "connection: close"; a user-supplied Connection header
// suppresses that injection (the user's directive wins). The exchange still completes.
TEST_F(HttpClientE2ETest, ExplicitConnectionHeaderWithKeepAliveOff) {
  HttpClientConfig cfg;
  cfg.keepAlive = false;
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::GET, Url("/reflect"));
  req.header("connection", "close");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "reflect");
}

// A HEAD following a 302 keeps its method: the POST->GET rewrite for 301/302 fires only for methods that
// are neither GET nor HEAD, so a HEAD request is redirected as HEAD (body stays absent).
TEST_F(HttpClientE2ETest, HeadFollowsRedirectWithoutMethodRewrite) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::HEAD, Url("/redirect"));  // 302 -> /hello
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());  // HEAD: no body on the final response either
}

// With keep-alive idle expiry disabled (keepAliveTimeout == max()), a pooled connection is reused without the
// staleness/age check firing -- the second request rides the same connection.
TEST_F(HttpClientE2ETest, KeepAliveWithoutExpiryReusesConnection) {
  HttpClient client(HttpClientConfig{}.withKeepAliveTimeout(HttpClientConfig::Duration::max()));
  auto first = client.get(Url("/hello")).value();
  EXPECT_EQ(first.status(), http::StatusCodeOK);
  auto second = client.get(Url("/hello")).value();  // reuses the pooled connection (no expiry check)
  EXPECT_EQ(second.status(), http::StatusCodeOK);
  EXPECT_EQ(second.bodyInMemory(), "world");
}

namespace {

// A second origin (own port), answering "planet" on /hello.
test::TestServer CreateSecondOrigin() {
  test::TestServer server(HttpServerConfig{}
                              .withPort(0)
                              .withKeepAliveTimeout(std::chrono::seconds{5})
                              .withPollInterval(std::chrono::milliseconds{20}));
  server.router().setPath(http::Method::GET, "/hello", [](const HttpRequestView& req) {
    return req.makeResponse(http::StatusCodeOK, "planet", "text/plain");
  });
  return server;
}

std::string SecondOriginUrl(const test::TestServer& server) {
  return "http://127.0.0.1:" + std::to_string(server.port()) + "/hello";
}

}  // namespace

// acquireConnection only expires the pooled connections of the origin being requested. Releasing a connection
// periodically sweeps every origin, so an origin that is no longer requested does not keep its idle sockets
// (and its pool entry) forever.
TEST_F(HttpClientE2ETest, IdleSweepDropsExpiredConnectionsOfOtherOrigins) {
  test::TestServer server2 = CreateSecondOrigin();
  const std::string url2 = SecondOriginUrl(server2);

  HttpClient client(HttpClientConfig{}.withKeepAliveTimeout(std::chrono::milliseconds{100}));
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
  EXPECT_EQ(client.get(url2).value().bodyInMemory(), "planet");
  EXPECT_EQ(HttpClientTest::IdleOrigins(client), 2U);
  EXPECT_EQ(HttpClientTest::IdleConnections(client), 2U);

  std::this_thread::sleep_for(std::chrono::milliseconds{150});  // both pooled connections expire

  // Only the second origin is requested again: its release sweeps the expired connection of the first one.
  EXPECT_EQ(client.get(url2).value().bodyInMemory(), "planet");
  EXPECT_EQ(HttpClientTest::IdleOrigins(client), 1U);
  EXPECT_EQ(HttpClientTest::IdleConnections(client), 1U);

  // The first origin reconnects transparently.
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
  EXPECT_EQ(HttpClientTest::IdleConnections(client), 2U);
}

// The connections and the cached responses move with the client, which replaces those of an assigned one.
TEST_F(HttpClientE2ETest, MovedClientKeepsItsConnectionsAndCache) {
  const auto config = HttpClientConfig{}.withCache(std::chrono::minutes{1});
  test::TestServer server2 = CreateSecondOrigin();

  HttpClient client(config);
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
  HttpClient moved(std::move(client));
  EXPECT_EQ(HttpClientTest::IdleConnections(moved), 1U);
  EXPECT_EQ(HttpClientTest::CacheEntries(moved), 1U);

  HttpClient assigned(config);
  EXPECT_EQ(assigned.get(Url("/hello")).value().bodyInMemory(), "world");
  EXPECT_EQ(assigned.get(SecondOriginUrl(server2)).value().bodyInMemory(), "planet");
  assigned = std::move(moved);
  EXPECT_EQ(HttpClientTest::IdleConnections(assigned), 1U);
  EXPECT_EQ(HttpClientTest::CacheEntries(assigned), 1U);
  assigned.clearResponseCache();
  EXPECT_EQ(assigned.get(Url("/hello")).value().bodyInMemory(), "world");
  EXPECT_EQ(HttpClientTest::IdleConnections(assigned), 1U);
}

// Without idle expiry, there is no automatic sweep and releaseUnusedMemory() keeps every pooled connection.
TEST_F(HttpClientE2ETest, ReleaseUnusedMemoryWithoutExpiryKeepsPooledConnections) {
  test::TestServer server2 = CreateSecondOrigin();
  const std::string url2 = SecondOriginUrl(server2);

  HttpClient client(HttpClientConfig{}.withKeepAliveTimeout(HttpClientConfig::Duration::max()));
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
  EXPECT_EQ(client.get(url2).value().bodyInMemory(), "planet");
  client.releaseUnusedMemory();
  EXPECT_EQ(HttpClientTest::IdleOrigins(client), 2U);
  EXPECT_EQ(HttpClientTest::IdleConnections(client), 2U);
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
  EXPECT_EQ(client.get(url2).value().bodyInMemory(), "planet");
  EXPECT_EQ(HttpClientTest::IdleConnections(client), 2U);
}

// An origin whose pool entry holds no connection (here: a pool capped at 0 per host) has its entry erased.
TEST_F(HttpClientE2ETest, ReleaseUnusedMemoryErasesEmptyPoolEntries) {
  HttpClientConfig cfg;
  cfg.maxIdleConnectionsPerHost = 0;
  HttpClient client(cfg);
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
  EXPECT_EQ(HttpClientTest::IdleOrigins(client), 1U);
  EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U);
  client.releaseUnusedMemory();
  EXPECT_EQ(HttpClientTest::IdleOrigins(client), 0U);
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
}

// A large response leaves its high-water allocation in the client scratch buffers, even after small responses.
// releaseUnusedMemory() does not free them: each call at most halves a mostly unused buffer, so that calling it
// periodically bounds the memory of a long-running client without making the next requests allocate from scratch.
// It keeps the live pooled connection and leaves the responses already returned untouched. The client keeps working
// (and reusing its connection) afterwards.
TEST_F(HttpClientE2ETest, ReleaseUnusedMemoryShrinksScratchBuffers) {
  HttpClient client(HttpClientConfig{}.withDecompression(false));
  const std::string& largeBody = LargeIdentityResponseBody();
  const auto largeResponse = client.get(Url("/large-identity")).value();
  ASSERT_EQ(largeResponse.bodyInMemory(), largeBody);
  const auto smallResponse = client.get(Url("/hello")).value();
  ASSERT_EQ(smallResponse.bodyInMemory(), "world");
  const std::size_t highWater = HttpClientTest::ScratchCapacity(client);
  EXPECT_GE(highWater, largeBody.size());

  client.releaseUnusedMemory();
  const std::size_t afterOneCall = HttpClientTest::ScratchCapacity(client);
  EXPECT_LT(afterOneCall, highWater);
  EXPECT_GE(afterOneCall, highWater / 2);  // shrunk gradually, not freed
  EXPECT_EQ(HttpClientTest::IdleConnections(client), 1U);
  EXPECT_EQ(largeResponse.bodyInMemory(), largeBody);
  EXPECT_EQ(smallResponse.bodyInMemory(), "world");

  // Repeated calls (e.g. from a periodic maintenance task) converge to a small, stable capacity.
  std::size_t converged = afterOneCall;
  for (;;) {
    client.releaseUnusedMemory();
    const std::size_t capacity = HttpClientTest::ScratchCapacity(client);
    ASSERT_LE(capacity, converged);
    if (capacity == converged) {
      break;
    }
    converged = capacity;
  }
  EXPECT_LE(converged, 4UL * 1024UL);  // a few KiB at most, far below the 1 MiB high-water mark

  EXPECT_EQ(client.get(Url("/large-identity")).value().bodyInMemory(), largeBody);
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
  EXPECT_EQ(HttpClientTest::IdleConnections(client), 1U);
}

namespace {

class HttpClientCacheE2ETest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto router = ts.resetRouterAndGet();
    // GET/HEAD counter: body is the running hit count so a cached response is identifiable by its value.
    router.setPath(http::Method::GET | http::Method::HEAD, "/counter", [this](const HttpRequestView& req) {
      const int nth = _counterHits.fetch_add(1, std::memory_order_relaxed) + 1;
      return req.makeResponse(http::StatusCodeOK, std::to_string(nth));
    });
    router.setPath(http::Method::GET, "/error", [this](const HttpRequestView& req) {
      _errorHits.fetch_add(1, std::memory_order_relaxed);
      return req.makeResponse(http::StatusCodeInternalServerError, "err");
    });
    router.setPath(http::Method::GET, "/a", [this](const HttpRequestView& req) {
      _aHits.fetch_add(1, std::memory_order_relaxed);
      return req.makeResponse(http::StatusCodeOK, "a");
    });
    router.setPath(http::Method::GET, "/b", [this](const HttpRequestView& req) {
      _bHits.fetch_add(1, std::memory_order_relaxed);
      return req.makeResponse(http::StatusCodeOK, "b");
    });
    router.setPath(http::Method::POST, "/echo", [this](const HttpRequestView& req) {
      _echoHits.fetch_add(1, std::memory_order_relaxed);
      return req.makeResponse(http::StatusCodeOK, req.body(), "application/test");
    });
    // Redirects to /a, the second one to a URL long enough for the request buffer to grow.
    router.setPath(http::Method::GET, "/to-a", [this](const HttpRequestView& req) {
      _redirectHits.fetch_add(1, std::memory_order_relaxed);
      return req.makeResponse(http::StatusCodeFound).headerAddLine(http::Location, "/a");
    });
    router.setPath(http::Method::GET, "/to-a-long", [this](const HttpRequestView& req) {
      _redirectHits.fetch_add(1, std::memory_order_relaxed);
      return req.makeResponse(http::StatusCodeFound).headerAddLine(http::Location, "/a?pad=" + std::string(1024, 'x'));
    });
  }

  [[nodiscard]] static std::string Url(std::string_view path) {
    return "http://127.0.0.1:" + std::to_string(port) + std::string(path);
  }

  std::atomic<int> _counterHits{0};
  std::atomic<int> _errorHits{0};
  std::atomic<int> _aHits{0};
  std::atomic<int> _bHits{0};
  std::atomic<int> _echoHits{0};
  std::atomic<int> _redirectHits{0};
};

}  // namespace

TEST_F(HttpClientCacheE2ETest, DisabledByDefault) {
  HttpClient client;  // no cache configured
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "2");
  EXPECT_EQ(_counterHits.load(), 2);
}

TEST_F(HttpClientCacheE2ETest, CachesRepeatedGetWithinTtl) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");  // served from cache
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");
  EXPECT_EQ(_counterHits.load(), 1);
}

// The response of a request that followed a redirect is stored under the key of the request made, not under the one of
// the request rewritten by the redirect: the next requests to the first URL are served from the cache.
TEST_F(HttpClientCacheE2ETest, RedirectedRequestIsCachedUnderItsOwnKey) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  for (const std::string_view path : {"/to-a", "/to-a-long"}) {
    for (int idx = 0; idx < 3; ++idx) {
      const auto result = client.get(Url(path));
      ASSERT_TRUE(result) << path << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "a") << path;
    }
  }
  EXPECT_EQ(_redirectHits.load(), 2);
  EXPECT_EQ(_aHits.load(), 2);
  EXPECT_EQ(HttpClientTest::CacheEntries(client), 2U);
  // The target of the redirects has no entry of its own.
  EXPECT_EQ(client.get(Url("/a")).value().bodyInMemory(), "a");
  EXPECT_EQ(_aHits.load(), 3);
}

// Same when the key is a copy of the request, here with the cookies of the jar.
TEST_F(HttpClientCacheE2ETest, RedirectedRequestWithCookiesIsCachedUnderItsOwnKey) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}).withCookies());
  ASSERT_TRUE(client.cookieJar().setCookie(Url("/"), "id=1"));
  for (int idx = 0; idx < 2; ++idx) {
    EXPECT_EQ(client.get(Url("/to-a")).value().bodyInMemory(), "a");
  }
  EXPECT_EQ(_redirectHits.load(), 1);
  EXPECT_EQ(_aHits.load(), 1);
  EXPECT_EQ(HttpClientTest::CacheEntries(client), 1U);
}

// Same for a request that the caller keeps, whose own buffer is the key.
TEST_F(HttpClientCacheE2ETest, ReusedRedirectedRequestIsCachedUnderItsOwnKey) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  const HttpRequest req = client.makeRequest(http::Method::GET, Url("/to-a-long"));
  for (int idx = 0; idx < 3; ++idx) {
    const auto result = client.request(req);
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "a");
  }
  EXPECT_EQ(_redirectHits.load(), 1);
  EXPECT_EQ(_aHits.load(), 1);
  EXPECT_EQ(HttpClientTest::CacheEntries(client), 1U);
}

TEST_F(HttpClientCacheE2ETest, RefetchesAfterTtlExpiry) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::milliseconds{50}));
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");  // still fresh -> cached
  std::this_thread::sleep_for(client.config().cache.refreshPeriod + std::chrono::milliseconds{1});  // exceed the TTL
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "2");  // stale -> refreshed
  EXPECT_EQ(_counterHits.load(), 2);
}

TEST_F(HttpClientCacheE2ETest, CachesForeverWithMaxDuration) {
  HttpClient client(HttpClientConfig{}.withCache(HttpClientConfig::Duration::max()));
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");
  std::this_thread::sleep_for(std::chrono::milliseconds{10});
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");  // never expires
  std::this_thread::sleep_for(std::chrono::milliseconds{10});
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");  // never expires
  EXPECT_EQ(_counterHits.load(), 1);
}

TEST_F(HttpClientCacheE2ETest, CacheShouldBeDisabledForTooLargeRequests) {
  static constexpr std::size_t kLargeBodySize = 1UL << 10U;
  HttpClient client(
      HttpClientConfig{}.withCache(HttpClientConfig::Duration::max()).withCacheMaxRequestSize(kLargeBodySize));
  auto largeRequest = client.makeRequest(http::Method::GET, Url("/a"));

  EXPECT_EQ(client.request(largeRequest).value().bodyInMemory(), "a");
  EXPECT_EQ(client.request(largeRequest).value().bodyInMemory(), "a");

  EXPECT_EQ(_aHits.load(), 1);  // cache should be working for small requests

  std::string largeBody(kLargeBodySize, 'a');
  largeRequest.body(largeBody);

  EXPECT_EQ(client.request(largeRequest).value().bodyInMemory(), "a");
  EXPECT_EQ(_aHits.load(), 2);
  EXPECT_EQ(client.request(largeRequest).value().bodyInMemory(), "a");
  EXPECT_EQ(_aHits.load(), 3);  // cache should not store large requests
}

TEST_F(HttpClientCacheE2ETest, NonSuccessResponsesNotCached) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  EXPECT_EQ(client.get(Url("/error")).value().status(), http::StatusCodeInternalServerError);
  EXPECT_EQ(client.get(Url("/error")).value().status(), http::StatusCodeInternalServerError);
  EXPECT_EQ(_errorHits.load(), 2);  // a 500 is never stored, so every request hits the server
}

TEST_F(HttpClientCacheE2ETest, TransportErrorIsNotCached) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  // Port 1 is never listening (privileged, unbound): the eligible GET fails at connect, so the error result
  // is never stored -- a second attempt fails identically rather than being served a cached error.
  static constexpr std::string_view kUnreachable = "http://127.0.0.1:1/counter";
  EXPECT_FALSE(client.get(kUnreachable).has_value());
  EXPECT_FALSE(client.get(kUnreachable).has_value());
}

TEST_F(HttpClientCacheE2ETest, LvalueTransportErrorAndNonSuccessAreNotCached) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  const auto unreachable = client.makeRequest(http::Method::GET, "http://127.0.0.1:1/counter");
  EXPECT_FALSE(client.request(unreachable));

  const auto error = client.makeRequest(http::Method::GET, Url("/error"));
  EXPECT_EQ(client.request(error).value().status(), 500);
  EXPECT_EQ(client.request(error).value().status(), 500);
  EXPECT_EQ(_errorHits.load(), 2);
}

TEST_F(HttpClientCacheE2ETest, PostIsNotEligible) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  EXPECT_EQ(client.post(Url("/echo"), "x", "text/plain").value().bodyInMemory(), "x");
  EXPECT_EQ(client.post(Url("/echo"), "x", "text/plain").value().bodyInMemory(), "x");
  EXPECT_EQ(_echoHits.load(), 2);  // POST is not a cacheable method (default GET|HEAD)
}

TEST_F(HttpClientCacheE2ETest, HeadCachedSeparatelyFromGet) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");  // fetch #1
  EXPECT_EQ(client.head(Url("/counter")).value().status(), 200);       // fetch #2 (distinct method key)
  EXPECT_EQ(_counterHits.load(), 2);
  // Both are now cached; repeats contact no server.
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");
  (void)client.head(Url("/counter")).value();
  EXPECT_EQ(_counterHits.load(), 2);
}

TEST_F(HttpClientCacheE2ETest, DistinctRequestHeadersAreDistinctEntries) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  auto reqA = client.makeRequest(http::Method::GET, Url("/counter"));
  reqA.header("x-tenant", "a");
  auto reqB = client.makeRequest(http::Method::GET, Url("/counter"));
  reqB.header("x-tenant", "b");

  EXPECT_EQ(client.request(reqA).value().bodyInMemory(), "1");
  EXPECT_EQ(client.request(reqB).value().bodyInMemory(), "2");  // different header -> different key
  EXPECT_EQ(client.request(reqA).value().bodyInMemory(), "1");  // reqA served from cache
  EXPECT_EQ(client.request(reqB).value().bodyInMemory(), "2");  // reqB served from cache
  EXPECT_EQ(_counterHits.load(), 2);
}

TEST_F(HttpClientCacheE2ETest, CapturedRequestBodyParticipatesInCacheKey) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  auto req = client.makeRequest(http::Method::GET, Url("/counter"));
  req.body(std::string(128, 'b'), "application/octet-stream");

  EXPECT_EQ(client.request(req).value().bodyInMemory(), "1");
  EXPECT_EQ(client.request(req).value().bodyInMemory(), "1");
  EXPECT_EQ(_counterHits.load(), 1);
}

TEST_F(HttpClientCacheE2ETest, FileRequestBodyParticipatesInCacheKey) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile firstFile(tmpDir, "first");
  test::ScopedTempFile secondFile(tmpDir, "other");  // Same length, distinct path and content.

  File first(firstFile.filePath().string());
  File firstAgain(firstFile.filePath().string());
  File second(secondFile.filePath().string());
  ASSERT_TRUE(first);
  ASSERT_TRUE(firstAgain);
  ASSERT_TRUE(second);

  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  auto firstRequest = client.makeRequest(http::Method::GET, Url("/counter"));
  firstRequest.file(std::move(first));

  auto samePathRequest = client.makeRequest(http::Method::GET, Url("/counter"));
  samePathRequest.file(std::move(firstAgain));

  auto differentPathRequest = client.makeRequest(http::Method::GET, Url("/counter"));
  differentPathRequest.file(std::move(second));

  EXPECT_EQ(client.request(firstRequest).value().bodyInMemory(), "1");
  EXPECT_EQ(client.request(samePathRequest).value().bodyInMemory(), "1");  // Same path -> cache hit.
  EXPECT_EQ(client.request(differentPathRequest).value().bodyInMemory(), "2");
  EXPECT_EQ(client.request(differentPathRequest).value().bodyInMemory(), "2");  // Same path -> cache hit.
  EXPECT_EQ(_counterHits.load(), 2);
}

TEST_F(HttpClientCacheE2ETest, FileRequestBodySharesCacheEntryLimitWithInlineBody) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile file(tmpDir, "file");
  File fileBody(file.filePath().string());
  ASSERT_TRUE(fileBody);

  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}).withCacheMaxEntries(1));
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");  // Caches the inline request.

  auto fileRequest = client.makeRequest(http::Method::GET, Url("/counter"));
  fileRequest.file(std::move(fileBody));
  EXPECT_EQ(client.request(fileRequest).value().bodyInMemory(), "2");  // Caches the file request, evicting inline.
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "3");  // Inline request was evicted.
  EXPECT_EQ(_counterHits.load(), 3);
}

TEST_F(HttpClientCacheE2ETest, ClearResponseCacheForcesRefetch) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}));
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");
  client.clearResponseCache();
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "2");  // cache emptied -> refetch
  EXPECT_EQ(_counterHits.load(), 2);
}

TEST_F(HttpClientCacheE2ETest, ReleaseUnusedMemoryPrunesOnlyExpiredEntries) {
  const test::TimeSkip timeSkip;
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::milliseconds{500}));
  EXPECT_EQ(client.get(Url("/a")).value().bodyInMemory(), "a");
  test::TimeSkip::Advance(std::chrono::milliseconds{600});       // /a expires
  EXPECT_EQ(client.get(Url("/b")).value().bodyInMemory(), "b");  // fresh
  EXPECT_EQ(HttpClientTest::CacheEntries(client), 2U);
  client.releaseUnusedMemory();
  EXPECT_EQ(HttpClientTest::CacheEntries(client), 1U);
  EXPECT_EQ(client.get(Url("/b")).value().bodyInMemory(), "b");  // still served from the cache
  EXPECT_EQ(_bHits.load(), 1);
  EXPECT_EQ(client.get(Url("/a")).value().bodyInMemory(), "a");  // pruned -> refetch
  EXPECT_EQ(_aHits.load(), 2);
}

TEST_F(HttpClientCacheE2ETest, MaxEntriesEvictsLeastRecentlyRefreshed) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}).withCacheMaxEntries(1));
  EXPECT_EQ(client.get(Url("/a")).value().bodyInMemory(), "a");  // caches /a
  EXPECT_EQ(client.get(Url("/b")).value().bodyInMemory(), "b");  // caches /b, evicts /a (capacity 1)
  EXPECT_EQ(client.get(Url("/a")).value().bodyInMemory(), "a");  // /a was evicted -> refetch
  EXPECT_EQ(_aHits.load(), 2);
  EXPECT_EQ(_bHits.load(), 1);
}

TEST_F(HttpClientCacheE2ETest, ExpiredEntriesPrunedWhenFull) {
  const test::TimeSkip timeSkip;
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::milliseconds{150}).withCacheMaxEntries(2));
  (void)client.get(Url("/a")).value();
  (void)client.get(Url("/b")).value();                      // cache now full (2 entries)
  test::TimeSkip::Advance(std::chrono::milliseconds{200});  // both entries expire
  (void)client.get(Url("/counter")).value();                // full -> prune drops both expired, then inserts /counter
  // /a and /b were pruned, so re-requesting /a hits the server again.
  (void)client.get(Url("/a")).value();
  EXPECT_EQ(_aHits.load(), 2);
}

TEST_F(HttpClientCacheE2ETest, RestrictingCacheMethodsToGetLeavesHeadUncached) {
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{30}).withCacheMethods(http::Method::GET));
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");  // GET is cached
  EXPECT_EQ(_counterHits.load(), 1);
  (void)client.head(Url("/counter")).value();  // HEAD not eligible -> refetch (#2)
  (void)client.head(Url("/counter")).value();  // -> refetch (#3)
  EXPECT_EQ(_counterHits.load(), 3);
}

TEST_F(HttpClientCacheE2ETest, PeriodicPruneKeepsServingHits) {
  // Drive enough cache hits (>= the internal prune interval of 256) to trigger the amortized expiry sweep,
  // and confirm it never evicts a still-fresh entry.
  HttpClient client(HttpClientConfig{}.withCache(std::chrono::seconds{60}));
  EXPECT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");  // one network fetch
  for (int i = 0; i < 300; ++i) {
    ASSERT_EQ(client.get(Url("/counter")).value().bodyInMemory(), "1");  // all cache hits
  }
  EXPECT_EQ(_counterHits.load(), 1);
}

namespace {

// Number of header lines of 'resp' named 'name'.
std::size_t NbHeaderLines(const HttpResponse& resp, std::string_view name) {
  return static_cast<std::size_t>(
      std::ranges::count_if(resp.headers(), [name](const auto& header) { return header.name == name; }));
}

class HttpClientCompressionE2E : public ::testing::Test {
 protected:
  void SetUp() override {
    auto router = ts.resetRouterAndGet();
    // Echoes the (already server-decompressed) request body verbatim.
    router.setPath(http::Method::POST, "/echo", [](const HttpRequestView& req) {
      return HttpResponse(http::StatusCodeOK, req.body(), "text/plain");
    });
    // Returns the size of the (server-decompressed) request body, as a tiny uncompressed response.
    router.setPath(http::Method::POST, "/size", [](const HttpRequestView& req) {
      return HttpResponse(http::StatusCodeOK, std::to_string(req.body().size()), "text/plain");
    });
    // Returns the Content-Encoding of the request body the server decompressed (empty if it was not compressed).
    router.setPath(http::Method::POST, "/original-encoding", [](const HttpRequestView& req) {
      return HttpResponse(http::StatusCodeOK, req.headerValueOrEmpty(http::OriginalEncodingHeaderName), "text/plain");
    });
    // Returns the Accept-Encoding header the server received (to observe what the client advertised).
    router.setPath(http::Method::GET, "/accept-encoding", [](const HttpRequestView& req) {
      return HttpResponse(http::StatusCodeOK, req.headerValueOrEmpty("accept-encoding"), "text/plain");
    });
    // A large, highly compressible blob so the server compresses the response.
    router.setPath(http::Method::GET, "/blob",
                   [this](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, _blob, "text/plain"); });

    ts.postConfigUpdate([](HttpServerConfig& cfg) {
      cfg.compression.minBytes = 16;  // compress even small response bodies
      cfg.compression.maxCompressRatio = 0.9F;
    });
  }

  [[nodiscard]] static std::string Url(std::string_view path) {
    return "http://127.0.0.1:" + std::to_string(port) + std::string(path);
  }

  std::string _blob = test::MakePatternedPayload(64UL * 1024UL);
};

}  // namespace

// --- Response decompression -------------------------------------------------

TEST_F(HttpClientCompressionE2E, AutoDecompressesResponseByDefault) {
  HttpClient client;  // decompression on by default; auto-advertises Accept-Encoding
  auto resp = client.get(Url("/blob")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), _blob);                             // transparently decoded
  EXPECT_TRUE(resp.headerValueOrEmpty("content-encoding").empty());  // header dropped after decode
  if (test::SupportedEncodings().empty()) {
    EXPECT_FALSE(resp.headerValue(http::OriginalEncodingHeaderName));  // sent as is
    return;
  }
  // The coding chosen by the server, and the size of the body it sent.
  EXPECT_FALSE(resp.headerValueOrEmpty(http::OriginalEncodingHeaderName).empty());
  EXPECT_EQ(NbHeaderLines(resp, http::OriginalEncodedLengthHeaderName), 1U);
  const std::string_view encodedLengthStr = resp.headerValueOrEmpty(http::OriginalEncodedLengthHeaderName);
  std::size_t encodedLength = 0;
  EXPECT_EQ(
      std::from_chars(encodedLengthStr.data(), encodedLengthStr.data() + encodedLengthStr.size(), encodedLength).ec,
      std::errc{});
  EXPECT_GT(encodedLength, 0U);
  EXPECT_LT(encodedLength, _blob.size());

  // A sink receives the same head, its Content-Length giving the size of the coded body in advance.
  test::CollectingBodySink sink;
  const auto streamed = client.get(Url("/blob"), sink);
  ASSERT_TRUE(streamed) << ErrcToStr(streamed.error());
  EXPECT_EQ(sink.body, _blob);
  EXPECT_EQ(sink.originalEncoding, resp.headerValueOrEmpty(http::OriginalEncodingHeaderName));
  EXPECT_EQ(sink.originalEncodedLength, resp.headerValueOrEmpty(http::OriginalEncodedLengthHeaderName));
  EXPECT_EQ(NbHeaderLines(*streamed, http::OriginalEncodedLengthHeaderName), 1U);
}

// The decompression scratch buffers are shrunk too, and decoding keeps working afterwards.
TEST_F(HttpClientCompressionE2E, ReleaseUnusedMemoryShrinksDecompressionBuffers) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  HttpClient client;
  EXPECT_EQ(client.get(Url("/blob")).value().bodyInMemory(), _blob);
  const std::size_t highWater = HttpClientTest::ScratchCapacity(client);
  EXPECT_GT(highWater, 0U);
  client.releaseUnusedMemory();
  EXPECT_LT(HttpClientTest::ScratchCapacity(client), highWater);
  EXPECT_GE(HttpClientTest::ScratchCapacity(client), highWater / 2);
  EXPECT_EQ(client.get(Url("/blob")).value().bodyInMemory(), _blob);
}

TEST_F(HttpClientCompressionE2E, DisabledDecompressionLeavesBodyEncoded) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  HttpClientConfig cfg;
  cfg.withDecompression(false).withDefaultAcceptEncoding("gzip, br, zstd, deflate");
  HttpClient client(cfg);
  auto resp = client.get(Url("/blob")).value();
  ASSERT_EQ(resp.status(), 200);
  // Pass-through: the server compressed it, the client did not decode it.
  ASSERT_LT(resp.bodyInMemory().size(), _blob.size());
  EXPECT_NE(resp.bodyInMemory(), _blob);
  EXPECT_FALSE(resp.headerValueOrEmpty("content-encoding").empty());
  // The head stays as received.
  EXPECT_FALSE(resp.headerValue(http::OriginalEncodingHeaderName));
  EXPECT_FALSE(resp.headerValue(http::OriginalEncodedLengthHeaderName));
}

// --- Accept-Encoding advertising -------------------------------------------

TEST_F(HttpClientCompressionE2E, AutoAdvertisesSupportedEncodings) {
  HttpClient client;
  auto resp = client.get(Url("/accept-encoding")).value();
  EXPECT_EQ(resp.status(), 200);
  if (test::SupportedEncodings().empty()) {
    EXPECT_TRUE(resp.bodyInMemory().empty());
  } else {
    EXPECT_FALSE(resp.bodyInMemory().empty());  // advertised the codecs we can decode
  }
}

TEST_F(HttpClientCompressionE2E, ExplicitAcceptEncodingOverridesAutoAdvertise) {
  HttpClientConfig cfg;
  cfg.withDefaultAcceptEncoding("identity");
  HttpClient client(cfg);
  auto resp = client.get(Url("/accept-encoding")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "identity");
}

TEST_F(HttpClientCompressionE2E, GlobalAcceptEncodingSuppressesAutomaticHeader) {
  HttpClientConfig cfg;
  cfg.addGlobalHeader({"AcCePt-EnCoDiNg", "identity"});
  HttpClient client(cfg);

  auto resp = client.get(Url("/accept-encoding")).value();

  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "identity");
}

TEST_F(HttpClientCompressionE2E, DisabledDecompressionDoesNotAdvertise) {
  HttpClientConfig cfg;
  cfg.withDecompression(false);  // and no explicit defaultAcceptEncoding
  HttpClient client(cfg);
  auto resp = client.get(Url("/accept-encoding")).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_TRUE(resp.bodyInMemory().empty());  // nothing advertised
}

// --- Request compression ----------------------------------------------------

TEST_F(HttpClientCompressionE2E, CompressesLargeRequestBody) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  HttpClientConfig cfg;
  cfg.withRequestCompression(true);
  cfg.requestCompression.codec.minBytes = 16;
  HttpClient client(cfg);

  const std::string payload = test::MakePatternedPayload(48UL * 1024UL);
  // The server decompresses the request body; /size echoes the decompressed length back.
  auto resp = client.post(Url("/size"), payload, "text/plain").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), std::to_string(payload.size()));

  // And a full content echo round-trips byte-for-byte.
  auto echo = client.post(Url("/echo"), payload, "text/plain").value();
  EXPECT_EQ(echo.status(), 200);
  EXPECT_EQ(echo.bodyInMemory(), payload);
}

// A moderately compressible body of a few compression chunks (256 KiB of digits, compressed to about half its size) is
// compressed with the default ratio limit (0.6), whatever the encoding.
TEST_F(HttpClientCompressionE2E, CompressesMidSizeModeratelyCompressibleRequestBody) {
  const std::string payload = test::MakeDigitsPayload(256UL * 1024UL);
  for (const Encoding enc : test::SupportedEncodings()) {
    HttpClientConfig cfg;
    cfg.withRequestCompression(enc);
    HttpClient client(cfg);
    auto resp = client.post(Url("/original-encoding"), payload, "text/plain").value();
    EXPECT_EQ(resp.status(), 200) << GetEncodingStr(enc);
    EXPECT_EQ(resp.bodyInMemory(), GetEncodingStr(enc));
  }
}

// A directly compressed request body of a few MiB of incompressible data reaches the server whole whatever the
// encoding: brotli and zstd write their output in bursts larger than the room given at first. The same body appended in
// pieces is compressed when the request is sent, or sent as is when it does not shrink enough.
TEST_F(HttpClientCompressionE2E, LargeIncompressibleRequestBodies) {
  static constexpr std::size_t kPieceSize = 64UL << 10U;
  static constexpr std::size_t kNbPieces = 40;
  const RawChars payload = test::MakeRandomPayload(kPieceSize * kNbPieces);
  for (const Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    HttpClientConfig cfg;
    cfg.withRequestCompression(enc);
    HttpClient client(cfg);
    auto direct = client.makeRequest(http::Method::POST, Url("/echo"));
    direct.body(std::string_view(payload));
    ASSERT_EQ(direct.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));  // directly compressed
    auto appended = client.makeRequest(http::Method::POST, Url("/echo"));
    for (std::size_t pos = 0; pos < payload.size(); pos += kPieceSize) {
      appended.bodyAppend(std::string_view(payload.data() + pos, kPieceSize));
    }
    ASSERT_FALSE(appended.hasHeader(http::ContentEncoding));
    for (const HttpRequest* pReq : {&direct, &appended}) {
      const auto echo = client.request(*pReq).value();
      EXPECT_EQ(echo.status(), 200);
      EXPECT_TRUE(echo.bodyInMemory() == std::string_view(payload));
    }
  }
}

// The requests of a client share its encoders: several requests built before being sent, kept or moved, each reach the
// server with their own body, sent again and again, also when more is appended to it in between.
TEST_F(HttpClientCompressionE2E, RequestsBuiltTogetherKeepTheirOwnBody) {
  const std::string digits = test::MakeDigitsPayload(20000);
  const std::string payloadA = "A" + digits.substr(0, 8192);
  const std::string payloadB = "B" + digits.substr(8192, 5000);
  for (const Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    HttpClientConfig cfg;
    cfg.withRequestCompression(enc);
    HttpClient client(cfg);
    auto reqA = client.makeRequest(http::Method::POST, Url("/echo")).body(payloadA);
    auto reqB = client.makeRequest(http::Method::POST, Url("/echo")).body(payloadB);
    ASSERT_EQ(reqA.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    for (int idx = 0; idx < 2; ++idx) {
      EXPECT_EQ(client.request(reqA).value().bodyInMemory(), payloadA);
      EXPECT_EQ(client.request(reqB).value().bodyInMemory(), payloadB);
    }
    reqA.bodyAppend("more");
    EXPECT_EQ(client.request(reqB).value().bodyInMemory(), payloadB);
    EXPECT_EQ(client.request(reqA).value().bodyInMemory(), payloadA + "more");
    auto reqC = client.makeRequest(http::Method::POST, Url("/echo")).body(payloadA);
    EXPECT_EQ(client.request(std::move(reqB)).value().bodyInMemory(), payloadB);
    EXPECT_EQ(client.request(std::move(reqC)).value().bodyInMemory(), payloadA);
  }
}

// The body of a request that the caller keeps is compressed in a copy, when it is captured (it is then not compressed
// as it is set), and the same request is sent again.
TEST_F(HttpClientCompressionE2E, ReusedRequestWithACapturedBodyIsCompressedInACopy) {
  const std::string payload = test::MakeDigitsPayload(64UL << 10U);
  for (const Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    HttpClientConfig cfg;
    cfg.withRequestCompression(enc);
    HttpClient client(cfg);
    const HttpRequest req =
        client.makeRequest(http::Method::POST, Url("/original-encoding"), std::string(payload), "text/plain");
    for (int idx = 0; idx < 2; ++idx) {
      const auto resp = client.request(req).value();
      EXPECT_EQ(resp.status(), 200);
      EXPECT_EQ(resp.bodyInMemory(), GetEncodingStr(enc));
      EXPECT_FALSE(req.hasHeader(http::ContentEncoding));
      EXPECT_EQ(req.bodyInMemory(), payload);
    }
  }
}

TEST_F(HttpClientCompressionE2E, IncompressibleRequestBodyFallsBackToPlain) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  HttpClientConfig cfg;
  cfg.withRequestCompression(true);
  cfg.requestCompression.codec.minBytes = 16;
  HttpClient client(cfg);

  const RawChars random = test::MakeRandomPayload(8192);
  const std::string payload(random.data(), random.size());
  // Compression is not beneficial -> sent uncompressed, server still receives it intact.
  auto resp = client.post(Url("/size"), payload, "application/octet-stream").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), std::to_string(payload.size()));
}

TEST_F(HttpClientCompressionE2E, SmallRequestBodyBelowThresholdIsNotCompressed) {
  HttpClientConfig cfg;
  cfg.withRequestCompression(true);  // default minBytes (1024) keeps tiny bodies uncompressed
  HttpClient client(cfg);
  auto resp = client.post(Url("/echo"), "tiny", "text/plain").value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "tiny");
}

// A bodyless request (GET) with request compression enabled short-circuits the compression path on the
// empty-body guard -- no Content-Encoding is emitted and the request is sent as-is.
TEST_F(HttpClientCompressionE2E, RequestCompressionSkippedForBodylessGet) {
  HttpClientConfig cfg;
  cfg.withRequestCompression(true);
  cfg.requestCompression.codec.minBytes = 1;  // aggressive threshold: only the empty body prevents compression
  HttpClient client(cfg);
  auto resp = client.get(Url("/accept-encoding")).value();
  EXPECT_EQ(resp.status(), 200);
}

// --- Captured vs scattered request write ------------------------------------

TEST_F(HttpClientCompressionE2E, CapturedAndScatteredBodiesBothRoundTrip) {
  HttpClientConfig cfg;
  cfg.withMinCapturedBodySize(1024);  // small bodies captured, large ones scattered
  HttpClient client(cfg);

  auto smallResp = client.post(Url("/echo"), "captured-body", "text/plain").value();  // <= threshold => single write
  EXPECT_EQ(smallResp.bodyInMemory(), "captured-body");

  const std::string big(4096, 'x');  // > threshold => scatter write
  auto largeResp = client.post(Url("/echo"), big, "text/plain").value();
  EXPECT_EQ(largeResp.bodyInMemory(), big);
}

// --- Per-encoding request compression --------------------------------------

TEST_F(HttpClientCompressionE2E, EachSupportedEncodingForRequestBody) {
  const std::string payload = test::MakePatternedPayload(32UL * 1024UL);
  for (const Encoding enc : test::SupportedEncodings()) {
    HttpClientConfig cfg;
    cfg.withRequestCompression(enc);
    cfg.requestCompression.codec.minBytes = 16;
    HttpClient client(cfg);
    auto resp = client.post(Url("/echo"), payload, "text/plain").value();
    EXPECT_EQ(resp.status(), 200) << GetEncodingStr(enc);
    EXPECT_EQ(resp.bodyInMemory(), payload) << GetEncodingStr(enc);
  }
}

TEST(HttpClientErrcTest, EveryCodeHasNonEmptyDescription) {
  constexpr HttpClientErrc kAll[]{
      HttpClientErrc::invalidUrl,        HttpClientErrc::connectFailed,       HttpClientErrc::tlsError,
      HttpClientErrc::timeout,           HttpClientErrc::writeError,          HttpClientErrc::connectionClosed,
      HttpClientErrc::malformedResponse, HttpClientErrc::protocolUnsupported, HttpClientErrc::proxyError,
      HttpClientErrc::ioError,           HttpClientErrc::responseTooLarge,    HttpClientErrc::aborted,
      HttpClientErrc::addressBlocked,
  };
  for (const HttpClientErrc errc : kAll) {
    EXPECT_FALSE(ErrcToStr(errc).empty()) << static_cast<int>(errc);
  }
}

TEST(HttpClientErrcTest, DescriptionsAreStable) {
  EXPECT_EQ(ErrcToStr(HttpClientErrc::invalidUrl), "malformed or unsupported URL");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::connectFailed), "connection failed");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::tlsError), "TLS handshake failed");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::timeout), "operation timed out");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::writeError), "transport write failed");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::connectionClosed), "connection closed before a complete response was received");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::malformedResponse), "malformed response");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::protocolUnsupported), "negotiated application protocol is not supported");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::proxyError), "forward proxy failed to establish the CONNECT tunnel");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::ioError), "internal I/O error");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::responseTooLarge), "response too large");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::aborted), "transfer aborted by the response body sink");
  EXPECT_EQ(ErrcToStr(HttpClientErrc::addressBlocked), "server address less public than the request may reach");
}

// The "unknown" fallback guards against an out-of-range value (e.g. from a future enum extension or a
// corrupted cast) without throwing.
TEST(HttpClientErrcTest, UnknownCodeFallsBack) {
  EXPECT_EQ(ErrcToStr(std::bit_cast<HttpClientErrc>(uint8_t{0xFF})), "unknown error");
}

// --- Request trailers -------------------------------------------------------
// Trailers on an HTTP request are rare but valid (RFC 7230 section 4.1.2): they ride after a chunked body.
// The client transforms the request to Transfer-Encoding: chunked when a trailer is attached (after the
// body). The server parses them and the /trailer-echo route reflects them back so we can observe them.

namespace {

class HttpClientTrailerE2ETest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto router = ts.resetRouterAndGet();
    // Reflect the received body and trailers: the response body is the decoded request body; the observed
    // trailer values and count are echoed as response headers.
    router.setPath(http::Method::POST | http::Method::PUT, "/trailer-echo", [](const HttpRequestView& req) {
      auto resp = req.makeResponse(http::StatusCodeOK, req.body(), "text/plain");
      resp.header("echo-checksum", req.trailerValueOrEmpty("x-checksum"));
      resp.header("echo-signature", req.trailerValueOrEmpty("x-signature"));
      resp.header("echo-trailer-count", req.trailers().size());
      resp.header("echo-connection", req.headerValueOrEmpty(http::Connection));
      return resp;
    });
  }

  [[nodiscard]] static std::string Url(std::string_view path) {
    return "http://127.0.0.1:" + std::to_string(port) + std::string(path);
  }
};

}  // namespace

// A single request trailer rides after the (chunked) body and is surfaced to the server handler.
TEST_F(HttpClientTrailerE2ETest, SendsSingleRequestTrailer) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/trailer-echo"));
  req.body("payload-data", "text/plain").trailerAddLine("x-checksum", "abc123");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "payload-data");  // body round-trips through chunked framing
  EXPECT_EQ(resp.headerValueOrEmpty("echo-checksum"), "abc123");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-trailer-count"), "1");
}

// Multiple trailers are all delivered after the chunked body.
TEST_F(HttpClientTrailerE2ETest, SendsMultipleRequestTrailers) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::PUT, Url("/trailer-echo"));
  req.body("second-payload", "text/plain")
      .trailerAddLine("x-checksum", "deadbeef")
      .trailerAddLine("x-signature", "sig-42");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), "second-payload");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-checksum"), "deadbeef");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-signature"), "sig-42");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-trailer-count"), "2");
}

TEST_F(HttpClientTrailerE2ETest, SendsLargeCapturedBodyWithTrailer) {
  HttpClientConfig cfg;
  cfg.minCapturedBodySize = 0;
  cfg.decompression.maxExpansionRatio = 1000000;
  HttpClient client(cfg);
  const std::string payload(1UL << 20U, 'x');
  auto req = client.makeRequest(http::Method::POST, Url("/trailer-echo"));
  req.body(std::string(payload), "text/plain").trailerAddLine("x-checksum", "large-body");

  const auto resp = client.request(std::move(req)).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.bodyInMemory(), payload);
  EXPECT_EQ(resp.headerValueOrEmpty("echo-checksum"), "large-body");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-trailer-count"), "1");
}

// RFC 9112 section 9.6: with keep-alive disabled, a request with trailers carries 'Connection: close' once, written by
// the serialization of its chunked wire copy, with an inlined (small) or a captured (large) body.
TEST_F(HttpClientTrailerE2ETest, KeepAliveOffSendsConnectionClose) {
  for (const std::size_t bodySize : {std::size_t{16}, std::size_t{64} * 1024}) {
    HttpClientConfig cfg;
    cfg.keepAlive = false;
    cfg.minCapturedBodySize = 1024;
    cfg.withDefaultAcceptEncoding("identity");  // the echoed body, a repeated byte, would exceed maxExpansionRatio
    HttpClient client(cfg);
    const std::string payload(bodySize, 'x');
    auto req = client.makeRequest(http::Method::POST, Url("/trailer-echo"));
    req.body(payload, "text/plain").trailerAddLine("x-checksum", "abc123");
    const auto resp = client.request(req).value();
    EXPECT_EQ(resp.status(), 200);
    EXPECT_EQ(resp.headerValueOrEmpty("echo-connection"), "close") << bodySize;
    EXPECT_EQ(resp.headerValueOrEmpty("echo-checksum"), "abc123") << bodySize;
    EXPECT_EQ(resp.bodyInMemory(), payload) << bodySize;
    EXPECT_FALSE(req.hasHeader(http::Connection));  // the header is added to the wire only
  }
}

// The chunked+trailer request must be fully framed so the connection stays reusable: a plain request right
// after a trailered one (on the same client) must frame and parse cleanly, whether or not the connection is
// pooled. Also guards against request trailers leaking into the next request's server-side view.
TEST_F(HttpClientTrailerE2ETest, ReusableAfterTraileredRequest) {
  for (const bool keepAlive : {true, false}) {
    HttpClientConfig cfg;
    cfg.keepAlive = keepAlive;
    HttpClient client(cfg);
    auto first = client.makeRequest(http::Method::POST, Url("/trailer-echo"));
    first.body("with-trailer", "text/plain").trailerAddLine("x-checksum", "c1");
    auto r1 = client.request(first).value();
    EXPECT_EQ(r1.status(), 200);
    EXPECT_EQ(r1.headerValueOrEmpty("echo-checksum"), "c1") << "keepAlive=" << keepAlive;

    // A second, trailerless request frames as a normal Content-Length body and carries no trailers.
    auto r2 = client.post(Url("/trailer-echo"), "no-trailer", "text/plain").value();
    EXPECT_EQ(r2.status(), 200);
    EXPECT_EQ(r2.bodyInMemory(), "no-trailer") << "keepAlive=" << keepAlive;
    EXPECT_EQ(r2.headerValueOrEmpty("echo-trailer-count"), "0") << "keepAlive=" << keepAlive;
  }
}

// A trailer with an empty value is still transmitted (present with an empty value, distinct from absent).
TEST_F(HttpClientTrailerE2ETest, TrailerWithEmptyValue) {
  HttpClient client;
  auto req = client.makeRequest(http::Method::POST, Url("/trailer-echo"));
  req.body("body", "text/plain").trailerAddLine("x-checksum", "");
  auto resp = client.request(req).value();
  EXPECT_EQ(resp.status(), 200);
  EXPECT_EQ(resp.headerValueOrEmpty("echo-trailer-count"), "1");
  EXPECT_EQ(resp.headerValueOrEmpty("echo-checksum"), "");
}

namespace {

// Read and discard what the client sends until it closes the connection (or `timeoutMs` without data). Closing a socket
// with unread received bytes would reset the connection, discarding the response the client did not read yet.
void DrainUntilClosed(NativeHandle fd, int timeoutMs) {
  char tmp[4096];
  while (WaitReadable(fd, timeoutMs) && ::recv(fd, tmp, static_cast<int>(sizeof(tmp)), 0) > 0) {
  }
}

void SendAll(NativeHandle fd, std::string_view data) {
  std::size_t off = 0;
  while (off < data.size()) {
    const int64_t sz = SafeSend(fd, data.data() + off, data.size() - off);
    if (sz <= 0) {
      return;
    }
    off += static_cast<std::size_t>(sz);
  }
}

// Blocking connect to 127.0.0.1:port (aeronet servers bind IPv4 loopback). Returns kInvalidHandle on error.
NativeHandle ConnectLoopbackV4(uint16_t loopbackPort) {
  const NativeHandle fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd == kInvalidHandle) {
    return kInvalidHandle;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(loopbackPort);
  if (!SetNoSigPipe(fd) || ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    CloseNativeHandle(fd);
    return kInvalidHandle;
  }
  return fd;
}

// Extract the port from a "CONNECT host:port ..." request line (tests only ever tunnel to host:port).
uint16_t ParseConnectPort(std::string_view head) {
  const auto sp1 = head.find(' ');
  const auto sp2 = head.find(' ', sp1 + 1);
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
    return 0;
  }
  const std::string_view authority = head.substr(sp1 + 1, sp2 - sp1 - 1);
  const auto colon = authority.rfind(':');
  if (colon == std::string_view::npos) {
    return 0;
  }
  uint16_t connectPort = 0;
  for (const char ch : authority.substr(colon + 1)) {
    if (ch < '0' || ch > '9') {
      break;
    }
    connectPort = static_cast<uint16_t>((connectPort * 10) + (ch - '0'));
  }
  return connectPort;
}

// Forward bytes both ways between `a` and `b` until either side closes (or the proxy is stopping).
void PumpTunnel(NativeHandle lhs, NativeHandle rhs, const std::atomic<bool>& stop) {
  char buf[8192];
  while (!stop.load(std::memory_order_relaxed)) {
    const NativeHandle pair[][2]{{lhs, rhs}, {rhs, lhs}};
    for (const auto& dir : pair) {
      if (!WaitReadable(dir[0], 10)) {
        continue;
      }
      const auto sz = ::recv(dir[0], buf, static_cast<int>(sizeof(buf)), 0);
      if (sz <= 0) {
        return;  // EOF / error on either half ends the tunnel
      }
      SendAll(dir[1], std::string_view(buf, static_cast<std::size_t>(sz)));
    }
  }
}

// A minimal forward proxy bound to an ephemeral IPv4 loopback port. It terminates absolute-form http
// requests itself (replying with a canned response and capturing the first request head), and for CONNECT
// either refuses (when a reject response is configured) or tunnels raw bytes to the requested loopback port.
class TinyProxy {
 public:
  // rejectResponse: when non-empty, CONNECT requests are answered with it (and closed) instead of tunnelled.
  // dropOnConnect: when true, CONNECT requests are dropped (socket closed with no response at all).
  // establishedResponse: the response to the CONNECT requests that are tunnelled.
  explicit TinyProxy(std::string httpResponse = "HTTP/1.1 200 OK\r\ncontent-length: 3\r\n\r\nhey",
                     std::string rejectResponse = {}, bool dropOnConnect = false,
                     std::string establishedResponse = "HTTP/1.1 200 Connection Established\r\n\r\n")
      : _httpResponse(std::move(httpResponse)),
        _rejectResponse(std::move(rejectResponse)),
        _establishedResponse(std::move(establishedResponse)),
        _dropOnConnect(dropOnConnect) {
#ifdef AERONET_WINDOWS
    EnsureWinsockInitialized();
#endif
    _listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_NE(_listenFd, kInvalidHandle);
    int one = 1;
    // NOLINTNEXTLINE(misc-include-cleaner) sys/socket.h is the correct header for SOL_SOCKET
    ::setsockopt(_listenFd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    EXPECT_EQ(::bind(_listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    socklen_t len = sizeof(addr);  // NOLINT(misc-include-cleaner)
    EXPECT_EQ(::getsockname(_listenFd, reinterpret_cast<sockaddr*>(&addr), &len), 0);
    _port = ntohs(addr.sin_port);
    EXPECT_EQ(::listen(_listenFd, 8), 0);
    _acceptThread = std::thread([this] { acceptLoop(); });
  }

  TinyProxy(const TinyProxy&) = delete;
  TinyProxy& operator=(const TinyProxy&) = delete;
  TinyProxy(TinyProxy&&) = delete;
  TinyProxy& operator=(TinyProxy&&) = delete;

  ~TinyProxy() {
    StopAcceptThread(_acceptThread, _listenFd, _stop);  // no more workers are spawned after this returns
    for (std::thread& worker : _workers) {
      if (worker.joinable()) {
        worker.join();
      }
    }
    if (_listenFd != kInvalidHandle) {
      CloseNativeHandle(_listenFd);
    }
  }

  [[nodiscard]] uint16_t port() const noexcept { return _port; }
  [[nodiscard]] int connectCount() const noexcept { return _connectCount.load(std::memory_order_relaxed); }
  [[nodiscard]] std::string capturedHead() {
    const std::scoped_lock lock(_mtx);
    return _capturedHead;
  }
  // The head of the last request received, captured before its response is sent.
  [[nodiscard]] std::string lastCapturedHead() {
    const std::scoped_lock lock(_mtx);
    return _lastCapturedHead;
  }

 private:
  void acceptLoop() {
    while (!_stop.load(std::memory_order_relaxed)) {
      if (!WaitReadable(_listenFd, 20)) {
        continue;
      }
      const NativeHandle fd = ::accept(_listenFd, nullptr, nullptr);
      if (fd == kInvalidHandle) {
        continue;
      }
      if (_stop.load(std::memory_order_relaxed)) {  // the wake-up connection of StopAcceptThread
        CloseNativeHandle(fd);
        break;
      }
      EXPECT_TRUE(SetNoSigPipe(fd));  // macOS: a write to a closed client must fail with EPIPE, not raise SIGPIPE
      _workers.emplace_back([this, fd] { handleConnection(fd); });
    }
  }

  void handleConnection(NativeHandle clientFd) {
    const std::string head = test::RecvHead(clientFd);
    if (head.empty()) {
      CloseNativeHandle(clientFd);
      return;
    }
    capture(head);
    if (head.starts_with("CONNECT ")) {
      _connectCount.fetch_add(1, std::memory_order_relaxed);
      if (_dropOnConnect) {
        CloseNativeHandle(clientFd);  // drop the tunnel with no response at all
        return;
      }
      if (!_rejectResponse.empty()) {
        SendAll(clientFd, _rejectResponse);
        CloseNativeHandle(clientFd);
        return;
      }
      const NativeHandle targetFd = ConnectLoopbackV4(ParseConnectPort(head));
      if (targetFd == kInvalidHandle) {
        SendAll(clientFd, "HTTP/1.1 502 Bad Gateway\r\n\r\n");
        CloseNativeHandle(clientFd);
        return;
      }
      SendAll(clientFd, _establishedResponse);
      PumpTunnel(clientFd, targetFd, _stop);
      CloseNativeHandle(targetFd);
      CloseNativeHandle(clientFd);
      return;
    }
    // Absolute-form http request: capture it and answer directly (looping to serve keep-alive requests).
    SendAll(clientFd, _httpResponse);
    while (!_stop.load(std::memory_order_relaxed)) {
      const std::string next = test::RecvHead(clientFd);
      if (next.empty()) {
        break;
      }
      capture(next);
      SendAll(clientFd, _httpResponse);
    }
    CloseNativeHandle(clientFd);
  }

  void capture(const std::string& head) {
    const std::scoped_lock lock(_mtx);
    if (_capturedHead.empty()) {
      _capturedHead = head;
    }
    _lastCapturedHead = head;
  }

  std::string _httpResponse;
  std::string _rejectResponse;
  std::string _establishedResponse;
  bool _dropOnConnect;
  std::thread _acceptThread;
  vector<std::thread> _workers;
  std::mutex _mtx;
  std::string _capturedHead;
  std::string _lastCapturedHead;
  std::atomic<bool> _stop{false};
  std::atomic<int> _connectCount{0};
  NativeHandle _listenFd{kInvalidHandle};
  uint16_t _port{0};
};

std::string ProxyUrl(uint16_t proxyPort) { return "http://127.0.0.1:" + std::to_string(proxyPort); }

}  // namespace

// A plain http origin reached through the proxy: the client must send the request in absolute-form
// ("GET http://origin/path HTTP/1.1") so the proxy knows which origin to forward to, while the Host header
// still names the origin. The origin host never has to resolve -- the client connects to the proxy.
TEST(HttpClientProxyE2ETest, HttpOriginUsesAbsoluteFormRequestTarget) {
  TinyProxy proxy("HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nproxy");
  HttpClientConfig cfg;
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto result = client.get("http://origin.invalid:1234/path?x=1");
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->bodyInMemory(), "proxy");

  const std::string head = proxy.capturedHead();
  EXPECT_TRUE(head.starts_with("GET http://origin.invalid:1234/path?x=1 HTTP/1.1\r\n")) << head;
  EXPECT_NE(head.find("host: origin.invalid:1234\r\n"), std::string::npos) << head;
  EXPECT_EQ(proxy.connectCount(), 0);  // plain http never issues CONNECT
}

// The cookies of a request sent to a proxy are those of the path of its absolute-form target.
TEST(HttpClientProxyE2ETest, CookiesUseThePathOfTheAbsoluteFormTarget) {
  TinyProxy proxy("HTTP/1.1 200 OK\r\nset-cookie: p=1\r\ncontent-length: 2\r\n\r\nok");
  HttpClientConfig cfg;
  cfg.withProxy(ProxyUrl(proxy.port())).withCookies();
  HttpClient client(cfg);

  const auto result = client.get("http://origin.invalid:1234/dir/page?x=/a/b");
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  ASSERT_EQ(client.cookieJar().size(), 1U);
  client.cookieJar().forEach([](const Cookie& cookie) {
    EXPECT_EQ(cookie.domain, "origin.invalid");
    EXPECT_EQ(cookie.path, "/dir");  // the default path: the directory of the request path
  });
  EXPECT_EQ(client.cookieJar().cookieHeader("http://origin.invalid:1234/dir/other"), "p=1");
  // The next request through the proxy carries it.
  const auto second = client.get("http://origin.invalid:1234/dir/next");
  ASSERT_TRUE(second) << ErrcToStr(second.error());
  std::string head = proxy.lastCapturedHead();
  EXPECT_TRUE(head.starts_with("GET http://origin.invalid:1234/dir/next HTTP/1.1\r\n")) << head;
  EXPECT_TRUE(head.contains("\r\ncookie: p=1\r\n")) << head;
  // A target without path has the path "/": the slashes of its query are not those of a path.
  const auto third = client.get("http://origin.invalid:1234?x=/dir/a");
  ASSERT_TRUE(third) << ErrcToStr(third.error());
  head = proxy.lastCapturedHead();
  EXPECT_TRUE(head.starts_with("GET http://origin.invalid:1234/?x=/dir/a HTTP/1.1\r\n")) << head;
  EXPECT_FALSE(head.contains("\r\ncookie:")) << head;
}

// The asterisk-form of OPTIONS (a URL without path) is sent in absolute-form without path to the proxy, with the
// cookies of the root path.
TEST(HttpClientProxyE2ETest, AsteriskTargetInAbsoluteFormSendsTheCookiesOfTheRootPath) {
  TinyProxy proxy("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n");
  HttpClientConfig cfg;
  cfg.withProxy(ProxyUrl(proxy.port())).withCookies();
  HttpClient client(cfg);
  ASSERT_TRUE(client.cookieJar().setCookie("http://origin.invalid/", "root=1; Path=/"));
  ASSERT_TRUE(client.cookieJar().setCookie("http://origin.invalid/", "dir=1; Path=/dir"));

  const auto result =
      client.request(client.makeRequest(http::Method::OPTIONS, "http://origin.invalid/dir/x").target("*"));
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  const std::string head = proxy.lastCapturedHead();
  EXPECT_TRUE(head.starts_with("OPTIONS http://origin.invalid:80 HTTP/1.1\r\n")) << head;
  EXPECT_TRUE(head.contains("\r\ncookie: root=1\r\n")) << head;
}

// A received Location may hold spaces, tabs and bytes above 0x7F, but its host cannot: in the absolute-form target sent
// to the proxy, it would split the request line. The redirect is not followed.
TEST(HttpClientProxyE2ETest, RedirectToAnInvalidHostIsNotFollowed) {
  TinyProxy proxy("HTTP/1.1 302 Found\r\nlocation: http://a b/x\r\ncontent-length: 0\r\n\r\n");
  HttpClientConfig cfg;
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto result = client.get("http://origin.invalid/start");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::invalidUrl);
  const std::string head = proxy.lastCapturedHead();
  EXPECT_TRUE(head.starts_with("GET http://origin.invalid:80/start HTTP/1.1\r\n")) << head;
}

// The absolute-form target spells out a default port too ("http://host:80/..."), and keep-alive reuse works
// through the proxy (both requests land on the one pooled connection the proxy terminates).
TEST(HttpClientProxyE2ETest, HttpOriginDefaultPortAndKeepAliveReuse) {
  TinyProxy proxy("HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok");
  HttpClientConfig cfg;
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto r1 = client.get("http://example.test/a");
  ASSERT_TRUE(r1) << ErrcToStr(r1.error());
  EXPECT_EQ(r1->status(), 200);
  const auto r2 = client.get("http://example.test/b");
  ASSERT_TRUE(r2) << ErrcToStr(r2.error());
  EXPECT_EQ(r2->status(), 200);

  EXPECT_TRUE(proxy.capturedHead().starts_with("GET http://example.test:80/a HTTP/1.1\r\n")) << proxy.capturedHead();
}

#ifdef AERONET_ENABLE_OPENSSL

namespace {

// HTTPS origin reached through the proxy: the client opens a CONNECT tunnel to the origin, then completes
// the TLS handshake with the real aeronet TLS server through it. Cert verification is off (self-signed).
class HttpClientProxyTlsE2ETest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Generated once for the whole suite: an RSA key generation is slow.
    static const auto kCertKey = test::MakeEphemeralCertKey("localhost");
    const auto& [certPem, keyPem] = kCertKey;
    _certPem = certPem;

    TLSConfig tls;
    tls.enabled = true;
    tls.withCertPem(certPem).withKeyPem(keyPem);

    Router router;
    router.setPath(http::Method::GET, "/secure",
                   [](const HttpRequestView&) { return HttpResponse(http::StatusCodeOK, "secret", "text/plain"); });

    HttpServerConfig scfg;
    scfg.withPort(0).withKeepAliveTimeout(std::chrono::seconds{5}).withPollInterval(std::chrono::milliseconds{20});
    scfg.tls = std::move(tls);

    _server = std::make_unique<SingleHttpServer>(std::move(scfg), std::move(router));
    _port = _server->port();
    _server->start();
  }

  void TearDown() override { _server.reset(); }

  [[nodiscard]] std::string secureUrl() const { return "https://localhost:" + std::to_string(_port) + "/secure"; }

  std::unique_ptr<SingleHttpServer> _server;
  std::string _certPem;
  uint16_t _port{0};
};
}  // namespace

TEST_F(HttpClientProxyTlsE2ETest, HttpsOriginViaConnectTunnel) {
  TinyProxy proxy;
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;  // self-signed origin cert, not in any trust store
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(std::move(cfg));

  const auto result = client.get(secureUrl());
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->bodyInMemory(), "secret");
  EXPECT_GE(proxy.connectCount(), 1);  // the tunnel went through a CONNECT
}

namespace {

int CurrentProcessId() {
#ifdef AERONET_POSIX
  return getpid();
#else
  return _getpid();
#endif
}

}  // namespace

// The proxy CA overrides the trust store for the (tunnelled) origin handshake: pointing it at the origin's
// own self-signed cert makes full verification (chain + hostname "localhost") succeed through the tunnel.
TEST_F(HttpClientProxyTlsE2ETest, HttpsOriginVerifiedAgainstProxyCa) {
  const std::filesystem::path caPath =
      std::filesystem::temp_directory_path() / ("aeronet-proxy-ca-" + std::to_string(CurrentProcessId()) + ".pem");
  std::ofstream(caPath) << _certPem;

  TinyProxy proxy;
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = true;  // verify the origin -- against the proxy CA below
  cfg.withProxy(ProxyUrl(proxy.port()), caPath.string());
  HttpClient client(cfg);

  const auto result = client.get(secureUrl());
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->bodyInMemory(), "secret");
  std::filesystem::remove(caPath);
}

// A proxy that refuses the CONNECT (403) surfaces as HttpClientErrc::proxyError -- the tunnel never opens,
// so the TLS handshake is never attempted.
// An exception thrown while TLS is set up through the tunnel (a host too long for the SNI) closes the connection, whose
// descriptor must leave the event loop: the next connection, likely given the same one, is then waited for as usual.
TEST_F(HttpClientProxyTlsE2ETest, FailedTlsSetupThroughTheTunnelLeavesTheClientUsable) {
  TinyProxy proxy;
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withProxy(ProxyUrl(proxy.port()));
  cfg.requestTimeout = std::chrono::seconds{5};
  HttpClient client(cfg);
  const std::string tooLongForSni = "https://" + std::string(300, 'a') + ":" + std::to_string(_port) + "/secure";
  for (int idx = 0; idx < 3; ++idx) {
    EXPECT_ANY_THROW({ [[maybe_unused]] auto res = client.get(tooLongForSni); });
    const auto result = client.get(secureUrl());
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "secret");
  }
}

TEST_F(HttpClientProxyTlsE2ETest, ProxyRefusesConnectReturnsProxyError) {
  TinyProxy proxy("", "HTTP/1.1 403 Forbidden\r\ncontent-length: 0\r\n\r\n");
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto result = client.get(secureUrl());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::proxyError);
  EXPECT_GE(proxy.connectCount(), 1);
}

// A proxy that drops the connection without answering the CONNECT (no bytes at all) also surfaces as
// proxyError -- the client reaches EOF before an end-of-headers marker.
TEST_F(HttpClientProxyTlsE2ETest, ProxyDropsConnectReturnsProxyError) {
  TinyProxy proxy("", "", /*dropOnConnect=*/true);
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto result = client.get(secureUrl());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::proxyError);
}

TEST_F(HttpClientProxyTlsE2ETest, ProxyNotAnsweringConnectTimesOut) {
  std::atomic<bool> done{false};
  test::RawServer proxy([&done](NativeHandle fd, int /*connIndex*/) {
    test::RecvHead(fd);
    while (!done.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
  });
  HttpClientConfig cfg;
  cfg.connectTimeout = std::chrono::milliseconds{50};
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto result = client.get(secureUrl());
  done.store(true);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
}

// A proxy that returns a malformed status line (no status code to parse) is rejected as proxyError.
TEST_F(HttpClientProxyTlsE2ETest, ProxyMalformedStatusLineReturnsProxyError) {
  TinyProxy proxy("", "GARBAGE\r\n\r\n");
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto result = client.get(secureUrl());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::proxyError);
}

TEST_F(HttpClientProxyTlsE2ETest, ProxyInvalidAndInformationalStatusCodesReturnProxyError) {
  for (std::string response : {
           "XTTP/1.1 200 Connection established\r\n\r\n",
           "http/1.1 200 Connection established\r\n\r\n",
           "HTTP/2.0 200 Connection established\r\n\r\n",
           "HTTP/1.10 200 Connection established\r\n\r\n",
           "HTTP/1.1\r\n\r\n",
           "HTTP/1.1 invalid status\r\n\r\n",
           "HTTP/1.1 200invalid\r\n\r\n",
           "HTTP/1.1 2\r\n\r\n",
           "HTTP/1.1 abc Informational\r\n\r\n",
           "HTTP/1.1 42 Informational\r\n\r\n",
           "HTTP/1.1 199 Informational\r\n\r\n",
           "HTTP/1.1 687 Informational\r\n\r\n",
           "HTTP/1.1 20O OK\r\n\r\n",
           "HTTP/1.1 200p OK\r\n\r\n",
           "HTTP/1.1 2000 OK\r\n\r\n",
           "HTTP/1.1 200 Connection\x01 established\r\n\r\n",
           "HTTP/1.1 200 Connection\nestablished\r\n\r\n",
       }) {
    TinyProxy proxy("", std::move(response));
    HttpClientConfig cfg;
    cfg.tlsVerifyPeer = false;
    cfg.withProxy(ProxyUrl(proxy.port()));
    HttpClient client(cfg);

    const auto result = client.get(secureUrl());

    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), HttpClientErrc::proxyError);
  }
}

// Any 2xx status line opens the tunnel, with or without reason phrase, in HTTP/1.0 as well (RFC 9110 §9.3.6).
TEST_F(HttpClientProxyTlsE2ETest, AnySuccessfulStatusLineOpensTheTunnel) {
  for (std::string established : {
           "HTTP/1.1 200\r\n\r\n",
           "HTTP/1.1 204 \r\n\r\n",
           "HTTP/1.0 200 Tunnel ouvert \xC3\xA0 tous\r\n\r\n",
       }) {
    SCOPED_TRACE(established);
    TinyProxy proxy(std::string(), std::string(), false, std::move(established));
    HttpClientConfig cfg;
    cfg.tlsVerifyPeer = false;
    cfg.withProxy(ProxyUrl(proxy.port()));
    HttpClient client(cfg);

    const auto result = client.get(secureUrl());
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->status(), 200);
    EXPECT_EQ(result->bodyInMemory(), "secret");
  }
}

TEST_F(HttpClientProxyTlsE2ETest, ProxyOversizedTunnelResponseReturnsProxyError) {
  TinyProxy proxy("", std::string(9000, 'x'));
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto result = client.get(secureUrl());

  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::proxyError);
}

TEST_F(HttpClientProxyTlsE2ETest, Ipv6OriginIsBracketedInConnectAuthority) {
  TinyProxy proxy;
  HttpClientConfig cfg;
  cfg.tlsVerifyPeer = false;
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto result = client.get("https://[::1]:" + std::to_string(_port) + "/secure");

  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->status(), 200);
  const std::string connectHead = proxy.capturedHead();
  const std::string authority = "[::1]:" + std::to_string(_port);
  EXPECT_TRUE(connectHead.starts_with("CONNECT " + authority + " HTTP/1.1\r\n")) << connectHead;
  EXPECT_NE(connectHead.find("Host: " + authority + "\r\n"), std::string::npos) << connectHead;
}

#endif  // AERONET_ENABLE_OPENSSL

namespace {

std::string MakeUrl(uint16_t urlPort, std::string_view path = "/") {
  return "http://127.0.0.1:" + std::to_string(urlPort) + std::string(path);
}

std::size_t CountOccurrences(std::string_view text, std::string_view pattern) {
  std::size_t count = 0;
  for (auto pos = text.find(pattern); pos != std::string_view::npos; pos = text.find(pattern, pos + pattern.size())) {
    ++count;
  }
  return count;
}

// Raw server answering every request with a 'Connection: close' response, recording the request heads it received.
class RequestHeadRecorder {
 public:
  RequestHeadRecorder()
      : _server([this](NativeHandle fd, int) {
          std::string head = test::RecvHead(fd);
          {
            std::scoped_lock lock(_mutex);
            _heads.push_back(std::move(head));
          }
          SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 2\r\nconnection: close\r\n\r\nok");
        }) {}

  [[nodiscard]] uint16_t port() const noexcept { return _server.port(); }

  [[nodiscard]] vector<std::string> heads() {
    std::scoped_lock lock(_mutex);
    return _heads;
  }

 private:
  std::mutex _mutex;
  vector<std::string> _heads;
  RawServer _server;  // last: stopped (and joined) before the recorded heads are destroyed
};

}  // namespace

// The asterisk-form of OPTIONS (a URL without path) sends the cookies of the root path.
TEST(HttpClientCookiesE2ETest, AsteriskTargetSendsTheCookiesOfTheRootPath) {
  RequestHeadRecorder server;
  HttpClient client(HttpClientConfig{}.withCookies());
  const std::string url = MakeUrl(server.port(), "/dir/x");
  ASSERT_TRUE(client.cookieJar().setCookie(url, "root=1; Path=/"));
  ASSERT_TRUE(client.cookieJar().setCookie(url, "dir=1; Path=/dir"));

  const auto result = client.request(client.makeRequest(http::Method::OPTIONS, url).target("*"));
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  const auto heads = server.heads();
  ASSERT_EQ(heads.size(), 1U);
  EXPECT_TRUE(heads[0].starts_with("OPTIONS * HTTP/1.1\r\n")) << heads[0];
  EXPECT_TRUE(heads[0].contains("\r\ncookie: root=1\r\n")) << heads[0];
}

// A hard DNS resolution failure: .invalid is reserved (RFC 6761) and never resolves, so ConnectTCP
// reports an immediate failure. Exercises connectNew()'s failure branch and the subsequent
// event-loop registration failure on the resulting empty connection. The name is fully qualified (trailing dot), so
// that the resolver does not also look it up in each search domain of the host.
TEST(HttpClientErrorE2ETest, DnsResolutionFailureReturnsError) {
  HttpClient client;
  auto result = client.get("http://aeronet-nonexistent-host.invalid./");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectFailed);
}

// The server promises a 100-byte body but sends 5 bytes then closes: the client hits EOF before the
// body is complete, reported as connectionClosed (not as a malformed response). With retries disabled it is not
// retried away.
TEST(HttpClientErrorE2ETest, ClosedBeforeCompleteResponseReturnsError) {
  RawServer server([](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 100\r\n\r\nshort");
  });
  HttpClientConfig cfg;  // default retry policy: a fresh-connection post-send failure is never retried
  HttpClient client(cfg);
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
}

// RFC 9112 §8: a body delimited by the close of the connection is complete after an orderly close only. A reset may
// have cut it: the request fails, buffered or streamed to a sink.
TEST(HttpClientErrorE2ETest, ResetEndsNoBodyDelimitedByTheClose) {
  static constexpr std::string_view kBody = "body delimited by the close";
  for (const bool reset : {false, true}) {
    RawServer server([reset](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, "HTTP/1.1 200 OK\r\nconnection: close\r\n\r\n" + std::string(kBody));
      if (reset) {
        EXPECT_TRUE(SetAbortiveClose(fd));
      }
    });
    HttpClient client;
    for (const bool streamed : {false, true}) {
      test::CollectingBodySink sink;
      const auto result = streamed ? client.get(MakeUrl(server.port()), sink) : client.get(MakeUrl(server.port()));
      if (reset) {
        ASSERT_FALSE(result) << streamed;
        EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed) << streamed;
      } else {
        ASSERT_TRUE(result) << streamed << ' ' << ErrcToStr(result.error());
        EXPECT_EQ(streamed ? std::string_view(sink.body) : result->bodyInMemory(), kBody) << streamed;
      }
    }
  }
}

// RFC 9110 media types can be very short: any non-empty Content-Type sent by a server is kept. A value shorter than 7
// characters used to make the request throw std::invalid_argument.
#ifdef AERONET_LINUX
// sendfile() raises SIGPIPE when the server closed the connection during the upload of a file body, which terminates
// the process by default. The client must report an error instead.
TEST(HttpClientErrorE2ETest, ServerClosingDuringFileUploadDoesNotRaiseSigpipe) {
  RawServer server([](NativeHandle, int) {});  // closes each connection as soon as accepted
  const std::string payload = MakeFilePayload(8UL << 20U);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, payload);
  test::DefaultSigpipeScope sigpipeScope;  // a SIGPIPE reaching the process terminates the test
  HttpClient client;
  // Repeated: the request head may also reach the server before it closes, which then resets the connection right away
  // (ECONNRESET, without SIGPIPE).
  for (int attempt = 0; attempt < 10; ++attempt) {
    auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/upload"))
                   .file(File(tmp.filePath().string()), "application/octet-stream");
    EXPECT_FALSE(client.request(std::move(req)));
  }
  EXPECT_FALSE(test::IsSigpipeBlocked());  // the exchanges restored the signal mask
  EXPECT_FALSE(test::IsSigpipePending());
}
#endif

TEST(HttpClientErrorE2ETest, ShortContentTypeFromServerIsAccepted) {
  RawServer server([](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-type: a/b\r\ncontent-length: 5\r\nconnection: close\r\n\r\nhello");
  });
  HttpClient client;
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->headerValueOrEmpty(http::ContentType), "a/b");
  EXPECT_EQ(result->bodyInMemory(), "hello");
}

// A Content-Length only makes room for 1 MiB at once: the server may not send what it announces.
TEST(HttpClientRawServerTest, AnnouncedBodyIsNotAllocatedBeforeItIsReceived) {
  RawServer server([](NativeHandle fd, int /*idx*/) {
    test::RecvHead(fd);
    for (const std::string_view part : {"HTTP/1.1 200 OK\r\ncontent-length: 50000000\r\n\r\nstart", "a", "b", "c"}) {
      SendAll(fd, part);
      std::this_thread::sleep_for(std::chrono::milliseconds{5});  // received in several reads
    }
  });
  HttpClient client;
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
  EXPECT_LT(HttpClientTest::ResponseBufferCapacity(client), 1100UL * 1024UL);
}

// A Content-Length above maxResponseBytes fails the request without waiting for the body, nor making room for it.
TEST(HttpClientRawServerTest, AnnouncedBodyAboveMaxResponseBytesIsRefusedAtOnce) {
  std::binary_semaphore done{0};
  RawServer server([&done](NativeHandle fd, int /*idx*/) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 65537\r\n\r\n");
    done.acquire();  // the body is never sent
  });
  HttpClientConfig cfg;
  cfg.maxResponseBytes = 65536;
  cfg.requestTimeout = std::chrono::seconds{2};
  HttpClient client(cfg);
  auto result = client.get(MakeUrl(server.port()));
  done.release();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::responseTooLarge);
  EXPECT_LE(HttpClientTest::ResponseBufferCapacity(client), cfg.minReadChunkBytes);
}

// A body above the room made at once from its Content-Length, whose bytes are all in place.
TEST(HttpClientRawServerTest, BodyLargerThanTheRoomMadeAtOnce) {
  const std::string body = MakeFilePayload((3UL << 20U) + 17U);
  RawServer server([&body](NativeHandle fd, int /*idx*/) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
  });
  HttpClient client;
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_TRUE(result->bodyInMemory() == body);
}

// The receive buffer of a body leaving it as it arrives (chunked, or delivered to a sink) stops growing at 64 KiB.
TEST(HttpClientRawServerTest, LargeChunkedBodyDoesNotStayInTheReceiveBuffer) {
  const std::string body = MakeFilePayload(2UL << 20U);
  std::string response = "HTTP/1.1 200 OK\r\ncontent-type: text/csv\r\ntransfer-encoding: chunked\r\n\r\n";
  for (std::size_t pos = 0; pos < body.size(); pos += 0x8000UL) {
    response.append("8000\r\n").append(body, pos, 0x8000UL).append("\r\n");
  }
  response.append("0\r\n\r\n");
  RawServer server([&response](NativeHandle fd, int /*idx*/) {
    test::RecvHead(fd);
    SendAll(fd, response);
  });
  for (const bool toSink : {false, true}) {
    HttpClient client;
    test::CollectingBodySink sink;
    const std::string url = MakeUrl(server.port());
    auto result = toSink ? client.get(url, sink) : client.get(url);
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_TRUE((toSink ? std::string_view(sink.body) : result->bodyInMemory()) == body) << toSink;
    if (!toSink) {
      EXPECT_EQ(result->headerValueOrEmpty(http::ContentType), "text/csv");
    }
    EXPECT_LE(HttpClientTest::ResponseBufferCapacity(client), 64UL * 1024UL) << toSink;
  }
}

#ifdef AERONET_POSIX
// Signals received by the thread of the client do not end its wait for the response.
TEST(HttpClientRawServerTest, SignalsDoNotEndTheWaitForTheResponse) {
  struct sigaction ignored{};
  struct sigaction previous{};
  ignored.sa_handler = [](int) {};
  ASSERT_EQ(::sigaction(SIGUSR1, &ignored, &previous), 0);
  const pthread_t clientThread = ::pthread_self();
  RawServer server([clientThread](NativeHandle fd, int /*idx*/) {
    test::RecvHead(fd);
    for (int signalPos = 0; signalPos < 20; ++signalPos) {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
      ::pthread_kill(clientThread, SIGUSR1);
    }
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok");
  });
  HttpClient client;
  auto result = client.get(MakeUrl(server.port()));
  EXPECT_EQ(::sigaction(SIGUSR1, &previous, nullptr), 0);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), "ok");
}
#endif

#ifdef AERONET_LINUX
// poll() fails with EINVAL when it is given more descriptors than RLIMIT_NOFILE: the exchange ends, without busy loop.
TEST(HttpClientRawServerTest, FailedWaitEndsTheExchange) {
  std::binary_semaphore done{0};
  RawServer server([&done](NativeHandle fd, int /*idx*/) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok");
    done.acquire();  // the second request is not answered
  });
  HttpClient client;
  const std::string url = MakeUrl(server.port());
  ASSERT_TRUE(client.get(url));
  ASSERT_EQ(HttpClientTest::IdleConnections(client), 1U);

  rlimit previous{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &previous), 0);
  const rlimit none{.rlim_cur = 0, .rlim_max = previous.rlim_max};
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &none), 0);
  const auto start = SteadyClock::now();
  auto result = client.get(url);
  EXPECT_EQ(::setrlimit(RLIMIT_NOFILE, &previous), 0);
  done.release();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
  EXPECT_LT(SteadyClock::now() - start, std::chrono::seconds{10});  // not after requestTimeout
}
#endif

// RFC 9112 §6.1 / §6.3: a Transfer-Encoding without final chunked coding, or in an HTTP/1.0 response, delimits the body
// by the close of the connection, whatever Content-Length says. A chunked body with a Content-Length is de-chunked, but
// its connection is not pooled.
TEST(HttpClientRawServerTest, ConflictingFramingHeadersAreNotTrusted) {
  static constexpr std::string_view kResponses[]{
      "HTTP/1.1 200 OK\r\ntransfer-encoding: gzip\r\ncontent-length: 2\r\n\r\nhello",
      "HTTP/1.0 200 OK\r\nconnection: keep-alive\r\ntransfer-encoding: chunked\r\ncontent-length: 2\r\n\r\nhello",
      "HTTP/1.1 200 OK\r\ncontent-length: 2\r\ntransfer-encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
  };
  RawServer server([](NativeHandle fd, int idx) {
    test::RecvHead(fd);
    SendAll(fd, kResponses[static_cast<std::size_t>(idx) % std::size(kResponses)]);
  });
  HttpClient client;
  for (std::size_t idx = 0; idx < std::size(kResponses); ++idx) {
    auto result = client.get(MakeUrl(server.port()));
    ASSERT_TRUE(result) << idx << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "hello") << idx;
    EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U) << idx;
  }
}

// RFC 9112 §6.3: bytes received after the end of a response (after a wrong Content-Length or chunked body, or the body
// of a bodyless response) are never taken for the response to the next request, which goes out on a new connection.
// Received with the response, they prevent the reuse of its connection. Left in the socket (by a read ending with the
// response), they are found by the probe of the idle connection before its reuse.
TEST(HttpClientRawServerTest, BytesAfterTheResponseEndAreNotTakenForTheNextResponse) {
  struct Case {
    std::string_view response;
    std::string_view extra;
    std::string_view body;
    bool head;
  };
  static constexpr Case kCases[]{
      {"HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nhe", "llo", "he", false},
      {"HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n2\r\nhe\r\n0\r\n\r\n", "llo", "he", false},
      {"HTTP/1.1 204 No Content\r\n\r\n", "hello", "", false},
      {"HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\n", "hello", "", true},
  };
  for (const Case& testCase : kCases) {
    for (const bool readEndsWithResponse : {false, true}) {
      RawServer server([testCase](NativeHandle fd, int) {
        if (test::RecvHead(fd).empty()) {
          return;
        }
        SendAll(fd, std::string(testCase.response) + std::string(testCase.extra));
        // The connection stays open until the client closes it: the client must not send it another request.
        EXPECT_EQ(test::RecvHead(fd), "") << testCase.response;
      });
      HttpClientConfig cfg;
      if (readEndsWithResponse) {
        cfg.minReadChunkBytes = static_cast<uint32_t>(testCase.response.size());
      }
      HttpClient client(cfg);
      const std::string url = MakeUrl(server.port());
      for (int requestIdx = 0; requestIdx < 2; ++requestIdx) {
        auto result = testCase.head ? client.head(url) : client.get(url);
        ASSERT_TRUE(result) << testCase.response << ' ' << ErrcToStr(result.error());
        EXPECT_EQ(result->bodyInMemory(), testCase.body) << testCase.response;
        if (!readEndsWithResponse) {
          EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U) << testCase.response;
        }
      }
    }
  }
}

// "localhost" may resolve to ::1 first, which refuses the connect: 127.0.0.1 is tried at once, without the 2 s during
// which Windows retries a refused connect by default.
TEST(HttpClientRawServerTest, LocalhostReachesAnIpv4ServerAtOnce) {
  test::RawServer server([](NativeHandle fd, int /*connIndex*/) {
    test::RecvHead(fd);
    test::sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
  });
  HttpClient client;
  const auto start = std::chrono::steady_clock::now();
  const HttpClientResult result = client.get("http://localhost:" + std::to_string(server.port()) + "/");
  const auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), "ok");
  EXPECT_LT(elapsed, std::chrono::milliseconds{1500});
}

// RFC 9112 section 9.6: with keep-alive disabled, every HTTP/1.1 request carries 'Connection: close' (so that the
// server closes first and keeps the TIME_WAIT state), without modifying the user's request object.
TEST(HttpClientRawServerTest, KeepAliveOffSendsConnectionClose) {
  RequestHeadRecorder server;
  HttpClientConfig cfg;
  cfg.keepAlive = false;
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::GET, MakeUrl(server.port(), "/a"));
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto resp = client.request(req);
    ASSERT_TRUE(resp);
    EXPECT_EQ(resp->bodyInMemory(), "ok");
  }
  EXPECT_FALSE(req.hasHeader(http::Connection));  // the header is added to a wire copy only
  const auto heads = server.heads();
  ASSERT_EQ(heads.size(), 2U);  // one fresh connection per request
  for (std::string_view head : heads) {
    EXPECT_TRUE(head.starts_with("GET /a HTTP/1.1\r\n")) << head;
    EXPECT_EQ(CountOccurrences(head, "connection:"), 1U) << head;
    EXPECT_TRUE(head.contains("\r\nconnection: close\r\n")) << head;
  }
}

// A Connection header set by the user wins: it is sent as is, never duplicated.
TEST(HttpClientRawServerTest, KeepAliveOffKeepsUserConnectionHeader) {
  RequestHeadRecorder server;
  HttpClientConfig cfg;
  cfg.keepAlive = false;
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::GET, MakeUrl(server.port()));
  req.header(http::Connection, "close, x-custom");
  ASSERT_TRUE(client.request(req));
  const auto heads = server.heads();
  ASSERT_EQ(heads.size(), 1U);
  std::string_view head = heads[0];
  EXPECT_EQ(CountOccurrences(head, "connection:"), 1U) << head;
  EXPECT_TRUE(head.contains("\r\nconnection: close, x-custom\r\n")) << head;
}

// With keep-alive enabled (default), HTTP/1.1 requests rely on the persistent default: no Connection header.
TEST(HttpClientRawServerTest, KeepAliveOnSendsNoConnectionHeader) {
  RequestHeadRecorder server;
  HttpClient client;
  ASSERT_TRUE(client.get(MakeUrl(server.port())));
  const auto heads = server.heads();
  ASSERT_EQ(heads.size(), 1U);
  std::string_view head = heads[0];
  EXPECT_FALSE(head.contains("connection:")) << head;
}

// RFC 9112 section 9.6: a request with the close option, in any of its Connection lines, is the last one of its
// connection, even when the server keeps it open. Other options leave it reusable.
TEST(HttpClientRawServerTest, UserConnectionCloseIsTheLastRequestOfTheConnection) {
  struct Case {
    std::string_view firstLine;
    std::string_view secondLine;  // empty: a single Connection line
    bool closes;
  };
  static constexpr Case kCases[]{
      {"close", "", true},
      {"Close", "", true},
      {"x-custom , CLOSE", "", true},
      {"x-custom", "close", true},
      {"keep-alive", "", false},
      {"x-custom", "keep-alive", false},
      {"x-closed, unclose", "", false},
  };
  for (const Case& testCase : kCases) {
    std::atomic<int> connections{0};
    RawServer server([&connections](NativeHandle fd, int) {
      ++connections;
      while (!test::RecvHead(fd).empty()) {
        SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok");  // the connection stays open
      }
    });
    HttpClient client;
    auto req = client.makeRequest(http::Method::GET, MakeUrl(server.port()));
    req.headerAddLine(http::Connection, testCase.firstLine);
    if (!testCase.secondLine.empty()) {
      req.headerAddLine(http::Connection, testCase.secondLine);
    }
    ASSERT_TRUE(client.request(req)) << testCase.firstLine;
    EXPECT_EQ(HttpClientTest::IdleConnections(client), testCase.closes ? 0U : 1U) << testCase.firstLine;
    const auto next = client.get(MakeUrl(server.port()));
    ASSERT_TRUE(next) << testCase.firstLine;
    EXPECT_EQ(next->bodyInMemory(), "ok");
    EXPECT_EQ(connections.load(), testCase.closes ? 2 : 1) << testCase.firstLine;
  }
}

namespace {

// What a raw server received on its connections, recorded by its handler and read by the test once the server stopped.
class ReceivedLog {
 public:
  void add(std::string received) {
    std::scoped_lock lock(_mutex);
    _entries.push_back(std::move(received));
  }

  [[nodiscard]] vector<std::string> entries() {
    std::scoped_lock lock(_mutex);
    return _entries;
  }

 private:
  std::mutex _mutex;
  vector<std::string> _entries;
};

// Rejection of a request, sent before its end, keeping the connection open (no 'Connection: close').
constexpr std::string_view kEarlyRejection = "HTTP/1.1 413 Content Too Large\r\ncontent-length: 0\r\n\r\n";
constexpr std::string_view kOkResponse = "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok";

// Larger than what the socket buffers of a connection hold once its server limits its receive buffer to
// kSmallReceiveBuffer: a client writing it blocks until the server reads.
constexpr std::size_t kLargeUploadSize = 8UL << 20U;
constexpr int kSmallReceiveBuffer = 256 * 1024;

// Complete `received`, the start of a request, with the rest of its body of `bodySize` bytes (or what the client sends
// until it closes the connection).
void RecvBody(NativeHandle fd, std::string& received, std::size_t bodySize) {
  const std::size_t headEnd = received.find(http::DoubleCRLF);
  if (headEnd == std::string::npos) {
    return;
  }
  const std::size_t requestSize = headEnd + http::DoubleCRLF.size() + bodySize;
  while (received.size() < requestSize && test::RecvAppend(fd, received, requestSize - received.size()) > 0) {
  }
}

// Wait until `flag` is set, at most 10 s.
void WaitFor(const std::atomic<bool>& flag) {
  for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
       !flag.load() && std::chrono::steady_clock::now() < deadline;) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
}

// Server answering 200 from the head, then sending back each piece of the request body of `bodySize` bytes as a chunk
// before reading the next one: it reads the request only while the client reads the response.
void ChunkedEcho(NativeHandle fd, std::size_t bodySize) {
  // Not SO_RCVBUF: once a fixed receive buffer overflows, Linux may stall both directions of the connection.
  EXPECT_TRUE(SetSendBufferSize(fd, kSmallReceiveBuffer));
  std::string piece = test::RecvHead(fd);
  piece.erase(0, piece.find(http::DoubleCRLF) + http::DoubleCRLF.size());
  SendAll(fd, "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n");
  for (std::size_t received = piece.size();; received += piece.size()) {
    if (!piece.empty()) {
      char chunkSize[2 * sizeof(std::size_t)];
      std::string chunk(chunkSize, ToLowerHex(piece.size(), chunkSize));
      SendAll(fd, chunk.append(http::CRLF).append(piece).append(http::CRLF));
    }
    piece.clear();
    if (received >= bodySize || test::RecvAppend(fd, piece, 64UL * 1024) <= 0) {
      break;
    }
  }
  SendAll(fd, "0\r\n\r\n");
  test::RecvUntilEnd(fd);  // until the client closes the connection
}

}  // namespace

// RFC 9112 §9.5: a client sending a body watches the connection for a response. A server rejecting the request before
// its end (here holding the connection without reading it) is not sent the rest of the body: the client stops as soon
// as the response arrives, instead of blocking until the request timeout. The connection, whose server expects the rest
// of the request, is not reused.
TEST(HttpClientRawServerTest, EarlyRejectionStopsTheUpload) {
  const std::string body = MakeFilePayload(kLargeUploadSize);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, body);
  for (const bool fileBody : {false, true}) {
    ReceivedLog received;
    std::atomic<bool> clientDone{false};
    {
      RawServer server([&received, &clientDone](NativeHandle fd, int) {
        test::SetReceiveBufferSize(fd, kSmallReceiveBuffer);
        std::string request = test::RecvHead(fd);
        SendAll(fd, kEarlyRejection);
        WaitFor(clientDone);  // neither read nor closed meanwhile: the client cannot write more than the buffers hold
        request += test::RecvUntilEnd(fd).data;
        received.add(std::move(request));
      });
      HttpClientConfig cfg;
      cfg.requestTimeout = std::chrono::seconds{10};
      HttpClient client(cfg);
      auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/upload"));
      if (fileBody) {
        req.file(File(tmp.filePath().string()), "application/octet-stream");
      } else {
        req.bodyStatic(body, "application/octet-stream");
      }
      const auto result = client.request(std::move(req));
      clientDone = true;
      ASSERT_TRUE(result) << fileBody << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->status(), http::StatusCodePayloadTooLarge);
      EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U);
    }
    const auto entries = received.entries();
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_LT(entries[0].size(), body.size()) << fileBody;  // the upload stopped
  }
}

// The response bytes read during the upload are bounded by maxResponseBytes, here those of an endless interim response.
TEST(HttpClientRawServerTest, EndlessResponseDuringTheUploadIsTooLarge) {
  const std::string body = MakeFilePayload(kLargeUploadSize);
  std::atomic<bool> clientDone{false};
  RawServer server([&clientDone](NativeHandle fd, int) {
    test::SetReceiveBufferSize(fd, kSmallReceiveBuffer);
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 102 Processing\r\nx-filler: " + std::string(4096, 'f'));  // a head without end
    WaitFor(clientDone);
  });
  HttpClientConfig cfg;
  cfg.maxResponseBytes = 1024;
  cfg.requestTimeout = std::chrono::seconds{10};
  HttpClient client(cfg);
  const auto result =
      client.request(client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/upload")).bodyStatic(body));
  clientDone = true;
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::responseTooLarge);
}

// A server closing the connection during the upload, without answering, stops it: the request fails with
// connectionClosed, also while waiting for the answer to a 100-continue expectation.
TEST(HttpClientRawServerTest, ServerClosingDuringTheUploadStopsIt) {
  const std::string body = MakeFilePayload(kLargeUploadSize);
  for (const bool expectContinue : {false, true}) {
    std::atomic<bool> clientDone{false};
    RawServer server([&clientDone](NativeHandle fd, int) {
      test::SetReceiveBufferSize(fd, kSmallReceiveBuffer);
      test::RecvHead(fd);
      // Its side only: the client reads the end of the connection, and its writes do not fail.
      EXPECT_TRUE(ShutdownWrite(fd));
      WaitFor(clientDone);
    });
    HttpClientConfig cfg;
    cfg.requestTimeout = std::chrono::seconds{10};
    cfg.expectContinueTimeout = std::chrono::seconds{20};
    HttpClient client(cfg);
    auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/upload"));
    if (expectContinue) {
      req.headerAddLine(http::Expect, http::h100_continue);
    }
    const auto result = client.request(std::move(req.bodyStatic(body)));
    clientDone = true;
    ASSERT_FALSE(result) << expectContinue;
    EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed) << expectContinue;
  }
}

// A 2xx response received before the end of the request does not stop its upload: the server may still read the
// request content, as here. The connection stays reusable.
TEST(HttpClientRawServerTest, EarlySuccessDoesNotStopTheUpload) {
  const std::string body = MakeFilePayload(kLargeUploadSize);
  ReceivedLog received;
  {
    RawServer server([&received, bodySize = body.size()](NativeHandle fd, int) {
      test::SetReceiveBufferSize(fd, kSmallReceiveBuffer);
      std::string request = test::RecvHead(fd);
      SendAll(fd, kOkResponse);
      std::this_thread::sleep_for(std::chrono::milliseconds{20});  // the client fills the buffers, then sees the 200
      RecvBody(fd, request, bodySize);
      received.add(std::move(request));
      test::RecvUntilEnd(fd);  // until the client closes its pooled connection
    });
    HttpClient client;
    const auto result =
        client.request(client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/upload")).bodyStatic(body));
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "ok");
    EXPECT_EQ(HttpClientTest::IdleConnections(client), 1U);
  }
  const auto entries = received.entries();
  ASSERT_EQ(entries.size(), 1U);
  EXPECT_TRUE(entries[0].ends_with(body));
}

// A 2xx response sent while the server reads the request (full duplex), here an echo of its body, is read during the
// upload, buffered or streamed to a sink. An inline body with the close option is written from the scratch buffer that
// the response parser then takes.
TEST(HttpClientRawServerTest, SuccessSentDuringTheUploadIsReadAsItArrives) {
  const std::string body = MakeFilePayload(kLargeUploadSize);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, body);
  enum class BodyKind : uint8_t { Captured, File, InlineWithClose };
  for (const BodyKind bodyKind : {BodyKind::Captured, BodyKind::File, BodyKind::InlineWithClose}) {
    for (const bool toSink : {false, true}) {
      RawServer server([bodySize = body.size()](NativeHandle fd, int) { ChunkedEcho(fd, bodySize); });
      HttpClientConfig cfg;
      cfg.requestTimeout = std::chrono::seconds{10};
      cfg.keepAlive = bodyKind != BodyKind::InlineWithClose;
      HttpClient client(cfg);
      auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/echo"));
      if (bodyKind == BodyKind::File) {
        req.file(File(tmp.filePath().string()), "application/octet-stream");
      } else if (bodyKind == BodyKind::Captured) {
        req.bodyStatic(body, "application/octet-stream");
      } else {
        req.body(std::string_view(body), "application/octet-stream");
      }
      test::CollectingBodySink sink;
      const auto result = toSink ? client.request(std::move(req), sink) : client.request(std::move(req));
      ASSERT_TRUE(result) << static_cast<int>(bodyKind) << ' ' << toSink << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->status(), http::StatusCodeOK);
      if (toSink) {
        EXPECT_EQ(sink.body, body) << static_cast<int>(bodyKind);
        EXPECT_LT(HttpClientTest::ScratchCapacity(client), kLargeUploadSize / 8);  // never buffered whole
      } else {
        EXPECT_EQ(result->bodyInMemory(), body) << static_cast<int>(bodyKind);
      }
    }
  }
}

// A 2xx response failing during the upload stops it at once, with the error of the response: here a malformed chunk,
// or a sink stopping the transfer at its head or at its body. The server reads nothing meanwhile.
TEST(HttpClientRawServerTest, SuccessFailingDuringTheUploadStopsIt) {
  const std::string body = MakeFilePayload(kLargeUploadSize);
  struct Case {
    std::string_view response;
    bool acceptHead;
    HttpClientErrc expected;
  };
  static constexpr std::string_view kChunked = "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n";
  const std::string malformed = std::string(kChunked) + "zz\r\n";
  const std::string oneChunk = std::string(kChunked) + "5\r\nhello\r\n";
  for (const Case& testCase : {
           Case{malformed, true, HttpClientErrc::malformedResponse},
           Case{oneChunk, false, HttpClientErrc::aborted},
           Case{oneChunk, true, HttpClientErrc::aborted},
       }) {
    std::atomic<bool> clientDone{false};
    RawServer server([&clientDone, &testCase](NativeHandle fd, int) {
      test::SetReceiveBufferSize(fd, kSmallReceiveBuffer);
      test::RecvHead(fd);
      SendAll(fd, testCase.response);
      WaitFor(clientDone);
    });
    HttpClientConfig cfg;
    cfg.requestTimeout = std::chrono::seconds{10};
    HttpClient client(cfg);
    test::CollectingBodySink sink;
    sink.acceptHead = testCase.acceptHead;
    sink.stopAfterBytes = 1;
    const auto result = client.request(
        client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/upload")).bodyStatic(body), sink);
    clientDone = true;
    ASSERT_FALSE(result) << testCase.response;
    EXPECT_EQ(result.error(), testCase.expected) << testCase.response;
    EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U);
  }
}

#ifdef AERONET_LINUX
// A server rejecting a request may also close the connection at once, without reading the rest of it, which resets
// the connection. The client returns the response received before the reset (kept by Linux) instead of a write error,
// whether it sees it while waiting to write, or after a write failed.
TEST(HttpClientRawServerTest, RejectionBeforeAResetIsReturned) {
  const std::string body = MakeFilePayload(kLargeUploadSize);
  RawServer server([](NativeHandle fd, int) {
    test::SetReceiveBufferSize(fd, kSmallReceiveBuffer);
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 413 Content Too Large\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
  });
  HttpClient client;
  for (int attempt = 0; attempt < 5; ++attempt) {
    const auto result =
        client.request(client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/upload")).bodyStatic(body));
    ASSERT_TRUE(result) << attempt << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(result->status(), http::StatusCodePayloadTooLarge);
  }
}
#endif

// The same against an aeronet server whose maximum body size is exceeded: it answers 413 from the head, then closes
// the connection, at once or after draining its input for a while (lingering close). With 'Expect: 100-continue', the
// body is not even sent. Closed at once during the upload, the connection is reset: only Linux keeps the response
// received before, if the client did not read it yet (see RejectionBeforeAResetIsReturned).
TEST_F(HttpClientE2ETest, BodyLargerThanTheServerAcceptsIsRejectedWith413) {
  const std::string body = MakeFilePayload(kLargeUploadSize);
  for (const auto lingeringCloseTimeout : {std::chrono::milliseconds{0}, std::chrono::milliseconds{5000}}) {
    HttpServerConfig serverConfig;
    serverConfig.withMaxBodyBytes(1024).withLingeringCloseTimeout(lingeringCloseTimeout);
    test::TestServer server(std::move(serverConfig));
    server.router().setPath(http::Method::POST, "/upload", [](const HttpRequestView& req) {
      return req.makeResponse(http::StatusCodeOK, "stored", "text/plain");
    });
    HttpClient client;
    for (const bool expectContinue : {false, true}) {
#ifndef AERONET_LINUX
      if (lingeringCloseTimeout.count() == 0 && !expectContinue) {
        continue;
      }
#endif
      auto req =
          client.makeRequest(http::Method::POST, "http://127.0.0.1:" + std::to_string(server.port()) + "/upload");
      if (expectContinue) {
        req.headerAddLine(http::Expect, http::h100_continue);
      }
      const auto result = client.request(std::move(req.bodyStatic(body)));
      ASSERT_TRUE(result) << lingeringCloseTimeout.count() << ' ' << expectContinue << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->status(), http::StatusCodePayloadTooLarge);
    }
  }
}

// RFC 9110 §10.1.1: the body of a request with 'Expect: 100-continue' is sent once the server answered 100 (Continue),
// without waiting for expectContinueTimeout. The connection stays reusable.
TEST_F(HttpClientE2ETest, ExpectContinueSendsTheBodyAfter100Continue) {
  enum class Body : uint8_t { Inlined, LargeInlined, Captured, WithTrailers };
  for (const bool keepAlive : {true, false}) {
    HttpClientConfig cfg;
    cfg.keepAlive = keepAlive;
    cfg.expectContinueTimeout = std::chrono::seconds{20};
    cfg.withDefaultAcceptEncoding("identity");  // the echoed body, a repeated byte, would exceed maxExpansionRatio
    HttpClient client(cfg);
    for (const Body bodyKind : {Body::Inlined, Body::LargeInlined, Body::Captured, Body::WithTrailers}) {
      const bool isLarge = bodyKind == Body::LargeInlined || bodyKind == Body::Captured;
      const std::string body(isLarge ? 64UL * 1024UL : 5UL, 'e');
      auto req = client.makeRequest(http::Method::POST, Url("/echo"));
      req.headerAddLine(http::Expect, http::h100_continue);
      if (bodyKind == Body::Captured) {
        req.body(std::string(body), "text/plain");
      } else {
        req.body(std::string_view(body), "text/plain");
      }
      ASSERT_EQ(req.hasBodyCaptured(), bodyKind == Body::Captured);
      if (bodyKind == Body::WithTrailers) {
        req.trailerAddLine("x-checksum", "abc");
      }
      const auto start = std::chrono::steady_clock::now();
      const auto result = client.request(std::move(req));
      ASSERT_TRUE(result) << keepAlive << ' ' << static_cast<int>(bodyKind) << ' ' << ErrcToStr(result.error());
      EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds{10});
      EXPECT_EQ(result->status(), http::StatusCodeOK);
      EXPECT_EQ(result->bodyInMemory(), body);
      EXPECT_EQ(HttpClientTest::IdleConnections(client), keepAlive ? 1U : 0U);
    }
  }
}

// A final response to the head of a request with 'Expect: 100-continue' answers it: its body is never sent, not even
// the chunk-size line of a body with trailers, and the connection, whose server may still expect it, is not reused. The
// expectation is case-insensitive.
TEST(HttpClientRawServerTest, ExpectContinueFinalResponseSkipsTheBody) {
  for (const auto& [response, withTrailers] : {
           std::pair{kEarlyRejection, false},
           std::pair{kOkResponse, false},
           std::pair{kEarlyRejection, true},
           std::pair{kOkResponse, true},
       }) {
    ReceivedLog received;
    {
      RawServer server([&received, response](NativeHandle fd, int) {
        std::string request = test::RecvHead(fd);
        SendAll(fd, response);
        request += test::RecvUntilEnd(fd).data;  // until the client closes the connection
        received.add(std::move(request));
      });
      HttpClientConfig cfg;
      cfg.expectContinueTimeout = std::chrono::seconds{20};
      HttpClient client(cfg);
      auto req = client.makeRequest(http::Method::PUT, MakeUrl(server.port(), "/file"));
      req.headerAddLine(http::Expect, "100-Continue").body(std::string(64UL * 1024UL, 'b'), "application/octet-stream");
      if (withTrailers) {
        req.trailerAddLine("x-checksum", "abc");
      }
      const auto result = client.request(std::move(req));
      ASSERT_TRUE(result) << response << ' ' << withTrailers << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->status(), response == kOkResponse ? http::StatusCodeOK : http::StatusCodePayloadTooLarge);
      EXPECT_EQ(HttpClientTest::IdleConnections(client), 0U);
    }
    const auto entries = received.entries();
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_TRUE(entries[0].contains("\r\nexpect: 100-Continue\r\n")) << entries[0];
    EXPECT_EQ(entries[0].contains("\r\ntransfer-encoding: chunked\r\n"), withTrailers) << entries[0];
    EXPECT_TRUE(entries[0].ends_with(http::DoubleCRLF)) << entries[0];  // the head only
  }
}

// A server ignoring expectations (such as an HTTP/1.0 one) does not answer 100 (Continue): the body is sent after
// expectContinueTimeout, or right after the head with a zero one.
TEST(HttpClientRawServerTest, ExpectContinueWithoutAnswerSendsTheBodyAfterTheTimeout) {
  static constexpr std::string_view kBody = "expected body";
  for (const auto timeout : {std::chrono::milliseconds{0}, std::chrono::milliseconds{100}}) {
    ReceivedLog received;
    {
      RawServer server([&received](NativeHandle fd, int) {
        std::string request = test::RecvHead(fd);
        RecvBody(fd, request, kBody.size());
        SendAll(fd, kOkResponse);
        received.add(std::move(request));
        test::RecvUntilEnd(fd);  // until the client closes its pooled connection
      });
      HttpClientConfig cfg;
      cfg.expectContinueTimeout = timeout;
      HttpClient client(cfg);
      auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port()));
      req.headerAddLine(http::Expect, http::h100_continue).body(kBody);
      const auto start = std::chrono::steady_clock::now();
      const auto result = client.request(std::move(req));
      const auto elapsed = std::chrono::steady_clock::now() - start;
      ASSERT_TRUE(result) << timeout.count() << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "ok");
      EXPECT_GE(elapsed, timeout);
      EXPECT_EQ(HttpClientTest::IdleConnections(client), 1U);
    }
    const auto entries = received.entries();
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_TRUE(entries[0].ends_with(kBody)) << entries[0];
  }
}

// The wait for the answer to the expectation also ends with the request timeout.
TEST(HttpClientRawServerTest, ExpectContinueWaitEndsWithTheRequestTimeout) {
  std::atomic<bool> clientDone{false};
  RawServer server([&clientDone](NativeHandle fd, int) {
    test::RecvHead(fd);
    WaitFor(clientDone);  // no answer
  });
  HttpClientConfig cfg;
  cfg.requestTimeout = std::chrono::milliseconds{100};
  cfg.expectContinueTimeout = std::chrono::seconds{20};
  HttpClient client(cfg);
  auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port()));
  req.headerAddLine(http::Expect, http::h100_continue).body("payload");
  const auto result = client.request(std::move(req));
  clientDone = true;
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
}

// Duration::max() timeouts never expire: the client waits for the 100 (Continue) before sending the body, instead of
// computing deadlines past the range of the clock.
TEST(HttpClientRawServerTest, ExpectContinueWithMaxTimeoutsWaitsForTheAnswer) {
  static constexpr std::string_view kBody = "expected body";
  ReceivedLog received;
  {
    RawServer server([&received](NativeHandle fd, int) {
      std::string request = test::RecvHead(fd);
      const bool bodyBeforeContinue = request.ends_with(kBody) || WaitReadable(fd, 100);
      SendAll(fd, "HTTP/1.1 100 Continue\r\n\r\n");
      RecvBody(fd, request, kBody.size());
      SendAll(fd, kOkResponse);
      received.add(bodyBeforeContinue ? "body sent before 100 Continue" : std::move(request));
      test::RecvUntilEnd(fd);  // until the client closes its pooled connection
    });
    HttpClientConfig cfg;
    cfg.requestTimeout = HttpClientConfig::Duration::max();
    cfg.inactivityTimeout = HttpClientConfig::Duration::max();
    cfg.expectContinueTimeout = HttpClientConfig::Duration::max();
    HttpClient client(cfg);
    auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port()));
    req.headerAddLine(http::Expect, http::h100_continue).body(kBody);
    const auto result = client.request(std::move(req));
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "ok");
  }
  const auto entries = received.entries();
  ASSERT_EQ(entries.size(), 1U);
  EXPECT_TRUE(entries[0].ends_with(kBody)) << entries[0];
}

// RFC 9110 §10.1.1: a 417 (Expectation Failed) only tells that a server does not support expectations: the request is
// repeated without its expectation, and the 417 is never given to a response body sink.
TEST(HttpClientRawServerTest, ExpectationFailedRepeatsTheRequestWithoutExpectation) {
  static constexpr std::string_view kBody = "payload";
  for (const bool withSink : {false, true}) {
    ReceivedLog received;
    {
      RawServer server([&received](NativeHandle fd, int) {
        std::string request = test::RecvHead(fd);
        if (request.contains("\r\nexpect:")) {
          SendAll(fd, "HTTP/1.1 417 Expectation Failed\r\ncontent-length: 0\r\n\r\n");
          request += test::RecvUntilEnd(fd).data;  // until the client closes the connection
          received.add(std::move(request));
          return;
        }
        RecvBody(fd, request, kBody.size());
        SendAll(fd, kOkResponse);
        received.add(std::move(request));
        test::RecvUntilEnd(fd);
      });
      HttpClientConfig cfg;
      cfg.expectContinueTimeout = std::chrono::seconds{20};
      HttpClient client(cfg);
      auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port()));
      req.headerAddLine(http::Expect, http::h100_continue).body(kBody);
      test::CollectingBodySink sink;
      const auto result = withSink ? client.request(std::move(req), sink) : client.request(std::move(req));
      ASSERT_TRUE(result) << withSink << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->status(), http::StatusCodeOK);
      if (withSink) {
        EXPECT_EQ(sink.headCalls, 1U);
        EXPECT_EQ(sink.status, http::StatusCodeOK);
        EXPECT_EQ(sink.body, "ok");
      } else {
        EXPECT_EQ(result->bodyInMemory(), "ok");
      }
    }
    const auto entries = received.entries();
    ASSERT_EQ(entries.size(), 2U);
    EXPECT_TRUE(entries[0].ends_with(http::DoubleCRLF)) << entries[0];  // the head only
    EXPECT_FALSE(entries[1].contains("expect:")) << entries[1];
    EXPECT_TRUE(entries[1].ends_with(kBody)) << entries[1];
  }
}

// Same for a request that the caller keeps: it still has its expectation, sent again by the next call.
TEST(HttpClientRawServerTest, ExpectationFailedLeavesAReusedRequestUnchanged) {
  static constexpr std::string_view kBody = "payload";
  ReceivedLog received;
  {
    RawServer server([&received](NativeHandle fd, int) {
      std::string request = test::RecvHead(fd);
      const bool expects = request.contains("\r\nexpect:");
      if (!expects) {
        RecvBody(fd, request, kBody.size());
      }
      received.add(std::move(request));
      SendAll(fd, expects ? "HTTP/1.1 417 Expectation Failed\r\ncontent-length: 0\r\n\r\n"
                          : "HTTP/1.1 200 OK\r\ncontent-length: 2\r\nconnection: close\r\n\r\nok");
      if (expects) {
        test::RecvUntilEnd(fd);
      }
    });
    HttpClientConfig cfg;
    cfg.expectContinueTimeout = std::chrono::seconds{20};
    HttpClient client(cfg);
    HttpRequest made = client.makeRequest(http::Method::POST, MakeUrl(server.port()));
    made.headerAddLine(http::Expect, http::h100_continue).body(kBody);
    const HttpRequest req = std::move(made);
    for (int idx = 0; idx < 2; ++idx) {
      const auto result = client.request(req);
      ASSERT_TRUE(result) << idx << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "ok");
      EXPECT_EQ(req.headerValueOrEmpty(http::Expect), http::h100_continue);
    }
  }
  const auto entries = received.entries();
  ASSERT_EQ(entries.size(), 4U);
  for (std::size_t idx = 0; idx < 4U; ++idx) {
    EXPECT_EQ(entries[static_cast<uint32_t>(idx)].contains("\r\nexpect:"), idx % 2U == 0) << idx;
  }
}

// The response of a cached request repeated without its expectation after a 417 is stored under the key of the request
// made, Expect header included: the same request is then served from the cache.
TEST(HttpClientRawServerTest, ExpectationFailedResponseIsCachedUnderTheKeyOfTheRequest) {
  static constexpr std::string_view kBody = "payload";
  ReceivedLog received;
  {
    RawServer server([&received](NativeHandle fd, int) {
      std::string request = test::RecvHead(fd);
      if (request.contains("\r\nexpect:")) {
        SendAll(fd, "HTTP/1.1 417 Expectation Failed\r\ncontent-length: 0\r\n\r\n");
        received.add(std::move(request));
        test::RecvUntilEnd(fd);  // until the client closes the connection
        return;
      }
      RecvBody(fd, request, kBody.size());
      received.add(std::move(request));
      SendAll(fd, kOkResponse);
      test::RecvUntilEnd(fd);
    });
    HttpClientConfig cfg;
    cfg.expectContinueTimeout = std::chrono::seconds{20};
    cfg.withCache(std::chrono::seconds{30});
    HttpClient client(cfg);
    for (int idx = 0; idx < 2; ++idx) {
      auto req = client.makeRequest(http::Method::GET, MakeUrl(server.port()));
      req.headerAddLine(http::Expect, http::h100_continue).body(kBody);
      const auto result = client.request(std::move(req));
      ASSERT_TRUE(result) << idx << ' ' << ErrcToStr(result.error());
      EXPECT_EQ(result->bodyInMemory(), "ok") << idx;
    }
    EXPECT_EQ(HttpClientTest::CacheEntries(client), 1U);
  }
  // The 417 and the repeated request of the first request only.
  EXPECT_EQ(received.entries().size(), 2U);
}

// A redirect turning the request into a body-less GET drops its 100-continue expectation, which a request without
// content must not carry (RFC 9110 §10.1.1).
TEST(HttpClientRawServerTest, RedirectToGetDropsTheExpectation) {
  ReceivedLog received;
  {
    RawServer server([&received](NativeHandle fd, int idx) {
      std::string request = test::RecvHead(fd);
      SendAll(fd, idx == 0 ? "HTTP/1.1 303 See Other\r\nlocation: /next\r\ncontent-length: 0\r\n\r\n" : kOkResponse);
      request += test::RecvUntilEnd(fd).data;
      received.add(std::move(request));
    });
    HttpClientConfig cfg;
    cfg.expectContinueTimeout = std::chrono::seconds{20};
    HttpClient client(cfg);
    auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/form"));
    req.headerAddLine(http::Expect, http::h100_continue).body("field=value", "application/x-www-form-urlencoded");
    const auto result = client.request(std::move(req));
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "ok");
  }
  const auto entries = received.entries();
  ASSERT_EQ(entries.size(), 2U);
  EXPECT_TRUE(entries[0].contains("\r\nexpect: 100-continue\r\n")) << entries[0];
  EXPECT_TRUE(entries[0].ends_with(http::DoubleCRLF)) << entries[0];  // the head only
  EXPECT_TRUE(entries[1].starts_with("GET /next HTTP/1.1\r\n")) << entries[1];
  EXPECT_FALSE(entries[1].contains("expect:")) << entries[1];
}

// A redirect turning the request into a body-less GET drops its trailers with the body.
TEST(HttpClientRawServerTest, RedirectToGetDropsTheTrailers) {
  ReceivedLog received;
  {
    RawServer server([&received](NativeHandle fd, int idx) {
      std::string request = test::RecvHead(fd);
      SendAll(fd, idx == 0
                      ? "HTTP/1.1 303 See Other\r\nlocation: /next\r\nconnection: close\r\ncontent-length: 0\r\n\r\n"
                      : kOkResponse);
      request += test::RecvUntilEnd(fd).data;
      received.add(std::move(request));
    });
    HttpClient client;
    auto req = client.makeRequest(http::Method::POST, MakeUrl(server.port(), "/form"));
    req.body("field=value", "application/x-www-form-urlencoded").trailerAddLine("x-checksum", "abc");
    const auto result = client.request(std::move(req));
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "ok");
  }
  const auto entries = received.entries();
  ASSERT_EQ(entries.size(), 2U);
  EXPECT_TRUE(entries[0].contains("\r\ntrailer: x-checksum\r\n")) << entries[0];
  EXPECT_TRUE(entries[0].ends_with("\r\n0\r\nx-checksum: abc\r\n\r\n")) << entries[0];
  EXPECT_TRUE(entries[1].starts_with("GET /next HTTP/1.1\r\n")) << entries[1];
  EXPECT_TRUE(entries[1].ends_with(http::DoubleCRLF)) << entries[1];  // the head only
  for (std::string_view field : {"trailer:", "transfer-encoding:", "content-length:", "content-type:", "x-checksum"}) {
    EXPECT_FALSE(entries[1].contains(field)) << field << '\n' << entries[1];
  }
}

// The server reads the request but never answers, then closes after the deadline. The deadline must win even
// if a descheduled client observes the late close as soon as its poll resumes.
TEST(HttpClientErrorE2ETest, ReadTimeoutReturnsError) {
  RawServer server([](NativeHandle fd, int) {
    test::RecvHead(fd);
    DrainUntilClosed(fd, 5000);  // stall until the client gives up: the server outlives the client's deadline
  });
  HttpClientConfig cfg;
  cfg.requestTimeout = std::chrono::milliseconds{150};
  HttpClient client(cfg);
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
}

namespace {

constexpr std::string_view kTrickleBody = "01234567890123456789012345678901234567890123456789";

// Sends a 200 response whose body trickles in one byte every `gap`, until the client stops reading it.
void TrickleResponse(NativeHandle fd, std::chrono::milliseconds gap) {
  test::RecvHead(fd);
  SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: " + std::to_string(kTrickleBody.size()) + "\r\n\r\n");
  for (const char& ch : kTrickleBody) {
    std::this_thread::sleep_for(gap);
    if (SafeSend(fd, &ch, 1) <= 0) {
      return;  // the client gave up and closed the connection
    }
  }
}

}  // namespace

// A slow but steady response outlasting the inactivity timeout completes: each received byte restarts it.
TEST(HttpClientErrorE2ETest, InactivityTimeoutLetsASteadySlowResponseComplete) {
  // The body takes at least 50 x 20 ms = 1 s, longer than the inactivity timeout, while each byte leaves 780 ms
  // to a thread descheduled on a loaded CI runner. Loaded macOS runners still stall longer than that at times, hence
  // up to 3 attempts: a client that would not restart the timer fails all of them, each outlasting the timeout.
  RawServer server([](NativeHandle fd, int) { TrickleResponse(fd, std::chrono::milliseconds{20}); });
  HttpClientConfig cfg;
  cfg.requestTimeout = std::chrono::seconds{30};
  cfg.inactivityTimeout = std::chrono::milliseconds{800};
  HttpClient client(cfg);
  auto result = client.get(MakeUrl(server.port()));
  for (int attempt = 1; attempt < 3 && !result && result.error() == HttpClientErrc::timeout; ++attempt) {
    result = client.get(MakeUrl(server.port()));
  }
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->bodyInMemory(), kTrickleBody);
}

// A stalled exchange fails after the inactivity timeout, long before the request timeout.
TEST(HttpClientErrorE2ETest, InactivityTimeoutFailsAStalledResponse) {
  RawServer server([](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 10\r\n\r\n0123");
    DrainUntilClosed(fd, 5000);  // stall until the client gives up: the server outlives the inactivity timeout
  });
  HttpClientConfig cfg;
  cfg.requestTimeout = std::chrono::seconds{20};
  cfg.inactivityTimeout = std::chrono::milliseconds{100};
  HttpClient client(cfg);
  const auto start = std::chrono::steady_clock::now();
  auto result = client.get(MakeUrl(server.port()));
  const auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
  EXPECT_LT(elapsed, std::chrono::seconds{5});
}

// The request timeout still bounds the whole exchange, however steady it is.
TEST(HttpClientErrorE2ETest, RequestTimeoutStillBoundsASteadyResponse) {
  RawServer server([](NativeHandle fd, int) { TrickleResponse(fd, std::chrono::milliseconds{40}); });
  HttpClientConfig cfg;
  cfg.requestTimeout = std::chrono::milliseconds{150};
  cfg.inactivityTimeout = std::chrono::seconds{5};
  HttpClient client(cfg);
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
}

// First request pools a keep-alive connection that the server then closes; the second request finds the
// pooled connection dead and transparently retries on a fresh one (the stale keep-alive race).
TEST(HttpClientErrorE2ETest, StaleKeepAliveConnectionRetriedOnFreshSucceeds) {
  RawServer server([](NativeHandle fd, int idx) {
    test::RecvHead(fd);
    SendAll(fd, idx == 0 ? "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nfirst"
                         : "HTTP/1.1 200 OK\r\ncontent-length: 6\r\n\r\nsecond");
  });
  HttpClientConfig cfg;
  cfg.requestTimeout = std::chrono::seconds{2};  // safety net so a worst-case stale read cannot hang
  HttpClient client(cfg);

  auto r1 = client.get(MakeUrl(server.port())).value();
  EXPECT_EQ(r1.status(), 200);
  EXPECT_EQ(r1.bodyInMemory(), "first");

  // Give the server's close of connection #0 time to reach the client before we reuse it.
  std::this_thread::sleep_for(std::chrono::milliseconds{50});

  auto r2 = client.get(MakeUrl(server.port())).value();
  EXPECT_EQ(r2.status(), 200);
  EXPECT_EQ(r2.bodyInMemory(), "second");
}

// First request pools a keep-alive connection; the server is then torn down entirely. The next request
// finds the pooled connection dead, retries on a fresh connect that is refused, and on the retry path
// drops the now-useless pooled bucket before the final (also failing) attempt.
TEST(HttpClientErrorE2ETest, RetryExhaustionDropsDeadPoolThenReturnsError) {
  auto server = std::make_unique<RawServer>([](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nfirst");
  });
  const uint16_t serverPort = server->port();

  HttpClientConfig cfg;
  cfg.connectTimeout = std::chrono::milliseconds{300};
  cfg.requestTimeout = std::chrono::seconds{2};
  HttpClient client(cfg);

  auto r1 = client.get(MakeUrl(serverPort)).value();
  EXPECT_EQ(r1.bodyInMemory(), "first");

  server.reset();  // dead pooled connection AND refused fresh connects
  std::this_thread::sleep_for(std::chrono::milliseconds{50});

  auto result = client.get(MakeUrl(serverPort));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectFailed);
}

// A request whose bytes were fully written must NOT be retried when the response then fails (here: a
// truncated body), even with the default retry budget - otherwise a non-idempotent POST would be silently
// re-submitted. The server must therefore observe exactly one connection.
TEST(HttpClientErrorE2ETest, RequestNotReSentAfterBytesWritten) {
  std::atomic<int> connections{0};
  RawServer server([&](NativeHandle fd, int) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    // Promise 100 body bytes but deliver 5 then close: the failure surfaces only after the full request
    // was written.
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 100\r\n\r\nshort");
  });
  HttpClient client;  // default retry policy: a sent request is never re-submitted
  auto result = client.post(MakeUrl(server.port()), "payload");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
  // Leave time for a (wrongful) retry connection to be accepted before asserting.
  std::this_thread::sleep_for(std::chrono::milliseconds{80});
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 1);
}

// The stale keep-alive race must still be handled for non-idempotent methods: a POST that finds its pooled
// connection already closed is transparently sent on a fresh connection (and exactly once).
TEST(HttpClientErrorE2ETest, PostOnStalePooledConnectionUsesFreshConnection) {
  RawServer server([](NativeHandle fd, int idx) {
    test::RecvHead(fd);
    SendAll(fd, idx == 0 ? "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok"
                         : "HTTP/1.1 201 Created\r\ncontent-length: 4\r\n\r\ndone");
  });
  HttpClient client;  // keep-alive on; the free pre-send stale-pool retry applies even to POST
  EXPECT_EQ(client.post(MakeUrl(server.port()), "a").value().status(), 200);  // pools the connection
  std::this_thread::sleep_for(std::chrono::milliseconds{60});                 // let the server close conn #0
  const HttpResponse r2 = client.post(MakeUrl(server.port()), "b").value();   // stale pool -> fresh connection
  EXPECT_EQ(r2.status(), 201);
  EXPECT_EQ(r2.bodyInMemory(), "done");
}

namespace {
// A server answering the first request of its first connection, then closing that connection after reading the next
// request, once it sent it 'answerBeforeClose': the closing of a persistent connection that the staleness check of the
// client cannot see, as when the idle timeout of a server expires while the request is on its way. Its other
// connections answer "second". Counts the connections in 'connections'.
std::unique_ptr<RawServer> ServerClosingThePooledConnection(std::atomic<int>& connections,
                                                            std::string_view answerBeforeClose = {}) {
  return std::make_unique<RawServer>([&connections, answerBeforeClose](NativeHandle fd, int idx) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    if (idx != 0) {
      SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 6\r\n\r\nsecond");
      return;
    }
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nfirst");
    test::RecvHead(fd);
    if (!answerBeforeClose.empty()) {
      SendAll(fd, answerBeforeClose);
    }
  });
}
}  // namespace

// An idempotent request on a pooled connection that the server closes without sending any byte of a response is sent
// again on a new connection, without consuming the retry budget: the server did not answer it (RFC 9112 §9.3.1).
TEST(HttpClientErrorE2ETest, IdempotentRequestUnansweredOnPooledConnectionIsRetried) {
  std::atomic<int> connections{0};
  const auto server = ServerClosingThePooledConnection(connections);
  HttpClient client;  // maxAttempts = 1: no backoff retry
  EXPECT_EQ(client.get(MakeUrl(server->port())).value().bodyInMemory(), "first");
  const auto second = client.get(MakeUrl(server->port()));
  ASSERT_TRUE(second) << ErrcToStr(second.error());
  EXPECT_EQ(second->bodyInMemory(), "second");
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 2);
}

// A request of another method may have been processed by the server closing its connection without answering: it fails
// instead of being sent again.
TEST(HttpClientErrorE2ETest, NonIdempotentRequestUnansweredOnPooledConnectionIsNotRetried) {
  std::atomic<int> connections{0};
  const auto server = ServerClosingThePooledConnection(connections);
  HttpClient client;
  EXPECT_EQ(client.post(MakeUrl(server->port()), "a").value().bodyInMemory(), "first");
  const auto second = client.post(MakeUrl(server->port()), "b");
  ASSERT_FALSE(second);
  EXPECT_EQ(second.error(), HttpClientErrc::connectionClosed);
  // Leave time for a (wrongful) retry connection to be accepted before asserting.
  std::this_thread::sleep_for(std::chrono::milliseconds{80});
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 1);
}

// A response started then cut by the closing of the connection is not retried, even for an idempotent request.
TEST(HttpClientErrorE2ETest, IdempotentRequestPartlyAnsweredOnPooledConnectionIsNotRetried) {
  std::atomic<int> connections{0};
  const auto server = ServerClosingThePooledConnection(connections, "HTTP/1.1 200 OK\r\n");
  HttpClient client;
  EXPECT_EQ(client.get(MakeUrl(server->port())).value().bodyInMemory(), "first");
  const auto second = client.get(MakeUrl(server->port()));
  ASSERT_FALSE(second);
  EXPECT_EQ(second.error(), HttpClientErrc::connectionClosed);
  std::this_thread::sleep_for(std::chrono::milliseconds{80});
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 1);
}

namespace {
// A small backoff config for retry tests: a couple of attempts with a near-zero delay so the tests stay
// fast while still exercising the sleep path (a 1ms sleep is still a real sleep_for call).
RetryConfig FastRetry(uint32_t maxAttempts) {
  RetryConfig retry;
  retry.maxAttempts = maxAttempts;
  retry.baseDelay = std::chrono::milliseconds{1};
  retry.maxDelay = std::chrono::milliseconds{4};
  return retry;
}
}  // namespace

// A retryable status (503) recovered on the *same* kept-alive connection: the server answers 503 then 200
// over one connection, so the client retries by reusing the pooled connection (it is never stale here).
TEST(HttpClientErrorE2ETest, StatusRetryReusesKeepAliveConnection) {
  std::atomic<int> connections{0};
  RawServer server([&](NativeHandle fd, int) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 503 Service Unavailable\r\ncontent-length: 0\r\n\r\n");
    test::RecvHead(fd);  // the retry arrives on the same kept-alive connection
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok");
  });
  HttpClientConfig cfg;
  cfg.withRetry(FastRetry(2));  // 429 / 503 are retried by default
  HttpClient client(cfg);

  const auto result = client.get(MakeUrl(server.port()));
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->bodyInMemory(), "ok");
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 1);  // reused the one connection
}

// A retry budget that runs out hands back the last (retryable) response in the success state -- a 503 is a
// normal HttpResponse, not an HttpClientErrc. `Connection: close` forces each retry onto a fresh connection.
TEST(HttpClientErrorE2ETest, StatusRetryExhaustedReturnsLastResponse) {
  std::atomic<int> connections{0};
  RawServer server([&](NativeHandle fd, int) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 503 Service Unavailable\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
  });
  HttpClientConfig cfg;
  cfg.withRetry(FastRetry(2));
  HttpClient client(cfg);

  const auto result = client.get(MakeUrl(server.port()));
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status(), 503);
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 2);  // initial attempt + one retry
}

// A status outside the retry set (500 is not in the default {429, 503}) is returned immediately, untouched.
TEST(HttpClientErrorE2ETest, StatusNotInRetrySetIsNotRetried) {
  std::atomic<int> connections{0};
  RawServer server([&](NativeHandle fd, int) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 500 Internal Server Error\r\ncontent-length: 0\r\nconnection: close\r\n\r\n");
  });
  HttpClientConfig cfg;
  cfg.withRetry(FastRetry(3));
  HttpClient client(cfg);

  const auto result = client.get(MakeUrl(server.port()));
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status(), 500);
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 1);
}

// A delta-seconds Retry-After is honored (and capped at maxDelay): with maxDelay = 10ms a "retry-after: 5"
// is clamped to 10 ms, so the retry still happens promptly and recovers on the same conn.
TEST(HttpClientErrorE2ETest, StatusRetryHonorsRetryAfter) {
  for (std::string_view retryAfterValue : {"5", "5invalid"}) {
    RawServer server([retryAfterValue](NativeHandle fd, int) {
      test::RecvHead(fd);
      RawChars data;
      data.append("HTTP/1.1 503 Service Unavailable\r\ncontent-length: 0\r\nretry-after: ");
      data.append(retryAfterValue);
      data.append("\r\n\r\n");
      SendAll(fd, data);
      test::RecvHead(fd);
      SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 4\r\n\r\ndone");
    });
    RetryConfig retry = FastRetry(2);
    retry.maxDelay = std::chrono::milliseconds{10};  // Retry-After: 5s is clamped to this
    HttpClientConfig cfg;
    cfg.withRetry(retry);
    HttpClient client(cfg);

    const auto start = std::chrono::steady_clock::now();
    const auto result = client.get(MakeUrl(server.port()));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status(), 200);
    EXPECT_EQ(result->bodyInMemory(), "done");
    // The 5-second Retry-After was capped to maxDelay (10ms): the whole exchange must finish promptly, not
    // after a literal 5s sleep.
    EXPECT_LT(elapsed, std::chrono::seconds{2});
  }
}

// A retryable status with keep-alive disabled and Retry-After honoring turned off: the client drops the
// (non-poolable) connection between attempts and ignores the server's Retry-After, using its own computed
// backoff instead. Two fresh connections; the long Retry-After never delays the retry.
TEST(HttpClientErrorE2ETest, StatusRetryWithoutKeepAliveIgnoresRetryAfter) {
  std::atomic<int> connections{0};
  RawServer server([&](NativeHandle fd, int idx) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    SendAll(fd, idx == 0 ? "HTTP/1.1 503 Service Unavailable\r\ncontent-length: 0\r\nretry-after: 9\r\n\r\n"
                         : "HTTP/1.1 200 OK\r\ncontent-length: 2\r\n\r\nok");
  });
  RetryConfig retry = FastRetry(2);
  retry.honorRetryAfter = false;  // ignore the server's Retry-After header; use computed backoff
  HttpClientConfig cfg;
  cfg.keepAlive = false;  // no pooling: each attempt runs on (and drops) a fresh connection
  cfg.withRetry(retry);
  HttpClient client(cfg);

  const auto start = std::chrono::steady_clock::now();
  const auto result = client.get(MakeUrl(server.port()));
  const auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->bodyInMemory(), "ok");
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 2);  // two fresh connections, no reuse
  EXPECT_LT(elapsed, std::chrono::seconds{1});                // Retry-After: 9s was ignored, not honored
}

// A post-send failure on an *idempotent* method (GET) is retried only when the caller opts in: the first
// connection truncates its response, the second answers fully.
TEST(HttpClientErrorE2ETest, IdempotentPostSendFailureRetriedWhenEnabled) {
  std::atomic<int> connections{0};
  RawServer server([&](NativeHandle fd, int idx) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    SendAll(fd, idx == 0 ? "HTTP/1.1 200 OK\r\ncontent-length: 100\r\n\r\nshort"  // truncated -> malformed
                         : "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nhello");
  });
  RetryConfig retry = FastRetry(2);
  retry.retryIdempotentAfterSend = true;
  HttpClientConfig cfg;
  cfg.withRetry(retry);
  HttpClient client(cfg);

  const auto result = client.get(MakeUrl(server.port()));
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status(), 200);
  EXPECT_EQ(result->bodyInMemory(), "hello");
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 2);
}

// A non-idempotent method (POST) is never re-submitted after its bytes were written, even with
// retryIdempotentAfterSend enabled: the truncated response surfaces as an error and the server sees one conn.
TEST(HttpClientErrorE2ETest, NonIdempotentPostSendFailureNotRetried) {
  std::atomic<int> connections{0};
  RawServer server([&](NativeHandle fd, int) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 100\r\n\r\nshort");
  });
  RetryConfig retry = FastRetry(3);
  retry.retryIdempotentAfterSend = true;  // still excludes POST (not idempotent)
  HttpClientConfig cfg;
  cfg.withRetry(retry);
  HttpClient client(cfg);

  const auto result = client.post(MakeUrl(server.port()), "payload");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
  std::this_thread::sleep_for(std::chrono::milliseconds{80});
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 1);
}

// A connect failure is a pre-send failure, so it is retried (with backoff) up to the attempt budget before
// surfacing. Jitter is enabled to drive the backoff PRNG. The origin is a torn-down server (refused connects).
TEST(HttpClientErrorE2ETest, ConnectFailureRetriedThenExhausted) {
  auto server = std::make_unique<RawServer>([](NativeHandle fd, int) { test::RecvHead(fd); });
  const uint16_t serverPort = server->port();
  server.reset();  // nothing listens on `port` now: every connect is refused
  std::this_thread::sleep_for(std::chrono::milliseconds{50});

  RetryConfig retry = FastRetry(3);
  retry.jitter = 0.5F;  // exercise the jitter PRNG path
  HttpClientConfig cfg;
  cfg.connectTimeout = std::chrono::milliseconds{200};
  cfg.withRetry(retry);
  HttpClient client(cfg);

  const auto result = client.get(MakeUrl(serverPort));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectFailed);
}

// An IPv6 literal authority must be bracketed in the Host header: "host: [::1]:<port>", never "::1:<port>".
// (aeronet emits header names in their lowercase form, valid per RFC 7230 as field names are case-insensitive.)
TEST(HttpClientErrorE2ETest, Ipv6LiteralHostHeaderIsBracketed) {
  std::mutex mtx;
  std::string capturedHead;
  RawServer server(
      [&](NativeHandle fd, int) {
        std::string head = test::RecvHead(fd);
        {
          const std::scoped_lock lock(mtx);
          capturedHead = std::move(head);
        }
        SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n");
      },
      AF_INET6);
  if (!server.listening()) {
    GTEST_SKIP() << "no IPv6 loopback available";
  }
  HttpClient client;
  const std::string url = "http://[::1]:" + std::to_string(server.port()) + "/";
  EXPECT_EQ(client.get(url).value().status(), 200);

  const std::scoped_lock lock(mtx);
  const std::string expected = "host: [::1]:" + std::to_string(server.port()) + "\r\n";
  EXPECT_NE(capturedHead.find(expected), std::string::npos) << "request head was:\n" << capturedHead;
}

// --- Response body sinks (HTTP/1.1) ---------------------------------------------------------------------------------

namespace {

// Serializes `body` with chunked framing, in chunks of `chunkSize` bytes.
std::string Chunked(std::string_view body, std::size_t chunkSize) {
  std::string out;
  for (std::size_t off = 0; off < body.size(); off += chunkSize) {
    const std::string_view chunk = body.substr(off, chunkSize);
    char hex[32];
    out.append(hex, ToLowerHex(chunk.size(), hex)).append(http::CRLF).append(chunk).append(http::CRLF);
  }
  return out + "0\r\n\r\n";
}

// Response with a content-coded body (`encodingName` may be stacked) framed by Content-Length. It announces the close
// RawServer does after each response, so that a client never reuses the connection while the server closes it.
std::string EncodedResponse(std::string_view encodingName, std::string_view encodedBody) {
  std::string raw = "HTTP/1.1 200 OK\r\ncontent-type: text/csv\r\nconnection: close\r\ncontent-encoding: ";
  raw.append(encodingName).append("\r\ncontent-length: ").append(std::to_string(encodedBody.size()));
  return raw.append("\r\n\r\n").append(encodedBody);
}

}  // namespace

// A body far larger than maxResponseBytes is delivered piece by piece, without being buffered: the client scratch
// buffers stay small, and the returned response only holds the head.
TEST_F(HttpClientE2ETest, SinkStreamsLargeBodyBeyondMaxResponseBytes) {
  HttpClientConfig cfg;
  cfg.maxResponseBytes = 4096;
  cfg.withDecompression(false);  // no Accept-Encoding: the server sends the body uncompressed
  HttpClient client(cfg);
  test::CollectingBodySink sink;
  auto result = client.get(Url("/large-identity"), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->status(), 200);
  EXPECT_TRUE(result->bodyInMemory().empty());
  EXPECT_EQ(sink.headCalls, 1U);
  EXPECT_EQ(sink.status, 200);
  EXPECT_FALSE(sink.headHasBody);
  EXPECT_EQ(sink.contentType, "application/octet-stream");
  EXPECT_EQ(sink.bodySize, LargeIdentityResponseBody().size());  // its Content-Length
  EXPECT_EQ(sink.body, LargeIdentityResponseBody());
  EXPECT_GT(sink.bodyCalls, 1U);
  EXPECT_LT(HttpClientTest::ScratchCapacity(client), 256UL * 1024UL);

  // The same client keeps buffering the bodies of regular requests, and the connection was reused.
  auto buffered = client.get(Url("/hello"));
  ASSERT_TRUE(buffered);
  EXPECT_EQ(buffered->bodyInMemory(), "world");
  EXPECT_EQ(HttpClientTest::IdleConnections(client), 1U);
}

TEST(HttpClientSinkE2ETest, ChunkedAndUntilCloseBodiesAreStreamed) {
  const std::string payload = test::MakePatternedPayload(300000);
  RawServer server([&payload](NativeHandle fd, int idx) {
    test::RecvHead(fd);
    if (idx == 0) {
      SendAll(fd,
              "HTTP/1.1 200 OK\r\ncontent-type: text/csv\r\ntransfer-encoding: chunked\r\nconnection: close\r\n\r\n" +
                  Chunked(payload, 7001));
    } else {
      SendAll(fd, "HTTP/1.1 200 OK\r\nconnection: close\r\n\r\n" + payload);  // delimited by the close
    }
  });
  HttpClientConfig cfg;
  cfg.maxResponseBytes = 1024;
  HttpClient client(cfg);
  for (int idx = 0; idx < 2; ++idx) {
    test::CollectingBodySink sink;
    auto result = client.get(MakeUrl(server.port()), sink);
    ASSERT_TRUE(result) << idx << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(sink.body, payload) << idx;
    EXPECT_EQ(sink.contentType, idx == 0 ? "text/csv" : "application/octet-stream") << idx;
    EXPECT_EQ(sink.bodySize, ResponseBodyInfo::kUnknownSize) << idx;
    EXPECT_LT(HttpClientTest::ScratchCapacity(client), 128UL * 1024UL) << idx;
  }
}

// A content-coded body is decoded as it arrives, whatever its framing, and the head given to the sink no longer has
// a Content-Encoding. Without decompression, the coded bytes are delivered as received.
TEST(HttpClientSinkE2ETest, ContentCodedBodiesAreDecodedAsTheyArrive) {
  // Partly random so that the encoded body spans many reads.
  const RawChars mixed = test::MakeMixedPayload(200000, 800000);
  const std::string payload(std::string_view{mixed});
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars encoded = test::Compress(enc, payload);
    // Codings are case-insensitive: the chunked response sends it upper-cased, the sink sees it lower-cased.
    std::string upperCaseEnc(GetEncodingStr(enc));
    std::ranges::transform(upperCaseEnc, upperCaseEnc.begin(), [](char ch) { return toupper(ch); });
    for (const bool chunked : {false, true}) {
      RawServer server([&](NativeHandle fd, int) {
        test::RecvHead(fd);
        if (chunked) {
          SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-encoding: " + upperCaseEnc +
                          "\r\ntransfer-encoding: chunked\r\n\r\n" + Chunked(std::string_view(encoded), 4093));
        } else {
          SendAll(fd, EncodedResponse(GetEncodingStr(enc), std::string_view(encoded)));
        }
      });
      for (const bool decode : {true, false}) {
        HttpClientConfig cfg;
        cfg.maxResponseBytes = 8192;
        cfg.decompression.enable = decode;
        HttpClient client(cfg);
        test::CollectingBodySink sink;
        auto result = client.get(MakeUrl(server.port()), sink);
        const std::string ctx =
            std::string(GetEncodingStr(enc)) + (chunked ? " chunked" : " length") + (decode ? " decoded" : " raw");
        ASSERT_TRUE(result) << ctx << ' ' << ErrcToStr(result.error());
        if (decode) {
          EXPECT_EQ(sink.body.size(), payload.size()) << ctx;
          EXPECT_TRUE(sink.body == payload) << ctx;
          EXPECT_TRUE(sink.contentEncoding.empty()) << ctx;
          EXPECT_TRUE(result->headerValueOrEmpty(http::ContentEncoding).empty()) << ctx;
          // The Content-Length counts the coded bytes: the size of the decoded body is not known in advance.
          EXPECT_EQ(sink.bodySize, ResponseBodyInfo::kUnknownSize) << ctx;
          // The coding, lower-cased, and the size of the coded body: in the head from its Content-Length, at the end of
          // the body otherwise.
          EXPECT_EQ(sink.originalEncoding, GetEncodingStr(enc)) << ctx;
          EXPECT_EQ(sink.originalEncodedLength, chunked ? std::string() : std::to_string(encoded.size())) << ctx;
          EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), std::to_string(encoded.size()))
              << ctx;
          EXPECT_EQ(NbHeaderLines(*result, http::OriginalEncodedLengthHeaderName), 1U) << ctx;
        } else {
          EXPECT_TRUE(sink.body == std::string_view(encoded)) << ctx;
          EXPECT_EQ(sink.contentEncoding, GetEncodingStr(enc)) << ctx;
          EXPECT_TRUE(sink.originalEncoding.empty()) << ctx;
          EXPECT_FALSE(result->headerValue(http::OriginalEncodingHeaderName)) << ctx;
          EXPECT_FALSE(result->headerValue(http::OriginalEncodedLengthHeaderName)) << ctx;
          EXPECT_EQ(sink.bodySize, chunked ? ResponseBodyInfo::kUnknownSize : static_cast<std::size_t>(encoded.size()))
              << ctx;
        }
      }
    }
  }
}

// A content coding cut short is reported as malformed (the framing itself is complete), after the sink received the
// head and the decodable part of the body.
TEST(HttpClientSinkE2ETest, TruncatedContentCodingIsMalformed) {
  const RawChars mixed = test::MakeMixedPayload(60000, 40000);
  const std::string_view payload{mixed};
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars encoded = test::Compress(enc, payload);
    for (const std::size_t cut : {std::size_t{1}, std::size_t{4}, static_cast<std::size_t>(encoded.size() / 2)}) {
      const std::string_view truncated = std::string_view(encoded).substr(0, encoded.size() - cut);
      RawServer server([&](NativeHandle fd, int) {
        test::RecvHead(fd);
        SendAll(fd, EncodedResponse(GetEncodingStr(enc), truncated));
      });
      HttpClient client;
      test::CollectingBodySink sink;
      auto result = client.get(MakeUrl(server.port()), sink);
      ASSERT_FALSE(result) << GetEncodingStr(enc) << " cut " << cut;
      EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse) << GetEncodingStr(enc) << " cut " << cut;
      EXPECT_EQ(sink.headCalls, 1U) << GetEncodingStr(enc);
      EXPECT_TRUE(payload.starts_with(sink.body)) << GetEncodingStr(enc) << " cut " << cut;

      // A buffered body is rejected the same way.
      auto buffered = client.get(MakeUrl(server.port()));
      ASSERT_FALSE(buffered) << GetEncodingStr(enc) << " cut " << cut;
      EXPECT_EQ(buffered.error(), HttpClientErrc::malformedResponse) << GetEncodingStr(enc) << " cut " << cut;
    }
  }
}

// A streamed content-coded body that turns out to be empty is delivered as such, like a buffered one: there is no coded
// stream to check.
TEST(HttpClientSinkE2ETest, EmptyStreamedContentCodedBodyIsAccepted) {
  for (const Encoding enc : test::SupportedEncodings()) {
    RawServer server([enc](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-encoding: " + std::string(GetEncodingStr(enc)) +
                      "\r\ntransfer-encoding: chunked\r\nconnection: close\r\n\r\n0\r\n\r\n");
    });
    HttpClient client;
    test::CollectingBodySink sink;
    auto result = client.get(MakeUrl(server.port()), sink);
    ASSERT_TRUE(result) << GetEncodingStr(enc) << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(sink.headCalls, 1U) << GetEncodingStr(enc);
    EXPECT_EQ(sink.bodyCalls, 0U) << GetEncodingStr(enc);
    EXPECT_TRUE(sink.contentEncoding.empty()) << GetEncodingStr(enc);
    // The coding is told, not the size of an empty body.
    EXPECT_EQ(sink.originalEncoding, GetEncodingStr(enc));
    EXPECT_TRUE(sink.originalEncodedLength.empty());
    EXPECT_FALSE(result->headerValue(http::OriginalEncodedLengthHeaderName));
  }
}

// The sink can stop a decoded body: the request fails with aborted.
TEST(HttpClientSinkE2ETest, SinkCanStopADecodedBody) {
  const RawChars mixed = test::MakeMixedPayload(60000, 60000);  // the coded body spans many reads
  const std::string_view payload{mixed};
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars encoded = test::Compress(enc, payload);
    RawServer server([&](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, EncodedResponse(GetEncodingStr(enc), std::string_view(encoded)));
    });
    HttpClientConfig cfg;
    cfg.minReadChunkBytes = 4096;
    HttpClient client(cfg);
    test::CollectingBodySink sink;
    sink.stopAfterBytes = 20000;
    auto result = client.get(MakeUrl(server.port()), sink);
    ASSERT_FALSE(result) << GetEncodingStr(enc);
    EXPECT_EQ(result.error(), HttpClientErrc::aborted) << GetEncodingStr(enc);
    // A decoder may output a whole block at once (up to 128 KiB for zstd): the sink stops after at least its limit.
    EXPECT_GE(sink.body.size(), 20000U) << GetEncodingStr(enc);
    EXPECT_TRUE(payload.starts_with(sink.body)) << GetEncodingStr(enc);
  }
}

// The decompression limits still apply to a streamed body.
TEST(HttpClientSinkE2ETest, DecompressionLimitsApplyToStreamedBodies) {
  const std::size_t rawSize = 1UL << 20U;
  const std::string payload = test::MakePatternedPayload(rawSize);
  HttpClientConfig cfg;
  cfg.decompression.decoderChunkSize = 4096;

  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars encoded = test::Compress(enc, payload);
    RawServer server([&](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, EncodedResponse(GetEncodingStr(enc), std::string_view(encoded)));
    });
    for (int scenario = 0; scenario < 2; ++scenario) {
      if (scenario == 0) {
        // max decompressed bytes exceeded
        cfg.decompression.maxExpansionRatio = 1e9;
        cfg.decompression.maxDecompressedBytes = 100000;
      } else if (scenario == 1) {
        // max expansion ratio exceeded
        cfg.decompression.maxExpansionRatio = 2.0;
        cfg.decompression.maxDecompressedBytes = rawSize;
      }
      HttpClient client(cfg);
      test::CollectingBodySink sink;
      auto result = client.get(MakeUrl(server.port()), sink);
      ASSERT_FALSE(result) << GetEncodingStr(enc) << ' ' << scenario;
      EXPECT_EQ(result.error(), HttpClientErrc::responseTooLarge) << GetEncodingStr(enc) << ' ' << scenario;
      EXPECT_LE(sink.body.size(), cfg.decompression.maxDecompressedBytes) << GetEncodingStr(enc);
    }
  }
}

// The client decodes the start of a body before waiting for the rest of it.
TEST(HttpClientRawServerTest, BodyIsDecodedWhileItsEndIsAwaited) {
  const RawChars payload = test::MakeRandomPayload(200000);
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars encoded = test::Compress(enc, std::string_view(payload));
    const std::string response = EncodedResponse(GetEncodingStr(enc), std::string_view(encoded));
    const std::string_view start = std::string_view(response).substr(0, response.size() / 2U);

    RawServer stalledServer([start](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, start);
      test::WaitReadable(fd, 20000);  // until the client gives up
    });
    // Tried again on a machine too slow to receive the start of the body in time.
    bool decoded = false;
    for (const int timeoutMs : {100, 200, 500, 1000, 2000, 5000}) {
      HttpClientConfig cfg;
      cfg.requestTimeout = std::chrono::milliseconds{timeoutMs};
      HttpClient client(cfg);
      const auto result = client.get(MakeUrl(stalledServer.port()));
      ASSERT_FALSE(result) << GetEncodingStr(enc);
      EXPECT_EQ(result.error(), HttpClientErrc::timeout) << GetEncodingStr(enc);
      decoded = HttpClientTest::DecodeBufferCapacity(client) != 0;
      if (decoded) {
        // What the failed exchange left does not prevent its memory from being released.
        for (int call = 0; call < 32; ++call) {
          client.releaseUnusedMemory();
        }
        EXPECT_LE(HttpClientTest::ScratchCapacity(client), 8192U) << GetEncodingStr(enc);
        break;
      }
    }
    EXPECT_TRUE(decoded) << GetEncodingStr(enc);

    RawServer slowServer([start, &response](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, start);
      std::this_thread::sleep_for(std::chrono::milliseconds{10});
      SendAll(fd, std::string_view(response).substr(start.size()));
    });
    HttpClient client;
    for (int request = 0; request < 2; ++request) {
      const auto result = client.get(MakeUrl(slowServer.port()));
      ASSERT_TRUE(result) << GetEncodingStr(enc);
      EXPECT_TRUE(result->bodyInMemory() == std::string_view(payload)) << GetEncodingStr(enc);
    }
  }
}

#ifdef AERONET_LINUX
// The end of a response received before the deadline of the request is not lost when the start of its body is still
// being decoded at that time.
TEST(HttpClientRawServerTest, DeadlineReachedWhileDecodingAhead) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  // The zeroes, decoded with the first piece, take most of the time of the exchange.
  std::string payload(64UL << 20U, '\0');
  payload.append(std::string_view(test::MakeRandomPayload(50000)));
  const Encoding enc = test::SupportedEncodings().front();
  const RawChars encoded = test::Compress(enc, payload);
  const std::string response = EncodedResponse(GetEncodingStr(enc), std::string_view(encoded));
  RawServer server([&response](NativeHandle fd, int) {
    test::RecvHead(fd);
    const std::string_view start = std::string_view(response).substr(0, response.size() - 100U);
    SendAll(fd, start);
    std::this_thread::sleep_for(std::chrono::microseconds{500});  // for the client to wait for the end
    SendAll(fd, std::string_view(response).substr(start.size()));
  });

  HttpClientConfig cfg;
  cfg.decompression.maxExpansionRatio = 1e9;
  bool completed = false;
  for (int attempt = 0; attempt < 10 && !completed; ++attempt) {  // again if the end comes after the deadline
    cfg.requestTimeout = std::chrono::seconds{30};
    const auto start = std::chrono::steady_clock::now();
    ASSERT_TRUE(HttpClient(cfg).get(MakeUrl(server.port())));
    cfg.requestTimeout = std::chrono::ceil<HttpClientConfig::Duration>((std::chrono::steady_clock::now() - start) / 3);
    const auto result = HttpClient(cfg).get(MakeUrl(server.port()));
    completed = result.has_value() && result->bodyInMemory() == payload;
  }
  EXPECT_TRUE(completed);
}
#endif

// maxExpansionRatio stops the decoding of a streamed bomb at its limit: a read of a few KiB is not inflated to the 4
// MiB it holds before the ratio is checked.
TEST(HttpClientSinkE2ETest, ExpansionRatioStopsTheDecodingOfAStreamedBomb) {
  static constexpr std::size_t kPlainSize = 4UL << 20U;
  const std::string zeroes(kPlainSize, '\0');
  HttpClientConfig cfg;
  cfg.decompression.maxExpansionRatio = 10.0;
  cfg.decompression.maxDecompressedBytes = 1UL << 30U;
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars encoded = test::Compress(enc, zeroes);
    ASSERT_LT(encoded.size(), cfg.decompression.decoderChunkSize) << GetEncodingStr(enc);
    RawServer server([&](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, EncodedResponse(GetEncodingStr(enc), std::string_view(encoded)));
    });
    HttpClient client(cfg);
    test::CollectingBodySink sink;
    auto result = client.get(MakeUrl(server.port()), sink);
    ASSERT_FALSE(result) << GetEncodingStr(enc);
    EXPECT_EQ(result.error(), HttpClientErrc::responseTooLarge) << GetEncodingStr(enc);
    // While the body arrives, the ratio is the one of at least one decoder chunk of input.
    const auto allowed =
        static_cast<std::size_t>(cfg.decompression.maxExpansionRatio * cfg.decompression.decoderChunkSize);
    EXPECT_LT(HttpClientTest::ScratchCapacity(client), 2 * allowed) << GetEncodingStr(enc);
  }
}

#ifdef AERONET_ENABLE_ZLIB
// RFC 9110 §8.4.1.3: x-gzip is gzip for a recipient, and the empty elements of a Content-Encoding list are ignored
// (RFC 9110 §5.6.1.2), for a body streamed to a sink (a single coding) and a buffered one.
TEST(HttpClientSinkE2ETest, XGzipAndEmptyCodingElementsAreDecoded) {
  const std::string payload = test::MakePatternedPayload(50000);
  const RawChars gzipped = test::Compress(Encoding::gzip, payload);
  const RawChars deflated = test::Compress(Encoding::deflate, payload);
  for (std::string_view contentEncoding : {"x-gzip", "X-Gzip", ", x-gzip,", "gzip,,identity", ",deflate"}) {
    SCOPED_TRACE(contentEncoding);
    const std::string_view encoded(contentEncoding.contains("deflate") ? deflated : gzipped);
    RawServer server([&](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, EncodedResponse(contentEncoding, encoded));
    });
    HttpClient client;
    test::CollectingBodySink sink;
    auto result = client.get(MakeUrl(server.port()), sink);
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_TRUE(sink.body == payload);
    EXPECT_TRUE(sink.contentEncoding.empty());

    result = client.get(MakeUrl(server.port()));
    ASSERT_TRUE(result) << ErrcToStr(result.error());
    EXPECT_TRUE(result->bodyInMemory() == payload);
  }
}
#endif

// Stacked content codings are buffered and decoded whole, then delivered in one piece.
TEST(HttpClientSinkE2ETest, StackedContentCodingsAreBufferedThenDelivered) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  const Encoding enc = test::SupportedEncodings().front();
  const std::string payload = test::MakePatternedPayload(50000);
  const RawChars encoded = test::Compress(enc, payload);
  RawServer server([&](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd,
            EncodedResponse(std::string("identity, ") + std::string(GetEncodingStr(enc)), std::string_view(encoded)));
  });
  HttpClient client;
  test::CollectingBodySink sink;
  auto result = client.get(MakeUrl(server.port()), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(sink.body, payload);
  EXPECT_EQ(sink.bodyCalls, 1U);
  EXPECT_EQ(sink.contentType, "text/csv");
  EXPECT_EQ(sink.bodySize, payload.size());                             // decoded whole before its delivery
  EXPECT_TRUE(HttpClientTest::InScratch(client, sink.firstChunkData));  // delivered from the decoding buffer
  EXPECT_TRUE(sink.contentEncoding.empty());
  // Decoded whole: the head tells the codings as received, and the size of the coded body.
  EXPECT_EQ(sink.originalEncoding, "identity, " + std::string(GetEncodingStr(enc)));
  EXPECT_EQ(sink.originalEncodedLength, std::to_string(encoded.size()));
  EXPECT_EQ(NbHeaderLines(*result, http::OriginalEncodedLengthHeaderName), 1U);
  EXPECT_FALSE(sink.headHasBody);
  EXPECT_TRUE(result->bodyInMemory().empty());

  // A sink refusing the buffered response, at its head or at its body, stops the request.
  for (const bool atHead : {true, false}) {
    test::CollectingBodySink refusing;
    refusing.acceptHead = !atHead;
    refusing.stopAfterBytes = 1;
    result = client.get(MakeUrl(server.port()), refusing);
    ASSERT_FALSE(result) << atHead;
    EXPECT_EQ(result.error(), HttpClientErrc::aborted) << atHead;
  }
}

#ifdef AERONET_LINUX
// Writing to a closed pipe fails in both callbacks instead of raising SIGPIPE, which terminates the process by default.
// The head of a response without body is delivered once its exchange is over.
TEST(HttpClientSinkE2ETest, WriteToAClosedPipeStopsTheTransferWithoutSigpipe) {
  class PipeSink final : public ResponseBodySink {
   public:
    PipeSink(int fd, bool writeHead) noexcept : _fd(fd), _writeHead(writeHead) {}

    bool onHead(const HttpResponse& head, const ResponseBodyInfo& /*info*/) override {
      return !_writeHead || write(head.reason());
    }

    bool onBody(std::string_view chunk) override { return write(chunk); }

   private:
    [[nodiscard]] bool write(std::string_view data) const { return ::write(_fd, data.data(), data.size()) != -1; }

    int _fd;
    bool _writeHead;
  };

  int fds[2];
  ASSERT_EQ(::pipe(fds), 0);
  ::close(fds[0]);
  const BaseFd pipeFd(fds[1]);
  test::DefaultSigpipeScope sigpipeScope;  // a SIGPIPE reaching the process terminates the test
  for (const bool hasBody : {true, false}) {
    RawServer server([hasBody](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, hasBody ? "HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\nhello" : "HTTP/1.1 204 No Content\r\n\r\n");
    });
    HttpClient client;
    PipeSink sink(pipeFd.fd(), !hasBody);
    const auto result = client.get(MakeUrl(server.port()), sink);
    ASSERT_FALSE(result) << hasBody;
    EXPECT_EQ(result.error(), HttpClientErrc::aborted) << hasBody;
    EXPECT_FALSE(test::IsSigpipeBlocked()) << hasBody;
    EXPECT_FALSE(test::IsSigpipePending()) << hasBody;
  }
}
#endif

// A body buffered for a sink without Content-Type is delivered as application/octet-stream, like a streamed one.
TEST(HttpClientSinkE2ETest, BufferedBodyWithoutContentTypeIsOctetStream) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  const Encoding enc = test::SupportedEncodings().front();
  const std::string payload = test::MakePatternedPayload(10000);
  const RawChars encoded = test::Compress(enc, payload);
  RawServer server([&](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-encoding: identity, " + std::string(GetEncodingStr(enc)) +
                    "\r\ncontent-length: " + std::to_string(encoded.size()) + "\r\nconnection: close\r\n\r\n" +
                    std::string(std::string_view(encoded)));
  });
  HttpClient client;
  test::CollectingBodySink sink;
  auto result = client.get(MakeUrl(server.port()), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(sink.body, payload);
  EXPECT_EQ(sink.contentType, http::ContentTypeApplicationOctetStream);
  EXPECT_EQ(sink.bodySize, payload.size());
}

// An identity content coding is streamed as received, and dropped from the head like a decoded coding.
TEST(HttpClientSinkE2ETest, IdentityContentCodingIsStreamed) {
  const std::string payload = test::MakePatternedPayload(100000);
  RawServer server([&](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, EncodedResponse("identity", payload));
  });
  // Decompression is enabled by default when a decoder is compiled in, and cannot be enabled otherwise.
  HttpClient client;
  test::CollectingBodySink sink;
  auto result = client.get(MakeUrl(server.port()), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(sink.body, payload);
  EXPECT_EQ(sink.bodySize, payload.size());  // the identity coding leaves the body as received
  if (test::SupportedEncodings().empty()) {
    EXPECT_EQ(sink.contentEncoding, "identity");  // without decompression, the head is delivered as received
    EXPECT_TRUE(sink.originalEncoding.empty());
  } else {
    EXPECT_TRUE(sink.contentEncoding.empty());
    EXPECT_EQ(sink.originalEncoding, http::identity);
    EXPECT_EQ(sink.originalEncodedLength, std::to_string(payload.size()));
    EXPECT_EQ(NbHeaderLines(*result, http::OriginalEncodedLengthHeaderName), 1U);
  }
}

// A decoded body without Content-Length (chunked, or delimited by the close of the connection), identity coded too,
// tells its size before decoding once received: in the response returned by request() after its delivery to a sink, in
// the head of a buffered one.
TEST(HttpClientSinkE2ETest, DecodedBodyWithoutContentLengthTellsItsSizeAtTheEnd) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";  // no decompression: the identity coding is kept
  }
  const std::string payload = test::MakePatternedPayload(100000);
  struct CodedBody {
    std::string_view coding;
    std::string body;
  };
  std::vector<CodedBody> codedBodies{{http::identity, payload}};
  for (const Encoding enc : test::SupportedEncodings()) {
    codedBodies.push_back({GetEncodingStr(enc), std::string(std::string_view(test::Compress(enc, payload)))});
  }
  for (const CodedBody& coded : codedBodies) {
    for (const bool chunked : {false, true}) {
      RawServer server([&coded, chunked](NativeHandle fd, int) {
        test::RecvHead(fd);
        const std::string head =
            "HTTP/1.1 200 OK\r\nconnection: close\r\ncontent-encoding: " + std::string(coded.coding) + "\r\n";
        SendAll(fd, chunked ? head + "transfer-encoding: chunked\r\n\r\n" + Chunked(coded.body, 4093)
                            : head + "\r\n" + coded.body);
      });
      const std::string ctx = std::string(coded.coding) + (chunked ? " chunked" : " until close");
      HttpClient client;
      test::CollectingBodySink sink;
      const auto streamed = client.get(MakeUrl(server.port()), sink);
      ASSERT_TRUE(streamed) << ctx << ' ' << ErrcToStr(streamed.error());
      EXPECT_TRUE(sink.body == payload) << ctx;
      EXPECT_EQ(sink.originalEncoding, coded.coding) << ctx;
      EXPECT_TRUE(sink.originalEncodedLength.empty()) << ctx;  // not known in advance
      EXPECT_EQ(streamed->headerValueOrEmpty(http::OriginalEncodingHeaderName), coded.coding) << ctx;
      EXPECT_EQ(streamed->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), std::to_string(coded.body.size()))
          << ctx;

      const auto buffered = client.get(MakeUrl(server.port()));
      ASSERT_TRUE(buffered) << ctx << ' ' << ErrcToStr(buffered.error());
      EXPECT_TRUE(buffered->bodyInMemory() == payload) << ctx;
      EXPECT_EQ(buffered->headerValueOrEmpty(http::OriginalEncodingHeaderName), coded.coding) << ctx;
      EXPECT_EQ(buffered->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), std::to_string(coded.body.size()))
          << ctx;
    }
  }
}

// Only the final response tells how its body was received: a followed redirect with a coded body is decoded and
// discarded, buffered or not, and the final response carries a single line of each header, with its own values.
TEST(HttpClientSinkE2ETest, OnlyTheFinalResponseTellsItsOriginalEncoding) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  const Encoding enc = test::SupportedEncodings().front();
  const std::string coding(GetEncodingStr(enc));
  const RawChars movedBody = test::Compress(enc, "moved to /next, moved to /next, moved to /next");
  const std::string payload = test::MakePatternedPayload(20000);
  const RawChars finalBody = test::Compress(enc, payload);
  RawServer server([&](NativeHandle fd, int idx) {
    test::RecvHead(fd);
    if (idx % 2 == 0) {
      SendAll(fd, "HTTP/1.1 302 Found\r\nlocation: /next\r\nconnection: close\r\ncontent-encoding: " + coding +
                      "\r\ncontent-length: " + std::to_string(movedBody.size()) + "\r\n\r\n" +
                      std::string(std::string_view(movedBody)));
    } else {
      SendAll(fd, EncodedResponse(coding, std::string_view(finalBody)));
    }
  });
  HttpClient client;
  for (const bool toSink : {false, true}) {
    test::CollectingBodySink sink;
    const auto result = toSink ? client.get(MakeUrl(server.port()), sink) : client.get(MakeUrl(server.port()));
    ASSERT_TRUE(result) << toSink << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(result->status(), http::StatusCodeOK) << toSink;
    EXPECT_EQ(NbHeaderLines(*result, http::OriginalEncodingHeaderName), 1U) << toSink;
    EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodingHeaderName), coding) << toSink;
    EXPECT_EQ(NbHeaderLines(*result, http::OriginalEncodedLengthHeaderName), 1U) << toSink;
    EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), std::to_string(finalBody.size()))
        << toSink;
    if (toSink) {
      EXPECT_EQ(sink.headCalls, 1U);
      EXPECT_EQ(sink.body, payload);
      EXPECT_EQ(sink.originalEncodedLength, std::to_string(finalBody.size()));
    } else {
      EXPECT_EQ(result->bodyInMemory(), payload);
    }
  }
}

// A followed redirect is never delivered to the sink: only the final response is. A redirect that is not followed is.
TEST_F(HttpClientE2ETest, SinkOnlySeesTheFinalResponseOfRedirects) {
  {
    HttpClient client;
    test::CollectingBodySink sink;
    auto result = client.get(Url("/redirect"), sink);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status(), 200);
    EXPECT_EQ(sink.headCalls, 1U);
    EXPECT_EQ(sink.status, 200);
    EXPECT_EQ(sink.body, "world");
    EXPECT_EQ(sink.contentType, "text/plain");
    EXPECT_EQ(sink.bodySize, 5U);
  }
  {
    HttpClientConfig cfg;
    cfg.followRedirects = false;
    HttpClient client(cfg);
    test::CollectingBodySink sink;
    auto result = client.get(Url("/redirect"), sink);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status(), http::StatusCodeFound);
    EXPECT_EQ(sink.headCalls, 1U);
    EXPECT_EQ(sink.status, http::StatusCodeFound);
    EXPECT_TRUE(sink.body.empty());
    EXPECT_TRUE(sink.contentType.empty());  // bodyless
    EXPECT_EQ(sink.bodySize, 0U);
  }
  {
    // Redirect limit reached: the last redirect is the final response.
    HttpClientConfig cfg;
    cfg.maxRedirects = 1;
    HttpClient client(cfg);
    test::CollectingBodySink sink;
    auto result = client.get(Url("/loop"), sink);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status(), http::StatusCodeFound);
    EXPECT_EQ(sink.headCalls, 1U);
  }
}

// A redirect with a body, to follow, is buffered and discarded; one that cannot be followed is delivered with its body.
TEST(HttpClientSinkE2ETest, RedirectBodiesAreNotStreamed) {
  RawServer server([](NativeHandle fd, int idx) {
    test::RecvHead(fd);
    if (idx == 0) {
      SendAll(fd, "HTTP/1.1 302 Found\r\nlocation: /next\r\ncontent-length: 5\r\nconnection: close\r\n\r\nmoved");
    } else if (idx == 1) {
      SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 4\r\nconnection: close\r\n\r\nnext");
    } else {
      // No Location: returned as the final response.
      SendAll(fd, "HTTP/1.1 302 Found\r\ncontent-length: 7\r\nconnection: close\r\n\r\nnowhere");
    }
  });
  HttpClient client;
  test::CollectingBodySink sink;
  auto result = client.get(MakeUrl(server.port()), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(sink.headCalls, 1U);
  EXPECT_EQ(sink.body, "next");

  test::CollectingBodySink noLocation;
  result = client.get(MakeUrl(server.port()), noLocation);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(noLocation.status, http::StatusCodeFound);
  EXPECT_EQ(noLocation.body, "nowhere");
  EXPECT_EQ(noLocation.bodySize, 7U);
}

// A response retried for its status is never delivered to the sink.
TEST(HttpClientSinkE2ETest, StatusRetriedResponsesAreNotDelivered) {
  RawServer server([](NativeHandle fd, int idx) {
    test::RecvHead(fd);
    SendAll(fd, idx == 0 ? "HTTP/1.1 503 Busy\r\nretry-after: 0\r\ncontent-length: 4\r\nconnection: close\r\n\r\nbusy"
                         : "HTTP/1.1 200 OK\r\ncontent-length: 4\r\nconnection: close\r\n\r\ndone");
  });
  HttpClientConfig cfg;
  cfg.withRetry(FastRetry(2));
  HttpClient client(cfg);
  test::CollectingBodySink sink;
  auto result = client.get(MakeUrl(server.port()), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(sink.headCalls, 1U);
  EXPECT_EQ(sink.status, 200);
  EXPECT_EQ(sink.body, "done");

  // Once the retry budget is exhausted, the retryable status is the final response, and is delivered.
  RawServer busy([](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 503 Busy\r\ncontent-length: 4\r\nconnection: close\r\n\r\nbusy");
  });
  HttpClient noRetry;
  test::CollectingBodySink busySink;
  result = noRetry.get(MakeUrl(busy.port()), busySink);
  ASSERT_TRUE(result);
  EXPECT_EQ(busySink.status, http::StatusCodeServiceUnavailable);
  EXPECT_EQ(busySink.body, "busy");
  EXPECT_EQ(busySink.bodySize, 4U);
}

// Once the sink received the head, a failure is final: the request is not retried, even when idempotent and allowed
// to be retried after being sent, since the sink would otherwise see the body twice.
TEST(HttpClientSinkE2ETest, NoRetryOnceTheHeadWasDelivered) {
  std::atomic<int> connections{0};
  RawServer server([&connections](NativeHandle fd, int) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 100\r\n\r\nshort");
  });
  RetryConfig retry = FastRetry(3);
  retry.retryIdempotentAfterSend = true;
  HttpClientConfig cfg;
  cfg.withRetry(retry);
  HttpClient client(cfg);
  test::CollectingBodySink sink;
  auto result = client.get(MakeUrl(server.port()), sink);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
  EXPECT_EQ(sink.body, "short");
  std::this_thread::sleep_for(std::chrono::milliseconds{80});
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 1);

  // Without a sink, the same request is retried.
  auto buffered = client.get(MakeUrl(server.port()));
  ASSERT_FALSE(buffered);
  std::this_thread::sleep_for(std::chrono::milliseconds{80});
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 4);
}

// The sink can stop the transfer from either callback: the request fails with aborted.
TEST_F(HttpClientE2ETest, SinkCanAbortTheTransfer) {
  HttpClient client(HttpClientConfig{}.withDecompression(false));
  test::CollectingBodySink refuseHead;
  refuseHead.acceptHead = false;
  auto result = client.get(Url("/large-identity"), refuseHead);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::aborted);
  EXPECT_EQ(refuseHead.headCalls, 1U);
  EXPECT_EQ(refuseHead.bodyCalls, 0U);

  test::CollectingBodySink stopEarly;
  stopEarly.stopAfterBytes = 100000;
  result = client.get(Url("/large-identity"), stopEarly);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::aborted);
  EXPECT_GE(stopEarly.body.size(), 100000U);
  EXPECT_LT(stopEarly.body.size(), LargeIdentityResponseBody().size());

  // A bodyless final response refused by the sink also fails.
  test::CollectingBodySink refuseBodyless;
  refuseBodyless.acceptHead = false;
  auto headReq = client.makeRequest(http::Method::HEAD, Url("/hello"));
  result = client.request(std::move(headReq), refuseBodyless);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::aborted);

  // The client stays usable after an aborted transfer.
  auto after = client.get(Url("/hello"));
  ASSERT_TRUE(after);
  EXPECT_EQ(after->bodyInMemory(), "world");
}

// HEAD and bodyless responses only get onHead(), with an empty media type.
TEST_F(HttpClientE2ETest, SinkGetsBodylessResponses) {
  HttpClient client;
  test::CollectingBodySink sink;
  const auto headReq = client.makeRequest(http::Method::HEAD, Url("/hello"));
  auto result = client.request(headReq, sink);
  ASSERT_TRUE(result);
  EXPECT_EQ(sink.headCalls, 1U);
  EXPECT_EQ(sink.bodyCalls, 0U);
  EXPECT_TRUE(sink.contentType.empty());
  EXPECT_EQ(sink.bodySize, 0U);  // the Content-Length of a HEAD response describes the body of a GET

  RawServer server([](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 204 No Content\r\nconnection: close\r\n\r\n");
  });
  test::CollectingBodySink noContent;
  result = client.get(MakeUrl(server.port()), noContent);
  ASSERT_TRUE(result);
  EXPECT_EQ(noContent.status, http::StatusCodeNoContent);
  EXPECT_EQ(noContent.headCalls, 1U);
  EXPECT_EQ(noContent.bodyCalls, 0U);
  EXPECT_EQ(noContent.bodySize, 0U);
}

// Requests with a sink bypass the response cache: they always reach the server and are never stored.
TEST(HttpClientSinkE2ETest, SinkRequestsBypassTheCache) {
  std::atomic<int> requests{0};
  RawServer server([&requests](NativeHandle fd, int) {
    requests.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 5\r\nconnection: close\r\n\r\nfresh");
  });
  HttpClientConfig cfg;
  cfg.withCache(std::chrono::seconds{30});
  HttpClient client(cfg);
  for (int idx = 0; idx < 2; ++idx) {
    test::CollectingBodySink sink;
    ASSERT_TRUE(client.get(MakeUrl(server.port()), sink));
    EXPECT_EQ(sink.body, "fresh");
  }
  EXPECT_EQ(requests.load(std::memory_order_relaxed), 2);
  EXPECT_EQ(HttpClientTest::CacheEntries(client), 0U);
}

namespace {

// Throws from onBody() once some body was received.
class ThrowingBodySink final : public ResponseBodySink {
 public:
  bool onHead([[maybe_unused]] const HttpResponse& head, [[maybe_unused]] const ResponseBodyInfo& body) override {
    return true;
  }
  bool onBody([[maybe_unused]] std::string_view chunk) override { throw std::runtime_error("sink failure"); }
};

}  // namespace

// An exception thrown by a sink propagates out of the request, and leaves the client usable: the connection it was
// reading from is closed and unregistered, so the next request (likely given the same fd number) is not affected.
TEST(HttpClientSinkE2ETest, ThrowingSinkLeavesTheClientUsable) {
  RawServer server([](NativeHandle fd, int) {
    test::RecvHead(fd);
    // Head then body in two writes, so that the client waits on the connection before the body arrives. Each response
    // closes its connection: every request uses a new one, likely given the fd number of the previous one.
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 10\r\nconnection: close\r\n\r\n");
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    SendAll(fd, "0123456789");
    DrainUntilClosed(fd, 500);
  });
  HttpClient client;
  ThrowingBodySink throwing;
  // NOLINTNEXTLINE(bugprone-unused-return-value)
  EXPECT_THROW((void)client.get(MakeUrl(server.port()), throwing), std::runtime_error);
  for (int idx = 0; idx < 3; ++idx) {
    auto result = client.get(MakeUrl(server.port()));
    ASSERT_TRUE(result) << idx << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(result->bodyInMemory(), "0123456789");
  }
}

// A streamed body decoding close to maxDecompressedBytes, over many reads, is accepted for every coding.
TEST(HttpClientSinkE2ETest, StreamedBodyCloseToTheDecompressionLimitIsAccepted) {
  const RawChars payload = test::MakeRandomPayload(200000);  // incompressible: the coded body spans many reads
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars encoded = test::Compress(enc, std::string_view{payload});
    RawServer server([&](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, EncodedResponse(GetEncodingStr(enc), std::string_view{encoded}));
    });
    HttpClientConfig cfg;
    cfg.decompression.maxDecompressedBytes = payload.size() + 100;
    cfg.minReadChunkBytes = 4096;
    HttpClient client(cfg);
    test::CollectingBodySink sink;
    auto result = client.get(MakeUrl(server.port()), sink);
    ASSERT_TRUE(result) << GetEncodingStr(enc) << ' ' << ErrcToStr(result.error());
    EXPECT_TRUE(sink.body == std::string_view{payload}) << GetEncodingStr(enc);
  }
}

// A content coding the client cannot decode fails right away, without buffering the body (which can be large).
TEST(HttpClientSinkE2ETest, UnsupportedContentCodingFailsBeforeTheBody) {
  for (const std::string_view coding : {std::string_view("compress"), std::string_view("gzip, made-up")}) {
    const std::string response = EncodedResponse(coding, std::string(1UL << 20U, 'c'));
    RawServer server([&response](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, response);
    });
    // Decompression is enabled by default only when a decoder is compiled in.
    if (!test::SupportedEncodings().empty()) {
      HttpClientConfig cfg;
      cfg.maxResponseBytes = 4096;  // a buffered body would fail with responseTooLarge
      HttpClient client(cfg);
      test::CollectingBodySink sink;
      auto result = client.get(MakeUrl(server.port()), sink);
      ASSERT_FALSE(result) << coding;
      EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse) << coding;
      EXPECT_EQ(sink.headCalls, 0U) << coding;
    }

    // Without decompression, the coded body is delivered as received.
    HttpClient raw(HttpClientConfig{}.withDecompression(false));
    test::CollectingBodySink rawSink;
    auto result = raw.get(MakeUrl(server.port()), rawSink);
    ASSERT_TRUE(result) << coding << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(rawSink.contentEncoding, coding);
    EXPECT_EQ(rawSink.body.size(), 1UL << 20U);
  }
}

// The inactivity timeout also bounds a request upload stalled by a server that stops reading.
TEST(HttpClientErrorE2ETest, InactivityTimeoutFailsAStalledUpload) {
  std::binary_semaphore clientDone{0};
  RawServer server([&clientDone](NativeHandle fd, int) {
    test::RecvHead(fd);
    EXPECT_TRUE(clientDone.try_acquire_for(std::chrono::seconds{5}));  // never read the body, until the client gave up
  });
  HttpClientConfig cfg;
  cfg.requestTimeout = std::chrono::seconds{20};
  cfg.inactivityTimeout = std::chrono::milliseconds{150};
  HttpClient client(cfg);
  const std::string body(64UL << 20U, 'u');  // far beyond the socket buffers
  const auto start = std::chrono::steady_clock::now();
  auto result = client.post(MakeUrl(server.port()), body);
  clientDone.release();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds{5});
}

#ifdef AERONET_ENABLE_HTTP2

// HTTP/2 (prior-knowledge h2c) error paths against the scriptable raw server. The client sends its
// connection preface + SETTINGS + HEADERS in one flight; the preface magic ends with "\r\n\r\n" so
// test::RecvHead() still delimits "the client has written its request".

namespace {
HttpClientConfig Http2RawConfig() {
  HttpClientConfig cfg;
  cfg.withHttpVersion(HttpVersionMode::Http2);
  return cfg;
}
}  // namespace

// The server closes right after the request reaches it: EOF before the stream completed.
TEST(HttpClientErrorE2ETest, Http2AbruptCloseReturnsConnectionClosed) {
  RawServer server([](NativeHandle fd, int) { test::RecvHead(fd); });
  HttpClient client(Http2RawConfig());
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
}

// The server answers an HTTP/2 preface with an HTTP/1.1 response: the bytes parse as an oversized
// frame, a connection-level protocol error surfaced as malformedResponse.
TEST(HttpClientErrorE2ETest, Http2NonHttp2PeerReturnsMalformedResponse) {
  RawServer server([](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n");
  });
  HttpClient client(Http2RawConfig());
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse);
}

// The server reads the request but never answers, then closes after the deadline. The deadline must win even
// if a descheduled client observes the late close as soon as its poll resumes.
TEST(HttpClientErrorE2ETest, Http2ReadTimeoutReturnsError) {
  RawServer server([](NativeHandle fd, int) {
    test::RecvHead(fd);
    DrainUntilClosed(fd, 5000);  // stall until the client gives up: the server outlives the client's deadline
  });
  HttpClientConfig cfg = Http2RawConfig();
  cfg.requestTimeout = std::chrono::milliseconds{150};
  HttpClient client(cfg);
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
}

// Over HTTP/2 too, a stalled exchange fails after the inactivity timeout, long before the request timeout.
TEST(HttpClientErrorE2ETest, Http2InactivityTimeoutFailsAStalledExchange) {
  RawServer server([](NativeHandle fd, int) {
    test::RecvHead(fd);
    DrainUntilClosed(fd, 5000);  // stall until the client gives up: the server outlives the inactivity timeout
  });
  HttpClientConfig cfg = Http2RawConfig();
  cfg.requestTimeout = std::chrono::seconds{20};
  cfg.inactivityTimeout = std::chrono::milliseconds{100};
  HttpClient client(cfg);
  const auto start = std::chrono::steady_clock::now();
  auto result = client.get(MakeUrl(server.port()));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::timeout);
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds{5});
}

namespace {

// --- minimal raw HTTP/2 frame + HPACK helpers, just enough to hand-craft a canned response ---

constexpr uint8_t kFrameData = 0x0;
constexpr uint8_t kFrameHeaders = 0x1;
constexpr uint8_t kFrameSettings = 0x4;
constexpr uint8_t kFlagAck = 0x1;
constexpr uint8_t kFlagEndStream = 0x1;
constexpr uint8_t kFlagEndHeaders = 0x4;

void AppendH2Frame(std::string& out, uint8_t type, uint8_t flags, uint32_t streamId, std::string_view payload) {
  const auto len = payload.size();
  out.push_back(static_cast<char>((len >> 16U) & 0xFFU));
  out.push_back(static_cast<char>((len >> 8U) & 0xFFU));
  out.push_back(static_cast<char>(len & 0xFFU));
  out.push_back(static_cast<char>(type));
  out.push_back(static_cast<char>(flags));
  out.push_back(static_cast<char>((streamId >> 24U) & 0x7FU));  // top (reserved) bit must be 0
  out.push_back(static_cast<char>((streamId >> 16U) & 0xFFU));
  out.push_back(static_cast<char>((streamId >> 8U) & 0xFFU));
  out.push_back(static_cast<char>(streamId & 0xFFU));
  out.append(payload);
}

// HPACK "Literal Header Field without Indexing, indexed name": reuses static-table entry #8 (":status")
// for the name, with a literal (uncompressed) value. Works for any status, including ones like 103 that
// have no dedicated static-table entry.
std::string HpackStatusLiteral(std::string_view status) {
  std::string out;
  out.push_back(static_cast<char>(0x08U));          // 0000 1000: literal w/o indexing, name index 8
  out.push_back(static_cast<char>(status.size()));  // H=0, 7-bit length
  out.append(status);
  return out;
}

// HPACK "Literal Header Field without Indexing, new name" (name and value shorter than 127 bytes).
std::string HpackLiteral(std::string_view name, std::string_view value) {
  std::string out;
  out.push_back('\0');
  out.push_back(static_cast<char>(name.size()));
  out.append(name);
  out.push_back(static_cast<char>(value.size()));
  out.append(value);
  return out;
}

// Server preface plus a response on stream 1 with the given HPACK header block and DATA, sent with END_STREAM in frames
// of at most `frameSize` bytes (16 KiB by default, the default maximum frame size). Without DATA, the HEADERS frame
// ends the stream.
std::string Http2Response(std::string_view headerBlock, std::string_view data, std::size_t frameSize = 16384) {
  std::string out;
  AppendH2Frame(out, kFrameSettings, 0, 0, {});
  AppendH2Frame(out, kFrameSettings, kFlagAck, 0, {});
  AppendH2Frame(out, kFrameHeaders, data.empty() ? kFlagEndHeaders | kFlagEndStream : kFlagEndHeaders, 1, headerBlock);
  for (std::size_t off = 0; off < data.size(); off += frameSize) {
    const std::string_view piece = data.substr(off, frameSize);
    AppendH2Frame(out, kFrameData, off + piece.size() == data.size() ? kFlagEndStream : 0, 1, piece);
  }
  return out;
}

// Server preface plus a 200 response on stream 1 with the given content coding and DATA (see Http2Response()).
std::string Http2EncodedResponse(std::string_view encodingName, std::string_view data, std::size_t frameSize = 16384) {
  return Http2Response(
      "\x88" + HpackLiteral("content-encoding", encodingName) + HpackLiteral("content-type", "text/csv"), data,
      frameSize);
}

}  // namespace

// A genuine 103 Early Hints interim response precedes the real 200 on the same stream. The client must
// surface only the final response up through requestProcess/cacheStore -- mirroring the HTTP/1.1 parser's
// 1xx-discard behaviour -- so a cached client only ever sees, and stores, the 200.
TEST(HttpClientErrorE2ETest, Http2InformationalResponseNotCached) {
  std::atomic<int> hits{0};
  RawServer server([&hits](NativeHandle fd, int) {
    test::RecvHead(fd);
    const int nth = hits.fetch_add(1, std::memory_order_relaxed) + 1;
    const std::string body = std::to_string(nth);

    std::string out;
    AppendH2Frame(out, kFrameSettings, 0, 0, {});                                      // server SETTINGS (announce)
    AppendH2Frame(out, kFrameSettings, kFlagAck, 0, {});                               // ack client's SETTINGS
    AppendH2Frame(out, kFrameHeaders, kFlagEndHeaders, 1, HpackStatusLiteral("103"));  // interim
    AppendH2Frame(out, kFrameHeaders, kFlagEndHeaders, 1, "\x88");  // final :status 200 (static idx 8)
    AppendH2Frame(out, kFrameData, kFlagEndStream, 1, body);
    SendAll(fd, out);
  });

  HttpClientConfig cfg = Http2RawConfig();
  cfg.withCache(std::chrono::seconds{30});
  HttpClient client(cfg);

  auto first = client.get(MakeUrl(server.port()));
  ASSERT_TRUE(first);
  EXPECT_EQ(first->status(), http::StatusCodeOK);
  EXPECT_EQ(first->bodyInMemory(), "1");

  auto second = client.get(MakeUrl(server.port()));
  ASSERT_TRUE(second);
  EXPECT_EQ(second->bodyInMemory(), "1");  // cache hit: server never sees a second request
  EXPECT_EQ(hits.load(), 1);
}

// Over HTTP/2, a content-coded body streamed to a sink is decoded as it arrives; a coding cut short or corrupt fails
// as malformed, after the sink received the head.
TEST(HttpClientSinkE2ETest, Http2ContentCodedBodiesAreDecodedOrRejected) {
  const RawChars mixed = test::MakeMixedPayload(20000, 30000);  // stays within the default flow-control window
  const std::string_view payload{mixed};
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars encoded = test::Compress(enc, payload);
    std::string corrupt(std::string_view{encoded});
    corrupt[corrupt.size() / 2] = static_cast<char>(~static_cast<unsigned char>(corrupt[corrupt.size() / 2]));
    corrupt[0] = static_cast<char>(~static_cast<unsigned char>(corrupt[0]));
    const std::string_view whole{encoded};
    for (const std::string_view data : {whole, whole.substr(0, whole.size() - 4), std::string_view(corrupt)}) {
      const bool valid = data.data() == whole.data() && data.size() == whole.size();
      // Invalid bodies also come in one-byte DATA frames, each decoded in its own call.
      for (const std::size_t frameSize : {std::size_t{16384}, std::size_t{1}}) {
        if (valid && frameSize == 1) {
          continue;
        }
        RawServer server([&](NativeHandle fd, int) {
          test::RecvHead(fd);
          SendAll(fd, Http2EncodedResponse(GetEncodingStr(enc), data, frameSize));
          DrainUntilClosed(fd, 500);  // keep the connection open until the client is done
        });
        {
          HttpClient client(Http2RawConfig());  // closes its connection at the end of the scope, releasing the server
          test::CollectingBodySink sink;
          auto result = client.get(MakeUrl(server.port()), sink);
          ASSERT_EQ(result.has_value(), valid) << GetEncodingStr(enc) << ' ' << data.size() << ' ' << frameSize;
          EXPECT_EQ(sink.headCalls, 1U) << GetEncodingStr(enc);
          EXPECT_EQ(sink.contentType, "text/csv");
          EXPECT_TRUE(sink.contentEncoding.empty());
          EXPECT_EQ(sink.bodySize, ResponseBodyInfo::kUnknownSize);  // decoded as it arrives
          EXPECT_EQ(sink.originalEncoding, GetEncodingStr(enc));
          EXPECT_TRUE(sink.originalEncodedLength.empty());  // no content-length
          if (valid) {
            EXPECT_TRUE(sink.body == payload) << GetEncodingStr(enc);
            // Known at the end of the body.
            EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), std::to_string(data.size()));
          } else {
            EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse) << GetEncodingStr(enc) << ' ' << data.size();
          }
        }

        // The same body, buffered.
        HttpClient bufferingClient(Http2RawConfig());
        auto buffered = bufferingClient.get(MakeUrl(server.port()));
        ASSERT_EQ(buffered.has_value(), valid) << GetEncodingStr(enc) << ' ' << data.size();
        if (valid) {
          EXPECT_TRUE(buffered->bodyInMemory() == payload) << GetEncodingStr(enc);
          EXPECT_EQ(buffered->headerValueOrEmpty(http::OriginalEncodingHeaderName), GetEncodingStr(enc));
          EXPECT_EQ(buffered->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), std::to_string(data.size()));
        } else {
          EXPECT_EQ(buffered.error(), HttpClientErrc::malformedResponse) << GetEncodingStr(enc) << ' ' << data.size();
        }
      }
    }
  }
}

// Over HTTP/2, a stream reset after part of the body reached the sink fails with connectionClosed, and is not retried
// even when allowed for idempotent requests.
TEST(HttpClientSinkE2ETest, Http2ResetAfterTheHeadIsNotRetried) {
  std::atomic<int> connections{0};
  RawServer server([&connections](NativeHandle fd, int) {
    connections.fetch_add(1, std::memory_order_relaxed);
    test::RecvHead(fd);
    std::string out;
    AppendH2Frame(out, kFrameSettings, 0, 0, {});
    AppendH2Frame(out, kFrameSettings, kFlagAck, 0, {});
    AppendH2Frame(out, kFrameHeaders, kFlagEndHeaders, 1, "\x88");  // :status 200
    AppendH2Frame(out, kFrameData, 0, 1, "partial");
    AppendH2Frame(out, 0x3 /* RST_STREAM */, 0, 1, std::string_view("\0\0\0\x02", 4));  // INTERNAL_ERROR
    SendAll(fd, out);
    DrainUntilClosed(fd, 500);
  });
  RetryConfig retry = FastRetry(3);
  retry.retryIdempotentAfterSend = true;
  HttpClientConfig cfg = Http2RawConfig();
  cfg.withRetry(retry);
  HttpClient client(cfg);
  test::CollectingBodySink sink;
  auto result = client.get(MakeUrl(server.port()), sink);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
  EXPECT_EQ(sink.headCalls, 1U);
  EXPECT_EQ(sink.body, "partial");
  std::this_thread::sleep_for(std::chrono::milliseconds{80});
  EXPECT_EQ(connections.load(std::memory_order_relaxed), 1);
}

// The codings of several Content-Encoding lines form a single list: the body is decoded with each of them, buffered or
// delivered to a sink.
TEST(HttpClientSinkE2ETest, RepeatedContentEncodingLinesAreDecoded) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  const Encoding enc = test::SupportedEncodings().front();
  const std::string payload = test::MakePatternedPayload(50000);
  const RawChars once = test::Compress(enc, payload);
  const RawChars twice = test::Compress(enc, std::string_view(once));
  const std::string coding(GetEncodingStr(enc));
  RawServer server([response = EncodedResponse(coding + "\r\ncontent-encoding: " + coding, std::string_view(twice))](
                       NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, response);
  });
  HttpClient client;
  const auto buffered = client.get(MakeUrl(server.port()));
  ASSERT_TRUE(buffered) << ErrcToStr(buffered.error());
  EXPECT_EQ(buffered->bodyInMemory(), payload);
  EXPECT_FALSE(buffered->headerValue(http::ContentEncoding));
  EXPECT_EQ(buffered->headerValueOrEmpty(http::OriginalEncodingHeaderName), coding + ", " + coding);
  EXPECT_EQ(buffered->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), std::to_string(twice.size()));

  test::CollectingBodySink sink;
  const auto streamed = client.get(MakeUrl(server.port()), sink);
  ASSERT_TRUE(streamed) << ErrcToStr(streamed.error());
  EXPECT_EQ(sink.body, payload);
  EXPECT_TRUE(sink.contentEncoding.empty());
  EXPECT_EQ(sink.originalEncoding, coding + ", " + coding);
  EXPECT_EQ(sink.originalEncodedLength, std::to_string(twice.size()));
}

// Over HTTP/2, stacked content codings are buffered, decoded whole, then delivered.
TEST(HttpClientSinkE2ETest, Http2StackedContentCodingsAreBufferedThenDelivered) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  const Encoding enc = test::SupportedEncodings().front();
  const std::string payload = test::MakePatternedPayload(30000);
  const RawChars encoded = test::Compress(enc, payload);
  RawServer server([&](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, Http2EncodedResponse(std::string("identity, ") + std::string(GetEncodingStr(enc)),
                                     std::string_view{encoded}));
    DrainUntilClosed(fd, 500);
  });
  HttpClient client(Http2RawConfig());
  test::CollectingBodySink sink;
  auto result = client.get(MakeUrl(server.port()), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(sink.body, payload);
  EXPECT_EQ(sink.bodyCalls, 1U);
  EXPECT_EQ(sink.contentType, "text/csv");
  EXPECT_EQ(sink.bodySize, payload.size());
  EXPECT_TRUE(HttpClientTest::InScratch(client, sink.firstChunkData));  // delivered from the decoding buffer
  EXPECT_EQ(sink.originalEncoding, "identity, " + std::string(GetEncodingStr(enc)));
  EXPECT_EQ(sink.originalEncodedLength, std::to_string(encoded.size()));
}

// Over HTTP/2, the head of a decoded body tells its codings, and its size before decoding: from its content-length to a
// sink, once received otherwise. An empty body only tells its codings. Without decompression, the head stays as
// received.
TEST(HttpClientSinkE2ETest, Http2DecodedBodiesTellTheirOriginalEncoding) {
  if (test::SupportedEncodings().empty()) {
    GTEST_SKIP() << "no codec compiled in";
  }
  const Encoding enc = test::SupportedEncodings().front();
  const std::string payload = test::MakePatternedPayload(30000);  // within the default flow-control window
  const RawChars encoded = test::Compress(enc, payload);
  struct Case {
    std::string_view coding;
    std::string_view data;  // empty: the HEADERS frame ends the stream
    bool withContentLength;
  };
  for (const Case& testCase : {
           Case{GetEncodingStr(enc), std::string_view(encoded), true},
           Case{GetEncodingStr(enc), std::string_view(encoded), false},
           Case{http::identity, payload, true},
           Case{http::identity, payload, false},
           Case{GetEncodingStr(enc), {}, false},
           Case{GetEncodingStr(enc), {}, true},
       }) {
    std::string headerBlock = "\x88" + HpackLiteral("content-encoding", testCase.coding);
    if (testCase.withContentLength) {
      headerBlock.append(HpackLiteral("content-length", std::to_string(testCase.data.size())));
    }
    const std::string response = Http2Response(headerBlock, testCase.data);
    RawServer server([&response](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, response);
      DrainUntilClosed(fd, 500);  // keep the connection open until the client is done
    });
    const std::string expectedLength = testCase.data.empty() ? std::string() : std::to_string(testCase.data.size());
    for (const bool decode : {true, false}) {
      for (const bool toSink : {false, true}) {
        const std::string ctx = std::string(testCase.coding) + ' ' + std::to_string(testCase.data.size()) +
                                (testCase.withContentLength ? " with" : " without") + " content-length" +
                                (decode ? " decoded" : " raw") + (toSink ? " sink" : " buffered");
        HttpClientConfig cfg = Http2RawConfig();
        cfg.decompression.enable = decode;
        test::CollectingBodySink sink;
        const auto fetch = [&] {
          HttpClient client(cfg);  // closes its connection when done, releasing the server
          return toSink ? client.get(MakeUrl(server.port()), sink) : client.get(MakeUrl(server.port()));
        };
        const auto result = fetch();
        ASSERT_TRUE(result) << ctx << ' ' << ErrcToStr(result.error());
        const std::string_view body = toSink ? std::string_view(sink.body) : result->bodyInMemory();
        if (!decode) {
          EXPECT_TRUE(body == testCase.data) << ctx;
          EXPECT_EQ(result->headerValueOrEmpty(http::ContentEncoding), testCase.coding) << ctx;
          EXPECT_FALSE(result->headerValue(http::OriginalEncodingHeaderName)) << ctx;
          EXPECT_FALSE(result->headerValue(http::OriginalEncodedLengthHeaderName)) << ctx;
          EXPECT_TRUE(sink.originalEncoding.empty()) << ctx;
          continue;
        }
        EXPECT_TRUE(body == (testCase.data.empty() ? std::string_view() : std::string_view(payload))) << ctx;
        EXPECT_FALSE(result->headerValue(http::ContentEncoding)) << ctx;
        EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodingHeaderName), testCase.coding) << ctx;
        EXPECT_EQ(result->headerValueOrEmpty(http::OriginalEncodedLengthHeaderName), expectedLength) << ctx;
        EXPECT_LE(NbHeaderLines(*result, http::OriginalEncodedLengthHeaderName), 1U) << ctx;
        if (toSink) {
          EXPECT_EQ(sink.headCalls, 1U) << ctx;
          EXPECT_EQ(sink.originalEncoding, testCase.coding) << ctx;
          EXPECT_EQ(sink.originalEncodedLength, testCase.withContentLength ? expectedLength : std::string()) << ctx;
        }
      }
    }
  }
}

// Over HTTP/2, the content-length of the final response is given to the sink, and the received DATA must match it
// (RFC 9113 §8.1.1): an invalid content-length, or a body longer or shorter than it, fails as malformed, whether the
// body is buffered or streamed, and a sink never receives more than announced.
TEST(HttpClientSinkE2ETest, Http2ContentLengthIsAnnouncedAndChecked) {
  const std::string payload = test::MakePatternedPayload(40000);  // three DATA frames, within the default window
  struct Case {
    std::string_view contentLength;  // empty: no content-length
    std::string_view data;
    bool valid;
  };
  const std::string_view whole(payload);
  for (const Case& testCase : {
           Case{"40000", whole, true},
           Case{"", whole, true},
           Case{"0", "", true},
           Case{"39999", whole, false},
           Case{"40001", whole, false},
           Case{"5", "", false},
           Case{"4x", whole, false},
           Case{"-1", whole, false},
           Case{"18446744073709551615", whole, false},
       }) {
    std::string headerBlock = "\x88" + HpackLiteral("content-type", "text/csv");
    if (!testCase.contentLength.empty()) {
      headerBlock += HpackLiteral("content-length", testCase.contentLength);
    }
    const std::string response = Http2Response(headerBlock, testCase.data);
    RawServer server([&response](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, response);
      DrainUntilClosed(fd, 500);  // keep the connection open until the client is done
    });
    const std::string ctx = "content-length '" + std::string(testCase.contentLength) + "' with " +
                            std::to_string(testCase.data.size()) + " bytes";
    {
      HttpClient client(Http2RawConfig());  // closes its connection at the end of the scope, releasing the server
      test::CollectingBodySink sink;
      auto result = client.get(MakeUrl(server.port()), sink);
      ASSERT_EQ(result.has_value(), testCase.valid) << ctx;
      if (testCase.valid) {
        EXPECT_EQ(sink.body, testCase.data) << ctx;
        if (testCase.contentLength.empty()) {
          EXPECT_EQ(sink.bodySize, ResponseBodyInfo::kUnknownSize) << ctx;
        } else {
          EXPECT_EQ(sink.bodySize, testCase.data.size()) << ctx;
        }
      } else {
        EXPECT_EQ(result.error(), HttpClientErrc::malformedResponse) << ctx;
        EXPECT_TRUE(whole.starts_with(sink.body)) << ctx;
      }
    }

    // The same response, buffered.
    HttpClient bufferingClient(Http2RawConfig());
    auto buffered = bufferingClient.get(MakeUrl(server.port()));
    ASSERT_EQ(buffered.has_value(), testCase.valid) << ctx;
    if (testCase.valid) {
      EXPECT_EQ(buffered->bodyInMemory(), testCase.data) << ctx;
    } else {
      EXPECT_EQ(buffered.error(), HttpClientErrc::malformedResponse) << ctx;
    }
  }
}

// Over HTTP/2, the content-length of a response without content (to HEAD, 204, 304) describes another representation:
// it is not checked against the (absent) DATA, and the sink is told the body is empty.
TEST(HttpClientSinkE2ETest, Http2BodylessResponsesKeepTheirContentLength) {
  struct Case {
    http::Method method;
    std::string_view status;
  };
  for (const Case& testCase :
       {Case{http::Method::HEAD, "200"}, Case{http::Method::GET, "204"}, Case{http::Method::GET, "304"}}) {
    const std::string response =
        Http2Response(HpackStatusLiteral(testCase.status) + HpackLiteral("content-length", "100"), {});
    RawServer server([&response](NativeHandle fd, int) {
      test::RecvHead(fd);
      SendAll(fd, response);
      DrainUntilClosed(fd, 500);
    });
    HttpClient client(Http2RawConfig());
    test::CollectingBodySink sink;
    auto result = client.request(client.makeRequest(testCase.method, MakeUrl(server.port())), sink);
    ASSERT_TRUE(result) << testCase.status << ' ' << ErrcToStr(result.error());
    EXPECT_EQ(std::to_string(result->status()), testCase.status);
    EXPECT_EQ(sink.headCalls, 1U) << testCase.status;
    EXPECT_EQ(sink.bodyCalls, 0U) << testCase.status;
    EXPECT_EQ(sink.bodySize, 0U) << testCase.status;
  }
}

// Over HTTP/2, only the content-length of the response head counts: one in its trailers is ignored.
TEST(HttpClientSinkE2ETest, Http2ContentLengthOfTrailersIsIgnored) {
  std::string response;
  AppendH2Frame(response, kFrameSettings, 0, 0, {});
  AppendH2Frame(response, kFrameSettings, kFlagAck, 0, {});
  AppendH2Frame(response, kFrameHeaders, kFlagEndHeaders, 1, "\x88" + HpackLiteral("content-length", "4"));
  AppendH2Frame(response, kFrameData, 0, 1, "body");
  AppendH2Frame(response, kFrameHeaders, kFlagEndHeaders | kFlagEndStream, 1, HpackLiteral("content-length", "x"));
  RawServer server([&response](NativeHandle fd, int) {
    test::RecvHead(fd);
    SendAll(fd, response);
    DrainUntilClosed(fd, 500);
  });
  HttpClient client(Http2RawConfig());
  test::CollectingBodySink sink;
  auto result = client.get(MakeUrl(server.port()), sink);
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(sink.body, "body");
  EXPECT_EQ(sink.bodySize, 4U);
}

// A forward proxy relays HTTP/1.1 messages, not the frames of an HTTP/2 connection: h2c with prior knowledge reaches a
// cleartext origin through a CONNECT tunnel, with requests in origin-form, and the tunnel is reused.
TEST(HttpClientProxyE2ETest, H2cOriginViaConnectTunnel) {
  test::TestServer origin = CreateTestServer();  // other tests replace the routes of the shared one
  TinyProxy proxy;
  HttpClientConfig cfg = Http2RawConfig();
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto hello = client.get(MakeUrl(origin.port(), "/hello"));
  ASSERT_TRUE(hello) << ErrcToStr(hello.error());
  EXPECT_EQ(hello->status(), http::StatusCodeOK);
  EXPECT_EQ(hello->bodyInMemory(), "world");
  const auto echo = client.post(MakeUrl(origin.port(), "/echo"), "tunnelled body");
  ASSERT_TRUE(echo) << ErrcToStr(echo.error());
  EXPECT_EQ(echo->bodyInMemory(), "tunnelled body");

  EXPECT_EQ(proxy.connectCount(), 1);  // the second request reuses the tunnel
  const std::string authority = "127.0.0.1:" + std::to_string(origin.port());
  EXPECT_TRUE(proxy.capturedHead().starts_with("CONNECT " + authority + " HTTP/1.1\r\n")) << proxy.capturedHead();
}

// A proxy refusing the tunnel of an h2c request fails it with proxyError, its request staying in origin-form.
TEST(HttpClientProxyE2ETest, H2cTunnelRefusedReturnsProxyError) {
  TinyProxy proxy("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n",
                  "HTTP/1.1 403 Forbidden\r\ncontent-length: 0\r\n\r\n");
  HttpClientConfig cfg = Http2RawConfig();
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  EXPECT_EQ(client.makeRequest(http::Method::GET, "http://origin.invalid/path?q=1").target(), "/path?q=1");
  const auto result = client.get("http://origin.invalid/path?q=1");
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::proxyError);
  EXPECT_EQ(proxy.connectCount(), 1);
  EXPECT_TRUE(proxy.capturedHead().starts_with("CONNECT origin.invalid:80 HTTP/1.1\r\n")) << proxy.capturedHead();
}

// An h2c server may send its SETTINGS as soon as the tunnel opens, before it receives the connection preface of the
// client: the proxy relays them right behind its response to the CONNECT request, both received in one read. They are
// the first frames of the connection, not bytes of that response.
TEST(HttpClientProxyE2ETest, H2cFramesReceivedWithTheTunnelResponseAreProcessed) {
  const std::string tunnelResponse =
      "HTTP/1.1 200 Connection established\r\n\r\n" + Http2Response(HpackStatusLiteral("200"), "through the tunnel");
  RawServer proxy([&tunnelResponse](NativeHandle fd, int) {
    const std::string head = test::RecvHead(fd);
    EXPECT_TRUE(head.starts_with("CONNECT origin.invalid:8080 HTTP/1.1\r\n")) << head;
    SendAll(fd, tunnelResponse);
    DrainUntilClosed(fd, 5000);
  });
  HttpClientConfig cfg = Http2RawConfig();
  cfg.requestTimeout = std::chrono::seconds{5};
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);

  const auto result = client.get("http://origin.invalid:8080/path");
  ASSERT_TRUE(result) << ErrcToStr(result.error());
  EXPECT_EQ(result->status(), http::StatusCodeOK);
  EXPECT_EQ(result->bodyInMemory(), "through the tunnel");
}

#endif  // AERONET_ENABLE_HTTP2

TEST(HttpClientConfigTest, ConstructionValidatesCodecConfig) {
  // Valid default config constructs fine and exposes its config back.
  HttpClient ok;
  ok.clearIdleConnections();  // no-op on a fresh client, but exercises the accessor

  // Encoding::none simply means "request compression disabled": it constructs fine (no longer an error).
  {
    HttpClientConfig cfg;
    cfg.requestCompression.encoding = Encoding::none;
    EXPECT_NO_THROW(HttpClient{cfg});
  }

  // An out-of-range codec parameter is rejected via CompressionConfig::validate() once a codec is set.
  {
    HttpClientConfig cfg;
    cfg.withRequestCompression(Encoding::gzip);
    cfg.requestCompression.codec.maxCompressRatio = 2.0F;  // must be in (0, 1)
    EXPECT_THROW(HttpClient{cfg}, std::exception);
  }
}

// Constructing an HttpClient parses the proxy endpoint eagerly: a malformed proxy URL or an unsupported
// (https) proxy scheme is a hard setup error surfaced as HttpClientException, not a per-request failure.
TEST(HttpClientConfigTest, InvalidProxyUrlThrowsAtConstruction) {
  HttpClientConfig cfg;
  cfg.withProxy("ftp://proxy.local:3128");  // non-http scheme
  EXPECT_THROW(HttpClient{cfg}, HttpClientException);
}

// A proxy URL without a host, or with an invalid port, throws too: the requests would otherwise go to their origins, in
// the absolute-form meant for the proxy. An IPv6 address needs its brackets.
TEST(HttpClientConfigTest, ProxyUrlWithoutValidHostThrowsAtConstruction) {
  for (std::string_view proxyUrl : {
           "http://",
           "http://:3128",
           "http://proxy.local:0",
           "http://proxy.local:x",
           "http://::1:3128",
           "http://user@proxy.local:3128",
       }) {
    HttpClientConfig cfg;
    cfg.withProxy(proxyUrl);
    EXPECT_THROW(HttpClient{cfg}, HttpClientException) << proxyUrl;
  }
  HttpClientConfig cfg;
  cfg.withProxy("http://[::1]:3128");
  EXPECT_NO_THROW(HttpClient{cfg});
}

TEST(HttpClientConfigTest, HttpsProxyRejectedAtConstruction) {
  HttpClientConfig cfg;
  cfg.withProxy("https://proxy.local:3128");  // only cleartext proxies are supported
  EXPECT_THROW(HttpClient{cfg}, HttpClientException);
}

// A bare "host:port" (no scheme) is accepted and assumed to be an http proxy.
TEST(HttpClientConfigTest, SchemelessProxyUrlAccepted) {
  HttpClientConfig cfg;
  cfg.withProxy("127.0.0.1:8080");
  EXPECT_NO_THROW(HttpClient{cfg});
}

TEST(HttpClientConfigTest, CacheValidConfigAccepted) {
  HttpClientConfig cfg;
  cfg.withCache(std::chrono::seconds{5})
      .withCacheMethods(http::Method::GET | http::Method::HEAD | http::Method::OPTIONS);
  EXPECT_NO_THROW(cfg.validate());
  EXPECT_NO_THROW(HttpClient{cfg});
}

#ifdef AERONET_ENABLE_WEBSOCKET
namespace {

// The target of HttpClient::upgrade() on the shared server: the connection switches to WebSocket. Set by each test, as
// other tests reset the routes.
void AddWebSocketRoute() {
  ts.postRouterUpdate([](Router& router) { router.setWebSocket("/ws", WebSocketEndpoint{}); });
}

// An opening WebSocket handshake (RFC 6455 §4.1), with the sample key of §1.3.
HttpRequest MakeWebSocketUpgrade(HttpClient& client, std::string_view url) {
  HttpRequest req = client.makeUpgradeRequest(url, "websocket");
  req.headerAddLine("sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");
  req.headerAddLine("sec-websocket-version", "13");
  return req;
}

// Raw server answering an upgrade request with a 101 response followed by 'after' in the same write.
std::string RawSwitchingProtocols(std::string_view extraHeaders = {}) {
  return std::string("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n") +
         std::string(extraHeaders) + "\r\n";
}

}  // namespace

TEST_F(HttpClientE2ETest, UpgradeHandsTheConnectionOver) {
  AddWebSocketRoute();
  HttpClient client;
  HttpUpgradeResult result = client.upgrade(MakeWebSocketUpgrade(client, Url("/ws")));
  ASSERT_TRUE(result);
  EXPECT_EQ(result->response.status(), http::StatusCodeSwitchingProtocols);
  EXPECT_EQ(result->response.headerValueOrEmpty("sec-websocket-accept"), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
  ASSERT_TRUE(result->connection.valid());
  EXPECT_TRUE(result->connection.received.empty());
  EXPECT_TRUE(result->connection.transport.isPlain());
  // The connection is never pooled: the client goes on with regular requests on other connections.
  EXPECT_EQ(client.get(Url("/hello")).value().bodyInMemory(), "world");
}

TEST_F(HttpClientE2ETest, RefusedUpgradeReturnsTheWholeResponse) {
  HttpClient client;
  HttpUpgradeResult result = client.upgrade(client.makeUpgradeRequest(Url("/hello"), "websocket"));
  ASSERT_TRUE(result);
  EXPECT_EQ(result->response.status(), http::StatusCodeOK);
  EXPECT_EQ(result->response.bodyInMemory(), "world");
  EXPECT_FALSE(result->connection.valid());
}

TEST_F(HttpClientE2ETest, UpgradeTransportFailure) {
  uint16_t closedPort;
  {
    const RawServer server([](NativeHandle /*fd*/, int /*connIndex*/) {});
    closedPort = server.port();
  }
  HttpClient client;
  HttpUpgradeResult result = client.upgrade(client.makeUpgradeRequest(MakeUrl(closedPort, "/ws"), "websocket"));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectFailed);
}

TEST_F(HttpClientE2ETest, MakeUpgradeRequestMapsTheWebSocketSchemes) {
  HttpClient client;
  struct SchemeCase {
    std::string_view url;
    std::string_view originKey;
  };
  static constexpr SchemeCase kCases[]{
      {"ws://example.com/feed", "http://example.com:80"},    {"WS://example.com:81/feed", "http://example.com:81"},
      {"wss://example.com/feed", "https://example.com:443"}, {"wSs://example.com/feed", "https://example.com:443"},
      {"http://example.com/feed", "http://example.com:80"},  {"https://example.com/feed", "https://example.com:443"},
  };
  for (const SchemeCase& testCase : kCases) {
    const HttpRequest req = client.makeUpgradeRequest(testCase.url, "websocket");
    EXPECT_EQ(req.originKey(), testCase.originKey) << testCase.url;
    EXPECT_EQ(req.target(), "/feed") << testCase.url;
    EXPECT_EQ(req.headerValueOrEmpty(http::Upgrade), "websocket") << testCase.url;
    EXPECT_EQ(req.headerValueOrEmpty(http::Connection), "Upgrade") << testCase.url;
  }
  for (const std::string_view invalid :
       {"ws:/example.com", "wsx://example.com", "w://example.com", "ftp://example.com"}) {
    EXPECT_THROW(static_cast<void>(client.makeUpgradeRequest(invalid, "websocket")), std::invalid_argument) << invalid;
  }
}

TEST(HttpClientUpgrade, RefusesAnInvalidProtocol) {
  HttpClient client;
  // A protocol list, trimmed like any header value.
  const HttpRequest req = client.makeUpgradeRequest("ws://example.com/feed", " websocket, tcp ");
  EXPECT_EQ(req.headerValueOrEmpty(http::Upgrade), "websocket, tcp");
  // No CR or LF that would inject header lines, or a second request.
  for (const std::string_view invalid : {
           std::string_view{},
           std::string_view{" \t"},
           std::string_view{"websocket\r\nX-Evil: 1"},
           std::string_view{"websocket\n"},
           std::string_view{"web\0socket", 10},
       }) {
    EXPECT_THROW(static_cast<void>(client.makeUpgradeRequest("ws://example.com/feed", invalid)), std::invalid_argument);
  }
}

// The Upgrade header written by makeUpgradeRequest() cannot be replaced nor appended to, as it cannot be added, while
// the Host header can be replaced (another authority).
TEST(HttpClientUpgrade, ReservedHeadersOfTheRequestCannotBeReplaced) {
  HttpClient client;
  HttpRequest req = client.makeUpgradeRequest("ws://example.com/feed", "websocket");
  EXPECT_THROW(req.header(http::Upgrade, "h2c"), std::invalid_argument);
  EXPECT_THROW(req.headerAppendValue(http::Upgrade, "h2c"), std::invalid_argument);
  EXPECT_THROW(req.headerAppendValueIfAbsent(http::Upgrade, "websocket"), std::invalid_argument);
  EXPECT_EQ(req.headerValueOrEmpty(http::Upgrade), "websocket");
  req.header(http::Host, "other.example");
  EXPECT_EQ(req.headerValueOrEmpty(http::Host), "other.example");
}

TEST(HttpClientUpgrade, KeepsTheBytesReceivedWithThe101AndTheCookies) {
  RawServer server([](NativeHandle fd, int /*connIndex*/) {
    test::RecvHead(fd);
    test::sendAll(fd, RawSwitchingProtocols("Set-Cookie: session=abc\r\n") + "first bytes");
  });
  HttpClientConfig config;
  config.withCookies();
  HttpClient client(config);
  HttpUpgradeResult result = client.upgrade(client.makeUpgradeRequest(MakeUrl(server.port(), "/ws"), "tcp"));
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->connection.valid());
  EXPECT_EQ(std::string_view(result->connection.received), "first bytes");
  int nbCookies = 0;
  client.cookieJar().forEach([&nbCookies](const auto& /*cookie*/) { ++nbCookies; });
  EXPECT_EQ(nbCookies, 1);
}

TEST(HttpClientUpgrade, ServerClosingWithoutResponseFails) {
  RawServer server([](NativeHandle fd, int /*connIndex*/) { test::RecvHead(fd); });
  HttpClient client;
  HttpUpgradeResult result = client.upgrade(client.makeUpgradeRequest(MakeUrl(server.port(), "/ws"), "websocket"));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), HttpClientErrc::connectionClosed);
}

TEST(HttpClientUpgrade, ThroughAProxyUsesAConnectTunnel) {
  // The upgraded connection of a cleartext origin carries WebSocket frames, that a proxy would not forward.
  AddWebSocketRoute();
  TinyProxy proxy;
  HttpClientConfig cfg;
  cfg.withProxy(ProxyUrl(proxy.port()));
  HttpClient client(cfg);
  HttpUpgradeResult result = client.upgrade(MakeWebSocketUpgrade(client, MakeUrl(port, "/ws")));
  ASSERT_TRUE(result);
  EXPECT_EQ(result->response.status(), http::StatusCodeSwitchingProtocols);
  EXPECT_EQ(proxy.connectCount(), 1);
  // Origin-form target through the tunnel.
  EXPECT_TRUE(proxy.capturedHead().starts_with("CONNECT 127.0.0.1:")) << proxy.capturedHead();
}
#endif  // AERONET_ENABLE_WEBSOCKET

}  // namespace aeronet
