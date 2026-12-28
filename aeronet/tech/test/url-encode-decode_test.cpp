#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

#include "aeronet/raw-chars.hpp"
#include "aeronet/url-char-class.hpp"
#include "aeronet/url-decode.hpp"
#include "aeronet/url-encode.hpp"

namespace aeronet {
namespace {

template <class Pred>
std::string EncodeString(std::string_view input, Pred pred) {
  const std::size_t size = URLEncodedSize(input, pred);
  std::string out(size, '\0');
  char* end = URLEncode(input, pred, out.data());
  EXPECT_EQ(end, out.data() + static_cast<std::ptrdiff_t>(size));
  return out;
}

}  // namespace

TEST(UrlEncodeDecode, EncodeBasic) {
  std::string input = "ABC xyz";  // space must be encoded
  auto encoded = EncodeString(input, url::IsUnreserved);
  EXPECT_EQ(encoded, "ABC%20xyz");
}

TEST(UrlEncodeDecode, EncodeReserved) {
  std::string input = "!*'();:@&=+$,/?#[]";  // From RFC 3986 reserved set + others to ensure encoding
  auto encoded = EncodeString(input, url::IsUnreserved);
  // All should be percent encoded
  // We'll just verify no raw reserved characters remain except percent
  for (char ch : input) {
    if (ch != '%') {
      EXPECT_EQ(encoded.find(ch), std::string::npos) << "Character should have been encoded: " << ch;
    }
  }
}

TEST(UrlEncodeDecode, RoundTripSimple) {
  std::string original = "Hello-World_~";  // all unreserved
  auto encoded = EncodeString(original, url::IsUnreserved);
  EXPECT_EQ(encoded, original);  // no change
  RawChars copy(encoded);
  char* last = url::DecodeInPlace(copy.begin(), copy.end());
  EXPECT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(copy), original);
}

TEST(UrlEncodeDecode, RoundTripWithSpaces) {
  std::string original = "Hello World";  // space encoded as %20
  auto encoded = EncodeString(original, url::IsUnreserved);
  EXPECT_EQ(encoded, "Hello%20World");
  RawChars copy(encoded);
  char* last = url::DecodeInPlace(copy.begin(), copy.end());
  EXPECT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(copy.data(), last), original);
}

TEST(UrlEncodeDecode, PlusAsSpaceDecode) {
  std::string form = "Hello+World";
  RawChars formChars(form);
  char* last = url::DecodeInPlace(formChars.begin(), formChars.end(), ' ');
  EXPECT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(formChars.data(), last), "Hello World");
}

TEST(UrlEncodeDecode, PercentLowerCaseHex) {
  // Lowercase hex should still decode
  RawChars lower("abc%2edef%7e");
  char* last = url::DecodeInPlace(lower.begin(), lower.end());
  EXPECT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(lower.data(), last), "abc.def~");
}

TEST(UrlEncodeDecode, InPlaceEncodedSlash) {
  // strict mode rejects an encoded slash, in any case and wherever it is
  for (std::string_view input : {"%2F", "%2f", "a%2Fb", "a/b%2F", "%2F%2F", "%41%2f%41"}) {
    RawChars inputStr(input);
    EXPECT_EQ(url::DecodeInPlace(inputStr.begin(), inputStr.end()), nullptr) << input;
  }
  // a real slash is kept, and the lenient mode decodes it
  RawChars strictOk("a/b%2Ec");
  char* last = url::DecodeInPlace(strictOk.begin(), strictOk.end());
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(strictOk.data(), last), "a/b.c");

  RawChars lenient("a%2Fb");
  last = url::DecodeInPlace(lenient.begin(), lenient.end(), '+', /*strictInvalid*/ false);
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(lenient.data(), last), "a/b");
}

TEST(UrlEncodeDecode, InvalidPercentTooShort) {
  std::string bad = "abc%";  // truncated
  RawChars badChars(bad);
  char* last = url::DecodeInPlace(badChars.begin(), badChars.end());
  EXPECT_EQ(last, nullptr);
}

TEST(UrlEncodeDecode, InvalidPercentOneDigit) {
  std::string bad = "abc%2";  // only one hex digit
  RawChars badChars(bad);
  char* last = url::DecodeInPlace(badChars.begin(), badChars.end());
  EXPECT_EQ(last, nullptr);
}

TEST(UrlEncodeDecode, InvalidPercentNonHex) {
  std::string bad = "abc%2X";  // X not hex
  RawChars badChars(bad);
  char* last = url::DecodeInPlace(badChars.begin(), badChars.end());
  EXPECT_EQ(last, nullptr);
}

TEST(UrlEncodeDecode, UTF8RoundTrip) {
  // UTF-8 snowman + text
  std::string original = "\xE2\x98\x83 snow";  // ☃ snow
  auto encoded = EncodeString(original, url::IsUnreserved);
  RawChars copy2(encoded);
  char* last = url::DecodeInPlace(copy2.begin(), copy2.end());
  EXPECT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(copy2.data(), last), original);
}

TEST(UrlEncodeDecode, MixedPlusAndPercent) {
  std::string input = "%2B+";  // %2B is '+'; plus should become space only if plusAsSpace
  RawChars decodedNoPlusSpaceChars(input);
  char* lastA = url::DecodeInPlace(decodedNoPlusSpaceChars.begin(), decodedNoPlusSpaceChars.end());
  EXPECT_NE(lastA, nullptr);
  EXPECT_EQ(std::string_view(decodedNoPlusSpaceChars.data(), lastA), "++");
  RawChars decodedPlusSpaceChars(input);
  char* lastB = url::DecodeInPlace(decodedPlusSpaceChars.begin(), decodedPlusSpaceChars.end(), ' ');
  EXPECT_NE(lastB, nullptr);
  EXPECT_EQ(std::string_view(decodedPlusSpaceChars.data(), lastB), "+ ");
}

TEST(UrlEncodeDecode, InPlaceDecodeBasic) {
  RawChars inputStr("Hello%20World");
  char* last = url::DecodeInPlace(inputStr.begin(), inputStr.end());
  EXPECT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(inputStr.data(), last), "Hello World");
}

TEST(UrlEncodeDecode, InPlacePlusAsSpace) {
  RawChars inputStr("A+Plus+Sign");
  char* last = url::DecodeInPlace(inputStr.begin(), inputStr.end(), ' ');
  EXPECT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(inputStr.data(), last), "A Plus Sign");
}

TEST(UrlEncodeDecode, InPlaceInvalid) {
  RawChars inputStr("Bad%G1");  // G invalid hex
  char* last = url::DecodeInPlace(inputStr.begin(), inputStr.end());
  EXPECT_EQ(last, nullptr);
}

// Outside of query params, the separator bytes are decoded (NUL only in lenient mode, see InPlaceEncodedNul).
TEST(UrlEncodeDecode, InPlaceDecodesSeparatorBytesOutsideOfQueryParams) {
  RawChars inputStr("a%00b%1Fc");
  char* last = url::DecodeInPlace(inputStr.begin(), inputStr.end(), '+', /*strictInvalid*/ false);
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(inputStr.data(), last), std::string_view("a\0b\x1F"
                                                                      "c",
                                                                      5));
}

// The query parameter separators produced by DecodeQueryParamsInPlace cannot come from percent-decoding.
TEST(UrlEncodeDecode, QueryParamsDoNotDecodeSeparatorBytes) {
  RawChars inputStr("a=1%00b%1F2&c%1f=%2B%00");
  char* last = url::DecodeQueryParamsInPlace(inputStr.begin(), inputStr.end());
  std::string expected("a");
  expected.push_back(url::kNewKeyValueSep);
  expected.append("1%00b%1F2");
  expected.push_back(url::kNewPairSep);
  expected.append("c%1f");
  expected.push_back(url::kNewKeyValueSep);
  expected.append("+%00");
  EXPECT_EQ(std::string_view(inputStr.data(), last), expected);
}

// Decodes 'input' as query parameters, with '=' and '&' as delimiters of the decoded keys and values.
TEST(UrlEncodeDecode, QueryParamsInPlace) {
  struct Case {
    std::string_view input;
    std::string_view expected;
  };
  static constexpr Case kCases[]{
      {"", ""},
      {"a", "a"},
      {"a=", "a="},
      {"=a", "=a"},
      {"=", "="},
      {"&", "&"},
      {"a=1&", "a=1&"},
      {"&&a=1&&b", "&&a=1&&b"},
      {"a=1&b=2", "a=1&b=2"},
      // '+' is a space in the values only
      {"a+b=c+d&e+f", "a+b=c d&e+f"},
      // both the key and the value shrink, and shift the next pairs
      {"%61%62=%63+%64&%65=%66&g", "ab=c d&e=f&g"},
      // a truncated sequence does not extend over a delimiter
      {"a%=1&b%4=2&c=%&d=%4&e%", "a%=1&b%4=2&c=%&d=%4&e%"},
      {"%zz=%4g&%41=%zz", "%zz=%4g&A=%zz"},
  };
  for (const auto& [input, expected] : kCases) {
    RawChars inputStr(input);
    const char* last = url::DecodeQueryParamsInPlace(inputStr.begin(), inputStr.end());
    std::string decoded(std::string_view(inputStr.data(), last));
    std::ranges::replace(decoded, url::kNewKeyValueSep, '=');
    std::ranges::replace(decoded, url::kNewPairSep, '&');
    EXPECT_EQ(decoded, expected) << input;
  }
}

// Only the first '=' of a pair is a delimiter, and a decoded '=' or '&' is not one.
TEST(UrlEncodeDecode, QueryParamsDelimitersInValues) {
  RawChars inputStr("a=b=c&d%3De=%26");
  const char* last = url::DecodeQueryParamsInPlace(inputStr.begin(), inputStr.end());
  std::string expected("a");
  expected.push_back(url::kNewKeyValueSep);
  expected.append("b=c");
  expected.push_back(url::kNewPairSep);
  expected.append("d=e");
  expected.push_back(url::kNewKeyValueSep);
  expected.push_back('&');
  EXPECT_EQ(std::string_view(inputStr.data(), last), expected);
}

TEST(UrlEncodeDecode, QueryParamsManyEscapedPairs) {
  std::string input;
  std::string expected;
  for (int pairPos = 0; pairPos < 2000; ++pairPos) {
    const std::string number = std::to_string(pairPos);
    input.append("k%5B").append(number).append("%5D=v+").append(number).append("%21&");
    expected.append("k[").append(number).append("]");
    expected.push_back(url::kNewKeyValueSep);
    expected.append("v ").append(number).append("!");
    expected.push_back(url::kNewPairSep);
  }
  RawChars inputStr(input);
  const char* last = url::DecodeQueryParamsInPlace(inputStr.begin(), inputStr.end());
  EXPECT_EQ(std::string_view(inputStr.data(), last), expected);
}

TEST(UrlEncodeDecode, InPlaceEncodedNul) {
  // strict mode rejects an encoded NUL, wherever it is
  for (std::string_view input : {"%00", "a%00", "%00b", "a%00b", "%41%00%41"}) {
    RawChars inputStr(input);
    EXPECT_EQ(url::DecodeInPlace(inputStr.begin(), inputStr.end()), nullptr) << input;
  }
  // other control characters are decoded
  RawChars ctrl("a%01%0A%1Fb");
  char* last = url::DecodeInPlace(ctrl.begin(), ctrl.end());
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(ctrl.data(), last),
            "a\x01\n\x1F"
            "b");
}

TEST(UrlEncodeDecode, InPlaceUTF8) {
  RawChars original("\xE2\x98\x83");  // snowman
  // Encode it using existing encoder predicate (will encode all non-unreserved)
  auto encoded = EncodeString(std::string_view(original.data(), original.size()), url::IsUnreserved);
  RawChars copy(encoded);
  char* last = url::DecodeInPlace(copy.begin(), copy.end());
  EXPECT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(copy.data(), last), std::string_view(original));
}

TEST(UrlEncodeDecode, EncodeUppercaseHexAndNonAscii) {
  // Ensure non-ASCII bytes and low-value bytes are percent-encoded using
  // uppercase hex digits and that unreserved characters remain unchanged.
  std::string input;
  input.push_back(static_cast<char>(0xFF));  // should encode as %FF
  input.push_back(static_cast<char>(0x01));  // should encode as %01
  input.push_back('A');                      // unreserved

  auto encoded = EncodeString(input, url::IsUnreserved);
  EXPECT_NE(encoded.find("%FF"), std::string::npos);
  EXPECT_NE(encoded.find("%01"), std::string::npos);
  EXPECT_EQ(encoded.back(), 'A');
}

TEST(UrlEncodeDecode, URLEncodedSizeMatchesOutput) {
  // Build a mixed input and verify URLEncodedSize equals the produced length
  // from URLEncode for a variety of bytes.
  std::string sample;
  // include a few representative bytes: alnum, space, reserved, non-ascii
  sample.push_back('x');
  sample.push_back(' ');
  sample.push_back('/');
  sample.push_back(static_cast<char>(0x80));
  sample.push_back('~');

  const std::size_t expectedSize = URLEncodedSize(sample, url::IsUnreserved);
  auto out = EncodeString(sample, url::IsUnreserved);
  EXPECT_EQ(out.size(), expectedSize);
}

TEST(UrlEncodeDecode, InPlaceLenientKeepsInvalidSequencesVerbatim) {
  // truncated and non-hex sequences are left untouched in lenient mode
  for (std::string_view input : {"abc%", "abc%2", "abc%2X", "Bad%G1", "%ZZ", "%g0", "100%"}) {
    RawChars inputStr(input);
    char* last = url::DecodeInPlace(inputStr.begin(), inputStr.end(), '+', /*strictInvalid*/ false);
    ASSERT_NE(last, nullptr) << input;
    EXPECT_EQ(std::string_view(inputStr.data(), last), input);
  }
  // valid sequences around invalid ones are still decoded, '+' still translated
  RawChars mixed("a%41%G1+%");
  char* last = url::DecodeInPlace(mixed.begin(), mixed.end(), ' ', /*strictInvalid*/ false);
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(mixed.data(), last), "aA%G1 %");
}

TEST(UrlEncodeDecode, QueryParamsDecodeTheCharsBehindAnInvalidPercent) {
  struct Case {
    std::string_view encoded;
    std::string_view decoded;
  };
  static constexpr Case kCases[]{
      {"%%41", "%A"},
      {"a=%%25", "a\x1F%%"},
      {"a=%4%41", "a\x1F%4A"},
      {"a=%+b", "a\x1F% b"},
      {"%=1%",
       "%\x1F"
       "1%"},
  };
  for (const auto& [encoded, decoded] : kCases) {
    RawChars inputStr(encoded);
    const char* last = url::DecodeQueryParamsInPlace(inputStr.begin(), inputStr.end());
    EXPECT_EQ(std::string_view(inputStr.begin(), last), decoded) << encoded;
  }
}

TEST(UrlEncodeDecode, InPlaceLenientDecodesFF) {
  RawChars inputStr("a%FFb");
  char* last = url::DecodeInPlace(inputStr.begin(), inputStr.end(), '+', /*strictInvalid*/ false);
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(std::string_view(inputStr.data(), last),
            "a\xFF"
            "b");
}

}  // namespace aeronet
