#include "aeronet/city-hash.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "aeronet/internal/city.hpp"

namespace aeronet {

namespace {

// Long enough for all the code paths, which depend on the length: up to 4, 8, 12, 16, 24, 32 and 64 bytes, then by
// blocks.
constexpr std::size_t kMaxLength = 200;

constexpr std::array<char, kMaxLength> kText = [] {
  std::array<char, kMaxLength> text{};
  for (std::size_t pos = 0; pos < text.size(); ++pos) {
    text[pos] = static_cast<char>('a' + (pos % 26U));
  }
  return text;
}();

constexpr std::string_view Text(std::size_t length) { return {kText.data(), length}; }

struct Hashes {
  std::array<uint32_t, kMaxLength + 1U> hash32{};
  std::array<uint64_t, kMaxLength + 1U> hash64{};
};

constexpr Hashes HashesOfAllLengths() {
  Hashes hashes;
  for (std::size_t length = 0; length <= kMaxLength; ++length) {
    hashes.hash32[length] = City::CityHash32(kText.data(), length);
    hashes.hash64[length] = City::CityHash64(kText.data(), length);
  }
  return hashes;
}

}  // namespace

// The values of the original implementation of Google.
TEST(CityHashTest, ReferenceValues) {
  static constexpr struct {
    std::size_t length;
    uint32_t hash32;
    uint64_t hash64;
  } kReferences[]{
      {0U, 0xdc56d17aU, 0x9ae16a3b2f90404fULL},   {1U, 0x3c973d4dU, 0xb3454265b6df75e3ULL},
      {4U, 0x98b51e95U, 0x1a5502de4a1f8101ULL},   {8U, 0xfd7ec8b9U, 0xfee9d22990c82909ULL},
      {12U, 0x697662d2U, 0x4ec73f47499f33dbULL},  {16U, 0x4ee687f3U, 0x54630bad7705cebdULL},
      {20U, 0x1673b25eU, 0x65fed21c0de0497eULL},  {24U, 0xe2e92a39U, 0x9d2f5fc719b00ef7ULL},
      {32U, 0x01a8f8e9U, 0xff96b8a54087359aULL},  {33U, 0xa2aeefefU, 0x413952e5a5f6d473ULL},
      {64U, 0x5068ab82U, 0x07cae6bbf09e3c9bULL},  {65U, 0x1d487121U, 0x66c41c1953072b7aULL},
      {128U, 0xea34002cU, 0xa5bca2205cada145ULL}, {200U, 0x0dcce900U, 0x0145b90b9ab06ce7ULL},
  };
  for (const auto& [length, hash32, hash64] : kReferences) {
    EXPECT_EQ(City::CityHash32(kText.data(), length), hash32) << length;
    EXPECT_EQ(City::CityHash64(kText.data(), length), hash64) << length;
  }
}

// A hash computed by the compiler (the ones of the static table of HPACK) is the one of the same bytes at run time,
// wherever they are.
TEST(CityHashTest, SameHashAtCompileTimeAndAtRunTime) {
  static constexpr Hashes kHashes = HashesOfAllLengths();
  for (std::size_t length = 0; length <= kMaxLength; ++length) {
    for (std::size_t offset = 0; offset < 8U; ++offset) {
      std::string buffer(offset, 'x');
      buffer += Text(length);
      EXPECT_EQ(City::CityHash32(buffer.data() + offset, length), kHashes.hash32[length]) << length;
      EXPECT_EQ(City::CityHash64(buffer.data() + offset, length), kHashes.hash64[length]) << length;
    }
  }
}

TEST(CityHashTest, HashOfAStringView) {
  static_assert(CityHash{}("content-length") == CityHash{}(std::string_view("content-length, 12").substr(0, 14)));
  static_assert(CityHash{}("content-length") != CityHash{}("content-lengtH"));
  if constexpr (sizeof(std::size_t) == sizeof(uint64_t)) {
    EXPECT_EQ(CityHash{}(Text(20)), City::CityHash64(kText.data(), 20));
  } else {
    EXPECT_EQ(CityHash{}(Text(20)), City::CityHash32(kText.data(), 20));
  }
}

}  // namespace aeronet
