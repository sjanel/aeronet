#include "aeronet/accept-encoding-negotiation.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "aeronet/compression-config.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/features.hpp"

#ifdef AERONET_ENABLE_ZLIB
#include <initializer_list>
#endif

namespace aeronet {

namespace {
#ifdef AERONET_ENABLE_ZLIB
EncodingSelector MakeSelector(std::initializer_list<Encoding> prefs) {
  CompressionConfig cfg;
  for (auto enc : prefs) {
    cfg.preferredFormats.push_back(enc);
  }
  cfg.validate();
  return EncodingSelector(cfg);
}

constexpr auto kDefaultEncodingDeflateEnabled = zlibEnabled() ? Encoding::deflate : Encoding::none;

constexpr auto kPreferBrotliOverGzip = brotliEnabled() ? Encoding::br : Encoding::gzip;

// First supported encoding in default order once deflate is excluded.
constexpr auto kPreferredEncodingsAfterDeflate = zstdEnabled() ? Encoding::zstd : kPreferBrotliOverGzip;

#endif

constexpr auto kDefaultEncodingGzipEnabled = zlibEnabled() ? Encoding::gzip : Encoding::none;

}  // namespace

TEST(AcceptEncodingNegotiationTest, EmptyOrWhitespace) {
  CompressionConfig cfg;  // no preferred formats -> all default enumeration order
  EncodingSelector sel(cfg);
  {
    auto resultEmpty = sel.negotiateAcceptEncoding("");
    EXPECT_EQ(resultEmpty.encoding, Encoding::none);
    EXPECT_FALSE(resultEmpty.reject);
  }
  {
    auto resultWs = sel.negotiateAcceptEncoding("   \t");
    EXPECT_EQ(resultWs.encoding, Encoding::none);
    EXPECT_FALSE(resultWs.reject);
  }
}

TEST(AcceptEncodingNegotiationTest, IgnoreUnsupportedWithWildcard) {
  CompressionConfig cfg;
  if constexpr (zlibEnabled()) {
    cfg.preferredFormats.push_back(Encoding::gzip);
    cfg.preferredFormats.push_back(Encoding::deflate);
  }
  auto sel = EncodingSelector(cfg);
  if constexpr (zlibEnabled()) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("snappy;q=0.9, *;q=0.5").encoding, Encoding::gzip);
  } else if constexpr (zstdEnabled()) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("snappy;q=0.9, *;q=0.5").encoding, Encoding::zstd);
  } else if constexpr (brotliEnabled()) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("snappy;q=0.9, *;q=0.5").encoding, Encoding::br);
  }
}

TEST(AcceptEncodingNegotiationTest, InvalidQValues) {
#ifdef AERONET_ENABLE_ZLIB
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=abc, deflate").encoding,
            Encoding::deflate);  // invalid q for gzip treated as 0
#else
  EncodingSelector sel(CompressionConfig{});
  // gzip unsupported -> ignored -> identity
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=abc").encoding, Encoding::none);
#endif
}

TEST(AcceptEncodingNegotiationTest, SpacesAndTabs) {
#ifdef AERONET_ENABLE_ZLIB
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding(" gzip ; q=1 , deflate ; q=0.4").encoding, Encoding::gzip);
#else
  EncodingSelector sel(CompressionConfig{});
  EXPECT_EQ(sel.negotiateAcceptEncoding(" gzip ; q=1 ").encoding, Encoding::none);
#endif
}

// Additional comprehensive scenarios covering tie-breaks, wildcard, duplicates, and preference nuances.

TEST(AcceptEncodingNegotiationTest, TieBreakNoPreferencesUsesEnumOrder) {
  CompressionConfig cfg;  // no preferredFormats -> enum order among enabled encodings
  EncodingSelector sel(cfg);
  if constexpr (zlibEnabled()) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.7, deflate;q=0.7").encoding, Encoding::gzip);
  } else {
    // With no compression codecs enabled, both tokens unsupported -> identity
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.7, deflate;q=0.7").encoding, Encoding::none);
  }
}

TEST(AcceptEncodingNegotiationTest, WildcardZeroPreventsUnlistedSelection) {
  CompressionConfig cfg;
  if constexpr (zlibEnabled()) {
    cfg.preferredFormats.push_back(Encoding::gzip);
    cfg.preferredFormats.push_back(Encoding::deflate);
  }
  EncodingSelector sel(cfg);
  // Explicit gzip q=0 -> not acceptable; wildcard q=0 -> nothing else acceptable, identity included (RFC 9110 §12.5.3)
  {
    auto resultWildcardAllZero = sel.negotiateAcceptEncoding("gzip;q=0, *;q=0");
    EXPECT_EQ(resultWildcardAllZero.encoding, Encoding::none);
    EXPECT_TRUE(resultWildcardAllZero.reject);
  }
  {
    auto resultWildcardZero = sel.negotiateAcceptEncoding("*;q=0");
    EXPECT_EQ(resultWildcardZero.encoding, Encoding::none);
    EXPECT_TRUE(resultWildcardZero.reject);
  }
  // An explicit identity entry takes precedence over the wildcard.
  {
    auto resultIdentityAllowed = sel.negotiateAcceptEncoding("*;q=0, identity");
    EXPECT_EQ(resultIdentityAllowed.encoding, Encoding::none);
    EXPECT_FALSE(resultIdentityAllowed.reject);
  }
  // Codings that are not supported do not exclude identity.
  {
    auto resultUnknown = sel.negotiateAcceptEncoding("snappy;q=0");
    EXPECT_EQ(resultUnknown.encoding, Encoding::none);
    EXPECT_FALSE(resultUnknown.reject);
  }
}

#ifdef AERONET_ENABLE_ZLIB
TEST(AcceptEncodingNegotiationTest, SimpleExactMatches) {
  CompressionConfig cfg;
  cfg.preferredFormats.push_back(Encoding::gzip);
  cfg.preferredFormats.push_back(Encoding::deflate);
  if constexpr (zstdEnabled()) {
    cfg.preferredFormats.push_back(Encoding::zstd);
  }
  if constexpr (brotliEnabled()) {
    cfg.preferredFormats.push_back(Encoding::br);
  }
  auto sel = EncodingSelector(cfg);
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip").encoding, Encoding::gzip);
  EXPECT_EQ(sel.negotiateAcceptEncoding("deflate").encoding, Encoding::deflate);
  if constexpr (zstdEnabled()) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("zstd").encoding, Encoding::zstd);
  }
  if constexpr (brotliEnabled()) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("br").encoding, Encoding::br);
  }
}

TEST(AcceptEncodingNegotiationTest, CaseInsensitive) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("GZIP").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, WithParametersOrderAndQ) {
  // Prefer higher q even if later
  CompressionConfig cfg;
  cfg.preferredFormats.push_back(Encoding::gzip);
  cfg.preferredFormats.push_back(Encoding::deflate);
  if constexpr (zstdEnabled()) {
    cfg.preferredFormats.push_back(Encoding::zstd);
  }
  if constexpr (brotliEnabled()) {
    cfg.preferredFormats.push_back(Encoding::br);
  }
  auto sel = EncodingSelector(cfg);
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.5, deflate;q=0.9").encoding, Encoding::deflate);
  // Tie in q -> server preference order (gzip preferred over deflate when equal q with current prefs)
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.8, deflate;q=0.8").encoding, Encoding::gzip);
  if constexpr (zstdEnabled()) {
    // Higher q for zstd should select it
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.8, deflate;q=0.8, zstd;q=0.95").encoding, Encoding::zstd);
  }
  if constexpr (brotliEnabled()) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.8, deflate;q=0.8, br;q=0.96").encoding, Encoding::br);
  }
}

TEST(AcceptEncodingNegotiationTest, IdentityFallback) {
  // All unsupported or q=0 -> identity. Use a definitely unsupported token sequence.
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  if constexpr (brotliEnabled()) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("snappy, lz4").encoding, Encoding::none);
  } else {
    EXPECT_EQ(sel.negotiateAcceptEncoding("br, lz4").encoding, Encoding::none);
  }
  {
    auto resultAllZero = sel.negotiateAcceptEncoding("gzip;q=0, deflate;q=0");
    EXPECT_EQ(resultAllZero.encoding, Encoding::none);
    EXPECT_FALSE(resultAllZero.reject) << "Identity not explicitly forbidden so reject flag must be false";
  }
}

TEST(AcceptEncodingNegotiationTest, Wildcard) {
  // Wildcard picks first server preference not explicitly mentioned
  auto sel = MakeSelector({Encoding::deflate, Encoding::gzip});
  EXPECT_EQ(sel.negotiateAcceptEncoding("*;q=0.9").encoding, Encoding::deflate);
  // Explicit better q wins
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.4, *;q=0.3").encoding, Encoding::gzip);
  // Wildcard lower q than explicit
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.9, *;q=0.1").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, TieBreakWithReversedPreferencesPicksDeflate) {
  auto sel = MakeSelector({Encoding::deflate, Encoding::gzip});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.7, deflate;q=0.7").encoding, Encoding::deflate);
}

TEST(AcceptEncodingNegotiationTest, HigherQOverridesPreferenceList) {
  auto sel = MakeSelector({Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.9, deflate;q=0.8").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, HigherQForPreferredBeatsUnlisted) {
  auto sel = MakeSelector({Encoding::gzip});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.6, deflate;q=0.5").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, WildcardSelectsFirstPreferenceWhenNoExplicit) {
  auto sel = MakeSelector({Encoding::deflate, Encoding::gzip});
  EXPECT_EQ(sel.negotiateAcceptEncoding("*;q=0.8").encoding, Encoding::deflate);
}

TEST(AcceptEncodingNegotiationTest, WildcardDoesNotOverrideBetterExplicitQ) {
  auto sel = MakeSelector({Encoding::deflate, Encoding::gzip});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.9, *;q=0.5").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, WildcardFillsForUnlistedWhenPositive) {
  CompressionConfig cfg;
  cfg.preferredFormats.push_back(Encoding::gzip);
  auto sel = EncodingSelector(cfg);
  EXPECT_EQ(sel.negotiateAcceptEncoding("*;q=0.6, gzip;q=0.6").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, ExplicitQZeroSkipsEncoding) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0, deflate;q=0.5").encoding, Encoding::deflate);
}

TEST(AcceptEncodingNegotiationTest, SameKeyMultipleEntriesTakesHighestQ1) {
  auto sel = MakeSelector({Encoding::deflate, Encoding::gzip});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.2, gzip;q=0.9, deflate;q=0.2").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, SameKeyMultipleEntriesTakesHighestQ2) {
  auto sel = MakeSelector({Encoding::deflate, Encoding::gzip});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.9, gzip;q=0.1, deflate;q=0.2").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, DuplicateWithLowerQLaterDoesNotChangeChoice) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("deflate;q=0.8, deflate;q=0.1, gzip;q=0.9").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, InvalidQParsesAsZero) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=abc, deflate;q=0.4").encoding, Encoding::deflate);
}

TEST(AcceptEncodingNegotiationTest, QGreaterThanOneIsZero) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("deflate;q=5, gzip;q=0.9").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, NegativeQIsZero) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=-1, deflate;q=0.3").encoding, Encoding::deflate);
}
#endif

TEST(AcceptEncodingNegotiationTest, IdentityExplicitHigherQChosenIfHigherQ) {
#ifdef AERONET_ENABLE_ZLIB
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  auto resultIdentityHigh = sel.negotiateAcceptEncoding("identity;q=1, gzip;q=0.8");
#else
  EncodingSelector sel(CompressionConfig{});
  auto resultIdentityHigh = sel.negotiateAcceptEncoding("identity;q=1, gzip;q=0.8");  // gzip ignored
#endif
  EXPECT_EQ(resultIdentityHigh.encoding, Encoding::none);
  EXPECT_FALSE(resultIdentityHigh.reject);
}

TEST(AcceptEncodingNegotiationTest, IdentityPreferredInConfigWins) {
  // If the server preference explicitly contains identity (none), it should be
  // selected when q values allow it even if other encodings are present.
  CompressionConfig cfg;
  cfg.preferredFormats.push_back(Encoding::none);
  if constexpr (zlibEnabled()) {
    cfg.preferredFormats.push_back(Encoding::gzip);
  }
  cfg.validate();
  auto sel = EncodingSelector(cfg);
  // Client prefers gzip slightly more, so gzip should be chosen despite server listing
  // identity first in its preference list.
  auto res = sel.negotiateAcceptEncoding("gzip;q=0.8, identity;q=0.7");
  EXPECT_EQ(res.encoding, kDefaultEncodingGzipEnabled);
}

TEST(AcceptEncodingNegotiationTest, IdentityPreferredButForbiddenSetsReject) {
  CompressionConfig cfg;
  cfg.preferredFormats.push_back(Encoding::none);
  if constexpr (zlibEnabled()) {
    cfg.preferredFormats.push_back(Encoding::gzip);
  }
  cfg.validate();
  auto sel = EncodingSelector(cfg);
  // If identity explicitly has q=0 and no alternatives acceptable, negotiation should set reject
  auto res = sel.negotiateAcceptEncoding("identity;q=0, gzip;q=0");
  EXPECT_EQ(res.encoding, Encoding::none);
  EXPECT_TRUE(res.reject);
}

TEST(AcceptEncodingNegotiationTest, IdentityPreferredAndChosenWhenHigherQ) {
  CompressionConfig cfg;
  cfg.preferredFormats.push_back(Encoding::none);
  if constexpr (zlibEnabled()) {
    cfg.preferredFormats.push_back(Encoding::gzip);
  }
  cfg.validate();
  auto sel = EncodingSelector(cfg);
  // If identity has a higher q than gzip, identity should be selected per client preference.
  auto res = sel.negotiateAcceptEncoding("identity;q=0.95, gzip;q=0.8");
  EXPECT_EQ(res.encoding, Encoding::none);
}

TEST(AcceptEncodingNegotiationTest, AllCompressionQZeroFallsBackToIdentity) {
#ifdef AERONET_ENABLE_ZLIB
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  auto resultAllCompressionZero = sel.negotiateAcceptEncoding("gzip;q=0, deflate;q=0");
  EXPECT_EQ(resultAllCompressionZero.encoding, Encoding::none);
  EXPECT_FALSE(resultAllCompressionZero.reject);
#else
  EncodingSelector sel(CompressionConfig{});
  auto res = sel.negotiateAcceptEncoding("gzip;q=0");  // ignored -> identity
  EXPECT_EQ(res.encoding, Encoding::none);
  EXPECT_FALSE(res.reject);
#endif
}

#ifdef AERONET_ENABLE_ZLIB
TEST(AcceptEncodingNegotiationTest, IdentityExplicitButAcceptableWhenAlternativesForbidden) {
  // identity explicitly present with q>0, but all compression encodings have q=0.
  // This should select identity (Encoding::none) and not set reject.
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  auto res = sel.negotiateAcceptEncoding("identity;q=0.5, gzip;q=0, deflate;q=0");
  EXPECT_EQ(res.encoding, Encoding::none);
  EXPECT_FALSE(res.reject);
}
#endif

TEST(AcceptEncodingNegotiationTest, MixedCaseAndSpacesRobust) {
#ifdef AERONET_ENABLE_ZLIB
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("  GzIp ; Q=0.7 ,  DeFlAtE ; q=0.9  ").encoding, Encoding::deflate);
#else
  EncodingSelector sel(CompressionConfig{});
  EXPECT_EQ(sel.negotiateAcceptEncoding("  GzIp ; Q=0.7  ").encoding, Encoding::none);
#endif
}

#ifndef AERONET_ENABLE_ZLIB
TEST(AcceptEncodingNegotiationTest, UnsupportedGzipIgnored) {
  EncodingSelector sel(CompressionConfig{});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip").encoding, Encoding::none);
}
#endif

#ifdef AERONET_ENABLE_ZLIB
TEST(AcceptEncodingNegotiationTest, TrailingCommasAndEmptyTokensIgnored) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding(",,,gzip;q=0.4,,deflate;q=0.4,,,").encoding, kDefaultEncodingGzipEnabled);
}

TEST(AcceptEncodingNegotiationTest, IdentityExplicitlyForbiddenAndNoAlternativesSetsReject) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  auto resultReject = sel.negotiateAcceptEncoding("identity;q=0, gzip;q=0, deflate;q=0");
  EXPECT_EQ(resultReject.encoding, Encoding::none);
  EXPECT_TRUE(resultReject.reject);
}

TEST(AcceptEncodingNegotiationTest, SingleCharQParameterIsIgnored) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  // The parameter list contains a single-character `q` (no '='), which should
  // not be treated as a q-value. ParseQ should therefore return the default
  // quality (1.0) for gzip and gzip should be preferred over deflate.
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q, deflate;q=0.9").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, ParseQEmptyValueTreatedAsZero) {
  // q= with no value should be treated as 0
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  // gzip has an empty q -> treated as 0, deflate should be chosen
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=, deflate;q=0.5").encoding, kDefaultEncodingDeflateEnabled);
}

TEST(AcceptEncodingNegotiationTest, ParseQTrailingWhitespaceAndCut) {
  // whitespace after q value and additional params should be trimmed/cut
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  // gzip's q has trailing space and an extra param after a space which should be ignored
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.85 ;foo=bar, deflate;q=0.8").encoding, kDefaultEncodingGzipEnabled);
}

TEST(AcceptEncodingNegotiationTest, ParseQInvalidFromCharsReturnsZero) {
  // Non-numeric q should parse as 0
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});

  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.8a, deflate;q=0.4").encoding, kDefaultEncodingDeflateEnabled);
}

TEST(AcceptEncodingNegotiationTest, ParseQOutsideTheGrammarIsZero) {
  // A q outside the grammar of RFC 9110 §12.4.2 (negative, above 1, more than 3 decimals, exponent, inf) is 0
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  for (std::string_view invalidQ : {"-0.5", "2.0", "1.5", "0.8000", "1e0", "inf"}) {
    const std::string acceptEncoding = std::string("gzip;q=") + std::string(invalidQ) + ", deflate;q=0.3";
    EXPECT_EQ(sel.negotiateAcceptEncoding(acceptEncoding).encoding, kDefaultEncodingDeflateEnabled) << invalidQ;
  }
}

TEST(AcceptEncodingNegotiationTest, QuotedSemicolonDoesNotEndTheParameter) {
  // 'q=0' is in the quoted value of 'x': gzip keeps the default weight
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding(R"(gzip;x="a;q=0", deflate;q=0.5)").encoding, kDefaultEncodingGzipEnabled);
}

TEST(AcceptEncodingNegotiationTest, ParseQCutOnFirstSpaceAfterValue) {
  // Ensure that when q value is followed by a space and additional text (not a semicolon),
  // ParseQ cuts at the first space and uses the numeric portion.
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  // gzip;q=0.77 extra=ignored -> cut should pick "0.77" and gzip selected
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.77 extra=ignored, deflate;q=0.5").encoding,
            kDefaultEncodingGzipEnabled);
}

TEST(AcceptEncodingNegotiationTest, ParseQNoQParamsReturnsDefaultOne) {
  // If parameters exist but none are q=, ParseQ should return 1.0
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  // gzip has a parameter but no q -> treated as q=1.0 -> gzip chosen
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;foo=bar, deflate;q=0.5").encoding, kDefaultEncodingGzipEnabled);
}

#ifdef AERONET_ENABLE_ZSTD
TEST(AcceptEncodingNegotiationTest, ZstdPreferredWhenHighestQ) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate, Encoding::zstd});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.7, zstd;q=0.9, deflate;q=0.8").encoding, Encoding::zstd);
}

TEST(AcceptEncodingNegotiationTest, ZstdViaWildcard) {
  auto sel = MakeSelector({Encoding::zstd, Encoding::gzip});
  // zstd not explicitly listed -> wildcard applies; chosen because first preference
  EXPECT_EQ(sel.negotiateAcceptEncoding("*;q=0.5, gzip;q=0.5").encoding, Encoding::zstd);
}

TEST(AcceptEncodingNegotiationTest, WildcardMultiTierZstdDeflateTieBreak) {
  // Server prefers gzip > zstd > deflate (enum order mirrored by explicit list missing gzip)
  auto sel = MakeSelector({Encoding::zstd, Encoding::deflate});
  // Client: wildcard gives q=0.8 to both unlisted (zstd, deflate); explicit deflate at same q as wildcard.
  // Result should pick zstd (higher server preference among tied q encodings that are candidates via wildcard or
  // explicit).
  EXPECT_EQ(sel.negotiateAcceptEncoding("deflate;q=0.8, *;q=0.8").encoding, Encoding::zstd);
  // Now raise deflate q so it wins if zlib is enabled
  if constexpr (zlibEnabled()) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("deflate;q=0.9, *;q=0.8").encoding, Encoding::deflate);
  }
}
#endif

#ifdef AERONET_ENABLE_BROTLI
TEST(AcceptEncodingNegotiationTest, BrotliPreferredWhenHighestQ) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate, Encoding::br});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.7, br;q=0.95, deflate;q=0.8").encoding, Encoding::br);
}

TEST(AcceptEncodingNegotiationTest, BrotliViaWildcard) {
  auto sel = MakeSelector({Encoding::br, Encoding::gzip});
  EXPECT_EQ(sel.negotiateAcceptEncoding("*;q=0.5, gzip;q=0.5").encoding, Encoding::br);
}
#endif

TEST(AcceptEncodingNegotiationTest, PartialPreferredFormatsRanksUnlistedEncodingsAfterListedOnes) {
  // Only deflate is configured: the other supported encodings follow it, in default order (gzip before identity).
  auto sel = MakeSelector({Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip, deflate").encoding, Encoding::deflate);
  EXPECT_EQ(sel.negotiateAcceptEncoding("deflate, gzip").encoding, Encoding::deflate);
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip").encoding, Encoding::gzip);
  EXPECT_EQ(sel.negotiateAcceptEncoding("identity, gzip").encoding, Encoding::gzip);
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip, identity").encoding, Encoding::gzip);
  // The wildcard applies to the unlisted encodings too, ranked after the listed ones.
  EXPECT_EQ(sel.negotiateAcceptEncoding("*").encoding, Encoding::deflate);
  EXPECT_EQ(sel.negotiateAcceptEncoding("deflate;q=0, *").encoding, kPreferredEncodingsAfterDeflate);
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.5, *;q=0.4").encoding, Encoding::gzip);
  // On a q tie, deflate reached through the wildcard beats gzip listed explicitly, as it ranks first.
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.8, *;q=0.8").encoding, Encoding::deflate);
  EXPECT_EQ(sel.negotiateAcceptEncoding("*;q=0.8, gzip;q=0.8").encoding, Encoding::deflate);
}

TEST(AcceptEncodingNegotiationTest, PreferredIdentityOnlyRanksCompressionAfterIdentity) {
  auto sel = MakeSelector({Encoding::none});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip, identity").encoding, Encoding::none);
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip").encoding, Encoding::gzip);
  EXPECT_EQ(sel.negotiateAcceptEncoding("deflate, gzip").encoding, Encoding::gzip);
}

TEST(AcceptEncodingNegotiationTest, QCharFollowedByNonEqualsIsIgnored) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  // Parameter begins with 'q' but second char is not '=' (e.g. 'q1=0.5').
  // This should NOT be treated as a q-value; gzip remains at default q=1.0.
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q1=0.5, deflate;q=0.9").encoding, Encoding::gzip);
}

// The result of the last value is remembered: values received in turn - the same one, one of its prefixes, another one
// of the same size - are each answered from their own options.
TEST(AcceptEncodingNegotiationTest, LastValueCacheDistinguishesValues) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  static_assert(std::string_view("gzip;q=0.1, deflate;q=0.5").size() ==
                std::string_view("gzip;q=0.9, deflate;q=0.5").size());
  for (int round = 0; round < 2; ++round) {
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip, deflate").encoding, Encoding::gzip);
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip, deflate").encoding, Encoding::gzip);
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0, deflate").encoding, Encoding::deflate);
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.1, deflate;q=0.5").encoding, Encoding::deflate);
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.9, deflate;q=0.5").encoding, Encoding::gzip);
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip;q=0.1, deflate;q=0.5").encoding, Encoding::deflate);
    EXPECT_EQ(sel.negotiateAcceptEncoding("deflate").encoding, Encoding::deflate);
    EXPECT_EQ(sel.negotiateAcceptEncoding("deflat").encoding, Encoding::none);
  }
}

// Values longer than kMaxCachedAcceptEncodingSize are negotiated each time, and do not replace the remembered one.
TEST(AcceptEncodingNegotiationTest, ValuesLongerThanTheCacheAreNegotiatedEachTime) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  // "deflate, xxx...": an unknown coding after deflate, of exactly the longest cached size, then one byte longer.
  std::string longest("deflate, ");
  longest.append(EncodingSelector::kMaxCachedAcceptEncodingSize - longest.size(), 'x');
  ASSERT_EQ(longest.size(), EncodingSelector::kMaxCachedAcceptEncodingSize);
  const std::string tooLong = longest + 'x';
  std::string tooLongGzip = tooLong;
  tooLongGzip.replace(0, 7, "gzip   ");  // same size, another coding
  for (int round = 0; round < 2; ++round) {
    EXPECT_EQ(sel.negotiateAcceptEncoding(longest).encoding, Encoding::deflate);
    EXPECT_EQ(sel.negotiateAcceptEncoding(tooLong).encoding, Encoding::deflate);
    EXPECT_EQ(sel.negotiateAcceptEncoding(tooLongGzip).encoding, Encoding::gzip);
    EXPECT_EQ(sel.negotiateAcceptEncoding(longest).encoding, Encoding::deflate);
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip").encoding, Encoding::gzip);
    EXPECT_EQ(sel.negotiateAcceptEncoding(tooLong).encoding, Encoding::deflate);
    EXPECT_EQ(sel.negotiateAcceptEncoding("gzip").encoding, Encoding::gzip);
  }
}

// The server builds a new selector when its compression configuration changes: the result remembered for the previous
// preferences is not used.
TEST(AcceptEncodingNegotiationTest, NewSelectorForgetsTheLastValue) {
  auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip, deflate").encoding, Encoding::gzip);
  sel = MakeSelector({Encoding::deflate, Encoding::gzip});
  EXPECT_EQ(sel.negotiateAcceptEncoding("gzip, deflate").encoding, Encoding::deflate);
}
#endif

// A rejection (no acceptable coding, identity included) is remembered like any result.
TEST(AcceptEncodingNegotiationTest, LastValueCacheKeepsRejection) {
  EncodingSelector sel{CompressionConfig{}};
  for (int round = 0; round < 3; ++round) {
    const auto result = sel.negotiateAcceptEncoding("identity;q=0");
    EXPECT_TRUE(result.reject);
    EXPECT_EQ(result.encoding, Encoding::none);
  }
  const auto accepted = sel.negotiateAcceptEncoding("identity");
  EXPECT_FALSE(accepted.reject);
  EXPECT_EQ(accepted.encoding, Encoding::none);
  EXPECT_TRUE(sel.negotiateAcceptEncoding("identity;q=0").reject);
}

// Walks the default server preference order through the wildcard. Each round excludes (q=0) the encodings already
// picked, so the wildcard must select the next enabled encoding in enum order, identity (Encoding::none) last. Builds
// that disable a codec (no zlib, no brotli, no zstd) have a shorter order: it must not lose identity nor repeat an
// entry. With all codecs enabled it simply checks the documented default order.
TEST(AcceptEncodingNegotiationTest, DefaultPreferenceOrderCoversExactlyTheEnabledEncodings) {
  EncodingSelector sel{CompressionConfig{}};

  std::string excluded;  // "zstd;q=0, gzip;q=0, ..."
  for (std::underlying_type_t<Encoding> pos = 0; pos < kNbContentEncodings; ++pos) {
    const auto expected = static_cast<Encoding>(pos);
    if (!IsEncodingEnabled(expected)) {
      continue;
    }
    const auto result = sel.negotiateAcceptEncoding(excluded + "*");
    EXPECT_EQ(result.encoding, expected) << "after excluding: " << excluded;
    EXPECT_FALSE(result.reject) << "after excluding: " << excluded;
    excluded += std::string(GetEncodingStr(expected)) + ";q=0, ";
  }

  // Every enabled encoding, identity included, is now excluded: nothing is left to pick.
  const auto exhausted = sel.negotiateAcceptEncoding(excluded + "*");
  EXPECT_EQ(exhausted.encoding, Encoding::none);
  EXPECT_TRUE(exhausted.reject);
}

// Same walk with a configured order: the enabled encodings in reverse enum order, identity first, except the first
// enabled one which is left unlisted, so it must rank last. Covers every rank in any build configuration.
TEST(AcceptEncodingNegotiationTest, ConfiguredPreferenceOrderCoversExactlyTheEnabledEncodings) {
  std::vector<Encoding> order;  // expected server preference order
  for (auto pos = kNbContentEncodings; pos > 0; --pos) {
    const auto enc = static_cast<Encoding>(pos - 1);
    if (IsEncodingEnabled(enc)) {
      order.push_back(enc);
    }
  }
  CompressionConfig cfg;
  for (std::size_t idx = 0; idx + 1 < order.size(); ++idx) {
    cfg.preferredFormats.push_back(order[idx]);
  }
  cfg.validate();
  EncodingSelector sel(cfg);

  std::string excluded;  // "identity;q=0, deflate;q=0, ..."
  for (std::size_t idx = 0; idx < order.size(); ++idx) {
    const auto result = sel.negotiateAcceptEncoding(excluded + "*");
    EXPECT_EQ(result.encoding, order[idx]) << "after excluding: " << excluded;
    EXPECT_FALSE(result.reject) << "after excluding: " << excluded;
    // The remaining encodings listed explicitly with the same q select it too, whatever their order in the header.
    std::string remaining;
    std::string remainingReversed;
    for (std::size_t other = idx; other < order.size(); ++other) {
      const std::string token = std::string(GetEncodingStr(order[other])) + ", ";
      remaining += token;
      remainingReversed.insert(0, token);
    }
    EXPECT_EQ(sel.negotiateAcceptEncoding(remaining).encoding, order[idx]) << remaining;
    EXPECT_EQ(sel.negotiateAcceptEncoding(remainingReversed).encoding, order[idx]) << remainingReversed;
    excluded += std::string(GetEncodingStr(order[idx])) + ";q=0, ";
  }

  const auto exhausted = sel.negotiateAcceptEncoding(excluded + "*");
  EXPECT_EQ(exhausted.encoding, Encoding::none);
  EXPECT_TRUE(exhausted.reject);
}

#ifdef AERONET_ENABLE_ZLIB
// A weight that is not a valid qvalue counts as 0 for a coding, which is then not selected. On "identity" or "*", it
// would turn into a 406 for every request of the client, while RFC 9110 §12.5.3 only refuses when identity is
// "indicated as unacceptable", which a malformed weight does not do: their element is ignored.
TEST(AcceptEncodingNegotiationTest, InvalidWeightOfIdentityOrWildcardIsNotARejection) {
  struct Case {
    std::string_view acceptEncoding;
    Encoding encoding;
  };
  static constexpr Case kCases[]{
      {"identity;q=1.0001", Encoding::none},
      {"*;q=1.0001", Encoding::none},
      {"identity;q=2", Encoding::none},
      {"*;q=1.5, gzip;q=0", Encoding::none},
      {"IDENTITY;q=-1, deflate", Encoding::deflate},
      {"gzip;q=2, deflate;q=0.5", Encoding::deflate},  // the invalid weight of a coding counts as 0
      {"gzip;q=2", Encoding::none},
      {"*;q=x, deflate;q=0.1", Encoding::deflate},
  };
  for (const Case& testCase : kCases) {
    auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
    const auto result = sel.negotiateAcceptEncoding(testCase.acceptEncoding);
    EXPECT_FALSE(result.reject) << testCase.acceptEncoding;
    EXPECT_EQ(result.encoding, testCase.encoding) << testCase.acceptEncoding;
  }
  // A valid 0 still rejects.
  EXPECT_TRUE(MakeSelector({Encoding::gzip}).negotiateAcceptEncoding("gzip;q=2, identity;q=0").reject);
}
#endif

#ifdef AERONET_ENABLE_ZLIB
// Audit of the negotiation against RFC 9110 §12.5.3 (Accept-Encoding) and §12.4.2 (weights), with gzip and deflate
// preferred so that the expected coding does not depend on the other compiled codecs.
TEST(AcceptEncodingNegotiationTest, AuditEdgeCases) {
  struct Case {
    std::string_view acceptEncoding;
    Encoding encoding;
    bool reject;
  };
  static constexpr Case kCases[]{
      // q=0 in its three spellings excludes a coding, identity stays acceptable
      {"gzip;q=0, deflate;q=0.000", Encoding::none, false},
      {"gzip;q=0., deflate;q=0.0", Encoding::none, false},
      // "1" with up to three zeroes
      {"deflate;q=1.000, gzip;q=0.999", Encoding::deflate, false},
      {"deflate;q=1., gzip;q=0.999", Encoding::deflate, false},
      // OWS around ';' (weight = OWS ";" OWS "q=" qvalue)
      {"gzip ; q=0.5, deflate\t;\tq=0.6", Encoding::deflate, false},
      {" gzip;q=0 , deflate ", Encoding::deflate, false},
      // case-insensitive codings and parameter name
      {"GZIP;Q=0, DEFLATE;Q=0.5", Encoding::deflate, false},
      {"IDENTITY;Q=0, GZIP;Q=0, deflate;q=0, zstd;q=0, br;q=0", Encoding::none, true},
      // identity;q=0
      {"identity;q=0", Encoding::none, true},
      {"identity;q=0.000", Encoding::none, true},
      {"identity;q=0, gzip;q=0.5", Encoding::gzip, false},
      {"identity;q=0, *;q=0", Encoding::none, true},
      // *;q=0
      {"*;q=0", Encoding::none, true},
      {"*;q=0, identity", Encoding::none, false},
      {"*;q=0, identity;q=0.001", Encoding::none, false},
      {"*;q=0, gzip", Encoding::gzip, false},
      {"*;q=0, gzip;q=0", Encoding::none, true},
      // identity preferred by the client
      {"gzip;q=0.5, identity", Encoding::none, false},
      {"gzip;q=0.5, deflate;q=0.4, identity;q=0.6", Encoding::none, false},
      // unknown codings only: identity
      {"compress, x-gzip", Encoding::none, false},
      {"compress, identity;q=0", Encoding::none, true},
      // the weight of an unknown coding or of an element without name is ignored, valid or not
      {"compress;q=2, gzip;q=0.1", Encoding::gzip, false},
      {"compress;q=x, ;q=0, ,", Encoding::none, false},
      // first q parameter wins, others ignored
      {"gzip;q=0.5;q=0, deflate;q=0.4", Encoding::gzip, false},
  };
  for (const Case& testCase : kCases) {
    auto sel = MakeSelector({Encoding::gzip, Encoding::deflate});
    const auto result = sel.negotiateAcceptEncoding(testCase.acceptEncoding);
    EXPECT_EQ(result.encoding, testCase.encoding) << testCase.acceptEncoding;
    EXPECT_EQ(result.reject, testCase.reject) << testCase.acceptEncoding;
  }
}

// The same coding listed twice takes its highest weight, but the wildcard listed twice takes the weight of its first
// occurrence: the result of "*;q=0, *" differs from the one of "*, *;q=0".
TEST(AcceptEncodingNegotiationTest, AuditDuplicateWildcardDoesNotDependOnOrder) {
  EXPECT_EQ(MakeSelector({Encoding::gzip, Encoding::deflate}).negotiateAcceptEncoding("gzip;q=0, gzip").encoding,
            MakeSelector({Encoding::gzip, Encoding::deflate}).negotiateAcceptEncoding("gzip, gzip;q=0").encoding);
  const auto first = MakeSelector({Encoding::gzip, Encoding::deflate}).negotiateAcceptEncoding("*;q=0, *");
  const auto second = MakeSelector({Encoding::gzip, Encoding::deflate}).negotiateAcceptEncoding("*, *;q=0");
  EXPECT_EQ(first.encoding, second.encoding);
  EXPECT_EQ(first.reject, second.reject);
}
#endif

}  // namespace aeronet