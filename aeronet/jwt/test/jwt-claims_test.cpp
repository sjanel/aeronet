#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/jwt-algorithm.hpp"
#include "aeronet/jwt-error.hpp"
#include "aeronet/jwt-key.hpp"
#include "aeronet/jwt.hpp"

namespace aeronet {

namespace {
const JwtKey& Key() {
  static JwtKey key = JwtKey::Hmac("test-secret");
  return key;
}

std::string Sign(std::string_view claimsJson) { return Jwt::encode(claimsJson, Key(), JwtAlgorithm::HS256); }

// A reference clock at t=2000s so temporal cases are deterministic.
std::chrono::system_clock::time_point FixedNow() {
  return std::chrono::system_clock::time_point(std::chrono::seconds(2000));
}
}  // namespace

TEST(JwtClaims, ExpiredRejected) {
  std::string token = Sign(R"({"exp":1000})");
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  JwtError err = JwtError::None;
  EXPECT_FALSE(Jwt::tryDecode(token, Key(), opts, err).valid());
  EXPECT_EQ(err, JwtError::Expired);
}

TEST(JwtClaims, ExpiredWithinLeewayAccepted) {
  std::string token = Sign(R"({"exp":1000})");
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  opts.leeway = std::chrono::seconds(2000);  // 2000 - 1000 = 1000 <= leeway
  JwtError err = JwtError::None;
  EXPECT_TRUE(Jwt::tryDecode(token, Key(), opts, err).valid()) << ToString(err);
}

TEST(JwtClaims, NotYetValidRejected) {
  std::string token = Sign(R"({"nbf":5000})");
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  JwtError err = JwtError::None;
  EXPECT_FALSE(Jwt::tryDecode(token, Key(), opts, err).valid());
  EXPECT_EQ(err, JwtError::NotYetValid);
}

TEST(JwtClaims, NotBeforeWithinLeewayAccepted) {
  std::string token = Sign(R"({"nbf":5000})");
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  opts.leeway = std::chrono::seconds(4000);
  JwtError err = JwtError::None;
  EXPECT_TRUE(Jwt::tryDecode(token, Key(), opts, err).valid()) << ToString(err);
}

TEST(JwtClaims, RequireExpirationMissing) {
  std::string token = Sign(R"({"sub":"x"})");
  JwtVerifyOptions opts;
  opts.requireExpiration = true;
  JwtError err = JwtError::None;
  EXPECT_FALSE(Jwt::tryDecode(token, Key(), opts, err).valid());
  EXPECT_EQ(err, JwtError::MissingExpiration);
}

TEST(JwtClaims, ExpirationCheckDisabled) {
  std::string token = Sign(R"({"exp":1000})");
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  opts.validateExpiration = false;
  JwtError err = JwtError::None;
  EXPECT_TRUE(Jwt::tryDecode(token, Key(), opts, err).valid()) << ToString(err);
}

TEST(JwtClaims, IssuerMatch) {
  std::string token = Sign(R"({"iss":"https://issuer.example","exp":9999})");
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  opts.issuer = "https://issuer.example";
  JwtError err = JwtError::None;
  auto decoded = Jwt::tryDecode(token, Key(), opts, err);
  ASSERT_TRUE(decoded.valid()) << ToString(err);
  EXPECT_EQ(decoded.issuer(), "https://issuer.example");
}

TEST(JwtClaims, IssuerMismatchAndAbsent) {
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  opts.issuer = "expected";
  JwtError err = JwtError::None;
  EXPECT_FALSE(Jwt::tryDecode(Sign(R"({"iss":"other"})"), Key(), opts, err));
  EXPECT_EQ(err, JwtError::IssuerMismatch);
  EXPECT_FALSE(Jwt::tryDecode(Sign(R"({"sub":"x"})"), Key(), opts, err));
  EXPECT_EQ(err, JwtError::IssuerMismatch);
}

TEST(JwtClaims, SubjectMismatch) {
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  opts.subject = "user-1";
  JwtError err = JwtError::None;
  EXPECT_FALSE(Jwt::tryDecode(Sign(R"({"sub":"user-2"})"), Key(), opts, err));
  EXPECT_EQ(err, JwtError::SubjectMismatch);
  EXPECT_TRUE(Jwt::tryDecode(Sign(R"({"sub":"user-1"})"), Key(), opts, err));
}

TEST(JwtClaims, AudienceAsString) {
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  opts.audience = "api://default";
  JwtError err = JwtError::None;
  EXPECT_TRUE(Jwt::tryDecode(Sign(R"({"aud":"api://default"})"), Key(), opts, err));
  EXPECT_FALSE(Jwt::tryDecode(Sign(R"({"aud":"other"})"), Key(), opts, err));
  EXPECT_EQ(err, JwtError::AudienceMismatch);
}

TEST(JwtClaims, AudienceAsArray) {
  std::string token = Sign(R"({"aud":["one","api://default","three"]})");
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  opts.audience = "api://default";
  JwtError err = JwtError::None;
  auto decoded = Jwt::tryDecode(token, Key(), opts, err);
  ASSERT_TRUE(decoded.valid()) << ToString(err);
  EXPECT_EQ(decoded.audiences().size(), 3U);
  EXPECT_TRUE(decoded.hasAudience("one"));
  EXPECT_TRUE(decoded.hasAudience("three"));
  EXPECT_FALSE(decoded.hasAudience("missing"));
}

TEST(JwtClaims, TimeAccessors) {
  std::string token = Sign(R"({"exp":9999,"nbf":1500,"iat":1000})");
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  JwtError err = JwtError::None;
  auto decoded = Jwt::tryDecode(token, Key(), opts, err);
  ASSERT_TRUE(decoded.valid()) << ToString(err);
  EXPECT_EQ(decoded.expiresAt(), 9999);  // NumericDate (seconds since epoch), 0 == absent
  EXPECT_EQ(decoded.notBefore(), 1500);
  EXPECT_EQ(decoded.issuedAt(), 1000);
}

// A NumericDate beyond +-2^53 s saturates: a far exp does not expire, a far nbf is not reached.
TEST(JwtClaims, NumericDatesBeyondTheRangeSaturate) {
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  JwtError err = JwtError::None;
  auto decoded = Jwt::tryDecode(Sign(R"({"exp":1e300,"nbf":-1e300,"iat":9.3e18})"), Key(), opts, err);
  ASSERT_TRUE(decoded.valid()) << ToString(err);
  EXPECT_EQ(decoded.expiresAt(), static_cast<int64_t>(uint64_t{1} << 53U));
  EXPECT_EQ(decoded.notBefore(), -static_cast<int64_t>(uint64_t{1} << 53U));
  EXPECT_EQ(decoded.issuedAt(), static_cast<int64_t>(uint64_t{1} << 53U));
  decoded = Jwt::tryDecode(Sign(R"({"nbf":1e19})"), Key(), opts, err);
  EXPECT_FALSE(decoded.valid());
  EXPECT_EQ(err, JwtError::NotYetValid);
}

TEST(JwtClaims, CustomClaimsAvailableViaPayloadJson) {
  std::string_view claims = R"({"role":"admin","scopes":["read","write"]})";
  std::string token = Sign(claims);
  JwtVerifyOptions opts;
  opts.validateExpiration = false;
  JwtError err = JwtError::None;
  auto decoded = Jwt::tryDecode(token, Key(), opts, err);
  ASSERT_TRUE(decoded.valid()) << ToString(err);
  EXPECT_EQ(decoded.payloadJson(), claims);
}

TEST(JwtClaims, MalformedRegisteredClaimTypes) {
  JwtVerifyOptions opts;
  opts.validateExpiration = false;
  JwtError err = JwtError::None;
  EXPECT_FALSE(Jwt::tryDecode(Sign(R"({"exp":"soon"})"), Key(), opts, err).valid());
  EXPECT_EQ(err, JwtError::Malformed);
  EXPECT_FALSE(Jwt::tryDecode(Sign(R"({"iss":123})"), Key(), opts, err).valid());
  EXPECT_EQ(err, JwtError::Malformed);
  EXPECT_FALSE(Jwt::tryDecode(Sign(R"({"aud":123})"), Key(), opts, err).valid());
  EXPECT_EQ(err, JwtError::Malformed);
  EXPECT_FALSE(Jwt::tryDecode(Sign(R"({"aud":[1,2]})"), Key(), opts, err).valid());
  EXPECT_EQ(err, JwtError::Malformed);
}

// Each registered claim is type checked, and an audience cannot hold a NUL byte.
TEST(JwtClaims, MalformedRegisteredClaims) {
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  for (const std::string_view claims : {
           R"({"sub":[]})",
           R"({"jti":{}})",
           R"({"nbf":"1"})",
           R"({"iat":true})",
           R"({"exp":null})",
           R"({"aud":{}})",
           R"({"aud":["one",null]})",
           R"({"aud":"a\u0000b"})",
           R"({"aud":["one","a\u0000b"]})",
       }) {
    JwtError err = JwtError::None;
    EXPECT_FALSE(Jwt::tryDecode(Sign(claims), Key(), opts, err).valid()) << claims;
    EXPECT_EQ(err, JwtError::Malformed) << claims;
  }
}

// The claims of a token that fails a validation are not returned: it must not be used by mistake.
TEST(JwtClaims, FailedValidationReturnsNoClaims) {
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  JwtError err = JwtError::None;
  const DecodedJwt decoded = Jwt::tryDecode(
      Sign(R"({"iss":"i","sub":"s","jti":"j","aud":"a","exp":1000,"nbf":500,"iat":500})"), Key(), opts, err);
  EXPECT_EQ(err, JwtError::Expired);
  EXPECT_FALSE(decoded.valid());
  EXPECT_TRUE(decoded.type().empty());
  EXPECT_TRUE(decoded.issuer().empty());
  EXPECT_TRUE(decoded.subject().empty());
  EXPECT_TRUE(decoded.jwtId().empty());
  EXPECT_TRUE(decoded.audiences().empty());
  EXPECT_TRUE(decoded.headerJson().empty());
  EXPECT_EQ(decoded.expiresAt(), 0);
  EXPECT_EQ(decoded.notBefore(), 0);
  EXPECT_EQ(decoded.issuedAt(), 0);
}

// Every string of the header and of the claims at once, long and short: each accessor returns its own.
TEST(JwtClaims, AllRegisteredClaims) {
  const std::string subject(5000, 's');
  JwtVerifyOptions opts;
  opts.clock = FixedNow();
  opts.issuer = "https://issuer.example";
  opts.subject = subject;
  opts.audience = "two";
  opts.requireExpiration = true;
  const std::string claims = R"({"jti":"id-1","aud":["one","two"],"iss":"https://issuer.example","sub":")" + subject +
                             R"(","exp":2001,"nbf":2000,"iat":1999})";
  JwtError err = JwtError::Malformed;
  const DecodedJwt decoded = Jwt::tryDecode(Jwt::encode(claims, Key(), JwtAlgorithm::HS256, "key-1"), Key(), opts, err);
  ASSERT_TRUE(decoded.valid()) << ToString(err);
  EXPECT_EQ(err, JwtError::None);
  EXPECT_EQ(decoded.algorithm(), JwtAlgorithm::HS256);
  EXPECT_EQ(decoded.keyId(), "key-1");
  EXPECT_EQ(decoded.type(), "JWT");
  EXPECT_EQ(decoded.issuer(), "https://issuer.example");
  EXPECT_EQ(decoded.subject(), subject);
  EXPECT_EQ(decoded.jwtId(), "id-1");
  EXPECT_EQ(decoded.audiences().size(), 2U);
  EXPECT_EQ(decoded.expiresAt(), 2001);
  EXPECT_EQ(decoded.notBefore(), 2000);
  EXPECT_EQ(decoded.issuedAt(), 1999);
  EXPECT_EQ(decoded.payloadJson(), claims);
}

}  // namespace aeronet
