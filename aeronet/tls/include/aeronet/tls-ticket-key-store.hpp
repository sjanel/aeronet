#pragma once

#include <openssl/types.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/tls-config.hpp"
#include "aeronet/vector.hpp"

namespace aeronet {

// Thread-safe store of TLS session ticket keys shared across SingleHttpServer instances (and
// across MultiHttpServer workers). Provides automatic rotation for randomly generated keys
// and supports injecting deterministic key material from configuration.
class TlsTicketKeyStore {
 public:
  // Uses the static keys (at most maxKeys, the first one encrypts). Without any, uses random keys, each replaced by a
  // new one after 'lifetime' (sub-second in tests, never if it is max()): the current ones are kept if the settings did
  // not change, dropped otherwise. Nothing changes if it throws.
  void configure(std::chrono::milliseconds lifetime, std::uint32_t maxKeys,
                 std::span<const TLSConfig::SessionTicketKey> staticKeys);

  // Drops the keys: the tickets issued before are no longer accepted.
  void clear() noexcept;

  // Entry point used by the OpenSSL session ticket callback (EVP variant for OpenSSL 3.0+).
  // When enc==1 a new ticket is issued (populate keyName/iv and initialize cipher/MAC contexts).
  // When enc==0 the ticket must be decrypted using the matching keyName: returns 0 if no key matches (full handshake),
  // 2 if the matching key is not the current one (the ticket is renewed), 1 otherwise.
  // Never throws (OpenSSL calls it): returns 0 (no ticket issued) if a new key cannot be generated, -1 if OpenSSL
  // fails.
  int processTicket(unsigned char keyName[16], unsigned char* iv, int ivLen, EVP_CIPHER_CTX* cctx, EVP_MAC_CTX* mctx,
                    int enc) noexcept;

 private:
  struct KeyMaterial {
    static constexpr std::size_t kPartSize = 16;

    KeyMaterial() = default;

    KeyMaterial(const KeyMaterial&) = delete;
    KeyMaterial& operator=(const KeyMaterial&) = delete;
    KeyMaterial(KeyMaterial&& other) noexcept;
    KeyMaterial& operator=(KeyMaterial&& other) noexcept;

    ~KeyMaterial();

    [[nodiscard]] auto data() noexcept { return std::span<unsigned char, TLSConfig::kSessionTicketKeySize>{bytes}; }
    [[nodiscard]] auto name() noexcept { return std::span<unsigned char, kPartSize>{bytes, kPartSize}; }
    [[nodiscard]] auto name() const noexcept { return std::span<const unsigned char, kPartSize>{bytes, kPartSize}; }
    [[nodiscard]] auto hmacKey() noexcept { return std::span<unsigned char, kPartSize>{bytes + kPartSize, kPartSize}; }
    [[nodiscard]] auto hmacKey() const noexcept {
      return std::span<const unsigned char, kPartSize>{bytes + kPartSize, kPartSize};
    }
    [[nodiscard]] auto aesKey() noexcept {
      return std::span<unsigned char, kPartSize>{bytes + (2U * kPartSize), kPartSize};
    }
    [[nodiscard]] auto aesKey() const noexcept {
      return std::span<const unsigned char, kPartSize>{bytes + (2U * kPartSize), kPartSize};
    }

    void scrub() noexcept;

    static_assert(TLSConfig::kSessionTicketKeySize == 3U * kPartSize, "Session ticket key size mismatch");

    unsigned char bytes[TLSConfig::kSessionTicketKeySize];
    std::chrono::steady_clock::time_point created;
  };

  int processTicketUnlocked(unsigned char keyName[16], unsigned char* iv, int ivLen, EVP_CIPHER_CTX* cctx,
                            EVP_MAC_CTX* mctx, int enc);

  static KeyMaterial GenerateRandomKeyUnlocked();
  void rotateIfNeededUnlocked();
  const KeyMaterial* findKeyUnlocked(const unsigned char keyName[16]) const;

  std::chrono::milliseconds _lifetime{};
  std::uint32_t _maxKeys{1};
  bool _autoRotate{true};
  mutable std::mutex _mutex;
  vector<KeyMaterial> _keys;
};

}  // namespace aeronet
