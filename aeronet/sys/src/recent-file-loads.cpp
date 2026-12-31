#include "aeronet/recent-file-loads.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/city-hash.hpp"
#include "aeronet/file.hpp"

namespace aeronet::internal {

namespace {

uint64_t HashRegion(const File& file, std::size_t offset, std::size_t length) noexcept {
  char key[File::kIdentitySize + sizeof(offset) + sizeof(length)];
  char* pData = file.appendIdentityData(key);
  std::memcpy(pData, &offset, sizeof(offset));
  std::memcpy(pData + sizeof(offset), &length, sizeof(length));
  return CityHash{}(key, sizeof(key));
}

uint32_t ToSeconds(std::chrono::steady_clock::time_point time) noexcept {
  return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(time.time_since_epoch()).count());
}

}  // namespace

void RecentFileLoads::add(const File& file, std::size_t offset, std::size_t length,
                          std::chrono::steady_clock::time_point now) noexcept {
  if (!_entries) {
    _entries.reset(new (std::nothrow) Entry[kNbEntries]{});
    if (!_entries) [[unlikely]] {
      return;
    }
  }
  const uint64_t hash = HashRegion(file, offset, length);
  const auto checksum = static_cast<uint32_t>(hash >> 32U);
  // Its own entry if it has one, otherwise the one that expires first.
  *std::ranges::min_element(candidates(hash), {}, [checksum](const Entry& entry) {
    return entry.checksum == checksum ? 0U : entry.expirySecs;
  }) = {.checksum = checksum, .expirySecs = ToSeconds(now + kDuration)};
}

bool RecentFileLoads::contains(const File& file, std::size_t offset, std::size_t length,
                               std::chrono::steady_clock::time_point now) const noexcept {
  if (!_entries) {
    return false;
  }
  const uint64_t hash = HashRegion(file, offset, length);
  return std::ranges::any_of(
      candidates(hash), [checksum = static_cast<uint32_t>(hash >> 32U), nowSecs = ToSeconds(now)](const Entry& entry) {
        return entry.checksum == checksum && nowSecs < entry.expirySecs;
      });
}

}  // namespace aeronet::internal
