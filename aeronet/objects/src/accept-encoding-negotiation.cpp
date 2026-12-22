#include "aeronet/accept-encoding-negotiation.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <string_view>
#include <type_traits>

#include "aeronet/compression-config.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/header-value-parameters.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/quality-value.hpp"
#include "aeronet/string-equal-ignore-case.hpp"

namespace aeronet {
namespace {

using EncodingInt = std::underlying_type_t<Encoding>;

// The weight of an element of Accept-Encoding, from its remaining parameters: its 'q' parameter, 1 by default, or
// http::kInvalidQualityValue.
http::QualityValue ParseQ(http::HeaderParametersIterator& parameters) noexcept {
  while (parameters.hasNext()) {
    const http::HeaderParameter parameter = parameters.next();
    if (parameter.hasValue() && CaseInsensitiveEqual(parameter.name, "q")) {
      return http::TryParseQualityValue(parameter.value);
    }
  }
  return http::kQualityValueMax;
}

// Compile-time construction of supported encodings array from reflected keys, in enumeration order (the default server
// preference order).
struct Sup {
  std::string_view name;
  Encoding enc;
};

struct SupportedEncodings {
  Sup arr[kNbSupportedEncodings];
};

constexpr SupportedEncodings kSupportedEncodingsWithNone = [] {
  SupportedEncodings ret;
  EncodingInt sz = 0;
  for (EncodingInt pos = 0; pos < kNbContentEncodings; ++pos) {
    Encoding enc = static_cast<Encoding>(pos);
    if (IsEncodingEnabled(enc)) {
      ret.arr[sz] = Sup{GetEncodingStr(enc), enc};
      ++sz;
    }
  }
  return ret;
}();

// Positions of the weights of an Accept-Encoding value: the one of each supported encoding, identity last, then the one
// of the wildcard.
constexpr std::size_t kIdentityPos = kNbSupportedEncodings - 1U;
constexpr std::size_t kWildcardPos = kNbSupportedEncodings;
constexpr std::size_t kNbWeights = kWildcardPos + 1U;

static_assert(kSupportedEncodingsWithNone.arr[kIdentityPos].enc == Encoding::none);

struct AcceptEncodingWeights {
  [[nodiscard]] bool isListed(std::size_t pos) const noexcept { return (listed & (1U << pos)) != 0; }

  // Weight of a supported encoding: the one of the wildcard (0 without wildcard) if it is not listed.
  [[nodiscard]] http::QualityValue weightOf(std::size_t pos) const noexcept {
    return quality[isListed(pos) ? pos : kWildcardPos];
  }

  http::QualityValue quality[kNbWeights]{};  // highest one of each listed element, 0 for the other ones
  std::uint32_t listed{0};                   // bit 'pos' for quality[pos]
};

static_assert(kNbWeights <= 32U, "one bit of 'listed' per weight");

// Position of the weight of the element 'name', kNbWeights for an unsupported encoding.
std::size_t WeightPos(std::string_view name) noexcept {
  if (name == "*") {
    return kWildcardPos;
  }
  for (std::size_t pos = 0; pos < kNbSupportedEncodings; ++pos) {
    if (CaseInsensitiveEqual(name, kSupportedEncodingsWithNone.arr[pos].name)) {
      return pos;
    }
  }
  return kNbWeights;
}

AcceptEncodingWeights ParseAcceptEncoding(std::string_view acceptEncoding) noexcept {
  AcceptEncodingWeights weights;
  for (http::HeaderValueReverseTokensIterator it(acceptEncoding); it.hasNext();) {
    http::HeaderParametersIterator parameters(it.next());
    const std::size_t pos = WeightPos(parameters.firstElement());
    if (pos == kNbWeights) {
      continue;
    }
    http::QualityValue quality = ParseQ(parameters);
    if (quality == http::kInvalidQualityValue) {
      // An invalid weight counts as 0 for a coding, which is then not selected. For identity or the wildcard, it would
      // make the identity unacceptable, and the request answered 406, while RFC 9110 §12.5.3 only refuses when it is
      // "indicated as unacceptable": their element is ignored.
      if (pos == kIdentityPos || pos == kWildcardPos) {
        continue;
      }
      quality = 0;
    }
    weights.quality[pos] = std::max(weights.quality[pos], quality);
    weights.listed |= 1U << pos;
  }
  return weights;
}

}  // namespace

EncodingSelector::EncodingSelector() noexcept { std::ranges::iota(_serverPrefIndex, uint8_t{0}); }

EncodingSelector::EncodingSelector(const CompressionConfig& compressionConfig) noexcept {
  const auto& preferredFormats = compressionConfig.preferredFormats;
  // preferredFormats should only contain enabled encodings (config should have been validated), without duplicates
  assert(std::ranges::all_of(preferredFormats, [&preferredFormats](Encoding enc) {
    return IsEncodingEnabled(enc) && std::ranges::count(preferredFormats, enc) == 1;
  }));

  // The configured encodings come first, in their order, followed by the remaining supported encodings in default
  // order, so that every supported encoding has a defined server preference rank.
  auto nextRank = static_cast<uint8_t>(preferredFormats.size());
  for (std::size_t pos = 0; pos < kNbSupportedEncodings; ++pos) {
    const auto it = std::ranges::find(preferredFormats, kSupportedEncodingsWithNone.arr[pos].enc);
    _serverPrefIndex[pos] =
        it == preferredFormats.end() ? nextRank++ : static_cast<uint8_t>(it - preferredFormats.begin());
  }
  assert(nextRank == kNbSupportedEncodings);
}

EncodingSelector::NegotiatedResult EncodingSelector::negotiateAcceptEncoding(std::string_view acceptEncoding) {
  // Fast path: empty -> identity (Encoding::none maps to identity header)
  if (acceptEncoding.empty()) {
    return {};
  }
  if (acceptEncoding == std::string_view(_cachedAcceptEncoding, _cachedAcceptEncodingSize)) {
    return _cachedResult;
  }
  const NegotiatedResult result = negotiate(acceptEncoding);
  if (acceptEncoding.size() <= kMaxCachedAcceptEncodingSize) {
    Copy(acceptEncoding, _cachedAcceptEncoding);
    _cachedAcceptEncodingSize = static_cast<uint8_t>(acceptEncoding.size());
    _cachedResult = result;
  }
  return result;
}

EncodingSelector::NegotiatedResult EncodingSelector::negotiate(std::string_view acceptEncoding) const {
  assert(!acceptEncoding.empty());
  const AcceptEncodingWeights weights = ParseAcceptEncoding(acceptEncoding);

  NegotiatedResult ret;
  http::QualityValue bestQ = 0;  // 0 while no encoding is acceptable
  uint8_t bestServerPrefIndex = 0;

  // Pick the encoding of highest weight. Ties are resolved by the lower server preference rank instead of client header
  // order. Ranks being distinct, the result does not depend on the order in which encodings are evaluated.
  for (std::size_t pos = 0; pos < kNbSupportedEncodings; ++pos) {
    const http::QualityValue quality = weights.weightOf(pos);
    if (quality == 0) {
      continue;  // q=0 means "not acceptable"
    }
    const uint8_t serverPrefIndex = _serverPrefIndex[pos];
    if (quality > bestQ || (quality == bestQ && serverPrefIndex < bestServerPrefIndex)) {
      bestQ = quality;
      bestServerPrefIndex = serverPrefIndex;
      ret.encoding = kSupportedEncodingsWithNone.arr[pos].enc;
    }
  }

  // Nothing acceptable, identity included. Identity is acceptable by default, unless excluded by 'identity;q=0' or by
  // '*;q=0' without 'identity' entry (RFC 9110 §12.5.3): a positive q for either would have selected it above.
  ret.reject = bestQ == 0 && (weights.isListed(kIdentityPos) || weights.isListed(kWildcardPos));
  return ret;
}

}  // namespace aeronet
