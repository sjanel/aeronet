#include <gtest/gtest.h>
#include <openssl/err.h>

#include <cstddef>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/base64.hpp"
#include "aeronet/jwks.hpp"
#include "aeronet/jwt-algorithm.hpp"
#include "aeronet/jwt-error.hpp"
#include "aeronet/jwt-key.hpp"
#include "aeronet/jwt.hpp"
#include "aeronet/sys-test-support.hpp"
#include "jwt-test-keys.hpp"

namespace aeronet {

namespace {
std::string B64Url(std::string_view in) {
  std::string out(B64UrlEncodedLen(in.size()), '\0');
  B64UrlEncode(in, out.data());
  return out;
}

std::string OctJwk(std::string_view kid, std::string_view secret) {
  return std::string(R"({"kty":"oct","kid":")") + std::string(kid) + R"(","k":")" + B64Url(secret) + R"("})";
}

JwtVerifyOptions NoTemporal() {
  JwtVerifyOptions options;
  options.validateExpiration = false;
  options.validateNotBefore = false;
  return options;
}
}  // namespace

TEST(JwtKey, SelfMoveAssignmentOperatorDoesNothing) {
  JwtKey key = JwtKey::Hmac("secret");
  JwtKey& ref = key;
  ref = std::move(key);
  EXPECT_EQ(&key, &ref);
  EXPECT_TRUE(key.valid());
}

// The leak detector of ASAN checks that the replaced asymmetric key is freed.
TEST(JwtKey, MoveAssignmentReplacesAsymmetricKey) {
  test::TestKey rsa = test::GenerateRsa();
  test::TestKey ec = test::GenerateEc("P-256");
  test::TestKey ed = test::GenerateEd25519();
  std::string token = Jwt::encode(R"({"sub":"x"})", JwtKey::FromPem(ed.privatePem), JwtAlgorithm::EdDSA);

  JwtKey key = JwtKey::FromPem(rsa.privatePem);
  ASSERT_TRUE(key.valid());
  key = JwtKey::FromJwk(ec.jwk);
  ASSERT_TRUE(key.valid());
  key = JwtKey::FromJwk(ed.jwk);
  JwtError err = JwtError::None;
  EXPECT_TRUE(Jwt::tryDecode(token, key, NoTemporal(), err).valid()) << ToString(err);

  // By a key without EVP_PKEY.
  key = JwtKey::Hmac("secret");
  EXPECT_TRUE(key.valid());
  EXPECT_FALSE(Jwt::tryDecode(token, key, NoTemporal(), err).valid());
  EXPECT_EQ(err, JwtError::KeyMismatch);
}

#if AERONET_WANT_MALLOC_OVERRIDES
// glibc without sanitizer: the next allocation of the same size gets the block just freed, with its first 16 bytes
// overwritten.
namespace {
constexpr std::string_view kScrubbedSecret = "0123456789abcdefSECRET-0123456789-abcdefghijklmnopqrstuvwxyz-END";

bool LastFreedBlockHoldsSecret() {
  // Through a volatile pointer, for the compiler not to assume that the content is indeterminate.
  void* (*volatile allocate)(std::size_t) = &std::malloc;
  void* pBlock = allocate(kScrubbedSecret.size());
  const bool ret = std::string_view(static_cast<const char*>(pBlock), kScrubbedSecret.size())
                       .contains(kScrubbedSecret.substr(16, 32));
  std::free(pBlock);
  return ret;
}
}  // namespace

TEST(JwtKey, MoveAssignmentScrubsHmacSecret) {
  JwtKey key = JwtKey::Hmac(kScrubbedSecret);
  key = JwtKey();
  EXPECT_FALSE(LastFreedBlockHoldsSecret());
}

TEST(JwtKey, DestructorScrubsHmacSecret) {
  {
    const JwtKey key = JwtKey::Hmac(kScrubbedSecret);
  }
  EXPECT_FALSE(LastFreedBlockHoldsSecret());
}

TEST(JwtKey, InvalidOctJwkScrubsDecodedPart) {
  std::string jwk = OctJwk("k1", kScrubbedSecret);
  jwk[jwk.size() - 3] = '@';  // last character of "k"
  EXPECT_FALSE(JwtKey::FromJwk(jwk).valid());
  EXPECT_FALSE(LastFreedBlockHoldsSecret());
}
#endif

TEST(Jwk, OctRoundTrip) {
  const std::string_view secret = "shared-hmac-secret-material";
  std::string token = Jwt::encode(R"({"sub":"x"})", JwtKey::Hmac(secret), JwtAlgorithm::HS256);
  JwtKey key = JwtKey::FromJwk(OctJwk("k1", secret));
  EXPECT_EQ(key.keyId(), "k1");
  JwtError err = JwtError::None;
  EXPECT_TRUE(Jwt::tryDecode(token, key, NoTemporal(), err).valid()) << ToString(err);
}

TEST(Jwk, RsaPublicFromJwk) {
  test::TestKey rsa = test::GenerateRsa();
  std::string token = Jwt::encode(R"({"sub":"x"})", JwtKey::FromPem(rsa.privatePem), JwtAlgorithm::RS256);
  JwtError err = JwtError::None;
  EXPECT_TRUE(Jwt::tryDecode(token, JwtKey::FromJwk(rsa.jwk), NoTemporal(), err).valid()) << ToString(err);
}

TEST(Jwk, EcPublicFromJwk) {
  for (const char* curve : {"P-256", "P-384", "P-521"}) {
    test::TestKey ec = test::GenerateEc(curve);
    JwtAlgorithm alg;
    if (std::string_view(curve) == "P-256") {
      alg = JwtAlgorithm::ES256;
    } else if (std::string_view(curve) == "P-384") {
      alg = JwtAlgorithm::ES384;
    } else {
      alg = JwtAlgorithm::ES512;
    }
    std::string token = Jwt::encode(R"({"sub":"x"})", JwtKey::FromPem(ec.privatePem), alg);
    JwtError err = JwtError::None;
    EXPECT_TRUE(Jwt::tryDecode(token, JwtKey::FromJwk(ec.jwk), NoTemporal(), err).valid())
        << ToString(err) << " " << curve;
  }
}

TEST(Jwk, OkpEd25519FromJwk) {
  test::TestKey ed = test::GenerateEd25519();
  std::string token = Jwt::encode(R"({"sub":"x"})", JwtKey::FromPem(ed.privatePem), JwtAlgorithm::EdDSA);
  JwtError err = JwtError::None;
  EXPECT_TRUE(Jwt::tryDecode(token, JwtKey::FromJwk(ed.jwk), NoTemporal(), err).valid()) << ToString(err);
}

TEST(Jwk, KidOfEveryKeyType) {
  for (const test::TestKey& testKey : {test::GenerateRsa(), test::GenerateEc("P-256"), test::GenerateEc("P-384"),
                                       test::GenerateEc("P-521"), test::GenerateEd25519()}) {
    const JwtKey key = JwtKey::FromJwk(testKey.jwk);
    EXPECT_TRUE(key.valid()) << testKey.jwk;
    EXPECT_EQ(key.keyId(), "test-kid") << testKey.jwk;
  }
}

TEST(Jwk, InvalidKeyHasNoKid) {
  for (std::string_view jwk : {
           R"({"kty":"oct","kid":"k1","k":"@@@"})",
           R"({"kty":"RSA","kid":"k1","n":"@@@","e":"AQAB"})",
           R"({"kty":"EC","kid":"k1","crv":"P-999","x":"AA","y":"AA"})",
           R"({"kty":"OKP","kid":"k1","crv":"Ed25519","x":"AA"})",
           R"({"kty":"FOO","kid":"k1"})",
       }) {
    const JwtKey key = JwtKey::FromJwk(jwk);
    EXPECT_FALSE(key.valid()) << jwk;
    EXPECT_TRUE(key.keyId().empty()) << jwk;
  }
}

TEST(Jwk, FactoryErrorsReturnInvalid) {
  EXPECT_FALSE(JwtKey::FromJwk("not json").valid());
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"FOO"})").valid());
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"oct","k":""})").valid());
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"EC","crv":"P-999","x":"AA","y":"AA"})").valid());
  // Valid curve but a coordinate of the wrong byte length.
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"EC","crv":"P-256","x":"AA","y":"AA"})").valid());
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"OKP","crv":"X25519","x":"AA"})").valid());
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"oct","k":"@@@"})").valid());
  // Invalid base64url inside the RSA / EC coordinate fields.
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"RSA","n":"@@@","e":"AQAB"})").valid());
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"RSA","n":"AQAB","e":"@@@"})").valid());
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"EC","crv":"P-256","x":"@@@","y":"AA"})").valid());
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"OKP","crv":"Ed25519","x":"@@@"})").valid());
  // Correct coordinate lengths, but (0,0) is not a point on P-256 → key build fails.
  const std::string zero32(43, 'A');  // 43 base64url 'A's decode to 32 zero bytes
  // A x coordinate of the right length, but not y.
  EXPECT_FALSE(JwtKey::FromJwk(std::string(R"({"kty":"EC","crv":"P-256","x":")") + zero32 + R"(","y":"AA"})").valid());
  EXPECT_FALSE(
      JwtKey::FromJwk(std::string(R"({"kty":"EC","crv":"P-256","x":")") + zero32 + R"(","y":")" + zero32 + R"("})")
          .valid());
  // OKP with a raw public key of the wrong length for Ed25519.
  EXPECT_FALSE(JwtKey::FromJwk(R"({"kty":"OKP","crv":"Ed25519","x":"AA"})").valid());
}

#if AERONET_WANT_MALLOC_OVERRIDES
TEST(Jwk, EveryAllocationFailureOfAPublicKeyIsReported) {
  for (const test::TestKey& testKey : {test::GenerateRsa(), test::GenerateEc("P-256")}) {
    // Lazy global initialization of OpenSSL (it would stay failed for the whole process).
    ASSERT_TRUE(JwtKey::FromJwk(testKey.jwk).valid());

    // Fails the first allocation, then the second one, and so on until the key is built without failure.
    int nbInvalidKeys = 0;
    for (int nbSuccessfulAllocs = 0;; ++nbSuccessfulAllocs) {
      test::FailNextMalloc(nbSuccessfulAllocs, 1);
      bool valid = false;
      bool thrown = false;
      try {
        valid = JwtKey::FromJwk(testKey.jwk).valid();
      } catch (const std::bad_alloc&) {
        thrown = true;  // a buffer of aeronet
      }
      const bool failureInjected = __atomic_load_n(&test::g_malloc_failure_counter, __ATOMIC_RELAXED) == 0;
      test::ResetToSysMalloc();
      ASSERT_EQ(::ERR_peek_error(), 0U) << nbSuccessfulAllocs;
      if (!failureInjected) {
        EXPECT_TRUE(valid);
        break;
      }
      nbInvalidKeys += static_cast<int>(!valid && !thrown);
    }
    EXPECT_GT(nbInvalidKeys, 0);
  }
}
#endif

TEST(Jwks, ParseFindAndSize) {
  std::string doc = std::string(R"({"keys":[)") + OctJwk("k1", "secret-one") + "," + OctJwk("k2", "secret-two") +
                    R"(,{"kty":"UNSUPPORTED"}]})";
  Jwks set(doc);
  EXPECT_EQ(set.size(), 2U);  // the unsupported key was skipped
  EXPECT_FALSE(set.empty());
  EXPECT_NE(set.find("k1"), nullptr);
  EXPECT_NE(set.find("k2"), nullptr);
  EXPECT_EQ(set.find("missing"), nullptr);
}

TEST(Jwks, DecodeSelectsByKid) {
  std::string doc = std::string(R"({"keys":[)") + OctJwk("k1", "secret-one") + "," + OctJwk("k2", "secret-two") + "]}";
  Jwks set(doc);
  std::string token = Jwt::encode(R"({"sub":"x"})", JwtKey::Hmac("secret-two"), JwtAlgorithm::HS256, "k2");
  JwtError err = JwtError::None;
  auto decoded = set.tryDecode(token, NoTemporal(), err);
  ASSERT_TRUE(decoded.valid()) << ToString(err);
  EXPECT_EQ(decoded.subject(), "x");
}

TEST(Jwks, UnknownKidIsMismatch) {
  Jwks set(std::string(R"({"keys":[)") + OctJwk("k1", "s1") + "]}");
  std::string token = Jwt::encode("{}", JwtKey::Hmac("s1"), JwtAlgorithm::HS256, "other-kid");
  JwtError err = JwtError::None;
  EXPECT_FALSE(set.tryDecode(token, NoTemporal(), err).valid());
  EXPECT_EQ(err, JwtError::KeyMismatch);
}

TEST(Jwks, NoKidSingleKeyUsed) {
  Jwks set(std::string(R"({"keys":[)") + OctJwk("k1", "s1") + "]}");
  std::string token = Jwt::encode("{}", JwtKey::Hmac("s1"), JwtAlgorithm::HS256);  // no kid in header
  JwtError err = JwtError::None;
  EXPECT_TRUE(set.tryDecode(token, NoTemporal(), err).valid()) << ToString(err);
}

TEST(Jwks, NoKidMultipleKeysAmbiguous) {
  Jwks set(std::string(R"({"keys":[)") + OctJwk("k1", "s1") + "," + OctJwk("k2", "s2") + "]}");
  std::string token = Jwt::encode("{}", JwtKey::Hmac("s1"), JwtAlgorithm::HS256);  // no kid
  JwtError err = JwtError::None;
  EXPECT_FALSE(set.tryDecode(token, NoTemporal(), err).valid());
  EXPECT_EQ(err, JwtError::KeyMismatch);
}

TEST(Jwks, MalformedDocumentYieldsEmptySet) {
  EXPECT_TRUE(Jwks("not json").empty());
  EXPECT_TRUE(Jwks(R"({"nokeys":1})").empty());
  EXPECT_TRUE(Jwks(R"({"keys":"notarray"})").empty());
}

TEST(Jwks, DecodeMalformedTokenShape) {
  Jwks set(std::string(R"({"keys":[)") + OctJwk("k1", "s1") + "]}");
  JwtError err = JwtError::None;
  EXPECT_FALSE(set.tryDecode("nodots", NoTemporal(), err).valid());
  EXPECT_EQ(err, JwtError::Malformed);
  EXPECT_FALSE(set.tryDecode("@@@.payload.sig", NoTemporal(), err).valid());
  EXPECT_EQ(err, JwtError::Malformed);
  // Header decodes as valid base64url + JSON, but is not an object.
  EXPECT_FALSE(set.tryDecode(B64Url("42") + ".e30.x", NoTemporal(), err).valid());
  EXPECT_EQ(err, JwtError::Malformed);
}

}  // namespace aeronet
