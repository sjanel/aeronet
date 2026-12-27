#include "aeronet/log-escape.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "aeronet/char-hexadecimal-converter.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/swar.hpp"

namespace aeronet {

namespace {

constexpr char kDel = 0x7F;

// The escape of a control character without short form: this prefix and its two hexadecimal digits.
constexpr std::string_view kUnicodeEscapePrefix = R"(\u00)";

constexpr bool IsControlChar(char ch) noexcept { return static_cast<unsigned char>(ch) < 0x20U || ch == kDel; }

// The char following the '\' in the short escape of 'ch', '\0' if it has none.
constexpr char ShortEscape(char ch) noexcept {
  switch (ch) {
    case '"':
      [[fallthrough]];
    case '\\':
      return ch;
    case '\n':
      return 'n';
    case '\r':
      return 'r';
    case '\t':
      return 't';
    default:
      return '\0';
  }
}

// Non-zero if and only if a byte of 'word' is escaped.
constexpr uint64_t EscapedMask(uint64_t word) noexcept {
  const auto equalMask = [word](char ch) {
    return swar::BelowMask(word ^ (swar::kLoBits * static_cast<uint8_t>(ch)), 1U);
  };
  return swar::BelowMask(word, 0x20U) | equalMask(kDel) | equalMask('"') | equalMask('\\');
}

}  // namespace

std::size_t LogEscapedSize(std::string_view str) noexcept {
  std::size_t size = str.size();
  // 8 bytes at a time: almost no text has a char to escape.
  if (size >= sizeof(uint32_t) && swar::OrOfWordMasks(str, EscapedMask) == 0) {
    return size;
  }
  for (char ch : str) {
    if (ShortEscape(ch) != '\0') {
      ++size;
    } else if (IsControlChar(ch)) {
      size += kUnicodeEscapePrefix.size() + 1U;
    }
  }
  return size;
}

char* WriteLogEscaped(std::string_view str, std::size_t escapedSize, char* pOut) noexcept {
  if (escapedSize == str.size()) {
    return Append(str, pOut);
  }
  for (char ch : str) {
    if (const char shortEscape = ShortEscape(ch); shortEscape != '\0') {
      *pOut++ = '\\';
      *pOut++ = shortEscape;
    } else if (IsControlChar(ch)) {
      pOut = AppendFixed<kUnicodeEscapePrefix>(pOut);
      pOut = ToLowerHex(ch, pOut);
    } else {
      *pOut++ = ch;
    }
  }
  return pOut;
}

}  // namespace aeronet
