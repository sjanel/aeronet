#include "aeronet/secure-random.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <span>

#ifdef AERONET_LINUX
#include <cerrno>
#include <system_error>

#define AERONET_WANT_GETRANDOM_OVERRIDES
#include "aeronet/sys-test-support.hpp"
#endif

namespace aeronet {

TEST(SecureRandomTest, FillsTheWholeBuffer) {
  // 1 KiB: larger than what getrandom() always returns whole (256 bytes).
  std::byte first[1024]{};
  std::byte second[1024]{};

  FillSecureRandomBytes(first);
  FillSecureRandomBytes(second);

  EXPECT_FALSE(std::ranges::equal(first, second));
  // Each 64-byte block was written: the odds of 64 zero bytes in a row are nil.
  for (std::size_t pos = 0; pos < std::size(first); pos += 64) {
    const auto block = std::span(first).subspan(pos, 64);
    EXPECT_FALSE(std::ranges::all_of(block, [](std::byte byte) { return byte == std::byte{0}; })) << pos;
  }
  FillSecureRandomBytes({});
}

#ifdef AERONET_LINUX
TEST(SecureRandomTest, RetriesInterruptedAndShortReads) {
  test::g_getrandom_actions.setActions({{-1, EINTR}, {3, 0}, {-1, EINTR}});
  std::byte bytes[64]{};
  FillSecureRandomBytes(bytes);
  EXPECT_TRUE(test::g_getrandom_actions.empty());
  EXPECT_FALSE(std::ranges::all_of(std::span(bytes).subspan(3), [](std::byte byte) { return byte == std::byte{0}; }));
}

TEST(SecureRandomTest, ThrowsOnFailure) {
  test::g_getrandom_actions.setActions({{-1, ENOSYS}});
  std::byte bytes[16]{};
  EXPECT_THROW(FillSecureRandomBytes(bytes), std::system_error);
  test::g_getrandom_actions.reset();
}
#endif

}  // namespace aeronet
