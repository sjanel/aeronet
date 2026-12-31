#include "aeronet/recent-file-loads.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/file.hpp"
#include "aeronet/sys-test-support.hpp"
#include "aeronet/temp-file.hpp"

namespace aeronet::internal {

TEST(RecentFileLoads, FindsTheVeryRegionUntilItExpires) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  test::ScopedTempFile otherTmp(tmpDir, "content");
  const File file(tmp.filePath().string());
  const File other(otherTmp.filePath().string());
  const auto now = std::chrono::steady_clock::now();

  RecentFileLoads loads;
  EXPECT_FALSE(loads.contains(file, 1, 5, now));
  loads.add(file, 1, 5, now);
  EXPECT_TRUE(loads.contains(file, 1, 5, now));
  // Opened again
  EXPECT_TRUE(loads.contains(File(tmp.filePath().string()), 1, 5, now));

  EXPECT_FALSE(loads.contains(other, 1, 5, now));
  EXPECT_FALSE(loads.contains(file, 0, 5, now));
  EXPECT_FALSE(loads.contains(file, 1, 4, now));

  EXPECT_TRUE(loads.contains(file, 1, 5, now + RecentFileLoads::kDuration - std::chrono::seconds{1}));
  EXPECT_FALSE(loads.contains(file, 1, 5, now + RecentFileLoads::kDuration));
  loads.add(file, 1, 5, now + RecentFileLoads::kDuration);
  EXPECT_TRUE(loads.contains(file, 1, 5, now + RecentFileLoads::kDuration));
}

// The number of regions remembered is bounded: the new ones replace others.
TEST(RecentFileLoads, IsBounded) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const File file(tmp.filePath().string());
  const auto now = std::chrono::steady_clock::now();
  RecentFileLoads loads;
  static constexpr std::size_t kNbRegions = 100000;
  for (std::size_t offset = 0; offset < kNbRegions; ++offset) {
    loads.add(file, offset, 1, now);
    ASSERT_TRUE(loads.contains(file, offset, 1, now));
  }
  std::size_t nbFound = 0;
  for (std::size_t offset = 0; offset < kNbRegions; ++offset) {
    nbFound += loads.contains(file, offset, 1, now) ? 1U : 0U;
  }
  EXPECT_GT(nbFound, 1000U);
  EXPECT_LT(nbFound, 10000U);
}

// Few of the regions in use replace each other, and one loaded again and again replaces none.
TEST(RecentFileLoads, KeepsMostOfTheRegionsInUse) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const File file(tmp.filePath().string());
  const auto now = std::chrono::steady_clock::now();
  RecentFileLoads loads;
  static constexpr std::size_t kNbRegions = 2000;
  const auto nbFound = [&file, &loads, now] {
    std::size_t ret = 0;
    for (std::size_t offset = 0; offset < kNbRegions; ++offset) {
      ret += loads.contains(file, offset, 1, now) ? 1U : 0U;
    }
    return ret;
  };
  for (std::size_t offset = 0; offset < kNbRegions; ++offset) {
    loads.add(file, offset, 1, now);
  }
  const std::size_t nbKept = nbFound();
  EXPECT_GT(nbKept, kNbRegions * 95U / 100U);
  for (int count = 0; count < 100; ++count) {
    loads.add(file, kNbRegions - 1U, 1, now + std::chrono::seconds{1});
  }
  EXPECT_EQ(nbFound(), nbKept);
}

#if AERONET_WANT_MALLOC_OVERRIDES
// Without memory, the region is loaded again.
TEST(RecentFileLoads, IgnoresTheRegionWithoutMemory) {
  test::ScopedTempDir tmpDir;
  test::ScopedTempFile tmp(tmpDir, "content");
  const File file(tmp.filePath().string());
  const auto now = std::chrono::steady_clock::now();
  RecentFileLoads loads;
  test::FailNextMalloc();
  loads.add(file, 0, 7, now);
  EXPECT_FALSE(loads.contains(file, 0, 7, now));
  loads.add(file, 0, 7, now);
  EXPECT_TRUE(loads.contains(file, 0, 7, now));
}
#endif

}  // namespace aeronet::internal
