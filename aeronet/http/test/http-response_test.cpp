#include "aeronet/http-response.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "aeronet/city-hash.hpp"
#include "aeronet/compression-config.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/direct-compression-mode.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/features.hpp"
#include "aeronet/file-helpers.hpp"
#include "aeronet/file-sys-test-support.hpp"
#include "aeronet/file.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/hash-map.hpp"
#include "aeronet/http-codec-result.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/http-header.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-message-mutators.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-server-config.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/internal/http-response-access.hpp"
#include "aeronet/log.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/nchars.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/temp-file.hpp"
#include "aeronet/vector.hpp"

namespace aeronet {

#if defined(AERONET_ENABLE_GLAZE) || defined(AERONET_ENABLE_PROTOBUF)
namespace {
// This file includes neither <aeronet/http-json.hpp> nor <aeronet/http-protobuf.hpp>: their body helpers, which the
// core headers only declare, are not callable here (a compile error instead of an undefined reference at link time).
struct NotSerialized {};

#ifdef AERONET_ENABLE_GLAZE
static_assert(!HttpJsonIncluded<NotSerialized>);
template <class T>
constexpr bool kHttpResponseBodyJsonCallable = requires(HttpResponse& resp, const T& value) { resp.bodyJson(value); };
static_assert(!kHttpResponseBodyJsonCallable<NotSerialized>);
template <class T>
constexpr bool kHttpResponseBodyYamlCallable =
    requires(HttpResponse& resp, const T& value) { std::move(resp).bodyYaml(value); };
static_assert(!kHttpResponseBodyYamlCallable<NotSerialized>);
template <class T>
constexpr bool kHttpRequestViewBodyAsCallable = requires(const HttpRequestView& request) { request.bodyAs<T>(); };
static_assert(!kHttpRequestViewBodyAsCallable<NotSerialized>);
template <class T>
constexpr bool kHttpRequestViewBodyAsYamlCallable =
    requires(const HttpRequestView& request) { request.bodyAsYaml<T>(); };
static_assert(!kHttpRequestViewBodyAsYamlCallable<NotSerialized>);
#endif

#ifdef AERONET_ENABLE_PROTOBUF
static_assert(!HttpProtobufIncluded<NotSerialized>);
template <class T>
constexpr bool kHttpResponseBodyProtoCallable = requires(HttpResponse& resp, const T& msg) { resp.bodyProto(msg); };
static_assert(!kHttpResponseBodyProtoCallable<NotSerialized>);
template <class T>
constexpr bool kHttpResponseBodyAsProtoCallable = requires(const HttpResponse& resp) { resp.bodyAsProto<T>(); };
static_assert(!kHttpResponseBodyAsProtoCallable<NotSerialized>);
template <class T>
constexpr bool kHttpRequestViewMakeProtoResponseCallable =
    requires(const HttpRequestView& request, const T& msg) { request.makeProtoResponse(msg); };
static_assert(!kHttpRequestViewMakeProtoResponseCallable<NotSerialized>);
#ifndef AERONET_PROTOBUF_LITE
template <class T>
constexpr bool kHttpResponseBodyProtoJsonCallable =
    requires(HttpResponse& resp, const T& msg) { std::move(resp).bodyProtoJson(msg); };
static_assert(!kHttpResponseBodyProtoJsonCallable<NotSerialized>);
#endif
#endif
}  // namespace
#endif

// The setters of HttpMessageMutators return the HttpResponse with the value category of the object they are called on
// (a chain of calls on a temporary moves it), HttpResponse keeps the layout of HttpMessage, and the base cannot be
// constructed, assigned, or destroyed directly outside HttpResponse.
static_assert(std::is_same_v<decltype(std::declval<HttpResponse&>().header("x-key", "value")), HttpResponse&>);
static_assert(
    std::is_same_v<decltype(std::declval<HttpResponse>().body("text").trailerAddLine("x-key", 1)), HttpResponse&&>);
static_assert(sizeof(HttpResponse) == sizeof(HttpMessage));
static_assert(!std::is_copy_constructible_v<HttpMessageMutators<HttpResponse>>);
static_assert(!std::is_move_constructible_v<HttpMessageMutators<HttpResponse>>);
static_assert(!std::is_copy_assignable_v<HttpMessageMutators<HttpResponse>>);
static_assert(!std::is_move_assignable_v<HttpMessageMutators<HttpResponse>>);
static_assert(!std::is_destructible_v<HttpMessageMutators<HttpResponse>>);
static_assert(!std::is_constructible_v<HttpMessageMutators<HttpResponse>, const HttpResponse&>);
static_assert(std::is_copy_constructible_v<HttpResponse>);
static_assert(std::is_nothrow_move_constructible_v<HttpResponse>);
static_assert(std::is_copy_assignable_v<HttpResponse>);
static_assert(std::is_nothrow_move_assignable_v<HttpResponse>);

class HttpResponseTest : public ::testing::Test {
 protected:
  static constexpr const char* const kDateHeader = "Thu, 01 Jan 1970 00:00:00 GMT";
  static constexpr bool kKeepAlive = false;
  static constexpr bool kIsHeadMethod = false;
  static constexpr bool kAddTrailerHeader = false;
  static constexpr std::size_t kMinCapturedBodySize = 4096;

  const RawChars kExpectedDateRaw = MakeHttp1HeaderLine(http::Date, "Thu, 01 Jan 1970 00:00:00 GMT");

  CompressionConfig compressionConfig;
  CompressionState compressionState{compressionConfig};

  struct PreparedOptions {
    bool head = false;
    bool addVaryAcceptEncoding = false;
    bool varyAcceptEncodingListed = false;  // decided by HttpRequestView::makeResponse() for a body set at construction
    bool addTrailerHeader = false;
    bool close = false;
    bool connectionLineReserved = false;  // with the value of 'close'
    bool sendContentLengthHeader = true;
    Encoding expectedEncoding = Encoding::none;
    // if we remove {}, we get a compiler warning about missing initializer...
    // NOLINTNEXTLINE(readability-redundant-member-init)
    ConcatenatedHeaders gh{};
  };

  HttpResponse makePrepared(const PreparedOptions& opts, http::StatusCode statusCode = http::StatusCodeOK,
                            std::string_view body = "", std::size_t additionalCapacity = 0) {
    return {
        nullptr,
        additionalCapacity,
        statusCode,
        opts.gh.fullStringWithLastSep(),
        body,
        http::ContentTypeTextPlain,
        makePreparedMessageOpts(opts),
    };
  }

  // Same as makePrepared(), but capturing 'body' without copy.
  HttpResponse makePreparedCaptured(const PreparedOptions& opts, http::StatusCode statusCode, std::string body,
                                    std::size_t additionalCapacity = 0) {
    return {
        nullptr,
        additionalCapacity,
        statusCode,
        opts.gh.fullStringWithLastSep(),
        HttpPayload(std::move(body)),
        http::ContentTypeTextPlain,
        makePreparedMessageOpts(opts),
    };
  }

  HttpMessage::Options makePreparedMessageOpts(const PreparedOptions& opts) {
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    HttpMessage::Options httpMessageOpts(compressionState, opts.expectedEncoding);
#else
    HttpMessage::Options httpMessageOpts;
#endif
    httpMessageOpts.setPrepared();
    for (std::string_view headerNameAndValue : opts.gh) {
      const auto sepPos = headerNameAndValue.find(http::HeaderSep);
      if (sepPos == std::string_view::npos) {
        throw std::invalid_argument("Invalid header in global headers");
      }
    }
    if (opts.head) {
      httpMessageOpts.setHeadMethod();
    }
    if (opts.addVaryAcceptEncoding) {
      httpMessageOpts.addVaryAcceptEncoding();
    }
    if (opts.varyAcceptEncodingListed) {
      httpMessageOpts.setVaryAcceptEncodingListed();
    }
    if (opts.addTrailerHeader) {
      httpMessageOpts.addTrailerHeader();
    }
    if (opts.close) {
      httpMessageOpts.setClose();
    }
    if (opts.connectionLineReserved) {
      httpMessageOpts.reserveConnectionLine(opts.close);
    }
#ifdef AERONET_ENABLE_HTTP2
    if (!opts.sendContentLengthHeader) {
      httpMessageOpts.setDoNotSendContentLengthHeader();
    }
#endif
    return httpMessageOpts;
  }

  static void FinalizeCompressedBody([[maybe_unused]] HttpResponse& resp) {
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    if (IsAutomaticDirectCompression(resp)) {
      resp.finalizeInlineBody();
    }
#endif
  }

  static void WeakenStrongETag(HttpResponse& resp) { resp.weakenStrongETag(); }

  static bool IsAutomaticDirectCompression([[maybe_unused]] const HttpResponse& resp) {
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    return resp._opts.isAutomaticDirectCompression();
#else
    return false;
#endif
  }

  static HttpMessageData finalizePrepared(HttpResponse&& resp, bool head = kIsHeadMethod,
                                          bool keepAliveFlag = kKeepAlive) {
    return finalizePrepared(std::move(resp), {}, head, kAddTrailerHeader, keepAliveFlag, kMinCapturedBodySize);
  }

  static HttpMessageData finalizePrepared(HttpResponse&& resp, const ConcatenatedHeaders& globalHeaders, bool head,
                                          bool addTrailerHeader, bool keepAliveFlag, std::size_t minCapturedBodySize,
                                          http::Version version = http::HTTP_1_1) {
    HttpResponse::Options opts;

    if (!keepAliveFlag) {
      opts.setClose();
    }
    if (addTrailerHeader) {
      opts.addTrailerHeader();
    }
    if (head) {
      opts.setHeadMethod();
    }

    return resp.finalizeForHttp1(kDateHeader, version, opts, &globalHeaders, minCapturedBodySize);
  }

  static HttpMessageData finalize(HttpResponse&& resp, const ConcatenatedHeaders& globalHeaders, bool head,
                                  bool keepAliveFlag, bool addTrailerHeader, std::size_t minCapturedBodySize,
                                  http::Version version = http::HTTP_1_1) {
    std::size_t expectedFileLen = 0;
    if (resp.hasBodyFile()) {
      expectedFileLen = resp.file()->size();
    }
    auto prepared = finalizePrepared(std::move(resp), globalHeaders, head, addTrailerHeader, keepAliveFlag,
                                     minCapturedBodySize, version);
    if (auto pFilePayload = prepared.getIfFilePayload(); pFilePayload != nullptr) {
      EXPECT_EQ(pFilePayload->length, expectedFileLen);
    }
    return prepared;
  }

  static std::string concatenated(HttpResponse&& resp, const ConcatenatedHeaders& globalHeaders = {},
                                  bool head = kIsHeadMethod, bool keepAliveFlag = kKeepAlive,
                                  std::size_t minCapturedBodySize = kMinCapturedBodySize,
                                  bool addTrailerHeader = kAddTrailerHeader, http::Version version = http::HTTP_1_1) {
    HttpMessageData httpResponseData =
        finalize(std::move(resp), globalHeaders, head, keepAliveFlag, addTrailerHeader, minCapturedBodySize, version);
    std::string_view firstBuf = httpResponseData.firstBuffer();
    std::string_view secondBuf = httpResponseData.secondBuffer();
    std::string out;
    out.reserve(firstBuf.size() + secondBuf.size());
    out.append(firstBuf);
    EXPECT_TRUE(secondBuf.data() != nullptr || secondBuf.empty());
    out.append(secondBuf);
    return out;
  }

  // Number of (non-overlapping) occurrences of `needle` in `haystack`.
  static std::size_t CountSubstr(std::string_view haystack, std::string_view needle) {
    std::size_t count = 0;
    for (std::size_t pos = haystack.find(needle); pos != std::string_view::npos;
         pos = haystack.find(needle, pos + needle.size())) {
      ++count;
    }
    return count;
  }

  static void FinalizeHeadersAndBody(HttpResponse& resp) { resp.finalizeHeadersAndBody(); }
};

TEST_F(HttpResponseTest, StatusFromRvalue) {
  auto resp = HttpResponse(http::StatusCodeOK).status(404);
  EXPECT_EQ(resp.status(), 404);
}

TEST_F(HttpResponseTest, BodyFromSpanBytesLValue) {
  static constexpr std::byte bodyBytes[]{
      std::byte{'H'}, std::byte{'e'}, std::byte{'l'}, std::byte{'l'}, std::byte{'o'},
  };
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::span<const std::byte>(bodyBytes));
  EXPECT_EQ(resp.bodyInMemory(), "Hello");
}

TEST_F(HttpResponseTest, StatusOnly) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_EQ(200, resp.status());
  EXPECT_EQ(resp.statusStr(), "200");
  EXPECT_FALSE(resp.hasReason());
  EXPECT_FALSE(resp.hasBodyCaptured());
  EXPECT_FALSE(resp.hasBodyFile());
  EXPECT_FALSE(resp.hasHeader(http::ContentType));
  EXPECT_FALSE(resp.hasBody());
  EXPECT_FALSE(resp.hasTrailer("x-nonexistent"));
  resp.status(404);
  EXPECT_EQ(404, resp.status());
  EXPECT_EQ(resp.statusStr(), "404");

  auto full = concatenated(std::move(resp));

  EXPECT_TRUE(full.starts_with("HTTP/1.1 404 \r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.ends_with(http::DoubleCRLF));
}

// A received response is the same as one made with the setters, also once sent (by a proxy).
TEST_F(HttpResponseTest, ReceivedResponse) {
  for (const std::string_view reason : {"", "Not Found"}) {
    HttpResponse resp = internal::HttpResponseAccess::MakeReceived(0, http::StatusCodeNotFound, reason);
    HttpResponse expected(http::StatusCodeNotFound);
    expected.reason(reason);
    EXPECT_EQ(resp.hasReason(), !reason.empty());
    for (const std::string_view value : {"1", "", "a longer value, for the buffer to grow"}) {
      internal::HttpResponseAccess::ReceivedHeaderAddLineUnchecked(resp, "x-value", value);
      expected.headerAddLine("x-value", value);
    }
    EXPECT_EQ(resp.status(), http::StatusCodeNotFound);
    EXPECT_EQ(resp.reason(), reason);
    EXPECT_EQ(resp.headersFlatView(), expected.headersFlatView());
    EXPECT_EQ(resp.headSize(), expected.headSize());
    resp.body("body").headerAddLine("x-last", "2");
    expected.body("body").headerAddLine("x-last", "2");
    EXPECT_EQ(concatenated(std::move(resp)), concatenated(std::move(expected)));
  }
}

TEST_F(HttpResponseTest, TooLongReceivedReasonIsTruncated) {
  const std::string longReason(1UL << 24U, 'A');
  const HttpResponse resp = internal::HttpResponseAccess::MakeReceived(0, http::StatusCodeOK, longReason);
  EXPECT_EQ(resp.reason(), HttpResponse(http::StatusCodeOK).reason(longReason).reason());
}

TEST_F(HttpResponseTest, TooLongReasonShouldBeTruncated) {
  HttpResponse resp(http::StatusCodeOK);
  const std::string longReason((1UL << 24U) - 20U, 'A');
  const std::string_view longReasonView(longReason);

  resp.reason(longReasonView);
  const std::size_t maxReasonSize = resp.reason().size();
  EXPECT_LT(maxReasonSize, longReasonView.size());
  EXPECT_EQ(resp.reasonLength(), maxReasonSize);
  EXPECT_EQ(resp.reason(), longReasonView.substr(0, maxReasonSize));

  // A reason longer than the maximum is truncated to it, a shorter or equal one is kept as is.
  for (const std::size_t reasonSize : {longReasonView.size() - 1U, maxReasonSize + 1U}) {
    resp.reason(longReasonView.substr(0, reasonSize));
    EXPECT_EQ(resp.reason().size(), maxReasonSize);
    EXPECT_EQ(resp.reasonLength(), maxReasonSize);
  }
  for (const std::size_t reasonSize : {maxReasonSize, maxReasonSize - 1U}) {
    const std::string_view reason = longReasonView.substr(0, reasonSize);
    resp.reason(reason);
    EXPECT_EQ(resp.reasonLength(), reasonSize);
    EXPECT_EQ(resp.reason(), reason);
  }
}

TEST_F(HttpResponseTest, ConstructorWithBody) {
  HttpResponse resp("Hello, World!");
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.reason(), "");
  EXPECT_EQ(resp.bodyInMemory(), "Hello, World!");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/plain");

  const auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 \r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "13")));
  EXPECT_TRUE(full.ends_with("\r\n\r\nHello, World!"));
}

TEST_F(HttpResponseTest, ConstructorFromBytesSpan) {
  static constexpr std::byte bodyBytes[]{
      std::byte{'H'}, std::byte{'e'}, std::byte{'l'}, std::byte{'l'}, std::byte{'o'},
  };
  HttpResponse resp(bodyBytes);
  EXPECT_EQ(resp.bodyInMemory(), "Hello");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "application/octet-stream");
}

TEST_F(HttpResponseTest, ConstructorWithConcatenatedHeadersBadFormat) {
  static constexpr std::string_view kBadConcatenatedHeaders[]{
      "header-without-sep\r\n",
      "header-with-no-value: \r\nanother-header-without-sep\r\n",
      "header-with-no-crlf: Value",
      "not-using-header-sep:Value\r\n",
      "invalid-header-name\r: Value\r\n",
      "NotNormalizedToLowerCase: Value\r\n",
      "valid-header: Invalid\x01Value\r\n",
      "valid-header: Invalid\rValue\r\n",
      "valid-header: valid-valueNotTrimmed \r\n",
      "valid-header: \tvalid-valueNotTrimmed\r\n",
  };

  for (std::string_view badHeaders : kBadConcatenatedHeaders) {
    EXPECT_THROW(HttpResponse(0, 200, badHeaders), std::invalid_argument) << badHeaders;
  }
}

TEST_F(HttpResponseTest, HttpPartsSizes) {
  HttpResponse resp("Hello, World!");

  EXPECT_EQ(resp.statusLineSize(), std::string_view("HTTP/1.1 200 \r\n").size());
  EXPECT_EQ(resp.statusLineSize(), resp.statusLineLength());

  EXPECT_EQ(resp.headersSize(), std::string_view("date: Thu, 01 Jan 1970 00:00:00 GMT\r\n"
                                                 "content-type: text/plain\r\n"
                                                 "content-length: 13\r\n")
                                    .size());
  EXPECT_EQ(resp.headersSize(), resp.headersLength());

  EXPECT_EQ(resp.headSize(), std::string_view("HTTP/1.1 200 \r\ndate: Thu, 01 Jan 1970 00:00:00 GMT\r\n"
                                              "content-type: text/plain\r\n"
                                              "content-length: 13\r\n\r\n")
                                 .size());
  EXPECT_EQ(resp.headSize(), resp.headLength());

  EXPECT_EQ(resp.sizeInMemory(), std::string_view("HTTP/1.1 200 \r\ndate: Thu, 01 Jan 1970 00:00:00 GMT\r\n"
                                                  "content-type: text/plain\r\n"
                                                  "content-length: 13\r\n\r\n"
                                                  "Hello, World!")
                                     .size());

  resp.reason("Not Found");
  EXPECT_EQ(resp.reason(), "Not Found");
  EXPECT_EQ(resp.statusLineSize(), std::string_view("HTTP/1.1 200 Not Found\r\n").size());
  EXPECT_EQ(resp.statusLineSize(), resp.statusLineLength());
}

TEST_F(HttpResponseTest, ConstructorWithBodyContentTypeOnly) {
  HttpResponse resp("Hello, World!", "text/my-text");
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.reason(), "");
  EXPECT_EQ(resp.bodyInMemory(), "Hello, World!");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/my-text");

  const auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 \r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/my-text")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "13")));
  EXPECT_TRUE(full.ends_with("\r\n\r\nHello, World!"));
}

TEST_F(HttpResponseTest, ConstructorWithConcatenatedHeaders) {
  static constexpr std::string_view kConcatenatedHeaders[]{
      "",
      "x-custom-header: CustomValue\r\n",
      "x-1: Salut\r\nx-2: Bonjour\r\nx-3: Hola\r\n",
  };

  static constexpr std::string_view kBodies[]{
      "",
      "Hello!",
      "This is a longer body to test the HttpResponse constructor with concatenated headers.",
  };

  static constexpr std::size_t kAdditionalCapacities[]{
      0U,
      16U,
      64U,
  };

  for (std::string_view body : kBodies) {
    for (std::size_t additionalCapacity : kAdditionalCapacities) {
      for (std::string_view concatenatedHeaders : kConcatenatedHeaders) {
        HttpResponse resp(additionalCapacity, 200, concatenatedHeaders, body, "text/custom");
        EXPECT_EQ(resp.status(), 200);
        EXPECT_EQ(resp.reason(), "");
        EXPECT_EQ(resp.bodyInMemory(), body);
        if (concatenatedHeaders.contains("x-custom-header: ")) {
          EXPECT_EQ(resp.headerValueOrEmpty("x-custom-header"), "CustomValue");
        } else {
          EXPECT_FALSE(resp.hasHeader("x-custom-header"));
        }
        if (concatenatedHeaders.contains("x-1: ")) {
          EXPECT_EQ(resp.headerValueOrEmpty("x-1"), "Salut");
          EXPECT_EQ(resp.headerValueOrEmpty("x-2"), "Bonjour");
          EXPECT_EQ(resp.headerValueOrEmpty("x-3"), "Hola");
        } else {
          EXPECT_FALSE(resp.hasHeader("x-1"));
        }
        if (!body.empty()) {
          EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/custom");
          EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(body.size()));
        } else {
          EXPECT_FALSE(resp.hasHeader(http::ContentType));
          EXPECT_FALSE(resp.hasHeader(http::ContentLength));
        }

        const auto full = concatenated(std::move(resp));
        EXPECT_TRUE(full.starts_with("HTTP/1.1 200 \r\n"));
        EXPECT_EQ(full.contains(MakeHttp1HeaderLine("x-custom-header", "CustomValue")),
                  concatenatedHeaders.contains("x-custom-header: "));
        EXPECT_EQ(full.contains(MakeHttp1HeaderLine("x-another-header", "AnotherValue")),
                  concatenatedHeaders.contains("x-another-header: "));
        EXPECT_EQ(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/custom")), !body.empty());
        // Empty-body responses now synthesize `content-length: 0` at finalization so keep-alive clients can
        // frame the (zero-length) body immediately (status 200 permits it) -> a Content-Length line is always
        // present in the finalized bytes ("0" for an empty body, the real size otherwise).
        EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(body.size()))));
        EXPECT_TRUE(full.ends_with("\r\n\r\n" + std::string(body)));
      }
    }
  }
}

TEST_F(HttpResponseTest, BadStatusCode) {
  EXPECT_THROW(HttpResponse(42), std::invalid_argument);
  EXPECT_THROW(HttpResponse(1000), std::invalid_argument);
}

TEST_F(HttpResponseTest, HeadersRange) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.headerAddLine("header-1", "Value1");
  resp.headerAddLine("header-2", "Value2");
  auto headers = resp.headers();

  static_assert(std::ranges::input_range<decltype(headers)>);

  static_assert(
      std::indirect_unary_predicate<decltype([](auto&&) { return true; }), std::ranges::iterator_t<decltype(headers)>>);

  EXPECT_TRUE(std::ranges::any_of(
      headers, [](const auto& header) { return header.name == "header-1" && header.value == "Value1"; }));
}

TEST_F(HttpResponseTest, HeaderAndBodySize) {
  std::string buf(256U, 'A');
  std::string buf2(512U, 'B');

  EXPECT_EQ(http::HeaderSize(buf.size(), buf2.size()),
            http::CRLF.size() + buf.size() + http::HeaderSep.size() + buf2.size());

  EXPECT_EQ(HttpResponse::BodySize(buf.size(), buf2.size()),
            buf.size() + http::HeaderSize(http::ContentType.size(), buf2.size()) +
                http::HeaderSize(http::ContentLength.size(), nchars(buf.size())));
}

namespace {

uint32_t counter;

constexpr auto kAppendZeroOrOneA = [](char* buf) {
  if (counter++ % 2 == 0) {
    return 0U;
  }
  *buf = 'A';
  return 1U;
};

constexpr auto kAppendZeroOrOneABytes = [](std::byte* buf) {
  if (counter++ % 2 == 0) {
    return 0U;
  }
  *buf = std::byte{'A'};
  return 1U;
};

}  // namespace
// =============================================================================
// STATUS TESTS
// =============================================================================

TEST_F(HttpResponseTest, StatusCodeNoReason) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_EQ(resp.status(), http::StatusCodeOK);
  EXPECT_EQ(resp.reason(), "");

  auto full = concatenated(std::move(resp));
  EXPECT_EQ(full,
            "HTTP/1.1 200 \r\ndate: Thu, 01 Jan 1970 00:00:00 GMT\r\nconnection: close\r\ncontent-length: 0\r\n\r\n");
}

// The Connection line is written in its room, hidden from the getters until then. The body only moves when its value is
// not the expected one.
TEST_F(HttpResponseTest, ReservedConnectionLine) {
  enum class Body : std::uint8_t { None, Inline, Captured, Head };
  const std::string body(200, 'b');
  ConcatenatedHeaders gh;
  gh.append("server: aeronet");

  for (const Body bodyKind : {Body::None, Body::Inline, Body::Captured, Body::Head}) {
    for (const std::string_view reason : {"", "Fine"}) {
      for (const bool expectedClose : {true, false}) {
        for (const bool close : {true, false}) {
          SCOPED_TRACE(Format("body={} reason={} expected={} close={}", static_cast<int>(bodyKind), reason,
                              expectedClose, close));
          const bool head = bodyKind == Body::Head;
          const PreparedOptions opts{.head = head, .close = expectedClose, .connectionLineReserved = true, .gh = gh};
          HttpResponse resp = bodyKind == Body::Captured
                                  ? makePreparedCaptured(opts, http::StatusCodeOK, body)
                                  : makePrepared(opts, http::StatusCodeOK, bodyKind == Body::None ? "" : body);
          if (bodyKind == Body::Inline) {
            EXPECT_EQ(resp.capacityInlined(), resp.sizeInlined());
          }
          if (!reason.empty()) {
            resp.reason("Longer than the final one");
            resp.reason(reason);
          }
          EXPECT_EQ(resp.reason(), reason);
          EXPECT_EQ(resp.statusLineSize(), std::string_view("HTTP/1.1 200 \r\n").size() + reason.size());
          EXPECT_FALSE(resp.hasHeader(http::Connection));
          EXPECT_TRUE(resp.headersFlatView().starts_with("server: aeronet\r\n"));

          std::string expected = Format("HTTP/1.1 200 {}\r\nconnection: {}\r\ndate: {}\r\nserver: aeronet\r\n", reason,
                                        close ? http::close : http::keepalive, kDateHeader);
          if (bodyKind == Body::None) {
            expected += "content-length: 0\r\n\r\n";
          } else {
            expected += "content-type: text/plain\r\ncontent-length: 200\r\n\r\n";
            expected += head ? std::string_view{} : std::string_view(body);
          }

          const char* pBody = resp.bodyInMemory().data();
          const HttpMessageData data = finalizePrepared(HttpResponse(resp), gh, head, kAddTrailerHeader, !close,
                                                        /*minCapturedBodySize=*/0, http::HTTP_1_0);
          EXPECT_EQ(std::string(data.firstBuffer()).append(data.secondBuffer()), expected);

          const HttpMessageData moved = finalizePrepared(std::move(resp), gh, head, kAddTrailerHeader, !close,
                                                         /*minCapturedBodySize=*/0, http::HTTP_1_1);
          EXPECT_EQ(std::string(moved.firstBuffer()).append(moved.secondBuffer()), expected);
          if (bodyKind == Body::Inline && close == expectedClose) {
            EXPECT_EQ(moved.firstBuffer().data() + moved.firstBuffer().size() - body.size(), pBody);
          }
        }
      }
    }
  }
}

// =============================================================================
// REASON TESTS
// =============================================================================

TEST_F(HttpResponseTest, InterleavedReasonAndHeaderMutations) {
  HttpResponse resp(http::StatusCodeOK, "");
  resp.headerAddLine("x-a", "1");
  resp.headerAddLine("x-b", "2");
  resp.reason("LONGER-REASON");
  resp.header("x-a", "LARGER-VALUE-123");
  resp.reason("");
  resp.header("x-a", "S");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 \r\n"));
  EXPECT_TRUE(full.contains("x-a: S\r\n"));
  EXPECT_TRUE(full.contains("x-b: 2\r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.ends_with(http::DoubleCRLF));
}

TEST_F(HttpResponseTest, StatusAndReasonCanBeChangedOnceHeadersOrBodyAreSet) {
  struct Case {
    std::string_view initialReason;
    std::string_view reason;
    std::string_view statusLine;
    http::StatusCode initialStatus;
    http::StatusCode status;
  };
  static constexpr Case kCases[]{
      {"OK", "Not Found", "HTTP/1.1 404 Not Found\r\n", http::StatusCodeOK, http::StatusCodeNotFound},  // longer
      {"Not Found", "OK", "HTTP/1.1 200 OK\r\n", http::StatusCodeNotFound, http::StatusCodeOK},         // shorter
      {"", "Not Found", "HTTP/1.1 404 Not Found\r\n", http::StatusCodeOK, http::StatusCodeNotFound},    // added
      {"Not Found", "", "HTTP/1.1 200 \r\n", http::StatusCodeNotFound, http::StatusCodeOK},             // removed
  };
  enum class Content : std::uint8_t { None, Headers, Body };
  for (const Case& tc : kCases) {
    for (const Content content : {Content::None, Content::Headers, Content::Body}) {
      SCOPED_TRACE(::testing::Message() << tc.statusLine << " content " << static_cast<int>(content));
      HttpResponse resp(tc.initialStatus);
      if (!tc.initialReason.empty()) {
        resp.reason(tc.initialReason);
      }
      if (content == Content::Headers) {
        resp.headerAddLine("x-header", 127);
      } else if (content == Content::Body) {
        resp.body("Hello", "MySpecialContentType");
      }

      resp.status(tc.status).reason(tc.reason);

      EXPECT_EQ(resp.reason(), tc.reason);
      EXPECT_EQ(resp.hasReason(), !tc.reason.empty());
      const auto full = concatenated(std::move(resp));
      EXPECT_TRUE(full.starts_with(tc.statusLine)) << full;
      EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close"))) << full;
      EXPECT_TRUE(full.contains(kExpectedDateRaw)) << full;
      if (content == Content::Body) {
        EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "MySpecialContentType"))) << full;
        EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "5"))) << full;
        EXPECT_TRUE(full.ends_with("\r\n\r\nHello")) << full;
      } else {
        EXPECT_EQ(full.contains("x-header: 127\r\n"), content == Content::Headers) << full;
        EXPECT_TRUE(full.ends_with(http::DoubleCRLF)) << full;
      }
    }
  }
}

TEST_F(HttpResponseTest, StatusAndReasonRvalueOverloads) {
  HttpResponse resp(404, http::NotFound);
  EXPECT_EQ(resp.bodyInMemory(), http::NotFound);
  resp = HttpResponse{}.status(200).reason("OK");
  EXPECT_EQ(resp.reason(), "OK");
  EXPECT_TRUE(concatenated(std::move(resp)).starts_with("HTTP/1.1 200 OK\r\n"));

  auto numericHeader = HttpResponse(http::StatusCodeOK).headerAddLine("x-numeric", 127);
  EXPECT_EQ(numericHeader.headerValueOrEmpty("x-numeric"), "127");
  auto setHeader = HttpResponse(http::StatusCodeOK).reason("OK").header("x-val", "value");
  EXPECT_EQ(setHeader.headerValueOrEmpty("x-val"), "value");

  auto chained = HttpResponse(404).reason("Not Found").headerAddLine("x-header-1", "Value1");
  chained.status(200).reason("OK");
  const auto full = concatenated(std::move(chained));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n")) << full;
  EXPECT_TRUE(full.contains("x-header-1: Value1\r\n")) << full;
}

TEST_F(HttpResponseTest, StatusReasonAndBodySimple) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  EXPECT_EQ(resp.reasonLength(), 2U);
  EXPECT_EQ(resp.reason(), "OK");
  EXPECT_TRUE(resp.hasReason());
  EXPECT_EQ(resp.reasonSize(), resp.reasonLength());
  resp.headerAddLine("x-a", "B").body("Hello");
  auto full = concatenated(std::move(resp));
  ASSERT_GE(full.size(), 16U);
  auto prefix = full.substr(0, 15);
  EXPECT_EQ(prefix.substr(0, 8), "HTTP/1.1") << "Raw prefix: '" << std::string(prefix) << "'";
  EXPECT_EQ(prefix.substr(8, 1), " ");
  EXPECT_EQ(prefix.substr(9, 3), "200");
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
  EXPECT_TRUE(full.contains("x-a: B\r\n"));
  auto posBody = full.find("Hello");
  ASSERT_NE(posBody, std::string_view::npos);
  auto separator = full.substr(0, posBody);
  EXPECT_TRUE(separator.contains(http::DoubleCRLF));
}

// =============================================================================
// HEADERS TESTS
// =============================================================================

TEST_F(HttpResponseTest, InsertingInvalidHeaderNameShouldThrow) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.headerAddLine("invalid header", "value"), std::invalid_argument);
  EXPECT_THROW(resp.headerAddLine("another:invalid", "value"), std::invalid_argument);

  EXPECT_THROW(resp.headerAppendValue("invalid header", "value"), std::invalid_argument);
  EXPECT_THROW(resp.headerAppendValue("another:invalid", "value"), std::invalid_argument);

  resp.headerAddLine("valid-key", "valid-value");

  EXPECT_THROW(resp.headerAppendValue("valid-key", "invalid-value\r"), std::invalid_argument);
  EXPECT_THROW(resp.headerAppendValue("valid-key", "valid-value", "invalid-sep\r"), std::invalid_argument);

  resp.body("some body");
  EXPECT_THROW(resp.trailerAddLine("invalid trailer", "value"), std::invalid_argument);
  EXPECT_THROW(resp.trailerAddLine("another:invalid", "value"), std::invalid_argument);

  EXPECT_THROW(resp.header("invalid header", "value"), std::invalid_argument);
  EXPECT_THROW(resp.header("another:invalid", "value"), std::invalid_argument);
}

TEST_F(HttpResponseTest, InsertingInvalidHeaderValueShouldThrow) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.headerAddLine("x-test", "value\r\n"), std::invalid_argument);
  EXPECT_THROW(resp.headerAddLine("x-test", "value\x7F"), std::invalid_argument);

  EXPECT_THROW(resp.headerAppendValue("x-test", "value\r\n"), std::invalid_argument);
  EXPECT_THROW(resp.headerAppendValue("x-test", "value\x7F"), std::invalid_argument);

  resp.body("some body");
  EXPECT_THROW(resp.trailerAddLine("x-trailer", "value\r\n"), std::invalid_argument);
  EXPECT_THROW(resp.trailerAddLine("x-trailer", "value\x7F"), std::invalid_argument);

  EXPECT_THROW(resp.header("x-test", "value\r\n"), std::invalid_argument);
  EXPECT_THROW(resp.header("x-test", "value\x7F"), std::invalid_argument);
}

// Replacing an existing header (header(), location()) validates the new value as adding one does, and so does
// reason(): CR or LF would inject header lines (response splitting).
TEST_F(HttpResponseTest, HeaderReplaceAndReasonRejectInvalidValues) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.header("x-a", "1");
  resp.location("/first");
  for (const std::string_view invalid : {"1\r\nset-cookie: evil=1", "1\nset-cookie: evil=1", "1\rx", "1\x7F"}) {
    EXPECT_THROW(resp.header("x-a", invalid), std::invalid_argument);
    EXPECT_THROW(resp.location(invalid), std::invalid_argument);
    EXPECT_THROW(resp.reason(invalid), std::invalid_argument);
  }
  EXPECT_EQ(resp.headerValueOrEmpty("x-a"), "1");
  EXPECT_EQ(resp.headerValueOrEmpty(http::Location), "/first");
  EXPECT_EQ(resp.reason(), "OK");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n")) << full;
  EXPECT_FALSE(full.contains("set-cookie")) << full;
}

TEST_F(HttpResponseTest, ContentTypeAndContentLengthShouldBeAddedWhenSettingBody) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.header(http::ContentType, "text/plain"), std::invalid_argument);
  EXPECT_THROW(resp.header(http::ContentLength, "123"), std::invalid_argument);

  EXPECT_THROW(resp.headerAddLine(http::ContentType, "text/plain"), std::invalid_argument);
  EXPECT_THROW(resp.headerAddLine(http::ContentLength, "123"), std::invalid_argument);

  resp.body("Hello");  // should automatically add Content-Type and Content-Length
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/plain");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "5");

  // modifying content-type and content-length should still be forbidden
  EXPECT_THROW(resp.header(http::ContentType, "text/html"), std::invalid_argument);
  EXPECT_THROW(resp.header(http::ContentLength, "10"), std::invalid_argument);

  // test valid corner cases
  resp.headerAddLine("content-typ", "text/html");
  resp.headerAddLine("content-lengt", "10");

  resp.headerAddLine("content-typr", "text/html");
  resp.headerAddLine("content-lengty", "10");

  resp.headerAddLine("content-typ", "text/html");
  resp.headerAddLine("content-lengt", "10");

  resp.headerAddLine("content-typr", "text/html");
  resp.headerAddLine("content-lengty", "10");
}

TEST_F(HttpResponseTest, ContentEncodingCanBeModifiedOnlyBeforeTheBody) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("content-encoding", "identity");
  EXPECT_TRUE(resp.hasHeader(http::ContentEncoding));
  resp.headerRemoveLine(http::ContentEncoding);  // should be possible, no body set
  EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));
  resp.headerAddLine("content-encoding", "identity");
  resp.body("Hello");
  EXPECT_THROW(resp.header("content-encoding", "deflate"), std::logic_error);
  EXPECT_THROW(resp.headerRemoveLine(http::ContentEncoding), std::logic_error);
  EXPECT_EQ(resp.headerValueOrEmpty("content-encoding"), "identity");
}

TEST_F(HttpResponseTest, AllowsDuplicates) {
  HttpResponse resp;
  resp.headerAddLine("x-dup", "1").headerAddLine("x-dup", "2");
  auto full = concatenated(std::move(resp));
  auto first = full.find("x-dup: 1\r\n");
  auto second = full.find("x-dup: 2\r\n");
  ASSERT_NE(first, std::string_view::npos);
  ASSERT_NE(second, std::string_view::npos);
  EXPECT_LT(first, second);
}

TEST_F(HttpResponseTest, HeaderAppendValue) {
  struct Case {
    std::string_view value;
    std::string_view separator;
    std::string_view expected;
  };
  static constexpr Case kCases[]{
      {"second", ", ", "first, second"},
      {"second", "; ", "first; second"},
      {"second", "", "firstsecond"},
      {"", "", "first"},
      {"", ", ", "first"},  // no trailing separator
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(::testing::Message() << "value '" << tc.value << "' sep '" << tc.separator << "'");
    HttpResponse resp(http::StatusCodeOK);
    resp.reason("OK");
    resp.header("x-list", "first");

    resp.headerAppendValue("x-list", tc.value, tc.separator);

    EXPECT_EQ(resp.headerValueOrEmpty("x-list"), tc.expected);
    const auto full = concatenated(std::move(resp));
    EXPECT_TRUE(full.contains(std::string("x-list: ").append(tc.expected).append("\r\n"))) << full;
  }
}

TEST_F(HttpResponseTest, AppendHeaderValueCreatesHeaderWhenMissing) {
  auto resp = HttpResponse(http::StatusCodeOK, "OK").headerAppendValue("x-missing", "v1");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.contains("x-missing: v1\r\n")) << full;
}

TEST_F(HttpResponseTest, HeaderAppendValueIfAbsent) {
  struct Case {
    std::string_view name;
    std::string_view existing;
    std::string_view value;
    std::string_view expected;
  };
  static constexpr Case kCases[]{
      {"vary", "origin", "accept-encoding", "origin, accept-encoding"},
      {"vary", "accept-encoding", "accept-encoding", "accept-encoding"},
      {"vary", "Origin, Accept-Encoding", "accept-encoding", "Origin, Accept-Encoding"},
      {"vary", "accept-encoding,origin", " Origin\t", "accept-encoding,origin"},
      {
          "vary",
          "accept-encoding-x, x-accept-encoding",
          "accept-encoding",
          "accept-encoding-x, x-accept-encoding, accept-encoding",
      },
      {"vary", "*", "accept-encoding", "*"},
      {"x-list", "*", "a", "*, a"},                  // '*' has every element for vary only
      {"x-list", R"("a, b")", "b", R"("a, b", b)"},  // a comma in a quoted string does not separate elements
      {"x-list", "a", "", "a"},                      // nothing to append
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(::testing::Message() << tc.name << ": '" << tc.existing << "' + '" << tc.value << "'");
    const LowerAsciiKey key{tc.name};
    HttpResponse resp(http::StatusCodeOK);
    resp.headerAddLine(key, tc.existing);
    resp.body("hello");

    resp.headerAppendValueIfAbsent(key, tc.value);

    EXPECT_EQ(resp.headerValueOrEmpty(key), tc.expected);
    EXPECT_EQ(resp.bodyInMemory(), "hello");
  }
}

// The list of a header is the one of all its lines (RFC 9110 §5.3): an element of any line is present. A missing header
// is added, and a new element goes to the first line, as with headerAppendValue().
TEST_F(HttpResponseTest, HeaderAppendValueIfAbsentLooksAtAllTheLinesOfTheHeader) {
  HttpResponse resp = HttpResponse(http::StatusCodeOK).headerAppendValueIfAbsent(http::Vary, http::Origin);
  resp.headerAddLine(http::Vary, http::AcceptEncoding);

  resp.headerAppendValueIfAbsent(http::Vary, "Accept-Encoding").headerAppendValueIfAbsent(http::Vary, "user-agent");

  const auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.contains("\r\nvary: origin, user-agent\r\nvary: accept-encoding\r\n")) << full;
}

namespace {

// A writer of headerInlineAddLine() writing 'value'.
auto ValueWriter(std::string_view value) {
  return [value](char* out) -> std::size_t {
    std::memcpy(out, value.data(), value.size());
    return value.size();
  };
}

}  // namespace

// The value is written in place at the end of the head: the header is added as with headerAddLine(), and the body
// headers set afterwards follow it.
TEST_F(HttpResponseTest, HeaderInlineAddLine) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-a", "1").headerInlineAddLine("x-inline", 16, ValueWriter("in place"));
  // The whole 'maxValueLen' bytes, from an rvalue.
  resp = std::move(resp).headerInlineAddLine("x-full", 4, ValueWriter("full"));
  resp.headerAddLine("x-b", "2");

  EXPECT_EQ(resp.headerValueOrEmpty("x-inline"), "in place");
  EXPECT_EQ(resp.headerValueOrEmpty("x-full"), "full");
  EXPECT_EQ(resp.headersFlatView(), "x-a: 1\r\nx-inline: in place\r\nx-full: full\r\nx-b: 2\r\n");

  resp.body("hello");
  const auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.contains("\r\nx-a: 1\r\nx-inline: in place\r\nx-full: full\r\nx-b: 2\r\n")) << full;
  EXPECT_TRUE(full.contains("\r\nx-b: 2\r\ncontent-type: text/plain\r\ncontent-length: 5\r\n")) << full;
  EXPECT_TRUE(full.ends_with("\r\n\r\nhello")) << full;
}

// Writing 0 bytes adds the header with an empty value, and the written value is trimmed as a given one.
TEST_F(HttpResponseTest, HeaderInlineAddLineEmptyAndTrimmedValues) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerInlineAddLine("x-empty", 8, [](char*) -> std::size_t { return 0; });
  resp.headerInlineAddLine("x-blank", 8, ValueWriter(" \t "));
  resp.headerInlineAddLine("x-padded", 17, ValueWriter("  \tpadded value\t "));  // exactly 17 bytes
  resp.headerInlineAddLine("x-no-room", 0, [](char*) -> std::size_t { return 0; });

  EXPECT_TRUE(resp.hasHeader("x-empty"));
  EXPECT_EQ(resp.headerValue("x-empty"), std::string_view{});
  EXPECT_EQ(resp.headerValue("x-blank"), std::string_view{});
  EXPECT_EQ(resp.headerValueOrEmpty("x-padded"), "padded value");
  EXPECT_TRUE(resp.hasHeader("x-no-room"));
  EXPECT_EQ(resp.headersFlatView(), "x-empty: \r\nx-blank: \r\nx-padded: padded value\r\nx-no-room: \r\n");
  const auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.contains("\r\nx-empty: \r\nx-blank: \r\nx-padded: padded value\r\nx-no-room: \r\n")) << full;
}

// The name is checked before the writer is called, the value after: the response is unchanged on any error, also when
// the writer throws.
TEST_F(HttpResponseTest, HeaderInlineAddLineLeavesTheResponseUnchangedOnError) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-a", "1");
  const std::string headersBefore(resp.headersFlatView());
  const std::size_t sizeBefore = resp.sizeInlined();

  bool called = false;
  const auto spyWriter = [&called](char* out) -> std::size_t {
    called = true;
    return ValueWriter("v")(out);
  };
  EXPECT_THROW(resp.headerInlineAddLine("invalid header", 8, spyWriter), std::invalid_argument);
  EXPECT_THROW(resp.headerInlineAddLine(http::ContentLength, 8, spyWriter), std::invalid_argument);
  EXPECT_THROW(resp.headerInlineAddLine(http::Date, 8, spyWriter), std::invalid_argument);
  EXPECT_FALSE(called);

  EXPECT_THROW(resp.headerInlineAddLine("x-injected", 32, ValueWriter("1\r\nx-other: 2")), std::invalid_argument);
  EXPECT_THROW(resp.headerInlineAddLine("x-control", 8, ValueWriter("a\x7F")), std::invalid_argument);
  EXPECT_THROW(resp.headerInlineAddLine("x-throwing", 8,
                                        [](char* out) -> std::size_t {
                                          std::memcpy(out, "partial", 7U);
                                          throw std::runtime_error("writer failure");
                                        }),
               std::runtime_error);

  EXPECT_EQ(resp.headersFlatView(), headersBefore);
  EXPECT_EQ(resp.sizeInlined(), sizeBefore);
  resp.headerInlineAddLine("x-b", 8, ValueWriter("2"));
  EXPECT_EQ(resp.headersFlatView(), "x-a: 1\r\nx-b: 2\r\n");
}

// Only before the body: once a body is set (inline, captured or file), the line would have to go before the body
// headers.
TEST_F(HttpResponseTest, HeaderInlineAddLineThrowsOnceABodyIsSet) {
  bool called = false;
  const auto spyWriter = [&called](char* out) -> std::size_t {
    called = true;
    return ValueWriter("v")(out);
  };
  HttpResponse inlineBody(http::StatusCodeOK);
  inlineBody.body("hello");
  EXPECT_THROW(inlineBody.headerInlineAddLine("x-a", 8, spyWriter), std::logic_error);
  // The reserved names too: the body is checked first.
  EXPECT_THROW(inlineBody.headerInlineAddLine(http::ContentLength, 8, spyWriter), std::logic_error);
  EXPECT_EQ(inlineBody.bodyInMemory(), "hello");

  HttpResponse captured(http::StatusCodeOK);
  captured.body(std::string(64, 'c'));
  EXPECT_THROW(captured.headerInlineAddLine("x-a", 8, spyWriter), std::logic_error);
  EXPECT_EQ(captured.bodyInMemory(), std::string(64, 'c'));

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmpFile(tmpDir, "file body");
  HttpResponse file(http::StatusCodeOK);
  file.file(File(tmpFile.filePath().string()));
  EXPECT_THROW(file.headerInlineAddLine("x-a", 8, spyWriter), std::logic_error);
  EXPECT_FALSE(called);

  // Allowed again once the body is removed.
  inlineBody.body(std::string_view{});
  inlineBody.headerInlineAddLine("x-a", 8, spyWriter);
  EXPECT_TRUE(called);
  EXPECT_EQ(inlineBody.headerValueOrEmpty("x-a"), "v");
}

// A content-encoding written in place disables the automatic compression, as with headerAddLine().
TEST_F(HttpResponseTest, HeaderInlineAddLineContentEncoding) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_FALSE(resp.hasContentEncoding());
  resp.headerInlineAddLine(http::ContentEncoding, 8, ValueWriter("gzip"));
  EXPECT_TRUE(resp.hasContentEncoding());
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), "gzip");
}

// Values much larger than the buffer of the response, one of them written in several steps by the writer.
TEST_F(HttpResponseTest, HeaderInlineAddLineLargeValues) {
  HttpResponse resp(http::StatusCodeOK);
  const std::string large(1U << 20U, 'v');
  resp.headerInlineAddLine("x-large", large.size(), ValueWriter(large));
  resp.headerInlineAddLine("x-chunks", 64UL * 1024UL, [](char* out) -> std::size_t {
    for (std::size_t pos = 0; pos < 64UL * 1024UL; pos += 1024U) {
      std::memset(out + pos, 'a' + static_cast<int>((pos / 1024U) % 26U), 1024U);
    }
    return 60UL * 1024UL;  // less than reserved
  });
  resp.body("hello");

  EXPECT_EQ(resp.headerValueOrEmpty("x-large"), large);
  const std::string_view chunks = resp.headerValueOrEmpty("x-chunks");
  ASSERT_EQ(chunks.size(), 60UL * 1024UL);
  EXPECT_EQ(chunks.front(), 'a');
  EXPECT_EQ(chunks.back(), static_cast<char>('a' + (59 % 26)));
  EXPECT_EQ(resp.bodyInMemory(), "hello");
}

TEST_F(HttpResponseTest, SetSameReason) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.reason("OK");
  EXPECT_EQ(resp.reason(), "OK");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n")) << full;

  resp = HttpResponse(http::StatusCodeOK);
  resp.reason("");
  EXPECT_EQ(resp.reason(), "");
  resp.reason("");
  EXPECT_EQ(resp.reason(), "");

  full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 \r\n")) << full;
}

TEST_F(HttpResponseTest, AppendHeaderValueSupportsNumericOverload) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.header("x-numeric", "1");
  resp.headerAppendValue("x-numeric", 42, "|");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.contains("x-numeric: 1|42\r\n")) << full;
}

TEST_F(HttpResponseTest, HeaderRemoveLineWithoutMatchingNameIsNoOp) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerRemoveLine("x-nonexistent");  // no headers at all
  EXPECT_FALSE(resp.hasHeader("x-nonexistent"));

  resp.headerAddLine("x-ab", "value1");
  resp.headerAddLine("x-second", "value2");

  resp.headerRemoveLine("x-a");  // prefix of a header name
  resp.headerRemoveLine("-ab");  // suffix of a header name
  resp.headerRemoveLine("x-notexists");

  EXPECT_FALSE(resp.hasHeader("x-a"));
  EXPECT_EQ(resp.headerValueOrEmpty("x-ab"), "value1");
  EXPECT_EQ(resp.headerValueOrEmpty("x-second"), "value2");
}

TEST_F(HttpResponseTest, HeaderRemoveLineSimple) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-remove", "value");
  resp.headerAddLine("x-keep", "keep-value");

  EXPECT_TRUE(resp.hasHeader("x-remove"));
  resp.headerRemoveLine("x-remove");

  EXPECT_FALSE(resp.hasHeader("x-remove"));
  EXPECT_TRUE(resp.hasHeader("x-keep"));
  EXPECT_EQ(resp.headerValueOrEmpty("x-keep"), "keep-value");
}

TEST_F(HttpResponseTest, HeaderRemoveLineMultipleTimes) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-multi", "value1");
  resp.headerAddLine("x-multi", "value2");
  resp.headerAddLine("x-multi", "value3");

  // Removes value3 (last), headerValue still returns value1 (first)
  resp.headerRemoveLine("x-multi");
  EXPECT_TRUE(resp.hasHeader("x-multi"));
  EXPECT_EQ(resp.headerValueOrEmpty("x-multi"), "value1");

  // Removes value2 (now last), headerValue still returns value1 (first and only)
  resp.headerRemoveLine("x-multi");
  EXPECT_TRUE(resp.hasHeader("x-multi"));
  EXPECT_EQ(resp.headerValueOrEmpty("x-multi"), "value1");

  // Removes value1 (only remaining)
  resp.headerRemoveLine("x-multi");
  EXPECT_FALSE(resp.hasHeader("x-multi"));
}

TEST_F(HttpResponseTest, HeaderRemoveLineWithBody) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-header", "value");
  resp.body("Test body content");
  EXPECT_EQ(resp.bodyLength(), 17U);

  EXPECT_TRUE(resp.hasHeader("x-header"));
  resp.headerRemoveLine("x-header");

  EXPECT_FALSE(resp.hasHeader("x-header"));
  EXPECT_EQ(resp.bodyInMemory(), "Test body content");
  EXPECT_EQ(resp.bodyLength(), 17U);
}

TEST_F(HttpResponseTest, HeaderRemoveLineRValue) {
  auto resp = HttpResponse(http::StatusCodeOK)
                  .headerAddLine("x-remove", "value")
                  .headerAddLine("x-keep", "keep")
                  .headerRemoveLine("x-remove");

  EXPECT_FALSE(resp.hasHeader("x-remove"));
  EXPECT_TRUE(resp.hasHeader("x-keep"));
}

TEST_F(HttpResponseTest, HeaderRemoveAllLinesNotFound) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerRemoveAllLines("x-none");  // no headers at all
  EXPECT_TRUE(resp.headersFlatView().empty());

  resp.headerAddLine("x-ab", "value1").headerAddLine("x-other", "value2");
  const std::string before(resp.headersFlatView());
  resp.headerRemoveAllLines("x-a");  // prefix of "x-ab", not a header
  resp.headerRemoveAllLines("-ab");
  resp.headerRemoveAllLines("x-none");
  EXPECT_EQ(resp.headersFlatView(), before);
}

TEST_F(HttpResponseTest, HeaderRemoveAllLinesRemovesEveryOccurrence) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-dup", "1")
      .headerAddLine("x-keep", "a")
      .headerAddLine("x-dup", "2")
      .headerAddLine("x-dup", "3")
      .headerAddLine("x-keep-2", "b")
      .headerAddLine("x-dupx", "not-a-dup")
      .headerAddLine("x-dup", "x-dup: in a value")
      .headerAddLine("x-last", "c");

  resp.headerRemoveAllLines("x-dup");

  EXPECT_EQ(resp.headersFlatView(), "x-keep: a\r\nx-keep-2: b\r\nx-dupx: not-a-dup\r\nx-last: c\r\n");
  EXPECT_FALSE(resp.hasHeader("x-dup"));
}

TEST_F(HttpResponseTest, HeaderRemoveAllLinesFirstLastAndOnlyHeader) {
  {
    HttpResponse resp(http::StatusCodeOK);
    resp.headerAddLine("x-dup", "1").headerAddLine("x-dup", "2").headerAddLine("x-keep", "a");
    resp.headerRemoveAllLines("x-dup");
    EXPECT_EQ(resp.headersFlatView(), "x-keep: a\r\n");
  }
  {
    HttpResponse resp(http::StatusCodeOK);
    resp.headerAddLine("x-keep", "a").headerAddLine("x-dup", "1").headerAddLine("x-dup", "2");
    resp.headerRemoveAllLines("x-dup");
    EXPECT_EQ(resp.headersFlatView(), "x-keep: a\r\n");
  }
  {
    HttpResponse resp(http::StatusCodeOK);
    resp.headerAddLine("x-dup", "1").headerAddLine("x-dup", "2");
    resp.headerRemoveAllLines("x-dup");
    EXPECT_TRUE(resp.headersFlatView().empty());
    // The message is still well formed.
    resp.headerAddLine("x-new", "v");
    EXPECT_EQ(resp.headerValueOrEmpty("x-new"), "v");
  }
}

TEST_F(HttpResponseTest, HeaderRemoveAllLinesKeepsInlineBodyAndTrailers) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("set-cookie", "a=1").headerAddLine("x-keep", "k").headerAddLine("set-cookie", "b=2");
  resp.body("Test body content");
  resp.trailerAddLine("x-trailer", "t");

  resp.headerRemoveAllLines("set-cookie");

  EXPECT_FALSE(resp.hasHeader("set-cookie"));
  EXPECT_EQ(resp.headerValueOrEmpty("x-keep"), "k");
  EXPECT_EQ(resp.bodyInMemory(), "Test body content");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "17");
  EXPECT_EQ(resp.trailerValueOrEmpty("x-trailer"), "t");
}

TEST_F(HttpResponseTest, HeaderRemoveAllLinesKeepsEmbeddedPayload) {
  const std::string longBody(200, 'L');
  for (const std::string& body : {std::string("short"), longBody}) {
    HttpResponse resp(http::StatusCodeOK);
    resp.headerAddLine("x-dup", "1").headerAddLine("x-keep", "k").headerAddLine("x-dup", "2");
    resp.body(std::string(body));
    ASSERT_TRUE(resp.hasBodyCaptured());

    resp.headerRemoveAllLines("x-dup");

    EXPECT_FALSE(resp.hasHeader("x-dup"));
    EXPECT_EQ(resp.headerValueOrEmpty("x-keep"), "k");
    EXPECT_TRUE(resp.hasBodyCaptured());
    EXPECT_EQ(resp.bodyInMemory(), body);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(body.size()));
  }
}

TEST_F(HttpResponseTest, HeaderRemoveAllLinesManyHeaders) {
  static constexpr LowerAsciiKey kDup = "x-dup";
  static constexpr LowerAsciiKey kKeep = "x-keep";
  HttpResponse resp(http::StatusCodeOK);
  std::string expected;
  for (int idx = 0; idx < 500; ++idx) {
    const std::string value = std::to_string(idx);
    resp.headerAddLine(idx % 3 == 0 ? kDup : kKeep, value);
    if (idx % 3 != 0) {
      expected.append("x-keep: ").append(value).append("\r\n");
    }
  }
  resp.body("body");

  resp.headerRemoveAllLines("x-dup");

  EXPECT_EQ(resp.headersFlatView().substr(0, expected.size()), expected);
  EXPECT_FALSE(resp.hasHeader("x-dup"));
  EXPECT_EQ(resp.bodyInMemory(), "body");
}

TEST_F(HttpResponseTest, HeaderRemoveAllLinesBodyHeadersRules) {
  HttpResponse resp(http::StatusCodeOK);
  // Without body, Content-Encoding can be removed.
  resp.headerAddLine(http::ContentEncoding, "identity");
  resp.headerRemoveAllLines(http::ContentEncoding);
  EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));

  resp.headerAddLine(http::ContentEncoding, "identity");
  resp.body("body", "text/html");
  EXPECT_THROW(resp.headerRemoveAllLines(http::ContentEncoding), std::logic_error);

  // Managed with the body: not removable.
  resp.headerRemoveAllLines(http::ContentType);
  resp.headerRemoveAllLines(http::ContentLength);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/html");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "4");
}

TEST_F(HttpResponseTest, HeaderRemoveAllLinesRValue) {
  auto resp = HttpResponse(http::StatusCodeOK)
                  .headerAddLine("x-remove", "1")
                  .headerAddLine("x-keep", "keep")
                  .headerAddLine("x-remove", "2")
                  .headerRemoveAllLines("x-remove");

  EXPECT_FALSE(resp.hasHeader("x-remove"));
  EXPECT_TRUE(resp.hasHeader("x-keep"));
}

TEST_F(HttpResponseTest, HeaderRemoveValue) {
  struct Case {
    std::string_view initial;
    std::string_view value;
    std::string_view separator;
    std::string_view expected;
  };
  // The header line goes away when no value is left.
  static constexpr std::string_view kLineRemoved;
  static constexpr Case kCases[]{
      // Position of the value.
      {"first, second, third", "first", ", ", "second, third"},
      {"first, second, third", "second", ", ", "first, third"},
      {"first, second, third", "third", ", ", "first, second"},
      {"first, second", "first", ", ", "second"},
      {"only-value", "only-value", ", ", kLineRemoved},
      // Only the first occurrence goes away.
      {"apple, banana, apple, cherry", "apple", ", ", "banana, apple, cherry"},
      {"a, b, a", "a", ", ", "b, a"},
      // Custom separators.
      {"alpha;beta;gamma", "beta", ";", "alpha;gamma"},
      {"alpha|beta|gamma", "alpha", "|", "beta|gamma"},
      {"alpha|beta|gamma", "gamma", "|", "alpha|beta"},
      {"item1::item2::item3", "item2", "::", "item1::item3"},
      {"sep>alpha<sep>beta<sep>gamma<sep", "alpha", "<sep>", "sep>alpha<sep>beta<sep>gamma<sep"},
      {"sep>alpha<sep>beta<sep>gamma<sep", "gamma", "<sep>", "sep>alpha<sep>beta<sep>gamma<sep"},
      {"sep>alpha<sep>beta<sep>gamma<sep", "beta", "<sep>", "sep>alpha<sep>gamma<sep"},
      // The value must match a whole token.
      {"value1, value2", "value3", ", ", "value1, value2"},
      {"value1, value2, value3", "value", ", ", "value1, value2, value3"},
      {"somevalue, valueanother, value", "value", ", ", "somevalue, valueanother"},
      {"foobar, bazfoo", "foo", ", ", "foobar, bazfoo"},
      {"foobar, foo", "foo", ", ", "foobar"},
      // The value is trimmed.
      {"a, b", " b ", ", ", "a"},
      // Only the value and its preceding separator go, the empty token stays.
      {"a, , b", "b", ", ", "a, "},
      // An empty value matches one empty token (this used to corrupt the header).
      {"value1, , value2", "", ", ", "value1, value2"},
      {", value2", "", ", ", "value2"},
      {"value2-", "", "-", "value2"},
      {"a, , , , b", "", ", ", "a, , , b"},
      {"a, , , b", "", " ", "a, , , b"},
      {"a, b", "", ", ", "a, b"},
      {"a, b", "  ", ", ", "a, b"},
      {"a", "", ", ", "a"},
      {"", "", ", ", kLineRemoved},
  };
  for (const Case& tc : kCases) {
    SCOPED_TRACE(::testing::Message() << "'" << tc.initial << "' - '" << tc.value << "' sep '" << tc.separator << "'");
    HttpResponse resp(http::StatusCodeOK);
    resp.headerAddLine("x-test", tc.initial);

    resp.headerRemoveValue("x-test", tc.value, tc.separator);

    EXPECT_EQ(resp.hasHeader("x-test"), tc.expected.data() != nullptr);
    if (tc.expected.data() != nullptr) {
      EXPECT_EQ(resp.headerValueOrEmpty("x-test"), tc.expected);
    }
  }
}

TEST_F(HttpResponseTest, HeaderRemoveValueOfAbsentHeaderIsNoOp) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_NO_THROW(resp.headerRemoveValue("x-test", "a"));
  EXPECT_FALSE(resp.hasHeader("x-test"));

  resp.headerAddLine("x-test", "value1, value2");
  resp.headerRemoveValue("x-notexists", "value1");
  resp.headerRemoveValue("x-tesu", "value1", "::");
  EXPECT_EQ(resp.headerValueOrEmpty("x-test"), "value1, value2");
}

TEST_F(HttpResponseTest, HeaderRemoveValueWithBody) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-values", "a, b, c");
  resp.body("Body content here");

  resp.headerRemoveValue("x-values", "b");

  EXPECT_EQ(resp.headerValueOrEmpty("x-values"), "a, c");
  EXPECT_EQ(resp.bodyInMemory(), "Body content here");
}

TEST_F(HttpResponseTest, HeaderRemoveValueRValue) {
  auto resp =
      HttpResponse(http::StatusCodeOK).headerAddLine("x-multi", "v1, v2, v3").headerRemoveValue("x-multi", "v2");

  EXPECT_TRUE(resp.hasHeader("x-multi"));
  EXPECT_EQ(resp.headerValueOrEmpty("x-multi"), "v1, v3");
}

TEST_F(HttpResponseTest, HeaderRemoveValueTargetsLastOccurrenceOfDuplicatedHeader) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-test", "a, b");
  resp.headerAddLine("x-test", "a, b");

  resp.headerRemoveValue("x-test", "a");

  std::vector<std::string_view> values;
  for (const auto& [name, value] : resp.headers()) {
    if (name == "x-test") {
      values.push_back(value);
    }
  }
  EXPECT_EQ(values, (std::vector<std::string_view>{"a, b", "b"}));
}

TEST_F(HttpResponseTest, HeaderRemoveValueEmptySeparatorThrows) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-test", "a, b");

  EXPECT_THROW(resp.headerRemoveValue("x-test", "a", ""), std::invalid_argument);
}

TEST_F(HttpResponseTest, ContentEncodingHeader) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.contentEncoding("gzip");
  resp.body("CompressedData");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentEncoding, "gzip")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "14")));
  EXPECT_TRUE(full.ends_with("\r\n\r\nCompressedData"));
}

TEST_F(HttpResponseTest, ContentEncodingHeaderRValue) {
  auto resp = HttpResponse(http::StatusCodeOK).reason("OK").contentEncoding("deflate").body("DeflatedData");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentEncoding, "deflate")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "12")));
  EXPECT_TRUE(full.ends_with("\r\n\r\nDeflatedData"));
}

TEST_F(HttpResponseTest, EmptyContentTypeIsDisallowed) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.body("some body", ""), std::invalid_argument);
  EXPECT_NO_THROW(resp.body("", ""));  // empty body with empty content type is allowed
}

TEST_F(HttpResponseTest, InvalidContentTypeIsDisallowed) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.body("some body", "text/\x7Fplain"), std::invalid_argument);
  EXPECT_THROW(resp.body("some body", "text/\r\nplain"), std::invalid_argument);

  EXPECT_THROW(resp.bodyAppend("some body", "text/\r\nplain"), std::invalid_argument);
  resp.body(std::string("captured body"));
  EXPECT_THROW(resp.bodyAppend("some body", "text/\x7Fplain"), std::invalid_argument);
}

TEST_F(HttpResponseTest, FileOffsetExceedsSizeThrows) {
  static constexpr std::string_view kPayload = "small";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.file(std::move(file), static_cast<std::size_t>(kPayload.size() + 1), 0), std::invalid_argument);
}

TEST_F(HttpResponseTest, FileOffsetPlusLengthExceedsSizeThrows) {
  static constexpr std::string_view kPayload = "12345";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  HttpResponse resp(http::StatusCodeOK);
  // offset 3, length 5 -> 8 > size(5)
  EXPECT_THROW(resp.file(std::move(file), 3, 5), std::invalid_argument);
}

TEST_F(HttpResponseTest, GlobalHeadersShouldNotOverrideUserHeaders) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.header("x-global", "UserValue");
  ConcatenatedHeaders globalHeaders;
  globalHeaders.append("x-global: GlobalValue");
  globalHeaders.append("x-another: AnotherValue");
  resp.reason("Some Reason");
  auto full = concatenated(std::move(resp), globalHeaders);
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 Some Reason\r\n"));
  EXPECT_TRUE(full.contains("x-global: UserValue\r\n"));
  EXPECT_TRUE(full.contains("x-another: AnotherValue\r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.ends_with(http::DoubleCRLF));
}

TEST_F(HttpResponseTest, HeaderAppendValuesAreTrimmed) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAppendValue("x-trimmed-header", "   Value1   ", ", ");
  resp.headerAppendValue("x-trimmed-header", "\tValue2\t", ", ");
  resp.headerAppendValue("x-trimmed-header", " \t  Value3 \t ", ", ");

  EXPECT_EQ(resp.headerValueOrEmpty("x-trimmed-header"), "Value1, Value2, Value3");
}

TEST_F(HttpResponseTest, HeaderGetterAfterSet) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  // Mix of headers to exercise several lookup cases:
  // - header replaces an existing normalized lower-case name
  // - addCustomHeader allows duplicates (first occurrence should be returned by headerValue)
  // - empty value is a present-but-empty header
  resp.header("x-simple", "hello");
  resp.headerAddLine("x-dup", "1");
  resp.headerAddLine("x-dup", "2");
  // Replace x-simple (should replace the existing header)
  resp.header("x-simple", "HELLO2");
  // Present but empty value
  resp.header("x-empty", "");

  // headerValue should see the replaced value
  auto opt = resp.headerValue("x-simple");
  EXPECT_EQ(opt.value_or(""), "HELLO2");

  // duplicate headers: headerValue returns the first occurrence
  auto dup = resp.headerValue("x-dup");
  EXPECT_EQ(dup.value_or(""), "1");

  // empty-but-present header: headerValue returns an empty string_view but present
  auto emptyOpt = resp.headerValue("x-empty");
  EXPECT_EQ(emptyOpt.value_or("something"), std::string_view{});

  // missing header should return nullopt via headerValue and empty view via headerValueOrEmpty
  auto missing = resp.headerValue("no-such-header");
  EXPECT_FALSE(missing.has_value());
  EXPECT_EQ(resp.headerValueOrEmpty("no-such-header"), std::string_view{});
}

TEST_F(HttpResponseTest, HeaderReplace) {
  struct Case {
    std::string_view initial;
    std::string_view replacement;
  };
  static constexpr Case kCases[]{
      {"LEN10VALUE", "0123456789"},
      {"AA", "ABCDEFGHIJKLMNOPQRSTUVWXYZ"},
      {"LONG-LONG-VALUE", "S"},
      // An embedded "x-key: " in the value must not be taken for another header start.
      {"before x-key: should-not-trigger", "REPLACED-VALUE"},
      {"AAAA x-key: B BBBBBB", "SMALL"},
  };
  for (const Case& tc : kCases) {
    for (const std::string_view body : {std::string_view{}, std::string_view{"Hello"}}) {
      SCOPED_TRACE(::testing::Message() << tc.initial << " -> " << tc.replacement << " body '" << body << "'");
      HttpResponse resp(http::StatusCodeOK);
      resp.reason("OK");
      resp.header("x-key", tc.initial);
      if (!body.empty()) {
        resp.body(body);
      }
      resp.header("x-key", tc.replacement);
      const auto full = concatenated(std::move(resp));
      EXPECT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n")) << full;
      EXPECT_TRUE(full.contains(std::string("x-key: ").append(tc.replacement).append("\r\n"))) << full;
      EXPECT_FALSE(full.contains(tc.initial)) << full;
      EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close"))) << full;
      EXPECT_TRUE(full.contains(kExpectedDateRaw)) << full;
      if (body.empty()) {
        EXPECT_TRUE(full.ends_with(http::DoubleCRLF)) << full;
      } else {
        EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain"))) << full;
        EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "5"))) << full;
        EXPECT_TRUE(full.ends_with("\r\n\r\nHello")) << full;
      }
    }
  }
}

TEST_F(HttpResponseTest, HeaderValueContentTypeAreTrimmed) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body("Some body", "   text/custom   ");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/custom");

  resp.bodyAppend(" More body", "\ttext/another\t");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/another");

  resp.bodyInlineSet(16U, kAppendZeroOrOneA, " \t  text/inline \t ");
  resp.bodyInlineSet(16U, kAppendZeroOrOneA, " \t  text/inline \t ");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/inline");

  resp.bodyInlineAppend(16, kAppendZeroOrOneABytes, " \t  text/append \t ");
  resp.bodyInlineAppend(16, kAppendZeroOrOneABytes, " \t  text/append \t ");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/append");

  resp.bodyStatic("Static body", "   text/static   ");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/static");
}

TEST_F(HttpResponseTest, HeaderValueFindsLastHeader) {
  HttpResponse resp(http::StatusCodeOK);
  // Add multiple headers and ensure headerValue finds the last one when searching
  resp.headerAddLine("x-a", "one");
  resp.headerAddLine("x-b", "two");
  resp.headerAddLine("x-c", "three");

  EXPECT_EQ(resp.headerValue("x-c").value_or(""), "three");
  EXPECT_EQ(resp.headerValue("x-d"), std::nullopt);
  EXPECT_TRUE(resp.hasHeader("x-c"));
  EXPECT_FALSE(resp.hasHeader("x-d"));
}

TEST_F(HttpResponseTest, HeaderValuesAreTrimmedHeaderAddLine) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-trimmed-header-1", "   Value1   ");
  resp.headerAddLine("x-trimmed-header-2", "\tValue2\t");
  resp.headerAddLine("x-trimmed-header-3", " \t  Value3 \t ");

  EXPECT_EQ(resp.headerValueOrEmpty("x-trimmed-header-1"), "Value1");
  EXPECT_EQ(resp.headerValueOrEmpty("x-trimmed-header-2"), "Value2");
  EXPECT_EQ(resp.headerValueOrEmpty("x-trimmed-header-3"), "Value3");
}

TEST_F(HttpResponseTest, HeaderValuesAreTrimmedHeaderSet) {
  HttpResponse resp(http::StatusCodeOK);
  resp.header("x-trimmed-header-1", "   Value1   ");
  resp.header("x-trimmed-header-2", "\tValue2\t");
  resp.header("x-trimmed-header-3", " \t  Value3 \t ");
  resp.header("x-trimmed-header-3", " \t  Value33 \t ");

  EXPECT_EQ(resp.headerValueOrEmpty("x-trimmed-header-1"), "Value1");
  EXPECT_EQ(resp.headerValueOrEmpty("x-trimmed-header-2"), "Value2");
  EXPECT_EQ(resp.headerValueOrEmpty("x-trimmed-header-3"), "Value33");
}

TEST_F(HttpResponseTest, LargeHeaderCountStress) {
  constexpr int kCount = 600;
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  for (int i = 0; i < kCount; ++i) {
    resp.headerAddLine(LowerAsciiKey{"x-" + std::to_string(i)}, std::to_string(i));
  }
  auto full = concatenated(std::move(resp));
  ASSERT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n"));
  // Count custom headers (exclude Date/Connection)
  auto pos = full.find(http::CRLF) + 2;  // after status line CRLF
  int userHeaders = 0;
  std::string datePrefix(http::Date);
  datePrefix += ": ";

  std::string connectionPrefix(http::Connection);
  connectionPrefix += ": ";
  // Empty-body responses now synthesize a `content-length: 0` line at finalization; exclude it (like
  // Date / Connection) from the user-header count.
  std::string contentLengthPrefix(http::ContentLength);
  contentLengthPrefix += ": ";
  while (pos < full.size()) {
    auto lineEnd = full.find(http::CRLF, pos);
    ASSERT_NE(lineEnd, std::string_view::npos);
    if (lineEnd == pos) {
      break;
    }
    auto line = full.substr(pos, lineEnd - pos);
    if (!line.starts_with(datePrefix) && !line.starts_with(connectionPrefix) &&
        !line.starts_with(contentLengthPrefix)) {
      ++userHeaders;
    }
    pos = lineEnd + 2;
  }
  EXPECT_EQ(userHeaders, kCount);
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.ends_with(http::DoubleCRLF));
}

TEST_F(HttpResponseTest, LocationHeader) {
  HttpResponse resp(http::StatusCodeFound);
  resp.reason("Found");
  resp.location("http://example.com/new-location");
  resp.body("Redirecting...");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 302 Found\r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Location, "http://example.com/new-location")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "14")));
  EXPECT_TRUE(full.ends_with("\r\n\r\nRedirecting..."));
}

TEST_F(HttpResponseTest, LocationHeaderRValue) {
  auto resp = HttpResponse(http::StatusCodeFound)
                  .reason("Found")
                  .location("https://another.example.com/redirect-here")
                  .body("Please wait...");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 302 Found\r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Location, "https://another.example.com/redirect-here")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "14")));
  EXPECT_TRUE(full.ends_with("\r\n\r\nPlease wait..."));
}

TEST_F(HttpResponseTest, NoAddedHeadersInFinalize) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.header("x-custom", "Value");
  resp.body("BodyContent");
  resp.trailerAddLine("x-trailer", "TrailerValue1");
  resp.trailerAddLine("x-trailer-2", "TrailerValue-2");

  EXPECT_EQ(resp.trailersLength(), http::HeaderSize(9U, 13U) + http::HeaderSize(11U, 14U));

  static constexpr bool kHead = false;

  auto prepared = finalizePrepared(std::move(resp), {}, kHead, true, true, kMinCapturedBodySize);
  std::string all(prepared.firstBuffer());
  all.append(prepared.secondBuffer());

  EXPECT_TRUE(all.starts_with("HTTP/1.1 200 OK\r\n"));
  EXPECT_TRUE(all.contains(MakeHttp1HeaderLine("x-custom", "Value")));
  // When trailers are present, body is chunked encoded per RFC 7230 §4.1.2
  EXPECT_TRUE(all.contains(MakeHttp1HeaderLine(http::TransferEncoding, http::chunked)));
  EXPECT_TRUE(all.contains(MakeHttp1HeaderLine(http::Trailer, "x-trailer, x-trailer-2")));
  EXPECT_FALSE(all.contains(http::ContentLength));
  // Body should be in chunked format: "b\r\nBodyContent\r\n0\r\n" (b = 11 in hex)
  EXPECT_TRUE(all.contains("b\r\nBodyContent\r\n0\r\n"));
  EXPECT_TRUE(all.contains(MakeHttp1HeaderLine("x-trailer", "TrailerValue1")));
  EXPECT_TRUE(all.contains(MakeHttp1HeaderLine("x-trailer-2", "TrailerValue-2")));
  EXPECT_FALSE(all.contains(MakeHttp1HeaderLine(http::Connection, http::close)));
  EXPECT_FALSE(all.contains(MakeHttp1HeaderLine(http::Connection, http::keepalive)));
  EXPECT_TRUE(all.contains(kExpectedDateRaw));
}

TEST_F(HttpResponseTest, ReplaceDifferentSizes) {
  HttpResponse resp1(http::StatusCodeOK, "OK");
  resp1.headerAddLine("x-a", "1").body("Hello");
  HttpResponse resp2(http::StatusCodeOK, "OK");
  resp2.headerAddLine("x-a", "1").body("Hello");
  HttpResponse resp3(http::StatusCodeOK, "OK");
  resp3.headerAddLine("x-a", "1").body("Hello");
  auto firstFull = concatenated(std::move(resp1));
  auto firstLen = firstFull.size();
  resp2.body("WorldWide");
  auto secondFull = concatenated(std::move(resp2));
  EXPECT_GT(secondFull.size(), firstLen);
  EXPECT_TRUE(secondFull.contains("WorldWide"));
  resp3.body("Yo");
  auto thirdFull = concatenated(std::move(resp3));
  EXPECT_TRUE(thirdFull.contains("Yo"));
}

#ifdef AERONET_LINUX
TEST_F(HttpResponseTest, SendInvalidFile) {
  test::FileSyscallHookGuard guard;

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "some-data");

  test::gFstatSizes.setActions(tmp.filePath().string(), {-1});
  File file(tmp.filePath().string());

  auto resp = HttpResponse(http::StatusCodeOK, "OK");
  EXPECT_THROW(resp.file(std::move(file)), std::invalid_argument);
}
#endif

// =============================================================================
// BODY TESTS
// =============================================================================

TEST_F(HttpResponseTest, AllowsDuplicatesAfterResettingBody) {
  HttpResponse resp(204, "No Content");
  resp.headerAddLine("x-dup", "1").headerAddLine("x-dup", "2").body("");
  auto full = concatenated(std::move(resp));
  auto first = full.find("x-dup: 1\r\n");
  auto second = full.find("x-dup: 2\r\n");
  ASSERT_NE(first, std::string_view::npos);
  ASSERT_NE(second, std::string_view::npos);
  EXPECT_LT(first, second);
}

namespace {

enum class CapturedKind : std::uint8_t { String, VectorChar, VectorByte, CharBuffer, BytesBuffer, Static };

constexpr CapturedKind kCapturedKinds[]{
    CapturedKind::String,     CapturedKind::VectorChar,  CapturedKind::VectorByte,
    CapturedKind::CharBuffer, CapturedKind::BytesBuffer, CapturedKind::Static,
};

// Sets 'content' as a captured body of the given kind (referenced for Static: it must outlive 'resp').
void SetCapturedBody(HttpResponse& resp, CapturedKind kind, std::string_view content, std::string_view contentType) {
  switch (kind) {
    case CapturedKind::String:
      resp.body(std::string(content), contentType);
      break;
    case CapturedKind::VectorChar:
      resp.body(std::vector<char>(content.begin(), content.end()), contentType);
      break;
    case CapturedKind::VectorByte: {
      std::vector<std::byte> vec(content.size());
      std::ranges::copy(content, reinterpret_cast<char*>(vec.data()));
      resp.body(std::move(vec), contentType);
      break;
    }
    case CapturedKind::CharBuffer: {
      auto buf = std::make_unique<char[]>(content.size());
      std::ranges::copy(content, buf.get());
      resp.body(std::move(buf), content.size(), contentType);
      break;
    }
    case CapturedKind::BytesBuffer: {
      auto buf = std::make_unique<std::byte[]>(content.size());
      std::ranges::copy(content, reinterpret_cast<char*>(buf.get()));
      resp.body(std::move(buf), content.size(), contentType);
      break;
    }
    case CapturedKind::Static:
      resp.bodyStatic(content, contentType);
      break;
  }
}

// The first append of one byte makes the Content-Length value one digit longer.
constexpr std::string_view kCapturedContent = "123456789";

// The kinds of owned bodies that the constructors capture (all but Static).
constexpr CapturedKind kOwnedCapturedKinds[]{
    CapturedKind::String,     CapturedKind::VectorChar,  CapturedKind::VectorByte,
    CapturedKind::CharBuffer, CapturedKind::BytesBuffer,
};

// Constructs a response capturing 'content' as an owned body of the given kind (not Static).
HttpResponse MakeCapturedResponse(CapturedKind kind, http::StatusCode code, std::string_view content,
                                  std::string_view contentType) {
  if (kind == CapturedKind::String) {
    return {code, std::string(content), contentType};
  }
  if (kind == CapturedKind::VectorChar) {
    return {code, std::vector<char>(content.begin(), content.end()), contentType};
  }
  if (kind == CapturedKind::VectorByte) {
    std::vector<std::byte> vec(content.size());
    std::ranges::copy(content, reinterpret_cast<char*>(vec.data()));
    return {code, std::move(vec), contentType};
  }
  if (kind == CapturedKind::CharBuffer) {
    auto buf = std::make_unique<char[]>(content.size());
    std::ranges::copy(content, buf.get());
    return {code, std::move(buf), content.size(), contentType};
  }
  EXPECT_EQ(kind, CapturedKind::BytesBuffer);
  auto buf = std::make_unique<std::byte[]>(content.size());
  std::ranges::copy(content, reinterpret_cast<char*>(buf.get()));
  return {code, std::move(buf), content.size(), contentType};
}

}  // namespace

TEST_F(HttpResponseTest, ConstructorsCaptureOwnedBodiesLikeBodySetters) {
  std::string largeContent(1UL << 20U, '\0');
  for (std::size_t pos = 0; pos < largeContent.size(); ++pos) {
    largeContent[pos] = static_cast<char>('a' + (pos % 26U));
  }
  for (std::string_view content : {kCapturedContent, std::string_view(largeContent)}) {
    for (CapturedKind kind : kOwnedCapturedKinds) {
      SCOPED_TRACE(static_cast<int>(kind));
      HttpResponse resp = MakeCapturedResponse(kind, http::StatusCodeCreated, content, " text/captured ");
      HttpResponse expected(http::StatusCodeCreated);
      SetCapturedBody(expected, kind, content, "text/captured");

      EXPECT_EQ(resp.status(), http::StatusCodeCreated);
      EXPECT_TRUE(resp.hasBodyCaptured());
      EXPECT_FALSE(resp.hasBodyInlined());
      EXPECT_EQ(resp.bodyInMemory(), content);
      EXPECT_EQ(resp.bodyLength(), content.size());
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/captured");
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(content.size()));
      EXPECT_EQ(resp.headersFlatView(), expected.headersFlatView());
      EXPECT_EQ(resp.headSize(), expected.headSize());

      EXPECT_EQ(concatenated(std::move(resp)), concatenated(std::move(expected)));
    }
  }
}

TEST_F(HttpResponseTest, ConstructorsCaptureOwnedBodiesWithoutCopy) {
  static constexpr std::size_t kSize = 1024;

  std::string str(kSize, 's');
  const char* pStr = str.data();
  HttpResponse fromString{std::move(str)};
  EXPECT_EQ(fromString.status(), http::StatusCodeOK);
  EXPECT_TRUE(fromString.bodyInMemory().data() == pStr);

  std::vector<char> vecChar(kSize, 'v');
  const char* pVecChar = vecChar.data();
  HttpResponse fromVectorChar(http::StatusCodeAccepted, std::move(vecChar));
  EXPECT_EQ(fromVectorChar.status(), http::StatusCodeAccepted);
  EXPECT_TRUE(fromVectorChar.bodyInMemory().data() == pVecChar);

  std::vector<std::byte> vecByte(kSize, std::byte{'b'});
  const auto* pVecByte = reinterpret_cast<const char*>(vecByte.data());
  HttpResponse fromVectorByte{std::move(vecByte)};
  EXPECT_TRUE(fromVectorByte.bodyInMemory().data() == pVecByte);

  auto charBuf = std::make_unique<char[]>(kSize);
  const char* pCharBuf = charBuf.get();
  HttpResponse fromCharBuf(http::StatusCodeAccepted, std::move(charBuf), kSize);
  EXPECT_TRUE(fromCharBuf.bodyInMemory().data() == pCharBuf);

  auto bytesBuf = std::make_unique<std::byte[]>(kSize);
  const auto* pBytesBuf = reinterpret_cast<const char*>(bytesBuf.get());
  HttpResponse fromBytesBuf(std::move(bytesBuf), kSize);
  EXPECT_TRUE(fromBytesBuf.bodyInMemory().data() == pBytesBuf);

  // An lvalue std::string is not captured: it is copied (as a std::string_view) and left untouched.
  const std::string lvalue(kSize, 'l');
  HttpResponse fromLvalue(http::StatusCodeOK, lvalue);
  EXPECT_TRUE(fromLvalue.hasBodyInlined());
  EXPECT_NE(fromLvalue.bodyInMemory().data(), lvalue.data());
  EXPECT_EQ(fromLvalue.bodyInMemory(), lvalue);
}

TEST_F(HttpResponseTest, ConstructorsCapturingOwnedBodiesDefaultContentTypes) {
  EXPECT_EQ(HttpResponse(std::string("text")).headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
  EXPECT_EQ(HttpResponse(std::vector<char>{'a'}).headerValueOrEmpty(http::ContentType),
            http::ContentTypeApplicationOctetStream);
  EXPECT_EQ(HttpResponse(std::vector<std::byte>{std::byte{'a'}}).headerValueOrEmpty(http::ContentType),
            http::ContentTypeApplicationOctetStream);
  EXPECT_EQ(HttpResponse(std::make_unique<char[]>(1), 1).headerValueOrEmpty(http::ContentType),
            http::ContentTypeApplicationOctetStream);
  EXPECT_EQ(HttpResponse(std::make_unique<std::byte[]>(1), 1).headerValueOrEmpty(http::ContentType),
            http::ContentTypeApplicationOctetStream);

  EXPECT_EQ(HttpResponse(http::StatusCodeAccepted, std::string("text")).headerValueOrEmpty(http::ContentType),
            http::ContentTypeTextPlain);
  EXPECT_EQ(HttpResponse(http::StatusCodeAccepted, std::vector<char>{'a'}).headerValueOrEmpty(http::ContentType),
            http::ContentTypeApplicationOctetStream);
  EXPECT_EQ(HttpResponse(http::StatusCodeAccepted, std::vector<std::byte>{std::byte{'a'}})
                .headerValueOrEmpty(http::ContentType),
            http::ContentTypeApplicationOctetStream);
  EXPECT_EQ(
      HttpResponse(http::StatusCodeAccepted, std::make_unique<char[]>(1), 1).headerValueOrEmpty(http::ContentType),
      http::ContentTypeApplicationOctetStream);
  EXPECT_EQ(
      HttpResponse(http::StatusCodeAccepted, std::make_unique<std::byte[]>(1), 1).headerValueOrEmpty(http::ContentType),
      http::ContentTypeApplicationOctetStream);
}

TEST_F(HttpResponseTest, ConstructorsCapturingEmptyOwnedBodiesHaveNoBody) {
  for (CapturedKind kind : kOwnedCapturedKinds) {
    SCOPED_TRACE(static_cast<int>(kind));
    // The content type of an empty body is not checked, as with the body setters.
    HttpResponse resp = MakeCapturedResponse(kind, http::StatusCodeNoContent, "", "");
    EXPECT_EQ(resp.status(), http::StatusCodeNoContent);
    EXPECT_FALSE(resp.hasBody());
    EXPECT_FALSE(resp.hasHeader(http::ContentType));
    EXPECT_FALSE(resp.hasHeader(http::ContentLength));
    EXPECT_EQ(resp.sizeInMemory(), resp.headSize());

    EXPECT_EQ(concatenated(std::move(resp)), concatenated(HttpResponse(http::StatusCodeNoContent)));
  }
}

TEST_F(HttpResponseTest, ConstructorsCapturingOwnedBodiesRejectInvalidContentType) {
  for (CapturedKind kind : kOwnedCapturedKinds) {
    SCOPED_TRACE(static_cast<int>(kind));
    EXPECT_THROW(MakeCapturedResponse(kind, http::StatusCodeOK, kCapturedContent, ""), std::invalid_argument);
    EXPECT_THROW(MakeCapturedResponse(kind, http::StatusCodeOK, kCapturedContent, "text/plain\r\nx-injected: 1"),
                 std::invalid_argument);
  }
  EXPECT_THROW(HttpResponse(42, std::string(kCapturedContent)), std::invalid_argument);
}

TEST_F(HttpResponseTest, ConstructorsFromCStringAndBytesSpanCopyTheBody) {
  const char* body = "Hello";
  HttpResponse fromCString(body);
  EXPECT_TRUE(fromCString.hasBodyInlined());
  EXPECT_EQ(fromCString.bodyInMemory(), "Hello");
  EXPECT_EQ(fromCString.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);

  const char* nullBody = nullptr;
  HttpResponse fromNullCString(http::StatusCodeAccepted, nullBody);
  EXPECT_EQ(fromNullCString.status(), http::StatusCodeAccepted);
  EXPECT_FALSE(fromNullCString.hasBody());

  static constexpr std::byte kBytes[]{std::byte{'H'}, std::byte{'i'}};
  HttpResponse fromBytes(http::StatusCodePartialContent, std::span<const std::byte>(kBytes), "application/x-bytes");
  EXPECT_EQ(fromBytes.status(), http::StatusCodePartialContent);
  EXPECT_TRUE(fromBytes.hasBodyInlined());
  EXPECT_EQ(fromBytes.bodyInMemory(), "Hi");
  EXPECT_EQ(fromBytes.headerValueOrEmpty(http::ContentType), "application/x-bytes");
}

TEST_F(HttpResponseTest, PreparedConstructorCapturingBodyMatchesBodySetter) {
  const std::string largeBody(256UL * 1024UL, 'L');
  const std::string_view bodies[]{"", kCapturedContent, largeBody};

  PreparedOptions withGlobalHeaders;
  withGlobalHeaders.gh.append("server: aeronet");
  withGlobalHeaders.gh.append("x-global: 1");
  PreparedOptions head;
  head.head = true;
  PreparedOptions noContentLength;
  noContentLength.sendContentLengthHeader = false;
  const PreparedOptions* allOpts[]{&withGlobalHeaders, &head, &noContentLength};

  for (const PreparedOptions* pOpts : allOpts) {
    for (std::string_view body : bodies) {
      SCOPED_TRACE(body.size());
      HttpResponse resp = makePreparedCaptured(*pOpts, http::StatusCodeOK, std::string(body));
      HttpResponse expected = makePrepared(*pOpts, http::StatusCodeOK);
      expected.body(std::string(body));

      EXPECT_EQ(resp.headersFlatView(), expected.headersFlatView());
      EXPECT_EQ(resp.hasBody(), expected.hasBody());
      EXPECT_EQ(resp.hasBodyCaptured(), expected.hasBodyCaptured());
      EXPECT_EQ(resp.bodyLength(), expected.bodyLength());
      EXPECT_EQ(resp.bodyInMemory(), expected.bodyInMemory());

      if (pOpts->sendContentLengthHeader) {  // otherwise an HTTP/2 response, not finalized for HTTP/1
        EXPECT_EQ(concatenated(std::move(resp), pOpts->gh, pOpts->head),
                  concatenated(std::move(expected), pOpts->gh, pOpts->head));
      }
    }
  }
}

TEST_F(HttpResponseTest, PreparedConstructorCapturingBodyReservesAdditionalCapacityForHeaders) {
  static constexpr LowerAsciiKey kHeader = "x-after-body";
  const std::string headerValue(200, 'v');
  PreparedOptions opts;
  opts.gh.append("server: aeronet");
  HttpResponse resp = makePreparedCaptured(opts, http::StatusCodeOK, std::string(kCapturedContent),
                                           http::HeaderSize(kHeader.size(), headerValue.size()));
  const std::size_t capacity = resp.capacityInlined();

  // The embedded payload is moved out and back around the head growth, without reallocating the buffer.
  resp.headerAddLine(kHeader, headerValue);
  EXPECT_EQ(resp.capacityInlined(), capacity);
  EXPECT_EQ(resp.headerValueOrEmpty(kHeader), headerValue);
  EXPECT_TRUE(resp.hasBodyCaptured());
  EXPECT_EQ(resp.bodyInMemory(), kCapturedContent);
  EXPECT_TRUE(resp.headersFlatView().ends_with("content-length: 9\r\n"));
}

TEST_F(HttpResponseTest, HeaderAddLineAroundInlineBodyKeepsBodyHeadersLast) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-first", "1");
  resp.body("hello");
  // Added once the body is set: inserted before its Content-Type and Content-Length.
  resp.headerAddLine("x-second", "22");
  resp.headerAddLine("x-empty", "");

  EXPECT_EQ(resp.headersFlatView(),
            "x-first: 1\r\nx-second: 22\r\nx-empty: \r\ncontent-type: text/plain\r\ncontent-length: 5\r\n");
  EXPECT_EQ(resp.bodyInMemory(), "hello");
}

TEST_F(HttpResponseTest, ConstructorCapturingBodyCanBeModifiedAfterwards) {
  HttpResponse resp(http::StatusCodeOK, std::string(kCapturedContent), "text/captured");
  resp.reason("Fine").headerAddLine("x-after", "body");
  resp.bodyAppend("0");
  resp.trailerAddLine("x-checksum", "abc");

  EXPECT_EQ(resp.reason(), "Fine");
  EXPECT_EQ(resp.headerValueOrEmpty("x-after"), "body");
  EXPECT_TRUE(resp.hasBodyCaptured());
  EXPECT_EQ(resp.bodyInMemory(), "1234567890");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "10");
  EXPECT_EQ(resp.trailerValueOrEmpty("x-checksum"), "abc");

  const HttpResponse copy = resp;
  EXPECT_EQ(copy.bodyInMemory(), resp.bodyInMemory());
  EXPECT_EQ(copy.headersFlatView(), resp.headersFlatView());
}

TEST_F(HttpResponseTest, BodyInlineAppendToCapturedBody) {
  static constexpr std::size_t kChunkSize = 64UL * 1024UL;
  for (CapturedKind kind : kCapturedKinds) {
    SCOPED_TRACE(static_cast<int>(kind));
    HttpResponse resp(http::StatusCodeOK);
    SetCapturedBody(resp, kind, kCapturedContent, "text/captured");
    std::string expected(kCapturedContent);

    resp.bodyInlineAppend(16U, [](char* out) {
      *out = '0';
      return std::size_t{1};
    });
    expected += '0';
    EXPECT_TRUE(resp.hasBodyCaptured());
    EXPECT_EQ(resp.bodyInMemory(), expected);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "10");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/captured");

    // Nothing written, but the given content type replaces the current one
    resp.bodyInlineAppend(16U, [](std::byte*) { return std::size_t{0}; }, " text/appended ");
    EXPECT_EQ(resp.bodyInMemory(), expected);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "10");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/appended");

    // Room for many more bytes than written: the Content-Length value shrinks back
    resp.bodyInlineAppend(1000U, [](std::byte* out) {
      std::ranges::fill_n(out, 5, std::byte{'B'});
      return std::size_t{5};
    });
    expected += "BBBBB";
    EXPECT_EQ(resp.bodyInMemory(), expected);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "15");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/appended");

    // Large data, in several calls
    for (char ch = 'a'; ch <= 'p'; ++ch) {
      resp.bodyInlineAppend(kChunkSize, [ch](char* out) {
        std::ranges::fill_n(out, kChunkSize - 1U, ch);
        return kChunkSize - 1U;
      });
      expected.append(kChunkSize - 1U, ch);
    }
    EXPECT_EQ(resp.bodyInMemory(), expected);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(expected.size()));

    const std::string full = concatenated(std::move(resp));
    EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/appended")));
    EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(expected.size()))));
    EXPECT_TRUE(full.ends_with(std::string(http::DoubleCRLF) + expected));
  }
}

TEST_F(HttpResponseTest, BodyInlineAppendToCapturedBodyRvalue) {
  auto resp = HttpResponse(http::StatusCodeOK)
                  .body(std::string("captured"), "text/captured")
                  .bodyInlineAppend(4U, [](char* out) {
                    std::ranges::copy(std::string_view("-abc"), out);
                    return std::size_t{4};
                  });
  EXPECT_EQ(resp.bodyInMemory(), "captured-abc");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "12");
}

TEST_F(HttpResponseTest, BodyInlineAppendToCapturedStringOrVectorKeepsItsBuffer) {
  for (bool vector : {false, true}) {
    HttpResponse resp(http::StatusCodeOK);
    [[maybe_unused]] const char* data;
    if (vector) {
      std::vector<char> body(64, 'x');
      body.reserve(1024);
      data = body.data();
      resp.body(std::move(body), "text/plain");
    } else {
      std::string body(64, 'x');
      body.reserve(1024);
      data = body.data();
      resp.body(std::move(body), "text/plain");
    }

    resp.bodyInlineAppend(128U, [](char* out) {
      std::ranges::fill_n(out, 100, 'y');
      return std::size_t{100};
    });

#ifndef AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS
    // Written in place in the captured buffer: no copy of the captured data (the additional memory checks move a
    // growing std::string or vector to a new buffer on purpose, to expose dangling pointers)
    EXPECT_TRUE(resp.bodyInMemory().data() == data);
#endif
    EXPECT_EQ(resp.bodyInMemory(), std::string(64, 'x') + std::string(100, 'y'));
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "164");
  }
}

TEST_F(HttpResponseTest, BodyInlineAppendToCapturedBodyThrowingWriterLeavesItUnchanged) {
  for (CapturedKind kind : kCapturedKinds) {
    SCOPED_TRACE(static_cast<int>(kind));
    HttpResponse resp(http::StatusCodeOK);
    SetCapturedBody(resp, kind, kCapturedContent, "text/captured");

    EXPECT_THROW(resp.bodyInlineAppend(
                     8U,
                     [](char* out) -> std::size_t {
                       std::ranges::fill_n(out, 8, 'X');
                       throw std::runtime_error("writer failure");
                     },
                     "text/other"),
                 std::runtime_error);
    EXPECT_EQ(resp.bodyInMemory(), kCapturedContent);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "9");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/captured");

    resp.bodyInlineAppend(1U, [](char* out) {
      *out = '0';
      return std::size_t{1};
    });
    EXPECT_EQ(resp.bodyInMemory(), "1234567890");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "10");
  }
}

TEST_F(HttpResponseTest, BodyInlineAppendToCapturedBodyAfterTrailersShouldThrow) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::string{"some body"}, "text/captured");
  resp.trailerAddLine("x-trailer", "value");
  EXPECT_THROW(resp.bodyInlineAppend(16U, kAppendZeroOrOneA), std::logic_error);
  EXPECT_THROW(resp.bodyInlineAppend(1U, kAppendZeroOrOneABytes), std::logic_error);
  EXPECT_EQ(resp.bodyInMemory(), "some body");
}

TEST_F(HttpResponseTest, BodyInlineAppendToCapturedBodyInvalidContentTypeShouldThrow) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::string{"some body"}, "text/captured");
  EXPECT_THROW(resp.bodyInlineAppend(16U, kAppendZeroOrOneA, "\x7F"), std::invalid_argument);
  EXPECT_EQ(resp.bodyInMemory(), "some body");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/captured");
}

TEST_F(HttpResponseTest, BodyInlineAppendToFileShouldThrow) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "data");
  HttpResponse resp(http::StatusCodeOK);
  resp.file(File(tmp.filePath().string()));

  EXPECT_THROW(resp.bodyInlineAppend(16U, kAppendZeroOrOneA), std::logic_error);
  EXPECT_THROW(resp.bodyInlineAppend(1U, kAppendZeroOrOneABytes), std::logic_error);
  EXPECT_TRUE(resp.hasBodyFile());
}

#ifdef AERONET_ENABLE_HTTP2
TEST_F(HttpResponseTest, BodyInlineAppendToCapturedBodyWithoutContentLengthHeader) {
  HttpResponse resp = makePrepared(PreparedOptions{.sendContentLengthHeader = false});
  resp.body(std::string("captured"), "text/captured");
  resp.bodyInlineAppend(
      16U,
      [](char* out) {
        std::ranges::copy(std::string_view("-abc"), out);
        return std::size_t{4};
      },
      "text/appended");
  EXPECT_EQ(resp.bodyInMemory(), "captured-abc");
  EXPECT_FALSE(resp.headerValue(http::ContentLength));
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/appended");
}
#endif

TEST_F(HttpResponseTest, BodyInlineAppendToCapturedBodyReplacingDirectlyCompressedBody) {
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.bodyAppend(std::string(1024, 'C'), http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));

    resp.body(std::string(4096, 'D'));
    resp.bodyInlineAppend(16U, [](char* out) {
      std::ranges::fill_n(out, 16, 'E');
      return std::size_t{16};
    });

    // Captured bodies are compressed at finalization, not directly
    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
    EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
    EXPECT_EQ(resp.bodyInMemory(), std::string(4096, 'D') + std::string(16, 'E'));
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "4112");
  }
}

TEST_F(HttpResponseTest, AppendBodyInvalidContentTypeShouldThrow) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.bodyInlineAppend(16U, kAppendZeroOrOneA, "\x7F"), std::invalid_argument);
  EXPECT_THROW(resp.bodyInlineAppend(1U, kAppendZeroOrOneABytes, "\x7F"), std::invalid_argument);
}

TEST_F(HttpResponseTest, AppendBodyAfterFileCapturedIsLogicError) {
  HttpResponse resp(http::StatusCodeOK);
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "data");
  File file(tmp.filePath().string());

  resp.file(std::move(file));

  EXPECT_THROW(resp.bodyAppend("additional body"), std::logic_error);
}

TEST_F(HttpResponseTest, AppendBodyBytesSpan) {
  for (bool captured : {true, false}) {
    static constexpr std::byte vec[]{std::byte{'X'}, std::byte{'Y'}};
    HttpResponse resp(http::StatusCodeOK);
    if (captured) {
      resp.body(std::string{"XY"}, "text/initial");
    } else {
      resp.bodyAppend(std::span<const std::byte>(vec), "text/initial");
    }

    resp.bodyAppend(std::span<const std::byte>{}, "text/another");
    resp.bodyAppend(std::span<const std::byte>{vec}, "text/another2");
    EXPECT_EQ(resp.bodyInMemory(), "XYXY");
    EXPECT_EQ(resp.headerValue(http::ContentType), "text/another2");
    EXPECT_EQ(resp.headerValue(http::ContentLength), "4");

    while (resp.bodyInMemoryLength() != 10) {
      resp.bodyAppend(std::span<const std::byte>(vec));
    }
    std::string expected = "XYXYXYXYXY";
    EXPECT_EQ(resp.bodyInMemory(), expected);
    EXPECT_EQ(resp.headerValue(http::ContentLength), "10");

    auto bodyLen = resp.bodyInMemoryLength();
    EXPECT_EQ(bodyLen, 10U);
    while (resp.bodyInMemoryLength() < 1024UL) {
      resp.bodyAppend(std::span<const std::byte>(vec));
      bodyLen += std::size(vec);
      expected += "XY";
      EXPECT_EQ(resp.bodyInMemory(), expected);
      EXPECT_EQ(resp.bodyInMemoryLength(), bodyLen);

      char bodyLenStr[std::numeric_limits<decltype(bodyLen)>::digits10 + 1];
      const char* pEnd = std::to_chars(bodyLenStr, bodyLenStr + sizeof(bodyLenStr), bodyLen).ptr;
      EXPECT_EQ(resp.headerValue(http::ContentLength), std::string_view(bodyLenStr, pEnd));
    }
  }
}

TEST_F(HttpResponseTest, AppendBodyCStrRvalue) {
  auto resp =
      HttpResponse(http::StatusCodeOK).bodyAppend("Hello, C-String!").bodyAppend(static_cast<const char*>(nullptr));
  EXPECT_EQ(resp.bodyInMemory(), "Hello, C-String!");
}

TEST_F(HttpResponseTest, AppendBodyCapturedStringView) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::string{"captured body"}, "text/captured");

  resp.bodyAppend(std::string_view(" appended body"), "");
  EXPECT_EQ(resp.bodyInMemory(), "captured body appended body");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/captured");  // unchanged since contentType was empty

  resp.bodyAppend(std::string_view(" more"), "text/appended");
  EXPECT_EQ(resp.bodyInMemory(), "captured body appended body more");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/appended");
}

TEST_F(HttpResponseTest, AppendBodyFromEmpty) {
  HttpResponse resp(http::StatusCodeOK);

  resp.bodyInlineAppend(16U, kAppendZeroOrOneA, "text/custom");
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_FALSE(resp.hasBody());
  EXPECT_FALSE(resp.hasHeader(http::ContentType));
  EXPECT_FALSE(resp.hasHeader(http::ContentLength));

  resp.bodyInlineAppend(16U, kAppendZeroOrOneA, "text/custom");
  EXPECT_EQ(resp.bodyInMemory(), "A");
  EXPECT_TRUE(resp.hasBody());
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/custom");
  EXPECT_EQ(resp.headerValue(http::ContentLength), "1");

  resp.bodyInlineAppend(16U, kAppendZeroOrOneABytes, "text/custom");
  EXPECT_EQ(resp.bodyInMemory(), "A");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/custom");
  EXPECT_EQ(resp.headerValue(http::ContentLength), "1");

  resp.bodyInlineAppend(16U, kAppendZeroOrOneABytes, "text/custom");
  EXPECT_EQ(resp.bodyInMemory(), "AA");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/custom");
  EXPECT_EQ(resp.headerValue(http::ContentLength), "2");

  resp.bodyInlineAppend(16U, kAppendZeroOrOneA);
  counter = 0;
  resp.bodyInlineAppend(16U, kAppendZeroOrOneABytes);
  counter = 0;
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/custom");
  EXPECT_EQ(resp.bodyInMemory(), "AA");
}

TEST_F(HttpResponseTest, AppendBodyFromNonEmpty) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body("initial body ");
  resp.bodyInlineAppend(16U, kAppendZeroOrOneA, "text/custom");
  resp.bodyInlineAppend(16U, kAppendZeroOrOneA, "text/custom");
  resp.bodyInlineAppend(16U, kAppendZeroOrOneABytes, "text/custom");
  resp.bodyInlineAppend(16U, kAppendZeroOrOneABytes, "text/custom");
  EXPECT_EQ(resp.bodyInMemory(), "initial body AA");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/custom");
}

TEST_F(HttpResponseTest, AppendBodyInlineCstr) {
  // c-string nullptr should be treated as empty (no change)
  HttpResponse resp(http::StatusCodeOK);
  resp.body("orig");
  resp.bodyAppend(static_cast<const char*>(nullptr));
  EXPECT_EQ(resp.bodyInMemory(), "orig");

  // c-string non-null
  resp = HttpResponse(http::StatusCodeOK);
  resp.bodyAppend("abc", "text/x-test");
  EXPECT_EQ(resp.bodyInMemory(), "abc");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/x-test");
}

TEST_F(HttpResponseTest, AppendBodyInlineStringView) {
  HttpResponse resp(http::StatusCodeOK);
  resp.bodyAppend(std::string_view("hello"));
  EXPECT_EQ(resp.bodyInMemory(), "hello");
  // Check content-length and content-type headers
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "5");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/plain");

  resp.bodyAppend(std::string_view(" world"), "text/greeting");
  EXPECT_EQ(resp.bodyInMemory(), "hello world");
  // Check content-length and content-type headers
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "11");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/greeting");
}

TEST_F(HttpResponseTest, AppendBodyMultipleFlavorsAndRvalueChaining) {
  // start with a body
  HttpResponse resp(http::StatusCodeOK);
  resp.body("start ");

  // append with string_view
  resp.bodyAppend(std::string_view("middle "));

  // append with span
  static constexpr std::byte tail[]{std::byte{'t'}, std::byte{'e'}, std::byte{'r'}};
  resp.bodyAppend(std::span<const std::byte>(tail));

  EXPECT_EQ(resp.bodyInMemory(), "start middle ter");

  // rvalue chaining
  auto chained =
      HttpResponse(http::StatusCodeOK).bodyAppend(std::string_view("one")).bodyAppend(std::string_view("two"));
  EXPECT_EQ(chained.bodyInMemory(), "onetwo");
}

TEST_F(HttpResponseTest, AppendBodyRValue) {
  auto resp = HttpResponse{}
                  .bodyInlineAppend(16U, kAppendZeroOrOneA)
                  .bodyInlineAppend(16U, kAppendZeroOrOneA)
                  .bodyInlineAppend(16U, kAppendZeroOrOneABytes)
                  .bodyInlineAppend(16U, kAppendZeroOrOneABytes);
  EXPECT_EQ(resp.bodyInMemory(), "AA");
}

TEST_F(HttpResponseTest, AppendBodyRvalueSpanBytesContentType) {
  static constexpr std::byte vec[]{std::byte{'A'}, std::byte{'B'}, std::byte{'C'}};
  auto resp = HttpResponse(http::StatusCodeOK)
                  .bodyAppend(std::span<const std::byte>(vec))
                  .bodyAppend(std::span<const std::byte>(vec), "text/type")
                  .bodyAppend(std::span<const std::byte>{}, "some/type")
                  .bodyAppend(std::span<const std::byte>{});
  EXPECT_EQ(resp.bodyInMemory(), "ABCABC");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/type");
}

TEST_F(HttpResponseTest, AppendBodyRvalueSpanBytesDefaultContentType) {
  static constexpr std::byte vec[]{std::byte{'A'}, std::byte{'B'}, std::byte{'C'}};
  auto resp = HttpResponse(http::StatusCodeOK).bodyAppend(std::span<const std::byte>(vec));
  EXPECT_EQ(resp.bodyInMemory(), "ABC");
  EXPECT_EQ(resp.headerValue(http::ContentType), "application/octet-stream");
}

#ifdef AERONET_ENABLE_HTTP2
TEST_F(HttpResponseTest, AppendBodyWithoutContentLengthHeader) {
  HttpResponse resp = makePrepared(PreparedOptions{.sendContentLengthHeader = false});
  resp.body("payload");
  EXPECT_FALSE(resp.headerValue(http::ContentLength));
}

TEST_F(HttpResponseTest, AppendBodyWithoutContentLengthHeaderAutomaticCompression) {
  compressionConfig.minBytes = 1U;
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.sendContentLengthHeader = false, .expectedEncoding = enc})
                            .directCompressionMode(DirectCompressionMode::Auto);

    std::string totalBody;
    for (int i = 0; i < 100; ++i) {
      resp.bodyAppend("payload");
      totalBody += "payload";
    }

    // should finalize inline body
    resp.trailerAddLine("x-trailer", "trailer value");

    const auto decompressedBody = test::Decompress(enc, resp.bodyInMemory());

    EXPECT_FALSE(resp.hasHeader(http::ContentLength));
    EXPECT_TRUE(resp.trailersFlatView().contains("x-trailer:"));
    EXPECT_TRUE(resp.hasHeader(http::ContentType));
    EXPECT_EQ(totalBody, std::string_view(decompressedBody));
  }
}

TEST_F(HttpResponseTest, HeaderAddedWhileDirectCompressionHasNoOutputYetKeepsBodyHeadersLast) {
  static constexpr std::string_view kBody = "hello hello hello";
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.directCompressionMode(DirectCompressionMode::On);
    // Some encoders (brotli, zstd) buffer such a small input: nothing is written yet in the body.
    resp.body(kBody, http::ContentTypeTextPlain);
    ASSERT_TRUE(IsAutomaticDirectCompression(resp));

    resp.headerAddLine("x-custom", "value");
    FinalizeCompressedBody(resp);

    const std::string_view headers = resp.headersFlatView();
    EXPECT_LT(headers.find("x-custom"), headers.find(http::ContentType));
    EXPECT_EQ(resp.headerValueOrEmpty("x-custom"), "value");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(resp.bodyInMemoryLength()));
    EXPECT_EQ(std::string_view(test::Decompress(enc, resp.bodyInMemory())), kBody);
  }
}
#endif

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
// The body headers exist as soon as direct compression starts, even when the encoder (brotli, zstd) has not written any
// byte of such a small body yet: Content-Encoding is frozen and Content-Type / Content-Length cannot be removed.
TEST_F(HttpResponseTest, BodyHeadersAreProtectedWhileDirectCompressionHasNoOutputYet) {
  static constexpr std::string_view kBody = "hello hello hello";
  for (Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.directCompressionMode(DirectCompressionMode::On);
    resp.body(kBody, http::ContentTypeTextPlain);
    ASSERT_TRUE(IsAutomaticDirectCompression(resp));

    EXPECT_THROW(resp.header(http::ContentEncoding, "identity"), std::logic_error);
    EXPECT_THROW(resp.headerAddLine(http::ContentEncoding, "identity"), std::logic_error);
    EXPECT_THROW(resp.headerAppendValue(http::ContentEncoding, "identity"), std::logic_error);
    EXPECT_THROW(resp.headerRemoveLine(http::ContentEncoding), std::logic_error);
    EXPECT_THROW(resp.headerRemoveValue(http::ContentEncoding, GetEncodingStr(enc)), std::logic_error);
    resp.headerRemoveLine(http::ContentType);
    resp.headerRemoveLine(http::ContentLength);
    resp.headerRemoveValue(http::ContentType, http::ContentTypeTextPlain);
    FinalizeCompressedBody(resp);

    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(resp.bodyInMemoryLength()));
    EXPECT_EQ(std::string_view(test::Decompress(enc, resp.bodyInMemory())), kBody);
  }
}

// Removing the whole user Content-Encoding value with headerRemoveValue() lets aeronet compress the body again, as
// headerRemoveLine() does. Removing only one of its values keeps the body user-encoded.
TEST_F(HttpResponseTest, HeaderRemoveValueOfWholeContentEncodingReenablesDirectCompression) {
  static constexpr std::string_view kBody = "hello hello hello";
  for (Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.directCompressionMode(DirectCompressionMode::On);
    resp.headerAddLine(http::ContentEncoding, "custom, other");
    resp.headerRemoveValue(http::ContentEncoding, "custom");
    resp.headerRemoveValue(http::ContentEncoding, "other");
    EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));
    resp.body(kBody, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));

    HttpResponse partial = makePrepared(PreparedOptions{.expectedEncoding = enc});
    partial.directCompressionMode(DirectCompressionMode::On);
    partial.headerAddLine(http::ContentEncoding, "custom, other");
    partial.headerRemoveValue(http::ContentEncoding, "custom");
    partial.body(kBody, http::ContentTypeTextPlain);
    EXPECT_FALSE(IsAutomaticDirectCompression(partial));
    EXPECT_EQ(partial.headerValueOrEmpty(http::ContentEncoding), "other");
    EXPECT_EQ(partial.bodyInMemory(), kBody);
  }
}

// Aeronet compresses the body again only once no user Content-Encoding line is left.
TEST_F(HttpResponseTest, RemovingOneOfSeveralContentEncodingLinesKeepsCompressionDisabled) {
  using Remover = void (*)(HttpResponse&, std::string_view);
  static constexpr Remover kRemovers[]{
      [](HttpResponse& resp, std::string_view) { resp.headerRemoveLine(http::ContentEncoding); },
      [](HttpResponse& resp, std::string_view value) { resp.headerRemoveValue(http::ContentEncoding, value); },
  };
  const std::string body(4096, 'a');
  for (Encoding enc : test::SupportedEncodings()) {
    for (const Remover remove : kRemovers) {
      SCOPED_TRACE(std::string(GetEncodingStr(enc)) + (remove == kRemovers[0] ? " line" : " value"));
      HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
      resp.directCompressionMode(DirectCompressionMode::On);
      resp.headerAddLine(http::ContentEncoding, "aa")
          .headerAddLine("x-a", "1")
          .headerAddLine(http::ContentEncoding, "bb");
      remove(resp, "bb");
      EXPECT_TRUE(resp.hasContentEncoding());

      HttpResponse none = resp;
      remove(none, "aa");
      EXPECT_FALSE(none.hasContentEncoding());
      none.body(std::string_view(body), http::ContentTypeTextPlain);
      EXPECT_TRUE(IsAutomaticDirectCompression(none));
      EXPECT_EQ(none.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));

      // Neither a captured body, compressed when the response is finalized, nor an inline one.
      HttpResponse captured = resp;
      captured.body(std::string(body), http::ContentTypeTextPlain);
      EXPECT_EQ(HttpCodec::TryCompressBody(compressionState, enc, captured), CompressResponseResult::Uncompressed);
      resp.body(std::string_view(body), http::ContentTypeTextPlain);
      EXPECT_FALSE(IsAutomaticDirectCompression(resp));
      for (const HttpResponse* pResp : {&captured, &resp}) {
        EXPECT_EQ(pResp->headerValueOrEmpty(http::ContentEncoding), "aa");
        EXPECT_EQ(CountSubstr(pResp->headersFlatView(), http::ContentEncoding), 1U) << pResp->headersFlatView();
        EXPECT_EQ(pResp->bodyInMemory(), body);
      }
    }
  }
}

// The Content-Encoding lines describe the removed body: none is left next to the one of the next body.
TEST_F(HttpResponseTest, RemovingTheBodyRemovesEveryContentEncodingLine) {
  static constexpr std::string_view kBody = "hello hello hello";
  for (Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.directCompressionMode(DirectCompressionMode::On);
    resp.headerAddLine(http::ContentEncoding, "aa")
        .headerAddLine("x-a", "1")
        .headerAddLine(http::ContentEncoding, "bb");
    resp.body(kBody, http::ContentTypeTextPlain);
    EXPECT_EQ(resp.bodyInMemory(), kBody);

    resp.body("");
    EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));
    EXPECT_FALSE(resp.hasContentEncoding());
    EXPECT_EQ(resp.headerValueOrEmpty("x-a"), "1");

    resp.body(kBody, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::ContentEncoding), 1U) << resp.headersFlatView();
  }
}
#endif

// headerAppendValue() and headerRemoveValue() follow the same rules as the other header methods for the headers managed
// with the body.
TEST_F(HttpResponseTest, HeaderValueMethodsCannotChangeContentTypeAndLength) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-a", "1");
  resp.body("hello");

  EXPECT_THROW(resp.headerAppendValue(http::ContentLength, "6"), std::invalid_argument);
  EXPECT_THROW(resp.headerAppendValue(http::ContentType, "x/y"), std::invalid_argument);
  // Even with a value they already have.
  EXPECT_THROW(resp.headerAppendValueIfAbsent(http::ContentLength, "5"), std::invalid_argument);
  EXPECT_THROW(resp.headerAppendValueIfAbsent(http::ContentType, http::ContentTypeTextPlain), std::invalid_argument);
  resp.headerRemoveValue(http::ContentType, http::ContentTypeTextPlain);
  resp.headerRemoveValue(http::ContentLength, "5");
  resp.headerAddLine("x-b", "2");

  EXPECT_EQ(resp.headerValueOrEmpty("x-a"), "1");
  EXPECT_EQ(resp.headerValueOrEmpty("x-b"), "2");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "5");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.contains("x-b: 2\r\ncontent-type: text/plain\r\ncontent-length: 5\r\n")) << full;
  EXPECT_TRUE(full.ends_with("\r\n\r\nhello")) << full;
}

TEST_F(HttpResponseTest, HeaderValueMethodsCannotChangeContentEncodingWithBody) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine(http::ContentEncoding, "gzip");
  resp.body(std::string("captured"));

  EXPECT_THROW(resp.headerAppendValue(http::ContentEncoding, "br"), std::logic_error);
  EXPECT_THROW(resp.headerAppendValueIfAbsent(http::ContentEncoding, "gzip"), std::logic_error);
  EXPECT_THROW(resp.headerRemoveValue(http::ContentEncoding, "gzip"), std::logic_error);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), "gzip");
  EXPECT_EQ(resp.bodyInMemory(), "captured");
}

// Removing or inline-replacing a captured or file body also removes the user Content-Encoding header, after the
// Content-Type line is already gone while the payload is still attached.
TEST_F(HttpResponseTest, UserContentEncodingIsRemovedWithCapturedOrFileBody) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "file-data");
  for (const bool fileBody : {false, true}) {
    SCOPED_TRACE(fileBody);
    const auto makeResponse = [&] {
      HttpResponse resp(http::StatusCodeOK);
      resp.headerAddLine(http::ContentEncoding, "gzip");
      if (fileBody) {
        resp.file(File(tmp.filePath().string()));
      } else {
        resp.body(std::string(100, 'x'));
      }
      return resp;
    };

    HttpResponse removed = makeResponse();
    removed.body("");
    EXPECT_FALSE(removed.hasBody());
    EXPECT_FALSE(removed.hasHeader(http::ContentType));
    EXPECT_FALSE(removed.hasHeader(http::ContentLength));
    EXPECT_FALSE(removed.hasHeader(http::ContentEncoding));

    HttpResponse replaced = makeResponse();
    replaced.bodyInlineSet(4, [](char* buf) {
      static constexpr std::string_view kInline = "abcd";
      std::memcpy(buf, kInline.data(), kInline.size());
      return kInline.size();
    });
    EXPECT_EQ(replaced.bodyInMemory(), "abcd");
    EXPECT_EQ(replaced.headerValueOrEmpty(http::ContentLength), "4");
    EXPECT_FALSE(replaced.hasHeader(http::ContentEncoding));
  }
}

// Every body setter accepts a content type as short as "a/b" (the shortest RFC 9110 media type) and keeps the other
// headers intact, and rejects a shorter one: the Content-Type line is located assuming this minimum value length.
TEST_F(HttpResponseTest, ShortContentTypesKeepHeadersIntact) {
  static constexpr auto kWriteHello = [](char* buf) {
    static constexpr std::string_view kHello = "hello";
    std::memcpy(buf, kHello.data(), kHello.size());
    return kHello.size();
  };
  using Setter = std::function<void(HttpResponse&, std::string_view)>;
  const Setter setters[]{
      [](HttpResponse& resp, std::string_view contentType) { resp.body("hello", contentType); },
      [](HttpResponse& resp, std::string_view contentType) { resp.bodyAppend("hello", contentType); },
      [](HttpResponse& resp, std::string_view contentType) {
        resp.body("hel");
        resp.bodyAppend("lo", contentType);
      },
      [](HttpResponse& resp, std::string_view contentType) { resp.bodyInlineSet(5, kWriteHello, contentType); },
      [](HttpResponse& resp, std::string_view contentType) { resp.bodyInlineAppend(5, kWriteHello, contentType); },
  };
  for (std::size_t setterPos = 0; setterPos < std::size(setters); ++setterPos) {
    for (const std::string_view tooShortContentType : {"x", "ab"}) {
      SCOPED_TRACE(std::string(tooShortContentType) + " setter #" + std::to_string(setterPos));
      HttpResponse resp(http::StatusCodeOK);
      resp.headerAddLine("x-a", "1");
      EXPECT_THROW(setters[setterPos](resp, tooShortContentType), std::invalid_argument);
      EXPECT_EQ(resp.headerValueOrEmpty("x-a"), "1");
      EXPECT_NE(resp.headerValueOrEmpty(http::ContentType), tooShortContentType);
    }
    {
      static constexpr std::string_view contentType = "a/b";
      SCOPED_TRACE("setter #" + std::to_string(setterPos));
      HttpResponse resp(http::StatusCodeOK);
      resp.headerAddLine("x-a", "1");
      setters[setterPos](resp, contentType);
      resp.headerAddLine("x-b", "2");

      EXPECT_EQ(resp.headerValueOrEmpty("x-a"), "1");
      EXPECT_EQ(resp.headerValueOrEmpty("x-b"), "2");
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), contentType);
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "5");
      EXPECT_EQ(resp.bodyInMemory(), "hello");
      const std::string_view headers = resp.headersFlatView();
      EXPECT_LT(headers.find("x-b: 2"), headers.find(http::ContentType)) << headers;

      resp.body("other body", "text/html");
      EXPECT_EQ(resp.headerValueOrEmpty("x-a"), "1");
      EXPECT_EQ(resp.headerValueOrEmpty("x-b"), "2");
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/html");
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "10");
      EXPECT_EQ(resp.bodyInMemory(), "other body");
    }
  }
}

// A content type value may contain ':' (here in a multipart boundary): replacing it must not use a ':' of the value as
// the header separator.
TEST_F(HttpResponseTest, ContentTypeWithColonCanBeReplaced) {
  static constexpr std::string_view kColonContentType = "multipart/mixed; boundary=abc:defghijklmnop";
  using Replacer = std::function<void(HttpResponse&)>;
  const Replacer replacers[]{
      [](HttpResponse& resp) { resp.body("hello world", "text/html"); },
      [](HttpResponse& resp) { resp.bodyAppend(" world", "text/html"); },
      [](HttpResponse& resp) {
        resp.bodyInlineAppend(
            6,
            [](char* buf) {
              static constexpr std::string_view kWorld = " world";
              std::memcpy(buf, kWorld.data(), kWorld.size());
              return kWorld.size();
            },
            "text/html");
      },
  };
  for (std::size_t replacerPos = 0; replacerPos < std::size(replacers); ++replacerPos) {
    SCOPED_TRACE(replacerPos);
    HttpResponse resp(http::StatusCodeOK);
    resp.headerAddLine("x-a", "1");
    resp.body("hello", kColonContentType);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), kColonContentType);

    replacers[replacerPos](resp);
    EXPECT_EQ(resp.headerValueOrEmpty("x-a"), "1");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/html");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "11");
    EXPECT_EQ(resp.bodyInMemory(), "hello world");
  }
}

TEST_F(HttpResponseTest, AppendHeaderValueKeepsBodyIntact) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.header("x-trace", "alpha");
  resp.body("payload");
  EXPECT_TRUE(resp.headerValue(http::ContentLength));
  resp.headerAppendValue("x-trace", "beta");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.contains("x-trace: alpha, beta\r\n")) << full;
  EXPECT_TRUE(full.ends_with("payload")) << full;
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "7"))) << full;
}

TEST_F(HttpResponseTest, AppendToCapturedBody) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::string("Body"), "text/captured");
  resp.bodyAppend(" plus appended part");
  EXPECT_EQ(resp.bodyInMemory(), "Body plus appended part");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/captured");
  EXPECT_EQ(resp.headerValue(http::ContentLength), "23");
}

TEST_F(HttpResponseTest, AppendToInlineBodyFromEmptyShouldNotAddContentTypeIfNoDataWritten) {
  HttpResponse resp(http::StatusCodeOK);
  resp.bodyInlineAppend(16U, kAppendZeroOrOneA);
  counter = 0;
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_FALSE(resp.headerValue(http::ContentType));
  resp.bodyInlineAppend(16U, kAppendZeroOrOneABytes);
  counter = 0;
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_FALSE(resp.headerValue(http::ContentType));
}

TEST_F(HttpResponseTest, BodyAppendToCapturedBody) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::string{"captured"}, "text/captured");
  EXPECT_EQ(resp.bodyInMemory(), "captured");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "8");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/captured");

  resp.bodyAppend(" appended body", "");
  EXPECT_EQ(resp.bodyInMemory(), "captured appended body");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "22");           // updated content-length
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/captured");  // unchanged since contentType was empty

  resp.bodyAppend(" more", "text/more");
  EXPECT_EQ(resp.bodyInMemory(), "captured appended body more");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "27");       // updated content-length
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/more");  // changed since contentType was provided
}

TEST_F(HttpResponseTest, BodyFromConstructorAndNoContentLengthHeaderTest) {
  for (bool sendContentLengthHeader : {!http2Enabled(), true}) {
    HttpResponse resp = makePrepared(PreparedOptions{.sendContentLengthHeader = sendContentLengthHeader},
                                     http::StatusCodeOK, "some body", 0UL);

    EXPECT_EQ(resp.bodyInMemory(), "some body");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), sendContentLengthHeader ? "9" : "");

    resp.headerRemoveLine(http::ContentLength);  // should be no-op

    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), sendContentLengthHeader ? "9" : "");

    resp.bodyInlineAppend(16U, kAppendZeroOrOneA);
    resp.bodyInlineAppend(16U, kAppendZeroOrOneA);

    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), sendContentLengthHeader ? "10" : "");

    // clear body
    resp.body(std::string_view{});
    EXPECT_EQ(resp.bodyInMemory(), "");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "");

    resp.bodyInlineAppend(16U, kAppendZeroOrOneA);
    resp.bodyInlineAppend(16U, kAppendZeroOrOneA);

    EXPECT_EQ(resp.bodyInMemory(), "A");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), sendContentLengthHeader ? "1" : "");
  }
}

TEST_F(HttpResponseTest, BodyFromConstCharStar) {
  const char* bodyCStr = "Hello, C-String!";
  HttpResponse resp(http::StatusCodeOK);
  resp.body(bodyCStr);
  EXPECT_EQ(resp.bodyInMemory(), "Hello, C-String!");

  const char* nullPtr = nullptr;

  auto resp2 = HttpResponse(http::StatusCodeOK).body(nullPtr);
  EXPECT_EQ(resp2.bodyInMemory(), "");
}

TEST_F(HttpResponseTest, BodyFromSpanBytesRValue) {
  auto resp = HttpResponse(http::StatusCodeOK)
                  .body(std::span<const std::byte>(std::vector<std::byte>{
                      std::byte{'W'},
                      std::byte{'o'},
                      std::byte{'r'},
                      std::byte{'l'},
                      std::byte{'d'},
                  }));
  EXPECT_EQ(resp.bodyInMemory(), "World");
}

TEST_F(HttpResponseTest, BodyFromUniquePtr) {
  const auto makeBody = []<class CharT>(std::type_identity<CharT>, std::string_view text) {
    auto bodyPtr = std::make_unique<CharT[]>(text.size());
    std::ranges::transform(text, bodyPtr.get(), [](char ch) { return static_cast<CharT>(ch); });
    return bodyPtr;
  };
  static constexpr std::string_view kText = "UniquePtrBody";

  HttpResponse resp(http::StatusCodeOK);
  resp.body(makeBody(std::type_identity<char>{}, kText), kText.size());
  EXPECT_EQ(resp.bodyInMemory(), kText);
  resp.body(makeBody(std::type_identity<std::byte>{}, kText), kText.size());
  EXPECT_EQ(resp.bodyInMemory(), kText);

  auto rvalueChar = HttpResponse(http::StatusCodeOK).body(makeBody(std::type_identity<char>{}, kText), kText.size());
  EXPECT_EQ(rvalueChar.bodyInMemory(), kText);
  auto rvalueByte =
      HttpResponse(http::StatusCodeOK).body(makeBody(std::type_identity<std::byte>{}, kText), kText.size());
  EXPECT_EQ(rvalueByte.bodyInMemory(), kText);
}

TEST_F(HttpResponseTest, BodyFromVectorBytes) {
  std::vector<std::byte> bodyBytes = {
      std::byte{'B'}, std::byte{'y'}, std::byte{'t'}, std::byte{'e'}, std::byte{'s'},
  };
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::move(bodyBytes));
  EXPECT_EQ(resp.bodyInMemory(), "Bytes");

  resp = makePrepared(PreparedOptions{.head = true});
  resp.body(std::vector<std::byte>{
      std::byte{'B'},
      std::byte{'y'},
      std::byte{'t'},
      std::byte{'e'},
      std::byte{'s'},
  });
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_EQ(resp.bodyInMemoryLength(), 5UL);
}

TEST_F(HttpResponseTest, BodyFromVectorOverloads) {
  auto bytes = HttpResponse(http::StatusCodeOK).body(std::vector<std::byte>{std::byte{'R'}, std::byte{'V'}});
  EXPECT_EQ(bytes.bodyInMemory(), "RV");

  HttpResponse lvalue(http::StatusCodeOK);
  lvalue.body(std::vector<char>{'C', '+', '+'});
  EXPECT_EQ(lvalue.bodyInMemory(), "C++");

  auto rvalue = HttpResponse(http::StatusCodeOK).body(std::vector<char>{'R', 'V'});
  EXPECT_EQ(rvalue.bodyInMemory(), "RV");
}

TEST_F(HttpResponseTest, BodyStaticBytes) {
  static constexpr std::byte bodyBytes[]{
      std::byte{'S'}, std::byte{'t'}, std::byte{'a'}, std::byte{'t'}, std::byte{'i'}, std::byte{'c'},
  };
  HttpResponse resp(http::StatusCodeOK);
  resp.bodyStatic(std::span<const std::byte>(bodyBytes), "application/octet-stream");
  EXPECT_EQ(resp.bodyInMemory(), "Static");
  EXPECT_EQ(resp.headerValue(http::ContentType), "application/octet-stream");
  EXPECT_EQ(resp.headerValue(http::ContentLength), std::to_string(sizeof(bodyBytes)));

  resp = HttpResponse{}.bodyStatic(std::span<const std::byte>(bodyBytes), "application/data");
  EXPECT_EQ(resp.bodyInMemory(), "Static");
  EXPECT_EQ(resp.headerValue(http::ContentType), "application/data");
  EXPECT_EQ(resp.headerValue(http::ContentLength), std::to_string(sizeof(bodyBytes)));

  resp = HttpResponse{}.bodyStatic(std::span<const std::byte>{}, "text/empty");
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_FALSE(resp.hasHeader(http::ContentType));
  EXPECT_FALSE(resp.hasHeader(http::ContentLength));
}

TEST_F(HttpResponseTest, BodyStaticSv) {
  HttpResponse resp(http::StatusCodeOK);
  resp.bodyStatic("This is a static body", "text/static");
  EXPECT_EQ(resp.bodyInMemory(), "This is a static body");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/static");
  EXPECT_EQ(resp.headerValue(http::ContentLength), std::to_string(std::string_view("This is a static body").size()));

  resp = HttpResponse{}.bodyStatic("Another static body, it's great because it does not allocate memory", "text/empty");
  EXPECT_EQ(resp.bodyInMemory(), "Another static body, it's great because it does not allocate memory");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/empty");
  EXPECT_EQ(
      resp.headerValue(http::ContentLength),
      std::to_string(std::string_view("Another static body, it's great because it does not allocate memory").size()));

  resp = HttpResponse{}.bodyStatic("", "text/empty");
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_FALSE(resp.hasHeader(http::ContentType));
  EXPECT_FALSE(resp.hasHeader(http::ContentLength));

  // Even for HEAD method, static body should not be visible
  resp = makePrepared(PreparedOptions{.head = true}).bodyStatic("Head method static body", "text/head");
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/head");

  resp.bodyStatic("", "text/empty");
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_FALSE(resp.hasHeader(http::ContentType));
  EXPECT_FALSE(resp.hasHeader(http::ContentLength));
}

TEST_F(HttpResponseTest, FileWithClosedFileThrows) {
  File file;  // default-constructed, closed
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.file(std::move(file)), std::invalid_argument);
}

TEST_F(HttpResponseTest, HeadBodyWithoutGlobalHeaders) {
  HttpResponse resp("Hello, World!");
  auto full = concatenated(std::move(resp), {}, true, true);
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 \r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "13")));
  EXPECT_TRUE(full.ends_with(http::DoubleCRLF));
  EXPECT_FALSE(full.contains("Hello, World!"));
}

TEST_F(HttpResponseTest, ProperTermination) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  auto full = concatenated(std::move(resp));
  ASSERT_TRUE(full.size() >= 4);
  EXPECT_EQ(full.substr(full.size() - 4), http::DoubleCRLF);
}

TEST_F(HttpResponseTest, SendFileEmptyShouldReturnNullptr) {
  HttpResponse resp;
  EXPECT_EQ(resp.file(), nullptr);
}

TEST_F(HttpResponseTest, SendFileHeadMovesFileAndSuppressesLength) {
  constexpr std::string_view kPayload = "head sendfile payload move";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  const std::size_t sz = file.size();

  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.file(std::move(file));

  EXPECT_TRUE(resp.hasBodyFile());
  EXPECT_TRUE(resp.hasBody());

  auto prepared = finalizePrepared(std::move(resp), true /*head*/);
  // The file should be moved out, but head suppresses payload length to 0
  auto* pFilePayload = prepared.getIfFilePayload();
  ASSERT_NE(pFilePayload, nullptr);
  EXPECT_EQ(pFilePayload->length, 0U);
  EXPECT_EQ(pFilePayload->file.size(), sz);

  std::string headers(prepared.firstBuffer());
  EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(sz))));
  EXPECT_FALSE(headers.contains(http::TransferEncoding));
}

TEST_F(HttpResponseTest, SendFileHeadSuppressesPayload) {
  static constexpr std::string_view kPayload = "head sendfile payload";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  const std::size_t sz = file.size();

  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.file(std::move(file));

  auto prepared = finalizePrepared(std::move(resp), true /*head*/);
  auto* pFilePayload = prepared.getIfFilePayload();
  ASSERT_NE(pFilePayload, nullptr);
  EXPECT_EQ(pFilePayload->length, 0U);

  std::string headers(prepared.firstBuffer());
  EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(sz))));
  EXPECT_FALSE(headers.contains(http::TransferEncoding));
}

TEST_F(HttpResponseTest, SendFilePayload) {
  constexpr std::string_view kPayload = "static file payload";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  const auto sz = file.size();

  auto resp = HttpResponse(http::StatusCodeOK, "OK").file(std::move(file));

  EXPECT_EQ(resp.bodyInlinedLength(), 0);
  EXPECT_EQ(resp.bodyInMemoryLength(), 0);
  EXPECT_EQ(resp.bodyLength(), sz);
  EXPECT_TRUE(resp.hasBodyFile());
  EXPECT_TRUE(resp.hasBody());
  EXPECT_FALSE(resp.hasBodyCaptured());
  EXPECT_FALSE(resp.hasBodyInMemory());

  EXPECT_THROW(resp.trailerAddLine("x-trailer", "value");, std::logic_error);

  auto prepared = finalizePrepared(std::move(resp));
  auto* pFilePayload = prepared.getIfFilePayload();
  ASSERT_NE(pFilePayload, nullptr);
  EXPECT_EQ(pFilePayload->length, sz);
  EXPECT_EQ(pFilePayload->file.size(), sz);

  std::string headers(prepared.firstBuffer());
  EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(sz))));
  EXPECT_FALSE(headers.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
}

TEST_F(HttpResponseTest, SendFilePayloadOffsetLength) {
  constexpr std::string_view kPayload = "static file payload";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  const auto sz = file.size();

  auto resp = HttpResponse(http::StatusCodeOK, "OK").file(std::move(file), 2, sz - 4);

  auto prepared = finalizePrepared(std::move(resp));
  auto* pFilePayload = prepared.getIfFilePayload();
  ASSERT_NE(pFilePayload, nullptr);
  EXPECT_EQ(pFilePayload->length, sz - 4);
  EXPECT_EQ(pFilePayload->file.size(), sz);

  std::string headers(prepared.firstBuffer());
  EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(sz - 4))));
  EXPECT_FALSE(headers.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
}

TEST_F(HttpResponseTest, SendFilePayloadOffsetLengthRvalue) {
  constexpr std::string_view kPayload = "static file payload";
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());
  ASSERT_TRUE(file);
  const auto sz = file.size();

  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.file(std::move(file), 3, sz - 6);

  auto prepared = finalizePrepared(std::move(resp));
  auto* pFilePayload = prepared.getIfFilePayload();
  ASSERT_NE(pFilePayload, nullptr);
  EXPECT_EQ(pFilePayload->length, sz - 6);
  EXPECT_EQ(pFilePayload->file.size(), sz);

  std::string headers(prepared.firstBuffer());
  EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(sz - 6))));
  EXPECT_FALSE(headers.contains(MakeHttp1HeaderLine(http::TransferEncoding, "chunked")));
}

TEST_F(HttpResponseTest, SendFileZeroLengthPayload) {
  // Create an empty temp file
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "");

  for (bool sendContentLengthHeader : {!http2Enabled(), true}) {
    File file(tmp.filePath().string());
    ASSERT_TRUE(file);
    const auto sz = file.size();
    EXPECT_EQ(sz, 0U);

    auto resp =
        makePrepared(PreparedOptions{.sendContentLengthHeader = sendContentLengthHeader}, http::StatusCodeOK, "OK");
    resp.file(std::move(file));

    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeApplicationOctetStream);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), sendContentLengthHeader ? "0" : "");

    if (!sendContentLengthHeader) {
      continue;
    }

    auto prepared = finalizePrepared(std::move(resp));

    auto* pFilePayload = prepared.getIfFilePayload();
    ASSERT_NE(pFilePayload, nullptr);
    EXPECT_EQ(pFilePayload->length, 0U);

    std::string headers(prepared.firstBuffer());
    EXPECT_EQ(headers.contains(MakeHttp1HeaderLine(http::ContentLength, "0")), sendContentLengthHeader);
    EXPECT_FALSE(headers.contains(http::TransferEncoding));
    // An empty file already declares its own Content-Length: 0; finalization must not synthesize a second one.
    EXPECT_EQ(CountSubstr(headers, http::ContentLength), 1U * static_cast<uint32_t>(sendContentLengthHeader));
  }
}

// -----------------------------------------------------------------------------
// Embedded payload (captured body, file or HEAD size-only payload stored inside the head buffer, after the head).
// -----------------------------------------------------------------------------

TEST_F(HttpResponseTest, EmptyFileThenInlineBodyReplacesFilePayload) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "");

  HttpResponse resp(http::StatusCodeOK);
  resp.file(File(tmp.filePath().string()));
  ASSERT_TRUE(resp.hasBodyFile());
  EXPECT_EQ(resp.bodyLength(), 0U);

  resp.body("hello");

  EXPECT_FALSE(resp.hasBodyFile());
  EXPECT_EQ(resp.bodyInMemory(), "hello");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "5");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
  EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::ContentType), 1U);
  EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::ContentLength), 1U);

  auto prepared = finalizePrepared(std::move(resp));
  EXPECT_EQ(prepared.getIfFilePayload(), nullptr);
  EXPECT_TRUE(std::string_view(prepared.firstBuffer()).ends_with("\r\n\r\nhello"));
}

TEST_F(HttpResponseTest, EmptyFileThenCapturedBodyReplacesFilePayload) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "");

  // short (SSO) and long std::string bodies
  for (const std::string& body : {std::string("hi"), std::string(100, 'x')}) {
    HttpResponse resp(http::StatusCodeOK);
    resp.file(File(tmp.filePath().string()));

    resp.body(std::string(body));

    EXPECT_FALSE(resp.hasBodyFile());
    EXPECT_TRUE(resp.hasBodyCaptured());
    EXPECT_EQ(resp.bodyInMemory(), body);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(body.size()));
    EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::ContentType), 1U);
    EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::ContentLength), 1U);
  }
}

TEST_F(HttpResponseTest, EmptyFileThenBodyInlineSetReplacesFilePayload) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "");

  HttpResponse resp(http::StatusCodeOK);
  resp.file(File(tmp.filePath().string()));

  resp.bodyInlineSet(16, [](char* buf) {
    static constexpr std::string_view kBody = "inline";
    std::memcpy(buf, kBody.data(), kBody.size());
    return kBody.size();
  });

  EXPECT_FALSE(resp.hasBodyFile());
  EXPECT_EQ(resp.bodyInMemory(), "inline");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "6");
  EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::ContentType), 1U);
  EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::ContentLength), 1U);
}

TEST_F(HttpResponseTest, EmptyFileThenEmptyBodyRemovesBodyHeaders) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "");

  HttpResponse resp(http::StatusCodeOK);
  resp.file(File(tmp.filePath().string()));

  resp.body("");

  EXPECT_FALSE(resp.hasBody());
  EXPECT_FALSE(resp.hasHeader(http::ContentType));
  EXPECT_FALSE(resp.hasHeader(http::ContentLength));
}

TEST_F(HttpResponseTest, HeaderAddedAfterEmptyFileIsInsertedBeforeBodyHeaders) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "");

  HttpResponse resp(http::StatusCodeOK);
  resp.file(File(tmp.filePath().string()));

  resp.headerAddLine("x-custom", "value");

  // Content-Type and Content-Length must stay the last headers, right before the body.
  const std::string_view headers = resp.headersFlatView();
  EXPECT_LT(headers.find("x-custom"), headers.find(http::ContentType));
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "0");

  resp.body("abc");
  EXPECT_EQ(resp.headerValueOrEmpty("x-custom"), "value");
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "3");
  EXPECT_EQ(resp.bodyInMemory(), "abc");
}

TEST_F(HttpResponseTest, HeadEmptyBodyThenBodyReplacesSizeOnlyPayload) {
  HttpResponse resp = makePrepared(PreparedOptions{.head = true});

  resp.body("");
  EXPECT_FALSE(resp.hasBody());
  EXPECT_EQ(resp.bodyLength(), 0U);
  // Consistent with non-HEAD responses: trailers require a non-empty body.
  EXPECT_THROW(resp.trailerAddLine("x-trailer", "v"), std::logic_error);

  resp.body("hello");
  EXPECT_TRUE(resp.hasBody());
  EXPECT_EQ(resp.bodyLength(), 5U);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "5");

  resp.body(std::string(100, 'x'));
  EXPECT_EQ(resp.bodyLength(), 100U);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "100");
  EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::ContentType), 1U);
  EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::ContentLength), 1U);

  auto prepared = finalizePrepared(std::move(resp), true /*head*/);
  const std::string_view head = prepared.firstBuffer();
  EXPECT_TRUE(head.contains(MakeHttp1HeaderLine(http::ContentLength, "100")));
  EXPECT_TRUE(head.ends_with(http::DoubleCRLF));
}

TEST_F(HttpResponseTest, SizeInlinedAndSizeInMemoryExcludeEmbeddedPayloadObject) {
  {
    HttpResponse resp(http::StatusCodeOK);
    resp.body(std::string(100, 'x'));
    EXPECT_EQ(resp.sizeInlined(), resp.headSize());
    EXPECT_EQ(resp.sizeInMemory(), resp.headSize() + 100U);
  }
  {
    test::ScopedTempDir tmpDir;
    test::ScopedTempFile tmp(tmpDir, "file content");
    HttpResponse resp(http::StatusCodeOK);
    resp.file(File(tmp.filePath().string()));
    EXPECT_EQ(resp.sizeInlined(), resp.headSize());
    EXPECT_EQ(resp.sizeInMemory(), resp.headSize());
  }
  {
    HttpResponse resp = makePrepared(PreparedOptions{.head = true});
    resp.body("hello");
    EXPECT_EQ(resp.sizeInlined(), resp.headSize());
  }
  {
    HttpResponse resp(http::StatusCodeOK);
    resp.body("inline");
    EXPECT_EQ(resp.sizeInlined(), resp.headSize() + 6U);
    EXPECT_EQ(resp.sizeInMemory(), resp.sizeInlined());
  }
}

TEST_F(HttpResponseTest, EmbeddedPayloadSurvivesHeadEditsCopiesAndMoves) {
  test::ScopedTempDir tmpDir;
  static constexpr std::string_view kFileContent = "file content";
  test::ScopedTempFile tmp(tmpDir, kFileContent);

  const std::string longBody(200, 'L');

  struct BodyCase {
    std::function<void(HttpResponse&)> setBody;
    std::string_view expectedBody;
    bool isFile;
  };

  const auto setUniquePtrBody = [](HttpResponse& resp) {
    auto buf = std::make_unique<char[]>(3);
    std::memcpy(buf.get(), "buf", 3);
    resp.body(std::move(buf), 3);
  };

  // Covers both the trivially relocatable alternatives (memcpy) and the others (move + destroy, e.g. SSO std::string).
  const BodyCase cases[]{
      {[](HttpResponse& resp) { resp.body(std::string("short")); }, "short", false},
      {[&longBody](HttpResponse& resp) { resp.body(std::string(longBody)); }, longBody, false},
      {[](HttpResponse& resp) { resp.bodyStatic("static body"); }, "static body", false},
      {[](HttpResponse& resp) { resp.body(std::vector<char>{'v', 'e', 'c'}); }, "vec", false},
      {setUniquePtrBody, "buf", false},
      {[&tmp](HttpResponse& resp) { resp.file(File(tmp.filePath().string())); }, kFileContent, true},
  };

  for (const BodyCase& bodyCase : cases) {
    const auto checkBody = [&bodyCase](const HttpResponse& resp) {
      if (bodyCase.isFile) {
        EXPECT_TRUE(resp.hasBodyFile());
        EXPECT_EQ(resp.bodyLength(), bodyCase.expectedBody.size());
        EXPECT_TRUE(resp.bodyInMemory().empty());
      } else {
        EXPECT_TRUE(resp.hasBodyCaptured());
        EXPECT_EQ(resp.bodyInMemory(), bodyCase.expectedBody);
      }
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(bodyCase.expectedBody.size()));
    };

    HttpResponse resp(http::StatusCodeOK);
    bodyCase.setBody(resp);
    checkBody(resp);

    // Grow the head by various amounts so that the payload is reinstalled at every possible alignment padding,
    // with several reallocations of the head buffer.
    for (std::size_t len = 1; len <= 16; ++len) {
      resp.headerAddLine("x-grow", std::string(len, 'g'));
      checkBody(resp);
    }
    resp.reason("A much longer reason phrase than the default one");
    resp.headerAppendValue("x-grow", "appended");
    resp.header("x-other", "value");
    resp.header("x-other", "a longer overridden value");
    checkBody(resp);

    // Shrink the head back.
    resp.headerRemoveValue("x-grow", "appended");
    for (std::size_t len = 1; len <= 16; ++len) {
      resp.headerRemoveLine("x-grow");
    }
    resp.reason("OK");
    checkBody(resp);
    EXPECT_FALSE(resp.hasHeader("x-grow"));
    EXPECT_EQ(resp.headerValueOrEmpty("x-other"), "a longer overridden value");

    resp.reserve(resp.sizeInlined() + 512U);
    checkBody(resp);

    // Copy construction, move construction and the four copy / move assignment combinations.
    HttpResponse copy(resp);
    checkBody(copy);
    checkBody(resp);

    HttpResponse moved(std::move(copy));
    checkBody(moved);

    HttpResponse assignedToNoPayload(http::StatusCodeNotFound);
    assignedToNoPayload = moved;
    checkBody(assignedToNoPayload);

    HttpResponse assignedToPayload(http::StatusCodeOK);
    assignedToPayload.body(std::string("previous payload"));
    assignedToPayload = moved;
    checkBody(assignedToPayload);

    HttpResponse noPayload(http::StatusCodeAccepted);
    assignedToPayload = noPayload;
    EXPECT_FALSE(assignedToPayload.hasBody());
    EXPECT_EQ(assignedToPayload.status(), http::StatusCodeAccepted);

    HttpResponse otherNoPayload(http::StatusCodeNoContent);
    otherNoPayload = noPayload;
    EXPECT_FALSE(otherNoPayload.hasBody());
    EXPECT_EQ(otherNoPayload.status(), http::StatusCodeAccepted);

    assignedToPayload = std::move(moved);
    checkBody(assignedToPayload);

    // Self copy and move assignments are no-ops.
    HttpResponse& alias = assignedToPayload;
    assignedToPayload = alias;
    checkBody(assignedToPayload);
    assignedToPayload = std::move(alias);
    checkBody(assignedToPayload);

    // Mutating a copy does not affect the original.
    if (!bodyCase.isFile) {
      HttpResponse appended(resp);
      appended.bodyAppend("-more");
      EXPECT_EQ(appended.bodyInMemory(), std::string(bodyCase.expectedBody) + "-more");
      checkBody(resp);
    }

    // The finalized message carries the payload out of the response.
    auto prepared = finalizePrepared(std::move(resp));
    EXPECT_TRUE(std::string_view(prepared.firstBuffer()).contains("x-other: a longer overridden value"));
    if (bodyCase.isFile) {
      ASSERT_NE(prepared.getIfFilePayload(), nullptr);
      EXPECT_EQ(prepared.getIfFilePayload()->length, bodyCase.expectedBody.size());
    }
  }
}

TEST_F(HttpResponseTest, CopyAssignmentBetweenAllBodyKinds) {
  test::ScopedTempDir tmpDir;
  static constexpr std::string_view kFileContent = "file content";
  test::ScopedTempFile tmp(tmpDir, kFileContent);

  const std::string longBody(200, 'L');

  struct BodyCase {
    std::function<void(HttpResponse&)> setBody;
    std::string_view expectedBody;
    bool isFile;
  };

  // No body, inline body, then every external payload kind: short (SSO) and long std::string, static view, vector,
  // file.
  const BodyCase cases[]{
      {[](HttpResponse&) {}, "", false},
      {[](HttpResponse& resp) { resp.body("inline"); }, "inline", false},
      {[](HttpResponse& resp) { resp.body(std::string("short")); }, "short", false},
      {[&longBody](HttpResponse& resp) { resp.body(std::string(longBody)); }, longBody, false},
      {[](HttpResponse& resp) { resp.bodyStatic("static body"); }, "static body", false},
      {[](HttpResponse& resp) { resp.body(std::vector<char>{'v', 'e', 'c'}); }, "vec", false},
      {[&tmp](HttpResponse& resp) { resp.file(File(tmp.filePath().string())); }, kFileContent, true},
  };

  // The head differs in size from a case to another, to cover every alignment of the embedded payload.
  const auto makeResponse = [](const BodyCase& bodyCase, std::size_t idx) {
    HttpResponse resp(http::StatusCodeOK);
    resp.header("x-id", std::string((idx * 5U) + 1U, 'a'));
    bodyCase.setBody(resp);
    return resp;
  };

  const auto checkResponse = [](const HttpResponse& resp, const BodyCase& bodyCase, std::size_t idx) {
    EXPECT_EQ(resp.headerValueOrEmpty("x-id"), std::string((idx * 5U) + 1U, 'a'));
    EXPECT_EQ(resp.hasBody(), !bodyCase.expectedBody.empty());
    EXPECT_EQ(resp.hasBodyFile(), bodyCase.isFile);
    EXPECT_EQ(resp.bodyLength(), bodyCase.expectedBody.size());
    if (!bodyCase.isFile) {
      EXPECT_EQ(resp.bodyInMemory(), bodyCase.expectedBody);
    }
  };

  for (std::size_t srcIdx = 0; srcIdx < std::size(cases); ++srcIdx) {
    for (std::size_t dstIdx = 0; dstIdx < std::size(cases); ++dstIdx) {
      const BodyCase& srcCase = cases[srcIdx];
      const BodyCase& dstCase = cases[dstIdx];

      const HttpResponse src = makeResponse(srcCase, srcIdx);
      HttpResponse dst = makeResponse(dstCase, dstIdx);
      checkResponse(dst, dstCase, dstIdx);

      dst = src;
      checkResponse(dst, srcCase, srcIdx);
      checkResponse(src, srcCase, srcIdx);

      // The copy is independent from its source.
      dst.header("x-after", "1");
      EXPECT_FALSE(src.hasHeader("x-after"));
      checkResponse(src, srcCase, srcIdx);

      // And it can be sent: the payload is at its place in the finalized message.
      HttpMessageData prepared = finalizePrepared(std::move(dst));
      EXPECT_TRUE(prepared.firstBuffer().contains("x-after: 1"));
      if (srcCase.isFile) {
        ASSERT_NE(prepared.getIfFilePayload(), nullptr);
        EXPECT_EQ(prepared.getIfFilePayload()->length, srcCase.expectedBody.size());
      } else {
        std::string wire(prepared.firstBuffer());
        wire.append(prepared.secondBuffer());
        EXPECT_TRUE(wire.ends_with(srcCase.expectedBody));
      }
    }
  }
}

TEST_F(HttpResponseTest, CopyAssignmentReusesTheBufferOfTheDestination) {
  HttpResponse smallResp(http::StatusCodeNotFound);
  smallResp.body(std::string(100, 's'));

  for (bool dstHasPayload : {false, true}) {
    HttpResponse dst(http::StatusCodeOK);
    if (dstHasPayload) {
      dst.body(std::string(50, 'd'));
    }
    dst.reserve(dst.sizeInlined() + 4096U);
    const std::size_t capacity = dst.capacityInlined();

    // Enough capacity: the buffer stays, whether the source has a payload or not.
    dst = smallResp;
    EXPECT_EQ(dst.capacityInlined(), capacity);
    EXPECT_EQ(dst.status(), http::StatusCodeNotFound);
    EXPECT_EQ(dst.bodyInMemory(), std::string(100, 's'));

    const HttpResponse noPayload(http::StatusCodeAccepted);
    dst = noPayload;
    EXPECT_EQ(dst.capacityInlined(), capacity);
    EXPECT_EQ(dst.status(), http::StatusCodeAccepted);
    EXPECT_FALSE(dst.hasBody());

    // Not enough capacity: the buffer grows to hold the source.
    HttpResponse largeResp(http::StatusCodeCreated);
    largeResp.header("x-big", std::string(capacity * 2U, 'b'));
    largeResp.body(std::string(100, 'B'));
    dst = largeResp;
    EXPECT_GE(dst.capacityInlined(), largeResp.sizeInlined());
    EXPECT_EQ(dst.status(), http::StatusCodeCreated);
    EXPECT_EQ(dst.headerValueOrEmpty("x-big"), largeResp.headerValueOrEmpty("x-big"));
    EXPECT_EQ(dst.bodyInMemory(), std::string(100, 'B'));
  }
}

#if AERONET_WANT_MALLOC_OVERRIDES
TEST_F(HttpResponseTest, CopyAssignmentAllocationFailureLeavesDestinationEmpty) {
  const std::string body(200, 'x');
  HttpResponse src(http::StatusCodeOK);
  src.header("x-big", std::string(1000, 'b'));
  src.body(std::string(body));

  const auto checkSrcCopy = [&src, &body](const HttpResponse& copy) {
    EXPECT_EQ(copy.status(), http::StatusCodeOK);
    EXPECT_EQ(copy.headerValueOrEmpty("x-big"), src.headerValueOrEmpty("x-big"));
    EXPECT_EQ(copy.bodyInMemory(), body);
  };

  for (bool dstHasPayload : {false, true}) {
    for (bool enoughCapacity : {false, true}) {
      HttpResponse dst(http::StatusCodeNotFound);
      if (dstHasPayload) {
        dst.body(std::string(50, 'd'));
      }
      if (enoughCapacity) {
        // The buffer is reused: the copy of the payload is what fails.
        dst.reserve(dst.sizeInlined() + 4096U);
      }

      test::FailNextMalloc();
      EXPECT_THROW(dst = src, std::bad_alloc);
      test::ResetToSysMalloc();

      // Left as if moved from: it can be destroyed, assigned again, and used.
      EXPECT_TRUE(dst.empty());
      checkSrcCopy(src);

      dst = src;
      checkSrcCopy(dst);
    }
  }
}

TEST_F(HttpResponseTest, CopyConstructionAllocationFailure) {
  HttpResponse src(http::StatusCodeOK);
  src.body(std::string(200, 'x'));

  // The buffer of the copy, then the copy of the payload.
  for (int successfulAllocs : {0, 1}) {
    test::FailNextMalloc(successfulAllocs, 1);
    EXPECT_THROW(HttpResponse copy(src), std::bad_alloc);  // NOLINT(performance-unnecessary-copy-initialization)
    test::ResetToSysMalloc();
  }

  const HttpResponse copy(src);
  EXPECT_EQ(copy.bodyInMemory(), std::string(200, 'x'));
}

TEST_F(HttpResponseTest, HeadEditAllocationFailureKeepsEmbeddedPayload) {
  const std::string longBody(100, 'x');
  for (bool staticBody : {false, true}) {
    HttpResponse resp(http::StatusCodeOK);
    // std::string is moved out of the buffer during the head edit, while the static view is memcpy relocated.
    if (staticBody) {
      resp.bodyStatic(longBody);
    } else {
      resp.body(std::string(longBody));
    }
    // Larger than the current capacity, so that the head buffer must grow (into a new block, being small).
    const std::string bigValue(resp.capacityInlined() * 2U, 'v');

    test::FailNextMalloc();
    EXPECT_THROW(resp.headerAddLine("x-big", bigValue), std::bad_alloc);

    // The response is left unmodified, with its payload reinstalled.
    EXPECT_FALSE(resp.hasHeader("x-big"));
    EXPECT_TRUE(resp.hasBodyCaptured());
    EXPECT_EQ(resp.bodyInMemory(), longBody);

    resp.headerAddLine("x-big", bigValue);
    EXPECT_EQ(resp.headerValueOrEmpty("x-big"), bigValue);
    EXPECT_EQ(resp.bodyInMemory(), longBody);
  }
}
#endif

// -----------------------------------------------------------------------------
// Synthesized `Content-Length: 0` for empty-body responses (keep-alive framing).
// Per RFC 7230 §3.3.3, a response without a declared body length is framed by connection close, which
// defeats keep-alive reuse. aeronet therefore emits `Content-Length: 0` for empty-body responses at
// finalization (except for body-less statuses, HEAD, file, streaming and direct-compression responses).
// -----------------------------------------------------------------------------

TEST_F(HttpResponseTest, EmptyBodySynthesizesContentLengthZero) {
  static constexpr http::StatusCode kStatuses[]{200, 201, 301, 302, 303, 307, 308, 400, 404, 418, 500, 503};
  for (http::StatusCode status : kStatuses) {
    HttpResponse resp(status);
    const auto full = concatenated(std::move(resp));
    EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "0"))) << "status " << status << ": " << full;
    EXPECT_EQ(CountSubstr(full, http::ContentLength), 1U) << "status " << status << ": " << full;
    EXPECT_FALSE(full.contains(http::TransferEncoding)) << "status " << status << ": " << full;
    // No Content-Type is synthesized for an empty body.
    EXPECT_FALSE(full.contains(http::ContentType)) << "status " << status << ": " << full;
    EXPECT_TRUE(full.ends_with(http::DoubleCRLF)) << "status " << status << ": " << full;
  }
}

TEST_F(HttpResponseTest, EmptyBodyRedirectWithLocationGetsContentLengthZero) {
  // The canonical case from the roadmap note: a bare 302 redirect with only a Location header.
  auto resp = HttpResponse(http::StatusCodeFound).location("https://example.com/new");
  const auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Location, "https://example.com/new"))) << full;
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "0"))) << full;
  EXPECT_TRUE(full.ends_with(http::DoubleCRLF)) << full;
}

TEST_F(HttpResponseTest, EmptyBodyBodylessStatusesGetNoContentLength) {
  // 1xx / 204 / 304 are always terminated by the first empty line and either MUST NOT (1xx, 204) or cannot
  // reliably (304) carry a synthesized Content-Length (RFC 7230 §3.3.2 / §3.3.3).
  static constexpr http::StatusCode kStatuses[]{100, 101, 102, 103, 199, 204, 304};
  for (http::StatusCode status : kStatuses) {
    HttpResponse resp(status);
    const auto full = concatenated(std::move(resp));
    EXPECT_FALSE(full.contains(http::ContentLength)) << "status " << status << ": " << full;
    EXPECT_TRUE(full.ends_with(http::DoubleCRLF)) << "status " << status << ": " << full;
  }
}

TEST_F(HttpResponseTest, EmptyBodyHeadResponseGetsNoSynthesizedContentLength) {
  // HEAD responses never carry a body regardless (RFC 7230 §3.3.3); we don't fabricate a Content-Length
  // that may not equal the GET body length.
  HttpResponse resp(http::StatusCodeOK);
  const auto full = concatenated(std::move(resp), /*globalHeaders=*/{}, /*head=*/true);
  EXPECT_FALSE(full.contains(http::ContentLength)) << full;
  EXPECT_TRUE(full.ends_with(http::DoubleCRLF)) << full;
}

TEST_F(HttpResponseTest, NonEmptyBodyKeepsSingleContentLength) {
  HttpResponse resp(http::StatusCodeOK, "Hello");
  const auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "5"))) << full;
  EXPECT_FALSE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "0"))) << full;
  EXPECT_EQ(CountSubstr(full, http::ContentLength), 1U) << full;
}

TEST_F(HttpResponseTest, SetCapturedBodyEmptyFromUniquePtrShouldResetBodyAndRemoveContentType) {
  for (bool head : {false, true}) {
    auto resp = makePrepared(PreparedOptions{.head = head});
    resp.reason("Longer Reason");
    static constexpr const char text[] = "UniquePtrBody";
    auto bodyPtr = std::make_unique<std::byte[]>(sizeof(text) - 1);
    for (size_t i = 0; i < sizeof(text) - 1; ++i) {
      bodyPtr[i] = static_cast<std::byte>(text[i]);
    }
    resp.body(std::move(bodyPtr), sizeof(text) - 1);
    if (head) {
      EXPECT_EQ(resp.bodyInMemory(), "");
    } else {
      EXPECT_EQ(resp.bodyInMemory(), "UniquePtrBody");
    }

    EXPECT_TRUE(resp.headerValue(http::ContentType).has_value());
    resp.body(std::make_unique<char[]>(0), 0);  // set empty body
    EXPECT_EQ(resp.bodyInMemory(), "");
    EXPECT_FALSE(resp.headerValue(http::ContentType).has_value());
    auto full = concatenated(std::move(resp), {}, head);
    EXPECT_TRUE(full.starts_with("HTTP/1.1 200 Longer Reason\r\n"));
    EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
    EXPECT_TRUE(full.contains(kExpectedDateRaw));
    EXPECT_TRUE(full.ends_with(http::DoubleCRLF));
  }
}

TEST_F(HttpResponseTest, SetCapturedBodyEmptyShouldResetBodyAndRemoveContentTypeString) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.body("Non-empty body");
  EXPECT_EQ(resp.bodyInMemory(), "Non-empty body");
  EXPECT_TRUE(resp.headerValue(http::ContentType).has_value());
  resp.body(std::string());  // set empty body
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_FALSE(resp.hasBodyFile());
  EXPECT_FALSE(resp.hasBody());
  EXPECT_FALSE(resp.headerValue(http::ContentType).has_value());
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.ends_with(http::DoubleCRLF));
}

TEST_F(HttpResponseTest, SetCapturedBodyEmptyShouldResetBodyAndRemoveContentTypeUniquePtrBytes) {
  for (bool head : {false, true}) {
    auto resp = makePrepared(PreparedOptions{.head = head});
    resp.reason("OK");
    resp.body("Non-empty body");
    if (head) {
      EXPECT_EQ(resp.bodyInMemory(), "");
    } else {
      EXPECT_EQ(resp.bodyInMemory(), "Non-empty body");
    }
    EXPECT_TRUE(resp.hasHeader(http::ContentType));
    resp.body(std::unique_ptr<std::byte[]>(), 0);  // set empty body
    EXPECT_EQ(resp.bodyInMemory(), "");
    EXPECT_FALSE(resp.hasHeader(http::ContentType));
    auto full = concatenated(std::move(resp), {}, head);
    EXPECT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n"));
    EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
    EXPECT_TRUE(full.contains(kExpectedDateRaw));
    EXPECT_TRUE(full.ends_with(http::DoubleCRLF));
  }
}

TEST_F(HttpResponseTest, SetCapturedBodyEmptyShouldResetBodyAndRemoveContentTypeVectorBytes) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.body("Non-empty body");
  EXPECT_EQ(resp.bodyInMemory(), "Non-empty body");
  EXPECT_TRUE(resp.headerValue(http::ContentType).has_value());
  resp.body(std::vector<std::byte>{});  // set empty body
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_FALSE(resp.headerValue(http::ContentType).has_value());
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 OK\r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.ends_with(http::DoubleCRLF));
}

TEST_F(HttpResponseTest, SetInlineBodyFromWriterCharPtrDefaultContentType) {
  HttpResponse resp(http::StatusCodeOK);
  resp.bodyInlineSet(8U, kAppendZeroOrOneA);
  EXPECT_FALSE(resp.headerValue(http::ContentType));
  EXPECT_EQ(resp.bodyInMemory(), "");
  resp.bodyInlineSet(8U, kAppendZeroOrOneA, "text/custom");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/custom");
  EXPECT_EQ(resp.bodyInMemory(), "A");
  resp.bodyInlineSet(8U, kAppendZeroOrOneABytes);
  EXPECT_FALSE(resp.headerValue(http::ContentType));
  EXPECT_EQ(resp.bodyInMemory(), "");

  resp.bodyInlineSet(8U, kAppendZeroOrOneABytes, "text/custom");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/custom");
  EXPECT_EQ(resp.bodyInMemory(), "A");

  // should be ok after captured payload
  resp.body(std::string{"captured body"}, "text/captured");
  resp.bodyInlineSet(8U, kAppendZeroOrOneA);
  resp.bodyInlineSet(8U, kAppendZeroOrOneA);
  EXPECT_EQ(resp.bodyInMemory(), "A");
  resp.bodyInlineSet(8U, kAppendZeroOrOneABytes);
  resp.bodyInlineSet(8U, kAppendZeroOrOneABytes);
  EXPECT_EQ(resp.bodyInMemory(), "A");
}

TEST_F(HttpResponseTest, SetInlineBodyFromWriterEmptyWriteNoContentType) {
  HttpResponse resp(http::StatusCodeOK);
  // writer that writes nothing - should not add any content type header
  resp.bodyInlineSet(8U, kAppendZeroOrOneA);
  counter = 0;
  resp.bodyInlineSet(8U, kAppendZeroOrOneABytes);
  counter = 0;
  EXPECT_EQ(resp.bodyInMemory(), "");
  EXPECT_FALSE(resp.headerValue(http::ContentType));
}

TEST_F(HttpResponseTest, BodyInlineSetInvalidContentTypeThrows) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.bodyInlineSet(8U, kAppendZeroOrOneA, "\x7F"), std::invalid_argument);
  EXPECT_THROW(resp.bodyInlineSet(8U, kAppendZeroOrOneABytes, "\x7F"), std::invalid_argument);
}

TEST_F(HttpResponseTest, SeveralBodyAppend) {
  HttpResponse resp(http::StatusCodeOK);
  resp.bodyAppend("Some body data that takes roughly 50 characters.\n", "text/plain");
  EXPECT_EQ(resp.bodyInMemory(), "Some body data that takes roughly 50 characters.\n");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/plain");
  EXPECT_EQ(resp.headerValue(http::ContentLength), "49");
  resp.bodyAppend(" Additional data to be appended");
  EXPECT_EQ(resp.bodyInMemory(), "Some body data that takes roughly 50 characters.\n Additional data to be appended");
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/plain");
  EXPECT_EQ(resp.headerValue(http::ContentLength), "80");
  resp.bodyAppend(
      " And some more to reach more than 100 characters in total. Lorem ipsum dolor sit amet, "
      "consectetur adipiscing elit.",
      "text/custom");
  EXPECT_EQ(resp.bodyInMemory(),
            "Some body data that takes roughly 50 characters.\n Additional data to be appended And some more to reach "
            "more than 100 characters in total. Lorem ipsum dolor sit amet, consectetur adipiscing elit.");
  EXPECT_EQ(resp.bodyLength(), 195UL);
  EXPECT_EQ(resp.bodySize(), 195UL);
  EXPECT_EQ(resp.bodyInMemoryLength(), 195UL);
  EXPECT_EQ(resp.bodyInMemorySize(), 195UL);
  EXPECT_EQ(resp.bodyInlinedLength(), 195UL);
  EXPECT_EQ(resp.bodyInlinedSize(), 195UL);
  EXPECT_EQ(resp.headerValue(http::ContentType), "text/custom");
  EXPECT_EQ(resp.headerValue(http::ContentLength), "195");
}

TEST_F(HttpResponseTest, SimpleBodyWithoutGlobalHeaders) {
  for (const auto minCapturedBodySize : {1ULL, 13ULL, 4096ULL}) {
    HttpResponse resp;
    resp.body(std::string("Hello, World!"));
    EXPECT_FALSE(resp.hasBodyFile());
    EXPECT_TRUE(resp.hasBody());
    EXPECT_TRUE(resp.hasBodyCaptured());
    auto full = concatenated(std::move(resp), {}, false, true, minCapturedBodySize);
    EXPECT_TRUE(full.starts_with("HTTP/1.1 200 \r\n"));
    EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
    EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "13")));
    EXPECT_TRUE(full.ends_with("\r\n\r\nHello, World!"));
  }
}

TEST_F(HttpResponseTest, SingleTerminatingCRLF) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.headerAddLine("x-header", "v1");
  auto full = concatenated(std::move(resp));
  ASSERT_TRUE(full.size() >= 4);
  EXPECT_EQ(full.substr(full.size() - 4), http::DoubleCRLF);
  EXPECT_TRUE(full.contains("x-header: v1"));
}

// =============================================================================
// TRAILERS TESTS
// =============================================================================

TEST_F(HttpResponseTest, TrailerNeedsANonEmptyBody) {
  HttpResponse resp(http::StatusCodeOK);
  EXPECT_THROW(resp.trailerAddLine("x-checksum", "abc123"), std::logic_error);
  resp.body("");  // an explicitly empty body is 'no body' for trailers
  EXPECT_THROW(resp.trailerAddLine("x-checksum", "abc123"), std::logic_error);
}

TEST_F(HttpResponseTest, BodyCannotChangeOnceTrailersAreAdded) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body("some body");
  resp.trailerAddLine("x-trailer", "value");

  EXPECT_THROW(resp.body("later"), std::logic_error);
  EXPECT_THROW(resp.body(std::string_view("later2")), std::logic_error);
  EXPECT_THROW(resp.bodyAppend("additional body"), std::logic_error);
  EXPECT_THROW(resp.bodyInlineAppend(16U, kAppendZeroOrOneA), std::logic_error);
  EXPECT_THROW(resp.bodyInlineAppend(1U, kAppendZeroOrOneABytes), std::logic_error);
  EXPECT_THROW(resp.bodyInlineSet(8U, kAppendZeroOrOneA), std::logic_error);
  EXPECT_THROW(resp.bodyInlineSet(8U, kAppendZeroOrOneABytes), std::logic_error);
}

TEST_F(HttpResponseTest, CannotSendFileAfterTrailers) {
  HttpResponse resp(http::StatusCodeOK);
  resp.reason("OK");
  resp.body("some body");
  resp.trailerAddLine("x-trailer", "value");
  constexpr std::string_view kPayload = "static file payload";

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, kPayload);
  File file(tmp.filePath().string());

  EXPECT_THROW(resp.file(std::move(file)), std::logic_error);
}

TEST_F(HttpResponseTest, CapturedBodyWithTrailersAppendsFinalCRLF) {
  // Create a captured body larger than minCapturedBodySize (4096) so it remains external
  std::string bigBody(5000, 'x');
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::move(bigBody));
  resp.trailerAddLine("x-custom-trail", "trail-value");

  // Finalize and inspect the serialized response which concatenates head + external payload
  auto prepared = finalizePrepared(std::move(resp));
  std::string tail(prepared.secondBuffer());

  // The external payload (tail) should contain the body followed by the trailer line and a terminating CRLF
  EXPECT_TRUE(tail.contains("x-custom-trail: trail-value\r\n"));
  EXPECT_TRUE(tail.size() >= 2 && tail.substr(tail.size() - 2) == "\r\n");
}

TEST_F(HttpResponseTest, LoopOnTrailers) {
  HttpResponse resp("some body");
  auto trailers = resp.trailers();

  EXPECT_EQ(trailers.begin(), trailers.end());
  resp.trailerAddLine("header-1", "Value1");

  trailers = resp.trailers();
  EXPECT_EQ(std::distance(trailers.begin(), trailers.end()), 1);
  EXPECT_EQ((*trailers.begin()).name, "header-1");
  EXPECT_EQ((*trailers.begin()).value, "Value1");

  resp.trailerAddLine("header-2", "Value2").trailerAddLine("header-3", "Value3");

  trailers = resp.trailers();
  EXPECT_EQ(std::distance(trailers.begin(), trailers.end()), 3);
  auto it = trailers.begin();
  EXPECT_EQ((*it).name, "header-1");
  EXPECT_EQ((*it).value, "Value1");
  ++it;
  EXPECT_EQ((*it).name, "header-2");
  EXPECT_EQ((*it).value, "Value2");
  ++it;
  EXPECT_EQ((*it).name, "header-3");
  EXPECT_EQ((*it).value, "Value3");
  EXPECT_EQ(++it, trailers.end());
}

// ============================
// Direct Compression Tests
// ============================

// Test that body remains uncompressed when no compression state is set
TEST_F(HttpResponseTest, Body_NoCompressionState_NoCompression) {
  HttpResponse resp;
  const std::string body = "Hello, World!";
  const std::string_view bodyView(body);

  EXPECT_EQ(resp.directCompressionMode(), DirectCompressionMode::Off);
  resp.body(bodyView, http::ContentTypeTextPlain);
  EXPECT_EQ(resp.bodyInMemoryLength(), bodyView.size());
  EXPECT_EQ(resp.bodyInMemory(), bodyView);
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
}

// Test that body remains uncompressed when no encoding was negotiated
TEST_F(HttpResponseTest, Body_NoEncodingNegotiated_NoCompression) {
  // Set up compression state but with no acceptable encoding (Encoding::none)
  HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = Encoding::none});

  const std::string body = "Hello, World!";
  const std::string_view bodyView(body);

  // Even with compression state, if no encoding was negotiated, body should remain uncompressed
  resp.directCompressionMode(DirectCompressionMode::On);

  EXPECT_EQ(resp.directCompressionMode(), DirectCompressionMode::On);
  resp.body(bodyView, http::ContentTypeTextPlain);
  EXPECT_EQ(resp.bodyInMemoryLength(), bodyView.size());
  EXPECT_EQ(resp.bodyInMemory(), bodyView);
  EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));
}

// Test successful compression with compressed body
TEST_F(HttpResponseTest, Body_Accepted_CompressesBody) {
  static constexpr std::string_view kVaryContents[]{
      "", http::AcceptEncoding, "User-Agent", "Accept-Encoding, User-Agent", "*",
  };

  const std::string body(1024, 'A');  // Compressible content
  for (std::string_view varyContent : kVaryContents) {
    for (bool addVary : {false, true}) {
      for (Encoding enc : test::SupportedEncodings()) {
        HttpResponse resp = makePrepared(PreparedOptions{.addVaryAcceptEncoding = addVary, .expectedEncoding = enc})
                                .directCompressionMode(DirectCompressionMode::Auto);

        if (!varyContent.empty()) {
          resp.headerAddLine(http::Vary, varyContent);
        }

        const std::string_view bodyView(body);

        EXPECT_EQ(resp.directCompressionMode(), DirectCompressionMode::Auto);
        resp.body(bodyView, http::ContentTypeTextPlain);
        FinalizeCompressedBody(resp);

        // Body should be compressed (smaller than original)
        EXPECT_LT(resp.bodyInMemoryLength(), body.size());
        EXPECT_NE(resp.bodyInMemory(), body);
        // Content-Encoding should be set
        EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
        // Content-Type should be set
        EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
        // Vary should not be set by default
        if (addVary) {
          if (varyContent.empty()) {
            EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), http::AcceptEncoding);
          } else if (varyContent == "*") {
            EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), "*");
          } else {
            int count = 0;
            for (http::HeaderValueReverseTokensIterator it(resp.headerValueOrEmpty(http::Vary)); it.hasNext();) {
              if (CaseInsensitiveEqual(it.next(), http::AcceptEncoding)) {
                ++count;
              }
            }
            EXPECT_EQ(count, 1);
          }
        } else {
          EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), varyContent);
        }
      }
    }
  }
}

// Test compressed body with bytes span
TEST_F(HttpResponseTest, Body_BytesSpan_CompressesBody) {
  const std::vector<std::byte> body(1024, std::byte{'B'});
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(std::span<const std::byte>(body));
    FinalizeCompressedBody(resp);

    // Body should be compressed
    EXPECT_LT(resp.bodyInMemoryLength(), body.size());
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    const std::string_view bodyView(reinterpret_cast<const char*>(body.data()), body.size());
    EXPECT_NE(resp.bodyInMemory(), bodyView);
  }
}

TEST_F(HttpResponseTest, Body_CString_CompressesBody) {
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    std::string body(1024, 'a');

    resp.body(body.c_str());
    FinalizeCompressedBody(resp);

    EXPECT_LT(resp.bodyInMemoryLength(), body.size());
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
  }
}

TEST_F(HttpResponseTest, BodyAppend_Accepted_CompressesBody) {
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    const std::string body(1024, 'C');

    resp.bodyAppend(body, http::ContentTypeTextPlain);
    FinalizeCompressedBody(resp);

    EXPECT_LT(resp.bodyInMemoryLength(), body.size());
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    EXPECT_TRUE(resp.headerValueOrEmpty(http::Vary).empty());
    EXPECT_NE(resp.bodyInMemory(), body);
  }
}

// Test Vary: Accept-Encoding for bodyAppend when enabled
TEST_F(HttpResponseTest, BodyAppend_Accepted_VaryEnabled_AddsHeader) {
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.addVaryAcceptEncoding = true, .expectedEncoding = enc});

    const std::string body(1024, 'C');

    resp.bodyAppend(body, http::ContentTypeTextPlain);
    FinalizeCompressedBody(resp);

    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), http::AcceptEncoding);
  }
}

// Test bodyAppend stays uncompressed when no compression state
TEST_F(HttpResponseTest, BodyAppend_NoCompressionState_NoCompression) {
  HttpResponse resp;
  const std::string body = "Hello!";

  resp.bodyAppend(body, http::ContentTypeTextPlain);
  FinalizeCompressedBody(resp);

  EXPECT_EQ(resp.bodyInMemoryLength(), body.size());
  EXPECT_EQ(resp.bodyInMemory(), body);
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
}

// Test bodyAppend without encoding continues compression stream
TEST_F(HttpResponseTest, BodyAppend_ContinuesStreamingCompression) {
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    std::string data(16384, 'A');

    resp.bodyAppend(data, http::ContentTypeTextPlain);
    const auto beforeLen = resp.bodyInMemoryLength();
    EXPECT_NE(resp.bodyInMemory(), data);

    std::memset(data.data(), 'B', data.size());

    resp.bodyAppend(data);

    FinalizeCompressedBody(resp);

    const auto afterLen = resp.bodyInMemoryLength();

    EXPECT_LT(afterLen - beforeLen, data.size());
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
  }
}

// ============================
// Direct Compression - Corner Cases
// ============================

// Test that setting body() below minBytes threshold does NOT trigger direct compression (Auto mode)
TEST_F(HttpResponseTest, Body_BelowMinBytes_NoDirectCompression) {
  compressionConfig.minBytes = 2048;
  const std::string body(1024, 'A');  // Below 2048 threshold
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(body, http::ContentTypeTextPlain);

    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.bodyInMemoryLength(), body.size());
    EXPECT_EQ(resp.bodyInMemory(), body);
    EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  }
}

// Test that DirectCompressionMode::On bypasses minBytes threshold
TEST_F(HttpResponseTest, Body_OnMode_BypassesMinBytes) {
  compressionConfig.minBytes = 2048;
  const std::string body(256, 'B');  // Well below 2048 threshold
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.directCompressionMode(DirectCompressionMode::On);

    resp.body(body, http::ContentTypeTextPlain);
    FinalizeCompressedBody(resp);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_LT(resp.bodyInMemoryLength(), body.size());
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
  }
}

// Test DirectCompressionMode::Off disables even with large body
TEST_F(HttpResponseTest, Body_OffMode_NoCompression) {
  const std::string body(4096, 'C');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.directCompressionMode(DirectCompressionMode::Off);

    resp.body(body, http::ContentTypeTextPlain);

    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.bodyInMemoryLength(), body.size());
    EXPECT_EQ(resp.bodyInMemory(), body);
    EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  }
}

// Test: reset body multiple times, each time re-initiating streaming compression
TEST_F(HttpResponseTest, Body_ResetMultipleTimes_ReinitiatesCompression) {
  const std::string body1(2048, 'X');
  const std::string body2(4096, 'Y');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    // First body set
    resp.body(std::string_view{body1}, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));

    // Reset with a different body
    resp.body(std::string_view{body2}, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    FinalizeCompressedBody(resp);

    // Verify we can decompress and get body2 (not body1)
    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), body2);
  }
}

// Test: set body, then reset to empty body, verify Content-Encoding removed
TEST_F(HttpResponseTest, Body_SetThenClear_RemovesEncodingHeaders) {
  const std::string body(2048, 'A');
  for (bool addVary : {false, true}) {
    for (Encoding enc : test::SupportedEncodings()) {
      HttpResponse resp = makePrepared(PreparedOptions{.addVaryAcceptEncoding = addVary, .expectedEncoding = enc});

      resp.body(body, http::ContentTypeTextPlain);
      EXPECT_TRUE(IsAutomaticDirectCompression(resp));
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
      if (addVary) {
        EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), http::AcceptEncoding);
      } else {
        EXPECT_FALSE(resp.hasHeader(http::Vary));
      }

      // Clear the body
      resp.body("", http::ContentTypeTextPlain);
      EXPECT_FALSE(IsAutomaticDirectCompression(resp));
      EXPECT_FALSE(resp.hasBody());
      EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
      EXPECT_FALSE(resp.hasHeader(http::Vary));
    }
  }
}

// Test: set body with compression, then reset to small body (below minBytes), verify headers removed
TEST_F(HttpResponseTest, Body_CompressedThenSmall_RemovesEncodingHeaders) {
  const std::string largeBody(2048, 'L');
  const std::string smallBody = "tiny";
  for (bool addVary : {false, true}) {
    for (Encoding enc : test::SupportedEncodings()) {
      HttpResponse resp = makePrepared(PreparedOptions{.addVaryAcceptEncoding = addVary, .expectedEncoding = enc});

      resp.body(std::string_view{largeBody}, http::ContentTypeTextPlain);
      EXPECT_TRUE(IsAutomaticDirectCompression(resp));
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
      if (addVary) {
        EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), http::AcceptEncoding);
      } else {
        EXPECT_FALSE(resp.hasHeader(http::Vary));
      }

      // Reset with a small body below threshold
      resp.body(smallBody, http::ContentTypeTextPlain);
      EXPECT_FALSE(IsAutomaticDirectCompression(resp));
      EXPECT_EQ(resp.bodyInMemory(), smallBody);
      EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
      EXPECT_FALSE(resp.hasHeader(http::Vary));
    }
  }
}

// Test: bodyAppend after body() continues streaming compression
TEST_F(HttpResponseTest, BodyAppend_AfterBody_ContinuesStreaming) {
  const std::string body1(2048, 'A');
  const std::string body2(1024, 'B');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(std::string_view{body1}, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));

    resp.bodyAppend(body2);
    FinalizeCompressedBody(resp);

    EXPECT_LT(resp.bodyInMemoryLength(), body1.size() + body2.size());
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));

    // Verify decompressed content is body1 + body2
    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    std::string expected = body1 + body2;
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), expected);
  }
}

// Test: multiple bodyAppend calls build up streaming compression
TEST_F(HttpResponseTest, BodyAppend_MultipleChunks_StreamingCompression) {
  std::string aaa(1024, 'A');
  std::string bbb(1024, 'B');
  std::string ccc(1024, 'C');
  std::string ddd(1024, 'D');
  std::string expected = aaa + bbb + ccc + ddd;  // Expect all chunks concatenated in decompressed output
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.bodyAppend(aaa, http::ContentTypeTextPlain);
    resp.bodyAppend(bbb);
    resp.bodyAppend(ccc);
    resp.bodyAppend(ddd);
    FinalizeCompressedBody(resp);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_LT(resp.bodyInMemoryLength(), 4096U);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));

    auto decompressed = test::Decompress(enc, resp.bodyInMemory());

    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), expected);
  }
}

// Test: body() after bodyAppend() resets and re-initiates compression
TEST_F(HttpResponseTest, Body_AfterBodyAppend_ResetsCompression) {
  const std::string newBody(3000, 'Z');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.bodyAppend(std::string(2048, 'X'), http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));

    // Now reset with body()
    resp.body(std::string_view{newBody}, http::ContentTypeTextPlain);
    FinalizeCompressedBody(resp);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), newBody);
  }
}

// Test: bodyInlineAppend during active streaming compression fallback path
TEST_F(HttpResponseTest, BodyInlineAppend_DuringStreamingCompression) {
  const std::string initialBody(2048, 'A');
  const std::string appendData(512, 'A');
  const std::string expected = initialBody + appendData;

  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(std::string_view{initialBody}, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));

    // Use bodyInlineAppend - this triggers the decompress-and-append path
    for (std::size_t i = 0; i < 2UL * appendData.size(); ++i) {
      resp.bodyInlineAppend(1U, kAppendZeroOrOneA);
    }
    FinalizeCompressedBody(resp);

    // The body should still be compressed
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    EXPECT_LT(resp.bodyInMemoryLength(), initialBody.size() + appendData.size());

    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), expected);
  }
}

// Test: bodyInlineAppend with bytes writer during streaming compression
TEST_F(HttpResponseTest, BodyInlineAppend_BytesWriter_DuringStreamingCompression) {
  const std::string initialBody(1500, 'M');
  const std::vector<std::byte> appendBytes(256, std::byte{'N'});
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(std::string_view{initialBody}, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));

    for (std::size_t i = 0; i < 2UL * appendBytes.size(); ++i) {
      resp.bodyInlineAppend(1U, kAppendZeroOrOneABytes);
    }

    FinalizeCompressedBody(resp);

    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    EXPECT_EQ(decompressed.size(), initialBody.size() + appendBytes.size());
  }
}

// Test: bodyInlineAppend writes zero bytes during streaming compression
TEST_F(HttpResponseTest, BodyInlineAppend_ZeroWritten_DuringStreamingCompression) {
  const std::string initialBody(2048, 'Q');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(std::string_view{initialBody}, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));

    resp.bodyInlineAppend(1U, kAppendZeroOrOneA);
    char dummy{};
    kAppendZeroOrOneA(&dummy);  // dummy call to reset counter
    FinalizeCompressedBody(resp);

    // Body should still be compressed with original data only
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), initialBody);
  }
}

// Test: User-provided Content-Encoding header prevents direct compression
TEST_F(HttpResponseTest, Body_UserContentEncoding_PreventsDirectCompression) {
  const std::string body(4096, 'D');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.headerAddLine(http::ContentEncoding, "identity");
    resp.body(body, http::ContentTypeTextPlain);

    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.bodyInMemory(), body);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), "identity");
  }
}

// Test: encoding headers are not duplicated on body reset
TEST_F(HttpResponseTest, Body_ResetDoesNotDuplicateContentEncoding) {
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.addVaryAcceptEncoding = true, .expectedEncoding = enc});

    // Set body 3 times
    for (int ii = 0; ii < 3; ++ii) {
      const std::string body(2048, static_cast<char>('A' + ii));
      resp.body(body, http::ContentTypeTextPlain);
    }
    FinalizeCompressedBody(resp);

    // Count occurrences of Content-Encoding in headers
    auto flatHeaders = resp.headersFlatView();
    int ceCount = 0;
    int varyCount = 0;
    std::string_view needle = http::ContentEncoding;
    auto pos = flatHeaders.find(needle);
    while (pos != std::string_view::npos) {
      ++ceCount;
      pos = flatHeaders.find(needle, pos + 1);
    }
    needle = http::Vary;
    pos = flatHeaders.find(needle);
    while (pos != std::string_view::npos) {
      ++varyCount;
      pos = flatHeaders.find(needle, pos + 1);
    }
    EXPECT_EQ(ceCount, 1) << "Content-Encoding should appear exactly once";
    EXPECT_EQ(varyCount, 1) << "Vary should appear exactly once";
  }
}

// Test: bodyInlineSet clears direct compression state
TEST_F(HttpResponseTest, BodyInlineSet_AfterDirectCompression_ClearsState) {
  const std::string body(2048, 'A');
  const std::string newBody = "A";
  for (bool bodyInlineSetBytes : {false, true}) {
    for (Encoding enc : test::SupportedEncodings()) {
      HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

      resp.body(body, http::ContentTypeTextPlain);
      EXPECT_TRUE(IsAutomaticDirectCompression(resp));
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));

      // bodyInlineSet replaces the body - it calls removeBodyAndItsHeaders()
      if (bodyInlineSetBytes) {
        resp.bodyInlineSet(1U, kAppendZeroOrOneABytes);
        resp.bodyInlineSet(1U, kAppendZeroOrOneABytes);
      } else {
        resp.bodyInlineSet(1U, kAppendZeroOrOneA);
        resp.bodyInlineSet(1U, kAppendZeroOrOneA);
      }

      // Direct compression state should be cleared
      EXPECT_FALSE(IsAutomaticDirectCompression(resp));
      EXPECT_EQ(resp.bodyInMemory(), newBody);
      EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
    }
  }
}

// Test: captured body (moved string) does NOT use direct compression
TEST_F(HttpResponseTest, Body_CapturedString_NoDirectCompression) {
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(std::string(4096, 'C'));

    // Captured bodies should not trigger direct compression (compressed at finalization instead)
    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
    EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  }
}

// Test: file body does NOT use direct compression
TEST_F(HttpResponseTest, File_NoDirectCompression) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, std::string(2048, 'F'));

  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    File fl(tmp.filePath().string());
    ASSERT_TRUE(fl);

    resp.file(std::move(fl));

    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
    EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  }
}

// Test: Vary header correctly managed alongside existing Vary header
TEST_F(HttpResponseTest, Body_ExistingVaryHeader_Appends) {
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.addVaryAcceptEncoding = true, .expectedEncoding = enc});

    resp.headerAddLine(http::Vary, "Origin");
    const std::string body(2048, 'V');
    resp.body(body, http::ContentTypeTextPlain);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    auto varyValue = resp.headerValueOrEmpty(http::Vary);
    // Vary should contain both Origin and Accept-Encoding
    EXPECT_TRUE(varyValue.contains("Origin"));
    EXPECT_TRUE(varyValue.contains(http::AcceptEncoding));
  }
}

// Test: Content-Type allowlist filtering works in Auto mode
TEST_F(HttpResponseTest, Body_ContentTypeNotInAllowList_NoCompression) {
  compressionConfig.contentTypeAllowList.append("text/html");
  compressionConfig.contentTypeAllowList.append("application/json");

  const std::string body(2048, 'I');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    // image/png is not in the allowlist
    resp.body(body, "image/png");

    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.bodyInMemory(), body);
    EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  }
}

// Test: Content-Type in allowlist allows compression
TEST_F(HttpResponseTest, Body_ContentTypeInAllowList_CompressesBody) {
  compressionConfig.contentTypeAllowList.append("text/html");
  compressionConfig.contentTypeAllowList.append("application/json");

  const std::string body(2048, '{');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(body, "application/json");
    FinalizeCompressedBody(resp);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_LT(resp.bodyInMemoryLength(), body.size());
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
  }
}

// The allowlist compares media types, without their parameters, on both sides.
TEST_F(HttpResponseTest, Body_ContentTypeAllowListIgnoresParameters) {
  compressionConfig.contentTypeAllowList.append("text/html");
  compressionConfig.contentTypeAllowList.append("application/json; charset=utf-8");

  const std::string body(2048, '{');
  for (Encoding enc : test::SupportedEncodings()) {
    for (std::string_view contentType :
         {"text/html; charset=utf-8", "Text/HTML;level=1", "application/json", "application/json;charset=latin1"}) {
      HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
      resp.body(body, contentType);
      FinalizeCompressedBody(resp);

      EXPECT_TRUE(IsAutomaticDirectCompression(resp)) << contentType;
      EXPECT_LT(resp.bodyInMemoryLength(), body.size()) << contentType;
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc)) << contentType;
    }
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.body(body, "text/htmlx; charset=utf-8");
    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
    EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  }
}

// Test: On mode bypasses content type allow list check
TEST_F(HttpResponseTest, Body_OnMode_BypassesContentTypeAllowList) {
  compressionConfig.contentTypeAllowList.append("text/html");

  const std::string body(2048, 'P');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.directCompressionMode(DirectCompressionMode::On);

    resp.body(body, "image/png");  // Not in allowlist
    FinalizeCompressedBody(resp);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_LT(resp.bodyInMemoryLength(), body.size());
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
  }
}

// Test: head method does not trigger compression (no body sent)
TEST_F(HttpResponseTest, Body_HeadMethod_NoDirectCompression) {
  const std::string body(2048, 'H');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.head = true, .expectedEncoding = enc});

    resp.body(body, http::ContentTypeTextPlain);

    // HEAD method should not store body
    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
  }
}

// Test: large body with multiple bodyAppend cycles verifying round-trip
TEST_F(HttpResponseTest, BodyAppend_LargeDataRoundTrip) {
  compressionConfig.minBytes = 256;

  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    std::string expected;
    constexpr int kChunks = 20;
    for (int ii = 0; ii < kChunks; ++ii) {
      std::string chunk(512, static_cast<char>('a' + (ii % 26)));
      if (ii == 0) {
        resp.bodyAppend(chunk, http::ContentTypeTextPlain);
      } else {
        resp.bodyAppend(chunk);
      }
      expected += chunk;
    }
    FinalizeCompressedBody(resp);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_LT(resp.bodyInMemoryLength(), expected.size());

    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), expected);
  }
}

// Test: body() with content type change during body reset keeps correct content type
TEST_F(HttpResponseTest, Body_Reset_ContentTypeUpdated) {
  const std::string bodyA(2048, 'A');
  const std::string bodyB(2048, 'B');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(std::string_view{bodyA}, "text/html");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/html");

    resp.body(std::string_view{bodyB}, "application/json");
    FinalizeCompressedBody(resp);

    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "application/json");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
  }
}

// Test: bodyAppend with content type update during streaming compression
TEST_F(HttpResponseTest, BodyAppend_ContentTypeUpdate_DuringStreaming) {
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.bodyAppend(std::string(2048, 'A'), http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));

    // Append with new content type
    resp.bodyAppend(std::string(512, 'B'), "application/json");
    FinalizeCompressedBody(resp);

    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "application/json");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
  }
}

// Test: trailerAddLine finalizes inline body when direct compression is active
TEST_F(HttpResponseTest, TrailerAddLine_FinalizesDirectCompression) {
  const std::string body(2048, 'T');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(body, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));

    // Adding a trailer should finalize the compressed body
    resp.trailerAddLine("x-checksum", "abc123");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));

    // Verify the body is properly compressed and decompressible
    auto bodyView = resp.bodyInMemory();
    EXPECT_LT(bodyView.size(), body.size());
    auto decompressed = test::Decompress(enc, bodyView);
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), body);
  }
}

// The trailers of an HTTP/1.0 response are dropped: its compressed body, ended by the first trailer, is sent as is.
TEST_F(HttpResponseTest, TrailersOfDirectCompressionDroppedForHttp10) {
  const std::string body(2048, 'T');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.body(body, http::ContentTypeTextPlain);
    ASSERT_TRUE(IsAutomaticDirectCompression(resp));
    resp.trailerAddLine("x-checksum", "abc123");
    const std::string compressed(resp.bodyInMemory());

    const std::string result = concatenated(std::move(resp), {}, kIsHeadMethod, kKeepAlive, kMinCapturedBodySize,
                                            kAddTrailerHeader, http::HTTP_1_0);

    EXPECT_TRUE(result.starts_with("HTTP/1.1 200")) << result;
    EXPECT_TRUE(result.contains(MakeHttp1HeaderLine(http::ContentLength, std::to_string(compressed.size()))));
    EXPECT_FALSE(result.contains(http::TransferEncoding));
    EXPECT_FALSE(result.contains("x-checksum"));
    ASSERT_TRUE(result.ends_with(std::string(http::DoubleCRLF) + compressed));
    const auto decompressed = test::Decompress(enc, std::string_view(result).substr(result.size() - compressed.size()));
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), body);
  }
}

// Test: defaultDirectCompressionMode from CompressionConfig is respected
TEST_F(HttpResponseTest, DefaultDirectCompressionMode_FromConfig) {
  for (Encoding enc : test::SupportedEncodings()) {
    compressionConfig.defaultDirectCompressionMode = DirectCompressionMode::Off;
    HttpResponse resp1 = makePrepared(PreparedOptions{.expectedEncoding = enc});
    EXPECT_EQ(resp1.directCompressionMode(), DirectCompressionMode::Off);

    compressionConfig.defaultDirectCompressionMode = DirectCompressionMode::On;
    HttpResponse resp2 = makePrepared(PreparedOptions{.expectedEncoding = enc});
    EXPECT_EQ(resp2.directCompressionMode(), DirectCompressionMode::On);

    compressionConfig.defaultDirectCompressionMode = DirectCompressionMode::Auto;
    HttpResponse resp3 = makePrepared(PreparedOptions{.expectedEncoding = enc});
    EXPECT_EQ(resp3.directCompressionMode(), DirectCompressionMode::Auto);
  }
}

// Test: switching directCompressionMode at runtime before setting body
// Replacing an uncompressed inline body by one compressed directly adds Content-Encoding (and Vary) before the body
// headers of the replaced body. They used to be appended after Content-Length, and then overwritten by the new body
// headers: the compressed body was sent without its Content-Encoding.
TEST_F(HttpResponseTest, BodyReplacedByDirectlyCompressedBodyKeepsEncodingHeaders) {
  const std::string body(4096, 'S');
  // Without, then with, a Vary header to complete.
  for (const std::string_view userVary : {"", "origin"}) {
    for (Encoding enc : test::SupportedEncodings()) {
      SCOPED_TRACE(std::string(GetEncodingStr(enc)) + " vary=" + std::string(userVary));
      HttpResponse resp = makePrepared(PreparedOptions{.addVaryAcceptEncoding = true, .expectedEncoding = enc});
      if (!userVary.empty()) {
        resp.headerAddLine(http::Vary, userVary);
      }
      resp.body("small", http::ContentTypeTextPlain);  // below minBytes: not compressed
      ASSERT_FALSE(IsAutomaticDirectCompression(resp));
      ASSERT_FALSE(resp.hasHeader(http::ContentEncoding));

      resp.body(body, http::ContentTypeTextPlain);
      ASSERT_TRUE(IsAutomaticDirectCompression(resp));
      FinalizeCompressedBody(resp);

      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
      EXPECT_EQ(resp.headerValueOrEmpty(http::Vary),
                userVary.empty() ? std::string(http::AcceptEncoding)
                                 : std::string(userVary) + ", " + std::string(http::AcceptEncoding));
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), http::ContentTypeTextPlain);
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(resp.bodyInMemoryLength()));
      const std::string_view headers = resp.headersFlatView();
      EXPECT_LT(headers.find(http::ContentEncoding), headers.find(http::ContentType)) << headers;
      EXPECT_LT(headers.find(http::Vary), headers.find(http::ContentType)) << headers;
      EXPECT_EQ(std::string_view(test::Decompress(enc, resp.bodyInMemory())), body);
    }
  }
}

TEST_F(HttpResponseTest, SwitchMode_BeforeBody) {
  const std::string body(4096, 'S');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    EXPECT_EQ(resp.directCompressionMode(), DirectCompressionMode::Auto);

    resp.directCompressionMode(DirectCompressionMode::Off);
    resp.body(body, http::ContentTypeTextPlain);

    EXPECT_FALSE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.bodyInMemory(), body);

    // Switch back and reset body
    resp.directCompressionMode(DirectCompressionMode::Auto);
    resp.body(body, http::ContentTypeTextPlain);
    FinalizeCompressedBody(resp);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_LT(resp.bodyInMemoryLength(), body.size());
  }
}

// Test: rvalue chaining of directCompressionMode
TEST_F(HttpResponseTest, DirectCompressionMode_RvalueChaining) {
  const std::string body(256, 'R');
  for (Encoding enc : test::SupportedEncodings()) {
    auto resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.directCompressionMode(DirectCompressionMode::On);

    std::move(resp).body(body, http::ContentTypeTextPlain);
    // Just verify it doesn't crash - rvalue chain
  }
}

// Test: finalize for HTTP/1.1 with direct compression updates Content-Length
TEST_F(HttpResponseTest, FinalizeHttp1_DirectCompression_UpdatesContentLength) {
  const std::string body(4096, 'F');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(body, http::ContentTypeTextPlain);
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));

    // Do NOT call FinalizeCompressedBody here - finalizeForHttp1 handles it internally
    auto full = concatenated(std::move(resp));

    // Verify the full response is valid and contains compressed body
    EXPECT_TRUE(full.starts_with("HTTP/1.1 200 \r\n"));
    // Headers use lowercase names in internal representation
    const auto contentEncodingLine =
        Format("{}{}{}{}", http::ContentEncoding.get(), http::HeaderSep, GetEncodingStr(enc), http::CRLF);
    EXPECT_TRUE(full.contains(contentEncodingLine));
    EXPECT_TRUE(full.contains("content-length:"));
    // The compressed body should be much smaller
    auto headerEnd = full.find(http::DoubleCRLF);
    ASSERT_NE(headerEnd, std::string::npos);
    auto bodyPart = std::string_view(full).substr(headerEnd + http::DoubleCRLF.size());
    EXPECT_LT(bodyPart.size(), body.size());
  }
}

// Test: body reset cycle: compressed -> empty -> compressed
TEST_F(HttpResponseTest, Body_CompressedEmptyCompressedCycle) {
  const std::string body1(2048, '1');
  const std::string body2(3000, '2');
  for (bool addVary : {false, true}) {
    for (Encoding enc : test::SupportedEncodings()) {
      HttpResponse resp = makePrepared(PreparedOptions{.addVaryAcceptEncoding = addVary, .expectedEncoding = enc});

      // Step 1: Set compressed body
      resp.body(body1, http::ContentTypeTextPlain);
      EXPECT_TRUE(IsAutomaticDirectCompression(resp));
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));

      // Step 2: Clear body
      resp.body("", http::ContentTypeTextPlain);
      EXPECT_FALSE(IsAutomaticDirectCompression(resp));
      EXPECT_FALSE(resp.hasBody());
      EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
      EXPECT_FALSE(resp.hasHeader(http::Vary));

      // Step 3: Set compressed body again
      resp.body(body2, http::ContentTypeTextPlain);
      FinalizeCompressedBody(resp);
      EXPECT_TRUE(IsAutomaticDirectCompression(resp));
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
      if (addVary) {
        EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), http::AcceptEncoding);
      } else {
        EXPECT_FALSE(resp.hasHeader(http::Vary));
      }

      auto decompressed = test::Decompress(enc, resp.bodyInMemory());
      EXPECT_EQ(std::string_view(decompressed), body2);
    }
  }
}

// Test: many rapid body resets don't corrupt state
TEST_F(HttpResponseTest, Body_ManyRapidResets) {
  const std::string finalBody(2048, 'Z');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    for (int ii = 0; ii < 10; ++ii) {
      const std::string body(static_cast<std::size_t>(1024 + (ii * 100)), static_cast<char>('A' + (ii % 26)));
      resp.body(body, http::ContentTypeTextPlain);
      EXPECT_TRUE(IsAutomaticDirectCompression(resp));
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
    }

    // Final body
    resp.body(std::string_view{finalBody}, http::ContentTypeTextPlain);
    FinalizeCompressedBody(resp);

    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), finalBody);
  }
}

// Test: setting custom headers between body resets
TEST_F(HttpResponseTest, Body_ResetWithCustomHeaders_HeadersPreserved) {
  const std::string bodyA(2048, 'A');
  const std::string bodyB(2048, 'B');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.headerAddLine("x-custom", "value1");
    resp.body(std::string_view{bodyA}, http::ContentTypeTextPlain);
    EXPECT_EQ(resp.headerValueOrEmpty("x-custom"), "value1");

    // Reset body
    resp.body(std::string_view{bodyB}, http::ContentTypeTextPlain);
    FinalizeCompressedBody(resp);

    // Custom header should still be present
    EXPECT_EQ(resp.headerValueOrEmpty("x-custom"), "value1");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
  }
}

// Test: CString body with direct compression
TEST_F(HttpResponseTest, Body_CString_DirectCompression) {
  std::string body(2048, 'S');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(body.c_str());
    FinalizeCompressedBody(resp);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_LT(resp.bodyInMemoryLength(), body.size());
    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), body);
  }
}

// Test: bytes span body with direct compression and round-trip
TEST_F(HttpResponseTest, Body_BytesSpan_DirectCompressionRoundTrip) {
  std::vector<std::byte> body(2048, std::byte{'D'});
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});

    resp.body(std::span<const std::byte>(body));
    FinalizeCompressedBody(resp);

    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));

    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    std::string_view expectedStr(reinterpret_cast<const char*>(body.data()), body.size());
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), expectedStr);
  }
}

// =============================================================================
// OTHER TESTS
// =============================================================================

TEST_F(HttpResponseTest, RepeatedGrowShrinkCycles) {
  HttpResponse resp(http::StatusCodeOK, "");
  resp.headerAddLine("x-static", "STATIC");
  resp.header("x-cycle", "A");
  resp.reason("R1");
  resp.header("x-cycle", "ABCDEFGHIJ");
  resp.body("one");
  resp.reason("");
  resp.header("x-cycle", "B");
  resp.body("two-two");
  resp.reason("LONGER-REASON");
  resp.header("x-cycle", "ABCDEFGHIJKLMNOP");
  resp.body("short");
  resp.reason("");
  resp.header("x-cycle", "C");
  resp.body("0123456789ABCDEFGHIJ");
  resp.header("x-cycle", "LONGVALUE-1234567890");
  resp.reason("MID");
  resp.header("x-cycle", "X");
  resp.body("XYZ");
  resp.reason("");
  resp.header("x-cycle", "Z");
  resp.body("END");
  auto full = concatenated(std::move(resp));
  EXPECT_TRUE(full.starts_with("HTTP/1.1 200 \r\n"));
  EXPECT_TRUE(full.contains("x-static: STATIC\r\n"));
  EXPECT_TRUE(full.contains("x-cycle: Z\r\n"));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentType, "text/plain")));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::Connection, "close")));
  EXPECT_TRUE(full.contains(kExpectedDateRaw));
  EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::ContentLength, "3")));
  EXPECT_TRUE(full.ends_with("\r\n\r\nEND"));
}

// =============================================================================
// FUZZ / VALIDATION TESTS - Testing many things together
// =============================================================================

namespace {  // local helpers for fuzz test
struct ParsedResponse {
  int status{};
  std::string reason;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  std::vector<std::pair<std::string, std::string>> trailers;
};

ParsedResponse parseResponse(std::string_view full, bool hasFile) {
  ParsedResponse pr;
  if (!full.starts_with(http::HTTP11SPSv)) {
    throw std::runtime_error("Bad version in response");
  }
  // Extract the status line first (up to CRLF)
  auto firstCRLF = full.find(http::CRLF);
  if (firstCRLF == std::string_view::npos) {
    throw std::runtime_error("Missing CRLF after status line in response");
  }
  std::string_view statusLine = full.substr(0, firstCRLF);  // e.g. HTTP/1.1 200 OK
  // Accept status line with or without reason; minimal validated by prefix & three digits.
  // Parse status code at positions 9..11
  // Extract the three digits after the single space following version
  // Pattern: HTTP/1.1<space><d1><d2><d3>[optional space reason]
  pr.status = std::stoi(std::string(statusLine.substr(9, 3)));
  // Optional reason phrase begins at first space after the status code
  // Expected patterns:
  //   "HTTP/1.1 200"            (no reason)
  //   "HTTP/1.1 200 Reason..."  (reason present)
  // Find first space after status code digits
  if (statusLine.size() > 13 && statusLine[12] == ' ') {
    pr.reason.assign(statusLine.substr(13));
  }
  // Find end of headers (CRLF CRLF) to robustly locate header-body boundary
  std::size_t headerEnd = full.find(http::DoubleCRLF, firstCRLF + 2);
  if (headerEnd == std::string_view::npos) {
    throw std::runtime_error("Missing terminating header block");
  }
  std::size_t cursor = firstCRLF + http::CRLF.size();  // move past CRLF into headers section
  while (cursor < headerEnd) {
    auto eol = full.find(http::CRLF, cursor);
    if (eol == std::string_view::npos || eol > headerEnd) {
      throw std::runtime_error("Invalid header line in response");
    }
    auto line = full.substr(cursor, eol - cursor);
    auto sep = line.find(http::HeaderSep);
    if (sep == std::string_view::npos) {
      log::critical("No separator found in header line: {}", line);
      log::critical("Full response:\n{}", full);
      throw std::runtime_error("No separator in header line in response");
    }
    pr.headers.emplace_back(line.substr(0, sep), line.substr(sep + 2));
    cursor = eol + 2;
  }
  cursor = headerEnd + http::DoubleCRLF.size();  // move past CRLFCRLF into body
  // If Content-Length header present, body length is known; otherwise body is the remainder
  std::size_t contentLen = 0;
  bool hasContentLen = false;
  for (auto& hdr : pr.headers) {
    if (hdr.first == http::ContentLength.get()) {
      EXPECT_EQ(std::from_chars(hdr.second.data(), hdr.second.data() + hdr.second.size(), contentLen).ec, std::errc());
      hasContentLen = true;
      break;
    }
  }

  if (hasContentLen && !hasFile) {
    if (cursor + contentLen > full.size()) {
      throw std::runtime_error("Truncated body");
    }
    pr.body.assign(full.substr(cursor, contentLen));
    cursor += contentLen;
    // After body, there may be optional trailer headers terminated by a blank line (CRLF CRLF).
    // If the next characters are CRLF, there are no trailers: it is the end of the message.
    if (cursor < full.size() && full.substr(cursor, http::CRLF.size()) != http::CRLF) {
      while (true) {
        auto eol = full.find(http::CRLF, cursor);
        if (eol == std::string_view::npos) {
          throw std::runtime_error("No terminating trailer line in response");
        }
        if (eol == cursor) {  // blank line terminator
          break;
        }
        auto line = full.substr(cursor, eol - cursor);
        auto sep = line.find(http::HeaderSep);
        if (sep == std::string_view::npos) {
          throw std::runtime_error("No separator in trailer line in response");
        }
        pr.trailers.emplace_back(std::string(line.substr(0, sep)), std::string(line.substr(sep + http::CRLF.size())));
        cursor = eol + http::CRLF.size();
      }
    }
  } else {
    // No Content-Length header: treat rest as body
    pr.body.assign(full.substr(cursor));
  }
  return pr;
}

const std::pair<std::string, std::string>* FindHeaderCaseInsensitive(const ParsedResponse& pr, std::string_view name) {
  for (const auto& headerPair : pr.headers) {
    if (CaseInsensitiveEqual(headerPair.first, name)) {
      return &headerPair;
    }
  }
  return nullptr;
}

auto ExpectedGlobalHeaderValues(const HttpResponse& resp, const ConcatenatedHeaders& globalHeaders) {
  HashMap<std::string, std::string, CityHash, std::equal_to<>> expected;
  for (std::string_view gh : globalHeaders) {
    std::string_view name = gh.substr(0, gh.find(": "));
    std::string_view value = gh.substr(gh.find(": ") + 2);
    auto opt = resp.headerValue(LowerAsciiKey{name});
    if (opt) {
      expected.emplace(std::string(name), *opt);
    } else {
      expected.emplace(std::string(name), std::string(value));
    }
  }
  return expected;
}

}  // namespace

TEST_F(HttpResponseTest, RandomGlobalHeadersApplyOnce) {
  constexpr int kCases = 64;
  // NOLINTNEXTLINE(bugprone-random-generator-seed)
  std::mt19937 rng(20251115);
  std::uniform_int_distribution<int> globalCountDist(0, 64);
  std::uniform_int_distribution<int> valueLenDist(1, 24);
  std::bernoulli_distribution userOverrideDist(0.35);

  auto makeValue = [&](int len) {
    std::string value;
    value.reserve(static_cast<std::size_t>(len));
    for (int i = 0; i < len; ++i) {
      value.push_back(static_cast<char>('A' + (rng() % 26)));
    }
    return value;
  };

  for (int iter = 0; iter < kCases; ++iter) {
    HttpResponse resp(http::StatusCodeOK);
    resp.body("payload-" + std::to_string(iter));
    ConcatenatedHeaders globalHeaders;
    const int headerCount = globalCountDist(rng);
    for (int headerIdx = 0; headerIdx < headerCount; ++headerIdx) {
      std::string name = "x-global-" + std::to_string(iter) + "-" + std::to_string(headerIdx);
      std::string value = makeValue(valueLenDist(rng));
      std::string header = name;
      header += http::HeaderSep;
      header += value;
      globalHeaders.append(header);
      if (userOverrideDist(rng)) {
        resp.header(LowerAsciiKey{name}, "user-" + value);
      }
    }

    auto expected = ExpectedGlobalHeaderValues(resp, globalHeaders);
    auto serialized = concatenated(std::move(resp), globalHeaders);
    ParsedResponse parsed = parseResponse(serialized, false);

    for (std::string_view gh : globalHeaders) {
      // gh is a string_view of the form "name: Value". Extract the name for comparisons.
      const auto sep = gh.find(http::HeaderSep);
      ASSERT_NE(sep, std::string_view::npos);
      std::string_view name = gh.substr(0, sep);
      const auto* actual = FindHeaderCaseInsensitive(parsed, name);
      ASSERT_NE(actual, nullptr) << "Missing global header: " << name << " in response\n" << serialized;
      auto expIt = expected.find(name);
      ASSERT_NE(expIt, expected.end());
      EXPECT_EQ(actual->second, expIt->second) << "Header mismatch for " << name << " in response\n" << serialized;

      const auto occurrences = std::count_if(parsed.headers.begin(), parsed.headers.end(),
                                             [&](const auto& hdr) { return CaseInsensitiveEqual(hdr.first, name); });
      EXPECT_EQ(occurrences, 1) << "Duplicate copies of global header '" << name << "'";
    }
  }
}

TEST_F(HttpResponseTest, ALotOfGlobalHeaders) {
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine("x-seed", "local-value");
  resp.body("payload");

  constexpr int kGlobalHeaders = HttpServerConfig::kMaxGlobalHeaders;
  // Build concatenated global headers but keep an indexed vector for targeted overrides below.
  std::vector<http::Header> headerVec;
  headerVec.reserve(kGlobalHeaders);
  aeronet::ConcatenatedHeaders globalHeaders;
  for (int headerIdx = 0; headerIdx < kGlobalHeaders; ++headerIdx) {
    std::string name = "x-bulk-" + std::to_string(headerIdx);
    std::string value = "Value-" + std::to_string(headerIdx);
    headerVec.emplace_back(name, value);
    std::string header;
    header.reserve(name.size() + 2 + value.size());
    header.append(name);
    header.append(": ");
    header.append(value);
    globalHeaders.append(header);
  }
  // Force overlap with a couple of entries (exercise dynamic bitmap skip path)
  resp.header(LowerAsciiKey{headerVec[42].name()}, "UserOverride-42");
  resp.header(LowerAsciiKey{headerVec[199].name()}, "UserOverride-199");

  auto expected = ExpectedGlobalHeaderValues(resp, globalHeaders);
  auto serialized = concatenated(std::move(resp), globalHeaders);
  ParsedResponse parsed = parseResponse(serialized, false);

  ASSERT_GE(parsed.headers.size(), static_cast<std::size_t>(kGlobalHeaders));
  for (std::string_view gh : globalHeaders) {
    const auto sep = gh.find(http::HeaderSep);
    ASSERT_NE(sep, std::string_view::npos);
    std::string_view name = gh.substr(0, sep);
    const auto* actual = FindHeaderCaseInsensitive(parsed, name);
    ASSERT_NE(actual, nullptr) << "Missing global header " << name;
    auto expIt = expected.find(name);
    ASSERT_NE(expIt, expected.end());
    EXPECT_EQ(actual->second, expIt->second);
    const auto occurrences = std::count_if(parsed.headers.begin(), parsed.headers.end(),
                                           [&](const auto& hdr) { return CaseInsensitiveEqual(hdr.first, name); });
    EXPECT_EQ(occurrences, 1) << "Header " << name << " appeared " << occurrences << " times";
  }
}

TEST_F(HttpResponseTest, FuzzStructuralValidation) {
  static constexpr int kNbHttpResponses = 500;
  static constexpr int kNbOperationsPerHttpResponse = 50;

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "some data");

  // NOLINTNEXTLINE(bugprone-random-generator-seed)
  std::mt19937 rng(12345);
  std::uniform_int_distribution<int> opDist(0, 9);
  std::uniform_int_distribution<int> smallLen(0, 12);
  std::uniform_int_distribution<int> midLen(0, 24);
  std::uniform_int_distribution<int> globalHeaderCountDist(0, 32);
  std::uniform_int_distribution<int> globalValueLenDist(1, 20);
  std::uniform_int_distribution<int> reuseGlobalNameDist(0, 3);
  auto makeValue = [&](int length) {
    std::string value;
    value.reserve(static_cast<std::size_t>(length));
    for (int i = 0; i < length; ++i) {
      value.push_back(static_cast<char>('A' + (i % 26)));
    }
    return value;
  };
  vector<http::Header> fuzzHeaderVec;
  vector<int> operations;
  for (int caseIndex = 0; caseIndex < kNbHttpResponses; ++caseIndex) {
    ConcatenatedHeaders fuzzGlobalHeaders;

    const int fuzzGlobalCount = globalHeaderCountDist(rng);
    fuzzHeaderVec.clear();
    operations.clear();
    for (int globalIdx = 0; globalIdx < fuzzGlobalCount; ++globalIdx) {
      std::string name = "x-fuzz-global-" + std::to_string(caseIndex) + "-" + std::to_string(globalIdx);
      std::string value = makeValue(globalValueLenDist(rng));
      fuzzHeaderVec.emplace_back(name, value);
      std::string hdr;
      hdr.reserve(name.size() + 2 + value.size());
      hdr.append(name);
      hdr.append(": ");
      hdr.append(value);
      fuzzGlobalHeaders.append(hdr);
    }
    std::string lastReason;
    std::string lastBody;
    std::string lastHeaderKey;
    std::string lastHeaderValue;
    std::string lastTrailerKey;
    std::string lastTrailerValue;
    HttpResponse resp;
    http::StatusCode lastStatus = resp.status();
    for (int step = 0; step < kNbOperationsPerHttpResponse; ++step) {
      const int op = opDist(rng);
      operations.push_back(op);

      // periodic checks
      EXPECT_EQ(resp.status(), lastStatus);
      EXPECT_EQ(resp.reason(), lastReason);
      if (!lastTrailerKey.empty()) {
        EXPECT_EQ(resp.trailerValueOrEmpty(LowerAsciiKey{lastTrailerKey}), lastTrailerValue);
      }

      if (resp.hasBodyFile()) {
        const auto& file = *resp.file();
        const auto sz = file.size();
        EXPECT_EQ(sz, static_cast<std::uint64_t>(lastBody.size()));
        EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "application/octet-stream");
        EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(lastBody.size()));
      } else {
        EXPECT_EQ(resp.bodyLength(), lastBody.size());
        EXPECT_EQ(resp.bodyInMemoryLength(), lastBody.size());
        if (resp.hasBodyInMemory()) {
          EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/plain");
          EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(lastBody.size()));
        } else {
          EXPECT_FALSE(resp.headerValue(http::ContentType));
          EXPECT_FALSE(resp.headerValue(http::ContentLength));
        }
      }

      switch (op) {
        case 0:
          lastHeaderKey = "x-" + std::to_string(step);
          if (!fuzzHeaderVec.empty() && reuseGlobalNameDist(rng) == 0) {
            lastHeaderKey = fuzzHeaderVec[static_cast<uint32_t>(rng() % fuzzHeaderVec.size())].name();
          }
          lastHeaderValue = makeValue(smallLen(rng));
          resp.headerAddLine(LowerAsciiKey{lastHeaderKey}, lastHeaderValue);
          break;
        case 1:
          lastHeaderKey = "u-" + std::string(static_cast<std::size_t>(step % 5), 's');
          if (!fuzzHeaderVec.empty() && reuseGlobalNameDist(rng) == 0) {
            lastHeaderKey = fuzzHeaderVec[static_cast<uint32_t>(rng() % fuzzHeaderVec.size())].name();
          }
          lastHeaderValue = makeValue(midLen(rng));
          resp.header(LowerAsciiKey{lastHeaderKey}, lastHeaderValue);
          break;
        case 2:
          lastReason = makeValue(smallLen(rng));
          resp.reason(lastReason);
          break;
        case 3:
          if (lastTrailerKey.empty()) {
            if (lastBody.empty()) {
              lastBody = makeValue(smallLen(rng));
              resp.body(std::string_view(lastBody));
              EXPECT_EQ(resp.hasBodyInMemory(), !lastBody.empty());
              EXPECT_FALSE(resp.hasBodyFile());
              EXPECT_EQ(resp.hasBody(), !lastBody.empty());
            } else {
              resp.body({});  // empty body
              EXPECT_FALSE(resp.hasBodyInMemory());
              EXPECT_FALSE(resp.hasBodyFile());
              EXPECT_FALSE(resp.hasBody());
              lastBody.clear();
            }
          } else {
            // Once a trailer was set, body cannot be changed
            EXPECT_THROW(resp.body({}), std::logic_error);
          }
          break;
        case 4: {
          static constexpr http::StatusCode opts[]{200, 204, 404, 418};
          lastStatus = opts[static_cast<std::size_t>(step) % std::size(opts)];
          resp.status(lastStatus);
          break;
        }
        case 5:
          if (lastBody.empty()) {
            EXPECT_THROW(resp.trailerAddLine("x-trailer", "value"), std::logic_error);
          } else if (!resp.hasBodyFile()) {
            lastTrailerKey = "x-" + std::to_string(step);
            lastTrailerValue = makeValue(smallLen(rng));
            resp.trailerAddLine(LowerAsciiKey{lastTrailerKey}, lastTrailerValue);
          } else {
            // Once a file body was set, trailers cannot be added
            EXPECT_THROW(resp.trailerAddLine("x-trailer", "value"), std::logic_error);
          }
          break;
        case 6: {  // File
          File file(tmp.filePath().string());
          if (lastTrailerKey.empty()) {
            lastBody = LoadAllContent(file);
            resp.file(std::move(file));
            EXPECT_TRUE(resp.hasBodyFile());
          } else {
            // Once a trailer was set, body cannot be changed
            EXPECT_THROW(resp.file(std::move(file)), std::logic_error);
          }
          break;
        }
        case 7:  // body inline append
          if (!resp.hasBodyFile() && lastTrailerKey.empty()) {
            const auto len = 2UL * static_cast<std::size_t>(midLen(rng));
            for (std::size_t i = 0; i < len; ++i) {
              resp.bodyInlineAppend(len, kAppendZeroOrOneA);
            }
            lastBody.append(std::string(len / 2, 'A'));
          } else {
            // If file body or once a trailer was set, body cannot be changed
            EXPECT_THROW(resp.bodyInlineAppend(1UL, kAppendZeroOrOneA), std::logic_error);
          }
          break;
        case 8: {  // body inline set
          if (lastTrailerKey.empty()) {
            resp.bodyInlineSet(1UL + static_cast<std::size_t>(midLen(rng)), kAppendZeroOrOneA);
            resp.bodyInlineSet(1UL + static_cast<std::size_t>(midLen(rng)), kAppendZeroOrOneA);
            lastBody = "A";
          } else {
            // Once a trailer was set, body cannot be changed
            EXPECT_THROW(resp.bodyInlineSet(1UL, kAppendZeroOrOneA), std::logic_error);
          }
          break;
        }
        case 9: {  // body append string
          if (!resp.hasBodyFile() && lastTrailerKey.empty()) {
            std::string toAppend = makeValue(static_cast<int>(midLen(rng)));
            resp.bodyAppend(toAppend);
            lastBody.append(toAppend);
          } else {
            // Once a trailer was set, body cannot be changed
            EXPECT_THROW(resp.bodyAppend("data"), std::logic_error);
          }
          break;
        }
        default:
          throw std::runtime_error("Invalid random value, update the test");
      }
    }

    const bool hasFile = resp.hasBodyFile();

    // Pre-finalize state checks (reason/body accessible before finalize)
    EXPECT_EQ(resp.status(), lastStatus);
    EXPECT_EQ(resp.reason(), lastReason);
    if (hasFile) {
      EXPECT_FALSE(resp.hasBodyInMemory());
      EXPECT_TRUE(resp.hasBodyFile());
      EXPECT_EQ(LoadAllContent(*resp.file()), lastBody);
    } else {
      EXPECT_EQ(resp.bodyLength(), lastBody.size());
      EXPECT_EQ(resp.bodyInMemoryLength(), lastBody.size());
      EXPECT_FALSE(resp.hasBodyFile());
    }

    auto expectedGlobals = ExpectedGlobalHeaderValues(resp, fuzzGlobalHeaders);

    auto full = concatenated(std::move(resp), fuzzGlobalHeaders);
    ParsedResponse pr = parseResponse(full, hasFile);

    int dateCount = 0;
    int connCount = 0;
    int clCount = 0;
    std::size_t clVal = 0;
    for (auto& headerPair : pr.headers) {
      if (headerPair.first == http::Date.get()) {
        ++dateCount;
      } else if (headerPair.first == http::Connection.get()) {
        ++connCount;
      } else if (headerPair.first == http::ContentLength.get()) {
        ++clCount;
        EXPECT_EQ(
            std::from_chars(headerPair.second.data(), headerPair.second.data() + headerPair.second.size(), clVal).ec,
            std::errc());
      }
    }
    EXPECT_EQ(dateCount, 1);
    EXPECT_EQ(connCount, 1);
    if (!hasFile) {
      // When trailers are present, chunked transfer encoding is used instead of Content-Length
      // per RFC 7230 §4.1.2
      const bool hasTrailers = !lastTrailerKey.empty();
      if (hasTrailers) {
        // With trailers, we use Transfer-Encoding: chunked, not Content-Length
        EXPECT_EQ(clCount, 0);
        EXPECT_TRUE(full.contains(MakeHttp1HeaderLine(http::TransferEncoding, http::chunked)))
            << "Missing Transfer-Encoding: chunked when trailers present";
      } else if (!pr.body.empty()) {
        EXPECT_EQ(clCount, 1);
        if (clVal != pr.body.size()) {
          // Diagnostic: content-length mismatch
          std::string operationsStr;
          for (int op : operations) {
            if (!operationsStr.empty()) {
              operationsStr.append(",");
            }
            operationsStr.append(std::to_string(op));
          }
          ADD_FAILURE() << "Fuzz case " << caseIndex << " operations=[" << operationsStr
                        << "] Content-Length header=" << clVal << " but parsed body size=" << pr.body.size()
                        << "\nFull response:\n"
                        << full;
          return;  // stop early to inspect this failing case
        }
        EXPECT_EQ(clVal, pr.body.size());
      } else {
        // Empty body: an allowed status now synthesizes `Content-Length: 0` (keep-alive framing).
        // Body-less statuses (204, and by RFC also 1xx/304) must not carry it. The fuzz only exercises
        // {200, 204, 404, 418}, so 204 is the sole excluded case here.
        const bool statusAllowsCL0 = lastStatus >= 200 && lastStatus != 204 && lastStatus != 304;
        if (statusAllowsCL0) {
          EXPECT_EQ(clCount, 1);
          EXPECT_EQ(clVal, 0U);
        } else {
          EXPECT_EQ(clCount, 0);
        }
      }
    }

    if (!lastHeaderKey.empty()) {
      std::string needle = lastHeaderKey;
      needle.append(http::HeaderSep).append(lastHeaderValue);
      EXPECT_TRUE(full.contains(needle)) << "Missing last header '" << needle << "' in: " << full;
    }
    if (!lastTrailerKey.empty()) {
      std::string needle = lastTrailerKey;
      needle.append(http::HeaderSep).append(lastTrailerValue);
      EXPECT_TRUE(full.contains(needle)) << "Missing last trailer '" << needle << "' in: " << full;
    }

    for (const auto& gh : fuzzGlobalHeaders) {
      const auto sep = gh.find(": ");
      ASSERT_NE(sep, std::string_view::npos);
      std::string_view name = gh.substr(0, sep);
      const auto* actual = FindHeaderCaseInsensitive(pr, name);
      ASSERT_NE(actual, nullptr) << "Missing fuzz global header " << name;
      auto expIt = expectedGlobals.find(name);
      ASSERT_NE(expIt, expectedGlobals.end());
      EXPECT_EQ(actual->second, expIt->second);
    }
  }
}

// Basic trailer test - verify trailers are appended after body
TEST(HttpResponseTrailers, BasicTrailer) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body("test body");
  EXPECT_FALSE(resp.hasTrailer("x-checksum"));
  resp.trailerAddLine("x-checksum", "abc123");

  EXPECT_EQ(resp.trailerValueOrEmpty("x-another"), "");
  EXPECT_EQ(resp.trailerValueOrEmpty("x-checksum"), "abc123");
  EXPECT_EQ(resp.trailerValue("x-checksum").value_or(""), "abc123");
  EXPECT_FALSE(resp.trailerValue("x-cheksum"));
  EXPECT_TRUE(resp.hasTrailer("x-checksum"));

  // We can't easily test the serialized output without finalizing,
  // but we can verify no exception is thrown
  EXPECT_NO_THROW(resp.trailerAddLine("x-signature", "sha256:..."));
}

// Test trailer with captured body (vector<char>)
TEST(HttpResponseTrailers, CapturedBodyVector) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::vector<char>{'h', 'e', 'l', 'l', 'o'});
  EXPECT_EQ(resp.bodyInMemory(), std::string_view("hello"));
  EXPECT_NO_THROW(resp.trailerAddLine("x-data", "123"));

  resp = HttpResponse{"some body that should be erased"};
  resp.body(std::vector<char>{});  // empty body
  EXPECT_EQ(resp.bodyInMemory(), std::string_view());
  EXPECT_THROW(resp.trailerAddLine("x-data", "123"), std::logic_error);
}

// Test multiple trailers
TEST(HttpResponseTrailers, MultipleTrailers) {
  HttpResponse resp("body");
  resp.trailerAddLine("x-checksum", "abc");
  resp.trailerAddLine("x-timestamp", "2025-10-20T12:00:00Z");
  resp.trailerAddLine("x-custom", "val");
  EXPECT_EQ(resp.trailersFlatView(), "x-checksum: abc\r\nx-timestamp: 2025-10-20T12:00:00Z\r\nx-custom: val\r\n");

  // Rvalue overload
  EXPECT_NO_THROW(HttpResponse(http::StatusCodeOK).body("test").trailerAddLine("x-check", "val"));
}

// -----------------------------------------------------------------------------
// Tests for trailers() retrieval (response-side)
// -----------------------------------------------------------------------------

TEST_F(HttpResponseTest, TrailersFlatView) {
  HttpResponse noBody(http::StatusCodeOK);
  noBody.headerAddLine("x-test", "val");
  EXPECT_TRUE(noBody.trailersFlatView().empty());
  EXPECT_EQ(noBody.bodyInMemory(), std::string_view());

  static constexpr std::string_view kBody = "some-body";
  for (const bool captured : {false, true}) {
    SCOPED_TRACE(captured);
    HttpResponse resp(http::StatusCodeOK);
    if (captured) {
      resp.body(std::string(kBody));
    } else {
      resp.body(kBody);
    }
    EXPECT_TRUE(resp.trailersFlatView().empty());
    EXPECT_EQ(resp.bodyInMemory(), kBody);

    resp.trailerAddLine("x-first", "one");
    resp.trailerAddLine("x-second", "two");
    // Trailers are stored as header lines terminated by CRLF, and are not part of the body.
    EXPECT_EQ(resp.trailersFlatView(), "x-first: one\r\nx-second: two\r\n");
    EXPECT_EQ(resp.bodyInMemory(), kBody);
  }
}

TEST(HttpResponseAppendHeaderValue, AppendsToEmptyHeader) {
  HttpResponse resp;
  resp.headerAppendValue("x-test", "alpha");
  EXPECT_EQ(resp.headerValueOrEmpty("x-test"), "alpha");
}

TEST(HttpResponseAppendHeaderValue, NumericOverloadAndSubsequentAppend) {
  HttpResponse resp;
  resp.headerAppendValue("x-num", 123);
  EXPECT_EQ(resp.headerValueOrEmpty("x-num"), "123");

  resp.headerAppendValue("x-num", 456);
  EXPECT_EQ(resp.headerValueOrEmpty("x-num"), "123, 456");

  resp = HttpResponse{}.headerAppendValue("x-num", 456);
  EXPECT_EQ(resp.headerValueOrEmpty("x-num"), "456");
}

TEST(HttpResponseAppendHeaderValue, VaryMergesAcceptEncoding) {
  HttpResponse resp;
  resp.header(http::Vary, http::Origin);
  resp.headerAppendValue(http::Vary, http::AcceptEncoding);
  std::string expectedVary(http::Origin);
  expectedVary += ", ";
  expectedVary += http::AcceptEncoding;
  EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), expectedVary);
}

TEST_F(HttpResponseTest, FinalizeHeadersAndBody_NoHeadersIsNoop) {
  HttpResponse resp(http::StatusCodeOK);
  // No headers added -> no-op
  FinalizeHeadersAndBody(resp);
  EXPECT_TRUE(resp.headersFlatView().empty());
}

TEST_F(HttpResponseTest, FinalizeHeadersAndBody_DirectCompressionFinalization) {
  // Set a body large enough to be compressed
  const std::string body(4096, 'C');
  for (bool addVary : {false, true}) {
    for (bool addTrailers : {false, true}) {
      for (Encoding enc : test::SupportedEncodings()) {
        HttpResponse resp = makePrepared(PreparedOptions{.addVaryAcceptEncoding = addVary, .expectedEncoding = enc});
        resp.directCompressionMode(DirectCompressionMode::On);  // Force direct compression

        resp.body(body, http::ContentTypeTextPlain);

        // Verify direct compression is active before finalization
        EXPECT_TRUE(IsAutomaticDirectCompression(resp));
        EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
        if (addVary) {
          EXPECT_TRUE(resp.headerValueOrEmpty(http::Vary).contains(http::AcceptEncoding));
        } else {
          EXPECT_FALSE(resp.headerValue(http::Vary));
        }
        if (addTrailers) {
          resp.trailerAddLine("x-trailer", "value");
        } else {
          EXPECT_EQ(resp.trailersSize(), 0U);
        }

        const auto compressedBodySize = resp.bodyInMemoryLength();
        EXPECT_LT(compressedBodySize, body.size());  // Should be compressed

        FinalizeHeadersAndBody(resp);

        // Verify header names are lowercased
        std::string headers(resp.headersFlatView());
        // Content-Encoding header should be present and lowercase
        EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine("content-encoding", GetEncodingStr(enc))));
        // Should not contain uppercase version
        EXPECT_FALSE(headers.contains("Content-Encoding:"));

        // Verify content type header is also lowercased
        EXPECT_TRUE(headers.contains("content-type:"));
        EXPECT_FALSE(headers.contains("Content-Type:"));

        if (addVary) {
          EXPECT_TRUE(resp.headerValueOrEmpty(http::Vary).contains(http::AcceptEncoding));
        } else {
          EXPECT_FALSE(resp.headerValue(http::Vary));
        }

        // Decompress and verify original body is recovered
        auto decompressed = test::Decompress(enc, resp.bodyInMemory());
        EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), body);
      }
    }
  }
}

TEST_F(HttpResponseTest, FinalizeHeadersAndBody_DirectCompressionPreservesNormalizedHeaders) {
  // Lower-case custom names remain unchanged while compression is finalized.
  const std::string body(2048, 'D');
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse resp = makePrepared(PreparedOptions{.expectedEncoding = enc});
    resp.directCompressionMode(DirectCompressionMode::On);

    resp.headerAddLine("x-custom-header", "ValuePreserved");
    resp.headerAddLine("cache-control", "max-age=3600");

    resp.body(body, http::ContentTypeApplicationJson);

    // Verify setup
    EXPECT_TRUE(IsAutomaticDirectCompression(resp));
    EXPECT_EQ(resp.trailersSize(), 0U);

    FinalizeHeadersAndBody(resp);

    std::string headers(resp.headersFlatView());

    EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine("x-custom-header", "ValuePreserved")));
    EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine("cache-control", "max-age=3600")));
    EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine(http::ContentEncoding, GetEncodingStr(enc))));
    EXPECT_TRUE(headers.contains(MakeHttp1HeaderLine(http::ContentType, "application/json")));

    // Verify compression still works
    auto decompressed = test::Decompress(enc, resp.bodyInMemory());
    EXPECT_EQ(std::string_view(decompressed.data(), decompressed.size()), body);
  }
}

TEST_F(HttpResponseTest, FinalizeHeadersAndBody_NoDirectCompressionNoTrailers_Idempotent) {
  // Test that finalizeForHttp2 can be called multiple times without issues
  // when there's no direct compression and no trailers
  HttpResponse resp = makePrepared(PreparedOptions{});
  resp.directCompressionMode(DirectCompressionMode::Off);  // No compression

  resp.headerAddLine("x-test", "Value");
  resp.body("Hello World", "text/plain");

  // Call finalize multiple times
  FinalizeHeadersAndBody(resp);
  std::string firstHeaders(resp.headersFlatView());

  FinalizeHeadersAndBody(resp);
  std::string secondHeaders(resp.headersFlatView());

  // Should be identical
  EXPECT_EQ(firstHeaders, secondHeaders);
  EXPECT_TRUE(firstHeaders.contains(MakeHttp1HeaderLine("x-test", "Value")));
}

// =============================================================================
// Tests for automatic chunked encoding conversion when trailers are present
// Per RFC 7230 §4.1.2, trailers require chunked transfer encoding
// =============================================================================

TEST_F(HttpResponseTest, FinalizationCombinations) {
  static constexpr std::size_t kMinCapturedBodySz[]{1UL, 4096UL};
  static constexpr std::string_view kConcatenatedGlobalHeaders[]{
      "",
      "server: aeronet\r\n",
      "x-custom: value\r\nx-another: another-value\r\n",
  };

  // This test covers ALL combinations of:
  // - prepared vs non-prepared response
  // - knownAddTrailerAtConstruction true/false
  // - HEAD vs non-HEAD request
  // - keep-alive vs close connection
  // - addTrailerHeader true/false
  // - minCapturedBodySz small/large (inline vs captured body)
  // - various global headers (none, one, multiple)
  for (std::string_view globalHeaders : kConcatenatedGlobalHeaders) {
    PreparedOptions opts;
    for (std::string_view tmp = globalHeaders; !tmp.empty();) {
      const auto crlfPos = tmp.find(http::CRLF);
      ASSERT_NE(crlfPos, std::string_view::npos);
      opts.gh.append(tmp.substr(0, crlfPos));
      tmp.remove_prefix(crlfPos + http::CRLF.size());
    }
    for (bool isPrepared : {true, false}) {
      for (bool head : {true, false}) {
        opts.head = head;
        for (bool keepAlive : {true, false}) {
          for (bool addTrailerHeader : {true, false}) {
            opts.addTrailerHeader = addTrailerHeader;
            for (std::size_t minCapturedBodySz : kMinCapturedBodySz) {
              // Captured body
              std::string_view bodySv = "CapturedData12345";  // 17 bytes
              HttpResponse resp = isPrepared ? makePrepared(opts) : HttpResponse{};
              resp.body(std::string(bodySv));  // 17 bytes = 0x11
              resp.trailerAddLine("x-sig", "sig-value");
              resp.trailerAddLine("x-sig-2", "sig-value-2");

              std::string result =
                  concatenated(std::move(resp), opts.gh, head, keepAlive, minCapturedBodySz, addTrailerHeader);

              std::string exp;
              exp.reserve(result.size());
              exp += "HTTP/1.1 200 \r\n";

              exp += MakeHttp1HeaderLine(http::Date, "Thu, 01 Jan 1970 00:00:00 GMT");
              if (isPrepared) {
                exp += globalHeaders;
              }
              if (addTrailerHeader && head && isPrepared) {
                exp += MakeHttp1HeaderLine(http::Trailer, "x-sig, x-sig-2");
              }
              exp += MakeHttp1HeaderLine(http::ContentType, "text/plain");
              if (addTrailerHeader && (!head || !isPrepared)) {
                exp += MakeHttp1HeaderLine(http::Trailer, "x-sig, x-sig-2");
              }
              if (head) {
                exp += MakeHttp1HeaderLine(http::ContentLength, std::to_string(bodySv.size()));
              } else {
                exp += MakeHttp1HeaderLine(http::TransferEncoding, http::chunked);
              }

              if (!isPrepared) {
                exp += globalHeaders;
              }
              if (!keepAlive) {
                exp += MakeHttp1HeaderLine(http::Connection, http::close);
              }
              exp += "\r\n";

              if (!head) {
                // 17 in hex = 0x11 = "11"
                exp += "11\r\n";
                exp += bodySv;
                exp += "\r\n";
                exp += "0\r\n";
                exp += "x-sig: sig-value\r\n";
                exp += "x-sig-2: sig-value-2\r\n";
                exp += "\r\n";
              }

              ASSERT_EQ(result, exp) << "Failed with keepAlive=" << keepAlive
                                     << " addTrailerHeader=" << addTrailerHeader
                                     << " inlineBody=" << (minCapturedBodySz == 1) << " globalHeaders=["
                                     << globalHeaders << "]" << " head=" << head;

              // Inline body
              resp = isPrepared ? makePrepared(opts) : HttpResponse{};
              resp.body(bodySv).trailerAddLine("x-sig", "sig-value").trailerAddLine("x-sig-2", "sig-value-2");
              result = concatenated(std::move(resp), opts.gh, head, keepAlive, minCapturedBodySz, addTrailerHeader);
              ASSERT_EQ(result, exp) << "Failed with keepAlive=" << keepAlive
                                     << " addTrailerHeader=" << addTrailerHeader
                                     << " inlineBody=" << (minCapturedBodySz == 1) << " globalHeaders=["
                                     << globalHeaders << "]" << " head=" << head;
            }
          }
        }
      }
    }
  }
}

TEST_F(HttpResponseTest, TrailersAutoChunkedMultipleTrailers) {
  HttpResponse resp(http::StatusCodeOK);
  resp.body("test");
  resp.trailerAddLine("trailer-one", "value1");
  resp.trailerAddLine("x-empty", "");
  resp.trailerAddLine("trailer-three", "value3");

  const std::string result = concatenated(std::move(resp));

  EXPECT_TRUE(result.contains(MakeHttp1HeaderLine(http::TransferEncoding, http::chunked)));
  EXPECT_TRUE(result.contains("4\r\ntest\r\n0\r\n"));
  EXPECT_TRUE(result.contains("trailer-one: value1\r\n"));
  EXPECT_TRUE(result.contains("x-empty: \r\n"));
  EXPECT_TRUE(result.contains("trailer-three: value3\r\n"));
}

// RFC 9112 §6.1: an HTTP/1.0 response cannot be chunked. Its trailers are dropped, and its body keeps its
// Content-Length, whatever its storage (inline, captured and kept captured or moved inline at finalization).
TEST_F(HttpResponseTest, TrailersDroppedForHttp10) {
  static constexpr std::string_view kBody = "CapturedData12345";
  enum class BodyKind : std::uint8_t { Inline, String, Vector, UniquePtr };
  for (BodyKind bodyKind : {BodyKind::Inline, BodyKind::String, BodyKind::Vector, BodyKind::UniquePtr}) {
    for (std::size_t minCapturedBodySz : {std::size_t{1}, kMinCapturedBodySize}) {
      for (bool head : {false, true}) {
        for (bool keepAlive : {false, true}) {
          HttpResponse resp(http::StatusCodeOK);
          switch (bodyKind) {
            case BodyKind::Inline:
              resp.body(kBody);
              break;
            case BodyKind::String:
              resp.body(std::string(kBody));
              break;
            case BodyKind::Vector:
              resp.body(std::vector<char>(kBody.begin(), kBody.end()), http::ContentTypeTextPlain);
              break;
            case BodyKind::UniquePtr: {
              auto buf = std::make_unique<char[]>(kBody.size());
              std::ranges::copy(kBody, buf.get());
              resp.body(std::move(buf), kBody.size(), http::ContentTypeTextPlain);
              break;
            }
          }
          resp.trailerAddLine("x-sig", "sig-value").trailerAddLine("x-sig-2", "sig-value-2");

          const std::string result =
              concatenated(std::move(resp), {}, head, keepAlive, minCapturedBodySz, true, http::HTTP_1_0);

          std::string exp("HTTP/1.1 200 \r\n");
          exp += MakeHttp1HeaderLine(http::Date, kDateHeader);
          exp += MakeHttp1HeaderLine(http::ContentType, http::ContentTypeTextPlain);
          exp += MakeHttp1HeaderLine(http::ContentLength, std::to_string(kBody.size()));
          exp += MakeHttp1HeaderLine(http::Connection, keepAlive ? http::keepalive : http::close);
          exp += http::CRLF;
          if (!head) {
            exp += kBody;
          }
          EXPECT_EQ(result, exp) << "bodyKind=" << static_cast<int>(bodyKind)
                                 << " minCapturedBodySz=" << minCapturedBodySz << " head=" << head
                                 << " keepAlive=" << keepAlive;
        }
      }
    }
  }
}

// RFC 9110 §2.5: the status line is HTTP/1.1 whatever the request version. An HTTP/1.1 response persists by default
// (RFC 9112 §9.3): its close is always announced, and its persistence only for an HTTP/1.0 request.
TEST_F(HttpResponseTest, StatusLineIsHttp11WhateverTheRequestVersion) {
  for (http::Version version : {http::HTTP_1_0, http::HTTP_1_1}) {
    for (bool keepAlive : {false, true}) {
      for (std::string_view body : {std::string_view{}, std::string_view{"payload"}}) {
        HttpResponse resp(http::StatusCodeNotFound);
        resp.body(body);
        const std::string result = concatenated(std::move(resp), {}, kIsHeadMethod, keepAlive, kMinCapturedBodySize,
                                                kAddTrailerHeader, version);

        RawChars connectionLine;
        if (!keepAlive) {
          connectionLine = MakeHttp1HeaderLine(http::Connection, http::close);
        } else if (version == http::HTTP_1_0) {
          connectionLine = MakeHttp1HeaderLine(http::Connection, http::keepalive);
        }
        const RawChars contentLengthLine = MakeHttp1HeaderLine(http::ContentLength, std::to_string(body.size()));

        std::string exp("HTTP/1.1 404 \r\n");
        exp += MakeHttp1HeaderLine(http::Date, kDateHeader);
        if (body.empty()) {
          // The Content-Length: 0 of an empty body is synthesized after the Connection header.
          exp += connectionLine;
          exp += contentLengthLine;
        } else {
          exp += MakeHttp1HeaderLine(http::ContentType, http::ContentTypeTextPlain);
          exp += contentLengthLine;
          exp += connectionLine;
        }
        exp += http::CRLF;
        exp += body;
        EXPECT_EQ(result, exp) << "minor=" << static_cast<int>(version.minor()) << " keepAlive=" << keepAlive
                               << " body=" << body;
      }
    }
  }
}

TEST_F(HttpResponseTest, HeadLargeBodyDoesNotGrowInlineCapacity) {
  HttpResponse resp = makePrepared(PreparedOptions{.head = true});

  const auto initialCapacity = resp.capacityInlined();
  const std::string bigBody(1UL << 20U, 'x');

  resp.body(bigBody, http::ContentTypeTextPlain);

  EXPECT_EQ(resp.bodyLength(), bigBody.size());
  EXPECT_LT(resp.capacityInlined(), bigBody.size());
  EXPECT_LE(resp.capacityInlined(), initialCapacity + 512U);
}

TEST_F(HttpResponseTest, HeadLargeCapturedBodyDoesNotGrowInlineCapacity) {
  HttpResponse resp = makePrepared(PreparedOptions{.head = true});

  const auto initialCapacity = resp.capacityInlined();
  std::vector<char> bigBody(1UL << 20U, 'y');

  resp.body(std::move(bigBody), http::ContentTypeTextPlain);

  EXPECT_EQ(resp.bodyLength(), 1U << 20U);
  EXPECT_LT(resp.capacityInlined(), 1U << 20U);
  EXPECT_LE(resp.capacityInlined(), initialCapacity + 512U);
}

// Like body(), the prepared constructor with a body (HttpRequestView::makeResponse(body)) only stores the size of the
// body of a HEAD message, which can then be appended to.
TEST_F(HttpResponseTest, HeadPreparedConstructorWithBodyStoresItsSizeOnly) {
  const std::string largeBody(1UL << 20U, 'x');
  for (std::string_view body : {std::string_view{"abc"}, std::string_view{largeBody}}) {
    SCOPED_TRACE(body.size());
    HttpResponse resp = makePrepared(PreparedOptions{.head = true}, http::StatusCodeOK, body);
    HttpResponse expected = makePrepared(PreparedOptions{.head = true});
    expected.body(body);
    EXPECT_EQ(resp.headersFlatView(), expected.headersFlatView());
    EXPECT_EQ(resp.bodyLength(), body.size());
    EXPECT_FALSE(resp.hasBodyInlined());
    EXPECT_LT(resp.capacityInlined(), 1024U);

    resp.bodyAppend("more");
    expected.bodyAppend("more");
    EXPECT_EQ(resp.bodyLength(), body.size() + 4U);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), std::to_string(body.size() + 4U));
    EXPECT_EQ(concatenated(std::move(resp), {}, true), concatenated(std::move(expected), {}, true));
  }
}

TEST_F(HttpResponseTest, HeadBodyInlineAppend) {
  for (bool useBytes : {false, true}) {
    for (bool prepared : {true, false}) {
      HttpResponse resp = prepared ? makePrepared(PreparedOptions{.head = true}) : HttpResponse{};

      if (useBytes) {
        resp.bodyInlineAppend(2UL, kAppendZeroOrOneABytes);
        resp.bodyInlineAppend(2UL, kAppendZeroOrOneABytes);
      } else {
        resp.bodyInlineAppend(2UL, kAppendZeroOrOneA);
        resp.bodyInlineAppend(2UL, kAppendZeroOrOneA);
      }
      if (prepared) {
        EXPECT_EQ(resp.bodyInMemory(), std::string_view(""));
      } else {
        EXPECT_EQ(resp.bodyInMemory(), std::string_view("A"));
      }

      if (useBytes) {
        resp.bodyInlineAppend(2UL, kAppendZeroOrOneABytes, "text/custom");
        resp.bodyInlineAppend(2UL, kAppendZeroOrOneABytes, "text/custom");
      } else {
        resp.bodyInlineAppend(2UL, kAppendZeroOrOneA, "text/custom");
        resp.bodyInlineAppend(2UL, kAppendZeroOrOneA, "text/custom");
      }
      if (prepared) {
        EXPECT_EQ(resp.bodyInMemory(), std::string_view(""));
      } else {
        EXPECT_EQ(resp.bodyInMemory(), std::string_view("AA"));
      }
      resp.trailerAddLine("x-test", "value");

      std::string result = concatenated(std::move(resp), {}, true);

      EXPECT_EQ(result,
                "HTTP/1.1 200 \r\ndate: Thu, 01 Jan 1970 00:00:00 GMT\r\ncontent-type: text/custom\r\ncontent-length: "
                "2\r\nconnection: close\r\n\r\n")
          << "failed for prepared=" << prepared;
    }
  }
}

TEST_F(HttpResponseTest, HeadBodyAppend) {
  for (bool prepared : {true, false}) {
    HttpResponse resp = prepared ? makePrepared(PreparedOptions{.head = true}) : HttpResponse{};

    resp.bodyAppend("");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "");
    resp.bodyAppend("A");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/plain");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "1");
    if (prepared) {
      EXPECT_EQ(resp.bodyInMemory(), std::string_view(""));
    } else {
      EXPECT_EQ(resp.bodyInMemory(), std::string_view("A"));
    }

    resp.bodyAppend("");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/plain");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "1");
    resp.bodyAppend("A");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentType), "text/plain");
    EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "2");
    if (prepared) {
      EXPECT_EQ(resp.bodyInMemory(), std::string_view(""));
    } else {
      EXPECT_EQ(resp.bodyInMemory(), std::string_view("AA"));
    }
    // We cannot infer anything for the capacity, because we don't know in advance how many bytes the user will
    // actually append

    resp.trailerAddLine("x-test", "value");

    std::string result = concatenated(std::move(resp), {}, true);

    EXPECT_EQ(result,
              "HTTP/1.1 200 \r\ndate: Thu, 01 Jan 1970 00:00:00 GMT\r\ncontent-type: text/plain\r\ncontent-length: "
              "2\r\nconnection: close\r\n\r\n")
        << "failed for prepared=" << prepared;
  }
}

TEST_F(HttpResponseTest, HeadBodyInlineSet) {
  for (bool useBytes : {false, true}) {
    for (bool prepared : {true, false}) {
      HttpResponse resp = prepared ? makePrepared(PreparedOptions{.head = true}) : HttpResponse{};

      if (useBytes) {
        resp.bodyInlineSet(2UL, kAppendZeroOrOneA);
      } else {
        resp.bodyInlineSet(2UL, kAppendZeroOrOneABytes);
      }

      EXPECT_FALSE(resp.hasHeader(http::ContentType));
      EXPECT_FALSE(resp.hasHeader(http::ContentLength));
      EXPECT_EQ(resp.bodyInMemoryLength(), 0);
      if (useBytes) {
        resp.bodyInlineSet(2UL, kAppendZeroOrOneA);
      } else {
        resp.bodyInlineSet(2UL, kAppendZeroOrOneABytes);
      }
      EXPECT_TRUE(resp.hasHeader(http::ContentType));
      EXPECT_TRUE(resp.hasHeader(http::ContentLength));
      EXPECT_EQ(resp.bodyInMemoryLength(), 1);
      if (prepared) {
        EXPECT_EQ(resp.bodyInMemory(), std::string_view(""));
      } else {
        EXPECT_EQ(resp.bodyInMemory(), std::string_view("A"));
      }

      if (useBytes) {
        resp.bodyInlineSet(2UL, kAppendZeroOrOneA);
      } else {
        resp.bodyInlineSet(2UL, kAppendZeroOrOneABytes);
      }
      EXPECT_FALSE(resp.hasHeader(http::ContentType));
      EXPECT_FALSE(resp.hasHeader(http::ContentLength));
      EXPECT_EQ(resp.bodyInMemoryLength(), 0);
      if (useBytes) {
        resp.bodyInlineSet(2UL, kAppendZeroOrOneA, "text/custom");
      } else {
        resp.bodyInlineSet(2UL, kAppendZeroOrOneABytes, "text/custom");
      }
      EXPECT_TRUE(resp.hasHeader(http::ContentType));
      EXPECT_TRUE(resp.hasHeader(http::ContentLength));
      EXPECT_EQ(resp.bodyInMemoryLength(), 1);
      if (prepared) {
        EXPECT_EQ(resp.bodyInMemory(), std::string_view(""));
      } else {
        EXPECT_EQ(resp.bodyInMemory(), std::string_view("A"));
      }
      std::string result = concatenated(std::move(resp), {}, true);

      EXPECT_EQ(result,
                "HTTP/1.1 200 \r\ndate: Thu, 01 Jan 1970 00:00:00 GMT\r\ncontent-type: text/custom\r\ncontent-length: "
                "1\r\nconnection: close\r\n\r\n")
          << "failed for prepared=" << prepared;
    }
  }
}

TEST_F(HttpResponseTest, TrailersAutoChunkedPreservesOtherHeaders) {
  HttpResponse resp(http::StatusCodeOK);
  resp.header("x-custom", "custom-value");
  resp.body(R"({"key":"value"})", "application/json");
  resp.trailerAddLine("x-hash", "sha256:...");

  const std::string result = concatenated(std::move(resp));

  // Other headers should be preserved
  EXPECT_TRUE(result.contains(MakeHttp1HeaderLine("x-custom", "custom-value")));
  EXPECT_TRUE(result.contains(MakeHttp1HeaderLine(http::ContentType, "application/json")));
  // But Content-Length should be replaced with Transfer-Encoding
  EXPECT_FALSE(result.contains(http::ContentLength));
  EXPECT_TRUE(result.contains(MakeHttp1HeaderLine(http::TransferEncoding, http::chunked)));
}

TEST_F(HttpResponseTest, NoTrailersNoChunkedConversion) {
  static constexpr bool kConnection[]{true, false};

  for (const bool captured : {false, true}) {
    for (const bool keepAlive : kConnection) {
      // Verify that responses without trailers still use Content-Length
      const std::string result =
          captured ? concatenated(HttpResponse{}.body(std::string("no-trailers-body")), {}, false, keepAlive, 1UL)
                   : concatenated(HttpResponse("no-trailers-body"), {}, false, keepAlive);

      EXPECT_TRUE(result.contains(MakeHttp1HeaderLine(http::ContentLength, "16")));
      if (!keepAlive) {
        EXPECT_TRUE(result.contains(MakeHttp1HeaderLine(http::Connection, http::close)));
      }
      EXPECT_FALSE(result.contains(MakeHttp1HeaderLine(http::TransferEncoding, http::chunked)));
      // Body should not be chunked
      EXPECT_FALSE(result.contains("10\r\nno-trailers-body\r\n"));
      EXPECT_TRUE(result.ends_with("\r\n\r\nno-trailers-body"));
    }
  }
}

TEST_F(HttpResponseTest, TrailersAutoChunkedVectorAndBytesSpanBodies) {
  for (const bool vectorBody : {true, false}) {
    SCOPED_TRACE(vectorBody);
    static constexpr std::string_view kData = "ABCD";
    HttpResponse resp(http::StatusCodeOK);
    if (vectorBody) {
      resp.body(std::vector<char>(kData.begin(), kData.end()));
    } else {
      resp.body(std::span<const std::byte>(reinterpret_cast<const std::byte*>(kData.data()), kData.size()));
    }
    resp.trailerAddLine("x-check", "done");

    const std::string result = concatenated(std::move(resp));

    EXPECT_TRUE(result.contains(MakeHttp1HeaderLine(http::TransferEncoding, http::chunked)));
    EXPECT_TRUE(result.contains("4\r\nABCD\r\n0\r\n"));
    EXPECT_TRUE(result.contains("x-check: done\r\n"));
  }
}

TEST_F(HttpResponseTest, TrailersAutoChunkedUniquePtrBody) {
  for (bool head : {false, true}) {
    const char data[] = "Hello";
    auto bodyPtr = std::make_unique<char[]>(sizeof(data));
    std::ranges::copy(data, bodyPtr.get());

    auto resp = makePrepared(PreparedOptions{.head = head});
    resp.body(std::move(bodyPtr), sizeof(data) - 1);
    resp.trailerAddLine("x-final", "yes");

    const std::string result = concatenated(std::move(resp), {}, head);

    EXPECT_EQ(result.contains(MakeHttp1HeaderLine(http::TransferEncoding, http::chunked)), !head);
    if (head) {
      char dataSzBuf[std::numeric_limits<std::size_t>::digits10 + 1];
      const char* pEnd = std::to_chars(dataSzBuf, dataSzBuf + sizeof(dataSzBuf), sizeof(data) - 1).ptr;
      EXPECT_TRUE(result.contains(MakeHttp1HeaderLine(http::ContentLength, std::string_view(dataSzBuf, pEnd))));
      EXPECT_FALSE(result.contains("5\r\nHello\r\n0\r\n"));
      EXPECT_FALSE(result.contains("x-final: yes\r\n"));
      EXPECT_TRUE(result.ends_with("\r\n\r\n"));
    } else {
      EXPECT_FALSE(result.contains(http::ContentLength));
      EXPECT_TRUE(result.contains("5\r\nHello\r\n0\r\n"));
      EXPECT_TRUE(result.contains("x-final: yes\r\n"));
    }
  }
}

TEST_F(HttpResponseTest, TrailersAutoChunkedBodySizeEdgeCases) {
  // Test with body sizes that are powers of 16 to verify hex encoding
  for (int sz : {1, 15, 16, 255, 256, 4095, 4096}) {
    const std::string body(static_cast<std::size_t>(sz), 'X');
    HttpResponse resp(http::StatusCodeOK);
    resp.body(body);
    resp.trailerAddLine("x-size", std::to_string(sz));

    const std::string result = concatenated(std::move(resp));

    EXPECT_TRUE(result.contains(MakeHttp1HeaderLine(http::TransferEncoding, http::chunked)))
        << "Failed for size " << sz;
    EXPECT_FALSE(result.contains(http::ContentLength)) << "Failed for size " << sz;
    // Verify the last-chunk marker is present
    EXPECT_TRUE(result.contains("\r\n0\r\n")) << "Missing last-chunk for size " << sz;
  }
}

// RFC 9112 §6.1, §9.6: the server writes the framing (Content-Length, or Transfer-Encoding: chunked) and the connection
// management headers. A value set by a handler would send two framings, or contradict the server (a second Connection,
// Date or Trailer): every header setter refuses the reserved headers, in every build, with or without a body, and
// leaves the response unchanged.
TEST_F(HttpResponseTest, ReservedHeadersAreRejected) {
  static constexpr std::string_view kReserved[]{
      "connection", "content-length", "content-type", "date", "te", "trailer", "transfer-encoding", "upgrade",
  };
  for (const bool withBody : {false, true}) {
    HttpResponse resp(http::StatusCodeOK);
    if (withBody) {
      resp.body("hello");
    }
    for (const std::string_view name : kReserved) {
      const LowerAsciiKey key{name};
      EXPECT_THROW(resp.headerAddLine(key, "chunked"), std::invalid_argument) << name;
      EXPECT_THROW(resp.headerAddLine(key, 5), std::invalid_argument) << name;
      EXPECT_THROW(resp.header(key, "chunked"), std::invalid_argument) << name;
      EXPECT_THROW(resp.headerAppendValue(key, "chunked"), std::invalid_argument) << name;
      EXPECT_THROW(resp.headerAppendValueIfAbsent(key, "chunked"), std::invalid_argument) << name;
      EXPECT_THROW(HttpResponse("hello").headerAddLine(key, "chunked"), std::invalid_argument) << name;
      const auto writeChunked = [](char* out) -> std::size_t {
        std::memcpy(out, http::chunked.data(), http::chunked.size());
        return http::chunked.size();
      };
      if (withBody) {
        EXPECT_THROW(resp.headerInlineAddLine(key, 7U, writeChunked), std::logic_error) << name;
      } else {
        EXPECT_THROW(resp.headerInlineAddLine(key, 7U, writeChunked), std::invalid_argument) << name;
      }
    }
    const std::string full = concatenated(std::move(resp));  // kKeepAlive is false: the server closes
    EXPECT_FALSE(full.contains("chunked")) << full;
    EXPECT_EQ(CountSubstr(full, "\r\nconnection: "), 1U) << full;
    EXPECT_EQ(CountSubstr(full, "\r\ndate: "), 1U) << full;
    EXPECT_EQ(CountSubstr(full, "\r\ncontent-length: "), 1U) << full;
  }
}

TEST_F(HttpResponseTest, ReservedHeaderErrorNamesTheHeader) {
  HttpResponse resp("hello");
  try {
    resp.headerAddLine(http::TransferEncoding, http::chunked);
    FAIL() << "transfer-encoding accepted";
  } catch (const std::invalid_argument& ex) {
    EXPECT_TRUE(std::string_view(ex.what()).contains("'transfer-encoding'")) << ex.what();
  }
}

// The reserved headers are compared by length first: the names of the same length as one of them are set normally.
TEST_F(HttpResponseTest, NamesOfTheLengthOfAReservedHeaderAreAccepted) {
  static constexpr std::string_view kNotReserved[]{
      "tk",         "etag",         "vary",        "warning",        "refresh",           "keep-alive",
      "set-cookie", "x-request-id", "x-trace-ids", "accept-charset", "if-modified-since",
  };
  HttpResponse resp("hello");
  for (const std::string_view name : kNotReserved) {
    const LowerAsciiKey key{name};
    resp.headerAddLine(key, "1");
    resp.header(key, "2");
    resp.headerAppendValue(key, "3");
  }
  for (const std::string_view name : kNotReserved) {
    EXPECT_EQ(resp.headerValueOrEmpty(LowerAsciiKey{name}), "2, 3") << name;
  }
}

// The trailer header that the server adds itself to a HEAD response with trailers cannot be modified either: it keeps
// announcing the trailer names.
TEST_F(HttpResponseTest, TrailerHeaderOfAHeadResponseCannotBeModified) {
  HttpResponse resp = makePrepared(PreparedOptions{.head = true, .addTrailerHeader = true});
  resp.body("hello");
  resp.trailerAddLine("x-sig", "1");
  ASSERT_EQ(resp.headerValueOrEmpty(http::Trailer), "x-sig");
  EXPECT_THROW(resp.header(http::Trailer, "x-other"), std::invalid_argument);
  EXPECT_THROW(resp.headerAppendValue(http::Trailer, "x-other"), std::invalid_argument);
  EXPECT_THROW(resp.headerAppendValueIfAbsent(http::Trailer, "x-sig"), std::invalid_argument);
  EXPECT_THROW(resp.headerAddLine(http::Trailer, "x-other"), std::invalid_argument);
  resp.trailerAddLine("x-sig-2", "2");
  EXPECT_EQ(resp.headerValueOrEmpty(http::Trailer), "x-sig, x-sig-2");
  EXPECT_EQ(CountSubstr(resp.headersFlatView(), http::Trailer), 1U);
}

// The concatenated headers of the public constructors follow the rules of headerAddLine(): a reserved name would be
// sent twice (two Content-Length fields with different values, RFC 9110 §8.6) or contradict the server.
TEST_F(HttpResponseTest, ConcatenatedHeadersConstructorRejectsReservedHeaders) {
  for (const std::string_view name :
       {"connection", "content-length", "content-type", "date", "te", "trailer", "transfer-encoding", "upgrade"}) {
    const std::string headers = std::string("x-before: 1\r\n").append(name).append(": 3\r\n");
    EXPECT_THROW(HttpResponse(0, http::StatusCodeOK, headers, "hello world"), std::invalid_argument) << name;
    EXPECT_THROW(HttpResponse(0, http::StatusCodeOK, headers), std::invalid_argument) << name;
  }

  const std::string full =
      concatenated(HttpResponse(0, http::StatusCodeOK, "x-before: 1\r\ncontent-language: en\r\n", "hello world"));
  EXPECT_TRUE(full.contains("\r\nx-before: 1\r\ncontent-language: en\r\n")) << full;
  EXPECT_EQ(CountSubstr(full, "\r\ncontent-length: "), 1U) << full;
}

// As with headerAddLine(), a content-encoding given to the constructor disables the automatic compression
// (docs/guides/compression.md): the body is not compressed a second time, under a second content-encoding.
TEST_F(HttpResponseTest, ContentEncodingOfConcatenatedHeadersDisablesCompression) {
  HttpResponse resp(0, http::StatusCodeOK, "x-before: 1\r\ncontent-encoding: gzip\r\n", std::string(4096, 'a'));
  EXPECT_TRUE(resp.hasContentEncoding());
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  EXPECT_EQ(HttpCodec::TryCompressBody(compressionState, test::SupportedEncodings().front(), resp),
            CompressResponseResult::Uncompressed);
#endif
  // Like a content-encoding set before the body, it cannot be changed once the body is set.
  EXPECT_THROW(resp.header(http::ContentEncoding, "br"), std::logic_error);
  const std::string full = concatenated(std::move(resp));
  EXPECT_EQ(CountSubstr(full, "\r\ncontent-encoding: "), 1U) << full.substr(0, full.find(http::DoubleCRLF));
  EXPECT_TRUE(full.ends_with(std::string(4096, 'a')));

  HttpResponse noEncoding(0, http::StatusCodeOK, "x-before: 1\r\n", "hello");
  EXPECT_FALSE(noEncoding.hasContentEncoding());
}

// RFC 9110 §6.5.1: a sender MUST NOT generate a trailer field that framing, routing, authentication or the content
// metadata need before the content (http::IsForbiddenTrailerHeader). Refused in every build, the response unchanged.
TEST_F(HttpResponseTest, ForbiddenTrailersAreRejected) {
  for (const std::string_view name :
       {"content-length", "transfer-encoding", "set-cookie", "content-type", "authorization", "trailer", "host"}) {
    HttpResponse resp("hello");
    EXPECT_THROW(resp.trailerAddLine(LowerAsciiKey{name}, "0"), std::invalid_argument) << name;
    resp.trailerAddLine("x-checksum", "1");
    const std::string full = concatenated(std::move(resp));
    EXPECT_TRUE(full.ends_with("\r\n0\r\nx-checksum: 1\r\n\r\n")) << full;
    EXPECT_FALSE(full.contains(std::string("\r\n").append(name).append(": 0\r\n"))) << full;
  }
}

#ifdef NDEBUG
// LowerAsciiKey only asserts that a dynamic name is in lower case (Debug builds): the setters refuse an upper-case one
// in a Release build, which would escape the reserved names checks (Content-Length next to content-length).
TEST_F(HttpResponseTest, UpperCaseDynamicNamesAreRejectedInRelease) {
  for (const std::string_view name : {"Content-Length", "Transfer-Encoding", "X-Custom"}) {
    HttpResponse resp("hello");
    const LowerAsciiKey key{name};
    EXPECT_THROW(resp.headerAddLine(key, "3"), std::invalid_argument) << name;
    EXPECT_THROW(resp.header(key, "3"), std::invalid_argument) << name;
    EXPECT_THROW(resp.headerAppendValue(key, "3"), std::invalid_argument) << name;
    EXPECT_THROW(resp.trailerAddLine(key, "3"), std::invalid_argument) << name;
    const std::string full = concatenated(std::move(resp));
    EXPECT_FALSE(full.contains(std::string("\r\n").append(name).append(": "))) << full;
  }
}
#endif

// A strong ETag becomes weak for a content encoded by the server (RFC 9110 §8.8.3.3), whatever the body; a weak one, an
// empty one or none are kept as they are.
TEST_F(HttpResponseTest, WeakenStrongETag) {
  for (bool capturedBody : {false, true}) {
    HttpResponse resp(http::StatusCodeOK);
    resp.headerAddLine("x-before", "1").headerAddLine(http::ETag, "\"v1\"").headerAddLine("x-after", "2");
    if (capturedBody) {
      resp.body(std::string(64, 'a'));
    } else {
      resp.body(std::string_view("inline body"));
    }
    resp.trailerAddLine("x-trailer", "t");
    WeakenStrongETag(resp);
    EXPECT_EQ(resp.headerValueOrEmpty(http::ETag), "W/\"v1\"");
    EXPECT_EQ(resp.headerValueOrEmpty("x-before"), "1");
    EXPECT_EQ(resp.headerValueOrEmpty("x-after"), "2");
    EXPECT_EQ(resp.bodyInMemory(), capturedBody ? std::string(64, 'a') : std::string("inline body"));
    EXPECT_EQ(resp.trailerValueOrEmpty("x-trailer"), "t");
    WeakenStrongETag(resp);  // weak already
    EXPECT_EQ(resp.headerValueOrEmpty(http::ETag), "W/\"v1\"");
  }
  HttpResponse noETag("body");
  WeakenStrongETag(noETag);
  EXPECT_FALSE(noETag.hasHeader(http::ETag));
  HttpResponse emptyETag("body");
  emptyETag.headerAddLine(http::ETag, "");
  WeakenStrongETag(emptyETag);
  EXPECT_EQ(emptyETag.headerValueOrEmpty(http::ETag), "");
}

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
// RFC 9110 §12.5.5: a response made for a client accepting no coding, whose body would be compressed for a client
// accepting one, is selected with Accept-Encoding too. With addVaryAcceptEncodingToUncompressed (which the
// AddVaryAcceptEncoding option includes then, see HttpRequestView::makeResponseOptions()), its Vary line is written
// with the body headers, in the room reserved for them: the buffer is not reallocated.
TEST_F(HttpResponseTest, IdentityVariantVariesOnAcceptEncoding) {
  compressionConfig.minBytes = 16;
  const std::string body(32, 'a');
  const PreparedOptions identity{.addVaryAcceptEncoding = true};
  static constexpr std::size_t kVaryLineSize = http::HeaderSize(http::Vary.size(), http::AcceptEncoding.size());

  // Body set by the constructor (makeResponse(body), which decides), inline or captured, also for HEAD.
  for (const bool head : {false, true}) {
    HttpResponse resp =
        makePrepared(PreparedOptions{.head = head, .addVaryAcceptEncoding = true, .varyAcceptEncodingListed = true},
                     http::StatusCodeOK, body);
    EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), http::AcceptEncoding) << head;
    EXPECT_EQ(resp.bodyLength(), body.size());
  }
  const PreparedOptions listed{.addVaryAcceptEncoding = true, .varyAcceptEncodingListed = true};
  HttpResponse inlineBody = makePrepared(listed, http::StatusCodeOK, body);
  EXPECT_EQ(inlineBody.capacityInlined(), inlineBody.sizeInlined());
  EXPECT_TRUE(
      concatenated(std::move(inlineBody)).contains("\r\nvary: accept-encoding\r\ncontent-type: text/plain\r\n"));
  EXPECT_EQ(makePreparedCaptured(listed, http::StatusCodeOK, body).headerValueOrEmpty(http::Vary),
            http::AcceptEncoding);
  // Nothing to write without a body.
  EXPECT_FALSE(makePrepared(listed).hasHeader(http::Vary));

  // Body set later, in the room of HttpResponse::BodySize() and of the Vary line (see HttpRequestView::makeResponse()).
  HttpResponse later =
      makePrepared(identity, http::StatusCodeOK, "", HttpResponse::BodySize(body.size()) + kVaryLineSize);
  const std::size_t capacity = later.capacityInlined();
  later.body(body);
  EXPECT_EQ(later.headerValueOrEmpty(http::Vary), http::AcceptEncoding);
  EXPECT_EQ(later.capacityInlined(), capacity);
  later.body(std::string(64, 'b'));  // replaced: listed once
  EXPECT_EQ(later.headerValueOrEmpty(http::Vary), http::AcceptEncoding);

  // Replacing a small body, with a Vary of the handler.
  HttpResponse replaced = makePrepared(identity);
  replaced.headerAddLine(http::Vary, http::Origin);
  replaced.body("small");
  EXPECT_EQ(replaced.headerValueOrEmpty(http::Vary), http::Origin);
  replaced.body(body);
  EXPECT_EQ(replaced.headerValueOrEmpty(http::Vary), "origin, accept-encoding");
  EXPECT_EQ(replaced.bodyInMemory(), body);
  HttpResponse replacedNoVary = makePrepared(identity);
  replacedNoVary.body("small");
  replacedNoVary.body(std::string(body));
  EXPECT_EQ(replacedNoVary.headerValueOrEmpty(http::Vary), http::AcceptEncoding);
  EXPECT_EQ(replacedNoVary.bodyInMemory(), body);

  // A Vary of the handler covering Accept-Encoding already.
  for (std::string_view vary : {"*", "Accept-Encoding"}) {
    HttpResponse resp = makePrepared(identity);
    resp.headerAddLine(http::Vary, vary);
    resp.body(body);
    EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), vary);
  }

  // A body compressed directly whatever its size.
  HttpResponse forced = makePrepared(identity);
  forced.directCompressionMode(DirectCompressionMode::On);
  forced.body("small");
  EXPECT_EQ(forced.headerValueOrEmpty(http::Vary), http::AcceptEncoding);
}

// The responses that are not compressed for any client do not vary on Accept-Encoding.
TEST_F(HttpResponseTest, IdentityVariantOfAnUncompressedResponseDoesNotVary) {
  compressionConfig.minBytes = 16;
  compressionConfig.contentTypeAllowList.append("text/plain");
  const std::string body(32, 'a');
  const PreparedOptions identity{.addVaryAcceptEncoding = true};

  HttpResponse notAllowed = makePrepared(identity);
  notAllowed.body(body, http::ContentTypeApplicationOctetStream);
  EXPECT_FALSE(notAllowed.hasHeader(http::Vary));

  HttpResponse encoded = makePrepared(identity);
  encoded.headerAddLine(http::ContentEncoding, "identity");
  encoded.body(body);
  EXPECT_FALSE(encoded.hasHeader(http::Vary));

  HttpResponse partial = makePrepared(identity, http::StatusCodePartialContent);
  partial.body(body);
  EXPECT_FALSE(partial.hasHeader(http::Vary));

  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, body);
  HttpResponse fileBody = makePrepared(identity);
  fileBody.file(File(tmp.filePath().string()), http::ContentTypeTextPlain);
  EXPECT_FALSE(fileBody.hasHeader(http::Vary));
}
#endif

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
// The Content-Range of a 206 describes the bytes of the content sent (RFC 9110 §14.4): its body is never compressed
// while it is set, and the status of a body compressed so cannot become 206.
TEST_F(HttpResponseTest, PartialContentIsNeverCompressedDirectly) {
  static constexpr std::string_view kBody = "partial partial partial partial partial partial";
  for (Encoding enc : test::SupportedEncodings()) {
    HttpResponse partial = makePrepared(PreparedOptions{.expectedEncoding = enc}, http::StatusCodePartialContent);
    partial.directCompressionMode(DirectCompressionMode::On);
    partial.body(kBody, http::ContentTypeTextPlain);
    EXPECT_FALSE(IsAutomaticDirectCompression(partial));
    EXPECT_FALSE(partial.hasHeader(http::ContentEncoding));
    EXPECT_EQ(partial.bodyInMemory(), kBody);

    HttpResponse compressed = makePrepared(PreparedOptions{.expectedEncoding = enc});
    compressed.directCompressionMode(DirectCompressionMode::On);
    compressed.body(kBody, http::ContentTypeTextPlain);
    ASSERT_TRUE(IsAutomaticDirectCompression(compressed));
    EXPECT_THROW(compressed.status(http::StatusCodePartialContent), std::logic_error);
    EXPECT_EQ(compressed.status(), http::StatusCodeOK);
    compressed.status(http::StatusCodeCreated);
    EXPECT_EQ(compressed.status(), http::StatusCodeCreated);
  }
  // Without direct compression, the status is free.
  HttpResponse resp(http::StatusCodeOK, "body");
  resp.status(http::StatusCodePartialContent);
  EXPECT_EQ(resp.status(), http::StatusCodePartialContent);
}
#endif

}  // namespace aeronet
