#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>
#include <openssl/evp.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/jwks.hpp"
#include "aeronet/jwt-algorithm-set.hpp"
#include "aeronet/jwt-algorithm.hpp"
#include "aeronet/jwt-error.hpp"
#include "aeronet/jwt-key.hpp"
#include "aeronet/jwt.hpp"
#include "aeronet/log.hpp"
#include "jwt-test-keys.hpp"

namespace aeronet {
namespace {

// ---- Encodings written independently of the library

std::string B64Url(std::string_view data) {
  static constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  uint32_t accumulator = 0;
  int bits = 0;
  for (char ch : data) {
    accumulator = (accumulator << 8U) | static_cast<unsigned char>(ch);
    bits += 8;
    while (bits >= 6) {
      bits -= 6;
      out.push_back(kAlphabet[(accumulator >> static_cast<unsigned>(bits)) & 0x3FU]);
    }
  }
  if (bits > 0) {
    out.push_back(kAlphabet[(accumulator << static_cast<unsigned>(6 - bits)) & 0x3FU]);
  }
  return out;
}

std::string HmacSha(uint8_t shaIndex, std::string_view secret, std::string_view data) {
  static constexpr const char* kDigests[]{"SHA256", "SHA384", "SHA512"};
  unsigned char mac[EVP_MAX_MD_SIZE];
  std::size_t macLen = 0;
  if (::EVP_Q_mac(nullptr, "HMAC", nullptr, kDigests[shaIndex], nullptr, secret.data(), secret.size(),
                  reinterpret_cast<const unsigned char*>(data.data()), data.size(), mac, sizeof(mac),
                  &macLen) == nullptr) {
    std::abort();
  }
  return {reinterpret_cast<const char*>(mac), macLen};
}

// Appends the JSON string of 'utf8' (valid UTF-8): '"', '\' and the control characters escaped, the other non-ASCII
// characters too when 'escapeAll' (as \u escapes, surrogate pairs beyond the BMP).
void AppendJsonString(std::string& out, std::string_view utf8, bool escapeAll) {
  const auto appendEscape = [&out](uint32_t unit) { out.append(Format("\\u{:04x}", unit)); };
  out.push_back('"');
  for (std::size_t pos = 0; pos < utf8.size();) {
    const auto byte = static_cast<unsigned char>(utf8[pos]);
    if (byte == '"' || byte == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(byte));
      ++pos;
    } else if (byte < 0x20U) {
      appendEscape(byte);
      ++pos;
    } else if (byte < 0x80U || !escapeAll) {
      out.push_back(static_cast<char>(byte));
      ++pos;
    } else {
      const std::size_t len = byte >= 0xF0U ? 4U : byte >= 0xE0U ? 3U : 2U;
      uint32_t codePoint = byte & (len == 4U ? 0x07U : len == 3U ? 0x0FU : 0x1FU);
      for (std::size_t idx = 1; idx < len; ++idx) {
        codePoint = (codePoint << 6U) | (static_cast<unsigned char>(utf8[pos + idx]) & 0x3FU);
      }
      if (codePoint >= 0x10000U) {
        codePoint -= 0x10000U;
        appendEscape(0xD800U + (codePoint >> 10U));
        appendEscape(0xDC00U + (codePoint & 0x3FFU));
      } else {
        appendEscape(codePoint);
      }
      pos += len;
    }
  }
  out.push_back('"');
}

// The valid UTF-8 sequences of 'bytes' (RFC 3629: no overlong form, surrogate or code point beyond U+10FFFF), the
// other bytes dropped: the JSON strings of the tokens are valid UTF-8.
std::string ValidUtf8(std::string_view bytes) {
  std::string out;
  for (std::size_t pos = 0; pos < bytes.size();) {
    const auto lead = static_cast<unsigned char>(bytes[pos]);
    const std::size_t len = lead < 0x80U              ? 1U
                            : (lead & 0xE0U) == 0xC0U ? 2U
                            : (lead & 0xF0U) == 0xE0U ? 3U
                            : (lead & 0xF8U) == 0xF0U ? 4U
                                                      : 0U;
    bool valid = len != 0 && pos + len <= bytes.size();
    uint32_t codePoint = len == 1U ? lead : lead & (0xFFU >> (len + 1U));
    for (std::size_t idx = 1; valid && idx < len; ++idx) {
      const auto cont = static_cast<unsigned char>(bytes[pos + idx]);
      valid = (cont & 0xC0U) == 0x80U;
      codePoint = (codePoint << 6U) | (cont & 0x3FU);
    }
    static constexpr uint32_t kMinOfLength[]{0, 0, 0x80, 0x800, 0x10000};
    valid = valid && codePoint >= kMinOfLength[len] && codePoint <= 0x10FFFFU &&
            (codePoint < 0xD800U || codePoint > 0xDFFFU);
    if (valid) {
      out.append(bytes.substr(pos, len));
      pos += len;
    } else {
      ++pos;
    }
  }
  return out;
}

// ---- Keys

constexpr std::string_view kHmacSecret = "a fuzzing secret of more than 32 bytes";
constexpr std::string_view kKid = "fuzz-kid";

// The library logs every rejected token: silenced before the first key is built.
bool SilenceLogs() {
  log::set_level(log::level::off);
  return true;
}

std::string HmacJwks() {
  return std::string(R"({"keys":[{"kty":"oct","kid":")")
      .append(kKid)
      .append(R"(","k":")")
      .append(B64Url(kHmacSecret))
      .append(R"("}]})");
}

struct Keys {
  bool silenced{SilenceLogs()};
  JwtKey hmac{JwtKey::Hmac(kHmacSecret)};
  Jwks jwks{HmacJwks()};
};

Keys& GetKeys() {
  static Keys keys;
  if (!keys.hmac || keys.jwks.size() != 1) {
    std::abort();
  }
  return keys;
}

// ---- Tokens built by the fuzz test: an HMAC signature over a header and claims of its own

constexpr JwtAlgorithm kAllAlgorithms[]{
    JwtAlgorithm::HS256, JwtAlgorithm::HS384, JwtAlgorithm::HS512, JwtAlgorithm::RS256, JwtAlgorithm::RS384,
    JwtAlgorithm::RS512, JwtAlgorithm::ES256, JwtAlgorithm::ES384, JwtAlgorithm::ES512, JwtAlgorithm::PS256,
    JwtAlgorithm::PS384, JwtAlgorithm::PS512, JwtAlgorithm::EdDSA};

// A JSON value of a header parameter or of a claim.
struct Claim {
  uint8_t kind;  // 0: absent, 1: string, 2: number, 3: array of strings, 4: true, 5: null, other: an object
  std::string text;
  int64_t integer;
  uint8_t numberForm;  // 0: 'integer', 1: 'integer'.75, 2: 'integer'e2, 3: 1e300, 4: -1e300, other: now +- 100 s
  std::vector<std::string> items;
  bool escapeAll;  // the non-ASCII characters as \u escapes
};

// The JSON number of a claim of kind 2.
std::string NumberText(const Claim& claim, int64_t now) {
  switch (claim.numberForm) {
    case 0:
      return Format("{}", claim.integer);
    case 1:
      return Format("{}.75", claim.integer);
    case 2:
      return Format("{}e2", claim.integer);
    case 3:
      return "1e300";
    case 4:
      return "-1e300";
    default:
      return Format("{}", now + (claim.integer % 200) - 100);
  }
}

// Appends ',"name":value' (or without the comma first) unless the claim is absent.
void AppendMember(std::string& json, std::string_view name, const Claim& claim, int64_t now) {
  if (claim.kind == 0) {
    return;
  }
  if (json.size() > 1U) {
    json.push_back(',');
  }
  AppendJsonString(json, name, false);
  json.push_back(':');
  switch (claim.kind) {
    case 1:
      AppendJsonString(json, claim.text, claim.escapeAll);
      break;
    case 2:
      json.append(NumberText(claim, now));
      break;
    case 3:
      json.push_back('[');
      for (const std::string& item : claim.items) {
        if (&item != &claim.items.front()) {
          json.push_back(',');
        }
        AppendJsonString(json, item, claim.escapeAll);
      }
      json.push_back(']');
      break;
    case 4:
      json.append("true");
      break;
    case 5:
      json.append("null");
      break;
    default:
      json.append(R"({"a":[1,{}]})");
      break;
  }
}

struct HeaderSpec {
  uint8_t algForm;   // 0: the signature algorithm, 1: the algorithm 'otherAlg', 2: "none", 3: 'algText', 4: a number,
                     // other: absent
  uint8_t alg;       // the signature: HS256, HS384 or HS512
  uint8_t otherAlg;  // index in kAllAlgorithms
  std::string algText;
  Claim typ;
  Claim kid;
  bool crit;
  std::vector<std::pair<std::string, Claim>> extra;  // parameters that the library does not know
};

struct ClaimsSpec {
  Claim iss;
  Claim sub;
  Claim aud;
  Claim exp;
  Claim nbf;
  Claim iat;
  Claim jti;
  std::vector<std::pair<std::string, Claim>> extra;
  bool notObject;  // the claims are a JSON array
};

struct OptionsSpec {
  uint8_t flags;  // 1: requireExpiration, 2: validateExpiration, 4: validateNotBefore, 8: issuer, 16: audience,
                  // 32: subject, 64: allowed algorithms
  uint16_t leeway;
  int64_t now;           // seconds since the epoch, not 0
  uint16_t allowed;      // bits of kAllAlgorithms
  std::string expected;  // issuer, audience, subject; empty: those of the claims
};

// A member name that is none of 'reserved'.
std::string MemberName(std::string name, std::initializer_list<std::string_view> reserved) {
  while (std::ranges::find(reserved, name) != reserved.end()) {
    name.insert(name.begin(), 'x');
  }
  return name;
}

std::string HeaderJson(const HeaderSpec& spec, int64_t now) {
  std::string json(1, '{');
  for (const auto& [name, value] : spec.extra) {
    AppendMember(json, MemberName(name, {"alg", "typ", "kid", "crit"}), value, now);
  }
  Claim alg{1, {}, 0, 0, {}, false};
  switch (spec.algForm) {
    case 0:
      alg.text = ToString(kAllAlgorithms[spec.alg % 3U]);
      break;
    case 1:
      alg.text = ToString(kAllAlgorithms[spec.otherAlg % std::size(kAllAlgorithms)]);
      break;
    case 2:
      alg.text = "none";
      break;
    case 3:
      alg.text = spec.algText;
      break;
    case 4:
      alg = {2, {}, 256, 0, {}, false};
      break;
    default:
      alg.kind = 0;
      break;
  }
  AppendMember(json, "alg", alg, now);
  AppendMember(json, "typ", spec.typ, now);
  AppendMember(json, "kid", spec.kid, now);
  if (spec.crit) {
    AppendMember(json, "crit", {3, {}, 0, 0, {"exp"}, false}, now);
  }
  json.push_back('}');
  return json;
}

std::string ClaimsJson(const ClaimsSpec& spec, int64_t now) {
  if (spec.notObject) {
    return R"(["sub"])";
  }
  std::string json(1, '{');
  AppendMember(json, "iss", spec.iss, now);
  AppendMember(json, "sub", spec.sub, now);
  AppendMember(json, "aud", spec.aud, now);
  AppendMember(json, "exp", spec.exp, now);
  AppendMember(json, "nbf", spec.nbf, now);
  AppendMember(json, "iat", spec.iat, now);
  AppendMember(json, "jti", spec.jti, now);
  for (const auto& [name, value] : spec.extra) {
    AppendMember(json, MemberName(name, {"iss", "sub", "aud", "exp", "nbf", "iat", "jti"}), value, now);
  }
  json.push_back('}');
  return json;
}

// ---- The model: RFC 7515 §4 and §5.2, RFC 7519 §4.1 and §7.2, in the order of the checks of the library

constexpr int64_t kMaxNumericDate = int64_t{1} << 53;

// A NumericDate: the seconds of a JSON number, truncated, within +-2^53.
int64_t NumericDate(const Claim& claim, int64_t now) {
  const double value = std::strtod(NumberText(claim, now).c_str(), nullptr);
  if (value >= static_cast<double>(kMaxNumericDate)) {
    return kMaxNumericDate;
  }
  if (value <= -static_cast<double>(kMaxNumericDate)) {
    return -kMaxNumericDate;
  }
  return static_cast<int64_t>(value);
}

struct ExpectedToken {
  JwtError error{JwtError::None};
  JwtAlgorithm alg{};
  std::string kid;
  std::string typ;
  std::string iss;
  std::string sub;
  std::string jti;
  std::vector<std::string> aud;
  int64_t exp{};
  int64_t nbf{};
  int64_t iat{};
};

bool IsStringOrAbsent(const Claim& claim) { return claim.kind == 0 || claim.kind == 1; }
bool IsNumberOrAbsent(const Claim& claim) { return claim.kind == 0 || claim.kind == 2; }

ExpectedToken Expect(const HeaderSpec& header, const ClaimsSpec& claims, const JwtVerifyOptions& options,
                     bool viaJwks) {
  ExpectedToken ret;
  const auto fail = [&ret](JwtError error) {
    ret.error = error;
    return ret;
  };
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(options.clock.time_since_epoch()).count();
  if (header.crit) {
    return fail(JwtError::Malformed);  // no extension understood (RFC 7515 §4.1.11)
  }
  JwtAlgorithm alg{};
  switch (header.algForm) {
    case 0:
      alg = kAllAlgorithms[header.alg % 3U];
      break;
    case 1:
      alg = kAllAlgorithms[header.otherAlg % std::size(kAllAlgorithms)];
      break;
    case 3:
      if (!FromString(header.algText, alg)) {
        return fail(JwtError::UnsupportedAlg);
      }
      break;
    default:
      return fail(JwtError::UnsupportedAlg);
  }
  if (!options.allowedAlgorithms.empty() && !options.allowedAlgorithms.contains(alg)) {
    return fail(JwtError::AlgNotAllowed);
  }
  if (viaJwks && header.kid.kind == 1 && !header.kid.text.empty() && header.kid.text != kKid) {
    return fail(JwtError::KeyMismatch);  // no key of that kid
  }
  if (alg != JwtAlgorithm::HS256 && alg != JwtAlgorithm::HS384 && alg != JwtAlgorithm::HS512) {
    return fail(JwtError::KeyMismatch);
  }
  if (alg != kAllAlgorithms[header.alg % 3U]) {
    return fail(JwtError::InvalidSignature);
  }
  if (claims.notObject || !IsStringOrAbsent(header.kid) || !IsStringOrAbsent(header.typ) ||
      !IsStringOrAbsent(claims.iss) || !IsStringOrAbsent(claims.sub) || !IsStringOrAbsent(claims.jti) ||
      !IsNumberOrAbsent(claims.exp) || !IsNumberOrAbsent(claims.nbf) || !IsNumberOrAbsent(claims.iat)) {
    return fail(JwtError::Malformed);
  }
  ret.alg = alg;
  const auto textOf = [](const Claim& claim) { return claim.kind == 1 ? claim.text : std::string(); };
  ret.kid = textOf(header.kid);
  ret.typ = textOf(header.typ);
  ret.iss = textOf(claims.iss);
  ret.sub = textOf(claims.sub);
  ret.jti = textOf(claims.jti);
  switch (claims.aud.kind) {
    case 0:
      break;
    case 1:
      ret.aud.push_back(claims.aud.text);
      break;
    case 3:
      ret.aud = claims.aud.items;
      break;
    default:
      return fail(JwtError::Malformed);
  }
  if (std::ranges::any_of(ret.aud, [](std::string_view aud) { return aud.contains('\0'); })) {
    return fail(JwtError::Malformed);
  }
  ret.exp = claims.exp.kind == 2 ? NumericDate(claims.exp, now) : 0;
  ret.nbf = claims.nbf.kind == 2 ? NumericDate(claims.nbf, now) : 0;
  ret.iat = claims.iat.kind == 2 ? NumericDate(claims.iat, now) : 0;

  const int64_t leeway = options.leeway.count();
  if (options.requireExpiration && ret.exp == 0) {
    return fail(JwtError::MissingExpiration);
  }
  if (options.validateExpiration && ret.exp != 0 && now - leeway > ret.exp) {
    return fail(JwtError::Expired);
  }
  if (options.validateNotBefore && ret.nbf != 0 && now + leeway < ret.nbf) {
    return fail(JwtError::NotYetValid);
  }
  if (!options.issuer.empty() && ret.iss != options.issuer) {
    return fail(JwtError::IssuerMismatch);
  }
  if (!options.subject.empty() && ret.sub != options.subject) {
    return fail(JwtError::SubjectMismatch);
  }
  if (!options.audience.empty() && std::ranges::find(ret.aud, options.audience) == ret.aud.end()) {
    return fail(JwtError::AudienceMismatch);
  }
  return ret;
}

void ExpectDecoded(const DecodedJwt& decoded, JwtError error, const ExpectedToken& expected,
                   std::string_view headerJson, std::string_view claimsJson) {
  ASSERT_EQ(error, expected.error) << ToString(error) << " instead of " << ToString(expected.error) << "\nheader "
                                   << headerJson << "\nclaims " << claimsJson;
  ASSERT_EQ(decoded.valid(), error == JwtError::None);
  if (!decoded.valid()) {
    return;
  }
  EXPECT_EQ(decoded.algorithm(), expected.alg);
  EXPECT_EQ(decoded.keyId(), expected.kid);
  EXPECT_EQ(decoded.type(), expected.typ);
  EXPECT_EQ(decoded.issuer(), expected.iss);
  EXPECT_EQ(decoded.subject(), expected.sub);
  EXPECT_EQ(decoded.jwtId(), expected.jti);
  std::vector<std::string> audiences;
  for (std::string_view aud : decoded.audiences()) {
    audiences.emplace_back(aud);
  }
  EXPECT_EQ(audiences, expected.aud);
  EXPECT_EQ(decoded.expiresAt(), expected.exp);
  EXPECT_EQ(decoded.notBefore(), expected.nbf);
  EXPECT_EQ(decoded.issuedAt(), expected.iat);
  EXPECT_EQ(decoded.headerJson(), headerJson);
  EXPECT_EQ(decoded.payloadJson(), claimsJson);
}

JwtVerifyOptions OptionsOf(const OptionsSpec& spec, const ClaimsSpec& claims) {
  JwtVerifyOptions options;
  options.requireExpiration = (spec.flags & 1U) != 0;
  options.validateExpiration = (spec.flags & 2U) != 0;
  options.validateNotBefore = (spec.flags & 4U) != 0;
  options.leeway = std::chrono::seconds(spec.leeway);
  options.clock = std::chrono::system_clock::time_point(std::chrono::seconds(spec.now));
  const auto expected = [&spec](const Claim& claim) -> std::string_view {
    return spec.expected.empty()
               ? std::string_view(claim.kind == 3 && !claim.items.empty() ? claim.items.back() : claim.text)
               : std::string_view(spec.expected);
  };
  if ((spec.flags & 8U) != 0) {
    options.issuer = expected(claims.iss);
  }
  if ((spec.flags & 16U) != 0) {
    options.audience = expected(claims.aud);
  }
  if ((spec.flags & 32U) != 0) {
    options.subject = expected(claims.sub);
  }
  if ((spec.flags & 64U) != 0) {
    for (std::size_t algPos = 0; algPos < std::size(kAllAlgorithms); ++algPos) {
      if ((spec.allowed & (1U << algPos)) != 0) {
        options.allowedAlgorithms.add(kAllAlgorithms[algPos]);
      }
    }
  }
  return options;
}

// ---- Fuzz tests

// A token signed with the HMAC key is decoded as RFC 7515 and RFC 7519 read it: its header parameters not understood
// ignored (but a critical one), its claims typed, its NumericDates truncated, then validated as the options ask. The
// same with the key in a JWK Set, selected by the "kid" of the header.
void Sanitize(Claim& claim) {
  claim.text = ValidUtf8(claim.text);
  for (std::string& item : claim.items) {
    item = ValidUtf8(item);
  }
}

void Sanitize(std::vector<std::pair<std::string, Claim>>& members) {
  for (auto& [name, value] : members) {
    name = ValidUtf8(name);
    Sanitize(value);
  }
}

void DecodesSignedTokensAsTheRfc(HeaderSpec header, ClaimsSpec claims, OptionsSpec optionsSpec) {
  for (Claim* pClaim : {&header.typ, &header.kid, &claims.iss, &claims.sub, &claims.aud, &claims.exp, &claims.nbf,
                        &claims.iat, &claims.jti}) {
    Sanitize(*pClaim);
  }
  Sanitize(header.extra);
  Sanitize(claims.extra);
  optionsSpec.expected = ValidUtf8(optionsSpec.expected);
  const Keys& keys = GetKeys();
  const JwtVerifyOptions options = OptionsOf(optionsSpec, claims);
  const std::string headerJson = HeaderJson(header, optionsSpec.now);
  const std::string claimsJson = ClaimsJson(claims, optionsSpec.now);
  std::string token = B64Url(headerJson).append(1, '.').append(B64Url(claimsJson));
  const std::string signature = HmacSha(header.alg % 3U, kHmacSecret, token);
  token.append(1, '.').append(B64Url(signature));

  JwtError error = JwtError::None;
  DecodedJwt decoded = Jwt::tryDecode(token, keys.hmac, options, error);
  ExpectDecoded(decoded, error, Expect(header, claims, options, false), headerJson, claimsJson);

  error = JwtError::None;
  decoded = keys.jwks.tryDecode(token, options, error);
  ExpectDecoded(decoded, error, Expect(header, claims, options, true), headerJson, claimsJson);
}

auto ClaimDomain() {
  return fuzztest::StructOf<Claim>(
      fuzztest::InRange<uint8_t>(0, 6), fuzztest::String().WithMaxSize(12),
      fuzztest::OneOf(fuzztest::InRange<int64_t>(-1000, 1000), fuzztest::Arbitrary<int64_t>()),
      fuzztest::InRange<uint8_t>(0, 5), fuzztest::VectorOf(fuzztest::String().WithMaxSize(8)).WithMaxSize(3),
      fuzztest::Arbitrary<bool>());
}

auto TimeClaimDomain() {
  return fuzztest::StructOf<Claim>(
      fuzztest::OneOf(fuzztest::Just<uint8_t>(0), fuzztest::Just<uint8_t>(2), fuzztest::InRange<uint8_t>(0, 6)),
      fuzztest::String().WithMaxSize(4),
      fuzztest::OneOf(fuzztest::InRange<int64_t>(-1000, 1000), fuzztest::Arbitrary<int64_t>()),
      fuzztest::OneOf(fuzztest::Just<uint8_t>(5), fuzztest::InRange<uint8_t>(0, 5)),
      fuzztest::VectorOf(fuzztest::String().WithMaxSize(4)).WithMaxSize(1), fuzztest::Arbitrary<bool>());
}

auto ExtraMembersDomain() {
  return fuzztest::VectorOf(fuzztest::PairOf(fuzztest::String().WithMaxSize(6), ClaimDomain())).WithMaxSize(3);
}

FUZZ_TEST(JwtFuzz, DecodesSignedTokensAsTheRfc)
    .WithDomains(
        fuzztest::StructOf<HeaderSpec>(fuzztest::OneOf(fuzztest::Just<uint8_t>(0), fuzztest::InRange<uint8_t>(0, 5)),
                                       fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint8_t>(),
                                       fuzztest::ElementOf<std::string>({"HS256", "hs256", "HS2560", "RS256", "none",
                                                                         "NONE", "", "ES512"}),
                                       ClaimDomain(), ClaimDomain(), fuzztest::Arbitrary<bool>(), ExtraMembersDomain()),
        fuzztest::StructOf<ClaimsSpec>(ClaimDomain(), ClaimDomain(), ClaimDomain(), TimeClaimDomain(),
                                       TimeClaimDomain(), TimeClaimDomain(), ClaimDomain(), ExtraMembersDomain(),
                                       fuzztest::Arbitrary<bool>()),
        fuzztest::StructOf<OptionsSpec>(fuzztest::Arbitrary<uint8_t>(), fuzztest::InRange<uint16_t>(0, 200),
                                        fuzztest::InRange<int64_t>(1, int64_t{1} << 32),
                                        fuzztest::Arbitrary<uint16_t>(), fuzztest::String().WithMaxSize(4)))
    .WithSeeds([] {
      const Claim absent{0, {}, 0, 0, {}, false};
      const auto str = [](std::string text) { return Claim{1, std::move(text), 0, 0, {}, false}; };
      const auto num = [](int64_t value, uint8_t form) { return Claim{2, {}, value, form, {}, false}; };
      const HeaderSpec plain{0, 0, 0, {}, str("JWT"), absent, false, {}};
      // Findings: a header parameter not understood (x5t of Microsoft Entra ID tokens), NumericDates beyond 64 bits.
      const HeaderSpec withX5t{0, 1, 0, {}, str("JWT"), str(std::string(kKid)), false, {{"x5t", str("abc")}}};
      const ClaimsSpec claims{str("iss"), str("sub"), Claim{3, {}, 0, 0, {"a", "b"}, true}, num(30, 5), num(-30, 5),
                              num(0, 5),  str("jti"), {{"name", str("Jane \xc3\xa9")}},     false};
      const ClaimsSpec hugeDates{absent, absent, absent, num(0, 3), num(0, 4), num(92233720368547758, 2),
                                 absent, {},     false};
      const OptionsSpec options{2 | 4 | 8 | 16, 10, 1700000000, 0, {}};
      return std::vector<std::tuple<HeaderSpec, ClaimsSpec, OptionsSpec>>{
          {plain, claims, options},
          {withX5t, claims, OptionsSpec{1 | 2 | 4 | 32 | 64, 0, 1700000000, 7, {}}},
          {plain, hugeDates, options},
          {HeaderSpec{1, 0, 3, {}, absent, absent, false, {}}, claims, options},
          {HeaderSpec{2, 0, 0, {}, absent, absent, false, {}}, claims, options},
          {HeaderSpec{0, 2, 0, {}, absent, num(1, 0), true, {}}, claims, options},
      };
    });

// A token of the library, of any algorithm, and the key that verifies it.
struct SignedToken {
  std::string token;
  const JwtKey* pKey;
  bool genuine;  // false: a forgery that no key may verify
};

struct SignedTokens {
  SignedTokens() {
    Keys& keys = GetKeys();
    const test::TestKey rsa = test::GenerateRsa();
    const test::TestKey ec256 = test::GenerateEc("P-256");
    const test::TestKey ec384 = test::GenerateEc("P-384");
    const test::TestKey ec521 = test::GenerateEc("P-521");
    const test::TestKey ed25519 = test::GenerateEd25519();
    static constexpr std::string_view kClaims = R"({"sub":"s","exp":4102444800})";
    const auto add = [this](const JwtKey& signingKey, JwtAlgorithm alg, const JwtKey& verifyingKey, bool genuine) {
      std::string token = Jwt::encode(kClaims, signingKey, alg);
      if (!token.empty()) {
        tokens.push_back({std::move(token), &verifyingKey, genuine});
      } else if (genuine) {
        std::abort();
      }
    };
    for (JwtAlgorithm alg : {JwtAlgorithm::HS256, JwtAlgorithm::HS384, JwtAlgorithm::HS512}) {
      add(keys.hmac, alg, keys.hmac, true);
    }
    const auto keep = [this](JwtKey key) -> const JwtKey& { return ownedKeys.emplace_back(std::move(key)); };
    ownedKeys.reserve(16);
    const JwtKey& rsaPrivate = keep(JwtKey::FromPem(rsa.privatePem));
    const JwtKey& rsaPublic = keep(JwtKey::FromPem(rsa.publicPem));
    for (JwtAlgorithm alg : {JwtAlgorithm::RS256, JwtAlgorithm::RS384, JwtAlgorithm::RS512, JwtAlgorithm::PS256,
                             JwtAlgorithm::PS384, JwtAlgorithm::PS512}) {
      add(rsaPrivate, alg, rsaPublic, true);
    }
    const JwtKey& ec256Private = keep(JwtKey::FromPem(ec256.privatePem));
    const JwtKey& ec256Public = keep(JwtKey::FromJwk(ec256.jwk));
    const JwtKey& ec384Private = keep(JwtKey::FromPem(ec384.privatePem));
    const JwtKey& ec384Public = keep(JwtKey::FromPem(ec384.publicPem));
    const JwtKey& ec521Private = keep(JwtKey::FromPem(ec521.privatePem));
    const JwtKey& ec521Public = keep(JwtKey::FromPem(ec521.publicPem));
    add(ec256Private, JwtAlgorithm::ES256, ec256Public, true);
    add(ec384Private, JwtAlgorithm::ES384, ec384Public, true);
    add(ec521Private, JwtAlgorithm::ES512, ec521Public, true);
    const JwtKey& edPrivate = keep(JwtKey::FromPem(ed25519.privatePem));
    const JwtKey& edPublic = keep(JwtKey::FromJwk(ed25519.jwk));
    add(edPrivate, JwtAlgorithm::EdDSA, edPublic, true);
    // Forgeries: an HMAC signature keyed by the public key (algorithm confusion), an algorithm of another curve
    // (RFC 7518 §3.4: ES256 is P-256 and SHA-256...).
    const JwtKey& publicPemSecret = keep(JwtKey::Hmac(rsa.publicPem));
    add(publicPemSecret, JwtAlgorithm::HS256, rsaPublic, false);
    const auto addOtherCurve = [this](const test::TestKey& key, std::string_view alg, const char* digest,
                                      std::size_t coordLen, const JwtKey& verifyingKey) {
      const std::string signingInput =
          B64Url(std::string(R"({"alg":")").append(alg).append(R"("})")).append(1, '.').append(B64Url(kClaims));
      tokens.push_back({signingInput + "." + B64Url(test::EcdsaSign(key.privatePem, digest, coordLen, signingInput)),
                        &verifyingKey, false});
    };
    addOtherCurve(ec256, "ES384", "SHA384", 48, ec256Public);
    addOtherCurve(ec256, "ES512", "SHA512", 66, ec256Public);
    addOtherCurve(ec384, "ES512", "SHA512", 66, ec384Public);
    for (const JwtKey* pKey : {&rsaPrivate, &ec256Private, &ec384Private, &ec521Private, &edPrivate}) {
      if (!*pKey) {
        std::abort();
      }
    }
  }

  std::vector<JwtKey> ownedKeys;
  std::vector<SignedToken> tokens;
};

const SignedTokens& GetSignedTokens() {
  static const SignedTokens signedTokens;
  return signedTokens;
}

// An edit of a token: a byte replaced, inserted or removed.
struct Edit {
  uint8_t kind;  // 0: replace, 1: insert, other: remove
  uint16_t pos;
  char byte;
};

// A token verifies only as signed: any other bytes, base64url padding or trailing bits included (RFC 7515 §2, §7.1),
// do not. A forgery never verifies.
void OnlyTheSignedTokenVerifies(uint8_t tokenIndex, const std::vector<Edit>& edits) {
  const std::vector<SignedToken>& tokens = GetSignedTokens().tokens;
  const SignedToken& signedToken = tokens[tokenIndex % tokens.size()];
  std::string token = signedToken.token;
  for (const Edit& edit : edits) {
    const std::size_t pos = token.empty() ? 0 : edit.pos % (token.size() + (edit.kind == 1 ? 1U : 0U));
    if (edit.kind == 0 && !token.empty()) {
      token[pos] = edit.byte;
    } else if (edit.kind == 1) {
      token.insert(token.begin() + static_cast<std::ptrdiff_t>(pos), edit.byte);
    } else if (!token.empty()) {
      token.erase(pos, 1);
    }
  }
  JwtVerifyOptions options;
  options.clock = std::chrono::system_clock::time_point(std::chrono::seconds(1700000000));
  JwtError error = JwtError::None;
  const DecodedJwt decoded = Jwt::tryDecode(token, *signedToken.pKey, options, error);
  EXPECT_EQ(decoded.valid(), signedToken.genuine && token == signedToken.token)
      << "token " << token << "\nsigned " << signedToken.token << "\n"
      << ToString(error);
  EXPECT_EQ(decoded.valid(), error == JwtError::None);
}

FUZZ_TEST(JwtFuzz, OnlyTheSignedTokenVerifies)
    .WithDomains(fuzztest::Arbitrary<uint8_t>(),
                 fuzztest::VectorOf(fuzztest::StructOf<Edit>(
                                        fuzztest::InRange<uint8_t>(0, 2),
                                        fuzztest::OneOf(fuzztest::Arbitrary<uint16_t>(),
                                                        fuzztest::InRange<uint16_t>(65000, 65535)),
                                        fuzztest::OneOf(fuzztest::ElementOf<char>({'=', 'A', 'B', 'Q', 'g', '-', '_',
                                                                                   '.', '+', '/', ' ', '\0', 'w'}),
                                                        fuzztest::Arbitrary<char>())))
                     .WithMaxSize(4))
    .WithSeeds([] {
      // Findings: the signature padded, and its last character with other unused trailing bits.
      static constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
      std::vector<std::tuple<uint8_t, std::vector<Edit>>> seeds;
      const std::vector<SignedToken>& tokens = GetSignedTokens().tokens;
      for (uint8_t tokenIndex = 0; tokenIndex < tokens.size(); ++tokenIndex) {
        const std::string& token = tokens[tokenIndex].token;
        const auto size = static_cast<uint16_t>(token.size());
        const std::size_t value = kAlphabet.find(token.back());
        seeds.emplace_back(tokenIndex, std::vector<Edit>{});
        seeds.emplace_back(tokenIndex, std::vector<Edit>{{1, size, '='}});
        seeds.emplace_back(tokenIndex, std::vector<Edit>{{0, static_cast<uint16_t>(size - 1U), kAlphabet[value ^ 1U]}});
      }
      return seeds;
    });

// Any token and any JWK Set give a consistent result.
void AnyTokenAndKeySet(const std::string& jwksJson, const std::string& token) {
  [[maybe_unused]] static const bool kSilenced = SilenceLogs();
  const Jwks jwks(jwksJson);
  JwtVerifyOptions options;
  options.clock = std::chrono::system_clock::time_point(std::chrono::seconds(1700000000));
  JwtError error = JwtError::None;
  const DecodedJwt decoded = jwks.tryDecode(token, options, error);
  EXPECT_EQ(decoded.valid(), error == JwtError::None);
  static_cast<void>(JwtKey::FromJwk(jwksJson));
}

FUZZ_TEST(JwtFuzz, AnyTokenAndKeySet)
    .WithDomains(fuzztest::String().WithDictionary(std::vector<std::string>{R"({"keys":[)",
                                                                            "]}",
                                                                            R"({"kty":"oct","k":"YWJj"})",
                                                                            R"("kty":)",
                                                                            R"("RSA")",
                                                                            R"("EC")",
                                                                            R"("OKP")",
                                                                            R"("crv":"P-256")",
                                                                            R"("crv":"Ed25519")",
                                                                            R"("kid":"k")",
                                                                            R"("n":"AQAB")",
                                                                            R"("e":"AQAB")",
                                                                            R"("x":")",
                                                                            R"("y":")",
                                                                            R"("k":")",
                                                                            ",",
                                                                            "{",
                                                                            "}",
                                                                            "[",
                                                                            "]",
                                                                            "\""}),
                 fuzztest::String().WithDictionary(std::vector<std::string>{
                     "eyJhbGciOiJIUzI1NiJ9", ".", "eyJzdWIiOiJzIn0", "eyJhbGciOiJub25lIn0", "=", "-", "_"}))
    .WithSeeds([] {
      return std::vector<std::tuple<std::string, std::string>>{
          {R"({"keys":[{"kty":"oct","kid":"k","k":"YWJj"}]})",
           "eyJhbGciOiJIUzI1NiIsImtpZCI6ImsifQ.eyJzdWIiOiJzIn0.c2ln"},
      };
    });

}  // namespace
}  // namespace aeronet
