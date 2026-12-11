#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <utility>

#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/raw-bytes.hpp"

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

// The fields of a frame payload decoded byte by byte as RFC 9113 §6 lays them out.
class PayloadReader {
 public:
  explicit PayloadReader(const std::string& bytes) : _bytes(bytes) {}

  [[nodiscard]] std::size_t size() const noexcept { return _bytes.size(); }

  [[nodiscard]] uint32_t byteAt(std::size_t pos) const { return static_cast<uint8_t>(_bytes[pos]); }

  [[nodiscard]] uint32_t read32(std::size_t pos) const {
    return (byteAt(pos) << 24U) | (byteAt(pos + 1U) << 16U) | (byteAt(pos + 2U) << 8U) | byteAt(pos + 3U);
  }

 private:
  const std::string& _bytes;
};

// The parser of each frame type reads its payload as RFC 9113 §6 lays it out: the same fields, the same views of the
// payload, and the same verdict on its size and padding. The payload is in a heap buffer of exactly its size.
void PayloadParsersFollowTheRfcLayout(FrameType type, uint8_t flags, std::string bytes) {
  if (type == FrameType::Priority) {
    bytes.resize(5U);  // checked by the caller of ParsePriorityFrame
  }
  const auto buffer = std::make_unique<std::byte[]>(bytes.size());
  if (!bytes.empty()) {
    std::memcpy(buffer.get(), bytes.data(), bytes.size());
  }
  const std::span<const std::byte> payload(buffer.get(), bytes.size());
  const FrameHeader header(static_cast<uint32_t>(payload.size()), type, flags, 1U);
  const PayloadReader reader(bytes);
  const auto expectView = [&payload](std::span<const std::byte> view, std::size_t pos, std::size_t size) {
    EXPECT_EQ(view.data(), payload.data() + pos);
    EXPECT_EQ(view.size(), size);
  };

  switch (type) {
    case FrameType::Data: {
      DataFrame frame{};
      const FrameParseResult res = ParseDataFrame(header, payload, frame);
      if ((flags & FrameFlags::DataPadded) == 0) {
        ASSERT_EQ(res, FrameParseResult::Ok);
        expectView(frame.data, 0, payload.size());
      } else if (payload.empty()) {
        EXPECT_EQ(res, FrameParseResult::FrameSizeError);
      } else if (reader.byteAt(0) >= payload.size()) {
        EXPECT_EQ(res, FrameParseResult::InvalidPadding);
      } else {
        ASSERT_EQ(res, FrameParseResult::Ok);
        expectView(frame.data, 1, payload.size() - 1U - reader.byteAt(0));
      }
      break;
    }
    case FrameType::Headers: {
      HeadersFrame frame{};
      uint32_t streamDependency = 0;
      const FrameParseResult res = ParseHeadersFrame(header, payload, frame, streamDependency);
      std::size_t pos = 0;
      std::size_t padLength = 0;
      if ((flags & FrameFlags::HeadersPadded) != 0) {
        if (payload.empty()) {
          EXPECT_EQ(res, FrameParseResult::FrameSizeError);
          break;
        }
        padLength = reader.byteAt(0);
        pos = 1;
      }
      if ((flags & FrameFlags::HeadersPriority) != 0) {
        if (payload.size() < pos + 5U) {
          EXPECT_EQ(res, FrameParseResult::FrameSizeError);
          break;
        }
        EXPECT_EQ(streamDependency, reader.read32(pos) & 0x7FFFFFFFU);
        EXPECT_EQ(frame.exclusive, (reader.byteAt(pos) & 0x80U) != 0);
        EXPECT_EQ(frame.weightMinusOne, reader.byteAt(pos + 4U));
        pos += 5U;
      }
      if (pos + padLength > payload.size()) {
        EXPECT_EQ(res, FrameParseResult::InvalidPadding);
        break;
      }
      ASSERT_EQ(res, FrameParseResult::Ok);
      expectView(frame.headerBlockFragment(), pos, payload.size() - pos - padLength);
      break;
    }
    case FrameType::Priority: {
      const PriorityFrame frame = ParsePriorityFrame(payload);
      EXPECT_EQ(frame.streamDependency, reader.read32(0) & 0x7FFFFFFFU);
      EXPECT_EQ(frame.exclusive, (reader.byteAt(0) & 0x80U) != 0);
      EXPECT_EQ(frame.weightMinusOne, reader.byteAt(4));
      break;
    }
    case FrameType::RstStream: {
      RstStreamFrame frame{};
      const FrameParseResult res = ParseRstStreamFrame(payload, frame);
      if (payload.size() != 4U) {
        EXPECT_EQ(res, FrameParseResult::FrameSizeError);
        break;
      }
      ASSERT_EQ(res, FrameParseResult::Ok);
      EXPECT_EQ(static_cast<uint32_t>(frame.errorCode), reader.read32(0));
      break;
    }
    case FrameType::Ping: {
      PingFrame frame{};
      const FrameParseResult res = ParsePingFrame(header, payload, frame);
      if (payload.size() != 8U) {
        EXPECT_EQ(res, FrameParseResult::FrameSizeError);
        break;
      }
      ASSERT_EQ(res, FrameParseResult::Ok);
      EXPECT_EQ(frame.isAck, (flags & FrameFlags::PingAck) != 0);
      EXPECT_EQ(std::memcmp(frame.opaqueData, payload.data(), 8U), 0);
      break;
    }
    case FrameType::GoAway: {
      GoAwayFrame frame{};
      const FrameParseResult res = ParseGoAwayFrame(payload, frame);
      if (payload.size() < 8U) {
        EXPECT_EQ(res, FrameParseResult::FrameSizeError);
        break;
      }
      ASSERT_EQ(res, FrameParseResult::Ok);
      EXPECT_EQ(frame.lastStreamId, reader.read32(0) & 0x7FFFFFFFU);
      EXPECT_EQ(static_cast<uint32_t>(frame.errorCode), reader.read32(4));
      expectView(frame.debugData, 8, payload.size() - 8U);
      break;
    }
    case FrameType::WindowUpdate: {
      WindowUpdateFrame frame{};
      const FrameParseResult res = ParseWindowUpdateFrame(payload, frame);
      if (payload.size() != 4U) {
        EXPECT_EQ(res, FrameParseResult::FrameSizeError);
        break;
      }
      ASSERT_EQ(res, FrameParseResult::Ok);
      EXPECT_EQ(frame.windowSizeIncrement, reader.read32(0) & 0x7FFFFFFFU);
      break;
    }
    case FrameType::Continuation: {
      ContinuationFrame frame{};
      ParseContinuationFrame(header, payload, frame);
      EXPECT_EQ(frame.endHeaders, (flags & FrameFlags::ContinuationEndHeaders) != 0);
      expectView(frame.headerBlockFragment, 0, payload.size());
      break;
    }
    default:
      FAIL() << "no parser for frame type " << static_cast<int>(type);
  }
}

FUZZ_TEST(Http2FrameFuzz, PayloadParsersFollowTheRfcLayout)
    .WithDomains(fuzztest::ElementOf({FrameType::Data, FrameType::Headers, FrameType::Priority, FrameType::RstStream,
                                      FrameType::Ping, FrameType::GoAway, FrameType::WindowUpdate,
                                      FrameType::Continuation}),
                 fuzztest::Arbitrary<uint8_t>(), fuzztest::String().WithMaxSize(512))
    .WithSeeds({
        {FrameType::Data, FrameFlags::DataPadded,
         std::string("\x03"
                     "abcpad",
                     7)},
        {FrameType::Data, FrameFlags::DataPadded,
         std::string("\x03"
                     "abc",
                     4)},
        {FrameType::Headers, FrameFlags::HeadersPadded | FrameFlags::HeadersPriority,
         std::string("\x02\x80\x00\x00\x03\x0f\x82pp", 9)},
        {FrameType::GoAway, FrameFlags::None,
         std::string("\x80\x00\x00\x01\x00\x00\x00\x01"
                     "debug",
                     13)},
        {FrameType::WindowUpdate, FrameFlags::None, std::string("\xff\xff\xff\xff", 4)},
    });

// The frames written by the library are parsed back to the fields they were written with.
void WrittenFramesParseBack(uint32_t streamId, uint32_t value, uint8_t weight, bool flag, const std::string& data) {
  streamId &= kMaxWindowSize;
  const std::span<const std::byte> dataBytes = std::as_bytes(std::span<const char>(data));
  RawBytes out;
  const auto parseLast = [&out](std::size_t frameSize, FrameType type) {
    EXPECT_GE(out.size(), frameSize);
    const std::span<const std::byte> frame(out.data() + out.size() - frameSize, frameSize);
    const FrameHeader header = ParseFrameHeader(frame);
    EXPECT_EQ(header.type(), type);
    EXPECT_EQ(header.length(), frameSize - FrameHeader::kSize);
    return std::pair{header, frame.subspan(FrameHeader::kSize)};
  };

  {
    const std::size_t size =
        WriteHeadersFrameWithPriority(out, streamId, dataBytes, value & kMaxWindowSize, weight, flag, !flag, flag);
    const auto [header, payload] = parseLast(size, FrameType::Headers);
    EXPECT_EQ(header.streamId(), streamId);
    EXPECT_EQ(header.hasFlag(FrameFlags::HeadersEndStream), !flag);
    EXPECT_EQ(header.hasFlag(FrameFlags::HeadersEndHeaders), flag);
    HeadersFrame frame{};
    uint32_t streamDependency = 0;
    ASSERT_EQ(ParseHeadersFrame(header, payload, frame, streamDependency), FrameParseResult::Ok);
    EXPECT_EQ(streamDependency, value & kMaxWindowSize);
    EXPECT_EQ(frame.weightMinusOne, weight);
    EXPECT_EQ(frame.exclusive, flag);
    EXPECT_TRUE(std::ranges::equal(frame.headerBlockFragment(), dataBytes));
  }
  {
    const std::size_t size = WritePriorityFrame(out, streamId, value & kMaxWindowSize, weight, flag);
    const auto [header, payload] = parseLast(size, FrameType::Priority);
    ASSERT_EQ(payload.size(), 5U);
    const PriorityFrame frame = ParsePriorityFrame(payload);
    EXPECT_EQ(frame.streamDependency, value & kMaxWindowSize);
    EXPECT_EQ(frame.weightMinusOne, weight);
    EXPECT_EQ(frame.exclusive, flag);
  }
  {
    const std::size_t size = WriteRstStreamFrame(out, streamId, static_cast<ErrorCode>(value));
    const auto [header, payload] = parseLast(size, FrameType::RstStream);
    RstStreamFrame frame{};
    ASSERT_EQ(ParseRstStreamFrame(payload, frame), FrameParseResult::Ok);
    EXPECT_EQ(static_cast<uint32_t>(frame.errorCode), value);
  }
  {
    PingFrame ping{};
    std::memcpy(ping.opaqueData, data.data(), std::min<std::size_t>(data.size(), 8U));
    ping.isAck = flag;
    const std::size_t size = WritePingFrame(out, ping);
    const auto [header, payload] = parseLast(size, FrameType::Ping);
    PingFrame frame{};
    ASSERT_EQ(ParsePingFrame(header, payload, frame), FrameParseResult::Ok);
    EXPECT_EQ(frame.isAck, flag);
    EXPECT_EQ(std::memcmp(frame.opaqueData, ping.opaqueData, 8U), 0);
  }
  {
    const std::size_t size =
        WriteGoAwayFrame(out, streamId, static_cast<ErrorCode>(value), static_cast<ErrorMsg>(weight % 4U));
    const auto [header, payload] = parseLast(size, FrameType::GoAway);
    EXPECT_EQ(header.streamId(), 0U);
    GoAwayFrame frame{};
    ASSERT_EQ(ParseGoAwayFrame(payload, frame), FrameParseResult::Ok);
    EXPECT_EQ(frame.lastStreamId, streamId);
    EXPECT_EQ(static_cast<uint32_t>(frame.errorCode), value);
  }
  {
    const std::size_t size = WriteWindowUpdateFrame(out, streamId, value);
    const auto [header, payload] = parseLast(size, FrameType::WindowUpdate);
    WindowUpdateFrame frame{};
    ASSERT_EQ(ParseWindowUpdateFrame(payload, frame), FrameParseResult::Ok);
    EXPECT_EQ(frame.windowSizeIncrement, value & kMaxWindowSize);
  }
  {
    std::byte* pData = PrepareDataFrameGetStartPtr(out, streamId, static_cast<uint32_t>(data.size()), flag);
    if (!data.empty()) {
      std::memcpy(pData, data.data(), data.size());
    }
    const auto [header, payload] = parseLast(FrameHeader::kSize + data.size(), FrameType::Data);
    EXPECT_EQ(header.hasFlag(FrameFlags::DataEndStream), flag);
    DataFrame frame{};
    ASSERT_EQ(ParseDataFrame(header, payload, frame), FrameParseResult::Ok);
    EXPECT_TRUE(std::ranges::equal(frame.data, dataBytes));
  }
}

FUZZ_TEST(Http2FrameFuzz, WrittenFramesParseBack)
    .WithDomains(fuzztest::Arbitrary<uint32_t>(), fuzztest::Arbitrary<uint32_t>(), fuzztest::Arbitrary<uint8_t>(),
                 fuzztest::Arbitrary<bool>(), fuzztest::String().WithMaxSize(512));

}  // namespace
}  // namespace aeronet::http2
