#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "aeronet/avx2.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-frame.hpp"
#include "aeronet/websocket-utf8.hpp"
#include "websocket-fuzz-reference.hpp"

namespace aeronet::websocket::fuzz {
namespace {

using Status = FrameParseResult::Status;

// The bytes of a payload of 'size' bytes: no period divides the masking key or the SIMD blocks.
std::string Pattern(std::size_t size) {
  std::string pattern(size, '\0');
  for (std::size_t pos = 0; pos < size; ++pos) {
    pattern[pos] = static_cast<char>((pos * 7U) % 251U);
  }
  return pattern;
}

// Checks ParseFrame() on 'bytes', alone in a heap buffer, against the layout of RFC 6455 §5.2.
void ExpectParsedLikeTheReference(std::string_view bytes, uint64_t maxPayloadSize, bool isServerSide, bool allowRsv1) {
  const ExactBuffer buffer(bytes);
  const FrameParseResult result = ParseFrame(buffer.bytes(), maxPayloadSize, isServerSide, allowRsv1);
  const ReferenceFrame expected = ReferenceParseFrame(bytes, maxPayloadSize, isServerSide, allowRsv1);
  ASSERT_EQ(result.status, expected.status) << "of " << bytes.size() << " bytes";
  EXPECT_EQ(result.pErrorMessage != nullptr,
            expected.status == Status::ProtocolError || expected.status == Status::PayloadTooLarge);
  if (result.status != Status::Complete) {
    EXPECT_EQ(result.bytesConsumed, 0U);
    return;
  }
  const FrameHeader& header = result.header;
  EXPECT_EQ(static_cast<uint8_t>(header.opcode), expected.opcode);
  EXPECT_EQ(header.fin, expected.fin);
  EXPECT_EQ(header.rsv1, expected.rsv1);
  EXPECT_EQ(header.masked, isServerSide);
  EXPECT_EQ(result.bytesConsumed, expected.size);
  EXPECT_EQ(header.payloadLength, expected.payload.size());
  EXPECT_EQ(header.headerSize() + header.payloadLength, expected.size);
  ASSERT_EQ(result.payload.size(), expected.payload.size());
  EXPECT_EQ(result.payload.data() + result.payload.size(), buffer.bytes().data() + expected.size);

  // Built again from its fields, the frame has the same bytes.
  RawBytes built;
  BuildFrame(built, header.opcode, AsBytes(expected.payload), header.fin, header.masked, header.maskingKey,
             header.rsv1);
  EXPECT_EQ(AsStr(built), bytes.substr(0, expected.size));
}

// Any bytes are parsed as RFC 6455 and RFC 7692 lay out a frame, whatever the number of them received: a frame is
// refused, or complete, as soon as its bytes tell it.
void ParseFollowsTheRfcLayout(std::string bytes, uint64_t maxPayloadSize, bool isServerSide, bool allowRsv1,
                              bool rightMask) {
  if (rightMask && bytes.size() >= 2U) {
    bytes[1] = static_cast<char>(isServerSide ? bytes[1] | '\x80' : bytes[1] & '\x7F');
  }
  for (std::size_t size = 0; size < std::min<std::size_t>(bytes.size(), kMaxFrameHeaderSize + 2U); ++size) {
    ASSERT_NO_FATAL_FAILURE(
        ExpectParsedLikeTheReference(std::string_view(bytes).substr(0, size), maxPayloadSize, isServerSide, allowRsv1));
  }
  ASSERT_NO_FATAL_FAILURE(ExpectParsedLikeTheReference(bytes, maxPayloadSize, isServerSide, allowRsv1));
}

constexpr uint64_t kNoLimit = std::numeric_limits<uint64_t>::max();

std::vector<std::tuple<std::string, uint64_t, bool, bool, bool>> ParseSeeds() {
  const auto bytes = []<std::size_t N>(const char (&str)[N]) { return std::string(str, N - 1U); };
  return {
      {bytes("\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58"), 100, true, false, true},  // RFC 6455 §5.7
      {bytes("\x81\x05Hello\x89\x00"), 100, false, false, true},
      {bytes("\xc1\x03\x01\x02\x03"), 100, false, true, true},
      {bytes("\xc0\x00"), 100, false, true, true},
      {bytes("\x88\x02\x03\xe8"), 100, false, false, true},
      {bytes("\x8a\x7e\x00\x7e"), 1000, false, false, true},
      {bytes("\x09\x00"), 100, false, false, true},
      {bytes("\x82\x7e\x00\x7d"), 1000, false, false, true},
      {bytes("\x82\x7f\x00\x00\x00\x00\x00\x00\xff\xff"), kNoLimit, false, false, true},
      {bytes("\x82\xff\x7f\xff\xff\xff\xff\xff\xff\xff\x01\x02\x03\x04payload"), kNoLimit, true, false, true},
      {bytes("\x82\x7f\x80\x00\x00\x00\x00\x00\x00\x00"), kNoLimit, false, false, true},
      {bytes("\x82\x7e\x01\x00").append(256, 'a'), 256, false, false, true},
  };
}

FUZZ_TEST(WebSocketFrameFuzz, ParseFollowsTheRfcLayout)
    .WithDomains(fuzztest::String(),
                 fuzztest::OneOf(fuzztest::InRange<uint64_t>(1, 1000), fuzztest::Arbitrary<uint64_t>()),
                 fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>())
    .WithSeeds(ParseSeeds);

// A frame built from its fields, in one go or its header first, has the bytes that RFC 6455 §5.2 lays out, and is
// parsed back to these fields. The payload is masked with the same result at any alignment, in place or copied.
void BuiltFramesParseBack(Opcode opcode, uint32_t payloadSize, bool fin, bool shouldMask, MaskingKey maskingKey,
                          bool rsv1, uint32_t offset) {
  const std::string payload = Pattern(payloadSize);
  RawBytes frame;
  BuildFrame(frame, opcode, AsBytes(payload), fin, shouldMask, maskingKey, rsv1);
  const ReferenceFrame parsed = ReferenceParseFrame(AsStr(frame), kNoLimit, shouldMask, true);
  ASSERT_EQ(parsed.status, Status::Complete);
  EXPECT_EQ(parsed.size, frame.size());
  EXPECT_EQ(parsed.opcode, static_cast<uint8_t>(opcode));
  EXPECT_EQ(parsed.fin, fin);
  EXPECT_EQ(parsed.rsv1, rsv1);
  EXPECT_EQ(parsed.payload, payload);
  ASSERT_NO_FATAL_FAILURE(ExpectParsedLikeTheReference(AsStr(frame), kNoLimit, shouldMask, true));

  const std::string wirePayload = shouldMask ? ReferenceMask(payload, MaskingKeyBytes(maskingKey)) : payload;
  if (fin) {
    RawBytes header;
    BuildFrameHeader(header, opcode, payloadSize, shouldMask, maskingKey, rsv1);
    EXPECT_EQ(std::string(AsStr(header)).append(wirePayload), AsStr(frame));
  }
  if (shouldMask) {
    const ExactBuffer copied(payload, offset);
    const ExactBuffer masked(payload, offset / 2U);
    EXPECT_EQ(AppendMasked(copied.bytes(), masked.bytes().data(), maskingKey),
              masked.bytes().data() + masked.bytes().size());
    EXPECT_EQ(AsStr(masked.bytes()), wirePayload);
    ApplyMask(copied.bytes(), maskingKey);
    EXPECT_EQ(AsStr(copied.bytes()), wirePayload);
  }
}

FUZZ_TEST(WebSocketFrameFuzz, BuiltFramesParseBack)
    .WithDomains(fuzztest::ElementOf({Opcode::Text, Opcode::Binary}),
                 fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 300), fuzztest::InRange<uint32_t>(65500, 65600)),
                 fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<MaskingKey>(),
                 fuzztest::Arbitrary<bool>(), fuzztest::InRange<uint32_t>(0, 64));

// Any payload of a Close frame is read as RFC 6455 §5.5.1 and §7.4 define it, the reason being a view of it.
void ClosePayloadsFollowTheRfc(const std::string& payload) {
  const ExactBuffer buffer(payload);
  const ClosePayload result = ParseClosePayload(buffer.bytes());
  const ReferenceClose expected = ReferenceParseClose(payload);
  EXPECT_EQ(result.pErrorMessage == nullptr, expected.valid);
  EXPECT_EQ(static_cast<uint16_t>(result.code), expected.code);
  EXPECT_EQ(result.reason, expected.reason);
}

FUZZ_TEST(WebSocketFrameFuzz, ClosePayloadsFollowTheRfc)
    .WithDomains(fuzztest::String().WithMaxSize(kMaxControlFramePayload))
    .WithSeeds({{std::string()},
                {std::string("\x03")},
                {std::string("\x03\xe8")},
                {std::string("\x03\xedno status")},
                {std::string("\x03\xf4\xc3\xa9t\xc3\xa9")},
                {std::string("\x0f\xa0\xc3")},
                {std::string("\x13\x88")}});

// A Close frame holds its code, when it may be sent, and the longest part of its reason that fits in a control frame
// without splitting a code point.
void BuiltCloseFramesParseBack(uint16_t code, const std::vector<std::string>& reasonParts, bool shouldMask,
                               MaskingKey maskingKey) {
  std::string reason;
  for (const std::string& part : reasonParts) {
    reason.append(part);
  }
  if (!ReferenceIsUtf8(reason)) {
    return;  // a precondition
  }
  RawBytes frame;
  BuildCloseFrame(frame, static_cast<CloseCode>(code), reason, shouldMask, maskingKey);
  const ReferenceFrame parsed = ReferenceParseFrame(AsStr(frame), kNoLimit, shouldMask, false);
  ASSERT_EQ(parsed.status, Status::Complete);
  EXPECT_EQ(parsed.size, frame.size());
  EXPECT_EQ(parsed.opcode, static_cast<uint8_t>(Opcode::Close));
  EXPECT_EQ(parsed.payload, ReferenceClosePayload(code, reason));
  EXPECT_TRUE(ReferenceParseClose(parsed.payload).valid);
}

// Pieces of UTF-8 text: code points at the limits of their sequence sizes, and the starts of invalid or incomplete
// sequences (overlong, surrogate, above U+10FFFF...).
std::vector<std::string> Utf8Pieces() {
  return {
      "a",
      "0123456789abcdef",
      "\x7F",
      "\xC2\x80",
      "\xC3\xA9",
      "\xDF\xBF",
      "\xE0\xA0\x80",
      "\xE2\x82\xAC",
      "\xED\x9F\xBF",
      "\xEE\x80\x80",
      "\xEF\xBF\xBF",
      "\xF0\x90\x80\x80",
      "\xF0\x9F\x98\x80",
      "\xF4\x8F\xBF\xBF",
      "\x80",
      "\xBF",
      "\xC0\x80",
      "\xC1\xBF",
      "\xC3",
      "\xE0\x9F",
      "\xE2\x82",
      "\xED\xA0\x80",
      "\xF0\x8F",
      "\xF0\x9F\x98",
      "\xF4\x90",
      "\xF5\x80",
      "\xFF",
  };
}

auto Utf8PiecesDomain() {
  return fuzztest::VectorOf(
      fuzztest::OneOf(fuzztest::ElementOf(Utf8Pieces()), fuzztest::Utf8String(), fuzztest::String().WithMaxSize(8)));
}

FUZZ_TEST(WebSocketFrameFuzz, BuiltCloseFramesParseBack)
    .WithDomains(fuzztest::OneOf(fuzztest::InRange<uint16_t>(990, 1020), fuzztest::Arbitrary<uint16_t>()),
                 fuzztest::VectorOf(fuzztest::Utf8String()).WithMaxSize(16), fuzztest::Arbitrary<bool>(),
                 fuzztest::Arbitrary<MaskingKey>())
    .WithSeeds({{1000, {std::string(122, 'a'), "\xC3\xA9"}, true, 0x12345678U},
                {1002, {std::string(120, 'a'), "\xF0\x9F\x98\x80"}, false, 0U},
                {1005, {"unused"}, false, 0U}});

struct Utf8Kernel {
  bool (*isValid)(std::span<const std::byte>) noexcept;
  // Its variant unmasking the data in the same pass (none for the scalar kernel).
  bool (*unmaskAndValidate)(std::span<std::byte>, MaskingKey) noexcept;
};

// The dispatchers and every kernel that the CPU supports.
std::vector<Utf8Kernel> Utf8Kernels() {
  std::vector<Utf8Kernel> kernels{{&IsValidUtf8, &UnmaskAndValidateUtf8}, {&detail::IsValidUtf8Scalar, nullptr}};
#if defined(__x86_64__) || defined(__i386__)
  if (HasSsse3()) {
    kernels.emplace_back(&detail::IsValidUtf8Ssse3, &detail::UnmaskAndValidateUtf8Ssse3);
  }
  if (HasAvx2()) {
    kernels.emplace_back(&detail::IsValidUtf8Avx2, &detail::UnmaskAndValidateUtf8Avx2);
  }
#elif defined(__ARM_NEON)
  kernels.emplace_back(&detail::IsValidUtf8Neon, &detail::UnmaskAndValidateUtf8Neon);
#endif
  return kernels;
}

// Every UTF-8 kernel gives the verdict of the byte by byte decoding, on text at any alignment, plain or masked. The
// start of a text is told apart from an invalid one, so that a message validated fragment by fragment gets the verdict
// of the whole one.
void Utf8KernelsFollowTheRfc(const std::vector<std::string>& pieces, uint32_t nbLeadingChars, MaskingKey maskingKey,
                             uint32_t offset, uint32_t splitPos) {
  std::string text(nbLeadingChars, 'x');
  for (const std::string& piece : pieces) {
    text.append(piece);
  }
  const std::size_t tail = ReferenceUtf8Tail(text);
  const std::string maskedText = ReferenceMask(text, MaskingKeyBytes(maskingKey));
  for (const Utf8Kernel& kernel : Utf8Kernels()) {
    EXPECT_EQ(kernel.isValid(ExactBuffer(text, offset).bytes()), tail == 0);
    if (kernel.unmaskAndValidate != nullptr) {
      const ExactBuffer masked(maskedText, offset);
      EXPECT_EQ(kernel.unmaskAndValidate(masked.bytes(), maskingKey), tail == 0);
      EXPECT_EQ(AsStr(masked.bytes()), text);
    }
  }
  EXPECT_EQ(ValidateUtf8Prefix(ExactBuffer(text, offset).bytes()), tail);

  const std::string_view start = std::string_view(text).substr(0, splitPos);
  const std::size_t startTail = ValidateUtf8Prefix(ExactBuffer(start).bytes());
  EXPECT_EQ(startTail, ReferenceUtf8Tail(start));
  if (startTail != kInvalidUtf8Prefix) {
    EXPECT_EQ(IsValidUtf8(AsBytes(std::string_view(text).substr(start.size() - startTail))), tail == 0);
  } else {
    EXPECT_NE(tail, 0U);
  }
}

FUZZ_TEST(WebSocketFrameFuzz, Utf8KernelsFollowTheRfc)
    .WithDomains(Utf8PiecesDomain(), fuzztest::InRange<uint32_t>(0, 130), fuzztest::Arbitrary<MaskingKey>(),
                 fuzztest::InRange<uint32_t>(0, 64), fuzztest::InRange<uint32_t>(0, 256))
    .WithSeeds([] {
      std::vector<std::tuple<std::vector<std::string>, uint32_t, MaskingKey, uint32_t, uint32_t>> seeds;
      for (std::string& piece : Utf8Pieces()) {
        // At the end of the text, and across the SIMD blocks.
        seeds.emplace_back(std::vector<std::string>{piece}, 63U, 0xF0015AC3U, 1U, 64U);
        seeds.emplace_back(std::vector<std::string>{piece, "0123456789abcdef0123456789abcdef"}, 31U, 0xF0015AC3U, 0U,
                           33U);
      }
      return seeds;
    });

}  // namespace
}  // namespace aeronet::websocket::fuzz
