#include "aeronet/websocket-upgrade.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace aeronet {

namespace {
// Valid WebSocket key (24 base64 chars representing 16 bytes)
constexpr std::string_view kValidWebSocketKey = "dGhlIHNhbXBsZSBub25jZQ==";

// Expected Sec-WebSocket-Accept for the above key (computed per RFC 6455)
constexpr std::string_view kExpectedWebSocketAccept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";
}  // namespace

TEST(UpgradeHandlerTest, IsValidWebSocketKey_ValidKey) {
  // Valid key: exactly 24 base64 characters
  EXPECT_TRUE(IsValidWebSocketKey(kValidWebSocketKey));
}

TEST(UpgradeHandlerTest, IsValidWebSocketKey_TooShort) { EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZSBub25jZQ=")); }

TEST(UpgradeHandlerTest, IsValidWebSocketKey_TooLong) {
  EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZSBub25jZQ==="));
}

TEST(UpgradeHandlerTest, IsValidWebSocketKey_InvalidCharacters) {
  EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZSBub25j@Q=="));
}

TEST(UpgradeHandlerTest, IsValidWebSocketKey_Empty) { EXPECT_FALSE(IsValidWebSocketKey("")); }

TEST(UpgradeHandlerTest, IsValidWebSocketKey_NootEndingWithDoubleEquals) {
  EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZSBub25jZQAA"));
}

TEST(UpgradeHandlerTest, IsValidWebSocketKey_ExactlyWrongPadding) {
  // Key with wrong padding position
  EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZSBub25jZQA="));  // Single = at wrong position
  EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZSBub25jZQ=A"));  // Single = at wrong position
}

// Keys of the right length that do not decode to 16 bytes (RFC 6455 §4.2.1): padding only, or padding before the end.
TEST(UpgradeHandlerTest, IsValidWebSocketKey_PaddingElsewhereThanAtTheEnd) {
  EXPECT_FALSE(IsValidWebSocketKey("========================"));
  EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZSBub25jZ==="));
  EXPECT_FALSE(IsValidWebSocketKey("dGhl=HNhbXBsZSBub25jZQ=="));
}

TEST(UpgradeHandlerTest, IsValidWebSocketKey_NonBase64InMiddle) {
  EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZS!ub25jZQ=="));  // ! is not base64
}

TEST(UpgradeHandlerTest, IsValidWebSocketKey_SpacesInKey) {
  EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZS ub25jZQ=="));  // Space not allowed
}

TEST(UpgradeHandlerTest, IsValidWebSocketKey_EveryByteAtEveryPosition) {
  // 22 symbols of the base64 alphabet, then "==". Bytes 0x7F-0xFF used to be read past the end of the lookup table, and
  // '=' was accepted before the padding.
  const auto isBase64Symbol = [](unsigned char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '+' || ch == '/';
  };
  for (unsigned byteValue = 0; byteValue <= 0xFFU; ++byteValue) {
    const auto ch = static_cast<unsigned char>(byteValue);
    for (std::size_t pos = 0; pos < kValidWebSocketKey.size(); ++pos) {
      std::string key(kValidWebSocketKey);
      key[pos] = static_cast<char>(ch);
      const bool expected = pos < 22 ? isBase64Symbol(ch) : ch == '=';
      EXPECT_EQ(IsValidWebSocketKey(key), expected) << "byte " << byteValue << " at position " << pos;
    }
  }
}

TEST(UpgradeHandlerTest, IsValidWebSocketKey_PaddingBeforeTheEnd) {
  EXPECT_FALSE(IsValidWebSocketKey("dG=lIHNhbXBsZSBub25jZQ=="));
  EXPECT_FALSE(IsValidWebSocketKey("dGhlIHNhbXBsZSBub25jZ==="));
  EXPECT_FALSE(IsValidWebSocketKey("========================"));
}

// Test for ComputeWebSocketAccept
TEST(UpgradeHandlerTest, ComputeWebSocketAccept_RFC6455TestVector) {
  // RFC 6455 test vector
  const B64EncodedSha1 accept = ComputeWebSocketAccept(kValidWebSocketKey);

  EXPECT_EQ(accept.view(), kExpectedWebSocketAccept);
}
TEST(UpgradeHandlerTest, ComputeWebSocketAccept_EmptyKey) {
  const B64EncodedSha1 accept = ComputeWebSocketAccept("");
  // Should still work - concatenates empty string with GUID
  EXPECT_NE(accept.data()[0], '\0');
}

TEST(UpgradeHandlerTest, ComputeWebSocketAccept_LongKey) {
  std::string longKey(1000, 'X');
  const B64EncodedSha1 accept = ComputeWebSocketAccept(longKey);
  EXPECT_NE(accept.data()[0], '\0');
}

}  // namespace aeronet