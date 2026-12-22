#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/is-header-whitespace.hpp"
#include "aeronet/swar.hpp"

namespace aeronet::http2 {

constexpr bool IsValidHTTP2HeaderName(std::string_view name) noexcept {
  // Pseudo-header (:method, :path, ...). Further validation is done outside this function.
  return !name.empty() && (name.front() == ':' || http::IsValidLowerCaseHeaderName(name));
}

// RFC 9113 §8.2.1 : A HTTP/2 header field value is invalid only if it contains NUL, CR, or LF, or if it starts or ends
// with whitespace (SP or HTAB) - such a value would not survive a translation to HTTP/1.1, where surrounding whitespace
// is not part of the value. Everything else - including bytes >= 0x80 - is legal opaque data; this is exactly what the
// HPACK Huffman code (RFC 7541 Appendix B, which has a code for all 256 byte values) is designed to transport. This is
// intentionally more permissive than aeronet::http::IsValidReceivedHeaderValue, which also rejects the other control
// characters (RFC 9110 §5.5 field-value grammar) - a stricter choice for HTTP/1.1, not enforced by HTTP/2.
constexpr bool IsValidHTTP2HeaderValue(std::string_view value) noexcept {
  if (value.empty()) {
    return true;
  }
  if (http::IsHeaderWhitespace(value.front()) || http::IsHeaderWhitespace(value.back())) {
    return false;
  }
  const auto isAllowed = [](char ch) { return ch != '\0' && ch != '\r' && ch != '\n'; };
  if consteval {
    return std::ranges::all_of(value, isAllowed);
  }
  if (value.size() < sizeof(uint32_t)) {
    return std::ranges::all_of(value, isAllowed);
  }
  // NUL, CR and LF are all below 0x0E: testing 8 bytes at a time that none is below 0x0E settles almost every value.
  // The rare value with such a byte (an HTAB, which is allowed) is checked again byte per byte.
  const uint64_t below = swar::OrOfWordMasks(value, [](uint64_t word) { return swar::BelowMask(word, 0x0EU); });
  return below == 0 || std::ranges::all_of(value, isAllowed);
}

}  // namespace aeronet::http2