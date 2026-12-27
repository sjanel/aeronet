#include "aeronet/tls-ticket-key-store.hpp"

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <openssl/rand.h>
#include <openssl/types.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <mutex>
#include <span>
#include <stdexcept>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/tls-config.hpp"

namespace aeronet {

TlsTicketKeyStore::KeyMaterial::KeyMaterial(KeyMaterial&& other) noexcept : created(other.created) {
  std::memcpy(bytes, other.bytes, sizeof(bytes));
  other.scrub();
}

TlsTicketKeyStore::KeyMaterial& TlsTicketKeyStore::KeyMaterial::operator=(KeyMaterial&& other) noexcept {
  if (this != &other) {
    scrub();
    std::memcpy(bytes, other.bytes, sizeof(bytes));
    created = other.created;
    other.scrub();
  }
  return *this;
}

TlsTicketKeyStore::KeyMaterial::~KeyMaterial() { scrub(); }

void TlsTicketKeyStore::KeyMaterial::scrub() noexcept {
  auto dataSpan = data();
  ::OPENSSL_cleanse(dataSpan.data(), dataSpan.size());
}

void TlsTicketKeyStore::configure(std::chrono::milliseconds lifetime, std::uint32_t maxKeys,
                                  std::span<const TLSConfig::SessionTicketKey> staticKeys) {
  maxKeys = std::max(1U, maxKeys);
  if (staticKeys.size() > maxKeys) {
    log::warn("Ignoring excess {} TLS session ticket keys beyond configured maxKeys={}", staticKeys.size() - maxKeys,
              maxKeys);
    staticKeys = staticKeys.first(maxKeys);
  }

  std::scoped_lock<std::mutex> lock(_mutex);
  const bool autoRotate = staticKeys.empty();
  if (autoRotate && _autoRotate && lifetime == _lifetime && maxKeys == _maxKeys) {
    return;
  }
  // The only allocation, before any change.
  _keys.reserve(static_cast<decltype(_keys)::size_type>(staticKeys.size()));
  _keys.clear();
  _lifetime = lifetime;
  _maxKeys = maxKeys;
  _autoRotate = autoRotate;

  const auto now = std::chrono::steady_clock::now();
  for (const auto& raw : staticKeys) {
    KeyMaterial& mat = _keys.emplace_back();
    const auto matData = mat.data();
    const auto* ptr = reinterpret_cast<const unsigned char*>(raw.data());
    Copy(ptr, matData.size(), matData.data());
    mat.created = now;
  }
}

void TlsTicketKeyStore::clear() noexcept {
  std::scoped_lock<std::mutex> lock(_mutex);
  _keys.clear();
}

namespace {
bool InitMacContext(EVP_MAC_CTX* mctx, const unsigned char* hmacKey, std::size_t hmacKeyLen) {
  static const OSSL_PARAM params[]{
      ::OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, const_cast<char*>("SHA256"), 0),
      ::OSSL_PARAM_construct_end(),
  };
  if (::EVP_MAC_CTX_set_params(mctx, params) != 1) {
    return false;
  }
  return ::EVP_MAC_init(mctx, hmacKey, hmacKeyLen, nullptr) == 1;
}

}  // namespace

int TlsTicketKeyStore::processTicket(unsigned char keyName[16], unsigned char* iv, int ivLen, EVP_CIPHER_CTX* cctx,
                                     EVP_MAC_CTX* mctx, int enc) noexcept {
  // Called by OpenSSL, which must never see an exception.
  try {
    std::scoped_lock<std::mutex> lock(_mutex);
    return processTicketUnlocked(keyName, iv, ivLen, cctx, mctx, enc);
  } catch (const std::exception& ex) {
    // Key generation failure: no ticket is issued, the handshake goes on. Leave no error behind for the I/O operation
    // driving it.
    log::error("TLS session ticket {} failed: {}", enc == 1 ? "encryption" : "decryption", ex.what());
    ::ERR_clear_error();
    return 0;
  }
}

int TlsTicketKeyStore::processTicketUnlocked(unsigned char keyName[16], unsigned char* iv, int ivLen,
                                             EVP_CIPHER_CTX* cctx, EVP_MAC_CTX* mctx, int enc) {
  if (enc == 1) {
    rotateIfNeededUnlocked();
    if (_keys.empty()) {
      _keys.emplace_back(GenerateRandomKeyUnlocked());
    }
    auto& key = _keys.front();
    if (::RAND_bytes(iv, ivLen) != 1) {
      return -1;
    }
    const auto name = key.name();
    const auto aesKey = key.aesKey();
    const auto hmacKey = key.hmacKey();
    Copy(name.data(), name.size(), keyName);
    if (::EVP_EncryptInit_ex(cctx, ::EVP_aes_128_cbc(), nullptr, aesKey.data(), iv) != 1) {
      return -1;
    }
    if (!InitMacContext(mctx, hmacKey.data(), hmacKey.size())) {
      return -1;
    }
    return 1;
  }

  const KeyMaterial* key = findKeyUnlocked(keyName);
  if (key == nullptr) {
    return 0;  // trigger full handshake
  }
  const auto aesKey = key->aesKey();
  const auto hmacKey = key->hmacKey();
  if (::EVP_DecryptInit_ex(cctx, ::EVP_aes_128_cbc(), nullptr, aesKey.data(), iv) != 1) {
    return -1;
  }
  if (!InitMacContext(mctx, hmacKey.data(), hmacKey.size())) {
    return -1;
  }
  // A ticket encrypted with an older key is renewed: the client then gets a ticket encrypted with the current key, and
  // keeps resuming after the older key is dropped.
  return key == &_keys.front() ? 1 : 2;
}

TlsTicketKeyStore::KeyMaterial TlsTicketKeyStore::GenerateRandomKeyUnlocked() {
  KeyMaterial key;
  auto data = key.data();
  if (::RAND_bytes(data.data(), static_cast<int>(data.size())) != 1) {
    throw std::runtime_error("RAND_bytes failed generating ticket");
  }
  key.created = std::chrono::steady_clock::now();
  return key;
}

void TlsTicketKeyStore::rotateIfNeededUnlocked() {
  if (_autoRotate && _lifetime.count() > 0 &&
      (_keys.empty() || std::chrono::steady_clock::now() >= DeadlineAfter(_keys.front().created, _lifetime))) {
    _keys.emplace(_keys.begin(), GenerateRandomKeyUnlocked());
    if (_keys.size() > _maxKeys) {
      _keys.pop_back();
    }
  }
}

const TlsTicketKeyStore::KeyMaterial* TlsTicketKeyStore::findKeyUnlocked(const unsigned char keyName[16]) const {
  for (const auto& mat : _keys) {
    const auto name = mat.name();
    if (::CRYPTO_memcmp(name.data(), keyName, name.size()) == 0) {
      return &mat;
    }
  }
  return nullptr;
}

}  // namespace aeronet
