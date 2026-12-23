#pragma once

#include <cstdint>
#include <string_view>
#include <type_traits>

#include "aeronet/features.hpp"
#include "aeronet/http-constants.hpp"

namespace aeronet {

// Ordered for aeronet preferred to least preferred as a default if no config preference is set.
enum class Encoding : std::uint8_t {
  zstd,
  br,
  gzip,
  deflate,
  none,  // should be last
};

// Number of encodings, containing none (for identity).
inline constexpr std::underlying_type_t<Encoding> kNbContentEncodings =
    static_cast<std::underlying_type_t<Encoding>>(Encoding::none) + 1;

// Get string representation of encoding for use in HTTP headers.
constexpr std::string_view GetEncodingStr(Encoding enc) {
  static constexpr std::string_view kEncodingStrs[]{
      http::zstd, http::br, http::gzip, http::deflate, http::identity,
  };
  static_assert(std::size(kEncodingStrs) == kNbContentEncodings);
  return kEncodingStrs[static_cast<std::underlying_type_t<Encoding>>(enc)];
}

// Whether a received content coding (in lower case) is gzip: a recipient SHOULD consider "x-gzip" equivalent to "gzip"
// (RFC 9110 §8.4.1.3).
constexpr bool IsGzipCoding(std::string_view coding) noexcept { return coding == http::gzip || coding == http::xgzip; }

// Check if encoding is enabled in this build.
constexpr bool IsEncodingEnabled(Encoding enc) {
  static constexpr bool kEncodingEnabled[]{
      zstdEnabled(), brotliEnabled(), zlibEnabled(), zlibEnabled(), true,
  };
  static_assert(std::size(kEncodingEnabled) == kNbContentEncodings);
  return kEncodingEnabled[static_cast<std::underlying_type_t<Encoding>>(enc)];
}

// Number of encodings enabled in this build, Encoding::none included.
inline constexpr std::underlying_type_t<Encoding> kNbSupportedEncodings = [] {
  std::underlying_type_t<Encoding> count = 0;
  for (std::underlying_type_t<Encoding> pos = 0; pos < kNbContentEncodings; ++pos) {
    if (IsEncodingEnabled(static_cast<Encoding>(pos))) {
      ++count;
    }
  }
  return count;
}();

// Result of ParseSupportedContentCoding() for a content coding that this build cannot decode. Not an encoding: it must
// not be given to the functions above.
inline constexpr Encoding kUnsupportedEncoding = static_cast<Encoding>(kNbContentEncodings);

// Encoding of a single element (in lower case) of a received Content-Encoding value, or kUnsupportedEncoding. An empty
// element is ignored (RFC 9110 §5.6.1.2): it gives Encoding::none, like identity.
constexpr Encoding ParseSupportedContentCoding(std::string_view coding) noexcept {
  if (coding.empty() || coding == http::identity) {
    return Encoding::none;
  }
  if constexpr (zlibEnabled()) {
    if (IsGzipCoding(coding)) {
      return Encoding::gzip;
    }
    if (coding == http::deflate) {
      return Encoding::deflate;
    }
  }
  if constexpr (zstdEnabled()) {
    if (coding == http::zstd) {
      return Encoding::zstd;
    }
  }
  if constexpr (brotliEnabled()) {
    if (coding == http::br) {
      return Encoding::br;
    }
  }
  return kUnsupportedEncoding;
}

}  // namespace aeronet
