#include "aeronet/http2-config.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <utility>

#include "aeronet/chrono-lite.hpp"

namespace {

using aeronet::Http2Config;

// ============================
// Default Values Tests
// ============================

TEST(Http2Config, DefaultValues) {
  Http2Config config;

  // RFC 9113 SETTINGS defaults
  EXPECT_EQ(config.headerTableSize, 4096U);
  EXPECT_FALSE(config.enablePush);
  EXPECT_EQ(config.maxConcurrentStreams, 100U);
  EXPECT_EQ(config.initialWindowSize, 1U << 20U);
  EXPECT_EQ(config.maxFrameSize, 16384U);
  EXPECT_EQ(config.maxHeaderListSize, 8192U);

  // Connection-level defaults
  EXPECT_EQ(config.connectionWindowSize, 1U << 20U);  // 1MB

  // Timeout defaults
  EXPECT_EQ(config.settingsTimeout, std::chrono::milliseconds{5000});
  EXPECT_EQ(config.pingInterval, std::chrono::milliseconds{30000});
  EXPECT_EQ(config.pingTimeout, std::chrono::milliseconds{10000});
  EXPECT_EQ(config.streamIdleTimeout, std::chrono::milliseconds{60000});

  // Other defaults
  EXPECT_EQ(config.maxStreamsPerConnection, 1000000U);
  EXPECT_EQ(config.maxResetStreams, 1000U);
  EXPECT_EQ(config.maxStreamPendingBytes, 4U << 20U);
  EXPECT_TRUE(config.enableH2c);
  EXPECT_FALSE(config.enableH2cUpgrade);  // deprecated, ignored
  EXPECT_TRUE(config.enablePriority);
  EXPECT_EQ(config.maxPriorityTreeDepth, 256U);
  EXPECT_EQ(config.maxRecycledRequests, 64U);
  EXPECT_FALSE(config.indexRequestPath);
}

// ============================
// Builder Pattern Tests
// ============================

TEST(Http2Config, BuilderPatternSettings) {
  Http2Config config = Http2Config{}
                           .withHeaderTableSize(8192)
                           .withEnablePush(true)
                           .withMergeUnknownRequestHeaders(false)
                           .withSendContentLengthHeader(false)
                           .withMaxConcurrentStreams(50)
                           .withInitialWindowSize(32768)
                           .withMaxFrameSize(32768)
                           .withMaxHeaderListSize(65536);

  EXPECT_EQ(config.headerTableSize, 8192U);
  EXPECT_TRUE(config.enablePush);
  EXPECT_FALSE(config.mergeUnknownRequestHeaders);
  EXPECT_FALSE(config.sendContentLengthHeader);
  EXPECT_EQ(config.maxConcurrentStreams, 50U);
  EXPECT_EQ(config.initialWindowSize, 32768U);
  EXPECT_EQ(config.maxFrameSize, 32768U);
  EXPECT_EQ(config.maxHeaderListSize, 65536U);
}

TEST(Http2Config, BuilderPatternConnection) {
  Http2Config config = Http2Config{}
                           .withConnectionWindowSize(2UL << 20U)
                           .withSettingsTimeout(std::chrono::milliseconds{10000})
                           .withPingInterval(std::chrono::milliseconds{30000})
                           .withPingTimeout(std::chrono::milliseconds{5000})
                           .withStreamIdleTimeout(std::chrono::milliseconds{120000})
                           .withMaxStreamsPerConnection(1000)
                           .withMaxResetStreams(500)
                           .withMaxStreamPendingBytes(2UL << 20U);

  EXPECT_EQ(config.connectionWindowSize, 2U << 20U);
  EXPECT_EQ(config.settingsTimeout, std::chrono::milliseconds{10000});
  EXPECT_EQ(config.pingInterval, std::chrono::milliseconds{30000});
  EXPECT_EQ(config.pingTimeout, std::chrono::milliseconds{5000});
  EXPECT_EQ(config.streamIdleTimeout, std::chrono::milliseconds{120000});
  EXPECT_EQ(config.maxStreamsPerConnection, 1000U);
  EXPECT_EQ(config.maxResetStreams, 500U);
  EXPECT_EQ(config.maxStreamPendingBytes, 2U << 20U);
}

TEST(Http2Config, BuilderPatternFeatures) {
  Http2Config config = Http2Config{}
                           .withEnableH2c(false)
                           .withEnableH2cUpgrade(false)
                           .withEnablePriority(false)
                           .withMaxPriorityTreeDepth(128)
                           .withMaxRecycledRequests(32)
                           .withIndexRequestPath(true);

  EXPECT_FALSE(config.enableH2c);
  EXPECT_FALSE(config.enableH2cUpgrade);
  EXPECT_FALSE(config.enablePriority);
  EXPECT_EQ(config.maxPriorityTreeDepth, 128U);
  EXPECT_EQ(config.maxRecycledRequests, 32U);
  EXPECT_TRUE(config.indexRequestPath);
}

TEST(Http2Config, BuilderChaining) {
  // All builder methods should return reference to same object
  Http2Config config;
  Http2Config& ref1 = config.withHeaderTableSize(1000);
  Http2Config& ref2 = ref1.withMaxConcurrentStreams(50);

  EXPECT_EQ(&config, &ref1);
  EXPECT_EQ(&config, &ref2);
}

// ============================
// Validation Tests - Valid Configs
// ============================

TEST(Http2Config, ValidateDefaultConfig) {
  Http2Config config;
  EXPECT_NO_THROW(config.validate());
}

TEST(Http2Config, ValidateMinMaxFrameSize) {
  Http2Config config = Http2Config{}.withMaxFrameSize(16384);  // RFC minimum
  EXPECT_NO_THROW(config.validate());
}

TEST(Http2Config, ValidateMaxMaxFrameSize) {
  Http2Config config = Http2Config{}.withMaxFrameSize(16777215);  // RFC maximum
  EXPECT_NO_THROW(config.validate());
}

TEST(Http2Config, ValidateMaxWindowSize) {
  Http2Config config = Http2Config{}.withInitialWindowSize(2147483647);  // 2^31 - 1
  EXPECT_NO_THROW(config.validate());
}

TEST(Http2Config, ValidateZeroMaxConcurrentStreams) {
  // Zero means peer cannot open streams - valid per RFC
  Http2Config config = Http2Config{}.withMaxConcurrentStreams(0);
  EXPECT_NO_THROW(config.validate());
}

TEST(Http2Config, ValidateZeroHeaderTableSize) {
  // Zero header table size disables dynamic table - valid per RFC
  Http2Config config = Http2Config{}.withHeaderTableSize(0);
  EXPECT_NO_THROW(config.validate());
}

// ============================
// Validation Tests - Invalid Configs
// ============================

TEST(Http2Config, ValidateMaxFrameSizeTooSmall) {
  Http2Config config = Http2Config{}.withMaxFrameSize(16383);  // Below RFC minimum
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(Http2Config, ValidateMaxFrameSizeTooLarge) {
  Http2Config config = Http2Config{}.withMaxFrameSize(16777216);  // Above RFC maximum
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(Http2Config, ValidateInitialWindowSizeTooLarge) {
  Http2Config config = Http2Config{}.withInitialWindowSize(2147483648U);  // 2^31
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(Http2Config, ValidateZeroInitialWindowSize) {
  Http2Config config = Http2Config{}.withInitialWindowSize(0);  // no DATA could ever be received
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(Http2Config, ValidateConnectionWindowSizeTooLarge) {
  Http2Config config = Http2Config{}.withConnectionWindowSize(2147483648U);  // 2^31
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(Http2Config, ValidateConnectionWindowSizeTooSmall) {
  // Starts at 65535 bytes on every connection, and no frame can reduce it (RFC 9113 §6.9.2).
  Http2Config config = Http2Config{}.withConnectionWindowSize(65534);
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(Http2Config, ValidateHeaderTableSizeTooLarge) {
  Http2Config config = Http2Config{}.withHeaderTableSize(65537U);  // Above internal limit
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(Http2Config, ValidateZeroMaxHeaderListSize) {
  Http2Config config = Http2Config{}.withMaxHeaderListSize(0);
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(Http2Config, ValidateZeroMaxPriorityTreeDepth) {
  Http2Config config = Http2Config{}.withMaxPriorityTreeDepth(0);
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(Http2Config, ValidateZeroMaxStreamPendingBytes) {
  Http2Config config = Http2Config{}.withMaxStreamPendingBytes(0);
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

// A connection always serves its first stream: 0 would behave like 1.
TEST(Http2Config, ValidateZeroMaxStreamsPerConnection) {
  EXPECT_THROW(Http2Config{}.withMaxStreamsPerConnection(0).validate(), std::invalid_argument);
  EXPECT_NO_THROW(Http2Config{}.withMaxStreamsPerConnection(1).validate());
}

// No timer is disabled with 0, which would make it expire at once: they must be positive, and
// std::chrono::milliseconds::max() never expires.
TEST(Http2Config, ValidateTimersArePositive) {
  using SetTimer = Http2Config& (Http2Config::*)(std::chrono::milliseconds);
  for (const SetTimer setTimer : {
           &Http2Config::withSettingsTimeout,
           &Http2Config::withPingInterval,
           &Http2Config::withPingTimeout,
           &Http2Config::withStreamIdleTimeout,
       }) {
    for (const std::chrono::milliseconds invalid :
         {std::chrono::milliseconds{0}, std::chrono::milliseconds{-1}, std::chrono::milliseconds::min()}) {
      Http2Config config;
      EXPECT_THROW((config.*setTimer)(invalid).validate(), std::invalid_argument);
    }
    for (const std::chrono::milliseconds valid : {std::chrono::milliseconds{1}, std::chrono::milliseconds::max()}) {
      Http2Config config;
      EXPECT_NO_THROW((config.*setTimer)(valid).validate());
    }
  }
}

// ============================
// Boundary Tests
// ============================

TEST(Http2Config, BoundaryMaxFrameSize) {
  // Test both boundaries
  Http2Config minConfig = Http2Config{}.withMaxFrameSize(16384);
  Http2Config maxConfig = Http2Config{}.withMaxFrameSize(16777215);

  EXPECT_NO_THROW(minConfig.validate());
  EXPECT_NO_THROW(maxConfig.validate());
}

TEST(Http2Config, BoundaryInitialWindowSize) {
  // Test both boundaries
  Http2Config minConfig = Http2Config{}.withInitialWindowSize(1);
  Http2Config maxConfig = Http2Config{}.withInitialWindowSize(2147483647);

  EXPECT_NO_THROW(minConfig.validate());
  EXPECT_NO_THROW(maxConfig.validate());
}

TEST(Http2Config, BoundaryConnectionWindowSize) {
  // Test both boundaries
  Http2Config minConfig = Http2Config{}.withConnectionWindowSize(65535);
  Http2Config maxConfig = Http2Config{}.withConnectionWindowSize(2147483647);

  EXPECT_NO_THROW(minConfig.validate());
  EXPECT_NO_THROW(maxConfig.validate());
}

// ============================
// Copy and Assignment Tests
// ============================

TEST(Http2Config, CopyConstruction) {
  Http2Config original = Http2Config{}.withHeaderTableSize(8192).withMaxConcurrentStreams(200);

  Http2Config copy{original};

  EXPECT_EQ(copy.headerTableSize, 8192U);
  EXPECT_EQ(copy.maxConcurrentStreams, 200U);
}

TEST(Http2Config, CopyAssignment) {
  Http2Config original = Http2Config{}.withHeaderTableSize(8192);
  Http2Config assigned;

  assigned = original;

  EXPECT_EQ(assigned.headerTableSize, 8192U);
}

TEST(Http2Config, MoveConstruction) {
  Http2Config original = Http2Config{}.withHeaderTableSize(8192);
  Http2Config moved{std::move(original)};

  EXPECT_EQ(moved.headerTableSize, 8192U);
}

}  // namespace
