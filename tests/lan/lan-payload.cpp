#include "lan-payload.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>

namespace aeronet::lan {

namespace {

constexpr uint64_t SplitMix64(uint64_t value) noexcept {
  value += 0x9E3779B97F4A7C15ULL;
  value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
  return value ^ (value >> 31U);
}

constexpr std::size_t kCompareChunkSize = 64UL << 10U;

}  // namespace

void FillPayload(std::span<char> out, uint64_t seed, uint64_t offset) noexcept {
  const uint64_t seedHash = SplitMix64(seed);
  std::size_t pos = 0;
  while (pos < out.size()) {
    const uint64_t absolutePos = offset + pos;
    const uint64_t word = SplitMix64(seedHash + (absolutePos / 8U));
    const auto firstByte = static_cast<unsigned>(absolutePos % 8U);
    const std::size_t nbBytes = std::min<std::size_t>(8U - firstByte, out.size() - pos);
    for (std::size_t idx = 0; idx < nbBytes; ++idx) {
      out[pos + idx] = static_cast<char>((word >> (8U * (firstByte + idx))) & 0xFFU);
    }
    pos += nbBytes;
  }
}

std::string MakePayload(std::size_t size, uint64_t seed) {
  std::string payload;
  payload.resize_and_overwrite(size, [seed](char* data, std::size_t sz) {
    FillPayload(std::span<char>(data, sz), seed);
    return sz;
  });
  return payload;
}

std::size_t FirstPayloadMismatch(std::string_view data, uint64_t seed, uint64_t offset) {
  char expected[kCompareChunkSize];
  for (std::size_t pos = 0; pos < data.size(); pos += kCompareChunkSize) {
    const std::size_t len = std::min(kCompareChunkSize, data.size() - pos);
    FillPayload(std::span<char>(expected, len), seed, offset + pos);
    if (std::memcmp(expected, data.data() + pos, len) != 0) {
      const char* pMismatch = std::mismatch(expected, expected + len, data.data() + pos).first;
      return pos + static_cast<std::size_t>(pMismatch - expected);
    }
  }
  return std::string_view::npos;
}

uint64_t Fnv1a64(std::string_view data) noexcept {
  uint64_t hash = 0xCBF29CE484222325ULL;
  for (const char ch : data) {
    hash ^= static_cast<unsigned char>(ch);
    hash *= 0x100000001B3ULL;
  }
  return hash;
}

}  // namespace aeronet::lan
