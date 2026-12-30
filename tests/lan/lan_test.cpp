// LAN tests: scenarios between a client (this program) and an aeronet-lan-server on another host, which loopback
// cannot exercise: MSG_ZEROCOPY sends that the kernel does not copy, completions at the pace of real acknowledgments,
// TCP segments of a real MTU, kTLS on a network device. See docs/development/testing.md#lan-tests.
//
// Environment:
//  - AERONET_LAN_HOST: host of the server. Unset or empty: a server started in this process, on loopback, where the
//    scenarios run too, with the expectations of a local peer (the kernel copies the zerocopy sends).
//  - AERONET_LAN_PORT (18080), AERONET_LAN_TLS_PORT (18443, 0 without TLS listener): its ports.
//  - AERONET_LAN_REQUIRE_ZEROCOPY=1: fail, instead of skipping, the tests that need sends that the kernel does not
//    copy when it copies them (a network device without scatter-gather, such as most Wi-Fi ones).
#include <gtest/gtest.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "aeronet/base-fd.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/client-protocol.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/native-handle.hpp"
#include "aeronet/test_util.hpp"
#include "lan-payload.hpp"
#include "lan-server.hpp"

#ifdef AERONET_ENABLE_WEBSOCKET
#include "aeronet/websocket-client.hpp"
#include "aeronet/websocket-config.hpp"
#include "aeronet/websocket-constants.hpp"
#endif

using namespace std::chrono_literals;

namespace aeronet::lan {
namespace {

constexpr uint16_t kDefaultPort = 18080;
constexpr uint16_t kDefaultTlsPort = 18443;
constexpr std::size_t kMiB = 1UL << 20U;

std::string_view Env(const char* name) {
  const char* value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe) no thread changes the environment
  return value == nullptr ? std::string_view{} : std::string_view(value);
}

uint16_t EnvPort(const char* name, uint16_t defaultPort) {
  const std::string_view text = Env(name);
  if (text.empty()) {
    return defaultPort;
  }
  uint16_t port = 0;
  const auto [ptr, errc] = std::from_chars(text.data(), text.data() + text.size(), port);
  if (errc != std::errc{} || ptr != text.data() + text.size()) {
    throw std::invalid_argument(std::string(name) + " is not a port: " + std::string(text));
  }
  return port;
}

bool IsLoopbackAddress(std::string_view address) {
  return address.starts_with("127.") || address == "::1" || address.starts_with("::ffff:127.");
}

HttpClientConfig ClientConfig(HttpVersionMode httpVersion = HttpVersionMode::Http1_1) {
  HttpClientConfig config;
  config.connectTimeout = 5s;
  config.requestTimeout = 120s;
  config.inactivityTimeout = 30s;
  config.httpVersion = httpVersion;
  // No Accept-Encoding: the bodies cross the network as they are.
  config.decompression.enable = false;
#ifdef AERONET_ENABLE_OPENSSL
  // The certificate of the server is self-signed.
  config.tlsVerifyPeer = false;
#endif
  return config;
}

// The server of the tests: the one of AERONET_LAN_HOST, or else a LanServer started in this process.
class LanTarget {
 public:
  static LanTarget& Get() {
    static LanTarget target;
    return target;
  }

  [[nodiscard]] std::string_view host() const noexcept { return _host; }

  [[nodiscard]] uint16_t port() const noexcept { return _port; }

  [[nodiscard]] uint16_t tlsPort() const noexcept { return _tlsPort; }

  // Whether the server sees this client at a non-loopback address: it is (most likely) on another host.
  [[nodiscard]] bool remote() const noexcept { return _remote; }

  // Whether a test needing sends that the kernel of the server does not copy fails, instead of being skipped, when it
  // copies them.
  [[nodiscard]] bool requireZerocopy() const noexcept { return _requireZerocopy; }

  // The URL of 'target' on the cleartext listener, or on the TLS one.
  [[nodiscard]] std::string url(std::string_view target, bool tls = false, std::string_view scheme = {}) const {
    if (scheme.empty()) {
      scheme = tls ? "https" : "http";
    }
    const bool ipv6 = _host.contains(':');
    return Format("{}://{}{}{}:{}{}", scheme, ipv6 ? "[" : "", _host, ipv6 ? "]" : "", tls ? _tlsPort : _port, target);
  }

 private:
  LanTarget()
      : _host(Env("AERONET_LAN_HOST")),
        _port(EnvPort("AERONET_LAN_PORT", kDefaultPort)),
        _tlsPort(EnvPort("AERONET_LAN_TLS_PORT", kDefaultTlsPort)),
        _requireZerocopy(Env("AERONET_LAN_REQUIRE_ZEROCOPY") == "1") {
    if (_host.empty()) {
      _localServer = std::make_unique<LanServer>(LanServerOptions{});
      _localServer->start();
      _host = "127.0.0.1";
      _port = _localServer->port();
      _tlsPort = _localServer->tlsPort();
    }
    HttpClient client(ClientConfig());
    const std::string infoUrl = url("/lan/info");
    const auto result = client.get(infoUrl);
    if (!result || result->status() != http::StatusCodeOK) {
      throw std::runtime_error(Format("cannot reach the LAN test server at {}: {}", infoUrl,
                                      result ? std::string_view("unexpected status") : ErrcToStr(result.error())));
    }
    _info = result->bodyInMemory();
    static constexpr std::string_view kAddressKey = R"("clientAddress":")";
    const std::size_t addressPos = _info.find(kAddressKey);
    if (addressPos != std::string::npos) {
      const std::size_t first = addressPos + kAddressKey.size();
      _remote = !IsLoopbackAddress(std::string_view(_info).substr(first, _info.find('"', first) - first));
    }
    std::cout << "[lan] server " << url("") << (_localServer ? " (in process)" : "") << ": " << _info << '\n';
    if (!_localServer && !_remote) {
      std::cout << "[lan] the server sees a loopback client: the tests expect what a local peer gets\n";
    }
  }

  std::unique_ptr<LanServer> _localServer;
  std::string _host;
  std::string _info;
  uint16_t _port;
  uint16_t _tlsPort;
  bool _remote{false};
  bool _requireZerocopy;
};

LanTarget& Target() { return LanTarget::Get(); }

// The client of the requests controlling the server (configuration, statistics), from the test thread only.
HttpClient& ControlClient() {
  static HttpClient client(ClientConfig());
  return client;
}

// The body of the 200 response to 'method' on 'target' of a listener. Fails the test (empty body) otherwise.
std::string Control(http::Method method, std::string_view target, bool tls = false) {
  HttpClient& client = ControlClient();
  const std::string url = Target().url(target, tls);
  const auto result = client.request(client.makeRequest(method, url));
  if (!result) {
    ADD_FAILURE() << url << ": " << ErrcToStr(result.error());
    return {};
  }
  if (result->status() != http::StatusCodeOK) {
    ADD_FAILURE() << url << ": status " << result->status() << ": " << result->bodyInMemory();
    return {};
  }
  return std::string(result->bodyInMemory());
}

bool ParseUint64(std::string_view text, uint64_t& value) noexcept {
  const char* pBeg = text.data();
  const char* pEnd = pBeg + text.size();
  const auto [ptr, errc] = std::from_chars(pBeg, pEnd, value);
  return !text.empty() && errc == std::errc{} && ptr == pEnd;
}

// Replaces the configuration of a listener by its initial one with the values of 'params' (see lan-server.cpp), and
// waits until the event loop of the listener has applied it (including listening-socket options such as TCP_NODELAY)
// before the caller opens its next connection.
void Configure(std::string_view params, bool tls = false) {
  const std::string target = params.empty() ? std::string("/lan/config") : "/lan/config?" + std::string(params);
  const std::string posted = Control(http::Method::PUT, target, tls);
  uint64_t expectedGeneration = 0;
  ASSERT_TRUE(ParseUint64(posted, expectedGeneration)) << "unexpected PUT /lan/config response: " << posted;
  ASSERT_GT(expectedGeneration, 0U);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  for (;;) {
    const std::string applied = Control(http::Method::GET, "/lan/config", tls);
    uint64_t appliedGeneration = 0;
    ASSERT_TRUE(ParseUint64(applied, appliedGeneration)) << "unexpected GET /lan/config response: " << applied;
    if (appliedGeneration >= expectedGeneration) {
      return;
    }
    ASSERT_LT(std::chrono::steady_clock::now(), deadline)
        << "timed out waiting for config generation " << expectedGeneration << " (last applied: " << applied << ")";
    std::this_thread::sleep_for(1ms);
  }
}

// A snapshot of the ServerStats of a listener.
class Stats {
 public:
  static Stats Fetch(bool tls = false) { return Stats(Control(http::Method::GET, "/lan/stats", tls)); }

  // The ServerStats field 'name'.
  [[nodiscard]] uint64_t operator[](std::string_view name) const {
    const std::string key = Format(R"("{}":)", name);
    const std::size_t pos = _json.find(key);
    uint64_t value = 0;
    if (pos == std::string::npos ||
        std::from_chars(_json.data() + pos + key.size(), _json.data() + _json.size(), value).ec != std::errc{}) {
      ADD_FAILURE() << "no " << name << " in the statistics " << _json;
    }
    return value;
  }

 private:
  explicit Stats(std::string json) : _json(std::move(json)) {}

  std::string _json;
};

uint64_t Delta(const Stats& before, const Stats& after, std::string_view name) { return after[name] - before[name]; }

// The statistics of the cleartext listener once the zerocopy sends made since 'before' completed, or after 'timeout'.
Stats WaitForZerocopyCompletions(const Stats& before, std::chrono::milliseconds timeout = 20s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  Stats stats = Stats::Fetch();
  while (Delta(before, stats, "zerocopyCompletedSends") < Delta(before, stats, "zerocopySends") &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(10ms);
    stats = Stats::Fetch();
  }
  return stats;
}

void PrintZerocopyCounters(std::string_view scenario, const Stats& before, const Stats& after) {
  std::cout << "[lan] " << scenario << ": zerocopySends " << Delta(before, after, "zerocopySends") << ", completed "
            << Delta(before, after, "zerocopyCompletedSends") << ", copied "
            << Delta(before, after, "zerocopyCopiedSends") << ", retain limit fallbacks "
            << Delta(before, after, "zerocopyRetainLimitFallbacks") << ", ENOBUFS fallbacks "
            << Delta(before, after, "zerocopyNoBufferSpaceFallbacks") << ", reset connections "
            << Delta(before, after, "zerocopyResetConnections") << '\n';
}

// Fails the test with 'why' when 'fail', skips it otherwise. The caller returns right after.
void FailOrSkip(const std::string& why, bool fail) {
  if (fail) {
    ADD_FAILURE() << why;
  } else {
    GTEST_SKIP() << why;
  }
}

// Whether the server sent with MSG_ZEROCOPY between 'before' and 'after'. Otherwise, reports why, failing or skipping
// the test, whose caller then returns. An exhausted locked memory (ENOBUFS) skips it unless
// AERONET_LAN_REQUIRE_ZEROCOPY is set: the processes of the user share it, the tests that ctest runs in parallel for
// instance. A fallback copies for up to a second, which may cover the next tests: without zerocopy sends, any ENOBUFS
// since the start of the server counts. 'strict' also skips a test whose sends failed once with ENOBUFS, when the
// copies would fail its expectations.
bool ZerocopyUsed(const Stats& before, const Stats& after, bool strict = false) {
  const uint64_t nbSends = Delta(before, after, "zerocopySends");
  const bool noBufferSpace = nbSends == 0 ? after["zerocopyNoBufferSpaceFallbacks"] != 0
                                          : strict && Delta(before, after, "zerocopyNoBufferSpaceFallbacks") != 0;
  if (noBufferSpace) {
    FailOrSkip("MSG_ZEROCOPY sends of the server failed with ENOBUFS: raise its locked memory limit (ulimit -l)",
               Target().requireZerocopy());
    return false;
  }
  if (nbSends == 0) {
    FailOrSkip("the server sent nothing with MSG_ZEROCOPY (unsupported by its kernel?)",
               !Target().remote() || Target().requireZerocopy());
    return false;
  }
  return true;
}

std::string CopiedMessage(uint64_t nbCopied, uint64_t nbSends) {
  return Format(
      "the kernel of the server copied {} of its {} zerocopy sends: the client is on the same host, or the network "
      "device of the server towards it does not do scatter-gather (most Wi-Fi ones, see 'ethtool -k <interface> | "
      "grep scatter-gather' on the server)",
      nbCopied, nbSends);
}

// A blocking connection to 'port' of the server, with TCP_NODELAY (the requests leave at once) and a receive timeout.
// A positive 'receiveBufferSize' is set before connecting, so that the window advertised to the server stays small.
BaseFd Connect(uint16_t port, int receiveBufferSize = 0, std::chrono::milliseconds recvTimeout = 30s) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  const std::string host(Target().host());
  const std::string service = std::to_string(port);
  addrinfo* pAddresses = nullptr;
  if (const int err = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &pAddresses); err != 0) {
    throw std::runtime_error(Format("getaddrinfo({}): {}", host, ::gai_strerror(err)));
  }
  const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> addresses(pAddresses, &::freeaddrinfo);
  for (const addrinfo* pAddress = pAddresses; pAddress != nullptr; pAddress = pAddress->ai_next) {
    // NOLINTNEXTLINE(bugprone-signed-bitwise)
    BaseFd sock(::socket(pAddress->ai_family, pAddress->ai_socktype | SOCK_CLOEXEC, pAddress->ai_protocol));
    if (!sock) {
      continue;
    }
    if (receiveBufferSize > 0) {
      test::SetReceiveBufferSize(sock.fd(), receiveBufferSize);
    }
    const int noDelay = 1;
    if (::setsockopt(sock.fd(), IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay)) != 0) {
      throw std::system_error(errno, std::generic_category(), "setsockopt(TCP_NODELAY)");
    }
    if (::connect(sock.fd(), pAddress->ai_addr, pAddress->ai_addrlen) == 0) {
      test::setRecvTimeout(sock.fd(), recvTimeout);
      return sock;
    }
  }
  throw std::runtime_error(Format("cannot connect to {}:{}", host, port));
}

std::string GetRequest(std::string_view target) { return Format("GET {} HTTP/1.1\r\nhost: lan\r\n\r\n", target); }

// Reads the HTTP/1.1 responses of a connection, in order, each with a Content-Length.
class ResponseReader {
 public:
  struct Response {
    http::StatusCode status{0};  // 0 when the connection ended or a read failed before the response
    std::string body;
  };

  // Reads at most 'maxReadBytes' per recv(), then waits 'pause' (a slow reader when positive).
  explicit ResponseReader(NativeHandle fd, std::size_t maxReadBytes = kMiB, std::chrono::milliseconds pause = 0ms)
      : _readBuffer(maxReadBytes), _pause(pause), _fd(fd) {}

  Response next() {
    for (;;) {
      const std::size_t headEnd = _buffer.find("\r\n\r\n", _pos);
      if (headEnd != std::string::npos) {
        Response response;
        std::size_t bodySize = 0;
        if (!parseHead(std::string_view(_buffer).substr(_pos, headEnd - _pos), response.status, bodySize)) {
          return {};
        }
        const std::size_t bodyStart = headEnd + 4U;
        if (_buffer.size() - bodyStart >= bodySize) {
          response.body.assign(_buffer, bodyStart, bodySize);
          _pos = bodyStart + bodySize;
          if (_pos * 2U > _buffer.size()) {
            _buffer.erase(0, _pos);
            _pos = 0;
          }
          return response;
        }
      }
      if (!receive()) {
        return {};
      }
    }
  }

  // The errno of the read that failed, 0 when the server closed the connection.
  [[nodiscard]] int lastError() const noexcept { return _lastError; }

 private:
  static bool parseHead(std::string_view head, http::StatusCode& status, std::size_t& bodySize) {
    static constexpr std::string_view kStatusLinePrefix = "HTTP/1.1 ";
    if (!head.starts_with(kStatusLinePrefix) ||
        std::from_chars(head.data() + kStatusLinePrefix.size(), head.data() + head.size(), status).ec != std::errc{}) {
      ADD_FAILURE() << "unexpected response head: " << head;
      return false;
    }
    std::string lowerHead(head);
    std::ranges::transform(lowerHead, lowerHead.begin(),
                           [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
    static constexpr std::string_view kContentLength = "\r\ncontent-length:";
    const std::size_t pos = lowerHead.find(kContentLength);
    if (pos == std::string::npos) {
      ADD_FAILURE() << "response without Content-Length: " << head;
      return false;
    }
    const std::size_t first = lowerHead.find_first_not_of(' ', pos + kContentLength.size());
    return std::from_chars(lowerHead.data() + first, lowerHead.data() + lowerHead.size(), bodySize).ec == std::errc{};
  }

  bool receive() {
    for (;;) {
      const auto nbRead = ::recv(_fd, _readBuffer.data(), _readBuffer.size(), 0);
      if (nbRead > 0) {
        _buffer.append(_readBuffer.data(), static_cast<std::size_t>(nbRead));
        if (_pause > 0ms) {
          std::this_thread::sleep_for(_pause);
        }
        return true;
      }
      if (nbRead == 0) {
        _lastError = 0;
        return false;
      }
      if (errno != EINTR) {
        _lastError = errno;
        return false;
      }
    }
  }

  std::string _buffer;
  std::vector<char> _readBuffer;
  std::chrono::milliseconds _pause;
  std::size_t _pos{0};
  NativeHandle _fd;
  int _lastError{0};
};

// Checks that 'body' is the payload of 'seed' of 'size' bytes. Returns a description of the difference, empty if none.
std::string PayloadError(std::string_view body, std::size_t size, uint64_t seed) {
  if (body.size() != size) {
    return Format("{} bytes received instead of {}", body.size(), size);
  }
  const std::size_t mismatch = FirstPayloadMismatch(body, seed);
  return mismatch == std::string_view::npos ? std::string{}
                                            : Format("byte {} of {} differs from the payload", mismatch, size);
}

// The body of the 200 response of 'client' to 'method' on 'url', with 'body'. Fails the test (empty body) otherwise.
std::string Exchange(HttpClient& client, http::Method method, const std::string& url, std::string_view body = {}) {
  auto result = body.empty()
                    ? client.request(client.makeRequest(method, url))
                    : client.request(client.makeRequest(method, url, body, http::ContentTypeApplicationOctetStream));
  if (!result) {
    ADD_FAILURE() << url << ": " << ErrcToStr(result.error());
    return {};
  }
  if (result->status() != http::StatusCodeOK) {
    ADD_FAILURE() << url << ": status " << result->status();
    return {};
  }
  return std::string(result->bodyInMemory());
}

class LanTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Every test starts from the initial configuration of the listeners.
    ASSERT_NO_FATAL_FAILURE(Configure(""));
    if (Target().tlsPort() != 0) {
      ASSERT_NO_FATAL_FAILURE(Configure("", true));
    }
  }
};

// ============================================================================
// MSG_ZEROCOPY (plaintext HTTP/1.1)
// ============================================================================

// The kernel only sends without copy to another host, through a network device doing scatter-gather: to a local peer,
// it copies, and reports it in the completions.
TEST_F(LanTest, ZerocopySendsAreNotCopiedByTheKernel) {
  ASSERT_NO_FATAL_FAILURE(Configure("zerocopyMode=enabled&zerocopyMinBytes=65536"));
  const Stats before = Stats::Fetch();
  BaseFd sock = Connect(Target().port());
  ResponseReader reader(sock.fd());
  static constexpr std::size_t kSize = 4 * kMiB;
  for (uint64_t seed = 1; seed <= 4; ++seed) {
    test::sendAll(sock.fd(), GetRequest(Format("/lan/bytes?size={}&seed={}", kSize, seed)), 5s);
    const ResponseReader::Response response = reader.next();
    ASSERT_EQ(response.status, http::StatusCodeOK) << "read error " << reader.lastError();
    ASSERT_EQ(PayloadError(response.body, kSize, seed), "");
  }
  // Before closing the connection: a close with sends in flight would reset it, losing their completions.
  const Stats after = WaitForZerocopyCompletions(before);
  PrintZerocopyCounters("4 responses of 4 MiB", before, after);
  if (!ZerocopyUsed(before, after)) {
    return;
  }
  const uint64_t nbSends = Delta(before, after, "zerocopySends");
  const uint64_t nbCopied = Delta(before, after, "zerocopyCopiedSends");
  ASSERT_EQ(Delta(before, after, "zerocopyCompletedSends"), nbSends);
  if (!Target().remote()) {
    EXPECT_EQ(nbCopied, nbSends) << "the kernel copies the data sent to a local socket";
    return;
  }
  if (nbCopied != 0) {
    FailOrSkip(CopiedMessage(nbCopied, nbSends), Target().requireZerocopy());
    return;
  }
  EXPECT_EQ(nbCopied, 0U);
}

// Opportunistic (the default) skips loopback peers, and stops using MSG_ZEROCOPY on a connection once the kernel
// copied its data: over a network device without scatter-gather, after the first response.
TEST_F(LanTest, OpportunisticZerocopyStopsOnlyOnceTheKernelCopies) {
  ASSERT_NO_FATAL_FAILURE(Configure("zerocopyMode=opportunistic&zerocopyMinBytes=65536"));
  const Stats first = Stats::Fetch();
  BaseFd sock = Connect(Target().port());
  ResponseReader reader(sock.fd());
  static constexpr uint32_t kNbResponses = 3;
  uint64_t nbSends[kNbResponses]{};
  uint64_t nbCopied[kNbResponses]{};
  for (uint32_t idx = 0; idx < kNbResponses; ++idx) {
    const Stats before = Stats::Fetch();
    const auto seed = 10 + idx;
    test::sendAll(sock.fd(), GetRequest(Format("/lan/bytes?size={}&seed={}", kMiB, seed)), 5s);
    const ResponseReader::Response response = reader.next();
    ASSERT_EQ(response.status, http::StatusCodeOK) << "read error " << reader.lastError();
    ASSERT_EQ(PayloadError(response.body, kMiB, seed), "");
    // The completions of this response decide whether the next one uses MSG_ZEROCOPY.
    const Stats after = WaitForZerocopyCompletions(before);
    nbSends[idx] = Delta(before, after, "zerocopySends");
    nbCopied[idx] = Delta(before, after, "zerocopyCopiedSends");
  }
  const Stats last = Stats::Fetch();
  PrintZerocopyCounters("3 responses of 1 MiB, Opportunistic", first, last);
  if (!Target().remote()) {
    for (uint32_t idx = 0; idx < kNbResponses; ++idx) {
      EXPECT_EQ(nbSends[idx], 0U) << "response " << idx << ": Opportunistic skips loopback peers";
    }
    return;
  }
  // The copies of a second after an ENOBUFS would stop no connection.
  if (!ZerocopyUsed(first, last, true)) {
    return;
  }
  ASSERT_GT(nbSends[0], 0U) << "the first response of a remote client is sent with MSG_ZEROCOPY";
  if (nbCopied[0] != 0) {
    std::cout << "[lan] " << CopiedMessage(nbCopied[0], nbSends[0]) << ": checking that Opportunistic stops\n";
    EXPECT_EQ(nbSends[1], 0U);
    EXPECT_EQ(nbSends[2], 0U);
    return;
  }
  EXPECT_GT(nbSends[1], 0U);
  EXPECT_GT(nbSends[2], 0U);
  EXPECT_EQ(nbCopied[1] + nbCopied[2], 0U);
}

// Pipelines 'nbRequests' requests of payloads of mixed sizes and kinds (in memory, file, streamed) on a new connection,
// then checks each response. Returns a description of the first error, empty if none.
std::string PipelineMixedResponses(int connectionIndex, int nbRequests) {
  static constexpr std::size_t kSizes[]{16384, 100000, 262151, kMiB, 3145741};
  struct Expected {
    uint64_t seed;
    std::size_t size;
  };
  std::vector<Expected> expected;
  std::string requests;
  for (int idx = 0; idx < nbRequests; ++idx) {
    const auto seed = (static_cast<uint64_t>(connectionIndex) * 1000) + static_cast<uint32_t>(idx) + 1U;
    std::size_t size = kSizes[static_cast<std::size_t>(idx) % std::size(kSizes)];
    if (idx % 7 == 3) {
      requests += GetRequest(Format("/lan/file?size={}&seed={}", size, seed));
    } else if (idx % 5 == 4) {
      static constexpr std::size_t kNbChunks = 8;
      const std::size_t chunkSize = size / kNbChunks;
      size = kNbChunks * chunkSize;
      requests += GetRequest(Format("/lan/stream?chunks={}&chunkSize={}&seed={}", kNbChunks, chunkSize, seed));
    } else {
      requests += GetRequest(Format("/lan/bytes?size={}&seed={}", size, seed));
    }
    expected.push_back({seed, size});
  }
  BaseFd sock = Connect(Target().port());
  test::sendAll(sock.fd(), requests, 10s);
  ResponseReader reader(sock.fd());
  for (const Expected& exp : expected) {
    const ResponseReader::Response response = reader.next();
    if (response.status != http::StatusCodeOK) {
      return Format("connection {}, seed {}: status {} (read error {})", connectionIndex, exp.seed, response.status,
                    reader.lastError());
    }
    if (std::string error = PayloadError(response.body, exp.size, exp.seed); !error.empty()) {
      return Format("connection {}, seed {}: {}", connectionIndex, exp.seed, error);
    }
  }
  return {};
}

// The bytes of a zerocopy send must stay unchanged until its completion: a buffer released or reused too early only
// corrupts the data that the kernel does not copy. Parameter: socketSendBufferBytes (0: tuned by the kernel), a small
// one making most writes partial.
class LanPipelinedZerocopyTest : public LanTest, public ::testing::WithParamInterface<uint32_t> {};

TEST_P(LanPipelinedZerocopyTest, ResponsesKeepTheirBytes) {
  ASSERT_NO_FATAL_FAILURE(
      Configure(Format("zerocopyMode=enabled&zerocopyMinBytes=16384&socketSendBufferBytes={}", GetParam())));
  const Stats before = Stats::Fetch();
  static constexpr int kNbConnections = 4;
  static constexpr int kNbRequests = 24;
  std::vector<std::string> errors(kNbConnections);
  {
    std::jthread clients[kNbConnections];
    for (int cnx = 0; cnx < kNbConnections; ++cnx) {
      clients[cnx] = std::jthread([cnx, &errors] {
        try {
          errors[static_cast<std::size_t>(cnx)] = PipelineMixedResponses(cnx, kNbRequests);
        } catch (const std::exception& ex) {
          errors[static_cast<std::size_t>(cnx)] = ex.what();
        }
      });
    }
  }
  for (const std::string& error : errors) {
    EXPECT_EQ(error, "");
  }
  const Stats after = WaitForZerocopyCompletions(before);
  PrintZerocopyCounters(Format("{} connections of {} pipelined responses", kNbConnections, kNbRequests), before, after);
  if (!ZerocopyUsed(before, after)) {
    return;
  }
  // No buffer left retained.
  EXPECT_EQ(Delta(before, after, "zerocopyCompletedSends"), Delta(before, after, "zerocopySends"));
}

INSTANTIATE_TEST_SUITE_P(SendBuffer, LanPipelinedZerocopyTest, ::testing::Values(0U, 65536U),
                         [](const ::testing::TestParamInfo<uint32_t>& info) {
                           return info.param == 0 ? std::string("AutoTuned") : Format("Bytes{}", info.param);
                         });

// A connection retains at most maxZerocopyPendingBytes until the completions of its sends, which arrive with the
// acknowledgments of the client: beyond it, the server copies, then uses MSG_ZEROCOPY again once they released buffers.
TEST_F(LanTest, ZerocopyRetainLimitCopiesUntilCompletionsReleaseBuffers) {
  ASSERT_NO_FATAL_FAILURE(Configure("zerocopyMode=enabled&zerocopyMinBytes=65536&maxZerocopyPendingBytes=262144"));
  const Stats before = Stats::Fetch();
  BaseFd sock = Connect(Target().port());
  static constexpr int kNbResponses = 16;
  static constexpr std::size_t kSize = 256UL << 10U;
  std::string requests;
  for (int idx = 0; idx < kNbResponses; ++idx) {
    requests += GetRequest(Format("/lan/bytes?size={}&seed={}", kSize, 100 + idx));
  }
  test::sendAll(sock.fd(), requests, 5s);
  ResponseReader reader(sock.fd());
  for (int idx = 0; idx < kNbResponses; ++idx) {
    const ResponseReader::Response response = reader.next();
    ASSERT_EQ(response.status, http::StatusCodeOK) << "response " << idx << ", read error " << reader.lastError();
    ASSERT_EQ(PayloadError(response.body, kSize, static_cast<uint64_t>(100 + idx)), "") << "response " << idx;
  }
  const Stats after = WaitForZerocopyCompletions(before);
  PrintZerocopyCounters("16 pipelined responses of 256 KiB, maxZerocopyPendingBytes 256 KiB", before, after);
  // A second of copies after an ENOBUFS would hide the retention limit.
  if (!ZerocopyUsed(before, after, true)) {
    return;
  }
  EXPECT_GT(Delta(before, after, "zerocopyRetainLimitFallbacks"), 0U);
  EXPECT_GE(Delta(before, after, "zerocopySends"), 2U) << "MSG_ZEROCOPY is used again once buffers are released";
  EXPECT_EQ(Delta(before, after, "zerocopyCompletedSends"), Delta(before, after, "zerocopySends"));
}

// A client that stops reading leaves the zerocopy sends of the server in flight: their buffers cannot be retained
// forever, so the connection is reset once they made no progress during keepAliveTimeout. The server keeps serving.
TEST_F(LanTest, ZerocopyReaderThatStopsReadingIsReset) {
  ASSERT_NO_FATAL_FAILURE(
      Configure("zerocopyMode=enabled&zerocopyMinBytes=65536&keepAliveTimeoutMs=300&socketSendBufferBytes=65536"));
  const Stats before = Stats::Fetch();
  {
    BaseFd sock = Connect(Target().port(), 16384, 2s);
    test::sendAll(sock.fd(), GetRequest(Format("/lan/bytes?size={}&seed=7", 8 * kMiB)), 5s);
    // A few KiB, then nothing: the window of the client closes.
    std::string received;
    while (received.size() < 16384 && test::RecvAppend(sock.fd(), received, 4096) > 0) {
    }
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    Stats stats = Stats::Fetch();
    while (Delta(before, stats, "zerocopyResetConnections") == 0 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(50ms);
      stats = Stats::Fetch();
    }
    PrintZerocopyCounters("a client that stops reading an 8 MiB response", before, stats);
    if (!ZerocopyUsed(before, stats)) {
      return;
    }
    EXPECT_EQ(Delta(before, stats, "zerocopyResetConnections"), 1U);
  }
  // The server still serves.
  HttpClient client(ClientConfig());
  EXPECT_EQ(PayloadError(Exchange(client, http::Method::GET, Target().url("/lan/bytes?size=1000&seed=8")), 1000, 8),
            "");
}

// ============================================================================
// TCP segments of a real network
// ============================================================================

// Median duration of 'nbRequests' requests of 'target' on one connection, measured after a few others.
std::chrono::microseconds MedianRequestDuration(std::string_view target, int nbRequests) {
  BaseFd sock = Connect(Target().port());
  ResponseReader reader(sock.fd());
  const std::string request = GetRequest(target);
  std::vector<std::chrono::microseconds> durations;
  static constexpr int kNbWarmupRequests = 3;
  for (int idx = 0; idx < kNbWarmupRequests + nbRequests; ++idx) {
    const auto start = std::chrono::steady_clock::now();
    test::sendAll(sock.fd(), request, 5s);
    const ResponseReader::Response response = reader.next();
    const auto duration =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
    if (response.status != http::StatusCodeOK) {
      ADD_FAILURE() << target << ": status " << response.status << ", read error " << reader.lastError();
      return {};
    }
    if (idx >= kNbWarmupRequests) {
      durations.push_back(duration);
    }
  }
  std::ranges::nth_element(durations, durations.begin() + (nbRequests / 2));
  return durations[static_cast<std::size_t>(nbRequests / 2)];
}

// With Nagle's algorithm, the end of a response written in several times would wait for the acknowledgment of its
// previous partial segment, up to 40 ms with delayed acknowledgments. Real networks have segments of about 1.4 KiB,
// instead of 64 KiB on loopback.
TEST_F(LanTest, NoResponseWaitsForAnAcknowledgment) {
  struct Case {
    std::string_view name;
    std::string_view target;
  };
  static constexpr Case kCases[]{
      {"body of a few segments", "/lan/bytes?size=10000&seed=2"},
      {"file just above inlineFileThresholdBytes (head, then sendfile)", "/lan/file?size=16385&seed=3"},
      {"file of 64 KiB", "/lan/file?size=65537&seed=3"},
      {"file of 300 KB", "/lan/file?size=300007&seed=4"},
      {"streamed body", "/lan/stream?chunks=4&chunkSize=100&seed=5"},
  };
  static constexpr int kNbRequests = 21;
  // A delayed acknowledgment holds a response for 40 ms at least.
  static constexpr auto kMaxExtraDelay = 20ms;
  ASSERT_NO_FATAL_FAILURE(Configure("tcpNoDelay=auto"));
  const auto smallBody = MedianRequestDuration("/lan/bytes?size=2048&seed=1", kNbRequests);
  for (const Case& testCase : kCases) {
    const auto duration = MedianRequestDuration(testCase.target, kNbRequests);
    std::cout << "[lan] " << testCase.name << ": median " << duration.count() << " us, small body " << smallBody.count()
              << " us\n";
    EXPECT_LT(duration, smallBody + kMaxExtraDelay) << testCase.name;
  }
}

// ============================================================================
// TLS
// ============================================================================

TEST_F(LanTest, TlsBodiesAndFilesKeepTheirBytes) {
  if (Target().tlsPort() == 0) {
    GTEST_SKIP() << "no TLS listener";
  }
  HttpClient client(ClientConfig());
  for (const std::size_t size : {std::size_t{65537}, std::size_t{4194311}}) {
    const std::string url = Target().url(Format("/lan/file?size={}&seed={}", size, size), true);
    EXPECT_EQ(PayloadError(Exchange(client, http::Method::GET, url), size, size), "") << url;
  }
  const std::string url = Target().url(Format("/lan/bytes?size={}&seed=5", 4 * kMiB), true);
  EXPECT_EQ(PayloadError(Exchange(client, http::Method::GET, url), 4 * kMiB, 5), "") << url;
}

// With kTLS, the kernel encrypts the files that sendfile() sends: the TLS listener enables it when it can
// (Opportunistic), which needs the tls kernel module and an OpenSSL built with kTLS on the server.
TEST_F(LanTest, KtlsSendsTheFiles) {
  if (Target().tlsPort() == 0) {
    GTEST_SKIP() << "no TLS listener";
  }
  const Stats before = Stats::Fetch(true);
  {
    HttpClient client(ClientConfig());
    static constexpr std::size_t kSize = 4194311;
    const std::string url = Target().url(Format("/lan/file?size={}&seed=6", kSize), true);
    ASSERT_EQ(PayloadError(Exchange(client, http::Method::GET, url), kSize, 6), "");
  }
  const Stats after = Stats::Fetch(true);
  std::cout << "[lan] kTLS: enabled connections " << Delta(before, after, "ktlsSendEnabledConnections")
            << ", fallbacks " << Delta(before, after, "ktlsSendEnableFallbacks") << ", bytes "
            << Delta(before, after, "ktlsSendBytes") << '\n';
  if (Delta(before, after, "ktlsSendEnabledConnections") == 0) {
    GTEST_SKIP() << "kTLS is not available on the server (tls kernel module, OpenSSL built with kTLS)";
  }
  EXPECT_GE(Delta(before, after, "ktlsSendBytes"), 4194311U);
}

// ============================================================================
// HTTP/1.1 uploads, HTTP/2 (h2c and h2), WebSocket
// ============================================================================

std::string Digest(std::string_view body) { return Format("{} {}", body.size(), Fnv1a64(body)); }

// Parameter: over TLS.
class LanUploadTest : public LanTest, public ::testing::WithParamInterface<bool> {};

TEST_P(LanUploadTest, BodiesKeepTheirBytes) {
  const bool tls = GetParam();
  if (tls && Target().tlsPort() == 0) {
    GTEST_SKIP() << "no TLS listener";
  }
  HttpClient client(ClientConfig());
  for (const std::size_t size : {std::size_t{1}, std::size_t{65537}, std::size_t{8388611}}) {
    const std::string body = MakePayload(size, size);
    EXPECT_EQ(Exchange(client, http::Method::POST, Target().url("/lan/digest", tls), body), Digest(body)) << size;
  }
}

INSTANTIATE_TEST_SUITE_P(Transport, LanUploadTest, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return std::string(info.param ? "Tls" : "Cleartext");
                         });

#ifdef AERONET_ENABLE_HTTP2
// Flow control windows (1 MiB by default) smaller than the bodies, credited at the pace of the network. Parameter:
// over TLS (h2 by ALPN), or cleartext with prior knowledge (h2c).
class LanHttp2Test : public LanTest, public ::testing::WithParamInterface<bool> {};

TEST_P(LanHttp2Test, ResponsesAndUploadsKeepTheirBytes) {
  const bool tls = GetParam();
  if (tls && Target().tlsPort() == 0) {
    GTEST_SKIP() << "no TLS listener";
  }
  HttpClient client(ClientConfig(HttpVersionMode::Http2));
  // A buffered HTTP/2 response must fit in maxOutboundBufferBytes (4 MiB), a file or a streamed one need not.
  static constexpr std::size_t kBufferedSize = 3 * kMiB;
  static constexpr std::size_t kSize = 8 * kMiB;
  EXPECT_EQ(PayloadError(Exchange(client, http::Method::GET,
                                  Target().url(Format("/lan/bytes?size={}&seed=21", kBufferedSize), tls)),
                         kBufferedSize, 21),
            "");
  EXPECT_EQ(PayloadError(
                Exchange(client, http::Method::GET, Target().url(Format("/lan/file?size={}&seed=22", kSize + 5), tls)),
                kSize + 5, 22),
            "");
  EXPECT_EQ(PayloadError(Exchange(client, http::Method::GET,
                                  Target().url("/lan/stream?chunks=64&chunkSize=65536&seed=23&chunked=1", tls)),
                         64UL * 65536, 23),
            "");
  const std::string body = MakePayload(kSize + 3, 24);
  EXPECT_EQ(Exchange(client, http::Method::POST, Target().url("/lan/digest", tls), body), Digest(body));
}

// Bodies within the flow control windows: their frames are sent from their memory (h2c only).
TEST_F(LanTest, Http2ZerocopyBodiesKeepTheirBytes) {
  ASSERT_NO_FATAL_FAILURE(Configure("zerocopyMode=enabled&zerocopyMinBytes=65536"));
  HttpClient client(ClientConfig(HttpVersionMode::Http2));
  const Stats before = Stats::Fetch();
  static constexpr std::size_t kSize = kMiB / 2;
  for (uint64_t seed = 31; seed < 39; ++seed) {
    ASSERT_EQ(PayloadError(Exchange(client, http::Method::GET,
                                    Target().url(Format("/lan/bytes?size={}&seed={}", kSize, seed), false)),
                           kSize, seed),
              "");
  }
  const Stats after = WaitForZerocopyCompletions(before);
  PrintZerocopyCounters("8 HTTP/2 responses of 512 KiB", before, after);
  if (!ZerocopyUsed(before, after)) {
    return;
  }
  const uint64_t nbSends = Delta(before, after, "zerocopySends");
  const uint64_t nbCopied = Delta(before, after, "zerocopyCopiedSends");
  EXPECT_GE(nbSends, 8U);
  EXPECT_EQ(Delta(before, after, "zerocopyCompletedSends"), nbSends);
  if (Target().remote() && nbCopied != 0) {
    FailOrSkip(CopiedMessage(nbCopied, nbSends), Target().requireZerocopy());
  }
}

INSTANTIATE_TEST_SUITE_P(Transport, LanHttp2Test, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return std::string(info.param ? "Tls" : "Cleartext");
                         });
#endif

#ifdef AERONET_ENABLE_WEBSOCKET
struct EchoState {
  std::vector<std::string> messages;
  bool closed{false};
};

EchoState& EchoStateOf(WebSocketConnection& cnx) { return *static_cast<EchoState*>(cnx.userData()); }

// Messages of all the frame length encodings, up to several MiB: split into many segments by the network.
TEST_F(LanTest, WebSocketMessagesAreEchoedWhole) {
  websocket::WebSocketConfig config;
#ifdef AERONET_ENABLE_ZLIB
  config.deflateConfig.enabled = false;  // random payloads
#endif
  WebSocketClient client(config, ClientConfig());
  EchoState state;
  const WebSocketClientCallbacks callbacks{
      .onOpen = nullptr,
      .onMessage =
          [](WebSocketConnection& cnx, std::span<const std::byte> payload, bool /*isBinary*/) {
            EchoStateOf(cnx).messages.emplace_back(reinterpret_cast<const char*>(payload.data()), payload.size());
          },
      .onPong = nullptr,
      .onClose = [](WebSocketConnection& cnx, websocket::CloseCode /*code*/,
                    std::string_view /*reason*/) { EchoStateOf(cnx).closed = true; },
  };
  const WebSocketConnectResult result = client.connect(Target().url("/lan/ws", false, "ws"), callbacks, &state);
  ASSERT_TRUE(result) << result.pErrorMessage;
  static constexpr std::size_t kSizes[]{1, 125, 126, 65535, 65536, 1048579, 8388617};
  std::vector<std::string> sent;
  for (const std::size_t size : kSizes) {
    sent.push_back(MakePayload(size, 500 + size));
    ASSERT_TRUE(result.pConnection->sendBinary(std::as_bytes(std::span(sent.back()))));
  }
  const auto deadline = std::chrono::steady_clock::now() + 60s;
  while (state.messages.size() < sent.size() && !state.closed && std::chrono::steady_clock::now() < deadline) {
    client.poll(10ms);
  }
  ASSERT_EQ(state.messages.size(), sent.size()) << (state.closed ? "connection closed" : "timeout");
  for (std::size_t idx = 0; idx < sent.size(); ++idx) {
    EXPECT_EQ(PayloadError(state.messages[idx], kSizes[idx], 500 + kSizes[idx]), "") << "message " << idx;
  }
  EXPECT_TRUE(result.pConnection->close());
}
#endif

}  // namespace
}  // namespace aeronet::lan
