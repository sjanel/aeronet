#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aeronet/ascii-lower-mask.hpp"
#include "aeronet/city-hash.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/http-request-view-test-access.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/log-escape.hpp"
#include "aeronet/lower-header-name.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/search-crlf.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/swar.hpp"
#include "aeronet/tolower-str.hpp"
#include "http1/http1-fuzz-dictionary.hpp"

// The functions reading text 8 to 32 bytes at a time (SIMD, or words of 8 bytes) against loops reading a byte at a
// time. The UTF-8 and masking ones of WebSocket have their own fuzz test (websocket/websocket-frame_fuzz.cpp).
namespace aeronet {
namespace {

// ---- The references: one byte at a time, sharing nothing with the library

char ReferenceLower(char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch; }

std::string ReferenceLower(std::string_view text) {
  std::string lowered;
  for (const char ch : text) {
    lowered.push_back(ReferenceLower(ch));
  }
  return lowered;
}

bool IsUpper(char ch) { return ch >= 'A' && ch <= 'Z'; }

char XorBits(char ch, uint8_t bits) { return static_cast<char>(static_cast<uint8_t>(ch) ^ uint32_t{bits}); }

bool IsControl(char ch) { return static_cast<unsigned char>(ch) < 0x20U || ch == '\x7F'; }

// RFC 9110 §5.6.2.
bool IsTokenChar(char ch) {
  return (ch >= 'a' && ch <= 'z') || IsUpper(ch) || (ch >= '0' && ch <= '9') ||
         std::string_view("!#$%&'*+-.^_`|~").contains(ch);
}

// RFC 9110 §5.5.
bool IsReceivedValueChar(char ch) { return ch == '\t' || !IsControl(ch); }

bool IsAscii(char ch) { return static_cast<unsigned char>(ch) < 0x80U; }

// The escape of a char in a JSON string (RFC 8259 §7), DEL escaped too.
std::string ReferenceLogEscape(std::string_view text) {
  static constexpr std::string_view kHexDigits = "0123456789abcdef";
  std::string escaped;
  for (const char ch : text) {
    switch (ch) {
      case '"':
      case '\\':
        escaped.append(1, '\\').append(1, ch);
        break;
      case '\n':
        escaped.append("\\n");
        break;
      case '\r':
        escaped.append("\\r");
        break;
      case '\t':
        escaped.append("\\t");
        break;
      default:
        if (IsControl(ch)) {
          escaped.append("\\u00").append(1, kHexDigits[static_cast<unsigned char>(ch) / 16U]);
          escaped.append(1, kHexDigits[static_cast<unsigned char>(ch) % 16U]);
        } else {
          escaped.push_back(ch);
        }
        break;
    }
  }
  return escaped;
}

// RFC 9112 §2.2: every CR is followed by a LF, but the last byte, and every LF follows a CR.
bool ReferenceCanStillBeValidLines(std::string_view text) {
  for (std::size_t pos = 0; pos < text.size(); ++pos) {
    if ((text[pos] == '\r' && pos + 1U != text.size() && text[pos + 1U] != '\n') ||
        (text[pos] == '\n' && (pos == 0 || text[pos - 1U] != '\r'))) {
      return false;
    }
  }
  return true;
}

int HexDigit(char ch) {
  static constexpr std::string_view kHexDigits = "0123456789abcdef";
  const std::size_t digit = kHexDigits.find(ReferenceLower(ch));
  return digit == std::string_view::npos ? -1 : static_cast<int>(digit);
}

// The byte that the 3 chars at 'pos' encode (RFC 3986 §2.1), if they are a percent-encoded byte.
std::optional<char> PercentDecodedAt(std::string_view text, std::size_t pos) {
  if (text[pos] != '%' || text.size() - pos < 3U || HexDigit(text[pos + 1U]) < 0 || HexDigit(text[pos + 2U]) < 0) {
    return {};
  }
  return static_cast<char>((HexDigit(text[pos + 1U]) * 16) + HexDigit(text[pos + 2U]));
}

// The path of a target. It is refused when a '%' does not start a percent-encoded byte, or encodes a NUL or a '/'.
std::optional<std::string> ReferencePath(std::string_view encoded) {
  std::string path;
  for (std::size_t pos = 0; pos < encoded.size(); ++pos) {
    if (encoded[pos] != '%') {
      path.push_back(encoded[pos]);
      continue;
    }
    const std::optional<char> decoded = PercentDecodedAt(encoded, pos);
    if (!decoded || *decoded == '\0' || *decoded == '/') {
      return {};
    }
    path.push_back(*decoded);
    pos += 2U;
  }
  return path;
}

// A key or a value of a query, decoded as in a form (WHATWG URL §5.1), but for the '+' of a key. A '%' that does not
// start a percent-encoded byte is kept, and so is one encoding the separators of the decoded pairs (NUL and 0x1F).
std::string ReferenceQueryPart(std::string_view encoded, bool isValue) {
  std::string part;
  for (std::size_t pos = 0; pos < encoded.size(); ++pos) {
    const std::optional<char> decoded = PercentDecodedAt(encoded, pos);
    if (decoded && *decoded != '\0' && *decoded != '\x1F') {
      part.push_back(*decoded);
      pos += 2U;
    } else {
      part.push_back(encoded[pos] == '+' && isValue ? ' ' : encoded[pos]);
    }
  }
  return part;
}

using QueryParams = std::vector<std::pair<std::string, std::string>>;

QueryParams ReferenceQueryParams(std::string_view query) {
  QueryParams params;
  while (!query.empty()) {
    const std::string_view pair = query.substr(0, query.find('&'));
    query.remove_prefix(std::min(pair.size() + 1U, query.size()));
    if (!pair.empty()) {
      const std::string_view key = pair.substr(0, pair.find('='));
      params.emplace_back(ReferenceQueryPart(key, false),
                          ReferenceQueryPart(pair.substr(std::min(key.size() + 1U, pair.size())), true));
    }
  }
  return params;
}

// ---- The texts

// A copy of a text that starts 'offset' bytes after an aligned address, and ends with its heap buffer: AddressSanitizer
// reports any access past it, and untouched() any write before it.
class TextAt {
 public:
  TextAt(std::string_view text, uint8_t offset)
      : _offset(offset), _size(text.size()), _buffer(std::make_unique<char[]>(_offset + _size)) {
    std::fill_n(_buffer.get(), _offset, kGuard);
    std::ranges::copy(text, data());
  }

  [[nodiscard]] char* data() const noexcept { return _buffer.get() + _offset; }

  [[nodiscard]] std::string_view view() const noexcept { return {data(), _size}; }

  [[nodiscard]] bool untouched() const {
    return std::all_of(_buffer.get(), _buffer.get() + _offset, [](char ch) { return ch == kGuard; });
  }

 private:
  static constexpr char kGuard = 'G';

  std::size_t _offset;
  std::size_t _size;
  std::unique_ptr<char[]> _buffer;
};

// The offsets from an address aligned for the widest registers.
auto OffsetDomain() { return fuzztest::InRange<uint8_t>(0, 31); }

// Several registers of 32 bytes and what is left after them.
constexpr std::size_t kMaxTextSize = 200;

auto TextDomain(const std::vector<std::string>& dictionary) {
  return fuzztest::OneOf(
      fuzztest::String().WithMaxSize(kMaxTextSize).WithDictionary(dictionary),
      // Mostly the plain text that these functions skip.
      fuzztest::StringOf(fuzztest::OneOf(fuzztest::InRange('A', 'z'), fuzztest::InRange('a', 'z'),
                                         fuzztest::ElementOf({'@', '[', '`', '{', '-', '0', '9', '%', '\r', '\n'})))
          .WithMaxSize(kMaxTextSize));
}

// ---- Lower case

void LowerCaseLikeTheByteLoop(const std::string& text, uint8_t offset, uint8_t toOffset) {
  const std::string expected = ReferenceLower(text);

  const TextAt inPlace(text, offset);
  tolower(inPlace.data(), text.size());
  EXPECT_EQ(inPlace.view(), expected);
  EXPECT_TRUE(inPlace.untouched());

  const TextAt from(text, offset);
  const TextAt copied(std::string(text.size(), '\0'), toOffset);
  tolower_n(from.data(), text.size(), copied.data());
  EXPECT_EQ(copied.view(), expected);
  EXPECT_TRUE(copied.untouched());

  const TextAt name(text, offset);
  const http::LoweredHeaderName lowered = http::LowerHeaderName(name.data(), text.size());
  EXPECT_EQ(name.view(), expected);
  EXPECT_TRUE(name.untouched());
  ASSERT_EQ(lowered.isValid, !text.empty() && std::ranges::all_of(text, IsTokenChar));
  if (lowered.isValid) {
    EXPECT_EQ(lowered.hash, CityHash{}(expected));
  }
}

FUZZ_TEST(TextKernelsFuzz, LowerCaseLikeTheByteLoop)
    .WithDomains(TextDomain({"Content-Length", "X-", "@", "[", "`", "{", "\xC1\xDA"}), OffsetDomain(), OffsetDomain())
    .WithSeeds({
        {"", 0, 0},
        {"TE", 1, 2},
        {"@AZ[`az{", 3, 0},
        {"Access-Control-Allow-Origin", 0, 7},
        {"\xC1\xDAX-A-Header-Longer-Than-The-Registers-Of-32-Bytes: VALUE", 5, 31},
    });

// 'text' compared with a copy whose letters change their case where 'flippedCases' has a bit, and whose byte at
// 'changedPos' is xored with 'changedBits'.
void EqualIgnoringCaseLikeTheByteLoop(const std::string& text, uint64_t flippedCases, uint8_t changedPos,
                                      uint8_t changedBits, uint8_t offset, uint8_t otherOffset) {
  std::string other = text;
  for (std::size_t pos = 0; pos < other.size(); ++pos) {
    const char flipped = XorBits(other[pos], 0x20);
    if ((IsUpper(other[pos]) || IsUpper(flipped)) && ((flippedCases >> (pos % 64U)) & 1U) != 0) {
      other[pos] = flipped;
    }
  }
  if (changedPos < other.size()) {
    other[changedPos] = XorBits(other[changedPos], changedBits);
  }
  const TextAt lhs(text, offset);
  const TextAt rhs(other, otherOffset);
  const bool expected = ReferenceLower(text) == ReferenceLower(other);
  EXPECT_EQ(CaseInsensitiveEqual(lhs.view(), rhs.view()), expected);
  EXPECT_EQ(CaseInsensitiveEqual(rhs.view(), lhs.view()), expected);
  if (!text.empty()) {
    EXPECT_FALSE(CaseInsensitiveEqual(lhs.view(), rhs.view().substr(1)));
  }
}

FUZZ_TEST(TextKernelsFuzz, EqualIgnoringCaseLikeTheByteLoop)
    .WithDomains(TextDomain({"@`", "[{", "\xC1\xE1"}), fuzztest::Arbitrary<uint64_t>(),
                 fuzztest::InRange<uint8_t>(0, kMaxTextSize),
                 fuzztest::OneOf(fuzztest::ElementOf<uint8_t>({0, 0x20, 0x80}), fuzztest::Arbitrary<uint8_t>()),
                 OffsetDomain(), OffsetDomain())
    .WithSeeds({
        {"Host", 1, 0, 0, 0, 1},
        {"transfer-encoding", ~uint64_t{0}, 16, 0x20, 3, 0},
        {"@@@@@@@@@@@@@@@@@@@", 0, 18, 0x20, 0, 0},
        {"\xC1\xC1\xC1\xC1\xC1\xC1\xC1\xC1\xC1", 0, 8, 0x20, 0, 0},
    });

// ---- Checks of whole words

// The marks of each lane, but the ones that a borrow may set above the lowest lane marked by BelowMask().
void MasksLikeTheByteLoop(uint64_t word, char first, char last, uint8_t bound) {
  uint64_t inRange = 0;
  uint64_t lowestBelow = 0;
  uint64_t lowered = 0;
  for (uint32_t shift = 0; shift < 64U; shift += 8U) {
    const char lane = static_cast<char>(word >> shift);
    const uint64_t mark = uint64_t{0x80} << shift;
    if (lane >= std::min(first, last) && lane <= std::max(first, last)) {
      inRange |= mark;
    }
    if (lowestBelow == 0 && static_cast<uint8_t>(lane) < bound) {
      lowestBelow = mark;
    }
    lowered |= uint64_t{static_cast<uint8_t>(ReferenceLower(lane))} << shift;
  }
  EXPECT_EQ(swar::RangeMask(word, std::min(first, last), std::max(first, last)), inRange);
  const uint64_t below = swar::BelowMask(word, bound);
  EXPECT_EQ(below & (~below + 1U), lowestBelow);
  EXPECT_EQ(AsciiLowerMask(word), lowered);
}

FUZZ_TEST(TextKernelsFuzz, MasksLikeTheByteLoop)
    .WithDomains(fuzztest::Arbitrary<uint64_t>(), fuzztest::InRange<char>(0, 127), fuzztest::InRange<char>(0, 127),
                 fuzztest::InRange<uint8_t>(1, 0x80))
    .WithSeeds({{0x7F80FF005B5A4140U, 'A', 'Z', 0x20}, {0x1F20201F0E0D0100U, '-', '-', 0x0E}});

void HeaderCharsLikeTheByteLoop(const std::string& text, uint8_t offset) {
  const TextAt copy(text, offset);
  const std::string_view view = copy.view();
  EXPECT_EQ(http::IsValidReceivedHeaderValue(view), std::ranges::all_of(text, IsReceivedValueChar));
  EXPECT_EQ(http::IsValidHeaderValue(view),
            std::ranges::all_of(text, [](char ch) { return IsReceivedValueChar(ch) && IsAscii(ch); }));
  const bool isToken = !text.empty() && std::ranges::all_of(text, IsTokenChar);
  EXPECT_EQ(http::IsValidHeaderName(view), isToken);
  EXPECT_EQ(http::IsValidLowerCaseHeaderName(view), isToken && std::ranges::none_of(text, IsUpper));

  const std::string escaped = ReferenceLogEscape(text);
  ASSERT_EQ(LogEscapedSize(view), escaped.size());
  const TextAt written(std::string(escaped.size(), '\0'), 0);
  EXPECT_EQ(WriteLogEscaped(view, escaped.size(), written.data()), written.data() + escaped.size());
  EXPECT_EQ(written.view(), escaped);
}

FUZZ_TEST(TextKernelsFuzz, HeaderCharsLikeTheByteLoop)
    .WithDomains(TextDomain({"\t", "\x7F", "\x1F", "\"", "\\", " ", "\x80"}), OffsetDomain())
    .WithSeeds({{"abc\t", 0}, {"0123456\x7F", 1}, {"\x80\xFF\x80\xFF quote\"", 2}, {"back\\slash\r\n\x01", 3}});

// ---- Lines

void LineEndsLikeTheByteLoop(const std::string& text, uint16_t maxSectionBytes, uint8_t offset) {
  const TextAt copy(text, offset);
  const char* const first = copy.data();
  const char* const last = first + text.size();
  EXPECT_EQ(CanStillBeValidLines(first, last), ReferenceCanStillBeValidLines(text));
  EXPECT_EQ(HasBareLineEndBeforeLimit(first, first, last, maxSectionBytes),
            !ReferenceCanStillBeValidLines(std::string_view(text).substr(0, maxSectionBytes + 1U)));

  // The first CR, unless it is the last byte.
  const std::size_t crPos = text.find('\r');
  EXPECT_EQ(SearchCRLF(first, last), crPos == std::string::npos || crPos + 1U == text.size() ? last : first + crPos);
}

FUZZ_TEST(TextKernelsFuzz, LineEndsLikeTheByteLoop)
    .WithDomains(TextDomain({"\r\n", "\r", "\n", "a: b\r\n"}), fuzztest::InRange<uint16_t>(0, kMaxTextSize),
                 OffsetDomain())
    .WithSeeds({{"a: b\r\nc", 3, 0}, {"a: b\r\r\n", 5, 1}, {"a\n", 0, 2}, {"a: b\r", 200, 3}});

// ---- Request targets

// The path and the query parameters of a request with this target in origin-form (RFC 9112 §3.2.1), without the space
// and the line ends that would end it.
void TargetDecodedLikeTheByteLoop(const std::string& pathAndQuery) {
  std::string target = "/" + pathAndQuery;
  std::erase_if(target, [](char ch) { return ch == ' ' || ch == '\r' || ch == '\n'; });

  const std::string_view encodedPath = std::string_view(target).substr(0, target.find('?'));
  std::optional<std::string> expectedPath;
  if (std::ranges::none_of(target, [](char ch) { return IsControl(ch) || ch == '#'; })) {
    expectedPath = ReferencePath(encodedPath);
  }

  using test::HttpRequestViewTestAccess;
  const TextAt head("GET " + target + " HTTP/1.1\r\nhost: h\r\n\r\n", 0);
  HttpRequestView request = HttpRequestViewTestAccess::Make();
  auto headParseState = HttpRequestViewTestAccess::HeadParseState::None;
  RawChars tmpBuffer;
  const http::StatusCode status =
      HttpRequestViewTestAccess::InitTrySetHead(request, {head.data(), head.view().size()}, headParseState, tmpBuffer,
                                                std::numeric_limits<uint32_t>::max(), true);
  ASSERT_EQ(status, expectedPath ? http::StatusCodeOK : http::StatusCodeBadRequest);
  if (!expectedPath) {
    return;
  }
  EXPECT_EQ(request.path(), *expectedPath);
  QueryParams params;
  for (const auto& [key, value] : request.queryParamsRange()) {
    params.emplace_back(key, value);
  }
  EXPECT_EQ(params,
            ReferenceQueryParams(std::string_view(target).substr(std::min(encodedPath.size() + 1U, target.size()))));
}

FUZZ_TEST(TextKernelsFuzz, TargetDecodedLikeTheByteLoop)
    .WithDomains(TextDomain(fuzz::Http1Dictionary()))
    .WithSeeds({
        {""},
        {"users/42/orders?limit=10&sort=a+b&&=v&flag"},
        {"0123456?a=1"},
        {"01234567%20?a%3D=%26&b=%zz&c=%4"},
        {"caf\xC3\xA9/a%2Fb"},
        {"path#fragment"},
        {"!\"$?a=%00%1f"},
    });

}  // namespace
}  // namespace aeronet
