#include "aeronet/log-escape.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace aeronet {

namespace {

std::string Escape(std::string_view str) {
  std::string out(LogEscapedSize(str), '?');
  const char* end = WriteLogEscaped(str, out.size(), out.data());
  EXPECT_EQ(end, out.data() + out.size());
  return out;
}

}  // namespace

TEST(LogEscapeTest, TextWithoutSpecialCharIsWrittenAsIs) {
  for (std::string_view str : {"", "/", "/ab", "/abc", "/api/v1/items?id=42", "/caf\xC3\xA9/\x80\x9F\xFF", " !#[]~"}) {
    EXPECT_EQ(Escape(str), str);
  }
}

TEST(LogEscapeTest, EscapesAsInAJsonString) {
  EXPECT_EQ(Escape("/a\r\n[forged] line\tend"), R"(/a\r\n[forged] line\tend)");
  EXPECT_EQ(Escape(R"(a"b\c)"), R"(a\"b\\c)");
  // Not mistaken for a line break escaped here.
  EXPECT_EQ(Escape(R"(a\nb)"), R"(a\\nb)");
  EXPECT_EQ(Escape(std::string_view("\0\x01\x1B[2J\x1F\x7F", 8)), R"(\u0000\u0001\u001b[2J\u001f\u007f)");
}

// The text is checked 8 bytes at a time: each byte value, at each position, in texts around that size.
TEST(LogEscapeTest, EveryByteAtEveryPosition) {
  static constexpr std::string_view kSpecialChars = "\"\\\x7F";
  for (std::size_t size : {1U, 3U, 4U, 7U, 8U, 9U, 17U}) {
    for (std::size_t pos = 0; pos < size; ++pos) {
      for (int byte = 0; byte < 256; ++byte) {
        const char ch = static_cast<char>(byte);
        std::string str(size, 'x');
        str[pos] = ch;
        const std::string escaped = Escape(str);
        const bool special = byte < 0x20 || kSpecialChars.contains(ch);
        ASSERT_EQ(escaped != str, special) << byte << " at " << pos << " of " << size;
        ASSERT_TRUE(escaped.starts_with(str.substr(0, pos))) << escaped;
        ASSERT_TRUE(escaped.ends_with(str.substr(pos + 1))) << escaped;
      }
    }
  }
}

}  // namespace aeronet
