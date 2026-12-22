#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "aeronet/city-hash.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/internal/city.hpp"
#include "aeronet/swar.hpp"
#include "aeronet/tolower-str.hpp"

namespace aeronet::http {

struct LoweredHeaderName {
  std::size_t hash;  // CityHash of the name in lower case, unspecified if it is not valid
  bool isValid;      // see IsValidHeaderName()
};

namespace detail {

constexpr uint64_t LowerCaseWord(uint64_t word) noexcept {
  return word | (swar::RangeMask(word, 'A', 'Z') >> 2U);  // 0x80 >> 2 is the bit of the lower case letters
}

// Mask of the bytes of a lower-cased name that are letters, digits or '-': almost all of them.
constexpr uint64_t UsualNameCharsMask(uint64_t word) noexcept {
  return swar::RangeMask(word, 'a', 'z') | swar::RangeMask(word, '0', '9') | swar::RangeMask(word, '-', '-');
}

}  // namespace detail

// Lower-cases in place the received header name [pName, pName + size), validates it and hashes it, in one pass over
// words kept in registers. Read again from memory, the bytes just written would stall the hash: a load that spans
// several stores waits for them to reach the cache.
AERONET_ALWAYS_INLINE LoweredHeaderName LowerHeaderName(char* pName, std::size_t size) noexcept {
  const auto store = [](char* ptr, auto word) { std::memcpy(ptr, &word, sizeof(word)); };

  char* const pEnd = pName + size;
  LoweredHeaderName ret;
  uint64_t usualChars;
  if (size >= 8 && size <= 16) {
    const uint64_t first = detail::LowerCaseWord(swar::Load<uint64_t>(pName));
    const uint64_t last = detail::LowerCaseWord(swar::Load<uint64_t>(pEnd - 8));
    store(pName, first);
    store(pEnd - 8, last);
    usualChars = detail::UsualNameCharsMask(first) & detail::UsualNameCharsMask(last);
    ret.hash = City::HashLen8to16(first, last, size);
  } else if (size >= 4 && size < 8) {
    const uint64_t halves =
        detail::LowerCaseWord(swar::Load<uint32_t>(pName) | (uint64_t{swar::Load<uint32_t>(pEnd - 4)} << 32U));
    const auto first = static_cast<uint32_t>(halves);
    const auto last = static_cast<uint32_t>(halves >> 32U);
    store(pName, first);
    store(pEnd - 4, last);
    usualChars = detail::UsualNameCharsMask(halves);
    ret.hash = City::HashLen4to7(first, last, size);
  } else if (size > 16 && size <= 32) {
    const uint64_t first = detail::LowerCaseWord(swar::Load<uint64_t>(pName));
    const uint64_t second = detail::LowerCaseWord(swar::Load<uint64_t>(pName + 8));
    const uint64_t secondLast = detail::LowerCaseWord(swar::Load<uint64_t>(pEnd - 16));
    const uint64_t last = detail::LowerCaseWord(swar::Load<uint64_t>(pEnd - 8));
    store(pName, first);
    store(pName + 8, second);
    store(pEnd - 16, secondLast);
    store(pEnd - 8, last);
    usualChars = detail::UsualNameCharsMask(first) & detail::UsualNameCharsMask(second) &
                 detail::UsualNameCharsMask(secondLast) & detail::UsualNameCharsMask(last);
    ret.hash = City::HashLen17to32(first, second, secondLast, last, size);
  } else {
    tolower(pName, size);
    usualChars = 0;
    ret.hash = CityHash{}(std::string_view(pName, size));
  }
  ret.isValid = usualChars == swar::kHiBits || IsValidHeaderName(std::string_view(pName, size));
  return ret;
}

}  // namespace aeronet::http
