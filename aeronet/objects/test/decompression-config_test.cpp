#include "aeronet/decompression-config.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <limits>
#include <stdexcept>

namespace aeronet {

TEST(DecompressionConfigTest, ValidDefault) {
  DecompressionConfig cfg;

  EXPECT_NO_THROW(cfg.validate());  // default should not throw

  cfg.enable = false;
  EXPECT_NO_THROW(cfg.validate());

  cfg.enable = true;
#if defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZSTD)
  EXPECT_NO_THROW(cfg.validate());
#else
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
#endif
}

TEST(DecompressionConfigTest, DecompressionChecks) {
  DecompressionConfig cfg;
  cfg.decoderChunkSize = 0;
#if defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZSTD)
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
#else
  EXPECT_NO_THROW(cfg.validate());
#endif
  cfg.decoderChunkSize = 1024;
  cfg.maxDecompressedBytes = 512;
#if defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZSTD)
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
#else
  EXPECT_NO_THROW(cfg.validate());
#endif
}

TEST(DecompressionConfigTest, InvalidDecoderChunkSize) {
  DecompressionConfig cfg;

  cfg.enable = true;
  cfg.decoderChunkSize = 0;

  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(DecompressionConfigTest, InvalidDecoderChunkSizeShouldNotThrowIfDisabled) {
  DecompressionConfig cfg;

  cfg.enable = false;
  cfg.decoderChunkSize = 0;

  EXPECT_NO_THROW(cfg.validate());
}

TEST(DecompressionConfigTest, MaxDecompressedBytesZeroIsInfinite) {
  DecompressionConfig cfg;

  cfg.enable = true;
  cfg.decoderChunkSize = 1024;
  cfg.maxDecompressedBytes = std::numeric_limits<std::size_t>::max();

#if defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZSTD)
  EXPECT_NO_THROW(cfg.validate());
#else
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
#endif
}

TEST(DecompressionConfigTest, InvalidMaxDecompressedBytes) {
  DecompressionConfig cfg;

  cfg.enable = true;
  cfg.decoderChunkSize = 1024;
  cfg.maxDecompressedBytes = 512;

  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(DecompressionConfigTest, InvalidMaxExpansionRatio) {
  DecompressionConfig cfg;

  cfg.enable = true;
  cfg.maxExpansionRatio = -1.0;

  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(DecompressionConfigTest, ValidMaxCompressedBytes) {
  DecompressionConfig cfg;

  cfg.enable = true;
  cfg.maxCompressedBytes = static_cast<std::size_t>(1) * 1024UL * 1024UL * 1024UL;  // 1 GB

#if defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZSTD)
  EXPECT_NO_THROW(cfg.validate());
#else
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
#endif
}

TEST(DecompressionConfigTest, InvalidMaxCompressedBytes) {
  DecompressionConfig cfg;

  cfg.enable = true;
  cfg.maxCompressedBytes = static_cast<std::size_t>(256) * 1024UL * 1024UL * 1024UL * 1024UL;  // 256 TB

  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(DecompressionConfigTest, PlainBytesLimitIsTheTighterOne) {
  DecompressionConfig cfg;
  cfg.maxDecompressedBytes = 1000;
  cfg.maxExpansionRatio = 10.0;

  EXPECT_EQ(cfg.computePlainBytesLimit(0), 0U);
  EXPECT_EQ(cfg.computePlainBytesLimit(1), 10U);
  EXPECT_EQ(cfg.computePlainBytesLimit(99), 990U);
  EXPECT_EQ(cfg.computePlainBytesLimit(100), 1000U);
  EXPECT_EQ(cfg.computePlainBytesLimit(101), 1000U);

  // Rounded down: a fraction of a byte is not allowed.
  cfg.maxExpansionRatio = 1.5;
  EXPECT_EQ(cfg.computePlainBytesLimit(3), 4U);
}

TEST(DecompressionConfigTest, PlainBytesLimitDoesNotOverflow) {
  static constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
  DecompressionConfig cfg;
  cfg.maxExpansionRatio = 1e30;
  EXPECT_EQ(cfg.computePlainBytesLimit(1), cfg.maxDecompressedBytes);
  EXPECT_EQ(cfg.computePlainBytesLimit(kMax), cfg.maxDecompressedBytes);

  // No absolute limit: only the ratio bounds the decoded size.
  cfg.maxDecompressedBytes = kMax;
  EXPECT_EQ(cfg.computePlainBytesLimit(1), kMax);
  cfg.maxExpansionRatio = 2.0;
  EXPECT_EQ(cfg.computePlainBytesLimit(21), 42U);
}

}  // namespace aeronet