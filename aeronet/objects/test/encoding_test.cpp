#include "aeronet/encoding.hpp"

#include <gtest/gtest.h>

#include <string_view>
#include <type_traits>

#include "aeronet/features.hpp"
#include "aeronet/http-constants.hpp"

namespace aeronet {

static_assert(kNbContentEncodings == 5);
static_assert(kNbSupportedEncodings ==
              1 + (zstdEnabled() ? 1 : 0) + (brotliEnabled() ? 1 : 0) + (zlibEnabled() ? 2 : 0));
static_assert(GetEncodingStr(Encoding::zstd) == http::zstd);
static_assert(GetEncodingStr(Encoding::br) == http::br);
static_assert(GetEncodingStr(Encoding::gzip) == http::gzip);
static_assert(GetEncodingStr(Encoding::deflate) == http::deflate);
static_assert(GetEncodingStr(Encoding::none) == http::identity);

TEST(EncodingTest, GetEncodingStrReturnsExpectedConstants) {
  EXPECT_EQ(GetEncodingStr(Encoding::zstd), http::zstd);
  EXPECT_EQ(GetEncodingStr(Encoding::br), http::br);
  EXPECT_EQ(GetEncodingStr(Encoding::gzip), http::gzip);
  EXPECT_EQ(GetEncodingStr(Encoding::deflate), http::deflate);
  EXPECT_EQ(GetEncodingStr(Encoding::none), http::identity);
}

TEST(EncodingTest, AllEnumValuesHaveMapping) {
  // Verify that iterating over the declared range yields valid mappings
  for (std::underlying_type_t<Encoding> i = 0; i < kNbContentEncodings; ++i) {
    const auto enc = static_cast<Encoding>(i);
    // The returned view must be non-empty
    EXPECT_FALSE(GetEncodingStr(enc).empty());
    EXPECT_NO_THROW(IsEncodingEnabled(enc));
  }
}

TEST(EncodingTest, IsEncodingEnabledReflectsBuildConfiguration) {
#ifdef AERONET_ENABLE_BROTLI
  EXPECT_TRUE(IsEncodingEnabled(Encoding::br));
#else
  EXPECT_FALSE(IsEncodingEnabled(Encoding::br));
#endif

#ifdef AERONET_ENABLE_ZLIB
  EXPECT_TRUE(IsEncodingEnabled(Encoding::gzip));
  EXPECT_TRUE(IsEncodingEnabled(Encoding::deflate));
#else
  EXPECT_FALSE(IsEncodingEnabled(Encoding::gzip));
  EXPECT_FALSE(IsEncodingEnabled(Encoding::deflate));
#endif

#ifdef AERONET_ENABLE_ZSTD
  EXPECT_TRUE(IsEncodingEnabled(Encoding::zstd));
#else
  EXPECT_FALSE(IsEncodingEnabled(Encoding::zstd));
#endif

  EXPECT_TRUE(IsEncodingEnabled(Encoding::none));
}

TEST(EncodingTest, ParseSupportedContentCodingRoundTripsEnabledEncodings) {
  for (std::underlying_type_t<Encoding> i = 0; i < kNbContentEncodings; ++i) {
    const auto enc = static_cast<Encoding>(i);
    EXPECT_NE(enc, kUnsupportedEncoding);
    EXPECT_EQ(ParseSupportedContentCoding(GetEncodingStr(enc)), IsEncodingEnabled(enc) ? enc : kUnsupportedEncoding)
        << GetEncodingStr(enc);
  }
}

TEST(EncodingTest, ParseSupportedContentCodingAliases) {
  // RFC 9110 §8.4.1.3: x-gzip is gzip. §5.6.1.2: an empty element is ignored.
  EXPECT_EQ(ParseSupportedContentCoding(http::xgzip), zlibEnabled() ? Encoding::gzip : kUnsupportedEncoding);
  EXPECT_EQ(ParseSupportedContentCoding(""), Encoding::none);
}

TEST(EncodingTest, ParseSupportedContentCodingRejectsUnknownCodings) {
  for (std::string_view coding : {"compress", "x-compress", "gzi", "gzipp", "brr", "b", "zstd ", "*", "GZIP"}) {
    EXPECT_EQ(ParseSupportedContentCoding(coding), kUnsupportedEncoding) << coding;
  }
}

}  // namespace aeronet
