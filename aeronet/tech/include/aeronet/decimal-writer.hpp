#pragma once

#include <concepts>
#include <cstdint>
#include <type_traits>

#include "aeronet/simple-charconv.hpp"

namespace aeronet {

// Writes the decimal representation of `val`, padded with leading zeros to exactly `nbDigits` digits, in
// [out, out + nbDigits) (no null terminator), and returns out + nbDigits. nbDigits must be in [ndigits(val), 5].
// Inline on purpose: the call alone (through the PLT of the shared library) costs as much as an inline std::to_chars
// (decimal-writer_bench).
constexpr char* WriteU16(char* pOut, uint16_t val, uint8_t nbDigits) noexcept {
  const uint32_t v32 = val;
  const uint32_t q100 = v32 / 100U;
  char* pEnd = pOut + nbDigits;
  // The leading digit is written first, then overwritten by the next pair when it is not needed (it is '0' then):
  // 4 vs 5 and 2 vs 3 digits need no branch, which a mix of such values would mispredict.
  if (nbDigits >= 4) {
    const uint32_t q10000 = v32 / 10000U;
    *pOut = static_cast<char>('0' + q10000);
    write2(pEnd - 4, q100 - (q10000 * 100U));
    write2(pEnd - 2, v32 - (q100 * 100U));
  } else if (nbDigits >= 2) {
    *pOut = static_cast<char>('0' + q100);
    write2(pEnd - 2, v32 - (q100 * 100U));
  } else {
    *pOut = static_cast<char>('0' + v32);
  }
  return pEnd;
}

// Writes the decimal representation of `value` starting at `out` (without a null terminator), and returns a pointer
// just after the last character written. The buffer pointed to by `out` must contain at least kMaxDigitsUxx bytes
// available from `out`: no checks are performed.
char* WriteU32(char* pOut, uint32_t val, uint8_t nbDigits) noexcept;
char* WriteU64(char* pOut, uint64_t val, uint8_t nbDigits) noexcept;

// Generic dispatcher for unsigned integral types, to avoid code duplication in the caller.
inline char* WriteUInt(char* pOut, std::unsigned_integral auto val, uint8_t nbDigits) noexcept {
  if constexpr (sizeof(decltype(val)) <= sizeof(uint16_t)) {
    return WriteU16(pOut, static_cast<uint16_t>(val), nbDigits);
  } else if constexpr (sizeof(decltype(val)) <= sizeof(uint32_t)) {
    return WriteU32(pOut, static_cast<uint32_t>(val), nbDigits);
  } else {
    return WriteU64(pOut, static_cast<uint64_t>(val), nbDigits);
  }
}

// Signed wrapper: compute absolute value safely in unsigned type to avoid
// overflow for minimum value and delegate to unsigned implementation.
inline char* WriteSInt(char* pOut, std::signed_integral auto val, uint8_t nbDigits) noexcept {
  using U = std::make_unsigned_t<decltype(val)>;

  if (val >= 0) {
    return WriteUInt(pOut, static_cast<U>(val), nbDigits);
  }

  *pOut++ = '-';

  // Use -(val+1) which is representable, then add 1 after casting to unsigned. The sum is cast back to U: for a type
  // narrower than int it is promoted to unsigned int, which would dispatch to the 32-bit writer.
  const U absVal = static_cast<U>(static_cast<U>(-(val + 1)) + 1U);
  return WriteUInt(pOut, absVal, nbDigits);
}

// Generic dispatcher for signed or unsigned integral types, to avoid code duplication in the caller.
inline char* WriteInt(char* pOut, std::integral auto val, uint8_t nbDigits) noexcept {
  if constexpr (std::is_signed_v<decltype(val)>) {
    return WriteSInt(pOut, val, nbDigits);
  } else {
    return WriteUInt(pOut, val, nbDigits);
  }
}

}  // namespace aeronet
