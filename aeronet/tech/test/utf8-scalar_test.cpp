#include "aeronet/utf8-scalar.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace aeronet {

TEST(Utf8Scalar, EmptyAndAscii) {
  EXPECT_TRUE(IsValidUtf8Scalar(std::string_view{}));
  EXPECT_TRUE(IsValidUtf8Scalar(""));

  for (const std::size_t len : {
           std::size_t{1},
           std::size_t{7},
           std::size_t{8},
           std::size_t{9},
           std::size_t{15},
           std::size_t{16},
           std::size_t{17},
           std::size_t{64},
       }) {
    std::string ascii(len, 'a');
    ascii.front() = '\0';
    ascii.back() = '\x7F';
    EXPECT_TRUE(IsValidUtf8Scalar(ascii)) << "len=" << len;
  }
}

TEST(Utf8Scalar, ValidMultibyteAndBoundaries) {
  // Boundary code points for 2-, 3-, and 4-byte UTF-8 sequences.
  static constexpr std::string_view kValidSamples[]{
      "\xC2\x80",          // U+0080 (min 2-byte)
      "\xDF\xBF",          // U+07FF (max 2-byte)
      "\xE0\xA0\x80",      // U+0800 (min 3-byte)
      "\xED\x9F\xBF",      // U+D7FF (before surrogates)
      "\xEE\x80\x80",      // U+E000 (after surrogates)
      "\xEF\xBF\xBF",      // U+FFFF (max 3-byte)
      "\xF0\x90\x80\x80",  // U+10000 (min 4-byte)
      "\xF4\x8F\xBF\xBF",  // U+10FFFF (max Unicode scalar value)
      "caf\xC3\xA9",      "1234567890caf\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80ghijklmnop",
  };
  for (const std::string_view sample : kValidSamples) {
    EXPECT_TRUE(IsValidUtf8Scalar(sample));
  }

  // Mix multibyte characters at every byte offset within an 8-byte ASCII stride.
  for (std::size_t prefixLen = 0; prefixLen <= 16; ++prefixLen) {
    const std::string mixed = std::string(prefixLen, 'x') + "\xC3\xA9" + std::string(16, 'y');
    EXPECT_TRUE(IsValidUtf8Scalar(mixed)) << "prefixLen=" << prefixLen;
  }
}

TEST(Utf8Scalar, InvalidSequences) {
  static constexpr std::string_view kInvalidSamples[]{
      // Lone continuation and invalid lead bytes
      "\x80",
      "\xBF",
      "\xF8\x88\x80\x80\x80",
      "\xFF",
      // Overlong encodings
      "\xC0\xAF",
      "\xC1\xBF",
      "\xE0\x9F\xBF",
      "\xF0\x8F\xBF\xBF",
      // UTF-16 surrogates (U+D800..U+DFFF)
      "\xED\xA0\x80",
      "\xED\xBF\xBF",
      // Above U+10FFFF
      "\xF4\x90\x80\x80",
      "\xF5\x80\x80\x80",
      "\xF7\xBF\xBF\xBF",
      // Truncated sequences
      "\xC2",
      "\xE2\x82",
      "\xF0\x9F\x98",
      // Bad continuation bytes
      "\xC2\x7F",
      "\xC2\xC0",
      "\xE2\x82\x20",
      "\xF0\x9F\x98\xFF",
      // Invalid byte after an 8-byte ASCII chunk
      "12345678\xFF",
      "1234567890123456\xC3",
  };
  for (const std::string_view sample : kInvalidSamples) {
    EXPECT_FALSE(IsValidUtf8Scalar(sample));
  }
}

}  // namespace aeronet
