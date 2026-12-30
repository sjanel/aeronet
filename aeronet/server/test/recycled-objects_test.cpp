#include "aeronet/internal/recycled-objects.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <utility>

namespace aeronet::internal {

TEST(RecycledObjectsTest, LastRecycledIsAcquiredFirst) {
  RecycledObjects<int> objects;
  std::unique_ptr<int> first = objects.acquire(2);
  std::unique_ptr<int> second = objects.acquire(2);
  const int* const pFirst = first.get();
  const int* const pSecond = second.get();
  EXPECT_NE(pFirst, pSecond);

  objects.recycle(std::move(first), 2);
  objects.recycle(std::move(second), 2);
  first = objects.acquire(2);
  second = objects.acquire(2);
  EXPECT_EQ(first.get(), pSecond);
  EXPECT_EQ(second.get(), pFirst);
}

TEST(RecycledObjectsTest, KeepsAtMostMaxObjects) {
  RecycledObjects<std::shared_ptr<int>> objects;
  const auto token = std::make_shared<int>(0);
  // Acquires 'nbObjects' at once, then recycles them. Returns how many are kept.
  const auto nbKept = [&](int nbObjects, std::size_t maxObjects) {
    std::unique_ptr<std::shared_ptr<int>> acquired[4];
    for (int idx = 0; idx < nbObjects; ++idx) {
      acquired[idx] = objects.acquire(maxObjects);
      *acquired[idx] = token;
    }
    for (int idx = 0; idx < nbObjects; ++idx) {
      objects.recycle(std::move(acquired[idx]), maxObjects);
    }
    return token.use_count() - 1;
  };
  EXPECT_EQ(nbKept(3, 0), 0);
  EXPECT_EQ(nbKept(3, 2), 2);
  EXPECT_EQ(nbKept(4, 2), 2);
  // Lowered: the objects kept beyond it are reused first. Raised: once an object is allocated.
  EXPECT_EQ(nbKept(1, 1), 1);
  EXPECT_EQ(nbKept(4, 4), 4);
}

}  // namespace aeronet::internal
