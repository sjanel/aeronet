#include "aeronet/http-request.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "aeronet/compression-config.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/direct-compression-mode.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-message-mutators.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/temp-file.hpp"

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
#include "aeronet/encoding.hpp"
#include "aeronet/raw-chars.hpp"
#endif

namespace aeronet {

#if defined(AERONET_ENABLE_GLAZE) || defined(AERONET_ENABLE_PROTOBUF)
namespace {
// This file includes neither <aeronet/http-json.hpp> nor <aeronet/http-protobuf.hpp>: their body helpers, which the
// core headers only declare, are not callable here (a compile error instead of an undefined reference at link time).
struct NotSerialized {};

#ifdef AERONET_ENABLE_GLAZE
template <class T>
constexpr bool kHttpRequestBodyJsonCallable =
    requires(HttpRequest& request, const T& value) { request.bodyJson(value); };
static_assert(!kHttpRequestBodyJsonCallable<NotSerialized>);
template <class T>
constexpr bool kHttpRequestBodyYamlCallable =
    requires(HttpRequest& request, const T& value) { std::move(request).bodyYaml(value); };
static_assert(!kHttpRequestBodyYamlCallable<NotSerialized>);
#endif

#ifdef AERONET_ENABLE_PROTOBUF
template <class T>
constexpr bool kHttpRequestBodyProtoCallable =
    requires(HttpRequest& request, const T& msg) { std::move(request).bodyProto(msg); };
static_assert(!kHttpRequestBodyProtoCallable<NotSerialized>);
#ifndef AERONET_PROTOBUF_LITE
template <class T>
constexpr bool kHttpRequestBodyProtoJsonCallable =
    requires(HttpRequest& request, const T& msg) { request.bodyProtoJson(msg); };
static_assert(!kHttpRequestBodyProtoJsonCallable<NotSerialized>);
#endif
#endif
}  // namespace
#endif

// The setters of HttpMessageMutators return the HttpRequest with the value category of the object they are called on
// (a chain of calls on a temporary moves it), they add nothing to the layout of HttpMessage, and the base cannot be
// constructed, assigned, or destroyed directly outside HttpRequest.
static_assert(std::is_same_v<decltype(std::declval<HttpRequest&>().header("x-key", "value")), HttpRequest&>);
static_assert(
    std::is_same_v<decltype(std::declval<HttpRequest>().body("text").trailerAddLine("x-key", 1)), HttpRequest&&>);
static_assert(sizeof(HttpMessageMutators<HttpRequest>) == sizeof(HttpMessage));
static_assert(!std::is_copy_constructible_v<HttpMessageMutators<HttpRequest>>);
static_assert(!std::is_move_constructible_v<HttpMessageMutators<HttpRequest>>);
static_assert(!std::is_copy_assignable_v<HttpMessageMutators<HttpRequest>>);
static_assert(!std::is_move_assignable_v<HttpMessageMutators<HttpRequest>>);
static_assert(!std::is_destructible_v<HttpMessageMutators<HttpRequest>>);
static_assert(!std::is_constructible_v<HttpMessageMutators<HttpRequest>, const HttpRequest&>);
static_assert(std::is_copy_constructible_v<HttpRequest>);
static_assert(std::is_nothrow_move_constructible_v<HttpRequest>);
static_assert(std::is_copy_assignable_v<HttpRequest>);
static_assert(std::is_nothrow_move_assignable_v<HttpRequest>);

class HttpRequestTest : public ::testing::Test {
 protected:
  HttpRequest makeRequest(http::Method method, std::string_view url) {
    return {0, method, url, globalHeaders.fullStringWithLastSep(), makeRequestOptions()};
  }

  HttpRequest makeRequest(http::Method method, std::string_view url, std::string_view concatenatedHeaders) {
    return {0, method, url, concatenatedHeaders, makeRequestOptions()};
  }

  HttpRequest makeRequest(http::Method method, std::string_view url, std::string_view concatenatedHeaders,
                          std::string_view body,
                          std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    return {0U, method, url, concatenatedHeaders, makeRequestOptions(), body, contentType};
  }

  HttpRequest makeRequestWithoutTrailerHeader(http::Method method, std::string_view url) {
    return {0, method, url, globalHeaders.fullStringWithLastSep(), makeRequestOptions(false)};
  }
  // Overloads reserving extra room for headers the caller adds afterwards, as HttpClient::makeRequest does.
  HttpRequest makeRequestWithAdditionalCapacity(std::size_t additionalCapacity, http::Method method,
                                                std::string_view url) {
    return {additionalCapacity, method, url, globalHeaders.fullStringWithLastSep(), makeRequestOptions()};
  }
  HttpRequest makeRequestWithAdditionalCapacity(std::size_t additionalCapacity, http::Method method,
                                                std::string_view url, std::string_view body,
                                                std::string_view contentType) {
    return {additionalCapacity,   method, url,        globalHeaders.fullStringWithLastSep(),
            makeRequestOptions(), body,   contentType};
  }

  // Same as makeRequestWithAdditionalCapacity(), but capturing 'body' without copy.
  HttpRequest makeCapturedRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
                                  HttpPayload body, std::string_view contentType) {
    return {additionalCapacity,   method,          url,        globalHeaders.fullStringWithLastSep(),
            makeRequestOptions(), std::move(body), contentType};
  }

  static CompressionState CreateResponseCompressionState(CompressionConfig* config) {
    CompressionState ret{*config};
    ret.pCompressionConfig = config;
    return ret;
  }

  static HttpRequest FinalizeTrailersForHttp11(
      const HttpRequest& req, std::size_t minCapturedBodySize = std::numeric_limits<std::size_t>::max()) {
    return req.finalizeTrailersForHttp11(minCapturedBodySize);
  }

  static std::string_view CompleteRequestForHttp11(const HttpRequest& req) { return req.completeRequestForHttp11(); }

  static std::string_view CapturedPayloadForHttp11(const HttpRequest& req) { return req.capturedPayloadForHttp11(); }

  static bool IsAutomaticDirectCompression(const HttpRequest& req) { return req._opts.isAutomaticDirectCompression(); }

  using RedirectOutcome = HttpRequest::RedirectOutcome;

  static RedirectOutcome ResolveRedirectOutcome(HttpRequest& req, std::string_view location) {
    return req.resolveRedirect(location);
  }

  // Tell whether the redirect to 'location' was followed (the request now points to it).
  static bool ResolveRedirect(HttpRequest& req, std::string_view location) {
    const auto outcome = req.resolveRedirect(location);
    return outcome == RedirectOutcome::SameOrigin || outcome == RedirectOutcome::SameSite ||
           outcome == RedirectOutcome::CrossSite;
  }

  // Checks that 'req' is identical to 'expected' (a copy taken before a rejected update).
  static void ExpectSameRequest(const HttpRequest& req, const HttpRequest& expected) {
    EXPECT_EQ(req.originKey(), expected.originKey());
    EXPECT_EQ(CompleteRequestForHttp11(req), CompleteRequestForHttp11(expected));
    EXPECT_EQ(req.method(), expected.method());
    EXPECT_EQ(req.target(), expected.target());
    EXPECT_EQ(req.scheme(), expected.scheme());
    EXPECT_EQ(req.host(), expected.host());
    EXPECT_EQ(req.port(), expected.port());
    EXPECT_EQ(req.hostHeaderValue(), expected.hostHeaderValue());
    EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), expected.headerValueOrEmpty(http::ContentType));
    EXPECT_EQ(req.bodyInMemory(), expected.bodyInMemory());
  }

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  // Same as makeRequest(method, url), with a body compressed with 'encoding' by 'state'.
  HttpRequest makeCompressedRequest(http::Method method, std::string_view url, CompressionState& state,
                                    Encoding encoding) {
    HttpMessage::Options opts(state, encoding);
    opts.setHttpRequest();
    opts.setPrepared();
    return {0, method, url, globalHeaders.fullStringWithLastSep(), opts};
  }
#endif

  HttpMessage::Options makeRequestOptions(bool addTrailerHeader = true) {
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    HttpMessage::Options opts(compressionState, test::SupportedEncodings().front());
    // Vary header does not make sense for a request, we don't add it.
#else
    HttpMessage::Options opts;
#endif
    if (config.hasProxy()) {
      opts.setHasProxy();
    }
    if (!config.keepAlive) {
      opts.setClose();
    }
    if (addTrailerHeader) {
      opts.addTrailerHeader();
    }
    opts.setHttpRequest();
    opts.setPrepared();
    return opts;
  }

  ConcatenatedHeaders globalHeaders{{"user-agent: aeronet"}};
  HttpClientConfig config{};
  CompressionState compressionState = CreateResponseCompressionState(&config.requestCompression.codec);
};

TEST_F(HttpRequestTest, InvalidUrl) {
  EXPECT_THROW(makeRequest(http::Method::GET, "invalid-url"), std::invalid_argument);
  EXPECT_THROW(makeRequest(http::Method::GET, "http://"), std::invalid_argument);
  EXPECT_THROW(makeRequest(http::Method::GET, "http:///path"), std::invalid_argument);
  EXPECT_THROW(makeRequest(http::Method::GET, "http://:80/path"), std::invalid_argument);
  EXPECT_THROW(makeRequest(http::Method::GET, "http://host:port/path"), std::invalid_argument);
  EXPECT_THROW(makeRequest(http::Method::GET, "http://host:-1/path"), std::invalid_argument);
  EXPECT_THROW(makeRequest(http::Method::GET, "http://host:65536/path"), std::invalid_argument);

  EXPECT_THROW(makeRequest(http::Method::GET, "salut://invalid-host:55555/path", {}, "some body"),
               std::invalid_argument);

  // invalid target
  EXPECT_THROW(makeRequest(http::Method::GET, "http://host/path with space", {}, "some body"), std::invalid_argument);
}

// IsValidUrl() tells beforehand whether makeRequest() throws for a URL.
TEST_F(HttpRequestTest, IsValidUrlMatchesMakeRequest) {
  const std::string maxHost(std::numeric_limits<uint16_t>::max(), 'h');
  const std::string tooLongHost = maxHost + 'h';
  const std::string tooLongTarget(1UL << 24U, 'a');
  for (const std::string& url : {
           std::string("http://host"),
           std::string("https://example.com:8443/a?b=c#frag"),
           std::string("http://[::1]:8080/"),
           std::string("HTTP://Host/%2F"),
           "http://" + maxHost + "/",
           std::string("http://ex_am-ple.c0m~/"),
           std::string("http://a!$&'()*+,;=b/"),
           std::string("http://ex%41mple/"),
           std::string("http://[::ffff:192.0.2.1]/"),
           std::string("http://192.0.2.1:8080?q"),
       }) {
    EXPECT_TRUE(HttpRequest::IsValidUrl(url)) << url.substr(0, 64);
    EXPECT_NO_THROW(static_cast<void>(makeRequest(http::Method::GET, url))) << url.substr(0, 64);
  }
  for (const std::string& url : {
           std::string(),
           std::string("invalid-url"),
           std::string("ftp://host/"),
           std::string("http://"),
           std::string("http://user@host/"),
           std::string("http://host:0/"),
           std::string("http://host:65536/"),
           std::string("http://host/a b"),
           std::string("http://host/%zz"),
           std::string("http://host/%"),
           std::string("http://host/\x7F"),
           "http://" + tooLongHost + "/",
           "http://host/" + tooLongTarget,
           // Hosts that split the head of the request, or neither a name nor an IP address (RFC 3986 §3.2.2).
           std::string("http://evil\r\nX-Injected:1/"),
           std::string("http://a b/"),
           std::string("http://a\tb/"),
           std::string("http://a\x7F/"),
           std::string("http://h\xC3\xA9/"),
           std::string("http://a\"b/"),
           std::string("http://a<b>/"),
           std::string("http://%zz/"),
           std::string("http://h%4/"),
           std::string("http://::1/"),
           std::string("http://a:b:80/"),
           std::string("http://[example.com]/"),
           std::string("http://[::1%25eth0]/"),
           std::string("http://[::g]/"),
           // Not an IPv6 address (RFC 3986 §3.2.2), as the server would answer 400 for its Host.
           std::string("http://[:]/"),
           std::string("http://[1:::2]/"),
           std::string("http://[1:2:3:4:5:6:7:8:9]/"),
           std::string("http://[::12345]/"),
           std::string("http://[::256.0.0.1]/"),
       }) {
    EXPECT_FALSE(HttpRequest::IsValidUrl(url)) << url.substr(0, 64);
    EXPECT_THROW(static_cast<void>(makeRequest(http::Method::GET, url)), std::invalid_argument) << url.substr(0, 64);
  }
  // A redirect to a too long host is rejected without modifying the request.
  HttpRequest req = makeRequest(http::Method::GET, "http://host/path");
  const HttpRequest before = req;
  EXPECT_EQ(ResolveRedirectOutcome(req, "http://" + tooLongHost + "/"), RedirectOutcome::Invalid);
  ExpectSameRequest(req, before);
}

TEST_F(HttpRequestTest, TooBigTarget) {
  std::string bigTarget(1UL << 24U, 'a');
  EXPECT_THROW(makeRequest(http::Method::GET, "http://host/" + bigTarget), std::invalid_argument);
  auto req = makeRequest(http::Method::GET, "http://host/" + bigTarget.substr(0, 1UL << 22U));
  EXPECT_THROW(req.target(bigTarget), std::invalid_argument);
  EXPECT_TRUE(ResolveRedirect(req, "http://host/" + bigTarget.substr(0, 1UL << 22U)));
  const HttpRequest before = req;
  EXPECT_FALSE(ResolveRedirect(req, "http://host/" + bigTarget));
  ExpectSameRequest(req, before);
  // Too long relative and absolute paths are rejected (not thrown), without modifying the request.
  EXPECT_FALSE(ResolveRedirect(req, bigTarget));
  ExpectSameRequest(req, before);
  EXPECT_FALSE(ResolveRedirect(req, "/" + bigTarget));
  ExpectSameRequest(req, before);
}

TEST_F(HttpRequestTest, ConstructorWithProxy) {
  for (std::string_view scheme : {"http", "https"}) {
    config.withProxy(std::string(scheme) + "://proxy.example.com:8080");

    std::string url = std::string(scheme) + "://example.com/path";
    // the request-target is the absolute-form URL
    auto req = makeRequest(http::Method::PATCH, url);
    EXPECT_EQ(req.method(), http::Method::PATCH);
    EXPECT_EQ(req.scheme(), scheme);
    EXPECT_EQ(req.host(), "example.com");
    if (scheme == "http") {
      EXPECT_EQ(req.target(), "http://example.com:80/path");
    } else {
      EXPECT_EQ(req.target(), "/path");
    }
    EXPECT_EQ(req.port(), scheme == "http" ? 80 : 443);
    EXPECT_EQ(req.isTlsRequest(), scheme == "https");
    EXPECT_EQ(req.originKey(), scheme == "https" ? "https://example.com:443" : "http://example.com:80");

    req = makeRequest(http::Method::OPTIONS, url, {}, "payload", "text/plain");
    EXPECT_EQ(req.method(), http::Method::OPTIONS);
    EXPECT_EQ(req.scheme(), scheme);
    EXPECT_EQ(req.host(), "example.com");
    if (scheme == "http") {
      EXPECT_EQ(req.target(), "http://example.com:80/path");
    } else {
      EXPECT_EQ(req.target(), "/path");
    }
    EXPECT_EQ(req.port(), scheme == "http" ? 80 : 443);
    EXPECT_EQ(req.isTlsRequest(), scheme == "https");
    EXPECT_EQ(req.originKey(), scheme == "https" ? "https://example.com:443" : "http://example.com:80");
    EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), "text/plain");
    EXPECT_EQ(req.bodyInMemory(), "payload");
  }
}

TEST_F(HttpRequestTest, ConstructorWithProxyBracketsIpv6Host) {
  config.withProxy("http://proxy.example.com:8080");

  auto req = makeRequest(http::Method::GET, "http://[::1]:8080/p");
  EXPECT_EQ(req.host(), "::1");
  EXPECT_EQ(req.port(), 8080);
  EXPECT_EQ(req.target(), "http://[::1]:8080/p");
  EXPECT_EQ(req.originKey(), "http://[::1]:8080");
  EXPECT_EQ(req.headerValueOrEmpty(http::Host), "[::1]:8080");
}

TEST_F(HttpRequestTest, ConstructorRejectsEmptyTarget) {
  EXPECT_THROW(makeRequest(http::Method::GET, ""), std::invalid_argument);
}

TEST_F(HttpRequestTest, ConstructorRejectsSpaceInTarget) {
  EXPECT_THROW(makeRequest(http::Method::GET, "https://example.com/hello world"), std::invalid_argument);
}

TEST_F(HttpRequestTest, ConstructorAcceptsPercentEncodedTarget) {
  auto req = makeRequest(http::Method::GET, "https://example.com/hello%20world%2Ftest");

  EXPECT_EQ(req.target(), "/hello%20world%2Ftest");
}

TEST_F(HttpRequestTest, ConstructorRejectsTrailingPercent) {
  EXPECT_THROW(makeRequest(http::Method::GET, "https://example.com/test%"), std::invalid_argument);
}

TEST_F(HttpRequestTest, ConstructorRejectsIncompletePercentEncoding) {
  EXPECT_THROW(makeRequest(http::Method::GET, "https://example.com/test%2"), std::invalid_argument);
}

TEST_F(HttpRequestTest, ConstructorRejectsInvalidPercentEncoding) {
  EXPECT_THROW(makeRequest(http::Method::GET, "https://example.com/test%2G"), std::invalid_argument);

  EXPECT_THROW(makeRequest(http::Method::GET, "https://example.com/test%XZ"), std::invalid_argument);
}

TEST_F(HttpRequestTest, ConstructorRejectsDeleteControlCharacter) {
  auto req = makeRequest(http::Method::GET, "https://example.com/test");
  std::string target = "/test";
  target.push_back('\x7F');

  EXPECT_THROW(req.target(""), std::invalid_argument);
  EXPECT_THROW(req.target(target), std::invalid_argument);
  EXPECT_THROW(req.target("/test%!!"), std::invalid_argument);
}

TEST_F(HttpRequestTest, ConstructorRejectsTooLongTarget) {
  std::string target(1UL << 24U, 'a');

  EXPECT_THROW(makeRequest(http::Method::GET, "https://example.com/" + target), std::invalid_argument);
}

TEST_F(HttpRequestTest, MethodAndUrlConstructor) {
  for (uint32_t methodPos = 0; methodPos < http::kNbMethods; ++methodPos) {
    http::Method method = static_cast<http::Method>(1U << methodPos);
    for (std::string_view scheme : {"http", "https"}) {
      for (std::string_view host : {"example.com", "example.com:8080"}) {
        // NOLINTNEXTLINE(readability-avoid-nested-conditional-operator)
        uint16_t port = host.ends_with(":8080") ? 8080 : (scheme == "http" ? 80 : 443);
        for (std::string_view target : {"/x", "/y/z?q=1"}) {
          std::string url = std::string(scheme) + "://" + std::string(host) + std::string(target);

          auto req = makeRequest(method, url);
          EXPECT_EQ(req.method(), method);
          EXPECT_EQ(req.scheme(), scheme);
          EXPECT_EQ(req.host(), host.substr(0, host.find(':')));
          EXPECT_EQ(req.target(), target);
          EXPECT_EQ(req.port(), port);
          EXPECT_EQ(req.isTlsRequest(), scheme == "https");
          EXPECT_EQ(req.originKey(),
                    std::string(scheme) + std::string("://") + std::string(req.host()) + ":" + std::to_string(port));
          EXPECT_EQ(req.statusLineSize(), http::MethodToStr(method).size() + 1U + target.size() + 1U +
                                              http::HTTP10Sv.size() + http::CRLF.size());
          EXPECT_EQ(req.statusLineLength(), req.statusLineSize());
          EXPECT_EQ(req.file(), nullptr);
        }
      }
    }
  }
}

TEST_F(HttpRequestTest, EmptyConcatenatedHeaders) {
  auto req = makeRequest(http::Method::GET, "http://host/path", {}, "some body");
  EXPECT_EQ(req.headerValueOrEmpty("user-agent"), "");
  EXPECT_EQ(req.bodyInMemory(), "some body");

  req = makeRequest(http::Method::GET, "http://host/path", {}, "payload", "text/plain");
  EXPECT_EQ(req.headerValueOrEmpty("user-agent"), "");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "payload");

  req = makeRequest(http::Method::GET, "http://host/path", {});
  EXPECT_EQ(req.headerValueOrEmpty("user-agent"), "");
  EXPECT_EQ(req.bodyInMemory(), "");
}

TEST_F(HttpRequestTest, Headers) {
  auto req = makeRequest(http::Method::GET, "http://host/path", {}, "some body");
  req.headerAddLine("x-a", "1").headerAddLine("x-b", "2");
  EXPECT_EQ(req.headerValueOrEmpty("x-a"), "1");
  EXPECT_EQ(req.headerValueOrEmpty("x-b"), "2");

  static constexpr std::string_view kExpectedHeadersFlatView =
      "host: host\r\n"
      "x-a: 1\r\n"
      "x-b: 2\r\n"
      "content-type: application/octet-stream\r\n"
      "content-length: 9\r\n";

  EXPECT_EQ(req.headersFlatView(), kExpectedHeadersFlatView);
  EXPECT_EQ(req.headersSize(), kExpectedHeadersFlatView.size());
}

// Regression test: body-less request built with a non-zero additionalCapacity, then mutated with headerAddLine().
//
// The constructor used to derive bodyStartPos from neededCapacity, which also covers additionalCapacity - reserved but
// deliberately left unwritten for the caller's own headers. bodyStartPos therefore sat additionalCapacity bytes past
// the head, and everything downstream read from it went wrong:
//   - headersFlatView() exposed the reserved, uninitialized tail;
//   - bodyLength() computes _data.size() - bodyStartPos(), so it underflowed and the message claimed a huge body;
//   - headerAddLineUnchecked() derived its insertion pointer from bodyStartPos and, seeing a non-zero body length, took
//     the has-a-body branch to scan backwards for a Content-Type header that a body-less request never has, then
//     memmove'd a length computed from (_data.end() - insertPtr), which can go negative and wrap.
// In a release build that was heap corruption and a SIGSEGV; under ASan it reports a heap-buffer-overflow. The
// assertions here fail deterministically without the fix, before any out-of-bounds access is even reached.
TEST_F(HttpRequestTest, HeaderRemoveAllLines) {
  auto req = makeRequest(http::Method::POST, "http://example.com/path");
  req.headerAddLine(http::Cookie, "a=1").headerAddLine("x-keep", "k").headerAddLine(http::Cookie, "b=2");
  req.body("payload", "text/plain");

  req.headerRemoveAllLines(http::Cookie);

  EXPECT_FALSE(req.headerValue(http::Cookie).has_value());
  EXPECT_EQ(req.headerValueOrEmpty("x-keep"), "k");
  EXPECT_EQ(req.headerValueOrEmpty(http::Host), "example.com");
  EXPECT_EQ(req.bodyInMemory(), "payload");
  EXPECT_THROW(req.headerRemoveAllLines(http::Host), std::invalid_argument);

  auto chained = makeRequest(http::Method::GET, "http://example.com/path")
                     .headerAddLine(http::Authorization, "Bearer token")
                     .headerRemoveAllLines(http::Authorization);
  EXPECT_FALSE(chained.headerValue(http::Authorization).has_value());
}

TEST_F(HttpRequestTest, BodylessRequestWithAdditionalCapacityKeepsBodyStartAtHeadEnd) {
  static constexpr LowerAsciiKey kAuthorization = "authorization";
  // Realistically sized bearer token: big enough that the old overshoot was unmistakable.
  const std::string tokenValue = "Bearer " + std::string(1024, 'x');
  const std::size_t additionalCapacity = http::HeaderSize(kAuthorization.size(), tokenValue.size());

  auto req =
      makeRequestWithAdditionalCapacity(additionalCapacity, http::Method::GET, "http://example.com/path?query=1");

  static constexpr std::string_view kHeadersBeforeAdd =
      "host: example.com\r\n"
      "user-agent: aeronet\r\n";

  // Reserved-but-unwritten capacity must count as neither head nor body.
  EXPECT_EQ(req.headSize(), req.sizeInlined());
  EXPECT_EQ(req.bodyLength(), 0U);
  EXPECT_FALSE(req.hasBodyInlined());
  EXPECT_GE(req.capacityInlined(), req.sizeInlined() + additionalCapacity);
  EXPECT_EQ(req.headersFlatView(), kHeadersBeforeAdd);

  // The point of additionalCapacity: this header fits without reallocating. It must land at the end of the head, not in
  // the reserved tail.
  req.headerAddLine(kAuthorization, tokenValue);

  EXPECT_EQ(req.headerValueOrEmpty(kAuthorization), tokenValue);
  EXPECT_EQ(req.headerValueOrEmpty("user-agent"), "aeronet");
  EXPECT_EQ(req.headerValueOrEmpty("host"), "example.com");
  EXPECT_EQ(req.headSize(), req.sizeInlined());
  EXPECT_EQ(req.bodyLength(), 0U);
  EXPECT_FALSE(req.hasBodyInlined());

  const std::string expectedHeadersAfterAdd =
      std::string(kHeadersBeforeAdd) + std::string(kAuthorization) + ": " + tokenValue + "\r\n";
  EXPECT_EQ(req.headersFlatView(), expectedHeadersAfterAdd);
  EXPECT_EQ(req.headersSize(), expectedHeadersAfterAdd.size());

  // A second header no longer fits in the reserved capacity, exercising the grow path of headerAddLineUnchecked.
  req.headerAddLine("x-trace-id", "abc123");

  EXPECT_EQ(req.headerValueOrEmpty("x-trace-id"), "abc123");
  EXPECT_EQ(req.headerValueOrEmpty(kAuthorization), tokenValue);
  EXPECT_EQ(req.headerValueOrEmpty("host"), "example.com");
  EXPECT_EQ(req.headSize(), req.sizeInlined());
  EXPECT_EQ(req.bodyLength(), 0U);
}

// Same shape as above, but with a body: this path was already correct (the constructor taking a body fixes bodyStartPos
// up after writing the head), so it guards against the fix regressing it.
TEST_F(HttpRequestTest, BodyRequestWithAdditionalCapacityKeepsBodyStartBeforeBody) {
  static constexpr LowerAsciiKey kAuthorization = "authorization";
  static constexpr std::string_view kBody = "payload";
  const std::string tokenValue = "Bearer " + std::string(512, 'y');
  const std::size_t additionalCapacity = http::HeaderSize(kAuthorization.size(), tokenValue.size());

  auto req = makeRequestWithAdditionalCapacity(additionalCapacity, http::Method::POST, "http://example.com/path", kBody,
                                               http::ContentTypeApplicationJson);

  EXPECT_EQ(req.bodyLength(), kBody.size());
  EXPECT_EQ(req.bodyInMemory(), kBody);
  EXPECT_EQ(req.headSize(), req.sizeInlined() - kBody.size());

  req.headerAddLine(kAuthorization, tokenValue);

  EXPECT_EQ(req.headerValueOrEmpty(kAuthorization), tokenValue);
  EXPECT_EQ(req.bodyInMemory(), kBody);
  EXPECT_EQ(req.bodyLength(), kBody.size());
  EXPECT_EQ(req.headSize(), req.sizeInlined() - kBody.size());
  // Content-Type and Content-Length must stay adjacent to the body, after the freshly inserted header.
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), http::ContentTypeApplicationJson);
}

TEST_F(HttpRequestTest, ConstructorCapturingBodyMatchesBodySetter) {
  const std::string largeBody(1UL << 20U, 'L');
  for (std::string_view body : {std::string_view("payload"), std::string_view(largeBody)}) {
    SCOPED_TRACE(body.size());
    std::string str(body);
    const char* pStr = str.data();
    auto req = makeCapturedRequest(0, http::Method::POST, "http://example.com/path", HttpPayload(std::move(str)),
                                   " application/json ");
    auto expected = makeRequest(http::Method::POST, "http://example.com/path");
    expected.body(std::string(body), http::ContentTypeApplicationJson);

    EXPECT_TRUE(req.hasBodyCaptured());
    EXPECT_FALSE(req.hasBodyInlined());
    if (body.size() == largeBody.size()) {  // a small string has its data in the std::string object (SSO)
      EXPECT_EQ(req.bodyInMemory().data(), pStr);
    }
    EXPECT_EQ(req.bodyInMemory(), body);
    EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), http::ContentTypeApplicationJson);
    EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), std::to_string(body.size()));
    EXPECT_EQ(CompleteRequestForHttp11(req), CompleteRequestForHttp11(expected));
    EXPECT_EQ(CapturedPayloadForHttp11(req), CapturedPayloadForHttp11(expected));
    EXPECT_EQ(req.originKey(), expected.originKey());
    EXPECT_EQ(req.target(), "/path");
  }
}

TEST_F(HttpRequestTest, ConstructorCapturingBodyOfEachOwnedType) {
  static constexpr std::string_view kBody = "owned";
  std::vector<std::byte> bytes(kBody.size());
  std::ranges::copy(kBody, reinterpret_cast<char*>(bytes.data()));
  auto charBuf = std::make_unique<char[]>(kBody.size());
  std::ranges::copy(kBody, charBuf.get());
  auto bytesBuf = std::make_unique<std::byte[]>(kBody.size());
  std::ranges::copy(kBody, reinterpret_cast<char*>(bytesBuf.get()));

  HttpPayload payloads[]{
      HttpPayload(std::vector<char>(kBody.begin(), kBody.end())),
      HttpPayload(std::move(bytes)),
      HttpPayload(std::move(charBuf), kBody.size()),
      HttpPayload(std::move(bytesBuf), kBody.size()),
  };
  for (HttpPayload& payload : payloads) {
    auto req = makeCapturedRequest(0, http::Method::PUT, "https://example.com/upload", std::move(payload),
                                   http::ContentTypeApplicationOctetStream);
    EXPECT_TRUE(req.hasBodyCaptured());
    EXPECT_EQ(req.bodyInMemory(), kBody);
    EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), "5");
    EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), http::ContentTypeApplicationOctetStream);
  }
}

TEST_F(HttpRequestTest, ConstructorCapturingEmptyBodyHasNoBody) {
  // The content type of an empty body is not checked, as with the body setters.
  auto req = makeCapturedRequest(0, http::Method::POST, "http://example.com/path", HttpPayload(std::string()), "");
  auto expected = makeRequest(http::Method::POST, "http://example.com/path");

  EXPECT_FALSE(req.hasBody());
  EXPECT_FALSE(req.hasHeader(http::ContentType));
  EXPECT_FALSE(req.hasHeader(http::ContentLength));
  EXPECT_EQ(CompleteRequestForHttp11(req), CompleteRequestForHttp11(expected));
}

TEST_F(HttpRequestTest, ConstructorCapturingBodyRejectsInvalidUrlAndContentType) {
  EXPECT_THROW(makeCapturedRequest(0, http::Method::POST, "invalid-url", HttpPayload(std::string("x")), "text/plain"),
               std::invalid_argument);
  EXPECT_THROW(makeCapturedRequest(0, http::Method::POST, "http://host/path", HttpPayload(std::string("x")), ""),
               std::invalid_argument);
  EXPECT_THROW(
      makeCapturedRequest(0, http::Method::POST, "http://host/path", HttpPayload(std::string("x")), "a/b\r\nx: y"),
      std::invalid_argument);
}

TEST_F(HttpRequestTest, ConstructorCapturingBodyWithAdditionalCapacityAddsHeaderWithoutRealloc) {
  static constexpr LowerAsciiKey kAuthorization = "authorization";
  static constexpr std::string_view kBody = "payload";
  const std::string tokenValue = "Bearer " + std::string(512, 'y');
  const std::size_t additionalCapacity = http::HeaderSize(kAuthorization.size(), tokenValue.size());

  auto req = makeCapturedRequest(additionalCapacity, http::Method::POST, "http://example.com/path",
                                 HttpPayload(std::string(kBody)), http::ContentTypeApplicationJson);
  const std::size_t capacity = req.capacityInlined();
  EXPECT_EQ(req.headSize(), req.sizeInlined());

  // The embedded payload is moved out and back around the head growth, without reallocating the buffer.
  req.headerAddLine(kAuthorization, tokenValue);

  EXPECT_EQ(req.capacityInlined(), capacity);
  EXPECT_EQ(req.headerValueOrEmpty(kAuthorization), tokenValue);
  EXPECT_TRUE(req.hasBodyCaptured());
  EXPECT_EQ(req.bodyInMemory(), kBody);
  EXPECT_EQ(req.headSize(), req.sizeInlined());
  // Content-Type and Content-Length stay last, after the freshly inserted header.
  EXPECT_TRUE(req.headersFlatView().ends_with("content-type: application/json\r\ncontent-length: 7\r\n"));
}

TEST_F(HttpRequestTest, HostHeaderShouldBeReserved) {
  auto req = makeRequest(http::Method::GET, "http://host/path", {}, "some body");
  EXPECT_THROW(req.headerAddLine("host", "newhost"), std::invalid_argument);
  EXPECT_THROW(req.headerRemoveLine("host"), std::invalid_argument);
  EXPECT_THROW(req.headerRemoveValue("host", req.headerValueOrEmpty("host")), std::invalid_argument);
  // The Host header is present: appending to it would make a list of hosts, even when it already has the value.
  EXPECT_THROW(req.headerAppendValue("host", "other"), std::invalid_argument);
  EXPECT_THROW(req.headerAppendValueIfAbsent("host", "other"), std::invalid_argument);
  EXPECT_THROW(req.headerAppendValueIfAbsent("host", "host"), std::invalid_argument);
  EXPECT_EQ(req.headerValueOrEmpty("host"), "host");
  EXPECT_FALSE(req.headersFlatView().contains("other"));
}

// Server is a response field, but a request may carry it: the Fetch Standard lets a script send it.
TEST_F(HttpRequestTest, ServerHeaderIsAllowed) {
  auto req = makeRequest(http::Method::GET, "http://h/p");
  req.headerAddLine(http::Server, "custom-agent").headerAppendValueIfAbsent(http::Server, "other");
  EXPECT_EQ(req.headerValueOrEmpty(http::Server), "custom-agent, other");
}

TEST_F(HttpRequestTest, HeaderInlineAddLine) {
  const auto writeValue = [](char* out) -> std::size_t {
    static constexpr std::string_view kInplace = "in place";
    std::memcpy(out, kInplace.data(), kInplace.size());
    return kInplace.size();
  };
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.headerInlineAddLine("x-inline", 16, writeValue);
  req = std::move(req).headerInlineAddLine("x-empty", 4, [](char*) -> std::size_t { return 0; });
  EXPECT_EQ(req.headerValueOrEmpty("x-inline"), "in place");
  EXPECT_EQ(req.headerValue("x-empty"), std::string_view{});

  // The reserved request headers are refused, as by headerAddLine().
  EXPECT_THROW(req.headerInlineAddLine("host", 16, writeValue), std::invalid_argument);
  EXPECT_THROW(req.headerInlineAddLine("te", 16, writeValue), std::invalid_argument);
  EXPECT_THROW(req.headerInlineAddLine(http::ContentType, 16, writeValue), std::invalid_argument);

  req.body("payload");
  EXPECT_THROW(req.headerInlineAddLine("x-after-body", 16, writeValue), std::logic_error);
  EXPECT_FALSE(req.hasHeader("x-after-body"));
  EXPECT_EQ(req.headerValueOrEmpty("host"), "h");
  EXPECT_EQ(req.bodyInMemory(), "payload");
}

TEST_F(HttpRequestTest, LvalueFluentSetters) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.method(http::Method::PUT).header("x-a", "1").headerAddLine("x-b", "2").body("payload");
  EXPECT_EQ(req.method(), http::Method::PUT);
  EXPECT_EQ(req.host(), "h");
  EXPECT_EQ(req.bodyInMemory(), "payload");
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  EXPECT_EQ(req.directCompressionMode(), DirectCompressionMode::Auto);
#else
  EXPECT_EQ(req.directCompressionMode(), DirectCompressionMode::Off);
#endif
  EXPECT_EQ(req.target(), "/p");
  req.body(std::string_view{});
  req.contentEncoding("custom-codec");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentEncoding), "custom-codec");
  req.headerAppendValue(http::ContentEncoding, "another-codec");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentEncoding), "custom-codec, another-codec");
  req.headerRemoveValue(http::ContentEncoding, "custom-codec");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentEncoding), "another-codec");
  req.headerRemoveLine(http::ContentEncoding);
  EXPECT_FALSE(req.hasHeader(http::ContentEncoding));
  EXPECT_EQ(req.target(), "/p");
}

TEST_F(HttpRequestTest, HeaderAppendValueIfAbsent) {
  auto req = makeRequest(http::Method::GET, "http://h/p");
  req.headerAppendValueIfAbsent("cache-control", "no-cache").headerAppendValueIfAbsent("cache-control", "No-Cache");
  req = std::move(req).headerAppendValueIfAbsent("cache-control", "no-store");
  EXPECT_EQ(req.headerValueOrEmpty("cache-control"), "no-cache, no-store");

  // '*' has every element for vary only.
  req.headerAddLine("x-list", "*");
  req.headerAppendValueIfAbsent("x-list", "a");
  EXPECT_EQ(req.headerValueOrEmpty("x-list"), "*, a");

  req.body("payload");
  EXPECT_THROW(req.headerAppendValueIfAbsent(http::ContentLength, "7"), std::invalid_argument);
}

// Replacing an existing header validates the new value, as adding one does: CR or LF would inject header lines. The
// user may replace the Host header, but not with an invalid value.
TEST_F(HttpRequestTest, HeaderReplaceRejectsInvalidValue) {
  auto req = makeRequest(http::Method::GET, "http://h/p");
  req.header("x-a", "1");
  EXPECT_THROW(req.header("x-a", "1\r\nx-injected: 1"), std::invalid_argument);
  EXPECT_THROW(req.header("host", "h\r\nx-injected: 1"), std::invalid_argument);
  EXPECT_EQ(req.headerValueOrEmpty("x-a"), "1");
  EXPECT_EQ(req.headerValueOrEmpty("host"), "h");
  EXPECT_FALSE(req.hasHeader("x-injected"));
}

TEST_F(HttpRequestTest, RvalueFluentSetters) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req = std::move(req).method(http::Method::PUT).header("x-a", "1").headerAddLine("x-b", "2").body("payload");
  EXPECT_EQ(req.method(), http::Method::PUT);
  EXPECT_EQ(req.host(), "h");
  EXPECT_EQ(req.bodyInMemory(), "payload");
  req = std::move(req).directCompressionMode(DirectCompressionMode::On).target("/q");
  EXPECT_EQ(req.target(), "/q");
  EXPECT_EQ(req.directCompressionMode(), DirectCompressionMode::On);
  req = std::move(req).body(std::string_view{}).contentEncoding("custom-codec");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentEncoding), "custom-codec");
  req = std::move(req).headerAppendValue(http::ContentEncoding, "another-codec");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentEncoding), "custom-codec, another-codec");
  req = std::move(req).headerRemoveValue(http::ContentEncoding, "custom-codec");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentEncoding), "another-codec");
  req = std::move(req).headerRemoveLine(http::ContentEncoding);
  EXPECT_FALSE(req.hasHeader(http::ContentEncoding));
}

TEST_F(HttpRequestTest, BodyWithContentType) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.body("data", "application/json");
  EXPECT_EQ(req.bodyInMemory(), "data");
}

TEST_F(HttpRequestTest, BodyFromBytesSpan) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  const std::byte abcBytes[]{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
  req.body(std::span<const std::byte>(abcBytes));
  EXPECT_EQ(req.bodyInMemory(), "abc");

  const std::byte defBytes[]{std::byte{'d'}, std::byte{'e'}, std::byte{'f'}};

  req = std::move(req).body(std::span<const std::byte>(defBytes), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "def");
}

TEST_F(HttpRequestTest, BodyFromConstCharStar) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.body("hello", "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "hello");

  req = std::move(req).body("world", "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "world");

  // nullptr removes the body (no-op if the body is already empty).
  req = std::move(req).body(nullptr, "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "");
}

TEST_F(HttpRequestTest, BodyFromStdString) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.body(std::string("hello"), "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "hello");

  req = makeRequest(http::Method::POST, "http://h/p").body(std::string("world"), "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "world");
}

TEST_F(HttpRequestTest, BodyFromVectorChar) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  std::vector<char> vec{'a', 'b', 'c'};
  req.body(std::move(vec), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "abc");

  std::vector<char> vec2{'x', 'y', 'z'};
  req = makeRequest(http::Method::POST, "http://h/p").body(std::move(vec2), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "xyz");
}

TEST_F(HttpRequestTest, BodyFromVectorByte) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  std::vector<std::byte> vec{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
  req.body(std::move(vec), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "abc");

  std::vector<std::byte> vec2{std::byte{'x'}, std::byte{'y'}, std::byte{'z'}};
  req = makeRequest(http::Method::POST, "http://h/p").body(std::move(vec2), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "xyz");
}

TEST_F(HttpRequestTest, BodyFromUniquePtrChar) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  auto body = std::make_unique<char[]>(4);
  std::memcpy(body.get(), "abcd", 4);
  req.body(std::move(body), 4, "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "abcd");

  auto body2 = std::make_unique<char[]>(3);
  std::memcpy(body2.get(), "xyz", 3);
  req = std::move(req).body(std::move(body2), 3, "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "xyz");
}

TEST_F(HttpRequestTest, BodyFromUniquePtrByte) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  auto body = std::make_unique<std::byte[]>(4);
  std::memcpy(body.get(), "abcd", 4);
  req.body(std::move(body), 4, "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "abcd");

  auto body2 = std::make_unique<std::byte[]>(3);
  std::memcpy(body2.get(), "xyz", 3);
  req = std::move(req).body(std::move(body2), 3, "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "xyz");
}

TEST_F(HttpRequestTest, BodyStaticFromStringView) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.bodyStatic("static-data", "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "static-data");

  req = std::move(req).bodyStatic("more-static-data", "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "more-static-data");
}

TEST_F(HttpRequestTest, BodyStaticFromSpanBytes) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  static const std::byte abcBytes[]{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
  req.bodyStatic(std::span<const std::byte>(abcBytes), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "abc");

  static const std::byte defBytes[]{std::byte{'d'}, std::byte{'e'}, std::byte{'f'}};
  req = std::move(req).bodyStatic(std::span<const std::byte>(defBytes), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "def");
}

TEST_F(HttpRequestTest, BodyAppendFromStringView) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.bodyAppend(std::string_view("data1"), "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "data1");

  req = std::move(req).bodyAppend(std::string_view("data2"), "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "data1data2");
}

TEST_F(HttpRequestTest, BodyAppendFromSpanBytes) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  static const std::byte abcBytes[]{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
  req.bodyAppend(std::span<const std::byte>(abcBytes), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "abc");

  static const std::byte defBytes[]{std::byte{'d'}, std::byte{'e'}, std::byte{'f'}};
  req = std::move(req).bodyAppend(std::span<const std::byte>(defBytes), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "abcdef");
}

TEST_F(HttpRequestTest, BodyAppendFromConstCharStar) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.bodyAppend("data1", "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "data1");

  req = std::move(req).bodyAppend("data2", "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "data1data2");

  // nullptr is treated as an empty chunk to append (no-op).
  req = std::move(req).bodyAppend(nullptr, "text/plain");
  EXPECT_EQ(req.bodyInMemory(), "data1data2");
}

TEST_F(HttpRequestTest, BodyInlineAppendToCapturedBody) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.body(std::string("captured"), "text/plain");
  req.bodyInlineAppend(16U, [](char* out) {
    std::ranges::copy(std::string_view("-abc"), out);
    return std::size_t{4};
  });
  EXPECT_TRUE(req.hasBodyCaptured());
  EXPECT_EQ(req.bodyInMemory(), "captured-abc");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), "12");

  req = std::move(req).bodyInlineAppend(
      2U,
      [](std::byte* out) {
        std::ranges::fill_n(out, 2, std::byte{'d'});
        return std::size_t{2};
      },
      "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "captured-abcdd");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), "14");
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), "application/octet-stream");
}

TEST_F(HttpRequestTest, FileLValue) {
  static constexpr std::string_view kPayload = "small";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.file(std::move(file), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "");

  const auto* pFile = req.file();
  ASSERT_NE(pFile, nullptr);
  EXPECT_EQ(pFile->size(), kPayload.size());
}

TEST_F(HttpRequestTest, FileRValue) {
  static constexpr std::string_view kPayload = "small";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  auto req = makeRequest(http::Method::POST, "http://h/p").file(std::move(file), "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "");

  const auto* pFile = req.file();
  ASSERT_NE(pFile, nullptr);
  EXPECT_EQ(pFile->size(), kPayload.size());
}

TEST_F(HttpRequestTest, FileWithOffsetLValue) {
  static constexpr std::string_view kPayload = "small";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.file(std::move(file), 2, 2, "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "");

  const auto* pFile = req.file();
  ASSERT_NE(pFile, nullptr);
  std::byte buf[2];
  EXPECT_EQ(pFile->readAt(buf, 2), 2U);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buf), 2), "al");
}

TEST_F(HttpRequestTest, FileWithOffsetRValue) {
  static constexpr std::string_view kPayload = "small";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);

  auto req = makeRequest(http::Method::POST, "http://h/p").file(std::move(file), 2, 2, "application/octet-stream");
  EXPECT_EQ(req.bodyInMemory(), "");

  const auto* pFile = req.file();
  ASSERT_NE(pFile, nullptr);
  std::byte buf[2];
  EXPECT_EQ(pFile->readAt(buf, 2), 2U);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buf), 2), "al");
}

TEST_F(HttpRequestTest, TrailerAddLine) {
  auto req = makeRequest(http::Method::POST, "http://h/p").body("payload");
  req.trailerAddLine("x-trailer-1", "v1").trailerAddLine("x-trailer-2", "v2");
  EXPECT_EQ(req.trailerValueOrEmpty("x-trailer-1"), "v1");
  EXPECT_EQ(req.trailerValueOrEmpty("x-trailer-2"), "v2");

  req = makeRequest(http::Method::POST, "http://h/p").body("payload").trailerAddLine("x-trailer-3", "v3");
  EXPECT_EQ(req.trailerValueOrEmpty("x-trailer-3"), "v3");
}

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)

TEST_F(HttpRequestTest, AutomaticDirectCompressionHonorsThresholdAndMode) {
  const Encoding encoding = test::SupportedEncodings().front();
  config.requestCompression.codec.minBytes = 2048;

  auto smallReq = makeRequest(http::Method::POST, "http://h/small").body(std::string(1024, 'S'));
  EXPECT_FALSE(IsAutomaticDirectCompression(smallReq));
  EXPECT_EQ(smallReq.bodyInMemory(), std::string(1024, 'S'));
  EXPECT_FALSE(smallReq.hasHeader(http::ContentEncoding));

  const std::string largePayload(4096, 'L');
  auto disabled = makeRequest(http::Method::POST, "http://h/disabled");
  disabled.directCompressionMode(DirectCompressionMode::Off).body(largePayload);
  EXPECT_FALSE(IsAutomaticDirectCompression(disabled));
  EXPECT_EQ(disabled.bodyInMemory(), largePayload);
  EXPECT_FALSE(disabled.hasHeader(http::ContentEncoding));

  const std::string forcedPayload(256, 'F');
  auto forced = makeRequest(http::Method::POST, "http://h/forced");
  forced.directCompressionMode(DirectCompressionMode::On).body(forcedPayload);
  EXPECT_TRUE(IsAutomaticDirectCompression(forced));
  EXPECT_EQ(forced.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(encoding));

  const RawChars decoded = test::Decompress(encoding, forced.bodyInMemory());
  EXPECT_EQ(std::string_view(decoded.data(), decoded.size()), forcedPayload);
  EXPECT_EQ(forced.headerValueOrEmpty(http::ContentLength), std::to_string(forced.bodyInMemory().size()));
}

// The requests of a client share its encoders: the body of a request is compressed whole by the call setting it, so
// that the requests built at the same time, in any order, keep their own body.
TEST_F(HttpRequestTest, RequestsBuiltAtTheSameTimeKeepTheirCompressedBody) {
  config.requestCompression.codec.minBytes = 1;
  for (const Encoding encoding : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(encoding));
    CompressionState state = CreateResponseCompressionState(&config.requestCompression.codec);
    const auto expectBody = [encoding](const HttpRequest& req, std::string_view expected) {
      EXPECT_TRUE(IsAutomaticDirectCompression(req));
      EXPECT_EQ(req.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(encoding));
      EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), std::to_string(req.bodyInMemory().size()));
      EXPECT_EQ(std::string_view(test::Decompress(encoding, req.bodyInMemory())), expected);
    };
    const std::string payloadA(8192, 'A');
    const std::string payloadB(5000, 'B');
    const std::string payloadC(100, 'C');

    auto reqA = makeCompressedRequest(http::Method::POST, "http://h/a", state, encoding).body(payloadA);
    auto reqB = makeCompressedRequest(http::Method::POST, "http://h/b", state, encoding).body(payloadB);
    const HttpRequest copyA = reqA;
    expectBody(reqA, payloadA);
    expectBody(reqB, payloadB);

    reqA.body(payloadC);
    reqB.headerAddLine("x-after", "body");
    expectBody(copyA, payloadA);
    expectBody(reqA, payloadC);
    expectBody(reqB, payloadB);
  }
}

// More can be appended to a body already compressed: it is decoded, whatever its expansion ratio (more than 1000 here,
// the default limit of the responses), to be compressed whole with the rest when the request is sent.
TEST_F(HttpRequestTest, AppendingToACompressedBodyRestoresIt) {
  config.requestCompression.codec.minBytes = 1;
  const std::string payload(8UL << 20U, 'A');
  static constexpr std::string_view kMore = "the rest";
  for (const Encoding encoding : test::SupportedEncodings()) {
    CompressionState state = CreateResponseCompressionState(&config.requestCompression.codec);
    for (const bool inlineAppend : {false, true}) {
      SCOPED_TRACE(std::string(GetEncodingStr(encoding)) + (inlineAppend ? " inline" : ""));
      auto req = makeCompressedRequest(http::Method::POST, "http://h/append", state, encoding);
      req.headerAddLine("x-before", "1").body(payload, "text/x-custom");
      ASSERT_TRUE(IsAutomaticDirectCompression(req));

      const auto append = [&req, inlineAppend] {
        if (inlineAppend) {
          req.bodyInlineAppend(kMore.size(), [](char* out) {
            std::ranges::copy(kMore, out);
            return kMore.size();
          });
        } else {
          req.bodyAppend(kMore);
        }
      };
      append();
      append();
      EXPECT_FALSE(IsAutomaticDirectCompression(req));
      EXPECT_FALSE(req.hasHeader(http::ContentEncoding));
      EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), "text/x-custom");
      EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), std::to_string(payload.size() + (2 * kMore.size())));
      EXPECT_EQ(req.headerValueOrEmpty("x-before"), "1");
      EXPECT_TRUE(req.bodyInMemory() == payload + std::string(kMore) + std::string(kMore));
      EXPECT_EQ(req.directCompressionMode(), DirectCompressionMode::Auto);

      req.body(payload);  // replaced: compressed again
      EXPECT_TRUE(IsAutomaticDirectCompression(req));
      EXPECT_TRUE(std::string_view(test::Decompress(encoding, req.bodyInMemory())) == payload);
    }
  }
}

TEST_F(HttpRequestTest, AppendingToACompressedBodyKeepsOrReplacesContentType) {
  config.requestCompression.codec.minBytes = 1;
  const std::string payload(4096, 'A');
  const std::string longType = "application/vnd.aeronet." + std::string(300, 'x') + "+json; charset=utf-8";
  for (const Encoding encoding : test::SupportedEncodings()) {
    CompressionState state = CreateResponseCompressionState(&config.requestCompression.codec);
    for (const std::string& type :
         {std::string("text/plain"), std::string("application/json; charset=utf-8"), longType}) {
      for (const std::string_view given : {std::string_view{}, std::string_view("\t text/other \t")}) {
        for (const bool inlineAppend : {false, true}) {
          auto req = makeCompressedRequest(http::Method::POST, "http://h/append", state, encoding);
          req.headerAddLine("x-before", "1").body(payload, type);
          ASSERT_TRUE(IsAutomaticDirectCompression(req));
          if (inlineAppend) {
            req.bodyInlineAppend(
                1,
                [](char* out) {
                  *out = 'B';
                  return std::size_t{1};
                },
                given);
          } else {
            req.bodyAppend("B", given);
          }
          EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), given.empty() ? std::string_view(type) : "text/other");
          EXPECT_FALSE(req.hasHeader(http::ContentEncoding));
          EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), "4097");
          EXPECT_TRUE(req.bodyInMemory() == payload + "B");
          EXPECT_EQ(req.headerValueOrEmpty("x-before"), "1");
        }
      }
    }
  }
}

TEST_F(HttpRequestTest, FailedAppendKeepsDirectCompressionMode) {
  config.requestCompression.codec.minBytes = 1;
  auto req = makeRequest(http::Method::POST, "http://h/append");
  ASSERT_EQ(req.directCompressionMode(), DirectCompressionMode::Auto);
  EXPECT_THROW(req.bodyAppend("abc", "text/\r\nplain"), std::invalid_argument);
  EXPECT_EQ(req.directCompressionMode(), DirectCompressionMode::Auto);
}

// A body started by an append is not compressed yet, as more may follow: it is when the request is sent.
TEST_F(HttpRequestTest, AppendedBodyIsNotCompressedAsItIsSet) {
  config.requestCompression.codec.minBytes = 1;
  const std::string piece(4096, 'A');
  auto req = makeRequest(http::Method::POST, "http://h/append").bodyAppend(piece);
  req.bodyAppend(piece, "text/x-custom");
  EXPECT_FALSE(IsAutomaticDirectCompression(req));
  EXPECT_FALSE(req.hasHeader(http::ContentEncoding));
  EXPECT_EQ(req.bodyInMemory(), piece + piece);
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentType), "text/x-custom");
  EXPECT_EQ(req.directCompressionMode(), DirectCompressionMode::Auto);
}

// brotli and zstd write their output in bursts, larger than the room the body gives them: a directly compressed body of
// a few MiB of incompressible data is compressed whole.
TEST_F(HttpRequestTest, LargeIncompressibleDirectlyCompressedBody) {
  config.requestCompression.codec.minBytes = 1;
  const RawChars payload = test::MakeRandomPayload(2UL << 20U);
  for (const Encoding encoding : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(encoding));
    CompressionState state = CreateResponseCompressionState(&config.requestCompression.codec);
    auto req = makeCompressedRequest(http::Method::POST, "http://h/large", state, encoding);
    req.body(std::string_view(payload));
    ASSERT_TRUE(IsAutomaticDirectCompression(req));
    EXPECT_TRUE(std::string_view(test::Decompress(encoding, req.bodyInMemory())) == std::string_view(payload));
    EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), std::to_string(req.bodyInMemory().size()));
  }
}

TEST_F(HttpRequestTest, TrailersKeepTheCompressedBody) {
  const Encoding encoding = test::SupportedEncodings().front();
  config.requestCompression.codec.minBytes = 1;
  const std::string largePayload(1024UL * 1024, 'x');
  auto req = makeRequest(http::Method::POST, "http://h/p").body(largePayload);
  ASSERT_TRUE(IsAutomaticDirectCompression(req));
  const std::string compressedBody(req.bodyInMemory());

  req.trailerAddLine("x-trailer-1", "v1").trailerAddLine("x-trailer-2", "v2");
  EXPECT_EQ(req.bodyInMemory(), compressedBody);
  EXPECT_LT(compressedBody.size(), largePayload.size());
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(encoding));
  EXPECT_EQ(req.headerValueOrEmpty(http::ContentLength), std::to_string(compressedBody.size()));
  const RawChars decoded = test::Decompress(encoding, compressedBody);
  EXPECT_EQ(std::string_view(decoded), largePayload);

  EXPECT_EQ(req.trailerValueOrEmpty("x-trailer-1"), "v1");
  EXPECT_EQ(req.trailerValueOrEmpty("x-trailer-2"), "v2");
}

#endif

TEST_F(HttpRequestTest, ChunkedRequestSerializationIncludesAdvertisedTrailers) {
  auto req = makeRequest(http::Method::POST, "http://h/p").body("payload");
  req.trailerAddLine("x-first", "one").trailerAddLine("x-second", "two");

  const HttpRequest wireReq = FinalizeTrailersForHttp11(req);
  const std::string_view wire = CompleteRequestForHttp11(wireReq);

  // HTTP/1.1 framing must not mutate the reusable request: a retry or redirect can select HTTP/2.
  EXPECT_EQ(req.bodyInMemory(), "payload");
  EXPECT_EQ(req.trailerValueOrEmpty("x-first"), "one");
  EXPECT_FALSE(req.headerValue(http::TransferEncoding).has_value());

  EXPECT_TRUE(wire.starts_with("POST /p HTTP/1.1\r\n"));
  EXPECT_TRUE(wire.contains(std::string(http::TransferEncoding) + std::string(http::HeaderSep) +
                            std::string(http::chunked) + std::string(http::CRLF)));
  EXPECT_FALSE(wire.contains(std::string(http::ContentLength) + std::string(http::HeaderSep)));
  EXPECT_TRUE(wire.contains(std::string(http::Trailer) + std::string(http::HeaderSep) + "x-first, x-second\r\n"));
  EXPECT_TRUE(wire.ends_with("7\r\npayload\r\n0\r\nx-first: one\r\nx-second: two\r\n\r\n"));
}

TEST_F(HttpRequestTest, ChunkedRequestSerializationKeepsLargeCapturedSourceProtocolNeutral) {
  const std::string payload(1UL << 20U, 'x');
  auto req = makeRequest(http::Method::POST, "http://h/p").body(std::string(payload));
  req.trailerAddLine("x-checksum", "abc123");

  const HttpRequest wireReq = FinalizeTrailersForHttp11(req, 0);
  const std::string_view wireHead = CompleteRequestForHttp11(wireReq);

  EXPECT_TRUE(wireHead.contains(std::string(http::TransferEncoding) + std::string(http::HeaderSep) +
                                std::string(http::chunked) + std::string(http::CRLF)));
  EXPECT_TRUE(CapturedPayloadForHttp11(wireReq).ends_with("\r\n0\r\nx-checksum: abc123\r\n\r\n"));

  EXPECT_EQ(req.bodyInMemory(), payload);
  EXPECT_EQ(req.trailerValueOrEmpty("x-checksum"), "abc123");
  EXPECT_FALSE(req.headerValue(http::TransferEncoding).has_value());
}

TEST_F(HttpRequestTest, EmptyBodyRequestShouldNotHaveZeroContentLengthHeader) {
  auto req = makeRequest(http::Method::POST, "http://h/p");
  req.headerAddLine("x-custom", "value");
  const HttpRequest wireReq = FinalizeTrailersForHttp11(req);
  const std::string_view wire = CompleteRequestForHttp11(wireReq);

  EXPECT_FALSE(wire.contains(std::string(http::ContentLength) + std::string(http::HeaderSep)));
}

TEST_F(HttpRequestTest, ChunkedRequestSerializationCanOmitTrailerHeader) {
  auto req = makeRequestWithoutTrailerHeader(http::Method::POST, "http://h/p").body("payload");
  req.trailerAddLine("x-only", "value");
  const HttpRequest wireReq = FinalizeTrailersForHttp11(req);
  const std::string_view wire = CompleteRequestForHttp11(wireReq);

  EXPECT_TRUE(wire.contains(std::string(http::TransferEncoding) + std::string(http::HeaderSep) +
                            std::string(http::chunked) + std::string(http::CRLF)));
  EXPECT_FALSE(wire.contains(std::string(http::Trailer) + std::string(http::HeaderSep)));
  EXPECT_TRUE(wire.ends_with("7\r\npayload\r\n0\r\nx-only: value\r\n\r\n"));
}

TEST_F(HttpRequestTest, VeryLongUrlIsNotTruncated) {
  // The URL lives in HttpMessage's reason slot, whose public setter truncates reason phrases longer
  // than 1024 bytes. A request target (e.g. a large query string) must be stored intact.
  std::string_view host = "http://example.com";
  std::string longUrl(host);
  longUrl += "/v1/orderbook?markets=";

  while (longUrl.size() <= 8000) {
    longUrl.append("KRW-BTC,");
  }
  std::string_view longUrlSv = longUrl;
  std::string_view expectedTarget = longUrlSv.substr(host.size());  // "/v1/orderbook?markets=..."

  auto req = makeRequest(http::Method::GET, longUrl);
  EXPECT_EQ(req.host(), "example.com");
  EXPECT_EQ(req.target(), expectedTarget);

  auto req2 = makeRequest(http::Method::GET, longUrl);
  EXPECT_EQ(req2.host(), "example.com");
  EXPECT_EQ(req2.target(), expectedTarget);
}

TEST_F(HttpRequestTest, RvalueOverloadsCompose) {
  // Exercise every rvalue-qualified overload in a single chained temporary.
  auto req = makeRequest(http::Method::PATCH, "http://h/r");
  req = std::move(req).method(http::Method::PATCH).header("x-h", "v").headerAddLine("x-add", "w").body("rbody");

  EXPECT_EQ(req.method(), http::Method::PATCH);
  EXPECT_EQ(req.host(), "h");
  EXPECT_EQ(req.target(), "/r");
  EXPECT_EQ(req.bodyInMemory(), "rbody");

  req = std::move(req).method(http::Method::POST).body("json", "application/json");
  EXPECT_EQ(req.bodyInMemory(), "json");
}

TEST_F(HttpRequestTest, PortValue) {
  auto req = makeRequest(http::Method::GET, "http://example.com:8080/x");
  EXPECT_EQ(req.port(), 8080);

  req = makeRequest(http::Method::GET, "https://example.com/x");
  EXPECT_EQ(req.port(), 443);

  req = makeRequest(http::Method::GET, "http://example.com:45678/x");
  EXPECT_EQ(req.port(), 45678);

  req = makeRequest(http::Method::GET, "http://example.com:3/x");
  EXPECT_EQ(req.port(), 3);
}

TEST_F(HttpRequestTest, OriginKey) {
  auto req = makeRequest(http::Method::GET, "http://example.com:8080/x");

  EXPECT_EQ(req.host(), "example.com");

  EXPECT_EQ(req.headerValueOrEmpty(http::Host), "example.com:8080");
  EXPECT_EQ(req.originKey(), "http://example.com:8080");
  EXPECT_EQ(req.headerValueOrEmpty(http::Host), "example.com:8080");
}

TEST_F(HttpRequestTest, ResolveRedirectAbsoluteUrlNonTls) {
  for (bool withProxy : {false, true}) {
    if (withProxy) {
      config.withProxy("http://proxy.example.com:8080");
    }

    auto req = makeRequest(http::Method::GET, "http://example.com/x");
    auto res = HttpRequestTest::ResolveRedirect(req, "http://other.com/y");

    EXPECT_TRUE(res);

    EXPECT_EQ(req.scheme(), "http");
    EXPECT_EQ(req.host(), "other.com");
    EXPECT_EQ(req.port(), 80);
    EXPECT_EQ(req.target(), withProxy ? "http://other.com:80/y" : "/y");
  }
}

// The whole head after an absolute redirect is the one of a request built for the new URL, through a cleartext proxy
// too (absolute-form target), whether the new URL is shorter or longer than the old one, with or without a body.
TEST_F(HttpRequestTest, ResolveRedirectAbsoluteUrlRewritesTheWholeHead) {
  struct Redirect {
    std::string_view from;
    std::string_view location;
  };
  static constexpr Redirect kRedirects[]{
      {"http://example.com/x", "http://other.com/y"},
      {"http://example.com/x", "http://a-much-longer-host-name.example.org:8080/a/much/longer/path?with=query"},
      {"http://a-much-longer-host-name.example.org:8080/a/much/longer/path?with=query", "http://b.io/z"},
      {"http://example.com/x", "//other.com/y?q=1"},
      {"http://example.com/x", "https://secure.example.com/y"},
      {"https://example.com/x", "https://other.example.com:8443/longer/path"},
  };
  for (bool withProxy : {false, true}) {
    if (withProxy) {
      config.withProxy("http://proxy.example.com:8080");
    }
    for (bool withBody : {false, true}) {
      for (const Redirect& redirect : kRedirects) {
        auto req = withBody ? makeRequest(http::Method::POST, redirect.from, globalHeaders.fullStringWithLastSep(),
                                          "payload", "text/plain")
                            : makeRequest(http::Method::GET, redirect.from);
        ASSERT_TRUE(HttpRequestTest::ResolveRedirect(req, redirect.location)) << redirect.location;
        const std::string newUrl = redirect.location.starts_with("//") ? "http:" + std::string(redirect.location)
                                                                       : std::string(redirect.location);
        const auto expected = withBody ? makeRequest(http::Method::POST, newUrl, globalHeaders.fullStringWithLastSep(),
                                                     "payload", "text/plain")
                                       : makeRequest(http::Method::GET, newUrl);
        ExpectSameRequest(req, expected);
        EXPECT_EQ(req.headerValueOrEmpty("user-agent"), "aeronet");
      }
    }
  }
}

TEST_F(HttpRequestTest, ResolveRedirectAbsoluteUrlTls) {
  for (bool withProxy : {false, true}) {
    if (withProxy) {
      config.withProxy("http://proxy.example.com:8080");
    }

    auto req = makeRequest(http::Method::GET, "https://example.com/x");
    auto res = HttpRequestTest::ResolveRedirect(req, "https://other.com/y");

    EXPECT_TRUE(res);

    EXPECT_EQ(req.scheme(), "https");
    EXPECT_EQ(req.host(), "other.com");
    EXPECT_EQ(req.port(), 443);
    EXPECT_EQ(req.target(), "/y");
  }
}

TEST_F(HttpRequestTest, ResolveRedirectReportsOriginChanges) {
  using enum RedirectOutcome;
  {
    auto req = makeRequest(http::Method::GET, "https://example.com/x");
    EXPECT_EQ(ResolveRedirectOutcome(req, "/y"), SameOrigin);
    EXPECT_EQ(ResolveRedirectOutcome(req, "y?q=1"), SameOrigin);
    EXPECT_EQ(ResolveRedirectOutcome(req, "https://example.com/z"), SameOrigin);
    EXPECT_EQ(ResolveRedirectOutcome(req, "https://EXAMPLE.com:443/z"), SameOrigin);
    EXPECT_EQ(ResolveRedirectOutcome(req, "//example.com/z"), SameOrigin);
    EXPECT_EQ(ResolveRedirectOutcome(req, "https://example.com:8443/z"), SameSite);
    EXPECT_EQ(req.originKey(), "https://example.com:8443");
    EXPECT_EQ(ResolveRedirectOutcome(req, "https://EXAMPLE.com:8443/z"), SameOrigin);
    EXPECT_EQ(ResolveRedirectOutcome(req, "https://other.com/z"), CrossSite);
    EXPECT_EQ(ResolveRedirectOutcome(req, "//sub.other.com/z"), CrossSite);
    EXPECT_EQ(req.originKey(), "https://sub.other.com:443");
  }
  {
    // An upgrade to https changes the site too (schemeful same-site).
    auto req = makeRequest(http::Method::GET, "http://example.com/x");
    EXPECT_EQ(ResolveRedirectOutcome(req, "https://example.com/x"), CrossSite);
    EXPECT_EQ(req.originKey(), "https://example.com:443");
  }
}

TEST_F(HttpRequestTest, ResolveRedirectRefusesDowngradeToCleartext) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");
  const HttpRequest expected = req;
  EXPECT_EQ(ResolveRedirectOutcome(req, "http://example.com/x"), RedirectOutcome::Downgrade);
  EXPECT_EQ(ResolveRedirectOutcome(req, "http://other.com/y"), RedirectOutcome::Downgrade);
  ExpectSameRequest(req, expected);
}

TEST_F(HttpRequestTest, ResolveRedirectNetworkRelativeNonTls) {
  auto req = makeRequest(http::Method::GET, "http://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "//other.com/y");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "http");
  EXPECT_EQ(req.host(), "other.com");
  EXPECT_EQ(req.port(), 80);
  EXPECT_EQ(req.target(), "/y");
}

TEST_F(HttpRequestTest, ResolveRedirectNetworkRelativeInvalid) {
  auto req = makeRequest(http::Method::GET, "http://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "//");

  EXPECT_FALSE(res);
}

// A Location may hold spaces, tabs and bytes above 0x7F, but not in its host: through a cleartext proxy, the host would
// split the request line.
TEST_F(HttpRequestTest, ResolveRedirectRejectsInvalidHosts) {
  for (bool withProxy : {false, true}) {
    if (withProxy) {
      config.withProxy("http://proxy.example.com:8080");
    }
    SCOPED_TRACE(withProxy);
    auto req = makeRequest(http::Method::GET, "http://example.com/x");
    const HttpRequest before = req;
    for (std::string_view location : {"http://a b/x", "//a b/x", "http://a\tb/", "https://h\xC3\xA9/", "//a\"b/"}) {
      SCOPED_TRACE(location);
      EXPECT_EQ(ResolveRedirectOutcome(req, location), RedirectOutcome::Invalid);
      ExpectSameRequest(req, before);
    }
  }
}

TEST_F(HttpRequestTest, ResolveRedirectNetworkRelativeTls) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "//other.com/y");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "https");
  EXPECT_EQ(req.host(), "other.com");
  EXPECT_EQ(req.port(), 443);
  EXPECT_EQ(req.target(), "/y");
}

TEST_F(HttpRequestTest, ResolveRedirectAbsolutePathNonTls) {
  auto req = makeRequest(http::Method::GET, "http://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "/y");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "http");
  EXPECT_EQ(req.host(), "example.com");
  EXPECT_EQ(req.port(), 80);
  EXPECT_EQ(req.target(), "/y");
}

TEST_F(HttpRequestTest, ResolveRedirectAbsolutePathTls) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "/y");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "https");
  EXPECT_EQ(req.host(), "example.com");
  EXPECT_EQ(req.port(), 443);
  EXPECT_EQ(req.target(), "/y");
}

TEST_F(HttpRequestTest, ResolveRedirectUnfinishedAuthorityBrackets) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");

  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "https://[::1/y"));
}

TEST_F(HttpRequestTest, ResolveRedirectInvalidAuthorityBrackets) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");

  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "https://[]g/y"));
  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "https://[]/y"));
  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "https://[::1]:8080]/y"));
}

TEST_F(HttpRequestTest, ResolveRedirectInvalidEmptyScheme) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");

  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "://other.com/y"));
}

TEST_F(HttpRequestTest, ResolveRedirectInvalidPort) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");

  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "https://other.com:99999/y"));
  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "https://other.com:23 /y"));
  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "https://other.com: 23/y"));
  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "https://other.com:0/y"));
}

TEST_F(HttpRequestTest, ResolveRedirectInvalidAuthorityUserInfo) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");

  EXPECT_FALSE(HttpRequestTest::ResolveRedirect(req, "https://user:pass@other.com/y"));
}

TEST_F(HttpRequestTest, ResolveRedirectFragmentAbsoluteShouldBeStripped) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "https://other.com/y#fragment");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "https");
  EXPECT_EQ(req.host(), "other.com");
  EXPECT_EQ(req.port(), 443);
  EXPECT_EQ(req.target(), "/y");
}

TEST_F(HttpRequestTest, ResolveRedirectFragmentShouldBeStripped) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "/y#fragment");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "https");
  EXPECT_EQ(req.host(), "example.com");
  EXPECT_EQ(req.port(), 443);
  EXPECT_EQ(req.target(), "/y");
}

TEST_F(HttpRequestTest, ResolveRedirectRelativePathNonTls) {
  auto req = makeRequest(http::Method::GET, "http://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "y");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "http");
  EXPECT_EQ(req.host(), "example.com");
  EXPECT_EQ(req.port(), 80);
  EXPECT_EQ(req.target(), "/y");
}

TEST_F(HttpRequestTest, ResolveRedirectRelativePathNonTlsError) {
  auto req = makeRequest(http::Method::GET, "http://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "y\r\n");

  EXPECT_FALSE(res);
}

TEST_F(HttpRequestTest, ResolveRedirectRelativePathTls) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "y");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "https");
  EXPECT_EQ(req.host(), "example.com");
  EXPECT_EQ(req.port(), 443);
  EXPECT_EQ(req.target(), "/y");
}

TEST_F(HttpRequestTest, ResolveRedirectRelativePathReplacesExistingQuery) {
  auto req = makeRequest(http::Method::GET, "https://example.com/dir/old?q=1");
  auto res = HttpRequestTest::ResolveRedirect(req, "next");

  EXPECT_TRUE(res);
  EXPECT_EQ(req.target(), "/dir/next");
}

// The asterisk-form has no path: a relative reference is resolved against "/" (RFC 3986 section 5.2.3), also in
// absolute-form through a cleartext proxy.
TEST_F(HttpRequestTest, ResolveRedirectRelativePathFromAsteriskTarget) {
  for (bool withProxy : {false, true}) {
    if (withProxy) {
      config.withProxy("http://proxy.example.com:8080");
    }
    SCOPED_TRACE(withProxy);
    const std::string_view prefix = withProxy ? "http://example.com:80" : "";
    for (std::string_view location : {"next", "?q=1", "/abs"}) {
      auto req = makeRequest(http::Method::OPTIONS, "http://example.com/").target("*");
      EXPECT_EQ(req.target(), withProxy ? prefix : "*");
      EXPECT_TRUE(ResolveRedirect(req, location));
      EXPECT_EQ(req.target(), std::string(prefix) + (location.starts_with('/') ? "" : "/") + std::string(location));
    }
  }
}

// A reference to the same document, such as a fragment, leaves the target as it is (RFC 3986 section 5.2.2).
TEST_F(HttpRequestTest, ResolveRedirectToFragmentKeepsTheTarget) {
  auto req = makeRequest(http::Method::GET, "http://example.com/dir/page?q=1");
  const HttpRequest before = req;
  EXPECT_EQ(ResolveRedirectOutcome(req, "#section"), RedirectOutcome::SameOrigin);
  ExpectSameRequest(req, before);
}

TEST_F(HttpRequestTest, ResolveRedirectRelativeWithQuestionMarkEmptyPath) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "?q=1");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "https");
  EXPECT_EQ(req.host(), "example.com");
  EXPECT_EQ(req.port(), 443);
  EXPECT_EQ(req.target(), "/x?q=1");
}

TEST_F(HttpRequestTest, ResolveRedirectRelativeWithQuestionMarkNonEmptyPath) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x");
  auto res = HttpRequestTest::ResolveRedirect(req, "y?q=1");

  EXPECT_TRUE(res);

  EXPECT_EQ(req.scheme(), "https");
  EXPECT_EQ(req.host(), "example.com");
  EXPECT_EQ(req.port(), 443);
  EXPECT_EQ(req.target(), "/y?q=1");
}

// A "://" after the first '/', '?' or '#' does not make a reference absolute.
TEST_F(HttpRequestTest, ResolveRedirectRelativeHoldingASchemeSeparator) {
  struct Redirect {
    std::string_view location;
    std::string_view target;
  };
  static constexpr Redirect kRedirects[]{
      {"/login?next=https://other.com/y", "/login?next=https://other.com/y"},
      {"?next=http://other.com", "/dir/page?next=http://other.com"},
      {"next/http://other.com", "/dir/next/http://other.com"},
      {"#https://other.com", "/dir/page?q=1"},
  };
  for (bool withProxy : {false, true}) {
    if (withProxy) {
      config.withProxy("http://proxy.example.com:8080");
    }
    for (const Redirect& redirect : kRedirects) {
      SCOPED_TRACE(redirect.location);
      auto req = makeRequest(http::Method::GET, "http://example.com/dir/page?q=1");
      EXPECT_EQ(ResolveRedirectOutcome(req, redirect.location), RedirectOutcome::SameOrigin);
      EXPECT_EQ(req.originKey(), "http://example.com:80");
      EXPECT_EQ(req.target(), (withProxy ? "http://example.com:80" : "") + std::string(redirect.target));
    }
  }
}

// A ':' before the first '/', '?' or '#' ends a scheme, not followed by "//" or other than http(s) here.
TEST_F(HttpRequestTest, ResolveRedirectRejectsOtherSchemes) {
  auto req = makeRequest(http::Method::GET, "http://example.com/dir/page");
  const HttpRequest before = req;
  for (std::string_view location : {"ftp://other.com/y", "mailto:a@other.com", "http:/y", "https:y", "a:b/c?d=e://f"}) {
    SCOPED_TRACE(location);
    EXPECT_EQ(ResolveRedirectOutcome(req, location), RedirectOutcome::Invalid);
    ExpectSameRequest(req, before);
  }
}

// A query reference replaces the query of the target (RFC 3986 §5.2.2).
TEST_F(HttpRequestTest, ResolveRedirectQueryReplacesTheQuery) {
  auto req = makeRequest(http::Method::GET, "https://example.com/x?old=1");
  EXPECT_TRUE(HttpRequestTest::ResolveRedirect(req, "?q=1"));
  EXPECT_EQ(req.target(), "/x?q=1");
  EXPECT_TRUE(HttpRequestTest::ResolveRedirect(req, "?"));
  EXPECT_EQ(req.target(), "/x?");
}

// Through a cleartext proxy, the target stays in absolute-form after a relative redirect.
TEST_F(HttpRequestTest, ResolveRedirectRelativeThroughAProxy) {
  config.withProxy("http://proxy.example.com:8080");
  auto req = makeRequest(http::Method::GET, "http://example.com/a/b?old=1");
  EXPECT_TRUE(HttpRequestTest::ResolveRedirect(req, "/y?q=1"));
  EXPECT_EQ(req.target(), "http://example.com:80/y?q=1");
  EXPECT_TRUE(HttpRequestTest::ResolveRedirect(req, "?r=2"));
  EXPECT_EQ(req.target(), "http://example.com:80/y?r=2");
  EXPECT_TRUE(HttpRequestTest::ResolveRedirect(req, "z"));
  EXPECT_EQ(req.target(), "http://example.com:80/z");
  // An https request goes through a tunnel: origin-form.
  auto tunneled = makeRequest(http::Method::GET, "https://example.com/a/b");
  EXPECT_TRUE(HttpRequestTest::ResolveRedirect(tunneled, "/y"));
  EXPECT_EQ(tunneled.target(), "/y");
}

// The examples of RFC 3986 §5.4 for an http base: the new path has no dot segments (§5.2.4), whatever the reference.
TEST_F(HttpRequestTest, ResolveRedirectRemovesDotSegments) {
  struct Redirect {
    std::string_view location;
    std::string_view target;
  };
  static constexpr Redirect kRedirects[]{
      {"g", "/b/c/g"},
      {"./g", "/b/c/g"},
      {"g/", "/b/c/g/"},
      {"/g", "/g"},
      {"?y", "/b/c/d;p?y"},
      {"g?y", "/b/c/g?y"},
      {"#s", "/b/c/d;p?q"},
      {"g#s", "/b/c/g"},
      {"g?y#s", "/b/c/g?y"},
      {";x", "/b/c/;x"},
      {"g;x", "/b/c/g;x"},
      {"g;x?y#s", "/b/c/g;x?y"},
      {"", "/b/c/d;p?q"},
      {".", "/b/c/"},
      {"./", "/b/c/"},
      {"..", "/b/"},
      {"../", "/b/"},
      {"../g", "/b/g"},
      {"../..", "/"},
      {"../../", "/"},
      {"../../g", "/g"},
      {"../../../g", "/g"},
      {"../../../../g", "/g"},
      {"/./g", "/g"},
      {"/../g", "/g"},
      {"g.", "/b/c/g."},
      {".g", "/b/c/.g"},
      {"g..", "/b/c/g.."},
      {"..g", "/b/c/..g"},
      {"./../g", "/b/g"},
      {"./g/.", "/b/c/g/"},
      {"g/./h", "/b/c/g/h"},
      {"g/../h", "/b/c/h"},
      {"g;x=1/./y", "/b/c/g;x=1/y"},
      {"g;x=1/../y", "/b/c/y"},
      {"g?y/./x", "/b/c/g?y/./x"},
      {"g?y/../x", "/b/c/g?y/../x"},
      {"g#s/./x", "/b/c/g"},
      {"g#s/../x", "/b/c/g"},
      // Empty segments, absolute URLs and network-path references.
      {"g//../h", "/b/c/g/h"},
      {"/.//x", "//x"},
      {"http://a/b/c/./../../g", "/g"},
      {"//a/x/../y?z/../w", "/y?z/../w"},
      {"http://a/..", "/"},
  };
  for (bool withProxy : {false, true}) {
    if (withProxy) {
      config.withProxy("http://proxy.example.com:8080");
    }
    for (const Redirect& redirect : kRedirects) {
      SCOPED_TRACE(redirect.location);
      auto req = makeRequest(http::Method::GET, "http://a/b/c/d;p?q");
      EXPECT_EQ(ResolveRedirectOutcome(req, redirect.location), RedirectOutcome::SameOrigin);
      EXPECT_EQ(req.target(), (withProxy ? "http://a:80" : "") + std::string(redirect.target));
    }
  }
}

// The removal of dot segments leaves the head of a request built for the new URL, its body inline or captured.
TEST_F(HttpRequestTest, ResolveRedirectRemovingDotSegmentsRewritesTheWholeHead) {
  struct Redirect {
    std::string_view location;
    std::string_view url;
  };
  static constexpr Redirect kRedirects[]{
      {"../../x/./y/..", "http://example.com/x/"},
      {"http://other.com/a/../b?c", "http://other.com/b?c"},
  };
  for (bool withProxy : {false, true}) {
    if (withProxy) {
      config.withProxy("http://proxy.example.com:8080");
    }
    for (const Redirect& redirect : kRedirects) {
      SCOPED_TRACE(redirect.location);
      auto inlined = makeRequest(http::Method::POST, "http://example.com/a/b/c?q",
                                 globalHeaders.fullStringWithLastSep(), "payload", "text/plain");
      auto captured = makeCapturedRequest(0, http::Method::POST, "http://example.com/a/b/c?q",
                                          HttpPayload(std::string("payload")), "text/plain");
      const auto expected =
          makeRequest(http::Method::POST, redirect.url, globalHeaders.fullStringWithLastSep(), "payload", "text/plain");
      ASSERT_TRUE(ResolveRedirect(inlined, redirect.location));
      ExpectSameRequest(inlined, expected);
      ASSERT_TRUE(ResolveRedirect(captured, redirect.location));
      EXPECT_TRUE(captured.hasBodyCaptured());
      EXPECT_EQ(CompleteRequestForHttp11(captured),
                CompleteRequestForHttp11(makeCapturedRequest(0, http::Method::POST, redirect.url,
                                                             HttpPayload(std::string("payload")), "text/plain")));
      EXPECT_EQ(captured.bodyInMemory(), "payload");
    }
  }
}

// The path of a URL without one is "/" (RFC 9112 §3.2.1): "http://h?q" is requested as "/?q".
TEST_F(HttpRequestTest, UrlWithoutPathHasTheRootPath) {
  for (bool withProxy : {false, true}) {
    if (withProxy) {
      config.withProxy("http://proxy.example.com:8080");
    }
    auto req = makeRequest(http::Method::GET, "http://example.com?q=1");
    EXPECT_EQ(req.target(), withProxy ? "http://example.com:80/?q=1" : "/?q=1");
    EXPECT_TRUE(HttpRequestTest::ResolveRedirect(req, "http://other.com?r=2"));
    EXPECT_EQ(req.target(), withProxy ? "http://other.com:80/?r=2" : "/?r=2");
    EXPECT_TRUE(HttpRequestTest::ResolveRedirect(req, "//third.com?s=3"));
    EXPECT_EQ(req.target(), withProxy ? "http://third.com:80/?s=3" : "/?s=3");
    EXPECT_TRUE(HttpRequest::IsValidUrl("http://example.com?q=1"));
  }
}

TEST_F(HttpRequestTest, ResolveRedirectRejectedRelativeLeavesRequestUnchanged) {
  // A rejected location is detected before the buffer is modified, whether the new target would be longer or shorter
  // than the old one, and whether an inline body follows the head.
  for (bool withBody : {false, true}) {
    SCOPED_TRACE(withBody);
    auto req = withBody ? makeRequest(http::Method::POST, "http://example.com/dir/old-target?q=1",
                                      globalHeaders.fullStringWithLastSep(), "some body", "text/plain")
                        : makeRequest(http::Method::GET, "http://example.com/dir/old-target?q=1");
    const HttpRequest before = req;

    for (std::string_view location : {
             "y\r\nx-injected: 1",
             "\r",
             "a b",
             "a%zz",
             "a%4",
             "a%",
             "?q= 1",
             "?q=\x7F",
             "/abs path",
             "/%zz",
             "/\r\nx-injected: 1#fragment",
         }) {
      SCOPED_TRACE(location);
      EXPECT_FALSE(ResolveRedirect(req, location));
      ExpectSameRequest(req, before);
    }

    // The request is still fully usable.
    EXPECT_TRUE(ResolveRedirect(req, "next%2Fpage"));
    EXPECT_EQ(req.target(), "/dir/next%2Fpage");
    EXPECT_EQ(req.originKey(), before.originKey());
    EXPECT_EQ(req.hostHeaderValue(), "example.com");
    EXPECT_EQ(req.bodyInMemory(), before.bodyInMemory());
    EXPECT_TRUE(CompleteRequestForHttp11(req).starts_with(withBody ? "POST /dir/next%2Fpage HTTP/1.1\r\n"
                                                                   : "GET /dir/next%2Fpage HTTP/1.1\r\n"));
  }
}

TEST_F(HttpRequestTest, ResolveRedirectRejectedAbsoluteUrlLeavesRequestUnchanged) {
  // The origin (scheme, host, port) is not updated either when the new target is rejected, whether the new origin key
  // would be longer or shorter than the old one.
  auto req = makeRequest(http::Method::POST, "http://example.com/x", globalHeaders.fullStringWithLastSep(), "some body",
                         "text/plain");
  const HttpRequest before = req;

  for (std::string_view location : {
           "https://a-much-longer-host.example.org:8443/a b",
           "http://h/%zz",
           "//another-host.example.org:8080/a\r\nx-injected: 1",
       }) {
    SCOPED_TRACE(location);
    EXPECT_FALSE(ResolveRedirect(req, location));
    ExpectSameRequest(req, before);
  }

  EXPECT_TRUE(ResolveRedirect(req, "https://a-much-longer-host.example.org:8443/y"));
  EXPECT_EQ(req.scheme(), "https");
  EXPECT_EQ(req.host(), "a-much-longer-host.example.org");
  EXPECT_EQ(req.port(), 8443);
  EXPECT_EQ(req.method(), http::Method::POST);
  EXPECT_EQ(req.target(), "/y");
  EXPECT_EQ(req.hostHeaderValue(), "a-much-longer-host.example.org:8443");
  EXPECT_EQ(req.bodyInMemory(), "some body");
}

// A relative reference with an invalid percent-escape is rejected without modifying the request.
TEST_F(HttpRequestTest, ResolveRedirectRelativeRejectsIncompletePercentEscapes) {
  auto req = makeRequest(http::Method::GET, "http://example.com/dir/%41?q=%42");
  const HttpRequest before = req;

  for (std::string_view location : {"%", "%4", "%zz", "a%4z", "?%z4", "/%42 "}) {
    SCOPED_TRACE(location);
    EXPECT_FALSE(ResolveRedirect(req, location));
    ExpectSameRequest(req, before);
  }

  EXPECT_TRUE(ResolveRedirect(req, "%42x"));
  EXPECT_EQ(req.target(), "/dir/%42x");
  EXPECT_TRUE(ResolveRedirect(req, "?r=%43"));
  EXPECT_EQ(req.target(), "/dir/%42x?r=%43");
}

// The setter takes an origin-form target or "*": the path of a target without one is "/".
TEST_F(HttpRequestTest, TargetSetterForms) {
  auto req = makeRequest(http::Method::GET, "http://example.com/a");
  req.target("/b?c=d");
  EXPECT_EQ(req.target(), "/b?c=d");
  req.target("?q=1");
  EXPECT_EQ(req.target(), "/?q=1");
  EXPECT_TRUE(CompleteRequestForHttp11(req).starts_with("GET /?q=1 HTTP/1.1\r\nhost: example.com\r\n"));
  req.method(http::Method::OPTIONS).target("*");
  EXPECT_EQ(req.target(), "*");
  EXPECT_TRUE(CompleteRequestForHttp11(req).starts_with("OPTIONS * HTTP/1.1\r\nhost: example.com\r\n"));

  // Another form (absolute-form or authority-form) is rejected without modifying the request.
  const HttpRequest before = req;
  for (std::string_view target : {"", "%41", "path", "**", "http://example.com:80/x", "example.com:80"}) {
    SCOPED_TRACE(target);
    EXPECT_THROW(req.target(target), std::invalid_argument);
    ExpectSameRequest(req, before);
  }
}

// Through a cleartext proxy, the target is written in absolute-form, whether given in origin-form or in the
// absolute-form of the origin of the request. Through the CONNECT tunnel of an https request, it stays in origin-form.
TEST_F(HttpRequestTest, TargetSetterThroughAProxy) {
  config.withProxy("http://proxy.example.com:8080");
  auto req = makeRequest(http::Method::GET, "http://example.com/a");
  req.target("/b");
  EXPECT_EQ(req.target(), "http://example.com:80/b");
  EXPECT_TRUE(
      CompleteRequestForHttp11(req).starts_with("GET http://example.com:80/b HTTP/1.1\r\nhost: example.com\r\n"));
  req.target("http://example.com:80/c?d=e");
  EXPECT_EQ(req.target(), "http://example.com:80/c?d=e");
  req.target("?q=1");
  EXPECT_EQ(req.target(), "http://example.com:80/?q=1");
  req.target("http://example.com:80?r=2");
  EXPECT_EQ(req.target(), "http://example.com:80/?r=2");
  // The absolute-form of "*" has no path (RFC 9112 section 3.2.4).
  req.method(http::Method::OPTIONS).target("*");
  EXPECT_EQ(req.target(), "http://example.com:80");
  EXPECT_TRUE(
      CompleteRequestForHttp11(req).starts_with("OPTIONS http://example.com:80 HTTP/1.1\r\nhost: example.com\r\n"));
  req.target("http://example.com:80");
  EXPECT_EQ(req.target(), "http://example.com:80");
  req.target("/after");
  EXPECT_EQ(req.target(), "http://example.com:80/after");
  EXPECT_EQ(req.hostHeaderValue(), "example.com");

  const HttpRequest before = req;
  for (std::string_view target : {
           "http://other.com:80/x",
           "http://example.com:8080/x",
           "http://example.com/x",
           "http://example.com:80x",
           "http://example.com:80*",
           "https://example.com:80/x",
       }) {
    SCOPED_TRACE(target);
    EXPECT_THROW(req.target(target), std::invalid_argument);
    ExpectSameRequest(req, before);
  }

  auto tlsReq = makeRequest(http::Method::GET, "https://example.com/a");
  tlsReq.target("/b");
  EXPECT_EQ(tlsReq.target(), "/b");
  EXPECT_THROW(tlsReq.target("https://example.com:443/b"), std::invalid_argument);
}

// The origin key starts the internal buffer and, in absolute-form, the target too: the longest target leaves room for
// both in the head before the headers, whatever the method, and so does the longest redirect.
TEST_F(HttpRequestTest, LongestTargetFitsInAbsoluteForm) {
  config.withProxy("http://proxy.example.com:8080");
  static constexpr std::string_view kOrigin = "http://host:80";
  // 2^24 positions minus the longest method ("OPTIONS"), 2 spaces, "HTTP/1.1" and the origin key twice.
  const std::size_t maxTargetLen = (1UL << 24U) - 1U - 7U - 2U - 8U - (2U * kOrigin.size());
  const std::string longestPath(maxTargetLen - 1U, 'a');

  auto req = makeRequest(http::Method::OPTIONS, "http://host/" + longestPath);
  EXPECT_EQ(req.target().size(), kOrigin.size() + maxTargetLen);
  EXPECT_TRUE(req.target().starts_with(std::string(kOrigin) + "/aaa"));
  EXPECT_EQ(req.hostHeaderValue(), "host");
  EXPECT_THROW(makeRequest(http::Method::OPTIONS, "http://host/" + longestPath + "a"), std::invalid_argument);
  EXPECT_THROW(makeRequest(http::Method::GET, "http://host/" + longestPath + "a"), std::invalid_argument);

  auto smallReq = makeRequest(http::Method::OPTIONS, "http://host/");
  EXPECT_THROW(smallReq.target("/" + longestPath + "a"), std::invalid_argument);
  EXPECT_FALSE(ResolveRedirect(smallReq, "/" + longestPath + "a"));
  EXPECT_FALSE(ResolveRedirect(smallReq, "http://host/" + longestPath + "a"));
  EXPECT_TRUE(ResolveRedirect(smallReq, "/" + longestPath));
  EXPECT_EQ(smallReq.target().size(), kOrigin.size() + maxTargetLen);
  smallReq.target("/" + longestPath);
  EXPECT_EQ(smallReq.hostHeaderValue(), "host");
}

}  // namespace aeronet
