#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace aeronet {

namespace detail {

static_assert(std::endian::native == std::endian::little || std::endian::native == std::endian::big,
              "mixed-endian platforms are not supported");

// The standard unsigned integer types (uint8_t to uint64_t, std::size_t). Not bool, for which a byte other than 0 and 1
// is an invalid value, nor the character types (char is unsigned on some platforms only).
template <class T>
concept StandardUnsignedInteger =
    std::same_as<T, unsigned char> || std::same_as<T, unsigned short> || std::same_as<T, unsigned int> ||
    std::same_as<T, unsigned long> || std::same_as<T, unsigned long long>;

template <std::endian kOrder, StandardUnsignedInteger T>
constexpr T ReadEndian(const auto* pSrc) noexcept {
  static_assert(sizeof(*pSrc) == 1, "ReadEndian only works for byte pointers");
  if consteval {
    T value = 0;
    for (std::size_t idx = 0; idx < sizeof(T); ++idx) {
      const std::size_t shift = 8U * (kOrder == std::endian::big ? sizeof(T) - 1U - idx : idx);
      value |= static_cast<T>(static_cast<T>(static_cast<unsigned char>(pSrc[idx])) << shift);
    }
    return value;
  }
  // A raw load, plus a byte swap when the order is not the native one (bswap / movbe / rev).
  T value;
  std::memcpy(&value, pSrc, sizeof(T));
  if constexpr (kOrder != std::endian::native) {
    value = std::byteswap(value);
  }
  return value;
}

template <std::endian kOrder, StandardUnsignedInteger T>
constexpr void WriteEndian(T value, auto* pDest) noexcept {
  static_assert(sizeof(*pDest) == 1, "WriteEndian only works for byte pointers");
  if consteval {
    using DestByte = std::remove_reference_t<decltype(*pDest)>;
    for (std::size_t idx = 0; idx < sizeof(T); ++idx) {
      const std::size_t shift = 8U * (kOrder == std::endian::big ? sizeof(T) - 1U - idx : idx);
      pDest[idx] = static_cast<DestByte>(static_cast<unsigned char>(value >> shift));
    }
    return;
  }
  if constexpr (kOrder != std::endian::native) {
    value = std::byteswap(value);
  }
  std::memcpy(pDest, &value, sizeof(T));
}

}  // namespace detail

// Reads the unsigned integer T stored in big-endian order (network byte order) at pSrc, which may be unaligned.
template <detail::StandardUnsignedInteger T>
constexpr T ReadBE(const auto* pSrc) noexcept {
  return detail::ReadEndian<std::endian::big, T>(pSrc);
}

// Reads the unsigned integer T stored in little-endian order at pSrc, which may be unaligned.
template <detail::StandardUnsignedInteger T>
constexpr T ReadLE(const auto* pSrc) noexcept {
  return detail::ReadEndian<std::endian::little, T>(pSrc);
}

// Writes the sizeof(value) bytes of value in big-endian order (network byte order) at pDest, which may be unaligned.
constexpr void WriteBE(detail::StandardUnsignedInteger auto value, auto* pDest) noexcept {
  detail::WriteEndian<std::endian::big>(value, pDest);
}

// Writes the sizeof(value) bytes of value in little-endian order at pDest, which may be unaligned.
constexpr void WriteLE(detail::StandardUnsignedInteger auto value, auto* pDest) noexcept {
  detail::WriteEndian<std::endian::little>(value, pDest);
}

// Same as WriteBE, returning a pointer to the first byte after the written ones.
constexpr auto* AppendBE(detail::StandardUnsignedInteger auto value, auto* pDest) noexcept {
  detail::WriteEndian<std::endian::big>(value, pDest);
  return pDest + sizeof(value);
}

// Same as WriteLE, returning a pointer to the first byte after the written ones.
constexpr auto* AppendLE(detail::StandardUnsignedInteger auto value, auto* pDest) noexcept {
  detail::WriteEndian<std::endian::little>(value, pDest);
  return pDest + sizeof(value);
}

}  // namespace aeronet
