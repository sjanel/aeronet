#include "aeronet/swar.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace aeronet::swar {

namespace {

// Lanes of 'mask', which must only have their 0x80 bit set.
std::array<bool, 8> MarkedLanes(uint64_t mask) {
  EXPECT_EQ(mask & ~kHiBits, 0U);
  std::array<bool, 8> marked{};
  for (std::size_t lane = 0; lane < marked.size(); ++lane) {
    marked[lane] = ((mask >> (8U * lane)) & 0x80U) != 0U;
  }
  return marked;
}

// 'byte' in the given lane, 'other' in the other ones.
constexpr uint64_t Word(uint64_t byte, std::size_t lane, uint8_t other) {
  return ((kLoBits * other) & ~(uint64_t{0xFF} << (8U * lane))) | (byte << (8U * lane));
}

}  // namespace

TEST(SwarTest, RangeMaskIsExactInEachLane) {
  for (const uint8_t other : {uint8_t{0}, uint8_t{'@'}, uint8_t{'M'}, uint8_t{0x7F}, uint8_t{0xFF}}) {
    for (unsigned int byte = 0; byte < 256U; ++byte) {
      for (std::size_t lane = 0; lane < 8U; ++lane) {
        const std::array<bool, 8> marked = MarkedLanes(RangeMask(Word(byte, lane, other), 'A', 'Z'));
        for (std::size_t pos = 0; pos < marked.size(); ++pos) {
          const unsigned int value = pos == lane ? byte : other;
          ASSERT_EQ(marked[pos], value >= 'A' && value <= 'Z') << byte << " in lane " << lane << ", lane " << pos;
        }
      }
    }
  }
}

TEST(SwarTest, BelowMaskMarksTheLowestLaneBelowTheBound) {
  for (const uint8_t bound : {uint8_t{1}, uint8_t{0x0E}, uint8_t{0x20}, uint8_t{0x26}, uint8_t{0x80}}) {
    for (unsigned int byte = 0; byte < 256U; ++byte) {
      for (std::size_t lane = 0; lane < 8U; ++lane) {
        const uint64_t mask = BelowMask(Word(byte, lane, 0x80), bound);
        ASSERT_EQ(mask != 0, byte < bound) << byte << " in lane " << lane << " below " << unsigned{bound};
        if (mask != 0) {
          ASSERT_EQ(mask & (~mask + 1U), uint64_t{0x80} << (8U * lane));
        }
      }
    }
  }
}

TEST(SwarTest, OrOfWordMasksCoversEveryByte) {
  const auto belowSpace = [](uint64_t word) { return BelowMask(word, 0x20); };
  for (std::size_t size = 4; size <= 40U; ++size) {
    std::string bytes(size, 'x');
    ASSERT_EQ(OrOfWordMasks(bytes, belowSpace), 0U) << size;
    for (std::size_t pos = 0; pos < size; ++pos) {
      bytes[pos] = '\t';
      ASSERT_NE(OrOfWordMasks(bytes, belowSpace), 0U) << pos << " of " << size;
      bytes[pos] = 'x';
    }
  }
  // Nothing is read around the bytes.
  static constexpr std::string_view kAround = "\t\txxxxxxxxx\t\t";
  for (std::size_t size = 4; size <= 9U; ++size) {
    EXPECT_EQ(OrOfWordMasks(kAround.substr(2, size), belowSpace), 0U) << size;
  }
}

}  // namespace aeronet::swar
