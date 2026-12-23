#include "aeronet/compression-config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>

#include "aeronet/encoding.hpp"
#include "aeronet/header-value-parameters.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/string-trim.hpp"

#ifdef AERONET_ENABLE_ZSTD
#include <zstd.h>

#include <cassert>
#endif

namespace aeronet {

namespace {

void ValidatePreferredFormats(std::span<const Encoding> preferredFormats) {
  uint8_t seenMask = 0;  // one bit per encoding
  static_assert(kNbContentEncodings <= std::numeric_limits<decltype(seenMask)>::digits);
  for (const Encoding enc : preferredFormats) {
    const auto pos = static_cast<std::underlying_type_t<Encoding>>(enc);
    if (pos >= kNbContentEncodings) {
      throw std::invalid_argument("preferredFormats contains invalid encodings");
    }
    if constexpr (kNbSupportedEncodings != kNbContentEncodings) {
      if (!IsEncodingEnabled(enc)) {
        throw std::invalid_argument("Unsupported encoding in preferredFormats");
      }
    }
    const auto encodingBit = static_cast<uint8_t>(1U << pos);
    if ((seenMask & encodingBit) != 0) {
      throw std::invalid_argument("preferredFormats contains duplicate encodings");
    }
    seenMask |= encodingBit;
  }
}

}  // namespace

bool CompressionConfig::allowListContainsMediaTypeOf(std::string_view contentType) const noexcept {
  const std::string_view mediaType = http::ValueWithoutParameters(contentType);
  return std::ranges::any_of(contentTypeAllowList, [mediaType](std::string_view entry) {
    // The media type of the entry is its first mediaType.size() characters if only whitespace or parameters follow
    // them: the parameters of an entry are only looked for when these characters match.
    entry = TrimOws(entry);
    return entry.size() >= mediaType.size() && CaseInsensitiveEqual(entry.substr(0, mediaType.size()), mediaType) &&
           http::ValueWithoutParameters(entry.substr(mediaType.size())).empty();
  });
}

void CompressionConfig::validate() const {
  if (!std::isfinite(maxCompressRatio)) {
    throw std::invalid_argument("Invalid maxCompressRatio (expected finite value)");
  }
  if (maxCompressRatio <= 0.0 || maxCompressRatio >= 1.0) {
    throw std::invalid_argument("Invalid maxCompressRatio, should be > 0.0 and < 1.0");
  }
  if (initialCompressionBufferLimit == 0) {
    throw std::invalid_argument("initialCompressionBufferLimit must be greater than 0");
  }
  if (minBytes < 1U) {
    throw std::invalid_argument("minBytes must be at least 1");
  }

  ValidatePreferredFormats(preferredFormats);

#ifdef AERONET_ENABLE_BROTLI
  if (brotli.quality < Brotli::kMinQuality || brotli.quality > Brotli::kMaxQuality) {
    throw std::invalid_argument("Invalid Brotli quality");
  }
  if (brotli.window < Brotli::kMinWindow || brotli.window > Brotli::kMaxWindow) {
    throw std::invalid_argument("Invalid Brotli window");
  }
#endif

#ifdef AERONET_ENABLE_ZLIB
  if (zlib.level != Zlib::kDefaultLevel && (zlib.level < Zlib::kMinLevel || zlib.level > Zlib::kMaxLevel)) {
    throw std::invalid_argument("Invalid ZLIB compression level");
  }
#endif

#ifdef AERONET_ENABLE_ZSTD
  assert(zstd.compressionLevel >= ZSTD_minCLevel());
  if (zstd.compressionLevel > ZSTD_maxCLevel()) {
    throw std::invalid_argument("Invalid ZSTD compression level");
  }
#endif
}

}  // namespace aeronet