#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

// Tests on the 8 bytes (lanes) of a uint64_t at once. A mask has the 0x80 bit of each matching lane set, whatever the
// byte order of the platform.
namespace aeronet::swar {

inline constexpr uint64_t kLoBits = 0x0101010101010101ULL;
inline constexpr uint64_t kHiBits = 0x8080808080808080ULL;

// Loads the sizeof(T) bytes at 'ptr', which may be unaligned, in the byte order of the platform.
template <class T>
T Load(const char* ptr) noexcept {
  T word;
  std::memcpy(&word, ptr, sizeof(word));
  return word;
}

// Mask of the lanes in [first, last], a range of ASCII characters.
constexpr uint64_t RangeMask(uint64_t word, char first, char last) noexcept {
  // Without the high bits, the sums do not carry into the next lane: they set the high bit from 'first' on, and after
  // 'last'.
  const uint64_t low7Bits = word & ~kHiBits;
  const uint64_t fromFirst = low7Bits + (kLoBits * (0x80U - static_cast<uint8_t>(first)));
  const uint64_t afterLast = low7Bits + (kLoBits * (0x7FU - static_cast<uint8_t>(last)));
  return (fromFirst ^ afterLast) & ~word & kHiBits;
}

// Non-zero if and only if a lane is below 'bound' (at most 0x80). The lowest marked lane in value is exact, a borrow
// may mark wrongly the ones above it.
constexpr uint64_t BelowMask(uint64_t word, uint8_t bound) noexcept {
  return (word - (kLoBits * bound)) & ~word & kHiBits;
}

// Returns the OR of wordMask() for words covering all of 'bytes', of at least 4 bytes: the last word overlaps the
// previous one, and 4 to 7 bytes make a single word of two overlapping halves.
template <class WordMask>
uint64_t OrOfWordMasks(std::string_view bytes, WordMask wordMask) noexcept {
  const char* pos = bytes.data();
  const char* const end = pos + bytes.size();
  if (bytes.size() < sizeof(uint64_t)) {
    return wordMask(Load<uint32_t>(pos) | (uint64_t{Load<uint32_t>(end - sizeof(uint32_t))} << 32U));
  }
  uint64_t masks = 0;
  for (; end - pos > static_cast<std::ptrdiff_t>(sizeof(uint64_t)); pos += sizeof(uint64_t)) {
    masks |= wordMask(Load<uint64_t>(pos));
  }
  return masks | wordMask(Load<uint64_t>(end - sizeof(uint64_t)));
}

}  // namespace aeronet::swar
