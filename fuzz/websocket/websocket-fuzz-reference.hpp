#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "aeronet/websocket-constants.hpp"
#include "aeronet/websocket-frame.hpp"
#include "aeronet/websocket-utf8.hpp"

// The oracles of the WebSocket fuzz tests: the frames, Close payloads and UTF-8 text read byte by byte as RFC 6455 and
// RFC 3629 define them, without the code of the library. Their loops on each byte of a payload are not instrumented,
// for the coverage to come from the library.
namespace aeronet::websocket::fuzz {

inline std::span<const std::byte> AsBytes(std::string_view str) { return std::as_bytes(std::span<const char>(str)); }

inline std::string_view AsStr(std::span<const std::byte> bytes) {
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// A copy of some bytes, at 'offset' bytes from the start of a heap buffer that ends with them: AddressSanitizer reports
// any read past them.
class ExactBuffer {
 public:
  explicit ExactBuffer(std::string_view bytes, std::size_t offset = 0)
      : _data(std::make_unique<std::byte[]>(offset + bytes.size())), _size(bytes.size()), _offset(offset) {
    if (!bytes.empty()) {
      std::memcpy(_data.get() + offset, bytes.data(), bytes.size());
    }
  }

  [[nodiscard]] std::span<std::byte> bytes() const noexcept { return {_data.get() + _offset, _size}; }

 private:
  std::unique_ptr<std::byte[]> _data;
  std::size_t _size;
  std::size_t _offset;
};

// The bytes of a masking key, in their order in the frame.
inline std::string MaskingKeyBytes(MaskingKey maskingKey) {
  std::string bytes(kMaskingKeySize, '\0');
  std::memcpy(bytes.data(), &maskingKey, kMaskingKeySize);
  return bytes;
}

// 'payload' masked, or unmasked, with the bytes of a masking key (RFC 6455 §5.3).
[[clang::no_sanitize("coverage")]] inline std::string ReferenceMask(std::string_view payload,
                                                                    std::string_view keyBytes) {
  std::string masked(payload);
  for (std::size_t pos = 0; char& ch : masked) {
    ch = static_cast<char>(ch ^ keyBytes[pos++ % kMaskingKeySize]);
  }
  return masked;
}

// The frame at the start of some bytes, its fields set as far as 'status' tells.
struct ReferenceFrame {
  FrameParseResult::Status status{FrameParseResult::Status::Incomplete};
  uint8_t opcode{};
  bool fin{};
  bool rsv1{};
  bool lengthRead{};         // payloadLength is set, even if the masking key or the payload are not received yet
  uint64_t payloadLength{};  // once lengthRead
  std::size_t size{};        // of the whole frame, once Complete
  std::string payload;       // unmasked, once Complete
};

// Reads the frame at the start of 'bytes' (RFC 6455 §5.2, §5.5, RFC 7692 §6).
inline ReferenceFrame ReferenceParseFrame(std::string_view bytes, uint64_t maxPayloadSize, bool isServerSide,
                                          bool allowRsv1) {
  using Status = FrameParseResult::Status;
  ReferenceFrame frame;
  if (bytes.size() < 2U) {
    return frame;
  }
  const auto byteAt = [bytes](std::size_t pos) { return static_cast<uint64_t>(static_cast<uint8_t>(bytes[pos])); };
  frame.opcode = static_cast<uint8_t>(byteAt(0) % 16U);
  frame.fin = byteAt(0) >= 0x80U;
  frame.rsv1 = (byteAt(0) / 0x40U) % 2U == 1U;
  const bool rsv2Or3 = (byteAt(0) / 0x10U) % 4U != 0U;
  const bool masked = byteAt(1) >= 0x80U;
  const bool isDataStart = frame.opcode == 1U || frame.opcode == 2U;
  const bool isControl = frame.opcode == 8U || frame.opcode == 9U || frame.opcode == 10U;
  if (rsv2Or3 || (!isDataStart && !isControl && frame.opcode != 0U) || (frame.rsv1 && (!allowRsv1 || !isDataStart)) ||
      (isControl && !frame.fin) || masked != isServerSide) {
    frame.status = Status::ProtocolError;
    return frame;
  }
  uint64_t payloadSize = byteAt(1) % 0x80U;
  std::size_t pos = 2;
  if (payloadSize >= 126U) {
    const std::size_t nbSizeBytes = payloadSize == 126U ? 2U : 8U;
    if (bytes.size() < pos + nbSizeBytes) {
      return frame;
    }
    payloadSize = 0;
    for (std::size_t idx = 0; idx < nbSizeBytes; ++idx) {
      payloadSize = (payloadSize * 256U) + byteAt(pos++);
    }
    if (payloadSize < (nbSizeBytes == 2U ? 126U : 65536U) || payloadSize >= (uint64_t{1} << 63U)) {
      frame.status = Status::ProtocolError;
      return frame;
    }
  }
  if (isControl && payloadSize > 125U) {
    frame.status = Status::ProtocolError;
    return frame;
  }
  frame.lengthRead = true;
  frame.payloadLength = payloadSize;
  if (payloadSize > maxPayloadSize) {
    frame.status = Status::PayloadTooLarge;
    return frame;
  }
  const std::size_t keyPos = pos;
  if (masked) {
    pos += 4U;
  }
  if (bytes.size() < pos || bytes.size() - pos < payloadSize) {
    return frame;
  }
  frame.status = Status::Complete;
  frame.size = pos + static_cast<std::size_t>(payloadSize);
  frame.payload = bytes.substr(pos, static_cast<std::size_t>(payloadSize));
  if (masked) {
    frame.payload = ReferenceMask(frame.payload, bytes.substr(keyPos, 4U));
  }
  return frame;
}

// The size of the incomplete sequence (0 to 3 bytes) ending 'text', the start of a UTF-8 text, or kInvalidUtf8Prefix if
// no continuation makes it valid. The text itself is valid if this is 0. The sequences are decoded, then their code
// point (or the ones that an incomplete sequence may hold) compared with the ones allowed (RFC 3629 §3).
[[clang::no_sanitize("coverage")]] inline std::size_t ReferenceUtf8Tail(std::string_view text) {
  static constexpr uint32_t kMinCodePoint[]{0, 0, 0x80, 0x800, 0x10000};
  std::size_t pos = 0;
  while (pos < text.size()) {
    const auto lead = static_cast<uint8_t>(text[pos]);
    const auto nbLeadingOnes = static_cast<uint32_t>(std::countl_one(lead));
    if (nbLeadingOnes == 0U) {
      ++pos;
      continue;
    }
    if (nbLeadingOnes == 1U || nbLeadingOnes > 4U) {
      return kInvalidUtf8Prefix;
    }
    const std::size_t nbAvailable = std::min<std::size_t>(nbLeadingOnes, text.size() - pos);
    uint32_t lowest = lead & (0x7FU >> nbLeadingOnes);
    for (std::size_t idx = 1; idx < nbAvailable; ++idx) {
      const auto continuation = static_cast<uint8_t>(text[pos + idx]);
      if (std::countl_one(continuation) != 1) {
        return kInvalidUtf8Prefix;
      }
      lowest = (lowest << 6U) | (continuation & 0x3FU);
    }
    const uint32_t nbMissingBits = 6U * static_cast<uint32_t>(nbLeadingOnes - nbAvailable);
    lowest <<= nbMissingBits;
    const uint32_t first = std::max(lowest, kMinCodePoint[nbLeadingOnes]);
    const uint32_t last = std::min(lowest | ((1U << nbMissingBits) - 1U), uint32_t{0x10FFFF});
    if (first > last || (first >= 0xD800U && last <= 0xDFFFU)) {
      return kInvalidUtf8Prefix;
    }
    if (nbAvailable < nbLeadingOnes) {
      return nbAvailable;
    }
    pos += nbAvailable;
  }
  return 0;
}

inline bool ReferenceIsUtf8(std::string_view text) { return ReferenceUtf8Tail(text) == 0; }

// Whether a Close frame may carry 'code' (RFC 6455 §7.4 and the codes registered since).
inline bool ReferenceIsWireCloseCode(uint32_t code) {
  static constexpr uint32_t kRegistered[]{1000, 1001, 1002, 1003, 1007, 1008, 1009, 1010, 1011, 1012, 1013, 1014};
  return std::ranges::contains(kRegistered, code) || (code >= 3000U && code < 5000U);
}

// The payload of a Close frame: the code of the connection failure when it is invalid (RFC 6455 §5.5.1, §7.4, §8.1).
struct ReferenceClose {
  uint16_t code;
  bool valid;
  std::string reason;
};

inline ReferenceClose ReferenceParseClose(std::string_view payload) {
  if (payload.empty()) {
    return {1005, true, {}};
  }
  const auto byteAt = [payload](std::size_t pos) { return static_cast<uint32_t>(static_cast<uint8_t>(payload[pos])); };
  if (payload.size() == 1U || !ReferenceIsWireCloseCode((byteAt(0) * 256U) + byteAt(1))) {
    return {1002, false, {}};
  }
  if (!ReferenceIsUtf8(payload.substr(2))) {
    return {1007, false, {}};
  }
  return {static_cast<uint16_t>((byteAt(0) * 256U) + byteAt(1)), true, std::string(payload.substr(2))};
}

// The payload of the Close frame sent with 'code' and 'reason' (UTF-8): empty when the code may not be sent, else the
// longest start of the reason that fits in a control frame without splitting a code point.
inline std::string ReferenceClosePayload(uint16_t code, std::string_view reason) {
  if (!ReferenceIsWireCloseCode(code)) {
    return {};
  }
  reason = reason.substr(0, 123);
  reason.remove_suffix(ReferenceUtf8Tail(reason));
  std::string payload{static_cast<char>(code / 256U), static_cast<char>(code % 256U)};
  return payload.append(reason);
}

}  // namespace aeronet::websocket::fuzz
