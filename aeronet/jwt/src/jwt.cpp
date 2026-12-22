#include "aeronet/jwt.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <glaze/json/generic.hpp>
#include <glaze/json/read.hpp>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/base64.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/jwt-algorithm-set.hpp"
#include "aeronet/jwt-algorithm.hpp"
#include "aeronet/jwt-error.hpp"
#include "aeronet/jwt-key.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/memory-utils.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

namespace {

// The members of a JOSE header that the decoder reads, as raw JSON values (empty when absent).
struct JwtJoseHeader {
  glz::raw_json_view alg;
  glz::raw_json_view typ;
  glz::raw_json_view kid;
  glz::raw_json_view crit;
};

}  // namespace

}  // namespace aeronet

template <>
struct glz::meta<aeronet::JwtJoseHeader> {
  using T = aeronet::JwtJoseHeader;
  static constexpr auto value = glz::object("alg", &T::alg, "typ", &T::typ, "kid", &T::kid, "crit", &T::crit);
};

namespace aeronet {

namespace {

// Read an optional string member (absent leaves `out` empty). Returns false, with `out` empty, when present but not a
// string.
[[nodiscard]] bool ReadOptionalJsonString(const glz::raw_json_view& raw, std::string& out) {
  if (!raw.str.empty() && glz::read<glz::opts{.null_terminated = false}>(out, raw.str)) {
    out.clear();
    return false;
  }
  return true;
}

// Append base64url(src) to dst (single resize, no intermediate allocation, and resize_and_overwrite
// skips zero-initialising the freshly grown bytes that B64UrlEncode overwrites anyway).
void AppendB64Url(std::string& dst, const char* pSrc, std::size_t srcLen) {
  const auto base = dst.size();
  const auto encLen = B64UrlEncodedLen(srcLen);
  dst.resize_and_overwrite(base + encLen, [pSrc, srcLen, base](char* buf, std::size_t newSize) {
    B64UrlEncode(std::string_view(pSrc, srcLen), buf + base);
    return newSize;
  });
}

constexpr std::size_t ComputeJsonStringSize(std::string_view str) {
  std::size_t size = 2;  // quotes
  for (char ch : str) {
    switch (ch) {
      case '"':
        [[fallthrough]];
      case '\\':
        [[fallthrough]];
      case '\n':
        [[fallthrough]];
      case '\r':
        [[fallthrough]];
      case '\t':
        size += 2;
        break;
      default:
        if (static_cast<unsigned char>(ch) < 0x20) {
          size += 6;  // \u00XX
        } else {
          ++size;
        }
    }
  }
  return size;
}

constexpr std::string_view kQuoteEsc = "\\\"";
constexpr std::string_view kBackslashEsc = "\\\\";
constexpr std::string_view kNewlineEsc = "\\n";
constexpr std::string_view kCarriageReturnEsc = "\\r";
constexpr std::string_view kTabEsc = "\\t";

// Append a quoted, minimally-escaped JSON string. Only the JOSE "kid" we emit flows through here.
char* AppendJsonString(std::string_view str, char* pInsertPtr) {
  *pInsertPtr++ = '"';
  for (char ch : str) {
    switch (ch) {
      case '"':
        pInsertPtr = AppendFixed<kQuoteEsc>(pInsertPtr);
        break;
      case '\\':
        pInsertPtr = AppendFixed<kBackslashEsc>(pInsertPtr);
        break;
      case '\n':
        pInsertPtr = AppendFixed<kNewlineEsc>(pInsertPtr);
        break;
      case '\r':
        pInsertPtr = AppendFixed<kCarriageReturnEsc>(pInsertPtr);
        break;
      case '\t':
        pInsertPtr = AppendFixed<kTabEsc>(pInsertPtr);
        break;
      default:
        if (static_cast<unsigned char>(ch) < 0x20) {
          static constexpr char kHex[] = "0123456789abcdef";
          const char esc[]{
              '\\',
              'u',
              '0',
              '0',
              kHex[static_cast<uint8_t>(static_cast<uint8_t>(ch) >> 4U) & 0xFU],
              kHex[static_cast<uint8_t>(ch) & 0xFU],
          };
          pInsertPtr = Append(esc, sizeof(esc), pInsertPtr);
        } else {
          *pInsertPtr++ = ch;
        }
    }
  }
  *pInsertPtr++ = '"';
  return pInsertPtr;
}

// Decode a base64url segment into `out` (RawChars or RawChars32). The JWT segments are always small,
// so RawChars32 is enough for the stored header/payload.
template <class Buf>
[[nodiscard]] bool DecodeSegment(std::string_view b64, Buf& out) {
  assert(out.empty());
  out.reserve(B64UrlMaxDecodedLen(b64.size()));
  std::size_t outLen = B64UrlDecode(b64, out.data());
  if (outLen + 1UL == 0) {
    return false;
  }
  out.setSize(static_cast<Buf::size_type>(outLen));
  return true;
}

// The segments of a compact JWS serialization, as views into the token.
struct CompactJws {
  std::string_view header;
  std::string_view payload;
  std::string_view signature;
  std::string_view signingInput;  // "header.payload"
};

// Split `token` into its segments. Returns false unless there are exactly three of them (a JWE, unsupported, has five).
[[nodiscard]] inline bool SplitCompactJws(std::string_view token, CompactJws& jws) {
  const auto firstDot = token.find('.');
  if (firstDot == std::string_view::npos) {
    return false;
  }
  const auto secondDot = token.find('.', firstDot + 1);
  if (secondDot == std::string_view::npos || token.find('.', secondDot + 1) != std::string_view::npos) {
    return false;
  }
  jws.header = token.substr(0, firstDot);
  jws.payload = token.substr(firstDot + 1, secondDot - firstDot - 1);
  jws.signature = token.substr(secondDot + 1);
  jws.signingInput = token.substr(0, secondDot);
  return true;
}

// A decoded JOSE header.
struct ParsedHeader {
  RawChars32 json;
  std::string kid;  // empty when absent or not a string
  std::string typ;  // empty when absent or not a string
  JwtAlgorithm alg{};
  // False when "kid" or "typ" is not a string: the token is malformed, which is only reported once its signature is
  // verified (a KeyMismatch or an InvalidSignature comes first).
  bool wellTyped{};
};

// Decode the JOSE header and check that its algorithm is supported and allowed.
[[nodiscard]] inline JwtError ParseAndCheckHeader(std::string_view headerB64, JwtAlgorithmSet allowedAlgorithms,
                                                  ParsedHeader& header) {
  JwtJoseHeader members;
  // Our decoded buffers are not null-terminated, so tell glaze to honour the end pointer strictly
  // (the default assumes a '\0' sentinel and would over-read, e.g. on a trailing bare number).
  // The header parameters not understood are ignored (RFC 7515 §4), unless named by "crit".
  if (!DecodeSegment(headerB64, header.json) ||
      glz::read<glz::opts{.null_terminated = false, .error_on_unknown_keys = false}>(members, header.json)) {
    return JwtError::Malformed;
  }
  if (!members.crit.str.empty()) {
    // We implement no header-parameter extensions, so any "crit" we cannot satisfy → reject.
    return JwtError::Malformed;
  }
  std::string algName;
  if (!ReadOptionalJsonString(members.alg, algName) || !FromString(algName, header.alg)) {
    return JwtError::UnsupportedAlg;  // absent, not a string, unknown or the unsecured "none"
  }
  if (!allowedAlgorithms.empty() && !allowedAlgorithms.contains(header.alg)) {
    return JwtError::AlgNotAllowed;
  }
  header.wellTyped = ReadOptionalJsonString(members.kid, header.kid) && ReadOptionalJsonString(members.typ, header.typ);
  return JwtError::None;
}

// The registered claims of a payload (RFC 7519 §4.1): an absent one is empty, or 0 for a NumericDate.
// The string views point into the parsed payload.
struct RegisteredClaims {
  std::string_view issuer;
  std::string_view subject;
  std::string_view jwtId;
  DecodedJwt::Audiences audiences;
  int64_t exp{};
  int64_t nbf{};
  int64_t iat{};
};

// The value of the member `key` of a JSON object, nullptr when absent.
[[nodiscard]] const glz::generic* FindMember(const glz::generic& obj, std::string_view key) {
  const auto& members = obj.get_object();
  const auto it = members.find(key);
  return it == members.end() ? nullptr : &it->second;
}

// Read an optional string member (absent leaves `out` empty). Returns false (malformed) when present but not a string.
[[nodiscard]] bool ReadString(const glz::generic& obj, std::string_view key, std::string_view& out) {
  const glz::generic* pNode = FindMember(obj, key);
  if (pNode == nullptr) {
    return true;
  }
  if (!pNode->is_string()) {
    return false;
  }
  out = pNode->get_string();
  return true;
}

// The bound of a NumericDate: the integers that a double holds exactly (2^53 s, beyond 285 million years).
constexpr double kMaxNumericDate = 9007199254740992.0;

// Read an optional NumericDate (seconds since epoch, truncated; absent leaves `out` at 0), saturated at
// +-kMaxNumericDate. Present-but-not-a-number is malformed.
[[nodiscard]] bool ReadTime(const glz::generic& obj, std::string_view key, int64_t& out) {
  const glz::generic* pNode = FindMember(obj, key);
  if (pNode == nullptr) {
    return true;
  }
  if (!pNode->is_number()) {
    return false;
  }
  const double value = std::clamp(pNode->get<double>(), -kMaxNumericDate, kMaxNumericDate);
  out = static_cast<int64_t>(value);
  return true;
}

// Append an audience to the list, rejecting the pathological case of a NUL byte (the list separator)
// embedded in the value.
[[nodiscard]] bool AppendAudience(DecodedJwt::Audiences& aud, std::string_view value) {
  if (value.contains('\0')) {
    return false;
  }
  aud.append(value);
  return true;
}

// Read the optional "aud" member, a string or an array of strings. Returns false when malformed.
[[nodiscard]] bool ReadAudiences(const glz::generic& obj, DecodedJwt::Audiences& aud) {
  const glz::generic* pNode = FindMember(obj, "aud");
  if (pNode == nullptr) {
    return true;
  }
  if (pNode->is_string()) {
    return AppendAudience(aud, pNode->get_string());
  }
  if (!pNode->is_array()) {
    return false;
  }
  for (const auto& el : pNode->get_array()) {
    if (!el.is_string() || !AppendAudience(aud, el.get_string())) {
      return false;
    }
  }
  return true;
}

// Read the registered claims of `payload`, a JSON object that must outlive `claims`. Returns false when one of them is
// malformed.
[[nodiscard]] inline bool ExtractClaims(const glz::generic& payload, RegisteredClaims& claims) {
  return ReadString(payload, "iss", claims.issuer) && ReadString(payload, "sub", claims.subject) &&
         ReadString(payload, "jti", claims.jwtId) && ReadTime(payload, "exp", claims.exp) &&
         ReadTime(payload, "nbf", claims.nbf) && ReadTime(payload, "iat", claims.iat) &&
         ReadAudiences(payload, claims.audiences);
}

// Apply the checks that `options` enables.
[[nodiscard]] inline JwtError ValidateRegisteredClaims(const RegisteredClaims& claims,
                                                       const JwtVerifyOptions& options) {
  const auto nowTp = options.clock.time_since_epoch().count() == 0 ? std::chrono::system_clock::now() : options.clock;
  const auto nowSecs = std::chrono::duration_cast<std::chrono::seconds>(nowTp.time_since_epoch()).count();
  const auto leeway = options.leeway.count();

  if (options.requireExpiration && claims.exp == 0) {
    return JwtError::MissingExpiration;
  }
  if (options.validateExpiration && claims.exp != 0 && nowSecs > claims.exp + leeway) {
    return JwtError::Expired;
  }
  if (options.validateNotBefore && claims.nbf != 0 && nowSecs + leeway < claims.nbf) {
    return JwtError::NotYetValid;
  }
  if (!options.issuer.empty() && claims.issuer != options.issuer) {
    return JwtError::IssuerMismatch;
  }
  if (!options.subject.empty() && claims.subject != options.subject) {
    return JwtError::SubjectMismatch;
  }
  if (!options.audience.empty() && !claims.audiences.contains(options.audience)) {
    return JwtError::AudienceMismatch;
  }
  return JwtError::None;
}

}  // namespace

std::string Jwt::encode(std::string_view claimsJson, const JwtKey& key, JwtAlgorithm alg, std::string_view keyId) {
  // Built in place: the compact serialization is the returned string, so there is no final copy.
  std::string token;
  if (!key.valid() || !key.matchesFamily(alg)) {
    log::warn("JWT: cannot encode, key incompatible with algorithm {}", ToString(alg));
    return token;
  }

  // Build the JOSE header JSON: {"alg":"<alg>","typ":"JWT"[,"kid":"<kid>"]}.

  static constexpr std::string_view kAlg = R"({"alg":")";
  const auto algStr = ToString(alg);
  static constexpr std::string_view kType = R"(","typ":"JWT")";
  static constexpr std::string_view kKid = R"(,"kid":)";
  const auto jsonStrSize = ComputeJsonStringSize(keyId);

  RawChars buf(kAlg.size() + algStr.size() + kType.size() + (keyId.empty() ? 0U : (kKid.size() + jsonStrSize)) + 1U);
  char* pData = buf.data();

  pData = AppendFixed<kAlg>(pData);

  pData = Append(algStr, pData);

  pData = AppendFixed<kType>(pData);

  if (!keyId.empty()) {
    pData = AppendFixed<kKid>(pData);
    pData = AppendJsonString(keyId, pData);
  }
  *pData++ = '}';
  buf.setEnd(pData);

  // Reserve the "header.payload" signing input in a single allocation (the signature, whose size we
  // only know after signing, is appended afterwards).
  token.reserve(B64UrlEncodedLen(buf.size()) + 1U + B64UrlEncodedLen(claimsJson.size()) + 1U);
  AppendB64Url(token, buf.data(), buf.size());
  token.push_back('.');
  AppendB64Url(token, claimsJson.data(), claimsJson.size());

  buf.clear();
  if (!key.sign(alg, token, buf)) {
    log::warn("JWT: signing failed for algorithm {}", ToString(alg));
    token.clear();
    return token;
  }
  token.push_back('.');
  AppendB64Url(token, buf.data(), buf.size());
  return token;
}

DecodedJwt Jwt::tryDecode(std::string_view token, const JwtKey& key, const JwtVerifyOptions& options, JwtError& err) {
  // The verifying key is fixed: the resolver ignores the header "kid" and hands back `key` itself
  // (validity / family are checked inside tryDecodeImpl, exactly as before).
  return tryDecodeImpl(
      token, [](std::string_view, const void* ctx) { return static_cast<const JwtKey*>(ctx); }, &key, options, err);
}

DecodedJwt Jwt::tryDecodeImpl(std::string_view token, KeyResolver resolveKey, const void* ctx,
                              const JwtVerifyOptions& options, JwtError& err) {
  // Only filled once every check has passed: on failure it is returned empty, so that valid() is false.
  DecodedJwt out;

  CompactJws jws;
  if (!SplitCompactJws(token, jws)) {
    err = JwtError::Malformed;
    return out;
  }

  ParsedHeader header;
  err = ParseAndCheckHeader(jws.header, options.allowedAlgorithms, header);
  if (err != JwtError::None) {
    return out;
  }

  // Select the verifying key now that the algorithm is known, from the JOSE header "kid" (absent → empty).
  // nullptr / an invalid / wrong-family key all → KeyMismatch.
  const JwtKey* pKey = resolveKey(header.kid, ctx);
  if (pKey == nullptr || !pKey->valid() || !pKey->matchesFamily(header.alg)) {
    err = JwtError::KeyMismatch;
    return out;
  }

  // The signature is verified before any claim is parsed.
  RawChars signature;
  if (!DecodeSegment(jws.signature, signature)) {
    err = JwtError::Malformed;
    return out;
  }
  if (!pKey->verify(header.alg, jws.signingInput, signature)) {
    err = JwtError::InvalidSignature;
    return out;
  }

  RawChars32 payloadJson;
  glz::generic payload;
  RegisteredClaims claims;
  if (!header.wellTyped || !DecodeSegment(jws.payload, payloadJson) ||
      glz::read<glz::opts{.null_terminated = false}>(payload, payloadJson) || !payload.is_object() ||
      !ExtractClaims(payload, claims)) {
    err = JwtError::Malformed;
    return out;
  }
  err = ValidateRegisteredClaims(claims, options);
  if (err != JwtError::None) {
    return out;
  }

  // A single allocation, in the order of the DecodedJwt indices: kKeyId, kType, kIssuer, kSubject, kJwtId.
  out._claims = {header.kid, header.typ, claims.issuer, claims.subject, claims.jwtId};
  out._aud = std::move(claims.audiences);
  out._headerJson = std::move(header.json);
  out._payloadJson = std::move(payloadJson);
  out._exp = claims.exp;
  out._nbf = claims.nbf;
  out._iat = claims.iat;
  out._alg = header.alg;
  return out;
}

}  // namespace aeronet
