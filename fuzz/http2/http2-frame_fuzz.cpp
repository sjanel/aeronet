#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>

#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"

namespace aeronet::http2 {
namespace {

using HeaderBytes = std::array<uint8_t, FrameHeader::kSize>;

// Parses the bytes from a heap buffer of exactly FrameHeader::kSize bytes: AddressSanitizer reports any read past them.
FrameHeader ParseExactSize(const HeaderBytes& bytes) {
  const auto buffer = std::make_unique<std::byte[]>(FrameHeader::kSize);
  std::memcpy(buffer.get(), bytes.data(), FrameHeader::kSize);
  return ParseFrameHeader(std::span<const std::byte>(buffer.get(), FrameHeader::kSize));
}

// The fields decoded byte by byte (RFC 9113 §4.1) match the 8-byte load of ParseFrameHeader, and writing the header
// back gives the same bytes, without the reserved bit.
void ParseThenWriteGivesSameBytes(const HeaderBytes& bytes) {
  const FrameHeader header = ParseExactSize(bytes);

  EXPECT_EQ(header.length(),
            (static_cast<uint32_t>(bytes[0]) << 16U) | (static_cast<uint32_t>(bytes[1]) << 8U) | bytes[2]);
  EXPECT_EQ(header.type(), static_cast<FrameType>(bytes[3]));
  EXPECT_EQ(header.flags(), bytes[4]);
  EXPECT_EQ(header.streamId(), (static_cast<uint32_t>(bytes[5] & 0x7FU) << 24U) |
                                   (static_cast<uint32_t>(bytes[6]) << 16U) | (static_cast<uint32_t>(bytes[7]) << 8U) |
                                   bytes[8]);

  HeaderBytes expected = bytes;
  expected[5] &= 0x7FU;
  std::array<std::byte, FrameHeader::kSize> written{};
  WriteFrameHeader(written.data(), header);
  EXPECT_EQ(std::bit_cast<HeaderBytes>(written), expected);

  EXPECT_EQ(FrameHeader(header.length(), header.type(), header.flags(), header.streamId()), header);
}

FUZZ_TEST(Http2FrameHeaderFuzz, ParseThenWriteGivesSameBytes)
    .WithSeeds({
        // SETTINGS ACK on the connection stream
        {HeaderBytes{0x00, 0x00, 0x00, 0x04, 0x01, 0x00, 0x00, 0x00, 0x00}},
        // DATA of the maximum length, END_STREAM, maximum stream id with the reserved bit set
        {HeaderBytes{0xFF, 0xFF, 0xFF, 0x00, 0x01, 0xFF, 0xFF, 0xFF, 0xFF}},
        // unknown type, all flags
        {HeaderBytes{0x00, 0x40, 0x00, 0xFE, 0xFF, 0x00, 0x00, 0x00, 0x01}},
    });

// A header built from its fields keeps them (the reserved bit of the stream id dropped), and survives a write and a
// parse.
void BuildThenParseKeepsFields(uint32_t length, uint8_t type, uint8_t flags, uint32_t streamId) {
  const FrameHeader header(length, static_cast<FrameType>(type), flags, streamId);

  EXPECT_EQ(header.length(), length);
  EXPECT_EQ(header.type(), static_cast<FrameType>(type));
  EXPECT_EQ(header.flags(), flags);
  EXPECT_EQ(header.streamId(), streamId & kMaxWindowSize);
  for (uint32_t bit = 0; bit < 8U; ++bit) {
    const auto flag = static_cast<uint8_t>(1U << bit);
    EXPECT_EQ(header.hasFlag(flag), (flags & flag) != 0);
  }

  std::array<std::byte, FrameHeader::kSize> written{};
  WriteFrameHeader(written.data(), header);
  EXPECT_EQ(ParseExactSize(std::bit_cast<HeaderBytes>(written)), header);
}

FUZZ_TEST(Http2FrameHeaderFuzz, BuildThenParseKeepsFields)
    .WithDomains(fuzztest::InRange<uint32_t>(0, FrameHeader::kMaxLength), fuzztest::Arbitrary<uint8_t>(),
                 fuzztest::Arbitrary<uint8_t>(), fuzztest::Arbitrary<uint32_t>());

}  // namespace
}  // namespace aeronet::http2
