#include "aeronet/http-server-config.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <string>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/decompression-config.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-view.hpp"
#include "aeronet/http-header.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/tcp-no-delay-mode.hpp"
#include "aeronet/zerocopy-mode.hpp"

#ifdef AERONET_ENABLE_HTTP2
#include "aeronet/http2-config.hpp"
#endif

namespace aeronet {

TEST(HttpServerConfigTest, WithGlobalHeadersShouldReplaceAllList) {
  HttpServerConfig config;
  config.withGlobalHeaders({{"X-Valid", "value"}, {"X-Custom", "value"}});
  EXPECT_EQ(config.globalHeaders.nbConcatenatedStrings(), 2U);
  config.withGlobalHeaders({{"X-Valid2", "value"}, {"X-Custom2", "value"}});
  EXPECT_EQ(config.globalHeaders.nbConcatenatedStrings(), 2U);
  config.withGlobalHeaders({});
  EXPECT_TRUE(config.globalHeaders.empty());

  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, WithGlobalHeadersFromRangeAndIteratorPair) {
  const http::Header headers[]{{"x-first", "1"}, {"x-second", ""}, {"x-third", "3"}};
  HttpServerConfig config;

  config.withGlobalHeaders(headers);
  EXPECT_EQ(config.globalHeaders.fullString(), "x-first: 1\r\nx-second: \r\nx-third: 3");

  config.withGlobalHeaders(std::begin(headers) + 1, std::end(headers));
  EXPECT_EQ(config.globalHeaders.fullString(), "x-second: \r\nx-third: 3");

  // Each element is a temporary http::Header, which must outlive its copy.
  config.withGlobalHeaders(std::views::iota(1, 3) | std::views::transform([](int nb) {
                             return http::Header("x-temporary-" + std::to_string(nb), std::string(100, 'v'));
                           }));
  const std::string value(100, 'v');
  EXPECT_EQ(config.globalHeaders.fullString(), "x-temporary-1: " + value + "\r\nx-temporary-2: " + value);

  const http::HeaderView invalid[]{{"x-valid", "1"}, {"x-invalid", "1\r\nx-injected: 1"}};
  EXPECT_THROW(config.withGlobalHeaders(invalid), std::invalid_argument);
}

TEST(HttpServerConfigTest, NoGlobalHeadersIsValidAndShouldNotAddDefaultOnes) {
  HttpServerConfig config;
  config.withGlobalHeaders({});
  EXPECT_TRUE(config.globalHeaders.empty());
  EXPECT_NO_THROW(config.validate());
  EXPECT_TRUE(config.globalHeaders.empty());
}

#ifdef AERONET_ENABLE_HTTP2
// HTTP/1.1 responses keep them, while they would make an HTTP/2 response malformed (RFC 9113 §8.2.2).
TEST(HttpServerConfigTest, Http2GlobalHeadersHaveNoConnectionSpecificField) {
  HttpServerConfig config;
  config.withGlobalHeaders({});
  config.addGlobalHeader({"Keep-Alive", "timeout=5"});
  config.addGlobalHeader({"X-Kept", "1"});
  config.addGlobalHeader({"Proxy-Connection", "keep-alive"});
  config.validate();

  EXPECT_EQ(config.globalHeaders.nbConcatenatedStrings(), 3U);
  EXPECT_EQ(config.http2GlobalHeaders(), (ConcatenatedHeaders{{"x-kept: 1"}}));

  // Computed again by each validation, as a configuration update can change the global headers.
  config.withGlobalHeaders({});
  config.addGlobalHeader({"Keep-Alive", "timeout=5"});
  config.validate();

  EXPECT_TRUE(config.http2GlobalHeaders().empty());
}
#endif

TEST(HttpServerConfigTest, AddGlobalHeader) {
  HttpServerConfig config;
  config.addGlobalHeader({"X-Test", "value"});
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, HeaderKey1) {
  HttpServerConfig config;
  config.withGlobalHeaders({{"X-Valid", "value"}, {"X-Custom", "value"}});

  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, HeaderKey2) {
  HttpServerConfig config;
  config.globalHeaders.append(":value");

  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, HeaderKey3) {
  HttpServerConfig config;
  config.globalHeaders.append("Invalid Char!: value");
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, HeaderKey4) {
  HttpServerConfig config;
  config.globalHeaders.append("Another@Invalid: value");  // invalid char '@'
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, HeaderValueShouldBeTrimmed) {
  HttpServerConfig config;
  config.globalHeaders.append("X-Test: value ");
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, ReservedGlobalHeaderShouldThrow) {
  HttpServerConfig config;
  config.globalHeaders.append("Content-Length: 10");
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, InvalidGlobalHeaderShouldThrow1) {
  HttpServerConfig config;
  config.globalHeaders.append("Invalid\nHeader: value");
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, InvalidGlobalHeaderShouldThrow2) {
  HttpServerConfig config;
  config.globalHeaders.append("X-Custom: value\x7F");  // DEL control char
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, InvalidGlobalHeaderShouldThrow3) {
  HttpServerConfig config;
  config.globalHeaders.append("X-Cust:om: value");
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, GlobalHeaderShouldContainHeaderSep1) {
  HttpServerConfig config;
  config.globalHeaders.append("InvalidNoColon");
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, GlobalHeaderShouldContainHeaderSep2) {
  HttpServerConfig config;
  config.globalHeaders.append("X-Custom:value");
  ASSERT_FALSE(config.globalHeaders.contains(http::HeaderSep));
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

// The value of a Location header is specific to each response, and the redirects of the server are built on a response
// that already starts with the global headers: a global one would be duplicated, and followed first by the clients.
TEST(HttpServerConfigTest, LocationAsGlobalHeaderShouldThrow) {
  for (std::string_view name : {"location", "Location", "LOCATION"}) {
    SCOPED_TRACE(name);

    HttpServerConfig config;
    config.addGlobalHeader({name, "/home"});
    EXPECT_THROW(config.validate(), std::invalid_argument);

    // Among other valid headers.
    HttpServerConfig other;
    other.addGlobalHeader({"X-Before", "1"});
    other.addGlobalHeader({name, "/home"});
    other.addGlobalHeader({"X-After", "2"});
    EXPECT_THROW(other.validate(), std::invalid_argument);

    HttpServerConfig appended;
    appended.globalHeaders.append(std::string(name) + ": /home");
    EXPECT_THROW(appended.validate(), std::invalid_argument);
  }
}

TEST(HttpServerConfigTest, LocationAsGlobalHeaderErrorMentionsTheHeader) {
  HttpServerConfig config;
  config.addGlobalHeader({"Location", "/home"});
  try {
    config.validate();
    FAIL() << "validate() should throw for a global location header";
  } catch (const std::invalid_argument& ex) {
    EXPECT_TRUE(std::string_view(ex.what()).contains("location")) << ex.what();
  }
}

// Content-Encoding describes the body of each response: a global one would also be on the error bodies of the server,
// and would not disable the automatic compression (a second content-encoding).
TEST(HttpServerConfigTest, ContentEncodingAsGlobalHeaderShouldThrow) {
  for (std::string_view name : {"content-encoding", "Content-Encoding"}) {
    SCOPED_TRACE(name);
    HttpServerConfig config;
    config.addGlobalHeader({"X-Before", "1"});
    config.addGlobalHeader({name, "gzip"});
    try {
      config.validate();
      FAIL() << "validate() should throw for a global content-encoding header";
    } catch (const std::invalid_argument& ex) {
      EXPECT_TRUE(std::string_view(ex.what()).contains("content-encoding")) << ex.what();
    }
  }
}

// Only the exact name is rejected.
TEST(HttpServerConfigTest, HeadersWithLocationInTheirNameAreValidGlobalHeaders) {
  HttpServerConfig config;
  config.addGlobalHeader({"Content-Location", "/home"});
  config.addGlobalHeader({"X-Location", "/home"});
  config.addGlobalHeader({"Locations", "/home"});
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, TooManyGlobalHeaders1) {
  HttpServerConfig config;
  const uint32_t nbGlobalHeaders = HttpServerConfig::kMaxGlobalHeaders + 1;
  std::unique_ptr<http::Header[]> headers = std::make_unique_for_overwrite<http::Header[]>(nbGlobalHeaders);
  for (uint32_t i = 0; i < nbGlobalHeaders; ++i) {
    headers[i] = http::Header("X-Header-" + std::to_string(i), "value");
  }
  config.withGlobalHeaders(headers.get(), headers.get() + nbGlobalHeaders);
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, TooManyGlobalHeaders2) {
  HttpServerConfig config;
  for (std::size_t i = 0; i < HttpServerConfig::kMaxGlobalHeaders + 1; ++i) {
    config.addGlobalHeader({"X-Header-" + std::to_string(i), "value"});
  }
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, InvalidGlobalHeaderValueWithControlChars) {
  HttpServerConfig config;
  config.globalHeaders.append("X-Test:value\x01");  // control char 0x01
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, CompressionConfig) {
  HttpServerConfig config;

#ifdef AERONET_ENABLE_ZLIB
  config.compression.zlib.level = 4;
  EXPECT_NO_THROW(config.validate());

  config.compression.zlib.level = 42;
  EXPECT_THROW(config.validate(), std::invalid_argument);
  config.compression.zlib.level = 1;  // reset
#endif

#ifdef AERONET_ENABLE_ZSTD
  config.compression.zstd.compressionLevel = 15;
  EXPECT_NO_THROW(config.validate());

  config.compression.zstd.compressionLevel = 30;
  EXPECT_THROW(config.validate(), std::invalid_argument);
#endif
}

TEST(HttpServerConfigTest, MaxPerEventReadBytesMustBePositive) {
  HttpServerConfig cfg;
  cfg.withMinReadChunkBytes(1024);

  EXPECT_THROW(cfg.withMaxPerEventReadBytes(0), std::invalid_argument);

  cfg.withMaxPerEventReadBytes(1024);
  EXPECT_NO_THROW(cfg.validate());

  EXPECT_THROW(cfg.withMaxPerEventReadBytes(1ULL << 34U), std::invalid_argument);
}

TEST(HttpServerConfig, MinReadChunkBytes) {
  HttpServerConfig cfg;
  cfg.withMinReadChunkBytes(0);
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
  EXPECT_THROW(cfg.withMinReadChunkBytes(1ULL << 34U), std::invalid_argument);
}

TEST(HttpServerConfig, MinReadChunkBytesGreaterThanMaxPerEventReadBytes) {
  HttpServerConfig cfg;
  cfg.withMinReadChunkBytes(2048);
  cfg.withMaxPerEventReadBytes(1024);
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(HttpServerConfig, ComputeReadChunkSizeReadsRemainingBudgetWithinReadSize) {
  HttpServerConfig cfg;
  cfg.withMinReadChunkBytes(4096).withMaxPerEventReadBytes(128UL << 10U);
  // A new connection reads minReadChunkBytes.
  EXPECT_EQ(cfg.computeReadChunkSize(0, 0), 4096U);
  EXPECT_EQ(cfg.computeReadChunkSize(0, 3), 32UL << 10U);
  EXPECT_EQ(cfg.computeReadChunkSize(0, 5), 128UL << 10U);
  // A read size beyond the remaining budget reads the remaining budget.
  EXPECT_EQ(cfg.computeReadChunkSize(0, 6), 128UL << 10U);
  EXPECT_EQ(cfg.computeReadChunkSize(100UL << 10U, 5), 28UL << 10U);
  EXPECT_EQ(cfg.computeReadChunkSize((128UL << 10U) - 4096U, 5), 4096U);
  // An almost exhausted budget still reads minReadChunkBytes.
  EXPECT_EQ(cfg.computeReadChunkSize((128UL << 10U) - 4095U, 5), 4096U);
  EXPECT_EQ(cfg.computeReadChunkSize((128UL << 10U) - 1U, 0), 4096U);
}

TEST(HttpServerConfig, ReadSizeIsCappedForLargeBudgets) {
  static constexpr std::size_t kMaxChunk = HttpServerConfig::kMaxReadChunkBytes;
  HttpServerConfig cfg;
  cfg.withMinReadChunkBytes(4096).withMaxPerEventReadBytes(std::numeric_limits<std::uint32_t>::max());
  EXPECT_EQ(cfg.readSize(0), 4096U);
  EXPECT_EQ(cfg.readSize(6), kMaxChunk);
  EXPECT_EQ(cfg.readSize(7), kMaxChunk);
  EXPECT_EQ(cfg.computeReadChunkSize(0, 6), kMaxChunk);
  EXPECT_EQ(cfg.computeReadChunkSize(1UL << 30U, 6), kMaxChunk);
  EXPECT_EQ(cfg.computeReadChunkSize(std::numeric_limits<std::uint32_t>::max() - kMaxChunk + 1U, 6), kMaxChunk - 1U);
  EXPECT_EQ(cfg.computeReadChunkSize(std::numeric_limits<std::uint32_t>::max() - 10U, 6), 4096U);

  // A minReadChunkBytes that is not a power of 2 is doubled up to kMaxReadChunkBytes exactly.
  cfg.withMinReadChunkBytes(5000);
  EXPECT_EQ(cfg.readSize(5), 5000UL << 5U);
  EXPECT_EQ(cfg.readSize(6), kMaxChunk);

  // A minReadChunkBytes above the cap is honored.
  cfg.withMinReadChunkBytes(2 * kMaxChunk).withMaxPerEventReadBytes(4 * kMaxChunk);
  EXPECT_NO_THROW(cfg.validate());
  EXPECT_EQ(cfg.readSize(0), 2 * kMaxChunk);
  EXPECT_EQ(cfg.computeReadChunkSize(0, 0), 2 * kMaxChunk);
  EXPECT_EQ(cfg.computeReadChunkSize(3 * kMaxChunk, 0), 2 * kMaxChunk);
}

TEST(HttpServerConfig, AdaptReadSizeShift) {
  HttpServerConfig cfg;
  cfg.withMinReadChunkBytes(4096).withMaxPerEventReadBytes(1UL << 20U);
  // A read filling the read size doubles it, up to kMaxReadChunkBytes.
  EXPECT_EQ(cfg.adaptReadSizeShift(0, 4096, 4096), 1U);
  EXPECT_EQ(cfg.adaptReadSizeShift(5, 128UL << 10U, 128UL << 10U), 6U);
  EXPECT_EQ(cfg.adaptReadSizeShift(6, HttpServerConfig::kMaxReadChunkBytes, HttpServerConfig::kMaxReadChunkBytes), 6U);
  // A full read cut by the budget, or raised to minReadChunkBytes at its end, keeps it.
  EXPECT_EQ(cfg.adaptReadSizeShift(5, 64UL << 10U, 64UL << 10U), 5U);
  EXPECT_EQ(cfg.adaptReadSizeShift(5, 4096, 4096), 5U);
  // A read filling at least a quarter of the requested size keeps it.
  EXPECT_EQ(cfg.adaptReadSizeShift(3, 32UL << 10U, (32UL << 10U) - 1U), 3U);
  EXPECT_EQ(cfg.adaptReadSizeShift(3, 32UL << 10U, 8UL << 10U), 3U);
  // A read filling less than a quarter of it halves it, down to minReadChunkBytes.
  EXPECT_EQ(cfg.adaptReadSizeShift(3, 32UL << 10U, (8UL << 10U) - 1U), 2U);
  EXPECT_EQ(cfg.adaptReadSizeShift(3, 4096, 1), 2U);
  EXPECT_EQ(cfg.adaptReadSizeShift(0, 4096, 1), 0U);

  // A minReadChunkBytes at the cap never grows.
  cfg.withMinReadChunkBytes(HttpServerConfig::kMaxReadChunkBytes);
  EXPECT_EQ(cfg.adaptReadSizeShift(0, HttpServerConfig::kMaxReadChunkBytes, HttpServerConfig::kMaxReadChunkBytes), 0U);
}

TEST(HttpServerConfigTest, InvalidKeepAliveTimeoutThrows) {
  HttpServerConfig config;
  config.withKeepAliveTimeout(std::chrono::milliseconds{-1});
  EXPECT_THROW(config.validate(), std::invalid_argument);
  // 0 made the maintenance re-arm the deadline of an HTTP/2 connection with streams in progress at now, forever.
  config.withKeepAliveTimeout(std::chrono::milliseconds{0});
  EXPECT_THROW(config.validate(), std::invalid_argument);
  config.withKeepAliveTimeout(std::chrono::milliseconds{1});
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, InvalidPollIntervalThrows) {
  HttpServerConfig config;
  config.withPollInterval(std::chrono::milliseconds{0});
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, InvalidHeaderReadTimeoutThrows) {
  HttpServerConfig config;
  config.withHeaderReadTimeout(std::chrono::milliseconds{-1});
  EXPECT_THROW(config.validate(), std::invalid_argument);
  config.withHeaderReadTimeout(std::chrono::milliseconds{0});
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, InvalidBodyReadTimeoutThrows) {
  HttpServerConfig config;
  config.withBodyReadTimeout(std::chrono::milliseconds{-1});
  EXPECT_THROW(config.validate(), std::invalid_argument);
  config.withBodyReadTimeout(std::chrono::milliseconds{0});
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, ReadTimeoutsAreDisabledByDefaultWithMax) {
  HttpServerConfig config;
  EXPECT_EQ(config.headerReadTimeout, std::chrono::milliseconds::max());
  EXPECT_EQ(config.bodyReadTimeout, std::chrono::milliseconds::max());
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, ReadTimeoutsAreNotBounded) {
  // Their deadlines saturate: any positive value is valid.
  HttpServerConfig config;
  config.withHeaderReadTimeout(std::chrono::hours{24 * 50});
  config.withBodyReadTimeout(std::chrono::milliseconds::max() - std::chrono::milliseconds{1});
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, InvalidLingeringCloseTimeoutThrows) {
  HttpServerConfig config;
  config.withLingeringCloseTimeout(std::chrono::milliseconds{-1});
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, ExcessiveLingeringCloseTimeoutThrows) {
  HttpServerConfig config;
  config.withLingeringCloseTimeout(std::chrono::milliseconds{std::chrono::hours{24 * 50}});
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, ExcessiveKeepAliveTimeoutThrows) {
  HttpServerConfig config;
  config.withKeepAliveTimeout(std::chrono::milliseconds{std::chrono::hours{24 * 50}});
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, LargeButValidTimeoutsPass) {
  HttpServerConfig config;
  // Just under 49 days should be fine
  config.withHeaderReadTimeout(std::chrono::milliseconds{std::chrono::hours{24 * 49}});
  config.withBodyReadTimeout(std::chrono::milliseconds{std::chrono::hours{24 * 49}});
  config.withKeepAliveTimeout(std::chrono::milliseconds{std::chrono::hours{24 * 49}});
  config.withLingeringCloseTimeout(std::chrono::milliseconds{std::chrono::hours{24 * 49}});
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, TooSmallOutboundBufferBytesThrows) {
  HttpServerConfig config;
  config.withMaxOutboundBufferBytes(64);  // less than minimum of 1kB
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, TooLargePollIntervalValueThrows) {
  HttpServerConfig config;
  config.withPollInterval(std::chrono::milliseconds{std::numeric_limits<int>::max()} + std::chrono::milliseconds{1});
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, AdaptivePollTimeoutValidPolicy) {
  HttpServerConfig config;
  config.withPollInterval(std::chrono::milliseconds{10}).withPollIntervalFactors(0.0F, 8.0F);

  EXPECT_EQ(config.pollIntervalMinFactor, 0.0F);
  EXPECT_EQ(config.pollIntervalMaxFactor, 8.0F);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, AdaptivePollTimeoutValidationRejectsInvalidPolicy) {
  {
    HttpServerConfig config;
    config.withPollIntervalFactors(-0.1F, 1.0F);
    EXPECT_THROW(config.validate(), std::invalid_argument);
  }
  {
    HttpServerConfig config;
    config.withPollIntervalFactors(1.1F, 2.0F);
    EXPECT_THROW(config.validate(), std::invalid_argument);
  }
  {
    HttpServerConfig config;
    config.withPollIntervalFactors(0.5F, 0.9F);
    EXPECT_THROW(config.validate(), std::invalid_argument);
  }
  {
    HttpServerConfig config;
    config.withPollIntervalFactors(std::numeric_limits<float>::quiet_NaN(), 2.0F);
    EXPECT_THROW(config.validate(), std::invalid_argument);
  }
  {
    HttpServerConfig config;
    config.withPollIntervalFactors(0.0F, std::numeric_limits<float>::infinity());
    EXPECT_THROW(config.validate(), std::invalid_argument);
  }
  {
    HttpServerConfig config;
    config.withPollInterval(std::chrono::milliseconds{std::numeric_limits<int>::max() / 2})
        .withPollIntervalFactors(0.0F, 3.0F);
    EXPECT_THROW(config.validate(), std::invalid_argument);
  }
}

TEST(HttpServerConfigTest, HeaderBodyLimits) {
  HttpServerConfig cfg;
  cfg.maxHeaderBytes = 10;
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
  cfg.maxHeaderBytes = 1024;
  cfg.maxBodyBytes = 0;
  EXPECT_THROW(cfg.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, WithDecompressionConfig) {
  HttpServerConfig config;
  DecompressionConfig decfg;
  decfg.enable = true;
  decfg.decoderChunkSize = 1024;
  decfg.maxDecompressedBytes = 10UL * 1024 * 1024;
  config.withRequestDecompression(decfg);
#if defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZSTD)
  EXPECT_NO_THROW(config.validate());
#else
  EXPECT_THROW(config.validate(), std::invalid_argument);
#endif

  EXPECT_EQ(config.decompression.enable, true);
  EXPECT_EQ(config.decompression.decoderChunkSize, 1024U);
  EXPECT_EQ(config.decompression.maxDecompressedBytes, 10UL * 1024 * 1024);
}

TEST(HttpServerConfigTest, CachedConnections) {
  HttpServerConfig config;
  config.withMaxCachedConnections(0);
  EXPECT_EQ(config.maxCachedConnections, 0U);
  EXPECT_NO_THROW(config.validate());

  config.withMaxCachedConnections(100);
  EXPECT_EQ(config.maxCachedConnections, 100U);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, MaxAcceptBatchSizeShouldNotBeZero) {
  HttpServerConfig config;
  config.withMaxAcceptBatchSize(0);
  EXPECT_EQ(config.maxAcceptBatchSize, 0U);
  EXPECT_THROW(config.validate(), std::invalid_argument);               // 0 is not a valid value for maxAcceptBatchSize
  config.withMaxAcceptBatchSize(std::numeric_limits<uint32_t>::max());  // no limit
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, SocketSendBufferBytesShouldFitInAnInt) {
  HttpServerConfig config;
  EXPECT_EQ(config.socketSendBufferBytes, 0U);  // system default
  config.withSocketSendBufferBytes(64U << 10U);
  EXPECT_EQ(config.socketSendBufferBytes, 64U << 10U);
  EXPECT_EQ(config.maxFileLoadThreads, 4U);
  config.withMaxFileLoadThreads(0);
  EXPECT_EQ(config.maxFileLoadThreads, 0U);
  EXPECT_NO_THROW(config.validate());
  config.withSocketSendBufferBytes(static_cast<std::uint32_t>(std::numeric_limits<int>::max()));
  EXPECT_NO_THROW(config.validate());
  config.withSocketSendBufferBytes(static_cast<std::uint32_t>(std::numeric_limits<int>::max()) + 1U);
  EXPECT_THROW(config.validate(), std::invalid_argument);  // SO_SNDBUF takes an int
}

TEST(HttpServerConfigTest, ZeroCopyMinBytesShouldNotBeZero) {
  HttpServerConfig config;
  config.zerocopyMinBytes = 0;

  EXPECT_THROW(config.validate(), std::invalid_argument);

  config.zerocopyMinBytes = 1;
  config.validate();

  config.zerocopyMinBytes = 0;
  config.withZerocopyMode(ZerocopyMode::Disabled);
  config.validate();
}

TEST(HttpServerConfigTest, MaxPerEventReadBytesShouldNotBeZero) {
  HttpServerConfig config;
  EXPECT_THROW(config.withMaxPerEventReadBytes(0), std::invalid_argument);
  config.maxPerEventReadBytes = 0;
  EXPECT_EQ(config.maxPerEventReadBytes, 0U);
  EXPECT_THROW(config.validate(), std::invalid_argument);  // 0 is not a valid value for maxPerEventReadBytes
}

// ============================
// Zerocopy configuration tests
// ============================

TEST(HttpServerConfigTest, ZerocopyModeDefault) {
  HttpServerConfig config;
  // Default should be Opportunistic
  EXPECT_EQ(config.zerocopyMode, ZerocopyMode::Opportunistic);
  EXPECT_EQ(config.maxZerocopyPendingBytes, 4U << 20U);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, ZerocopyPendingLimit) {
  HttpServerConfig config;
  config.withMaxZerocopyPendingBytes(8U << 20U);
  EXPECT_EQ(config.maxZerocopyPendingBytes, 8U << 20U);
  EXPECT_NO_THROW(config.validate());

  config.withMaxZerocopyPendingBytes(1023);
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, ZerocopyModeDisabled) {
  HttpServerConfig config;
  config.withZerocopyMode(ZerocopyMode::Disabled);
  EXPECT_EQ(config.zerocopyMode, ZerocopyMode::Disabled);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, ZerocopyModeOpportunistic) {
  HttpServerConfig config;
  config.withZerocopyMode(ZerocopyMode::Opportunistic);
  EXPECT_EQ(config.zerocopyMode, ZerocopyMode::Opportunistic);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, ZerocopyModeEnabled) {
  HttpServerConfig config;
  config.withZerocopyMode(ZerocopyMode::Enabled);
  EXPECT_EQ(config.zerocopyMode, ZerocopyMode::Enabled);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, ZerocopyModeBuilderChaining) {
  // Verify builder pattern chaining works correctly
  HttpServerConfig config = HttpServerConfig{}.withPort(8080).withZerocopyMode(ZerocopyMode::Enabled).withTcpNoDelay();

  EXPECT_EQ(config.port, 8080U);
  EXPECT_EQ(config.zerocopyMode, ZerocopyMode::Enabled);
  EXPECT_EQ(config.tcpNoDelay, TcpNoDelayMode::Enabled);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, WithTcpNoDelayMode) {
  HttpServerConfig config;
  config.withTcpNoDelay(true);
  EXPECT_EQ(config.tcpNoDelay, TcpNoDelayMode::Enabled);
  EXPECT_NO_THROW(config.validate());

  config.withTcpNoDelay(false);
  EXPECT_EQ(config.tcpNoDelay, TcpNoDelayMode::Disabled);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, HttpsRedirectDefaultsDisabled) {
  HttpServerConfig config;
  EXPECT_FALSE(config.httpsRedirect.enabled());
  EXPECT_EQ(config.httpsRedirect.targetPort, 0);
  EXPECT_EQ(config.httpsRedirect.statusCode, http::StatusCodeMovedPermanently);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, WithHttpsRedirectDefaultArgs) {
  HttpServerConfig config;
  config.withHttpsRedirect();
  EXPECT_TRUE(config.httpsRedirect.enabled());
  EXPECT_EQ(config.httpsRedirect.targetPort, 443);
  EXPECT_EQ(config.httpsRedirect.statusCode, http::StatusCodeMovedPermanently);
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, WithHttpsRedirectBuilder) {
  HttpServerConfig config;

  for (http::StatusCode statusCode : {
           http::StatusCodeMovedPermanently,
           http::StatusCodeFound,
           http::StatusCodeTemporaryRedirect,
           http::StatusCodePermanentRedirect,
       }) {
    config.withHttpsRedirect(8443, statusCode);
    EXPECT_TRUE(config.httpsRedirect.enabled());
    EXPECT_EQ(config.httpsRedirect.targetPort, 8443);
    EXPECT_EQ(config.httpsRedirect.statusCode, statusCode);
    EXPECT_NO_THROW(config.validate());
  }
}

TEST(HttpServerConfigTest, HttpsRedirectZeroPortDisablesAndValidates) {
  HttpServerConfig config;
  config.withHttpsRedirect(0);  // 0 disables the redirect entirely (no error)
  EXPECT_FALSE(config.httpsRedirect.enabled());
  EXPECT_NO_THROW(config.validate());
}

TEST(HttpServerConfigTest, HttpsRedirectRejectsNonRedirectStatus) {
  HttpServerConfig config;
  config.withHttpsRedirect(443, http::StatusCodeOK);
  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, ConnectAllowListCannotContainStarWithOtherHosts) {
  HttpServerConfig config;

  config.withConnectAllowlist({"www.example.com", "www.example2.com"});

  EXPECT_NO_THROW(config.validate());

  config.withConnectAllowlist({"*"});

  EXPECT_NO_THROW(config.validate());

  config.withConnectAllowlist({"*", "www.example.com"});

  EXPECT_THROW(config.validate(), std::invalid_argument);
}

TEST(HttpServerConfigTest, ConnectAllowListFromRangeAndIteratorPair) {
  const std::string hosts[]{"a.example.com", "b.example.com", "c.example.com"};
  HttpServerConfig config;

  config.withConnectAllowlist(hosts);

  EXPECT_EQ(config.connectAllowlist.nbConcatenatedStrings(), 3U);

  // Replaces the previous entries, the end iterator being excluded.
  config.withConnectAllowlist(std::begin(hosts) + 1, std::end(hosts));

  EXPECT_EQ(config.connectAllowlist.nbConcatenatedStrings(), 2U);
  EXPECT_FALSE(config.connectAllowlist.containsCI("a.example.com"));
  EXPECT_TRUE(config.connectAllowlist.containsCI("b.example.com"));
  EXPECT_TRUE(config.connectAllowlist.containsCI("c.example.com"));

  config.withConnectAllowlist(std::begin(hosts), std::begin(hosts));

  EXPECT_TRUE(config.connectAllowlist.empty());
}

#ifdef AERONET_ENABLE_HTTP2
TEST(HttpServerConfigTest, WithHttp2Config) {
  HttpServerConfig config;
  Http2Config http2cfg;
  http2cfg.enable = true;
  http2cfg.maxConcurrentStreams = 100;
  http2cfg.initialWindowSize = 65536;
  config.withHttp2(http2cfg);
  EXPECT_NO_THROW(config.validate());

  config.enableHttp2(false);
  EXPECT_FALSE(config.http2.enable);
}
#endif

}  // namespace aeronet
