#include "aeronet/chunk-buffer-pool.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <utility>

#include "aeronet/raw-bytes.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::http2 {

TEST(ChunkBufferPoolTest, ReusesTheBuffersRecycled) {
  ChunkBufferPool pool;
  EXPECT_EQ(pool.nbSpareBuffers(), 0U);

  RawBytes buffer = pool.acquire();
  EXPECT_TRUE(buffer.empty());
  EXPECT_EQ(buffer.capacity(), ChunkBufferPool::kBufferCapacity);
  const std::byte* pData = buffer.data();
  buffer.setSize(100);

  pool.recycle(std::move(buffer));
  EXPECT_EQ(pool.nbSpareBuffers(), 1U);

  const RawBytes reused = pool.acquire();
  EXPECT_EQ(reused.data(), pData);
  EXPECT_TRUE(reused.empty());
  EXPECT_EQ(reused.capacity(), ChunkBufferPool::kBufferCapacity);
  EXPECT_EQ(pool.nbSpareBuffers(), 0U);
}

TEST(ChunkBufferPoolTest, OnlyKeepsBuffersOfItsCapacity) {
  ChunkBufferPool pool;
  pool.recycle(RawBytes{});
  pool.recycle(RawBytes(ChunkBufferPool::kBufferCapacity - 1U));
  pool.recycle(RawBytes(2U * ChunkBufferPool::kBufferCapacity));
  EXPECT_EQ(pool.nbSpareBuffers(), 0U);
}

TEST(ChunkBufferPoolTest, NumberOfBuffersIsBounded) {
  ChunkBufferPool pool;
  vector<RawBytes> buffers;
  for (uint32_t idx = 0; idx < ChunkBufferPool::kMaxSpareBuffers + 3U; ++idx) {
    buffers.push_back(pool.acquire());
  }
  for (RawBytes& buffer : buffers) {
    pool.recycle(std::move(buffer));
  }
  EXPECT_EQ(pool.nbSpareBuffers(), ChunkBufferPool::kMaxSpareBuffers);
}

TEST(ChunkBufferPoolTest, ReleasesTheBuffersNotUsedSinceTheLastCall) {
  ChunkBufferPool pool;
  pool.releaseUnused();
  EXPECT_EQ(pool.nbSpareBuffers(), 0U);

  // 'nbBuffers' buffers used at the same time.
  const auto useBuffers = [&pool](uint32_t nbBuffers) {
    vector<RawBytes> buffers;
    for (uint32_t idx = 0; idx < nbBuffers; ++idx) {
      buffers.push_back(pool.acquire());
    }
    for (RawBytes& buffer : buffers) {
      pool.recycle(std::move(buffer));
    }
  };

  useBuffers(5);
  pool.releaseUnused();
  EXPECT_EQ(pool.nbSpareBuffers(), 5U);

  useBuffers(2);
  useBuffers(1);
  pool.releaseUnused();
  EXPECT_EQ(pool.nbSpareBuffers(), 2U);

  useBuffers(3);
  pool.releaseUnused();
  EXPECT_EQ(pool.nbSpareBuffers(), 3U);

  pool.releaseUnused();
  EXPECT_EQ(pool.nbSpareBuffers(), 0U);
}

}  // namespace aeronet::http2
