#include "aeronet/internal/response-streamer.hpp"

#include <gtest/gtest.h>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "aeronet/compression-config.hpp"
#include "aeronet/compression-test-helpers.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/endian.hpp"
#include "aeronet/http-client-codec.hpp"
#include "aeronet/http-client-config.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/raw-chars.hpp"
#include "collecting-body-sink.hpp"

namespace aeronet::internal {

namespace {

struct StreamResult {
  HttpClientErrc error;
  bool failedAtEnd;            // every byte was accepted, finish() failed
  std::size_t trailingPieces;  // last accepted pieces, which decoded to nothing
  std::size_t refusedBytes;    // decoded by the refused piece
  std::string body;
};

// Streams `encoded` in pieces of `pieceSize` bytes.
StreamResult Stream(const HttpClientConfig& config, Encoding enc, std::string_view encoded, std::size_t pieceSize = 1) {
  HttpClientCodec codec(CompressionConfig{});
  ResponseStreamer streamer;
  test::CollectingBodySink sink;
  streamer.beginRequest(&sink, config, codec);
  streamer.beginExchange(false, false, false);
  HttpResponse head(http::StatusCodeOK);
  head.headerAddLine(http::ContentEncoding, GetEncodingStr(enc));
  bool stream = false;
  EXPECT_EQ(streamer.startResponse(head, {.contentType = {}, .size = encoded.size()}, true, stream),
            HttpClientErrc::noError);
  EXPECT_TRUE(stream);
  std::size_t trailingPieces = 0;
  for (std::size_t pos = 0; pos < encoded.size(); pos += pieceSize) {
    const std::size_t bodyCalls = sink.bodyCalls;
    if (!streamer.feed(encoded.substr(pos, pieceSize))) {
      return {
          .error = streamer.error(),
          .failedAtEnd = false,
          .trailingPieces = trailingPieces,
          .refusedBytes = codec.decompressOut.size(),
          .body = sink.body,
      };
    }
    trailingPieces = sink.bodyCalls == bodyCalls ? trailingPieces + 1 : 0;
  }
  const bool finished = streamer.finish(head);
  return {
      .error = streamer.error(),
      .failedAtEnd = !finished,
      .trailingPieces = trailingPieces,
      .refusedBytes = 0,
      .body = sink.body,
  };
}

// A valid coded body whose last bytes decode to nothing: the decoded size reaches its limit before the end of the
// input.
RawChars EncodeWithTrailer(Encoding enc, std::string_view payload) {
  if (enc == Encoding::br) {
    // The brotli encoder ends the stream with its last data: write an uncompressed meta-block (RFC 7932 §9.2), then an
    // empty last one.
    assert(!payload.empty() && payload.size() <= (1U << 16U));
    char header[sizeof(uint32_t)];
    WriteLE((static_cast<uint32_t>(payload.size() - 1U) << 4U) | (1U << 20U), header);
    RawChars encoded;
    encoded.append(std::string_view(header, 3));
    encoded.append(payload);
    encoded.push_back('\x03');
    return encoded;
  }
  RawChars encoded = test::Compress(enc, payload);
  if (enc == Encoding::zstd) {
    encoded.append(test::Compress(enc, ""));  // an empty frame
  }
  return encoded;  // gzip and deflate end with a checksum
}

}  // namespace

// The decoded size may reach maxDecompressedBytes, not more. The rest of the input is then decoded with no byte left.
TEST(ResponseStreamerTest, MaxDecompressedBytesBoundary) {
  const std::string payload = test::MakePatternedPayload(16UL * 1024UL);
  for (const Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    const RawChars encoded = EncodeWithTrailer(enc, payload);
    HttpClientConfig config;
    config.decompression.decoderChunkSize = 1024;
    config.decompression.maxExpansionRatio = 1e9;

    config.decompression.maxDecompressedBytes = payload.size();
    auto result = Stream(config, enc, encoded);
    EXPECT_EQ(result.error, HttpClientErrc::noError);
    EXPECT_TRUE(result.body == payload);
    EXPECT_GT(result.trailingPieces, 0U);

    config.decompression.maxDecompressedBytes = payload.size() - 1U;
    result = Stream(config, enc, encoded);
    EXPECT_EQ(result.error, HttpClientErrc::responseTooLarge);
    EXPECT_FALSE(result.failedAtEnd);
  }
}

// The sink gets all that a received piece decodes to, without waiting for the next one, even when it does not fit in
// the decoding buffer at first.
TEST(ResponseStreamerTest, EachPieceIsDeliveredWhole) {
  const std::string payload = test::MakePatternedPayload(40000);  // less than the 64 KiB window of the brotli body
  for (const Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    const RawChars encoded = EncodeWithTrailer(enc, payload);
    HttpClientConfig config;
    config.decompression.decoderChunkSize = 1024;
    const auto result = Stream(config, enc, encoded, encoded.size() - 1U);
    EXPECT_EQ(result.error, HttpClientErrc::noError);
    EXPECT_TRUE(result.body == payload);
    EXPECT_EQ(result.trailingPieces, 1U);
  }
}

// The decoded size may reach maxExpansionRatio times the coded size, not more. A body smaller than a decoder chunk is
// only checked against its own size at its end.
TEST(ResponseStreamerTest, MaxExpansionRatioBoundary) {
  const std::string payload = test::MakePatternedPayload(16UL * 1024UL);
  for (const Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    const RawChars encoded = test::Compress(enc, payload);
    const auto encodedSize = static_cast<double>(encoded.size());
    HttpClientConfig config;
    ASSERT_LT(encoded.size(), config.decompression.decoderChunkSize);

    // Half a byte away from the boundary, on each side: the product is not exact in floating point.
    config.decompression.maxExpansionRatio = (static_cast<double>(payload.size()) + 0.5) / encodedSize;
    auto result = Stream(config, enc, encoded);
    EXPECT_EQ(result.error, HttpClientErrc::noError);
    EXPECT_TRUE(result.body == payload);

    config.decompression.maxExpansionRatio = (static_cast<double>(payload.size()) - 0.5) / encodedSize;
    result = Stream(config, enc, encoded);
    EXPECT_EQ(result.error, HttpClientErrc::responseTooLarge);
    EXPECT_TRUE(result.failedAtEnd);
  }
}

// A corrupt body is told as such, even when its decoded size is within a decoder chunk of maxDecompressedBytes.
TEST(ResponseStreamerTest, CorruptBodyCloseToTheLimitIsMalformed) {
  const std::string payload = test::MakePatternedPayload(16UL * 1024UL);
  for (const Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    RawChars corrupt = test::Compress(enc, payload);
    corrupt.append("garbage");
    HttpClientConfig config;
    config.decompression.decoderChunkSize = 1024;
    config.decompression.maxExpansionRatio = 1e9;
    for (const std::size_t margin : {std::size_t{0}, std::size_t{1}, std::size_t{1} << 20U}) {
      config.decompression.maxDecompressedBytes = payload.size() + margin;
      const auto result = Stream(config, enc, corrupt, corrupt.size());
      EXPECT_EQ(result.error, HttpClientErrc::malformedResponse) << margin;
      EXPECT_FALSE(result.failedAtEnd) << margin;
      EXPECT_TRUE(result.body.empty()) << margin;
    }
  }
}

// The limit bounds the whole body: a bomb following decoded data only gets what this data left.
TEST(ResponseStreamerTest, BombAfterDecodedDataStopsAtTheLimit) {
  static constexpr std::size_t kLimit = 256UL * 1024UL;
  const RawChars payload = test::MakeMixedPayload(200UL * 1024UL, 2UL << 20U);
  for (const Encoding enc : test::SupportedEncodings()) {
    SCOPED_TRACE(GetEncodingStr(enc));
    const RawChars encoded = test::Compress(enc, std::string_view(payload));
    HttpClientConfig config;
    config.decompression.maxExpansionRatio = 1e9;
    config.decompression.maxDecompressedBytes = kLimit;
    const auto result = Stream(config, enc, encoded, 4096);
    EXPECT_EQ(result.error, HttpClientErrc::responseTooLarge);
    EXPECT_FALSE(result.body.empty());
    EXPECT_TRUE(std::string_view(payload).starts_with(result.body));
    // The decoders stop one byte beyond the limit.
    EXPECT_EQ(result.body.size() + result.refusedBytes, kLimit + 1U);
  }
}

}  // namespace aeronet::internal
