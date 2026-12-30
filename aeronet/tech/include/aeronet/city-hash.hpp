#pragma once

#include <cstddef>
#include <string_view>

#include "aeronet/internal/city.hpp"

namespace aeronet {

struct CityHash {
  using is_transparent = void;
  using is_avalanching = void;

  constexpr std::size_t operator()(const char* pStr, std::size_t sz) const noexcept {
    if constexpr (sizeof(std::size_t) == 4) {
      return static_cast<std::size_t>(City::CityHash32(pStr, sz));
    } else {
      return static_cast<std::size_t>(City::CityHash64(pStr, sz));
    }
  }

  constexpr std::size_t operator()(std::string_view sv) const noexcept { return operator()(sv.data(), sv.size()); }
};

}  // namespace aeronet