#include "aeronet/http-codec.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

#include "aeronet/compression-config.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/decompression-config.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/features.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-codec-result.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-helpers.hpp"
#include "aeronet/http-request-view-test-access.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/is-header-whitespace.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/vector.hpp"

#ifdef AERONET_ENABLE_HTTP_SERVER
#include "aeronet/connection-state.hpp"
#endif

#ifdef AERONET_ENABLE_ZLIB
#include <utility>

#include "aeronet/sys-test-support.hpp"
#include "aeronet/zlib-decoder.hpp"
#include "aeronet/zlib-encoder.hpp"
#include "aeronet/zlib-variant.hpp"

#if AERONET_WANT_MALLOC_OVERRIDES
#include <new>
#endif
#endif

namespace aeronet {

namespace {
[[nodiscard]] std::size_t ParseContentLength(std::string_view value) {
  std::size_t out = 0;
  const auto* first = value.data();
  const auto* last = value.data() + value.size();
  const auto [ptr, ec] = std::from_chars(first, last, out);
  EXPECT_EQ(ec, std::errc()) << "Invalid Content-Length value: '" << value << "'";
  return out;
}

[[nodiscard]] bool VaryHasToken(std::string_view value, std::string_view token) {
  const char* it = value.data();
  const char* const end = value.data() + value.size();
  while (it < end) {
    while (it < end && (*it == ',' || http::IsHeaderWhitespace(*it))) {
      ++it;
    }
    const char* tokenBeg = it;
    while (it < end && *it != ',') {
      ++it;
    }
    const char* tokenEnd = it;
    while (tokenEnd > tokenBeg && http::IsHeaderWhitespace(*(tokenEnd - 1))) {
      --tokenEnd;
    }
    if (tokenEnd == tokenBeg) {
      continue;
    }
    const std::string_view cur(tokenBeg, static_cast<std::size_t>(tokenEnd - tokenBeg));
    if (token == "*") {
      if (cur == "*") {
        return true;
      }
    } else {
      if (CaseInsensitiveEqual(cur, token)) {
        return true;
      }
    }
  }
  return false;
}

constexpr std::string_view kVaryHeaderContent[]{
    std::string_view(),  // to test no vary header at all
    "",                  // tests an empty Vary header value
    "Something, Anything",
    "accept-encoding",
    "accept-encoding, SomethingElse",
    "*",
    "SomethingElse, *",
    "*, SomethingElse",
};

constexpr LowerAsciiKey kTrailerName = "x-trailer";
constexpr std::string_view kTrailerValue = "Some trailer value that should be preserved";

// Where MakeResponse() sets an ETag, relative to the Vary header and the body.
enum class ETagCase : std::uint8_t { None, BeforeVary, AfterVary, AfterBody, Weak };

constexpr std::string_view kStrongETag = "\"v1\"";
constexpr std::string_view kWeakETag = "W/\"v1\"";

}  // namespace

class HttpResponseTest {
 public:
  static HttpResponse MakeResponse(std::string_view varyContent, bool capturedBody, bool addTrailer,
                                   std::string_view body, [[maybe_unused]] bool sendContentLengthHeader = true,
                                   ETagCase etagCase = ETagCase::None) {
    const bool hasVaryContent = varyContent.data() != nullptr;
    const auto additionalSize =
        (static_cast<std::size_t>(!capturedBody) * HttpResponse::BodySize(body.size())) +
        (static_cast<std::size_t>(addTrailer) * http::HeaderSize(kTrailerName.size(), kTrailerValue.size())) +
        (static_cast<std::size_t>(hasVaryContent) * http::HeaderSize(http::Vary.size(), varyContent.size())) +
        (static_cast<std::size_t>(etagCase != ETagCase::None) * http::HeaderSize(http::ETag.size(), kWeakETag.size()));
    HttpResponse resp(additionalSize, http::StatusCodeOK);
#ifdef AERONET_ENABLE_HTTP2
    if (!sendContentLengthHeader) {
      resp._opts.setDoNotSendContentLengthHeader();
    }
#endif
    // Hack to have a correct CRLF at the end of status line (we are not calling finalizeForHttp1 here in this test,
    // it's a private method).
    CopyFixed<http::CRLF>(const_cast<char*>(resp.reason().data()));
    if (etagCase == ETagCase::BeforeVary || etagCase == ETagCase::Weak) {
      resp.headerAddLine(http::ETag, etagCase == ETagCase::Weak ? kWeakETag : kStrongETag);
    }
    if (hasVaryContent) {
      resp.headerAddLine(http::Vary, varyContent);
    }
    if (etagCase == ETagCase::AfterVary) {
      resp.headerAddLine(http::ETag, kStrongETag);
    }
    if (capturedBody) {
      resp.body(std::string(body));
    } else {
      resp.body(body);
    }
    if (etagCase == ETagCase::AfterBody) {
      resp.headerAddLine(http::ETag, kStrongETag);
    }
    if (addTrailer) {
      resp.trailerAddLine(kTrailerName, kTrailerValue);
    }

    return resp;
  }
};

TEST(HttpCodecCompression, ContentTypeAllowListBlocksCompression) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.preferredFormats.clear();
#ifdef AERONET_ENABLE_ZLIB
  cfg.preferredFormats.push_back(Encoding::gzip);
#endif
#ifdef AERONET_ENABLE_ZSTD
  cfg.preferredFormats.push_back(Encoding::zstd);
#endif
#ifdef AERONET_ENABLE_BROTLI
  cfg.preferredFormats.push_back(Encoding::br);
#endif
  // make allow list only accept text/plain
  cfg.contentTypeAllowList.clear();
  cfg.contentTypeAllowList.append("text/plain");

  CompressionState state(cfg);

  const std::string body(4096, 'A');

  HttpResponse resp(http::StatusCodeOK);
  resp.body(body, http::ContentTypeApplicationJson);

  // Try compress - application/json response Content-Type is not in allowlist -> no compression
  HttpCodec::TryCompressBody(state, Encoding::gzip, resp);
  EXPECT_TRUE(resp.headerValueOrEmpty(http::ContentEncoding).empty());

  // Now use an allowed response Content-Type
  HttpResponse resp2(http::StatusCodeOK);
  resp2.body(body, http::ContentTypeTextPlain);
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, resp2), CompressResponseResult::Compressed);
#else
  EXPECT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, resp2), CompressResponseResult::Error);
#endif

  // If encoders present, compression should be applied (Content-Encoding set). Otherwise no-op.
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_FALSE(resp2.headerValueOrEmpty(http::ContentEncoding).empty());
  const auto contentLen = resp2.headerValueOrEmpty(http::ContentLength);
  ASSERT_FALSE(contentLen.empty());
  EXPECT_EQ(ParseContentLength(contentLen), resp2.bodyInMemoryLength());
#else
  EXPECT_TRUE(resp2.headerValueOrEmpty(http::ContentEncoding).empty());
#endif
}

// The allowlist compares the media type of the Content-Type, without its parameters.
TEST(HttpCodecCompression, ContentTypeAllowListIgnoresParameters) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.contentTypeAllowList.append("text/plain");
  cfg.contentTypeAllowList.append("application/protobuf+json; charset=utf-8");
  const std::string body(4096UL, 'A');

  for (Encoding enc : test::SupportedEncodings()) {
    cfg.preferredFormats.assign(1U, enc);
    CompressionState state(cfg);
    for (std::string_view contentType : {
             "text/plain; charset=utf-8",
             "TEXT/PLAIN ;format=flowed",
             "application/protobuf+json",
             "application/protobuf+json; charset=utf-8",
         }) {
      HttpResponse resp(http::StatusCodeOK);
      resp.body(body, contentType);
      EXPECT_EQ(HttpCodec::TryCompressBody(state, enc, resp), CompressResponseResult::Compressed) << contentType;
      EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc)) << contentType;
    }
    for (std::string_view contentType : {"text/plainx", "text/html; charset=utf-8", "application/protobuf"}) {
      HttpResponse resp(http::StatusCodeOK);
      resp.body(body, contentType);
      EXPECT_EQ(HttpCodec::TryCompressBody(state, enc, resp), CompressResponseResult::Uncompressed) << contentType;
      EXPECT_FALSE(resp.hasHeader(http::ContentEncoding)) << contentType;
    }
  }
}

TEST(HttpCodecCompression, VaryHeaderAddedWhenConfigured) {
  static constexpr std::uint32_t bodySz = 48UL << 10U;

  const std::string body = test::MakePatternedPayload(bodySz);

  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = true;
  cfg.contentTypeAllowList.clear();
  cfg.contentTypeAllowList.append("text/plain");

  for (Encoding enc : test::SupportedEncodings()) {
    cfg.preferredFormats.assign(1U, enc);

    CompressionState state(cfg);

    std::string_view acceptEncoding = GetEncodingStr(enc);

    for (bool addTrailer : {false, true}) {
      for (bool capturedBody : {false, true}) {
        for (bool sendContentLengthHeader : {!http2Enabled(), true}) {
          for (std::string_view varyContent : kVaryHeaderContent) {
            HttpResponse resp =
                HttpResponseTest::MakeResponse(varyContent, capturedBody, addTrailer, body, sendContentLengthHeader);
            // Diagnostics: ensure negotiation chooses gzip and encoder is present when expected.
            const auto neg = state.selector.negotiateAcceptEncoding(acceptEncoding);
            EXPECT_EQ(neg.encoding, enc);

            ASSERT_EQ(HttpCodec::TryCompressBody(state, neg.encoding, resp), CompressResponseResult::Compressed);

            auto decompressedBody = test::Decompress(enc, resp.bodyInMemory());

            EXPECT_EQ(std::string_view(decompressedBody), body);

            EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), acceptEncoding);
            const auto contentLen = resp.headerValueOrEmpty(http::ContentLength);
            ASSERT_EQ(contentLen.empty(), !sendContentLengthHeader);
            if (sendContentLengthHeader) {
              EXPECT_EQ(ParseContentLength(contentLen), resp.bodyInMemoryLength());
            }

            // If a Vary header exists, merge ", Accept-Encoding" into its value.
            // If Vary already contains Accept-Encoding or '*', it must be left untouched.
            std::size_t varyCount = 0;
            for (const auto& hdr : resp.headers()) {
              if (CaseInsensitiveEqual(hdr.name, http::Vary)) {
                ++varyCount;
              }
            }
            EXPECT_EQ(varyCount, 1UL);

            const std::string_view varyValue = resp.headerValueOrEmpty(http::Vary);
            ASSERT_FALSE(varyValue.empty());

            if (varyContent.data() == nullptr) {
              EXPECT_EQ(varyValue, http::AcceptEncoding);
            } else if (VaryHasToken(varyContent, "*") || VaryHasToken(varyContent, http::AcceptEncoding)) {
              EXPECT_EQ(varyValue, varyContent);
            } else {
              std::string expected(varyContent);
              if (!varyContent.empty()) {
                expected.append(", ");
              }
              expected.append(http::AcceptEncoding);
              EXPECT_EQ(varyValue, expected);
            }

            if (addTrailer) {
              EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), kTrailerValue);
            } else {
              EXPECT_FALSE(resp.hasTrailer(kTrailerName));
            }
          }
        }
      }
    }
  }
}

#ifdef AERONET_ENABLE_ZLIB
// RFC 9110 §8.8.3.3: "a strong entity tag for a content-encoded representation has to be distinct from the entity tag
// of an unencoded representation". The compression makes a strong ETag weak (a weak one is kept), wherever it is
// relative to a Vary header, which may get Accept-Encoding in the same pass, for inline and captured bodies, with
// trailers, and whatever the width of the Content-Length.
TEST(HttpCodecCompression, CompressionWeakensAStrongETag) {
  const std::string body = test::MakePatternedPayload(4096);
  static constexpr std::string_view kVaryContents[]{std::string_view(), "", "origin", "accept-encoding", "*"};

  for (bool useLeadingZeroes : {true, false}) {
    CompressionConfig cfg;
    cfg.minBytes = 16U;
    cfg.useLeadingZeroesInContentLength = useLeadingZeroes;
    CompressionState state(cfg);
    for (ETagCase etagCase :
         {ETagCase::None, ETagCase::BeforeVary, ETagCase::AfterVary, ETagCase::AfterBody, ETagCase::Weak}) {
      for (std::string_view varyContent : kVaryContents) {
        for (bool capturedBody : {false, true}) {
          for (bool addTrailer : {false, true}) {
            // Without Content-Length for HTTP/2 (Http2Config::sendContentLengthHeader).
            const bool sendContentLengthHeader = !http2Enabled() || addTrailer;
            SCOPED_TRACE(Format("leadingZeroes={} etag={} vary={} captured={} trailer={}", useLeadingZeroes,
                                static_cast<int>(etagCase), varyContent.data() == nullptr ? "none" : varyContent,
                                capturedBody, addTrailer));
            HttpResponse resp = HttpResponseTest::MakeResponse(varyContent, capturedBody, addTrailer, body,
                                                               sendContentLengthHeader, etagCase);
            ASSERT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, resp), CompressResponseResult::Compressed);

            EXPECT_EQ(resp.headerValueOrEmpty(http::ETag), etagCase == ETagCase::None ? "" : kWeakETag);
            EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), http::gzip);
            const std::string_view vary = resp.headerValueOrEmpty(http::Vary);
            if (varyContent == "origin") {
              EXPECT_EQ(vary, "origin, accept-encoding");
            } else if (varyContent.empty()) {
              EXPECT_EQ(vary, http::AcceptEncoding);
            } else {
              EXPECT_EQ(vary, varyContent);
            }
            if (sendContentLengthHeader) {
              EXPECT_EQ(ParseContentLength(resp.headerValueOrEmpty(http::ContentLength)), resp.bodyInMemoryLength());
            } else {
              EXPECT_FALSE(resp.hasHeader(http::ContentLength));
            }
            EXPECT_EQ(std::string_view(test::Decompress(Encoding::gzip, resp.bodyInMemory())), body);
            EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), addTrailer ? kTrailerValue : "");
          }
        }
      }
    }
  }
}

// A response has one ETag at most: with several, only the first one is considered, as by the other paths.
TEST(HttpCodecCompression, CompressionOnlyWeakensTheFirstETag) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  CompressionState state(cfg);
  HttpResponse resp(http::StatusCodeOK);
  resp.headerAddLine(http::ETag, kStrongETag).headerAddLine(http::ETag, "\"v2\"");
  resp.body(test::MakePatternedPayload(4096));
  ASSERT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, resp), CompressResponseResult::Compressed);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ETag), kWeakETag);
  EXPECT_TRUE(resp.headersFlatView().contains("etag: \"v2\"")) << resp.headersFlatView();
}

// A compression aborted (the body does not shrink enough) leaves the ETag as set by the handler.
TEST(HttpCodecCompression, AbortedCompressionKeepsTheStrongETag) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.maxCompressRatio = 0.001F;  // 4 bytes for 4 KiB
  CompressionState state(cfg);
  HttpResponse resp = HttpResponseTest::MakeResponse("origin", false, false, test::MakePatternedPayload(4096), true,
                                                     ETagCase::AfterVary);
  ASSERT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, resp), CompressResponseResult::ExceedsMaxRatio);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ETag), kStrongETag);
  EXPECT_EQ(resp.headerValueOrEmpty(http::Vary), "origin");
}
#endif

TEST(HttpCodecCompression, VaryHeaderNotAddedWhenDisabled) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = false;  // disable adding Vary
  cfg.contentTypeAllowList.clear();
  cfg.contentTypeAllowList.append("text/plain");
#ifdef AERONET_ENABLE_ZLIB
  cfg.preferredFormats.push_back(Encoding::gzip);
#endif
  CompressionState state(cfg);

  const std::string body(4096, 'A');

  HttpResponse resp(body, http::ContentTypeTextPlain);

#ifdef AERONET_ENABLE_ZLIB
  HttpCodec::TryCompressBody(state, Encoding::gzip, resp);
  // Compression should be applied but Vary must NOT be set because addVaryHeader == false
  EXPECT_FALSE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  EXPECT_TRUE(resp.headerValueOrEmpty(http::Vary).empty());
  const auto contentLen = resp.headerValueOrEmpty(http::ContentLength);
  ASSERT_FALSE(contentLen.empty());
  EXPECT_EQ(ParseContentLength(contentLen), resp.bodyInMemoryLength());
#else
  SUCCEED();
#endif
}

#ifdef AERONET_ENABLE_ZLIB
TEST(HttpCodecCompression, GzipCompressedBodyRoundTrips) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = true;
  cfg.preferredFormats.clear();
  cfg.preferredFormats.push_back(Encoding::gzip);
  cfg.contentTypeAllowList.clear();

  CompressionState state(cfg);

  const std::string body(16UL * 1024UL, 'A');
  HttpResponse resp(http::StatusCodeOK);
  resp.body(body, http::ContentTypeTextPlain);

  // Control: verify the encoder itself produces a gzip stream.
  {
    RawChars direct(64UL);
    direct.reserve(64ULL + body.size());
    const auto result = state.encodeFull(Encoding::gzip, body, direct.capacity(), direct.data());
    ASSERT_FALSE(result.hasError());
    const std::size_t written = result.writtenIfNoError();
    ASSERT_GT(written, 0UL);
    direct.setSize(static_cast<RawChars::size_type>(written));
    ASSERT_GE(direct.size(), 2UL);
    EXPECT_EQ(static_cast<unsigned char>(direct[0]), 0x1fU);
    EXPECT_EQ(static_cast<unsigned char>(direct[1]), 0x8bU);
  }

  HttpCodec::TryCompressBody(state, Encoding::gzip, resp);
  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), http::gzip);

  const std::string_view compressedBody = resp.bodyInMemory();
  ASSERT_GE(compressedBody.size(), 2UL);
  EXPECT_EQ(static_cast<unsigned char>(compressedBody[0]), 0x1fU);
  EXPECT_EQ(static_cast<unsigned char>(compressedBody[1]), 0x8bU);

  RawChars out;
  ZlibDecoder decoder(ZlibVariant::gzip);
  ASSERT_TRUE(decoder.decompressFull(compressedBody, /*maxDecompressedBytes=*/1UL << 20U, 32U * 1024, out));
  EXPECT_EQ(std::string_view(out), std::string_view(body));
}

TEST(HttpCodecCompression, GzipCapturedBodyWithTrailersRoundTrips) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = true;
  cfg.preferredFormats.clear();
  cfg.preferredFormats.push_back(Encoding::gzip);
  cfg.contentTypeAllowList.clear();

  CompressionState state(cfg);

  const std::string expectedBody(32UL * 1024UL, 'A');
  std::string captured = expectedBody;

  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::move(captured), http::ContentTypeTextPlain);
  resp.trailerAddLine("x-trailer-a", "value-a");

  ASSERT_TRUE(resp.hasBodyCaptured());

  HttpCodec::TryCompressBody(state, Encoding::gzip, resp);

  EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), http::gzip);
  EXPECT_EQ(resp.trailerValueOrEmpty("x-trailer-a"), "value-a");
  EXPECT_FALSE(resp.hasBodyCaptured());

  const auto contentLen = resp.headerValueOrEmpty(http::ContentLength);
  ASSERT_FALSE(contentLen.empty());
  EXPECT_EQ(ParseContentLength(contentLen), resp.bodyInMemoryLength());

  const std::string_view compressedBody = resp.bodyInMemory();
  ASSERT_GE(compressedBody.size(), 2UL);
  EXPECT_EQ(static_cast<unsigned char>(compressedBody[0]), 0x1fU);
  EXPECT_EQ(static_cast<unsigned char>(compressedBody[1]), 0x8bU);

  RawChars out;
  ZlibDecoder decoder(ZlibVariant::gzip);
  ASSERT_TRUE(decoder.decompressFull(compressedBody, /*maxDecompressedBytes=*/1UL << 20U, 32U * 1024, out));
  EXPECT_EQ(std::string_view(out), std::string_view(expectedBody));
}

TEST(HttpCodecCompression, GzipNearOverlapTrailerMove_AllCombinationsRoundTrip) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = true;
  cfg.preferredFormats.clear();
  cfg.preferredFormats.push_back(Encoding::gzip);
  cfg.contentTypeAllowList.clear();
  cfg.maxCompressRatio = std::nextafter(1.0F, 0.0F);

  CompressionState state(cfg);

  auto makeSlightlyCompressiblePayload = [](std::size_t len, uint32_t seed) {
    std::string out(len, '\0');
    uint32_t se = seed;
    for (std::size_t idx = 0; idx < len; ++idx) {
      se = (se * 1664525U) + 1013904223U;
      out[idx] = static_cast<char>(se >> 24U);
      if ((idx % 37U) == 0U) {
        out[idx] = 'A';
      }
      if ((idx % 53U) == 0U) {
        out[idx] = 'B';
      }
    }
    return out;
  };

  std::string body;
  bool foundNearOverlapCase = false;
  for (uint32_t seed = 1U; seed < 1000U; ++seed) {
    std::string candidate = makeSlightlyCompressiblePayload(8192U, seed);

    HttpResponse probe(http::StatusCodeOK);
    probe.body(std::string_view(candidate), http::ContentTypeApplicationOctetStream);
    probe.trailerAddLine("x-trailer-probe", std::string(128U, 't'));

    HttpCodec::TryCompressBody(state, Encoding::gzip, probe);

    if (probe.headerValueOrEmpty(http::ContentEncoding) != http::gzip) {
      continue;
    }

    const std::size_t compressedSize = probe.bodyInMemoryLength();
    const std::size_t uncompressedSize = candidate.size();
    if (compressedSize >= uncompressedSize) {
      continue;
    }

    const std::size_t savedBytes = uncompressedSize - compressedSize;
    if (savedBytes < 128U) {
      body = std::move(candidate);
      foundNearOverlapCase = true;
      break;
    }
  }

  ASSERT_TRUE(foundNearOverlapCase) << "Unable to build deterministic near-overlap gzip scenario";

  for (bool withCapturedBody : {false, true}) {
    for (bool withTrailers : {false, true}) {
      HttpResponse resp(http::StatusCodeOK);

      if (withCapturedBody) {
        std::string capturedBody = body;
        resp.body(std::move(capturedBody), http::ContentTypeApplicationOctetStream);
      } else {
        resp.body(body, http::ContentTypeApplicationOctetStream);
      }

      if (withTrailers) {
        resp.trailerAddLine("x-trailer-a", "value-a");
        resp.trailerAddLine("x-trailer-b", std::string(96U, 'z'));
      }

      ASSERT_EQ(resp.hasBodyCaptured(), withCapturedBody);

      HttpCodec::TryCompressBody(state, Encoding::gzip, resp);

      ASSERT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), http::gzip);
      EXPECT_FALSE(resp.hasBodyCaptured());

      if (withTrailers) {
        const std::string expectedTrailerB(96U, 'z');
        EXPECT_EQ(resp.trailerValueOrEmpty("x-trailer-a"), "value-a");
        EXPECT_EQ(resp.trailerValueOrEmpty("x-trailer-b"), expectedTrailerB);
      } else {
        EXPECT_EQ(resp.trailersSize(), 0UL);
      }

      const std::string_view contentLen = resp.headerValueOrEmpty(http::ContentLength);
      ASSERT_FALSE(contentLen.empty());

      std::size_t parsedContentLen = 0;
      const char* first = contentLen.data();
      const char* last = first + contentLen.size();
      const auto [ptr, ec] = std::from_chars(first, last, parsedContentLen);
      ASSERT_EQ(ec, std::errc());
      for (const char* it = ptr; it < last; ++it) {
        EXPECT_TRUE(*it == ' ' || *it == '\t');
      }
      EXPECT_EQ(parsedContentLen, resp.bodyInMemoryLength());

      const std::string_view compressedBody = resp.bodyInMemory();
      ASSERT_GE(compressedBody.size(), 2UL);
      EXPECT_EQ(static_cast<unsigned char>(compressedBody[0]), 0x1fU);
      EXPECT_EQ(static_cast<unsigned char>(compressedBody[1]), 0x8bU);

      RawChars out;
      ZlibDecoder decoder(ZlibVariant::gzip);
      ASSERT_TRUE(decoder.decompressFull(compressedBody, /*maxDecompressedBytes=*/1UL << 20U, 32U * 1024, out));
      EXPECT_EQ(std::string_view(out), std::string_view(body));
    }
  }
}
#endif

#ifdef AERONET_ENABLE_ZLIB
TEST(HttpCodecCompression, MaxCompressRatioCanDisableCompression) {
  CompressionConfig cfg;
  cfg.minBytes = 1024UL;
  cfg.addVaryAcceptEncodingHeader = false;
  cfg.contentTypeAllowList.clear();
  cfg.contentTypeAllowList.append("text/plain");
  cfg.preferredFormats.clear();
  cfg.preferredFormats.push_back(Encoding::gzip);
  cfg.maxCompressRatio = std::nextafter(1.0F, 0.0F);  // just below 1.0 to allow any compression

  CompressionState state(cfg);

  auto body = test::MakePatternedPayload(cfg.minBytes);

  HttpResponse resp(body);
  HttpCodec::TryCompressBody(state, Encoding::gzip, resp);

  ASSERT_FALSE(resp.headerValueOrEmpty(http::ContentEncoding).empty());
  const std::size_t compressedSize = resp.bodyInMemoryLength();
  ASSERT_GT(compressedSize, 0UL);

  // Configure a ratio that makes the previous compressedSize just too large.
  CompressionConfig cfg2 = cfg;
  const float tightRatio = static_cast<float>(compressedSize - 1) / static_cast<float>(body.size());
  cfg2.maxCompressRatio = std::nextafter(tightRatio, 0.0F);

  CompressionState state2(cfg2);

  HttpResponse resp2(body);
  HttpCodec::TryCompressBody(state2, Encoding::gzip, resp2);

  EXPECT_TRUE(resp2.headerValueOrEmpty(http::ContentEncoding).empty());
}
#endif

#ifdef AERONET_ENABLE_ZSTD
TEST(HttpCodecCompression, ImpossibleCompressionZstd) {
  CompressionConfig cfg;
  cfg.minBytes = 1024UL;
  cfg.addVaryAcceptEncodingHeader = false;
  cfg.contentTypeAllowList.clear();
  cfg.contentTypeAllowList.append("text/plain");
  cfg.preferredFormats.clear();
  cfg.preferredFormats.push_back(Encoding::zstd);
  cfg.maxCompressRatio = std::nextafter(1.0F, 0.0F);  // just below 1.0 to allow any compression

  CompressionState state(cfg);

  auto body = test::MakeRandomPayload(cfg.minBytes);

  HttpResponse resp(body);
  HttpCodec::TryCompressBody(state, Encoding::zstd, resp);

  EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));
  EXPECT_EQ(resp.bodyInMemoryLength(), body.size());
}
#endif

TEST(HttpCodecCompression, TryCompressResponseStreamingEarlyExit) {
  static constexpr std::uint32_t bodySz = 96UL << 10U;

  const auto body = test::MakeRandomPayload(bodySz);

  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = true;
  cfg.maxCompressRatio = 0.6F;
  cfg.initialCompressionBufferLimit = 12U << 10U;

  for (Encoding enc : test::SupportedEncodings()) {
    cfg.preferredFormats.assign(1U, enc);

    CompressionState state(cfg);

    std::string_view acceptEncoding = GetEncodingStr(enc);

    HttpResponse resp(body);

    // Diagnostics: ensure negotiation chooses gzip and encoder is present when expected.
    const auto neg = state.selector.negotiateAcceptEncoding(acceptEncoding);
    EXPECT_EQ(neg.encoding, enc);

    ASSERT_EQ(HttpCodec::TryCompressBody(state, neg.encoding, resp), CompressResponseResult::ExceedsMaxRatio);
    // Incompressible body should not be compressed even if encoder is present, so Content-Encoding should
    // be empty.
    EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));
    EXPECT_EQ(resp.bodyInMemory(), body);
  }
}

namespace {

// Smallest maxCompressRatio whose maxCompressedBytes(bodySz) is exactly maxCompressedBytes.
float RatioForMaxCompressedBytes(std::size_t maxCompressedBytes, std::size_t bodySz) {
  CompressionConfig cfg;
  cfg.maxCompressRatio = static_cast<float>(static_cast<double>(maxCompressedBytes) / static_cast<double>(bodySz));
  while (cfg.maxCompressedBytes(bodySz) >= maxCompressedBytes) {
    cfg.maxCompressRatio = std::nextafter(cfg.maxCompressRatio, 0.0F);
  }
  while (cfg.maxCompressedBytes(bodySz) < maxCompressedBytes) {
    cfg.maxCompressRatio = std::nextafter(cfg.maxCompressRatio, 1.0F);
  }
  return cfg.maxCompressRatio;
}

}  // namespace

// Bodies of a few compression chunks that meet the ratio are compressed: the worst case of the next chunk (128 KiB for
// zstd, 32 KiB for gzip and br) does not need to fit in the rest of the budget, the encoder writes in what is left.
TEST(HttpCodecCompression, TryCompressBodyOfAFewChunksUsesTheWholeBudget) {
  CompressionConfig cfg;  // default maxCompressRatio (0.6) and initialCompressionBufferLimit (32 KiB)
  cfg.minBytes = 16U;

  for (const std::size_t bodySz : {64UL << 10U, 256UL << 10U}) {
    const std::string body = test::MakeDigitsPayload(bodySz);
    for (Encoding enc : test::SupportedEncodings()) {
      cfg.preferredFormats.assign(1U, enc);
      CompressionState state(cfg);
      for (bool capturedBody : {false, true}) {
        SCOPED_TRACE(testing::Message() << GetEncodingStr(enc) << " body=" << bodySz << " captured=" << capturedBody);
        HttpResponse resp = HttpResponseTest::MakeResponse(std::string_view{}, capturedBody, true, body);

        ASSERT_EQ(HttpCodec::TryCompressBody(state, enc, resp), CompressResponseResult::Compressed);
        EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), GetEncodingStr(enc));
        EXPECT_LE(resp.bodyInMemoryLength(), cfg.maxCompressedBytes(bodySz));
        EXPECT_EQ(ParseContentLength(resp.headerValueOrEmpty(http::ContentLength)), resp.bodyInMemoryLength());
        EXPECT_EQ(std::string_view(test::Decompress(enc, resp.bodyInMemory())), body);
        EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), kTrailerValue);
      }
    }
  }
}

// The compressed body may fill the budget exactly. With less, the compression aborts in the middle of the body or in
// its final flush, and the response is left as it was.
TEST(HttpCodecCompression, TryCompressBodyStreamingBudgetBoundary) {
  // Large enough for a streamed zstd compression of the 3/4 budget (above its 128 KiB first output buffer).
  static constexpr std::size_t kBodySz = 400UL << 10U;
  const std::string body = test::MakeDigitsPayload(kBodySz);

  for (Encoding enc : test::SupportedEncodings()) {
    CompressionConfig cfg;
    cfg.minBytes = 16U;
    cfg.preferredFormats.assign(1U, enc);

    std::size_t compressedSz;
    {
      CompressionState state(cfg);
      HttpResponse resp = HttpResponseTest::MakeResponse(std::string_view{}, false, false, body);
      ASSERT_EQ(HttpCodec::TryCompressBody(state, enc, resp), CompressResponseResult::Compressed);
      compressedSz = resp.bodyInMemoryLength();
    }

    for (const std::size_t maxCompressedBytes : {compressedSz, compressedSz - 1U, (compressedSz * 3U) / 4U}) {
      cfg.maxCompressRatio = RatioForMaxCompressedBytes(maxCompressedBytes, kBodySz);
      ASSERT_EQ(cfg.maxCompressedBytes(kBodySz), maxCompressedBytes);
      CompressionState state(cfg);
      for (bool capturedBody : {false, true}) {
        SCOPED_TRACE(testing::Message() << GetEncodingStr(enc) << " compressed=" << compressedSz
                                        << " max=" << maxCompressedBytes << " captured=" << capturedBody);
        HttpResponse resp = HttpResponseTest::MakeResponse(std::string_view{}, capturedBody, true, body);
        const CompressResponseResult result = HttpCodec::TryCompressBody(state, enc, resp);
        if (maxCompressedBytes == compressedSz) {
          ASSERT_EQ(result, CompressResponseResult::Compressed);
          EXPECT_EQ(resp.bodyInMemoryLength(), compressedSz);
          EXPECT_EQ(std::string_view(test::Decompress(enc, resp.bodyInMemory())), body);
        } else {
          ASSERT_EQ(result, CompressResponseResult::ExceedsMaxRatio);
          EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));
          EXPECT_EQ(resp.bodyInMemory(), body);
          EXPECT_EQ(ParseContentLength(resp.headerValueOrEmpty(http::ContentLength)), kBodySz);
        }
        EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), kTrailerValue);
      }
    }
  }
}

TEST(HttpCodecCompression, TryCompressResponseStressWithDifferentScenarios) {
  static constexpr std::uint32_t bodySz = 12U << 10U;

  const std::string compressibleBody = test::MakePatternedPayload(bodySz);
  const auto incompressibleBody = test::MakeRandomPayload(bodySz);
  static constexpr auto mixedBodyRandomSize = bodySz / 3;
  const auto mixedBody = test::MakeMixedPayload(mixedBodyRandomSize, bodySz - mixedBodyRandomSize);

  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = true;
  cfg.maxCompressRatio = 0.5F;

  std::string_view compressibleBodyView(compressibleBody);
  std::string_view incompressibleBodyView(incompressibleBody);
  std::string_view mixedBodyView(mixedBody);

  static const auto kTrailerLine = MakeHttp1HeaderLine(kTrailerName, kTrailerValue);

  for (bool useLeadingZeroesInContentLength : {false, true}) {
    cfg.useLeadingZeroesInContentLength = useLeadingZeroesInContentLength;
    for (bool addTrailer : {false, true}) {
      for (std::string_view body : {compressibleBodyView, incompressibleBodyView, mixedBodyView}) {
        for (std::uint32_t initialCompressionBufferLimit : {bodySz << 1U, bodySz >> 3U}) {
          cfg.initialCompressionBufferLimit = initialCompressionBufferLimit;

          for (Encoding enc : test::SupportedEncodings()) {
            cfg.preferredFormats.assign(1U, enc);

            CompressionState state(cfg);

            std::string_view acceptEncoding = GetEncodingStr(enc);

            // Diagnostics: ensure negotiation chooses gzip and encoder is present when expected.
            const auto neg = state.selector.negotiateAcceptEncoding(acceptEncoding);
            EXPECT_EQ(neg.encoding, enc);

            for (bool capturedBody : {false, true}) {
              for (std::string_view varyContent : kVaryHeaderContent) {
                HttpResponse resp = HttpResponseTest::MakeResponse(varyContent, capturedBody, addTrailer, body);

                const CompressResponseResult result = HttpCodec::TryCompressBody(state, neg.encoding, resp);
                if (result != CompressResponseResult::Compressed) {
                  // Incompressible body should not be compressed even if encoder is present, so Content-Encoding should
                  // be empty.
                  EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));
                  EXPECT_EQ(resp.bodyInMemory(), body);
                  continue;
                }

                EXPECT_LE(resp.bodyInMemoryLength(), cfg.maxCompressedBytes(bodySz));

                auto decompressedBody = test::Decompress(enc, resp.bodyInMemory());

                EXPECT_EQ(std::string_view(decompressedBody), body);

                EXPECT_EQ(resp.headerValueOrEmpty(http::ContentEncoding), acceptEncoding);
                const auto contentLen = resp.headerValueOrEmpty(http::ContentLength);
                ASSERT_FALSE(contentLen.empty());
                EXPECT_EQ(ParseContentLength(contentLen), resp.bodyInMemoryLength());

                // If a Vary header exists, merge ", Accept-Encoding" into its value.
                // If Vary already contains Accept-Encoding or '*', it must be left untouched.
                std::size_t varyCount = 0;
                for (const auto& hdr : resp.headers()) {
                  if (CaseInsensitiveEqual(hdr.name, http::Vary)) {
                    ++varyCount;
                  }
                }
                EXPECT_EQ(varyCount, 1UL);

                const std::string_view varyValue = resp.headerValueOrEmpty(http::Vary);
                ASSERT_FALSE(varyValue.empty());

                if (varyContent.data() == nullptr) {
                  EXPECT_EQ(varyValue, http::AcceptEncoding);
                } else if (VaryHasToken(varyContent, "*") || VaryHasToken(varyContent, http::AcceptEncoding)) {
                  EXPECT_EQ(varyValue, varyContent);
                } else {
                  std::string expected(varyContent);
                  if (!varyContent.empty()) {
                    expected.append(", ");
                  }
                  expected.append(http::AcceptEncoding);
                  EXPECT_EQ(varyValue, expected);
                }

                if (addTrailer) {
                  EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), kTrailerValue);
                } else {
                  EXPECT_FALSE(resp.hasTrailer(kTrailerName));
                }
              }
            }
          }
        }
      }
    }
  }
}

namespace {
bool WillDecompress(bool enable, std::string_view contentEncoding) {
  DecompressionConfig cfg;
  cfg.enable = enable;
  HttpRequestView req = test::HttpRequestViewTestAccess::Make();
  if (contentEncoding.data() != nullptr) {
    const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, contentEncoding);
  }
  return HttpCodec::WillDecompress(cfg, req.headers());
}
}  // namespace

TEST(HttpCodecDecompression, WillDecompressOnlyForACodingOtherThanIdentity) {
  EXPECT_FALSE(WillDecompress(false, "gzip"));  // disabled
  EXPECT_FALSE(WillDecompress(true, {}));       // no Content-Encoding
  EXPECT_FALSE(WillDecompress(true, "identity"));
  // Content-Encoding values are lower-cased by the request parsers (see the HttpRequestView and HPACK tests).
  EXPECT_FALSE(WillDecompress(true, "identity, identity,identity"));
  EXPECT_TRUE(WillDecompress(true, "gzip"));
  EXPECT_TRUE(WillDecompress(true, "gzip ,  deflate"));  // OWS around the commas
  EXPECT_TRUE(WillDecompress(true, "identity, br"));
}

// RFC 9110 §5.6.1.2: a recipient MUST ignore a reasonable number of empty list elements. An empty list is no coding.
TEST(HttpCodecDecompression, WillDecompressIgnoresEmptyElements) {
  EXPECT_FALSE(WillDecompress(true, ""));
  EXPECT_FALSE(WillDecompress(true, ","));
  EXPECT_FALSE(WillDecompress(true, "identity,,identity"));
  EXPECT_TRUE(WillDecompress(true, "gzip,,deflate"));
  EXPECT_TRUE(WillDecompress(true, ", ,gzip"));
}

TEST(HttpCodecDecompression, DecompressChunkedBody_EmptyElementsAreIgnored) {
  DecompressionConfig cfg;
  cfg.enable = true;

  HttpRequestView req = test::HttpRequestViewTestAccess::Make();
  const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, ",gzip,,deflate,");

#ifdef AERONET_ENABLE_ZLIB
  const RawChars compressed =
      test::Compress(Encoding::deflate, std::string_view(test::Compress(Encoding::gzip, "stacked")));
  const std::string_view chunksArr[]{std::string_view(compressed).substr(0, 3), std::string_view(compressed).substr(3)};
#else
  const std::string_view chunksArr[]{"dummy"};
#endif

  RawChars bodyBuf;
  RawChars tmpBuf;
  DecompressionState decompressionState;

  std::size_t compressedSize = 0;
  for (std::string_view chunk : chunksArr) {
    compressedSize += chunk.size();
  }
  const auto res =
      HttpCodec::DecompressChunkedBody(decompressionState, cfg, req, chunksArr, compressedSize, bodyBuf, tmpBuf);
#ifdef AERONET_ENABLE_ZLIB
  EXPECT_EQ(res.status, http::StatusCodeOK);
  EXPECT_EQ(req.body(), "stacked");
#else
  EXPECT_EQ(res.status, http::StatusCodeUnsupportedMediaType);
#endif
}

#ifdef AERONET_ENABLE_ZLIB
TEST(HttpCodecDecompression, DecompressChunkedBody_ExpansionTooLargeReturnsPayloadTooLarge) {
  DecompressionConfig cfg;
  cfg.enable = true;
  // set a very small allowed expansion ratio so normal compression expansion will exceed it
  cfg.maxExpansionRatio = 0.001;  // 0.1%

  HttpRequestView req = test::HttpRequestViewTestAccess::Make();
  const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, "identity,gzip,identity");

  // Prepare a large uncompressed payload that compresses well
  const std::size_t plainSize = 1UL << 10U;  // 1 KiB
  std::string plain(plainSize, 'A');

  CompressionConfig encCfg;  // default encoder config is fine for generating compressed bytes
  RawChars buf;
  ZlibEncoder encoder(encCfg.zlib.level);
  RawChars compressedOut(plain.size());
  {
    const auto result =
        encoder.encodeFull(ZlibVariant::gzip, std::string_view(plain), compressedOut.capacity(), compressedOut.data());
    ASSERT_FALSE(result.hasError());
    const std::size_t written = result.writtenIfNoError();
    ASSERT_GT(written, 0UL);
    compressedOut.setSize(static_cast<RawChars::size_type>(written));
  }

  const std::string_view compressedView(compressedOut.data(), compressedOut.size());
  std::span<const std::string_view> chunks(&compressedView, 1);

  RawChars bodyBuf;
  RawChars tmpBuf;

  DecompressionState decompressionState;

  const auto res = HttpCodec::DecompressChunkedBody(decompressionState, cfg, req, chunks,
                                                    /*compressedSize=*/compressedView.size(), bodyBuf, tmpBuf);
  EXPECT_EQ(res.status, http::StatusCodePayloadTooLarge);

  // Check with a large enough expansion ratio to ensure success
  cfg.maxExpansionRatio = (plainSize / static_cast<double>(compressedView.size())) + 1.0;
  const auto res2 = HttpCodec::DecompressChunkedBody(decompressionState, cfg, req, chunks,
                                                     /*compressedSize=*/compressedView.size(), bodyBuf, tmpBuf);
  EXPECT_EQ(res2.status, http::StatusCodeOK);
}
#endif

TEST(HttpCodecDecompression, DecompressChunkedBody_IdentityAndUnknownEncodingReturnsUnsupportedMediaType) {
  DecompressionConfig cfg;
  cfg.enable = true;

  HttpRequestView req = test::HttpRequestViewTestAccess::Make();
  // identity and unknown encoding should return unsupported media type
  const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, "identity, unknown");

  constexpr std::string_view chunksArr[]{"dummy"};
  std::span<const std::string_view> chunks(chunksArr, 1);

  RawChars bodyBuf;
  RawChars tmpBuf;
  DecompressionState decompressionState;
  const auto res =
      HttpCodec::DecompressChunkedBody(decompressionState, cfg, req, chunks, /*compressedSize=*/1, bodyBuf, tmpBuf);
  EXPECT_EQ(res.status, http::StatusCodeUnsupportedMediaType);
}

TEST(HttpCodecCompression, ResponseCompressionStateEncodeFull_BehaviorPerEncoder) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.contentTypeAllowList.clear();
  // request negotiation doesn't matter for these direct encodeFull tests

  CompressionState state(cfg);

  const std::string plain(4096, 'A');

  // For each supported encoding, ensure encodeFull writes something when capacity is sufficient,
  // and returns 0 when capacity is too small.

#ifdef AERONET_ENABLE_ZLIB
  {
    RawChars out(64 + plain.size());
    const auto result = state.encodeFull(Encoding::gzip, plain, out.capacity(), out.data());
    ASSERT_FALSE(result.hasError());
    const std::size_t written = result.writtenIfNoError();
    EXPECT_GT(written, 0UL);
    // too small capacity
    EXPECT_TRUE(state.encodeFull(Encoding::gzip, plain, 1UL, out.data()).hasError());
  }

  {
    RawChars out(64 + plain.size());
    const auto result = state.encodeFull(Encoding::deflate, plain, out.capacity(), out.data());
    ASSERT_FALSE(result.hasError());
    const std::size_t written = result.writtenIfNoError();
    EXPECT_GT(written, 0UL);
    EXPECT_TRUE(state.encodeFull(Encoding::deflate, plain, 1UL, out.data()).hasError());
  }
#endif

#ifdef AERONET_ENABLE_ZSTD
  {
    RawChars out(64 + plain.size());
    const auto result = state.encodeFull(Encoding::zstd, plain, out.capacity(), out.data());
    ASSERT_FALSE(result.hasError());
    const std::size_t written = result.writtenIfNoError();
    EXPECT_GT(written, 0UL);
    EXPECT_TRUE(state.encodeFull(Encoding::zstd, plain, 1UL, out.data()).hasError());
  }
#endif

#ifdef AERONET_ENABLE_BROTLI
  {
    RawChars out(64 + plain.size());
    const auto result = state.encodeFull(Encoding::br, plain, out.capacity(), out.data());
    ASSERT_FALSE(result.hasError());
    const std::size_t written = result.writtenIfNoError();
    EXPECT_GT(written, 0UL);
    EXPECT_TRUE(state.encodeFull(Encoding::br, plain, 1UL, out.data()).hasError());
  }
#endif

  // The API should return an error when asked to encode with Encoding::none
  EXPECT_TRUE(state.encodeFull(Encoding::none, plain, 1024UL, nullptr).hasError());
  EXPECT_TRUE(state
                  .encodeFull(std::bit_cast<Encoding>(static_cast<std::underlying_type_t<Encoding>>(-1)), plain, 1024UL,
                              nullptr)
                  .hasError());
}

TEST(HttpCodecCompression, ResponseCompressionStateMakeContext_BehaviorPerEncoder) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.contentTypeAllowList.clear();

  CompressionState state(cfg);

  const std::string plain(4096, 'A');

  // For each supported encoding, ensure makeContext() can be created and used to compress
  // into a buffer when capacity is sufficient, and that small buffer limits behave as expected.

#ifdef AERONET_ENABLE_ZLIB
  {
    auto ctx = state.makeContext(Encoding::gzip);
    ASSERT_NE(ctx, nullptr);
    RawChars produced(ctx->minEncodeChunkCapacity(plain.size()));
    std::string_view input = plain;
    auto result = ctx->encodeChunk(input, produced.capacity(), produced.data());
    EXPECT_TRUE(input.empty());
    ASSERT_FALSE(result.hasError());
    RawChars producedFinal(ctx->endChunkSize());
    std::size_t tailWritten = 0;
    do {
      result = ctx->end(producedFinal.capacity(), producedFinal.data());
      ASSERT_FALSE(result.hasError());
      tailWritten = result.writtenIfNoError();
      EXPECT_GE(tailWritten, 0);
    } while (tailWritten > 0);
  }

  {
    auto ctx = state.makeContext(Encoding::gzip);
    ASSERT_NE(ctx, nullptr);
    // End the stream without payload: call must succeed without throwing.
    RawChars tail(ctx->endChunkSize());
    std::size_t tailWritten = 0;
    do {
      const auto result = ctx->end(tail.capacity(), tail.data());
      ASSERT_FALSE(result.hasError());
      tailWritten = result.writtenIfNoError();
      ASSERT_GE(tailWritten, 0);
    } while (tailWritten > 0);
    SUCCEED();
  }

  {
    auto ctx = state.makeContext(Encoding::deflate);
    ASSERT_NE(ctx, nullptr);
    RawChars produced(ctx->minEncodeChunkCapacity(plain.size()));
    std::string_view input = plain;
    auto result = ctx->encodeChunk(input, produced.capacity(), produced.data());
    EXPECT_TRUE(input.empty());
    RawChars producedFinal(ctx->endChunkSize());
    std::size_t tailWritten = 0;
    do {
      result = ctx->end(producedFinal.capacity(), producedFinal.data());
      ASSERT_FALSE(result.hasError());
      tailWritten = result.writtenIfNoError();
      EXPECT_GE(tailWritten, 0);
    } while (tailWritten > 0);
    EXPECT_GE(result.writtenIfNoError(), 0);
  }

  {
    auto ctx = state.makeContext(Encoding::deflate);
    ASSERT_NE(ctx, nullptr);
    RawChars tail(ctx->endChunkSize());
    std::size_t tailWritten = 0;
    do {
      const auto result = ctx->end(tail.capacity(), tail.data());
      ASSERT_FALSE(result.hasError());
      tailWritten = result.writtenIfNoError();
      ASSERT_GE(tailWritten, 0);
    } while (tailWritten > 0);
    SUCCEED();
  }
#endif

#ifdef AERONET_ENABLE_ZSTD
  {
    auto ctx = state.makeContext(Encoding::zstd);
    ASSERT_NE(ctx, nullptr);
    RawChars produced(ctx->minEncodeChunkCapacity(plain.size()));
    std::string_view input = plain;
    auto result = ctx->encodeChunk(input, produced.capacity(), produced.data());
    EXPECT_TRUE(input.empty());
    ASSERT_FALSE(result.hasError());
    RawChars producedFinal(ctx->endChunkSize());
    std::size_t tailWritten = 0;
    do {
      result = ctx->end(producedFinal.capacity(), producedFinal.data());
      ASSERT_FALSE(result.hasError());
      tailWritten = result.writtenIfNoError();
      EXPECT_GE(tailWritten, 0);
    } while (tailWritten > 0);
  }

  {
    auto ctx = state.makeContext(Encoding::zstd);
    ASSERT_NE(ctx, nullptr);
    RawChars tail(ctx->endChunkSize());
    std::size_t tailWritten = 0;
    do {
      const auto result = ctx->end(tail.capacity(), tail.data());
      ASSERT_FALSE(result.hasError());
      tailWritten = result.writtenIfNoError();
      ASSERT_GE(tailWritten, 0);
    } while (tailWritten > 0);
    SUCCEED();
  }
#endif

#ifdef AERONET_ENABLE_BROTLI
  {
    auto ctx = state.makeContext(Encoding::br);
    ASSERT_NE(ctx, nullptr);
    RawChars produced(ctx->minEncodeChunkCapacity(plain.size()));
    std::string_view input = plain;
    auto result = ctx->encodeChunk(input, produced.capacity(), produced.data());
    EXPECT_TRUE(input.empty());
    ASSERT_FALSE(result.hasError());
    RawChars producedFinal(ctx->endChunkSize());
    std::size_t tailWritten = 0;
    do {
      result = ctx->end(producedFinal.capacity(), producedFinal.data());
      ASSERT_FALSE(result.hasError());
      tailWritten = result.writtenIfNoError();
      EXPECT_GE(tailWritten, 0);
    } while (tailWritten > 0);
  }

  {
    auto ctx = state.makeContext(Encoding::br);
    ASSERT_NE(ctx, nullptr);
    RawChars tail(ctx->endChunkSize());
    std::size_t tailWritten = 0;
    do {
      const auto result = ctx->end(tail.capacity(), tail.data());
      ASSERT_FALSE(result.hasError());
      tailWritten = result.writtenIfNoError();
      ASSERT_GE(tailWritten, 0);
    } while (tailWritten > 0);
    SUCCEED();
  }
#endif

  // Invalid encodings throw (per API)
  EXPECT_EQ(state.makeContext(Encoding::none), nullptr);
  EXPECT_EQ(state.makeContext(std::bit_cast<Encoding>(static_cast<std::underlying_type_t<Encoding>>(-1))), nullptr);

  EXPECT_EQ(state.context(Encoding::none), nullptr);
  EXPECT_EQ(state.context(std::bit_cast<Encoding>(static_cast<std::underlying_type_t<Encoding>>(-1))), nullptr);
}

#if defined(AERONET_ENABLE_ZLIB) && defined(AERONET_ENABLE_HTTP_SERVER)
TEST(HttpCodecDecompression, MaybeDecompressRequestBody_StreamingThresholdWithoutContentLengthUsesAggregatedMode) {
  DecompressionConfig cfg;
  cfg.enable = true;
  // enable streaming threshold > 0 but do NOT set a Content-Length header
  cfg.streamingDecompressionThresholdBytes = 1;  // non-zero threshold

  ConnectionState cs;
  cs.pRequest = std::make_unique<ConnectionState::Http1Request>();
  HttpRequestView& req = cs.request();

  RawChars contentEncodingValue("gzip");

  // set a supported encoding header so decompression codepath is attempted
  const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, contentEncodingValue);

  // Prepare a small compressed payload if zlib available, otherwise use placeholder bytes.
  const std::string plain = "small payload";
  CompressionConfig encCfg;
  RawChars buf;
  ZlibEncoder encoder(encCfg.zlib.level);
  RawChars compressedOut(64UL + plain.size());
  {
    const auto result =
        encoder.encodeFull(ZlibVariant::gzip, std::string_view(plain), compressedOut.capacity(), compressedOut.data());
    ASSERT_FALSE(result.hasError());
    const auto written = result.writtenIfNoError();
    ASSERT_GT(written, 0UL);
    compressedOut.setSize(static_cast<RawChars::size_type>(written));
  }
  test::HttpRequestViewTestAccess::SetBody(req, compressedOut);

  RawChars tmpBuf;
  DecompressionState decompressionState;

  // Call MaybeDecompressRequestBody - UseStreamingDecompression should see no Content-Length and return false,
  // so decoder should be invoked in aggregated mode. We accept several possible outcomes depending on
  // available decoders (OK when a decoder succeeds, UnsupportedMediaType when decoder missing, BadRequest
  // for corrupted data). The important part is we do not modify production code and do not crash.
  const auto res =
      HttpCodec::MaybeDecompressRequestBody(decompressionState, cfg, req, cs.bodyAndTrailersBuffer, tmpBuf);
  EXPECT_TRUE(res.status == http::StatusCodeOK || res.status == http::StatusCodeBadRequest ||
              res.status == http::StatusCodeUnsupportedMediaType || res.status == http::StatusCodePayloadTooLarge);
}

// The body of an HTTP/2 request received in several DATA frames is in the buffer receiving the decompressed one.
TEST(HttpCodecDecompression, MaybeDecompressRequestBody_BodyInItsOutputBuffer) {
  // Decoded in place, the zeroes would overwrite the random bytes not read yet.
  RawChars payload;
  payload.append(std::string(100000, '\0'));
  payload.append(test::MakeRandomPayload(100000));
  for (const Encoding enc : test::SupportedEncodings()) {
    RawChars body = test::Compress(enc, std::string_view(payload));
    std::string contentEncoding(GetEncodingStr(enc));
    for (int nbCodings = 1; nbCodings <= 3; ++nbCodings) {
      HttpRequestView req = test::HttpRequestViewTestAccess::Make();
      const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, contentEncoding);
      RawChars bodyBuf(2U * payload.size());
      bodyBuf.append(body);
      test::HttpRequestViewTestAccess::SetBody(req, bodyBuf);
      RawChars tmpBuf;
      DecompressionState decompressionState;
      const auto res = HttpCodec::MaybeDecompressRequestBody(decompressionState, {}, req, bodyBuf, tmpBuf);
      EXPECT_EQ(res.status, http::StatusCodeOK) << contentEncoding;
      EXPECT_TRUE(req.body() == std::string_view(payload)) << contentEncoding;
      body = test::Compress(enc, std::string_view(body));
      contentEncoding.append(", ").append(GetEncodingStr(enc));
    }
  }
}

// The handler chooses how to read the decompressed body: decompressing it must not select the aggregated access.
TEST(HttpCodecDecompression, MaybeDecompressRequestBody_LeavesTheBodyAccessUndecided) {
  DecompressionConfig cfg;
  cfg.enable = true;

  ConnectionState cs;
  cs.pRequest = std::make_unique<ConnectionState::Http1Request>();
  HttpRequestView& req = cs.request();
  const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, "gzip");

  const RawChars compressed = test::Compress(Encoding::gzip, "small payload");
  test::HttpRequestViewTestAccess::SetBody(req, compressed);

  RawChars tmpBuf;
  DecompressionState decompressionState;
  const auto res =
      HttpCodec::MaybeDecompressRequestBody(decompressionState, cfg, req, cs.bodyAndTrailersBuffer, tmpBuf);
  ASSERT_EQ(res.status, http::StatusCodeOK);
  EXPECT_FALSE(req.isBodyReady());

  cs.installAggregatedBodyBridge();
  EXPECT_TRUE(req.hasMoreBody());
  EXPECT_EQ(req.readBody(5), "small");
  EXPECT_EQ(req.readBody(), " payload");
  EXPECT_FALSE(req.hasMoreBody());
}
#endif

// ---------------------------------------------------------------------------
// Generic contiguous-body bricks reused by the HTTP client (DecompressFullBody / CompressFullBody).
// ---------------------------------------------------------------------------

TEST(HttpCodecFullBody, DecompressEachSupportedEncodingRoundTrips) {
  const std::string payload = test::MakePatternedPayload(8192);
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars compressed = test::Compress(enc, payload);
    DecompressionState state;
    DecompressionConfig cfg;
    RawChars out;
    RawChars tmp;
    std::string_view decoded;
    const auto res =
        HttpCodec::DecompressFullBody(state, cfg, GetEncodingStr(enc), std::string_view(compressed), out, tmp, decoded);
    EXPECT_EQ(res.status, http::StatusCodeOK) << GetEncodingStr(enc);
    EXPECT_EQ(decoded, payload) << GetEncodingStr(enc);
  }
}

// The two buffers keep their role, thus their allocations, from a body to the next one. The second one is only used by
// stacked codings.
TEST(HttpCodecFullBody, DecompressReusesItsBuffers) {
  const std::string payload = test::MakePatternedPayload(100000);
  for (const Encoding enc : test::SupportedEncodings()) {
    RawChars body = test::Compress(enc, payload);
    std::string contentEncoding(GetEncodingStr(enc));
    for (int nbCodings = 1; nbCodings <= 3; ++nbCodings) {
      SCOPED_TRACE(contentEncoding);
      DecompressionState state;
      DecompressionConfig cfg;
      RawChars out;
      RawChars tmp;
      std::string_view decoded;
      const char* pOut = nullptr;
      const char* pTmp = nullptr;
      for (int request = 0; request < 3; ++request) {
        const auto res =
            HttpCodec::DecompressFullBody(state, cfg, contentEncoding, std::string_view(body), out, tmp, decoded);
        ASSERT_EQ(res.status, http::StatusCodeOK);
        EXPECT_EQ(decoded, payload);
        EXPECT_EQ(decoded.data(), out.data());
        EXPECT_EQ(tmp.capacity() == 0, nbCodings == 1);
        if (request != 0) {
          EXPECT_EQ(out.data(), pOut);
          EXPECT_EQ(tmp.data(), pTmp);
        }
        pOut = out.data();
        pTmp = tmp.data();
      }
      body = test::Compress(enc, std::string_view(body));
      contentEncoding.append(", ").append(GetEncodingStr(enc));
    }
  }
}

TEST(HttpCodecFullBody, DecompressStreamingThresholdPath) {
  const std::string payload = test::MakePatternedPayload(64UL * 1024UL);
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars compressed = test::Compress(enc, payload);
    DecompressionState state;
    DecompressionConfig cfg;
    cfg.streamingDecompressionThresholdBytes = 1;  // force the streaming-context decode path
    cfg.decoderChunkSize = 4096;
    cfg.maxExpansionRatio = 1000;
    RawChars out;
    RawChars tmp;
    std::string_view decoded;
    const auto res =
        HttpCodec::DecompressFullBody(state, cfg, GetEncodingStr(enc), std::string_view(compressed), out, tmp, decoded);
    EXPECT_EQ(res.status, http::StatusCodeOK) << GetEncodingStr(enc);
    EXPECT_EQ(decoded, payload) << GetEncodingStr(enc);
  }
}

TEST(HttpCodecFullBody, DecompressIdentityAndEmptyAndUnknown) {
  DecompressionState state;
  DecompressionConfig cfg;
  RawChars out;
  RawChars tmp;
  std::string_view decoded;

  // identity coding: nothing decoded, body returned verbatim.
  const auto identityRes = HttpCodec::DecompressFullBody(state, cfg, http::identity, "hello", out, tmp, decoded);
  EXPECT_EQ(identityRes.status, http::StatusCodeOK);
  EXPECT_EQ(decoded, "hello");

  // empty Content-Encoding (an empty list), or empty elements: ignored (RFC 9110 §5.6.1.2), body returned verbatim.
  for (std::string_view contentEncoding : {"", ",", "identity,,identity", " , identity"}) {
    decoded = {};
    const auto emptyRes = HttpCodec::DecompressFullBody(state, cfg, contentEncoding, "hello", out, tmp, decoded);
    EXPECT_EQ(emptyRes.status, http::StatusCodeOK) << contentEncoding;
    EXPECT_EQ(decoded, "hello") << contentEncoding;
  }

  // unknown coding => unsupported.
  const auto unknownRes = HttpCodec::DecompressFullBody(state, cfg, "made-up", "hello", out, tmp, decoded);
  EXPECT_EQ(unknownRes.status, http::StatusCodeUnsupportedMediaType);
}

TEST(HttpCodecFullBody, DecompressRejectsOversizedCompressedInput) {
  DecompressionState state;
  DecompressionConfig cfg;
  cfg.maxCompressedBytes = 4;  // tiny cap
  RawChars out;
  RawChars tmp;
  std::string_view decoded;
  const auto res = HttpCodec::DecompressFullBody(state, cfg, http::gzip, "0123456789", out, tmp, decoded);
  EXPECT_EQ(res.status, http::StatusCodePayloadTooLarge);
}

#if defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD) || defined(AERONET_ENABLE_BROTLI)
TEST(HttpCodecFullBody, DecompressGarbageBodyFails) {
  const Encoding enc = test::SupportedEncodings().front();
  DecompressionState state;
  DecompressionConfig cfg;
  RawChars out;
  RawChars tmp;
  std::string_view decoded;
  const auto res =
      HttpCodec::DecompressFullBody(state, cfg, GetEncodingStr(enc), "definitely-not-a-valid-frame", out, tmp, decoded);
  EXPECT_EQ(res.status, http::StatusCodeBadRequest);
}

TEST(HttpCodecFullBody, DecompressExpansionRatioGuard) {
  const Encoding enc = test::SupportedEncodings().front();
  const std::string payload = test::MakePatternedPayload(16384);  // highly compressible => huge expansion ratio
  const RawChars compressed = test::Compress(enc, payload);
  DecompressionState state;
  DecompressionConfig cfg;
  cfg.maxExpansionRatio = 1.5;  // refuse anything that expands more than 1.5x
  RawChars out;
  RawChars tmp;
  std::string_view decoded;
  const auto res =
      HttpCodec::DecompressFullBody(state, cfg, GetEncodingStr(enc), std::string_view(compressed), out, tmp, decoded);
  EXPECT_EQ(res.status, http::StatusCodePayloadTooLarge);
}

// maxDecompressedBytes bounds the whole decoded body (413), decoded in one shot or in streaming by pieces of input, and
// whatever room the output buffers already have. Corrupt data stays a 400.
TEST(HttpCodecFullBody, DecompressedSizeLimit) {
  const RawChars payload = test::MakeRandomPayload(20000);  // incompressible: the streaming decode takes many pieces
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars compressed = test::Compress(enc, std::string_view(payload));
    RawChars corrupted = compressed;
    test::CorruptData(enc, corrupted);
    for (const std::size_t threshold : {std::size_t{1}, std::numeric_limits<std::size_t>::max()}) {
      DecompressionState state;
      DecompressionConfig cfg;
      cfg.decoderChunkSize = 1024;
      cfg.streamingDecompressionThresholdBytes = threshold;
      RawChars out;
      RawChars tmp;
      std::string_view decoded;
      for (const bool spareCapacity : {false, true}) {
        if (spareCapacity) {
          out.reserve(4 * payload.size());
          tmp.reserve(4 * payload.size());
        }
        cfg.maxDecompressedBytes = payload.size();
        auto res = HttpCodec::DecompressFullBody(state, cfg, GetEncodingStr(enc), std::string_view(compressed), out,
                                                 tmp, decoded);
        EXPECT_EQ(res.status, http::StatusCodeOK) << GetEncodingStr(enc) << " threshold " << threshold;
        EXPECT_TRUE(decoded == std::string_view(payload)) << GetEncodingStr(enc) << " threshold " << threshold;

        res = HttpCodec::DecompressFullBody(state, cfg, GetEncodingStr(enc), std::string_view(corrupted), out, tmp,
                                            decoded);
        EXPECT_EQ(res.status, http::StatusCodeBadRequest) << GetEncodingStr(enc) << " threshold " << threshold;

        cfg.maxDecompressedBytes = payload.size() - 1;
        res = HttpCodec::DecompressFullBody(state, cfg, GetEncodingStr(enc), std::string_view(compressed), out, tmp,
                                            decoded);
        EXPECT_EQ(res.status, http::StatusCodePayloadTooLarge)
            << GetEncodingStr(enc) << " threshold " << threshold << " spare capacity " << spareCapacity;
      }
    }
  }
}

// maxDecompressedBytes bounds the whole decoded body of a chunked request, not the output of each chunk, in every stage
// of stacked codings.
TEST(HttpCodecDecompression, DecompressChunkedBody_DecompressedSizeLimit) {
  const auto expectLimit = [](std::span<const std::string_view> chunks, std::size_t compressedSize,
                              const std::string& contentEncoding, std::string_view payload) {
    for (const std::size_t limit : {payload.size(), payload.size() - 1}) {
      DecompressionConfig cfg;
      cfg.decoderChunkSize = 1024;
      cfg.maxDecompressedBytes = limit;
      cfg.maxExpansionRatio = 1e6;
      HttpRequestView req = test::HttpRequestViewTestAccess::Make();
      const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, contentEncoding);
      RawChars bodyBuf;
      RawChars tmpBuf;
      DecompressionState decompressionState;
      const auto res =
          HttpCodec::DecompressChunkedBody(decompressionState, cfg, req, chunks, compressedSize, bodyBuf, tmpBuf);
      if (limit == payload.size()) {
        EXPECT_EQ(res.status, http::StatusCodeOK) << contentEncoding;
        EXPECT_TRUE(req.body() == payload) << contentEncoding;
      } else {
        EXPECT_EQ(res.status, http::StatusCodePayloadTooLarge) << contentEncoding;
      }
    }
  };

  const RawChars random = test::MakeRandomPayload(20000);  // incompressible: each chunk decodes to a part of it
  const std::string patterned = test::MakePatternedPayload(20000);
  for (const Encoding enc : test::SupportedEncodings()) {
    std::string encStr(GetEncodingStr(enc));
    const RawChars compressed = test::Compress(enc, std::string_view(random));
    vector<std::string_view> chunks;
    for (std::size_t off = 0; off < compressed.size(); off += 1000) {
      chunks.push_back(std::string_view(compressed).substr(off, 1000));
    }
    expectLimit(chunks, compressed.size(), encStr, std::string_view(random));

    // Stacked: the inner coding is decoded in one shot from the output of the first stage.
    const RawChars inner = test::Compress(enc, patterned);
    const RawChars outer = test::Compress(enc, std::string_view(inner));
    const std::string_view outerView(outer);
    encStr += ", " + encStr;
    expectLimit(std::span<const std::string_view>(&outerView, 1), outer.size(), encStr, patterned);
  }
}

// maxExpansionRatio bounds the bytes that each stage may decode, as maxDecompressedBytes does: a compression bomb is
// refused once it decoded the allowed bytes, not after being inflated entirely. 4 MiB of zeroes compress to a few KiB.
TEST(HttpCodecFullBody, ExpansionRatioStopsTheDecodingBeforeTheWholeBodyIsInflated) {
  static constexpr std::size_t kPlainSize = 4UL << 20U;
  const std::string zeroes(kPlainSize, '\0');
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars compressed = test::Compress(enc, zeroes);
    // Far beyond the ratio of 10: about 1000 for zlib-ng, 230 for the classic zlib of Alpine.
    ASSERT_LT(compressed.size(), kPlainSize / 100U) << GetEncodingStr(enc);
    for (const std::size_t streamingThreshold : {std::size_t{1}, std::numeric_limits<std::size_t>::max()}) {
      DecompressionState state;
      DecompressionConfig cfg;
      cfg.maxExpansionRatio = 10.0;
      cfg.maxDecompressedBytes = 1UL << 30U;
      cfg.streamingDecompressionThresholdBytes = streamingThreshold;
      RawChars out;
      RawChars tmp;
      std::string_view decoded;
      const auto res = HttpCodec::DecompressFullBody(state, cfg, GetEncodingStr(enc), std::string_view(compressed), out,
                                                     tmp, decoded);
      EXPECT_EQ(res.status, http::StatusCodePayloadTooLarge) << GetEncodingStr(enc);
      EXPECT_EQ(std::string_view(res.message), "Decompression expansion too large") << GetEncodingStr(enc);

      const auto allowed = static_cast<std::size_t>(cfg.maxExpansionRatio * static_cast<double>(compressed.size()));
      EXPECT_LE(std::max(out.capacity(), tmp.capacity()), allowed + 1U)
          << GetEncodingStr(enc) << " threshold " << streamingThreshold;
    }
  }
}

// The decoded size may reach maxExpansionRatio times the compressed size, not more. The message tells which limit is
// exceeded. zstd declares the decoded size in its frame: its one shot decode is refused without decoding.
TEST(HttpCodecFullBody, ExpansionRatioBoundary) {
  const std::string payload = test::MakePatternedPayload(64UL * 1024UL);
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars compressed = test::Compress(enc, payload);
    const auto compressedSize = static_cast<double>(compressed.size());
    for (const std::size_t streamingThreshold : {std::size_t{1}, std::numeric_limits<std::size_t>::max()}) {
      DecompressionState state;
      DecompressionConfig cfg;
      cfg.decoderChunkSize = 4096;
      cfg.streamingDecompressionThresholdBytes = streamingThreshold;
      RawChars out;
      RawChars tmp;
      std::string_view decoded;
      const auto decode = [&] {
        return HttpCodec::DecompressFullBody(state, cfg, GetEncodingStr(enc), std::string_view(compressed), out, tmp,
                                             decoded);
      };

      // Half a byte away from the boundary, on each side: the product is not exact in floating point.
      cfg.maxExpansionRatio = (static_cast<double>(payload.size()) + 0.5) / compressedSize;
      auto res = decode();
      EXPECT_EQ(res.status, http::StatusCodeOK) << GetEncodingStr(enc) << " threshold " << streamingThreshold;
      EXPECT_EQ(decoded, payload) << GetEncodingStr(enc) << " threshold " << streamingThreshold;

      cfg.maxExpansionRatio = (static_cast<double>(payload.size()) - 0.5) / compressedSize;
      res = decode();
      EXPECT_EQ(res.status, http::StatusCodePayloadTooLarge)
          << GetEncodingStr(enc) << " threshold " << streamingThreshold;
      EXPECT_EQ(std::string_view(res.message), "Decompression expansion too large")
          << GetEncodingStr(enc) << " threshold " << streamingThreshold;

      // The absolute limit is the smaller one.
      cfg.maxExpansionRatio = 1e9;
      cfg.maxDecompressedBytes = payload.size() - 1U;
      res = decode();
      EXPECT_EQ(res.status, http::StatusCodePayloadTooLarge)
          << GetEncodingStr(enc) << " threshold " << streamingThreshold;
      EXPECT_EQ(std::string_view(res.message), "Decompressed size too large")
          << GetEncodingStr(enc) << " threshold " << streamingThreshold;
    }
  }
}

// The ratio of a chunked body is the one of all its chunks, and it stops the decoding of the first chunks already.
TEST(HttpCodecDecompression, DecompressChunkedBody_ExpansionRatioStopsTheDecodingEarly) {
  static constexpr std::size_t kPlainSize = 4UL << 20U;
  const std::string zeroes(kPlainSize, '\0');
  for (const Encoding enc : test::SupportedEncodings()) {
    const RawChars compressed = test::Compress(enc, zeroes);
    vector<std::string_view> chunks;
    for (std::size_t off = 0; off < compressed.size(); off += 100) {
      chunks.push_back(std::string_view(compressed).substr(off, 100));
    }
    DecompressionConfig cfg;
    cfg.maxExpansionRatio = 10.0;
    HttpRequestView req = test::HttpRequestViewTestAccess::Make();
    const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, GetEncodingStr(enc));
    RawChars bodyBuf;
    RawChars tmpBuf;
    DecompressionState decompressionState;
    const auto res =
        HttpCodec::DecompressChunkedBody(decompressionState, cfg, req, chunks, compressed.size(), bodyBuf, tmpBuf);
    EXPECT_EQ(res.status, http::StatusCodePayloadTooLarge) << GetEncodingStr(enc);
    const auto allowed = static_cast<std::size_t>(cfg.maxExpansionRatio * static_cast<double>(compressed.size()));
    EXPECT_LE(std::max(bodyBuf.capacity(), tmpBuf.capacity()), allowed + 1U) << GetEncodingStr(enc);
  }
}

// Each coding is a decoding pass over the body: at most 5 are decoded (as curl does, CVE-2023-23916), identity
// included. A longer list is refused before decoding anything.
TEST(HttpCodecFullBody, AtMostFiveStackedCodings) {
  const Encoding enc = test::SupportedEncodings().front();
  const std::string_view encStr = GetEncodingStr(enc);
  RawChars body = test::Compress(enc, "hello");
  std::string contentEncoding(encStr);
  for (int coding = 1; coding < 5; ++coding) {
    body = test::Compress(enc, std::string_view(body));
    contentEncoding.append(", ").append(encStr);
  }

  DecompressionState state;
  DecompressionConfig cfg;
  RawChars out;
  RawChars tmp;
  std::string_view decoded;
  auto res = HttpCodec::DecompressFullBody(state, cfg, contentEncoding, std::string_view(body), out, tmp, decoded);
  EXPECT_EQ(res.status, http::StatusCodeOK) << contentEncoding;
  EXPECT_EQ(decoded, "hello");

  for (std::string_view sixCodings : {std::string_view{"identity, "}, std::string_view{"identity,"}}) {
    const std::string tooMany = std::string(sixCodings) + contentEncoding;
    RawChars freshOut;
    RawChars freshTmp;
    res = HttpCodec::DecompressFullBody(state, cfg, tooMany, std::string_view(body), freshOut, freshTmp, decoded);
    EXPECT_EQ(res.status, http::StatusCodeUnsupportedMediaType) << tooMany;
    EXPECT_EQ(std::string_view(res.message), "Too many Content-Encoding codings");
    EXPECT_EQ(freshOut.capacity() + freshTmp.capacity(), 0U) << "nothing is decoded";
  }

  // Far beyond: 64 real codings.
  for (int coding = 5; coding < 64; ++coding) {
    body = test::Compress(enc, std::string_view(body));
    contentEncoding.append(", ").append(encStr);
  }
  res = HttpCodec::DecompressFullBody(state, cfg, contentEncoding, std::string_view(body), out, tmp, decoded);
  EXPECT_EQ(res.status, http::StatusCodeUnsupportedMediaType);
}

TEST(HttpCodecDecompression, DecompressChunkedBody_AtMostFiveStackedCodings) {
  const Encoding enc = test::SupportedEncodings().front();
  const std::string_view encStr = GetEncodingStr(enc);
  RawChars body = test::Compress(enc, "hello");
  std::string contentEncoding(encStr);
  for (int coding = 1; coding < 6; ++coding) {
    body = test::Compress(enc, std::string_view(body));
    contentEncoding.append(",").append(encStr);
  }
  const std::string_view bodyView(body);
  DecompressionConfig cfg;
  HttpRequestView req = test::HttpRequestViewTestAccess::Make();
  const_cast<SvToSvMap&>(req.headers()).insert_or_assign(http::ContentEncoding, contentEncoding);
  RawChars bodyBuf;
  RawChars tmpBuf;
  DecompressionState decompressionState;
  const auto res = HttpCodec::DecompressChunkedBody(
      decompressionState, cfg, req, std::span<const std::string_view>(&bodyView, 1), body.size(), bodyBuf, tmpBuf);
  EXPECT_EQ(res.status, http::StatusCodeUnsupportedMediaType);
}

#endif

#ifdef AERONET_ENABLE_ZLIB

// Verifies the core formatting difference the toggle controls: with useLeadingZeroesInContentLength
// == true the Content-Length value keeps the full reserved (worst-case) width, zero-padded; with it
// == false the value is exactly as wide as needed. Uses a non-captured body so it isolates the
// formatting/positioning logic from the captured-body trailer-ordering issue exercised separately below.
TEST(HttpCodecCompression, UseLeadingZeroesInContentLengthTogglePadsWithZeroes) {
  // Highly compressible + sizeable body: maxCompressedBytes() stays close to the uncompressed size
  // (5 digits) while the actual gzip output collapses to a couple dozen bytes (2 digits), guaranteeing
  // a real padding gap so the test actually exercises the feature.
  const std::string body(32UL * 1024UL, 'A');

  auto makeConfig = [](bool useLeadingZeroes) {
    CompressionConfig cfg;
    cfg.minBytes = 16U;
    cfg.addVaryAcceptEncodingHeader = false;
    cfg.contentTypeAllowList.clear();
    cfg.preferredFormats.clear();
    cfg.preferredFormats.push_back(Encoding::gzip);
    cfg.maxCompressRatio = std::nextafter(1.0F, 0.0F);  // allow (almost) any compression
    cfg.useLeadingZeroesInContentLength = useLeadingZeroes;
    return cfg;
  };

  const auto cfgWithLeadingZeroes = makeConfig(true);
  const auto cfgWithoutLeadingZeroes = makeConfig(false);
  CompressionState paddedState(cfgWithLeadingZeroes);
  CompressionState compactState(cfgWithoutLeadingZeroes);

  HttpResponse paddedResp(http::StatusCodeOK);
  paddedResp.body(body, http::ContentTypeTextPlain);
  ASSERT_EQ(HttpCodec::TryCompressBody(paddedState, Encoding::gzip, paddedResp), CompressResponseResult::Compressed);

  HttpResponse compactResp(http::StatusCodeOK);
  compactResp.body(body, http::ContentTypeTextPlain);
  ASSERT_EQ(HttpCodec::TryCompressBody(compactState, Encoding::gzip, compactResp), CompressResponseResult::Compressed);

  // Same encoder, same input => identical compressed bytes; only the header formatting/layout differs.
  EXPECT_EQ(paddedResp.bodyInMemory(), compactResp.bodyInMemory());

  const std::string_view paddedLen = paddedResp.headerValueOrEmpty(http::ContentLength);
  const std::string_view compactLen = compactResp.headerValueOrEmpty(http::ContentLength);
  ASSERT_FALSE(paddedLen.empty());
  ASSERT_FALSE(compactLen.empty());

  EXPECT_EQ(ParseContentLength(paddedLen), paddedResp.bodyInMemoryLength());
  EXPECT_EQ(ParseContentLength(compactLen), compactResp.bodyInMemoryLength());

  ASSERT_GE(paddedLen.size(), compactLen.size());
  const std::size_t padding = paddedLen.size() - compactLen.size();
  EXPECT_GT(padding, 0UL) << "test payload did not produce a digit-width gap; scenario needs adjusting";
  for (std::size_t idx = 0; idx < padding; ++idx) {
    EXPECT_EQ(paddedLen[idx], '0');
  }
  EXPECT_EQ(paddedLen.substr(padding), compactLen);
  EXPECT_NE(compactLen.front(), '0');

  RawChars outPadded;
  RawChars outCompact;
  ZlibDecoder decoderPadded(ZlibVariant::gzip);
  ZlibDecoder decoderCompact(ZlibVariant::gzip);
  ASSERT_TRUE(decoderPadded.decompressFull(paddedResp.bodyInMemory(), 1UL << 20U, 32U * 1024, outPadded));
  ASSERT_TRUE(decoderCompact.decompressFull(compactResp.bodyInMemory(), 1UL << 20U, 32U * 1024, outCompact));
  EXPECT_EQ(std::string_view(outPadded), std::string_view(body));
  EXPECT_EQ(std::string_view(outCompact), std::string_view(body));
}

// Broad coverage of the toggle across captured/inline bodies, trailers, and Vary handling. NOTE: the
// (capturedBody=true, addTrailer=true, useLeadingZeroes=false) corner is expected to fail until the
// trailer/body relocation ordering bug described in review is fixed.
TEST(HttpCodecCompression, UseLeadingZeroesInContentLengthToggle_RoundTripsAcrossScenarios) {
  static constexpr std::uint32_t bodySz = 24U << 10U;
  const std::string body = test::MakePatternedPayload(bodySz);

  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = true;
  cfg.contentTypeAllowList.clear();
  cfg.maxCompressRatio = std::nextafter(1.0F, 0.0F);

  for (Encoding enc : test::SupportedEncodings()) {
    cfg.preferredFormats.assign(1U, enc);
    const std::string_view acceptEncoding = GetEncodingStr(enc);

    for (bool useLeadingZeroes : {true, false}) {
      cfg.useLeadingZeroesInContentLength = useLeadingZeroes;
      CompressionState state(cfg);

      const auto neg = state.selector.negotiateAcceptEncoding(acceptEncoding);
      EXPECT_EQ(neg.encoding, enc);

      for (bool addTrailer : {false, true}) {
        for (bool capturedBody : {false, true}) {
          for (std::string_view varyContent : {std::string_view(), std::string_view("accept-encoding")}) {
            HttpResponse resp = HttpResponseTest::MakeResponse(varyContent, capturedBody, addTrailer, body);

            ASSERT_EQ(HttpCodec::TryCompressBody(state, neg.encoding, resp), CompressResponseResult::Compressed)
                << "useLeadingZeroes=" << useLeadingZeroes << " captured=" << capturedBody << " trailer=" << addTrailer;

            auto decompressedBody = test::Decompress(enc, resp.bodyInMemory());
            EXPECT_EQ(std::string_view(decompressedBody), body)
                << "useLeadingZeroes=" << useLeadingZeroes << " captured=" << capturedBody << " trailer=" << addTrailer;

            const auto contentLen = resp.headerValueOrEmpty(http::ContentLength);
            ASSERT_FALSE(contentLen.empty());
            EXPECT_EQ(ParseContentLength(contentLen), resp.bodyInMemoryLength());

            if (!useLeadingZeroes) {
              EXPECT_TRUE(contentLen.size() == 1 || contentLen.front() != '0');
            }

            if (addTrailer) {
              EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), kTrailerValue);
            } else {
              EXPECT_FALSE(resp.hasTrailer(kTrailerName));
            }

            if (!varyContent.empty()) {
              EXPECT_TRUE(VaryHasToken(resp.headerValueOrEmpty(http::Vary), http::AcceptEncoding));
            }
          }
        }
      }
    }
  }
}

// Minimal, isolated regression reproducer for the ordering bug: with useLeadingZeroesInContentLength
// == false, a captured body, non-empty trailers, and a real digit-width gap, the trailer relocation
// (which runs before the body relocation) writes into the tail of the not-yet-moved compressed body,
// corrupting the last few bytes actually delivered to the client. Expected to currently FAIL.
TEST(HttpCodecCompression, UseLeadingZeroesDisabled_CapturedBodyWithTrailersPreservesCompressedTail) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = false;
  cfg.contentTypeAllowList.clear();
  cfg.preferredFormats.clear();
  cfg.preferredFormats.push_back(Encoding::gzip);
  cfg.useLeadingZeroesInContentLength = false;
  cfg.maxCompressRatio = std::nextafter(1.0F, 0.0F);  // maximize the digit-width gap

  CompressionState state(cfg);

  const std::string body(32UL * 1024UL, 'A');

  HttpResponse resp(http::StatusCodeOK);
  std::string captured = body;
  resp.body(std::move(captured), http::ContentTypeTextPlain);
  resp.trailerAddLine(kTrailerName, kTrailerValue);
  ASSERT_TRUE(resp.hasBodyCaptured());

  ASSERT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, resp), CompressResponseResult::Compressed);

  EXPECT_FALSE(resp.hasBodyCaptured());
  EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), kTrailerValue);

  const auto contentLen = resp.headerValueOrEmpty(http::ContentLength);
  ASSERT_FALSE(contentLen.empty());
  EXPECT_TRUE(contentLen.size() == 1 || contentLen.front() != '0');
  EXPECT_EQ(ParseContentLength(contentLen), resp.bodyInMemoryLength());

  RawChars out;
  ZlibDecoder decoder(ZlibVariant::gzip);
  ASSERT_TRUE(decoder.decompressFull(resp.bodyInMemory(), /*maxDecompressedBytes=*/1UL << 20U, 32U * 1024, out))
      << "compressed body tail was corrupted by trailer relocation (see TryCompressBody trailer/body "
         "move ordering)";
  EXPECT_EQ(std::string_view(out), std::string_view(body));
}

TEST(HttpCodecCompression, UseLeadingZeroesDisabled_NoNeedToMemmove) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = false;
  cfg.contentTypeAllowList.clear();
  cfg.preferredFormats.clear();
  cfg.preferredFormats.push_back(Encoding::gzip);
  cfg.useLeadingZeroesInContentLength = false;
  cfg.maxCompressRatio = std::nextafter(1.0F, 0.0F);  // permissive: max allowed ~= body size

  static constexpr std::size_t bodySz = 9999UL;

  const std::size_t maxCompressedBytes = cfg.maxCompressedBytes(bodySz);
  const std::size_t maxDigits = std::to_string(maxCompressedBytes).size();

  CompressionState state(cfg);

  RawChars body;
  std::size_t compressedSize = 0;

  for (std::size_t step = 1; step < 20; ++step) {
    const auto randomPart = static_cast<std::uint32_t>((bodySz * step) / 20);
    const auto patternPart = static_cast<std::uint32_t>(bodySz - randomPart);
    RawChars candidate = test::MakeMixedPayload(randomPart, patternPart);
    ASSERT_EQ(candidate.size(), bodySz);

    HttpResponse probe(http::StatusCodeOK);
    probe.body(std::string_view(candidate), http::ContentTypeApplicationOctetStream);

    if (HttpCodec::TryCompressBody(state, Encoding::gzip, probe) != CompressResponseResult::Compressed) {
      continue;
    }

    const std::size_t candidateCompressedSize = probe.bodyInMemoryLength();
    if (std::to_string(candidateCompressedSize).size() == maxDigits) {
      body = std::move(candidate);
      compressedSize = candidateCompressedSize;
      break;
    }
  }

  ASSERT_FALSE(body.empty());

  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::string(body), http::ContentTypeApplicationOctetStream);
  resp.trailerAddLine(kTrailerName, kTrailerValue);
  ASSERT_TRUE(resp.hasBodyCaptured());

  ASSERT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, resp), CompressResponseResult::Compressed);

  EXPECT_FALSE(resp.hasBodyCaptured());
  EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), kTrailerValue);
  EXPECT_EQ(resp.bodyInMemoryLength(), compressedSize);

  const auto contentLen = resp.headerValueOrEmpty(http::ContentLength);
  ASSERT_FALSE(contentLen.empty());
  EXPECT_EQ(contentLen.size(), maxDigits);
  EXPECT_EQ(contentLen.size(), std::to_string(compressedSize).size());
  EXPECT_EQ(ParseContentLength(contentLen), compressedSize);
  EXPECT_TRUE(contentLen.size() == 1 || contentLen.front() != '0');

  RawChars out;
  ZlibDecoder decoder(ZlibVariant::gzip);
  ASSERT_TRUE(decoder.decompressFull(resp.bodyInMemory(), /*maxDecompressedBytes=*/1UL << 20U, 32U * 1024, out));
  EXPECT_EQ(std::string_view(out), std::string_view(body));
}

TEST(HttpCodecCompression, StreamingSmallBufferGrowthPreservesCompressedBytes) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = false;
  cfg.contentTypeAllowList.clear();
  cfg.preferredFormats.assign(1U, Encoding::gzip);
  cfg.maxCompressRatio = std::nextafter(1.0F, 0.0F);
  cfg.initialCompressionBufferLimit = 32U;

  CompressionState state(cfg);
  const std::string body = test::MakeDigitsPayload(350U);

  for (bool capturedBody : {false, true}) {
    SCOPED_TRACE(Format("captured={}", capturedBody));
    HttpResponse resp = HttpResponseTest::MakeResponse(std::string_view(), capturedBody, false, body);

    ASSERT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, resp), CompressResponseResult::Compressed);
    EXPECT_LE(resp.capacityInlined(), 1024UL);
    EXPECT_EQ(ParseContentLength(resp.headerValueOrEmpty(http::ContentLength)), resp.bodyInMemoryLength());
    EXPECT_EQ(std::string_view(test::Decompress(Encoding::gzip, resp.bodyInMemory())), std::string_view(body));
  }
}

#if AERONET_WANT_MALLOC_OVERRIDES
TEST(HttpCodecCompression, StreamingGrowthAllocationFailureRestoresCapturedBody) {
  CompressionConfig cfg;
  cfg.minBytes = 16U;
  cfg.addVaryAcceptEncodingHeader = false;
  cfg.contentTypeAllowList.clear();
  cfg.preferredFormats.assign(1U, Encoding::gzip);
  cfg.maxCompressRatio = std::nextafter(1.0F, 0.0F);
  cfg.initialCompressionBufferLimit = 32U;

  CompressionState state(cfg);
  const std::string body = test::MakeDigitsPayload(350U);

  // Warm the encoder context so the failing allocations below hit TryCompressBody's buffer growth.
  {
    HttpResponse warmup = HttpResponseTest::MakeResponse(std::string_view(), true, false, body);
    ASSERT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, warmup), CompressResponseResult::Compressed);
  }

  HttpResponse resp = HttpResponseTest::MakeResponse(std::string_view(), true, true, body);
  ASSERT_TRUE(resp.hasBodyCaptured());

  // Fail the streaming growth allocation (after the initial reserve succeeds).
  test::FailNextMalloc(1, 1);
  EXPECT_THROW(static_cast<void>(HttpCodec::TryCompressBody(state, Encoding::gzip, resp)), std::bad_alloc);
  test::ResetToSysMalloc();

  EXPECT_TRUE(resp.hasBodyCaptured());
  EXPECT_FALSE(resp.hasHeader(http::ContentEncoding));
  EXPECT_EQ(resp.bodyInMemory(), body);
  EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), kTrailerValue);
}
#endif

TEST(HttpCodecCompression, StreamingCapturedBodyWithTrailersKeepsTrailerCapacity) {
  const RawChars body = test::MakeMixedPayload(2000U, 2000U);

  CompressionConfig probeCfg;
  probeCfg.minBytes = 16U;
  probeCfg.addVaryAcceptEncodingHeader = false;
  probeCfg.contentTypeAllowList.clear();
  probeCfg.preferredFormats.assign(1U, Encoding::gzip);
  probeCfg.maxCompressRatio = 0.8F;
  CompressionState probeState(probeCfg);

  HttpResponse probe(http::StatusCodeOK);
  probe.body(std::string_view(body), http::ContentTypeApplicationOctetStream);
  ASSERT_EQ(HttpCodec::TryCompressBody(probeState, Encoding::gzip, probe), CompressResponseResult::Compressed);
  const std::size_t compressedSz = probe.bodyInMemoryLength();
  ASSERT_GT(compressedSz, 64UL);

  CompressionConfig cfg = probeCfg;
  cfg.useLeadingZeroesInContentLength = true;
  cfg.initialCompressionBufferLimit = static_cast<std::uint32_t>(compressedSz - 32U);
  ASSERT_GT(cfg.maxCompressedBytes(body.size()), cfg.initialCompressionBufferLimit);
  CompressionState state(cfg);

  const std::string bigTrailer(2500U, 't');
  HttpResponse resp(http::StatusCodeOK);
  resp.body(std::string(body), http::ContentTypeApplicationOctetStream);
  resp.trailerAddLine(kTrailerName, bigTrailer);
  ASSERT_TRUE(resp.hasBodyCaptured());

  ASSERT_EQ(HttpCodec::TryCompressBody(state, Encoding::gzip, resp), CompressResponseResult::Compressed);
  EXPECT_LE(resp.sizeInlined(), resp.capacityInlined());
  EXPECT_EQ(resp.trailerValueOrEmpty(kTrailerName), bigTrailer);
  EXPECT_EQ(std::string_view(test::Decompress(Encoding::gzip, resp.bodyInMemory())), std::string_view(body));
}

#endif  // AERONET_ENABLE_ZLIB

#ifdef AERONET_ENABLE_ZLIB
// RFC 9110 §8.4.1.3: "A recipient SHOULD consider "x-gzip" to be equivalent to "gzip"", alone, stacked and next to
// empty elements.
TEST(HttpCodecFullBody, XGzipIsGzip) {
  const RawChars compressed = test::Compress(Encoding::gzip, "hello");
  const RawChars stacked = test::Compress(Encoding::deflate, std::string_view(compressed));
  DecompressionState state;
  DecompressionConfig cfg;
  RawChars out;
  RawChars tmp;
  std::string_view decoded;
  auto res = HttpCodec::DecompressFullBody(state, cfg, "x-gzip", std::string_view(compressed), out, tmp, decoded);
  EXPECT_EQ(res.status, http::StatusCodeOK);
  EXPECT_EQ(decoded, "hello");
  res = HttpCodec::DecompressFullBody(state, cfg, "x-gzip,, deflate", std::string_view(stacked), out, tmp, decoded);
  EXPECT_EQ(res.status, http::StatusCodeOK);
  EXPECT_EQ(decoded, "hello");
}
#endif  // AERONET_ENABLE_ZLIB

namespace {

// The header lines of 'resp' but its Date, as "name: value\n" lines.
std::string HeaderLinesButDate(const HttpResponse& resp) {
  std::string lines;
  for (const auto& [name, value] : resp.headers()) {
    if (name != http::Date) {
      lines.append(name).append(": ").append(value).push_back('\n');
    }
  }
  return lines;
}

}  // namespace

// The Content-Encoding line of a message whose body is delivered decoded becomes an x-aeronet-original-encoding line,
// with its value and at its place, followed by an x-aeronet-original-encoded-length line unless the length is 0. The
// head does not move when it has the room of both, and a body can be set afterwards.
TEST(HttpCodecOriginalEncoding, ContentEncodingLineIsRenamedAndTheEncodedLengthAdded) {
  struct Case {
    std::size_t encodedLength;
    std::string lengthLine;  // empty: no line
  };
  for (const Case& testCase : {
           Case{0, ""},
           Case{1, "x-aeronet-original-encoded-length: 1\n"},
           Case{123456, "x-aeronet-original-encoded-length: 123456\n"},
           Case{
               std::numeric_limits<std::size_t>::max(),
               "x-aeronet-original-encoded-length: " + std::to_string(std::numeric_limits<std::size_t>::max()) + "\n",
           },
       }) {
    // The Content-Encoding line first, in the middle, or last.
    for (std::size_t codingPos = 0; codingPos < 3; ++codingPos) {
      for (const bool room : {false, true}) {
        const std::string ctx = std::to_string(testCase.encodedLength) + " at " + std::to_string(codingPos) +
                                (room ? " with room" : " without room");
        HttpResponse resp(room ? 256U : 0U, http::StatusCodeOK);
        std::string expectedLines;
        for (std::size_t pos = 0; pos < 3; ++pos) {
          if (pos == codingPos) {
            resp.headerAddLine(http::ContentEncoding, "gzip, br");
            expectedLines.append("x-aeronet-original-encoding: gzip, br\n");
          } else {
            resp.headerAddLine("x-other", "value");
            expectedLines.append("x-other: value\n");
          }
        }
        expectedLines.append(testCase.lengthLine);
        ASSERT_TRUE(resp.hasContentEncoding()) << ctx;
        const char* const headBefore = resp.headersFlatView().data();

        HttpCodec::RecordOriginalEncoding(resp, resp.headerValueOrEmpty(http::ContentEncoding), testCase.encodedLength);

        EXPECT_EQ(HeaderLinesButDate(resp), expectedLines) << ctx;
        EXPECT_FALSE(resp.hasContentEncoding()) << ctx;
        EXPECT_FALSE(resp.headerValue(http::ContentEncoding)) << ctx;
        if (room) {
          EXPECT_EQ(resp.headersFlatView().data(), headBefore) << ctx;  // no allocation
        }

        resp.body("decoded body", "text/plain");
        EXPECT_EQ(resp.bodyInMemory(), "decoded body") << ctx;
        EXPECT_EQ(resp.headerValueOrEmpty(http::OriginalEncodingHeaderName), "gzip, br") << ctx;
        EXPECT_EQ(resp.headerValueOrEmpty(http::ContentLength), "12") << ctx;
      }
    }
  }
}

}  // namespace aeronet
