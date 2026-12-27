#include "aeronet/tls-ticket-key-store.hpp"

#ifdef AERONET_POSIX
#include <dlfcn.h>
#endif
#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <openssl/rand.h>
#include <openssl/types.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
#include <thread>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/tls-config.hpp"

namespace {

std::atomic<int> gFailRandBytes{0};
std::atomic<int> gFailEncryptInitEx{0};
std::atomic<int> gFailDecryptInitEx{0};
std::atomic<int> gFailMacCtxSetParams{0};

class ScopedFailNext final {
 public:
  explicit ScopedFailNext(std::atomic<int>& counter) : _counter(counter), _prev(counter.exchange(1)) {}
  ~ScopedFailNext() { _counter.store(_prev); }

  ScopedFailNext(const ScopedFailNext&) = delete;
  ScopedFailNext& operator=(const ScopedFailNext&) = delete;
  ScopedFailNext(ScopedFailNext&&) = delete;
  ScopedFailNext& operator=(ScopedFailNext&&) = delete;

 private:
  std::atomic<int>& _counter;
  int _prev;
};

int ConsumeFail(std::atomic<int>& counter) {
  int cur = counter.load();
  if (cur <= 0) {
    return 0;
  }
  counter.store(cur - 1);
  return 1;
}

}  // namespace

extern "C" {

int RAND_bytes(unsigned char* buf, int num) {
  using RealFn = int (*)(unsigned char*, int);
  static RealFn real = reinterpret_cast<RealFn>(::dlsym(RTLD_NEXT, "RAND_bytes"));
  if (ConsumeFail(gFailRandBytes) == 1) {
    return 0;
  }
  return (real != nullptr) ? real(buf, num) : 0;
}

int EVP_EncryptInit_ex(EVP_CIPHER_CTX* ctx, const EVP_CIPHER* cipher, ENGINE* impl, const unsigned char* key,
                       const unsigned char* iv) {
  using RealFn = int (*)(EVP_CIPHER_CTX*, const EVP_CIPHER*, ENGINE*, const unsigned char*, const unsigned char*);
  static RealFn real = reinterpret_cast<RealFn>(::dlsym(RTLD_NEXT, "EVP_EncryptInit_ex"));
  if (ConsumeFail(gFailEncryptInitEx) == 1) {
    return 0;
  }
  return (real != nullptr) ? real(ctx, cipher, impl, key, iv) : 0;
}

int EVP_DecryptInit_ex(EVP_CIPHER_CTX* ctx, const EVP_CIPHER* cipher, ENGINE* impl, const unsigned char* key,
                       const unsigned char* iv) {
  using RealFn = int (*)(EVP_CIPHER_CTX*, const EVP_CIPHER*, ENGINE*, const unsigned char*, const unsigned char*);
  static RealFn real = reinterpret_cast<RealFn>(::dlsym(RTLD_NEXT, "EVP_DecryptInit_ex"));
  if (ConsumeFail(gFailDecryptInitEx) == 1) {
    return 0;
  }
  return (real != nullptr) ? real(ctx, cipher, impl, key, iv) : 0;
}

int EVP_MAC_CTX_set_params(EVP_MAC_CTX* ctx, const OSSL_PARAM params[]) {
  using RealFn = int (*)(EVP_MAC_CTX*, const OSSL_PARAM[]);
  static RealFn real = reinterpret_cast<RealFn>(::dlsym(RTLD_NEXT, "EVP_MAC_CTX_set_params"));
  if (ConsumeFail(gFailMacCtxSetParams) == 1) {
    return 0;
  }
  return (real != nullptr) ? real(ctx, params) : 0;
}

}  // extern "C"

namespace aeronet {

namespace {

using CipherPtr = std::unique_ptr<EVP_CIPHER_CTX, decltype(&::EVP_CIPHER_CTX_free)>;
using MacCtxPtr = std::unique_ptr<EVP_MAC_CTX, decltype(&::EVP_MAC_CTX_free)>;
using MacPtr = std::unique_ptr<EVP_MAC, decltype(&::EVP_MAC_free)>;

}  // namespace

TEST(TlsTicketKeyStoreTest, ProcessTicketIssuesAndDecrypts) {
  // Create a ticket store with a single static key.
  TlsTicketKeyStore ticketStore;
  TLSConfig::SessionTicketKey staticKeys[1];
  for (std::size_t idx = 0; idx < staticKeys[0].size(); ++idx) {
    staticKeys[0][idx] = static_cast<std::byte>(idx);
  }
  ticketStore.configure(std::chrono::seconds(60), 2, staticKeys);

  // Set up cipher context and MAC context for testing.
  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac = MacPtr(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  // Test issuing a new ticket (enc = 1).
  int issueRc =
      ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(issueRc, 1);

  // Recreate MAC context for decryption.
  mac = MacPtr(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  macCtx.reset(::EVP_MAC_CTX_new(mac.get()));
  ASSERT_NE(macCtx.get(), nullptr);

  // Test decrypting with the same key name (enc = 0).
  int decryptRc =
      ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 0);
  EXPECT_EQ(decryptRc, 1);
}

TEST(TlsTicketKeyStoreTest, RotateExceedsMaxKeysPopsBack) {
  // Use a short lifetime and maxKeys=1 to force rotation and pop_back behavior.
  static constexpr std::chrono::milliseconds kLifetime{50};
  TlsTicketKeyStore ticketStore;

  // Ensure auto-rotate mode (no static keys loaded)
  ticketStore.configure(kLifetime, 1, {});

  unsigned char firstKeyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  // Issue first ticket (creates initial key)
  int rc1 =
      ticketStore.processTicket(firstKeyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(rc1, 1);

  // Wait for lifetime to expire so the next issuance rotates and pushes a new key (with a margin for sleeps returning
  // slightly early on Windows).
  std::this_thread::sleep_for(2 * kLifetime);

  // Issue second ticket (rotation should occur and, because maxKeys==1, pop_back should remove the first key)
  unsigned char secondKeyName[16]{};
  unsigned char iv2[EVP_MAX_IV_LENGTH]{};
  ::EVP_CIPHER_CTX_reset(cipherCtx.get());
  mac.reset(::EVP_MAC_fetch(nullptr, "HMAC", nullptr));
  ASSERT_NE(mac.get(), nullptr);
  macCtx.reset(::EVP_MAC_CTX_new(mac.get()));
  ASSERT_NE(macCtx.get(), nullptr);

  int rc2 =
      ticketStore.processTicket(secondKeyName, iv2, static_cast<int>(std::size(iv2)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(rc2, 1);

  // Attempt to decrypt with the original first key name: should return 0 (unknown key) because it was popped.
  ::EVP_CIPHER_CTX_reset(cipherCtx.get());
  mac.reset(::EVP_MAC_fetch(nullptr, "HMAC", nullptr));
  ASSERT_NE(mac.get(), nullptr);
  macCtx.reset(::EVP_MAC_CTX_new(mac.get()));
  ASSERT_NE(macCtx.get(), nullptr);

  int decryptRc =
      ticketStore.processTicket(firstKeyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 0);
  EXPECT_EQ(decryptRc, 0);
}

TEST(TlsTicketKeyStoreTest, StaticKeysMaxKeysLimit) {
  // Test that loading more keys than maxKeys truncates at the limit (covers line 31 break)
  TlsTicketKeyStore ticketStore;

  // Create 5 keys but store only has maxKeys=2
  TLSConfig::SessionTicketKey staticKeys[5]{};
  for (std::size_t keyIdx = 0; keyIdx < std::size(staticKeys); ++keyIdx) {
    for (std::size_t byteIdx = 0; byteIdx < staticKeys[keyIdx].size(); ++byteIdx) {
      staticKeys[keyIdx][byteIdx] = static_cast<std::byte>((keyIdx * 100) + byteIdx);
    }
  }

  ticketStore.configure(std::chrono::seconds(60), 2, staticKeys);

  // Verify we can issue/decrypt with the first key (which should be loaded)
  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  // Issue should succeed (key was loaded)
  int issueRc =
      ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(issueRc, 1);

  // Only the first maxKeys keys are kept: the third key's name is not recognized anymore.
  std::ranges::copy(std::span(reinterpret_cast<const unsigned char*>(staticKeys[2].data()), std::size(keyName)),
                    std::begin(keyName));
  EXPECT_EQ(ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 0),
            0);
}

TEST(TlsTicketKeyStoreTest, StaticKeysExactlyMaxKeysKeepsAll) {
  TlsTicketKeyStore ticketStore;

  TLSConfig::SessionTicketKey staticKeys[2]{};
  for (std::size_t keyIdx = 0; keyIdx < std::size(staticKeys); ++keyIdx) {
    for (std::size_t byteIdx = 0; byteIdx < staticKeys[keyIdx].size(); ++byteIdx) {
      staticKeys[keyIdx][byteIdx] = static_cast<std::byte>((keyIdx * 100) + byteIdx);
    }
  }
  ticketStore.configure(std::chrono::seconds(60), 2, staticKeys);

  unsigned char iv[EVP_MAX_IV_LENGTH]{};
  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);
  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  for (std::size_t keyIdx = 0; keyIdx < std::size(staticKeys); ++keyIdx) {
    unsigned char keyName[16]{};
    std::ranges::copy(std::span(reinterpret_cast<const unsigned char*>(staticKeys[keyIdx].data()), std::size(keyName)),
                      std::begin(keyName));
    // A ticket of the first (current) key is used as is, a ticket of another key is renewed.
    EXPECT_EQ(ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 0),
              keyIdx == 0 ? 1 : 2);
  }
}

TEST(TlsTicketKeyStoreTest, ProcessTicketUnknownKeyReturns0) {
  // Test decryption with an unknown key name returns 0 (covers line 55)
  TlsTicketKeyStore ticketStore;

  TLSConfig::SessionTicketKey staticKeys[1]{};
  for (std::size_t idx = 0; idx < staticKeys[0].size(); ++idx) {
    staticKeys[0][idx] = static_cast<std::byte>(idx);
  }
  ticketStore.configure(std::chrono::seconds(60), 2, staticKeys);

  // Use a completely different key name that won't match any stored key
  unsigned char unknownKeyName[16]{};
  std::ranges::fill(unknownKeyName, 0xFF);
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  // Decrypt with unknown key should return 0 (key not found)
  int decryptRc =
      ticketStore.processTicket(unknownKeyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 0);
  EXPECT_EQ(decryptRc, 0);
}

TEST(TlsTicketKeyStoreTest, ProcessTicketShouldGenerateRandomKeyIfNoKeys) {
  TlsTicketKeyStore ticketStore;
  ticketStore.configure({}, 0, {});

  unsigned char unknownKeyName[16];
  std::ranges::fill(unknownKeyName, 0xFF);
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  // Decrypt with unknown key should return 0 (key not found)
  int decryptRc =
      ticketStore.processTicket(unknownKeyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(decryptRc, 1);
}

TEST(TlsTicketKeyStoreTest, AutoRotateGeneratesKeyWhenEmpty) {
  // Covers line 43-44: auto-rotate generates a key when processTicket called with empty store
  // The store auto-rotates when _autoRotate is true (default) and keys are empty
  TlsTicketKeyStore ticketStore;
  ticketStore.configure(std::chrono::seconds(60), 2, {});

  // Don't load any keys - the store should auto-generate on first processTicket

  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  // Issue should succeed because auto-rotate creates a key
  int issueRc =
      ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(issueRc, 1);
}

TEST(TlsTicketKeyStoreTest, RotateAfterLifetimeExpires) {
  // Covers the rotation path when key lifetime expires
  TlsTicketKeyStore ticketStore;

  TLSConfig::SessionTicketKey staticKeys[1]{};
  for (std::size_t idx = 0; idx < staticKeys[0].size(); ++idx) {
    staticKeys[0][idx] = static_cast<std::byte>(idx);
  }
  ticketStore.configure(std::chrono::seconds(0), 2, staticKeys);  // 0 lifetime = immediate rotation

  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  // Issue a ticket - with lifetime=0, this will trigger rotation on each call
  int issueRc =
      ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(issueRc, 1);
}

TEST(TlsTicketKeyStoreTest, LifetimeBeyondTheRangeOfTheClockNeverRotates) {
  for (const std::chrono::milliseconds lifetime :
       {std::chrono::milliseconds{std::chrono::years{300}}, std::chrono::milliseconds::max()}) {
    TlsTicketKeyStore ticketStore;
    ticketStore.configure(lifetime, 1, {});

    unsigned char firstKeyName[16]{};
    unsigned char secondKeyName[16]{};
    unsigned char iv[EVP_MAX_IV_LENGTH]{};

    CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
    ASSERT_NE(cipherCtx.get(), nullptr);
    MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
    ASSERT_NE(mac.get(), nullptr);
    MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
    ASSERT_NE(macCtx.get(), nullptr);

    for (auto* keyName : {firstKeyName, secondKeyName}) {
      ASSERT_EQ(
          ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1), 1);
    }
    EXPECT_TRUE(std::ranges::equal(firstKeyName, secondKeyName)) << lifetime.count();
  }
}

TEST(TlsTicketKeyStoreTest, RandomKeysAreKeptUntilTheSettingsChange) {
  static constexpr std::chrono::seconds kLifetime{60};
  const TLSConfig::SessionTicketKey staticKeys[1]{};
  TlsTicketKeyStore ticketStore;
  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);

  const auto process = [&](unsigned char (&keyName)[16], int enc) {
    unsigned char iv[EVP_MAX_IV_LENGTH]{};
    CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
    MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
    return ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), enc);
  };
  // Whether a ticket issued before 'change' is still accepted after it.
  const auto keepsKeys = [&](auto change) {
    unsigned char keyName[16]{};
    EXPECT_EQ(process(keyName, 1), 1);
    change();
    return process(keyName, 0) == 1;
  };

  ticketStore.configure(kLifetime, 2, {});
  EXPECT_TRUE(keepsKeys([&] { ticketStore.configure(kLifetime, 2, {}); }));
  EXPECT_FALSE(keepsKeys([&] { ticketStore.configure(kLifetime, 3, {}); }));
  EXPECT_FALSE(keepsKeys([&] { ticketStore.configure(2 * kLifetime, 3, {}); }));
  EXPECT_FALSE(keepsKeys([&] { ticketStore.configure(2 * kLifetime, 3, staticKeys); }));
  EXPECT_TRUE(keepsKeys([&] { ticketStore.configure(kLifetime, 2, staticKeys); }));
  EXPECT_FALSE(keepsKeys([&] { ticketStore.configure(kLifetime, 2, {}); }));
  EXPECT_FALSE(keepsKeys([&] { ticketStore.clear(); }));
}

TEST(TlsTicketKeyStoreTest, EvpMacParamsWrongTypeParamFails) {
  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr ctx(::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free);
  ASSERT_NE(ctx.get(), nullptr);

  // Some implementations accept OSSL_MAC_PARAM_DIGEST as a utf8 string.
  // We'll deliberately pass a binary integer parameter for that key which should be rejected.
  int bogus = 42;
  static const OSSL_PARAM params[]{
      OSSL_PARAM_construct_int("digest", &bogus),
      OSSL_PARAM_construct_end(),
  };

  int rc = ::EVP_MAC_CTX_set_params(ctx.get(), params);
  EXPECT_NE(rc, 1);
}

TEST(TlsTicketKeyStoreTest, ProcessTicketFailsWhenRandBytesForIvFails) {
  TlsTicketKeyStore ticketStore;
  TLSConfig::SessionTicketKey staticKeys[1];
  for (std::size_t idx = 0; idx < staticKeys[0].size(); ++idx) {
    staticKeys[0][idx] = static_cast<std::byte>(idx);
  }
  ticketStore.configure(std::chrono::seconds(60), 2, staticKeys);

  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  ScopedFailNext randFail(gFailRandBytes);
  int rc = ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(rc, -1);
}

TEST(TlsTicketKeyStoreTest, ProcessTicketFailsWhenEncryptInitFails) {
  TlsTicketKeyStore ticketStore;
  TLSConfig::SessionTicketKey staticKeys[1];
  for (std::size_t idx = 0; idx < staticKeys[0].size(); ++idx) {
    staticKeys[0][idx] = static_cast<std::byte>(idx);
  }
  ticketStore.configure(std::chrono::seconds(60), 2, staticKeys);

  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  ScopedFailNext encFail(gFailEncryptInitEx);
  int rc = ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(rc, -1);
}

TEST(TlsTicketKeyStoreTest, ProcessTicketFailsWhenDecryptInitFails) {
  TlsTicketKeyStore ticketStore;
  TLSConfig::SessionTicketKey staticKeys[1];
  for (std::size_t idx = 0; idx < staticKeys[0].size(); ++idx) {
    staticKeys[0][idx] = static_cast<std::byte>(idx);
  }
  ticketStore.configure(std::chrono::seconds(60), 2, staticKeys);

  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  int issueRc =
      ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  ASSERT_EQ(issueRc, 1);

  ::EVP_CIPHER_CTX_reset(cipherCtx.get());
  mac.reset(::EVP_MAC_fetch(nullptr, "HMAC", nullptr));
  ASSERT_NE(mac.get(), nullptr);
  macCtx.reset(::EVP_MAC_CTX_new(mac.get()));
  ASSERT_NE(macCtx.get(), nullptr);

  ScopedFailNext decFail(gFailDecryptInitEx);
  int decryptRc =
      ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 0);
  EXPECT_EQ(decryptRc, -1);
}

TEST(TlsTicketKeyStoreTest, ProcessTicketFailsWhenInitMacContextFailsOnDecrypt) {
  TlsTicketKeyStore ticketStore;
  TLSConfig::SessionTicketKey staticKeys[1];
  for (std::size_t idx = 0; idx < staticKeys[0].size(); ++idx) {
    staticKeys[0][idx] = static_cast<std::byte>(idx);
  }
  ticketStore.configure(std::chrono::seconds(60), 2, staticKeys);

  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  int issueRc =
      ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  ASSERT_EQ(issueRc, 1);

  ::EVP_CIPHER_CTX_reset(cipherCtx.get());
  mac.reset(::EVP_MAC_fetch(nullptr, "HMAC", nullptr));
  ASSERT_NE(mac.get(), nullptr);
  macCtx.reset(::EVP_MAC_CTX_new(mac.get()));
  ASSERT_NE(macCtx.get(), nullptr);

  ScopedFailNext macParamsFail(gFailMacCtxSetParams);
  int decryptRc =
      ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 0);
  EXPECT_EQ(decryptRc, -1);
}

TEST(TlsTicketKeyStoreTest, ProcessTicketIssuesNoTicketWhenKeyGenerationFails) {
  // No key yet: issuing a ticket generates one, with RAND_bytes.
  TlsTicketKeyStore ticketStore;
  ticketStore.configure(std::chrono::seconds(60), 2, {});
  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};
  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  MacPtr mac(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  static_assert(noexcept(ticketStore.processTicket(nullptr, nullptr, 0, nullptr, nullptr, 1)));
  {
    ScopedFailNext randFail(gFailRandBytes);
    // Called by OpenSSL: no exception, no ticket (the handshake goes on).
    EXPECT_EQ(ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1),
              0);
  }
  // The next ticket is issued.
  EXPECT_EQ(ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1),
            1);
}

TEST(TlsTicketKeyStoreTest, ProcessTicketFailsWhenEvpMacCtxSetParamsFails) {
  TlsTicketKeyStore ticketStore;
  TLSConfig::SessionTicketKey staticKeys[1];
  for (std::size_t idx = 0; idx < staticKeys[0].size(); ++idx) {
    staticKeys[0][idx] = static_cast<std::byte>(idx);
  }
  ticketStore.configure(std::chrono::seconds(60), 2, staticKeys);

  unsigned char keyName[16]{};
  unsigned char iv[EVP_MAX_IV_LENGTH]{};

  CipherPtr cipherCtx{::EVP_CIPHER_CTX_new(), &::EVP_CIPHER_CTX_free};
  ASSERT_NE(cipherCtx.get(), nullptr);

  MacPtr mac = MacPtr(::EVP_MAC_fetch(nullptr, "HMAC", nullptr), &::EVP_MAC_free);
  ASSERT_NE(mac.get(), nullptr);
  MacCtxPtr macCtx{::EVP_MAC_CTX_new(mac.get()), &::EVP_MAC_CTX_free};
  ASSERT_NE(macCtx.get(), nullptr);

  ScopedFailNext macParamsFail(gFailMacCtxSetParams);
  int rc = ticketStore.processTicket(keyName, iv, static_cast<int>(std::size(iv)), cipherCtx.get(), macCtx.get(), 1);
  EXPECT_EQ(rc, -1);
}

}  // namespace aeronet