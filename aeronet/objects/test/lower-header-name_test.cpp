#include "aeronet/lower-header-name.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

#include "aeronet/city-hash.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/toupperlower.hpp"

namespace aeronet::http {

namespace {

// Compares LowerHeaderName() with its byte per byte equivalent, and checks that it writes nothing around the name.
void ExpectSameAsByteWise(std::string_view name) {
  std::string expected(name);
  for (char& ch : expected) {
    ch = tolower(ch);
  }
  std::string line = "A" + std::string(name) + "Z";
  const LoweredHeaderName lowered = LowerHeaderName(line.data() + 1, name.size());
  ASSERT_EQ(line, "A" + expected + "Z");
  ASSERT_EQ(lowered.isValid, IsValidHeaderName(name)) << name;
  if (lowered.isValid) {
    ASSERT_EQ(lowered.hash, CityHash{}(expected)) << name;
  }
}

}  // namespace

TEST(LowerHeaderName, EverySize) {
  static constexpr std::string_view kNameChars = "X-Custom_Name.42~UPPER-lower";
  std::string name;
  for (std::size_t size = 0; size < 100U; ++size) {
    ExpectSameAsByteWise(name);
    name.push_back(kNameChars[size % kNameChars.size()]);
  }
}

// Each byte value, at each position of a name of each size class.
TEST(LowerHeaderName, EveryByteAtEveryPosition) {
  for (const std::size_t size : {1U, 3U, 4U, 5U, 7U, 8U, 9U, 15U, 16U, 17U, 25U, 31U, 32U, 33U, 48U}) {
    for (std::size_t pos = 0; pos < size; ++pos) {
      for (unsigned int byte = 0; byte < 256U; ++byte) {
        std::string name(size, 'N');
        name[pos] = static_cast<char>(byte);
        ExpectSameAsByteWise(name);
      }
    }
  }
}

}  // namespace aeronet::http
