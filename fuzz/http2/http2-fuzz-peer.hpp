#pragma once

// The peer of an HTTP/2 endpoint in the fuzz tests: the frames it sends (structured steps, encoded with an HPACK state
// shared with the endpoint), and the checks of the frames it receives (OutputChecker: what RFC 9113 allows, field
// blocks decoded by the HPACK model of aeronet/hpack-model.hpp), with the FuzzTest domains of the steps.

#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <ostream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "aeronet/hpack-model.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/reserved-headers.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::http2::fuzz {

// ---- The frames of the peer

struct Field {
  std::string name;
  std::string value;
};

struct DataStep {
  uint32_t streamId;
  bool endStream;
  bool padded;
  uint8_t padLength;
  std::string data;
};

// A field block encoded by the HPACK encoder of the peer, in a HEADERS frame then CONTINUATION frames of at most
// fragmentSize bytes.
struct HeadersStep {
  uint32_t streamId;
  bool endStream;
  bool priority;
  uint32_t streamDependency;  // with the exclusive bit
  uint8_t weight;
  uint16_t fragmentSize;
  std::vector<Field> fields;
};

struct PriorityStep {
  uint32_t streamId;
  uint32_t streamDependency;  // with the exclusive bit
  uint8_t weight;
};

struct RstStreamStep {
  uint32_t streamId;
  uint32_t errorCode;
};

struct Setting {
  uint16_t id;
  uint32_t value;
};

struct SettingsStep {
  bool ack;
  std::vector<Setting> settings;
};

struct PingStep {
  bool ack;
  uint64_t opaqueData;
};

struct GoAwayStep {
  uint32_t lastStreamId;
  uint32_t errorCode;
  std::string debugData;
};

struct WindowUpdateStep {
  uint32_t streamId;
  uint32_t increment;
};

// Any frame, unknown types included.
struct RawFrameStep {
  uint8_t type;
  uint8_t flags;
  uint32_t streamId;
  std::string payload;
};

// What the local endpoint does, modulo kNbLocalActions (see LocalAction).

inline std::span<const std::byte> AsBytes(std::string_view str) { return std::as_bytes(std::span<const char>(str)); }

inline uint32_t Read32(const std::byte* pData) {
  return (static_cast<uint32_t>(pData[0]) << 24U) | (static_cast<uint32_t>(pData[1]) << 16U) |
         (static_cast<uint32_t>(pData[2]) << 8U) | static_cast<uint32_t>(pData[3]);
}

inline void Append32(RawBytes& out, uint32_t value) {
  const std::byte bytes[]{static_cast<std::byte>(value >> 24U), static_cast<std::byte>(value >> 16U),
                          static_cast<std::byte>(value >> 8U), static_cast<std::byte>(value)};
  out.append(std::span<const std::byte>(bytes));
}

inline void AppendFrame(RawBytes& out, FrameType type, uint8_t flags, uint32_t streamId,
                        std::span<const std::byte> payload) {
  std::byte header[FrameHeader::kSize];
  WriteFrameHeader(header, FrameHeader(static_cast<uint32_t>(payload.size()), type, flags, streamId));
  out.append(std::span<const std::byte>(header));
  out.append(payload);
}

// ---- The peer, as the local endpoint sees it: the frames of the steps, with field blocks of a consistent HPACK state

class Peer {
 public:
  // The encoder of the peer uses the table size advertised by the local endpoint, from the initial one.
  explicit Peer(uint32_t localHeaderTableSize)
      : _encoder(std::min(localHeaderTableSize, kDefaultHeaderTableSize), kDefaultHeaderTableSize) {}

  // Whether every field block received by the local endpoint was encoded by this encoder: a compression error of the
  // local endpoint is then its own fault.
  [[nodiscard]] bool hpackStateShared() const noexcept { return _hpackStateShared; }

  // The frames of a step, within the frame size limit of the local endpoint for a field block.
  void append(const DataStep& step, uint32_t /*localMaxFrameSize*/, RawBytes& out) {
    RawBytes payload;
    uint8_t flags = step.endStream ? FrameFlags::DataEndStream : FrameFlags::None;
    if (step.padded) {
      flags |= FrameFlags::DataPadded;
      payload.push_back(static_cast<std::byte>(step.padLength));
    }
    payload.append(AsBytes(step.data));
    if (step.padded) {
      static constexpr std::byte kPadding[256]{};
      payload.append(kPadding, step.padLength);
    }
    AppendFrame(out, FrameType::Data, flags, step.streamId, payload);
  }

  void append(const HeadersStep& step, uint32_t localMaxFrameSize, RawBytes& out) {
    RawBytes block;
    for (const Field& field : step.fields) {
      _encoder.encode(block, field.name, field.value, HpackEncoder::IndexingModeOf(field.name, field.value));
    }
    const std::size_t priorityBytes = step.priority ? 5U : 0U;
    const std::size_t fragmentSize = std::clamp<std::size_t>(step.fragmentSize, 1U, localMaxFrameSize - priorityBytes);
    std::size_t pos = std::min(fragmentSize, block.size());
    RawBytes payload;
    uint8_t flags = step.endStream ? FrameFlags::HeadersEndStream : FrameFlags::None;
    if (step.priority) {
      flags |= FrameFlags::HeadersPriority;
      Append32(payload, step.streamDependency);
      payload.push_back(static_cast<std::byte>(step.weight));
    }
    if (pos == block.size()) {
      flags |= FrameFlags::HeadersEndHeaders;
    }
    payload.append(std::span<const std::byte>(block.data(), pos));
    AppendFrame(out, FrameType::Headers, flags, step.streamId, payload);
    while (pos < block.size()) {
      const std::size_t size = std::min(fragmentSize + priorityBytes, block.size() - pos);
      const bool last = pos + size == block.size();
      AppendFrame(out, FrameType::Continuation, last ? FrameFlags::ContinuationEndHeaders : FrameFlags::None,
                  step.streamId, std::span<const std::byte>(block.data() + pos, size));
      pos += size;
    }
  }

  void append(const PriorityStep& step, uint32_t /*localMaxFrameSize*/, RawBytes& out) {
    RawBytes payload;
    Append32(payload, step.streamDependency);
    payload.push_back(static_cast<std::byte>(step.weight));
    AppendFrame(out, FrameType::Priority, FrameFlags::None, step.streamId, payload);
  }

  void append(const RstStreamStep& step, uint32_t /*localMaxFrameSize*/, RawBytes& out) {
    RawBytes payload;
    Append32(payload, step.errorCode);
    AppendFrame(out, FrameType::RstStream, FrameFlags::None, step.streamId, payload);
  }

  void append(const SettingsStep& step, uint32_t /*localMaxFrameSize*/, RawBytes& out) {
    RawBytes payload;
    if (!step.ack) {
      for (const Setting& setting : step.settings) {
        payload.push_back(static_cast<std::byte>(setting.id >> 8U));
        payload.push_back(static_cast<std::byte>(setting.id));
        Append32(payload, setting.value);
      }
    }
    AppendFrame(out, FrameType::Settings, step.ack ? FrameFlags::SettingsAck : FrameFlags::None, 0, payload);
  }

  void append(const PingStep& step, uint32_t /*localMaxFrameSize*/, RawBytes& out) {
    RawBytes payload;
    Append32(payload, static_cast<uint32_t>(step.opaqueData >> 32U));
    Append32(payload, static_cast<uint32_t>(step.opaqueData));
    AppendFrame(out, FrameType::Ping, step.ack ? FrameFlags::PingAck : FrameFlags::None, 0, payload);
  }

  void append(const GoAwayStep& step, uint32_t /*localMaxFrameSize*/, RawBytes& out) {
    RawBytes payload;
    Append32(payload, step.lastStreamId);
    Append32(payload, step.errorCode);
    payload.append(AsBytes(step.debugData));
    AppendFrame(out, FrameType::GoAway, FrameFlags::None, 0, payload);
  }

  void append(const WindowUpdateStep& step, uint32_t /*localMaxFrameSize*/, RawBytes& out) {
    RawBytes payload;
    Append32(payload, step.increment);
    AppendFrame(out, FrameType::WindowUpdate, FrameFlags::None, step.streamId, payload);
  }

  void append(const RawFrameStep& step, uint32_t /*localMaxFrameSize*/, RawBytes& out) {
    const auto type = static_cast<FrameType>(step.type);
    if (type == FrameType::Headers || type == FrameType::Continuation || type == FrameType::PushPromise) {
      _hpackStateShared = false;
    }
    AppendFrame(out, type, step.flags, step.streamId, AsBytes(step.payload));
  }

 private:
  HpackEncoder _encoder;
  bool _hpackStateShared{true};
};

// ---- The peer reading the output of the local endpoint: the frames it may send, as RFC 9113 tells them

// The initial SETTINGS_MAX_FRAME_SIZE, also its smallest value (RFC 9113 §6.5.2).
inline constexpr uint32_t kInitialMaxFrameSize = 16384;

// The error code of a stream that was not reset (none of RFC 9113 §7).
inline constexpr uint32_t kNotReset = ~uint32_t{0};

// What a stream received from the local endpoint.
struct StreamOutcome {
  bool operator==(const StreamOutcome&) const = default;

  // Its field blocks, a "name: value\n" line per field.
  std::vector<std::string> fieldBlocks;
  std::string data;
  uint32_t resetErrorCode{kNotReset};
  bool ended{false};
  // A server sent its final response (not an interim one).
  bool finalResponse{false};
};

inline void PrintTo(const StreamOutcome& outcome, std::ostream* os) {
  for (const std::string& block : outcome.fieldBlocks) {
    *os << "[" << block << "]";
  }
  *os << " data of " << outcome.data.size() << " bytes, reset " << outcome.resetErrorCode
      << (outcome.ended ? ", ended" : "");
}

class OutputChecker {
 public:
  OutputChecker(bool localIsServer, bool exactFlowControl)
      : _localIsServer(localIsServer), _exactFlowControl(exactFlowControl) {}

  // ---- The frames of the peer, once processed by the local endpoint

  // A frame that the local endpoint processed without failing the connection: it has the size and the stream that
  // RFC 9113 §6 requires, these errors being connection errors.
  void onPeerFrame(FrameHeader header, std::span<const std::byte> payload) {
    const uint32_t streamId = header.streamId();
    if (!_localIsServer && streamId > _maxLocalStreamId) {
      // A frame on a stream of the client that the server did not see opened: the client may answer it before opening
      // the stream (see checkStreamFrame()).
      _blindPeerStreams.insert(streamId);
    }
    switch (header.type()) {
      case FrameType::Data:
        ASSERT_NE(streamId, 0U) << "DATA on stream 0 accepted";
        _peerConnectionDataBytes += header.length();
        _peerStreamDataBytes[streamId] += header.length();
        break;
      case FrameType::Headers:
        ASSERT_NE(streamId, 0U) << "HEADERS on stream 0 accepted";
        _maxPeerStreamId = std::max(_maxPeerStreamId, streamId);
        break;
      case FrameType::RstStream:
        ASSERT_EQ(payload.size(), 4U) << "RST_STREAM of a wrong size accepted";
        ASSERT_NE(streamId, 0U) << "RST_STREAM on stream 0 accepted";
        break;
      case FrameType::Settings:
        ASSERT_EQ(streamId, 0U) << "SETTINGS on a stream accepted";
        ASSERT_EQ(payload.size() % 6U, 0U) << "SETTINGS of a wrong size accepted";
        if (header.hasFlag(FrameFlags::SettingsAck)) {
          ASSERT_TRUE(payload.empty()) << "SETTINGS acknowledgement with a payload accepted";
        } else {
          onPeerSettings(payload);
        }
        break;
      case FrameType::Ping:
        ASSERT_EQ(payload.size(), 8U) << "PING of a wrong size accepted";
        ASSERT_EQ(streamId, 0U) << "PING on a stream accepted";
        if (!header.hasFlag(FrameFlags::PingAck)) {
          _unacknowledgedPings.emplace_back(payload.begin(), payload.end());
        }
        break;
      case FrameType::WindowUpdate: {
        ASSERT_EQ(payload.size(), 4U) << "WINDOW_UPDATE of a wrong size accepted";
        // An increment of 0, or one taking a window beyond 2^31-1, is an error of the stream or of the connection: it
        // sends nothing more then (RFC 9113 §6.9).
        const uint32_t increment = Read32(payload.data()) & kMaxWindowSize;
        (streamId == 0 ? _localConnectionGrant : _localStreamGrants[streamId]) += increment;
        break;
      }
      default:
        break;
    }
  }

  // ---- The output of the local endpoint

  void receive(std::span<const std::byte> bytes) {
    _input.append(bytes);
    std::size_t pos = 0;
    if (!_prefaceRead && !_localIsServer) {
      if (_input.size() < kConnectionPreface.size()) {
        return;
      }
      ASSERT_EQ(std::string_view(reinterpret_cast<const char*>(_input.data()), kConnectionPreface.size()),
                kConnectionPreface);
      pos = kConnectionPreface.size();
    }
    _prefaceRead = true;
    while (_input.size() - pos >= FrameHeader::kSize) {
      const FrameHeader header = ParseFrameHeader(std::span<const std::byte>(_input.data() + pos, FrameHeader::kSize));
      if (_input.size() - pos - FrameHeader::kSize < header.length()) {
        break;
      }
      ASSERT_NO_FATAL_FAILURE(
          checkFrame(header, std::span<const std::byte>(_input.data() + pos + FrameHeader::kSize, header.length())));
      pos += FrameHeader::kSize + header.length();
    }
    _input.erase_front(pos);
  }

  // The whole output was written: it ends with a whole frame, out of any field block.
  void expectWholeFrames() const {
    EXPECT_TRUE(_input.empty()) << _input.size() << " bytes of an incomplete frame";
    EXPECT_EQ(_headerBlockStreamId, 0U) << "field block not ended";
  }

  // The whole output was written, and the connection did not fail: each PING and SETTINGS of the peer was
  // acknowledged.
  void expectAcknowledgements() const {
    EXPECT_TRUE(_unacknowledgedPings.empty()) << _unacknowledgedPings.size() << " PING not acknowledged";
    EXPECT_TRUE(_unacknowledgedPeerTableSizes.empty())
        << _unacknowledgedPeerTableSizes.size() << " SETTINGS not acknowledged";
  }

  [[nodiscard]] const FrameHeader* lastFrame() const noexcept { return _nbFrames == 0 ? nullptr : &_lastFrame; }

  [[nodiscard]] uint32_t lastGoAwayErrorCode() const noexcept { return _lastGoAwayErrorCode; }

  [[nodiscard]] std::size_t nbControlFrames() const noexcept { return _nbControlFrames; }

  // The last stream identifier of the last GOAWAY sent, kMaxWindowSize without one.
  [[nodiscard]] uint32_t goAwayLastStreamId() const noexcept { return _lastGoAwayStreamId; }

  [[nodiscard]] bool goAwaySent() const noexcept { return _goAwaySent; }

  // What each stream received.
  [[nodiscard]] const std::map<uint32_t, StreamOutcome>& outcomes() const noexcept { return _outcomes; }

  // The frame that failed the connection: a HEADERS frame opened its stream though, which the local endpoint may have
  // reset before failing the connection (a refused stream whose field block cannot be decoded).
  void onFailingPeerFrame(FrameHeader header) {
    if (header.type() == FrameType::Headers) {
      _maxPeerStreamId = std::max(_maxPeerStreamId, header.streamId());
    }
  }

 private:
  // The values were valid: the local endpoint failed the connection otherwise.
  void onPeerSettings(std::span<const std::byte> payload) {
    std::vector<uint32_t>& tableSizes = _unacknowledgedPeerTableSizes.emplace_back();
    for (std::size_t pos = 0; pos < payload.size(); pos += 6U) {
      const auto id = static_cast<SettingsParameter>((static_cast<uint32_t>(payload[pos]) << 8U) |
                                                     static_cast<uint32_t>(payload[pos + 1U]));
      const uint32_t value = Read32(payload.data() + pos + 2U);
      switch (id) {
        case SettingsParameter::HeaderTableSize:
          tableSizes.push_back(value);
          break;
        case SettingsParameter::InitialWindowSize:
          _peerInitialWindowSize = value;
          _maxPeerInitialWindowSize = std::max(_maxPeerInitialWindowSize, value);
          break;
        case SettingsParameter::MaxFrameSize:
          _peerMaxFrameSize = value;
          _maxPeerMaxFrameSize = std::max(_maxPeerMaxFrameSize, value);
          break;
        default:
          break;
      }
    }
  }

  void checkFrame(FrameHeader header, std::span<const std::byte> payload) {
    const FrameType type = header.type();
    const uint32_t streamId = header.streamId();
    ++_nbFrames;
    _lastFrame = header;

    if (_nbFrames == 1U) {
      ASSERT_EQ(type, FrameType::Settings) << "the connection preface ends with a SETTINGS frame";
      ASSERT_FALSE(header.hasFlag(FrameFlags::SettingsAck));
    }
    // When the output is read later than it is sent, the frame may have been sent before a smaller limit was received.
    ASSERT_LE(header.length(), _exactFlowControl ? _peerMaxFrameSize : _maxPeerMaxFrameSize)
        << "frame type " << static_cast<int>(type);
    if (_headerBlockStreamId != 0) {
      // RFC 9113 §6.10: nothing between the frames of a field block.
      ASSERT_EQ(type, FrameType::Continuation) << "frame type " << static_cast<int>(type) << " in a field block";
      ASSERT_EQ(streamId, _headerBlockStreamId);
    }

    switch (type) {
      case FrameType::Data: {
        ASSERT_NO_FATAL_FAILURE(checkStreamFrame(streamId, type));
        StreamOutcome& outcome = _outcomes[streamId];
        // A response has a final status before its content (RFC 9113 §8.1).
        ASSERT_TRUE(_localIsServer ? outcome.finalResponse : !outcome.fieldBlocks.empty())
            << "DATA before HEADERS on stream " << streamId;
        ASSERT_FALSE(_endedStreams.contains(streamId)) << "DATA on the ended stream " << streamId;
        ASSERT_NO_FATAL_FAILURE(checkDataCredit(streamId, payload.size()));
        outcome.data.append(reinterpret_cast<const char*>(payload.data()), payload.size());
        if (header.hasFlag(FrameFlags::DataEndStream)) {
          _endedStreams.insert(streamId);
          outcome.ended = true;
        }
        break;
      }
      case FrameType::Headers:
        if (!_localIsServer && streamId > _maxLocalStreamId) {
          _maxLocalStreamId = streamId;
        }
        ASSERT_NO_FATAL_FAILURE(checkStreamFrame(streamId, type));
        ASSERT_FALSE(_endedStreams.contains(streamId)) << "HEADERS on the ended stream " << streamId;
        ASSERT_FALSE(header.hasFlag(FrameFlags::HeadersPadded) || header.hasFlag(FrameFlags::HeadersPriority));
        _headerBlockEndsStream = header.hasFlag(FrameFlags::HeadersEndStream);
        if (_headerBlockEndsStream) {
          _endedStreams.insert(streamId);
          _outcomes[streamId].ended = true;
        }
        _headerBlock.assign(payload);
        _headerBlockStreamId = streamId;
        if (header.hasFlag(FrameFlags::HeadersEndHeaders)) {
          ASSERT_NO_FATAL_FAILURE(checkHeaderBlock());
        }
        break;
      case FrameType::Continuation:
        ASSERT_NE(_headerBlockStreamId, 0U) << "CONTINUATION out of a field block";
        _headerBlock.append(payload);
        if (header.hasFlag(FrameFlags::ContinuationEndHeaders)) {
          ASSERT_NO_FATAL_FAILURE(checkHeaderBlock());
        }
        break;
      case FrameType::RstStream:
        ++_nbControlFrames;
        ASSERT_EQ(payload.size(), 4U);
        ASSERT_NO_FATAL_FAILURE(checkStreamFrame(streamId, type));
        // After its END_STREAM, the local endpoint may still reset the stream that the peer sends on.
        _endedStreams.insert(streamId);
        _outcomes[streamId].resetErrorCode = Read32(payload.data());
        break;
      case FrameType::Settings:
        ++_nbControlFrames;
        ASSERT_EQ(streamId, 0U);
        if (header.hasFlag(FrameFlags::SettingsAck)) {
          ASSERT_EQ(payload.size(), 0U);
          // The acknowledged table sizes now limit the encoder of the local endpoint (RFC 7541 §4.2).
          ASSERT_FALSE(_unacknowledgedPeerTableSizes.empty()) << "SETTINGS acknowledged before being received";
          for (const uint32_t tableSize : _unacknowledgedPeerTableSizes.front()) {
            _decoder.setLimit(tableSize);
          }
          _unacknowledgedPeerTableSizes.pop_front();
        } else {
          ASSERT_EQ(_nbFrames, 1U) << "SETTINGS sent twice";
          ASSERT_EQ(payload.size() % 6U, 0U);
          for (std::size_t pos = 0; pos < payload.size(); pos += 6U) {
            const auto id = static_cast<SettingsParameter>((static_cast<uint32_t>(payload[pos]) << 8U) |
                                                           static_cast<uint32_t>(payload[pos + 1U]));
            if (id == SettingsParameter::InitialWindowSize) {
              _localInitialWindowSize = Read32(payload.data() + pos + 2U);
              ASSERT_LE(_localInitialWindowSize, kMaxWindowSize);
            }
          }
        }
        break;
      case FrameType::Ping:
        ++_nbControlFrames;
        ASSERT_EQ(streamId, 0U);
        ASSERT_EQ(payload.size(), 8U);
        if (header.hasFlag(FrameFlags::PingAck)) {
          const auto it = std::ranges::find_if(_unacknowledgedPings, [payload](const std::vector<std::byte>& ping) {
            return std::ranges::equal(ping, payload);
          });
          ASSERT_NE(it, _unacknowledgedPings.end()) << "PING acknowledged before being received";
          _unacknowledgedPings.erase(it);
        }
        break;
      case FrameType::GoAway: {
        ++_nbControlFrames;
        ASSERT_EQ(streamId, 0U);
        ASSERT_GE(payload.size(), 8U);
        const uint32_t lastStreamId = Read32(payload.data()) & kMaxWindowSize;
        // RFC 9113 §6.8: the last stream identifier never increases.
        ASSERT_LE(lastStreamId, _lastGoAwayStreamId);
        _lastGoAwayStreamId = lastStreamId;
        _lastGoAwayErrorCode = Read32(payload.data() + 4U);
        _goAwaySent = true;
        break;
      }
      case FrameType::WindowUpdate: {
        ++_nbControlFrames;
        ASSERT_EQ(payload.size(), 4U);
        const uint32_t increment = Read32(payload.data());
        ASSERT_NE(increment, 0U) << "WINDOW_UPDATE of 0 on stream " << streamId;
        ASSERT_LE(increment, kMaxWindowSize);
        // The credit of the peer never exceeds 2^31-1 (RFC 9113 §6.9.1). The credit of a stream starts with the initial
        // window of the local endpoint, that the peer applies on receiving its SETTINGS (RFC 9113 §6.9.2).
        if (streamId == 0) {
          _peerConnectionGrant += increment;
          ASSERT_LE(kDefaultInitialWindowSize + _peerConnectionGrant - _peerConnectionDataBytes,
                    int64_t{kMaxWindowSize})
              << "connection window of the peer beyond 2^31-1";
        } else {
          // The local endpoint may still give credit for a stream that it ended: the peer may still send on it.
          ASSERT_NO_FATAL_FAILURE(checkStreamFrame(streamId, type));
          int64_t& grant = _peerStreamGrants[streamId];
          grant += increment;
          ASSERT_LE(_localInitialWindowSize + grant - _peerStreamDataBytes[streamId], int64_t{kMaxWindowSize})
              << "window of the peer on stream " << streamId << " beyond 2^31-1";
        }
        break;
      }
      default:
        FAIL() << "frame type " << static_cast<int>(type) << " sent";
    }
  }

  // A frame of the local endpoint on a stream: a stream that the peer opened for a server (it does not push), one of
  // its own for a client. The client may send a WINDOW_UPDATE ahead of the HEADERS opening its stream (see
  // Http2Connection::sendWindowUpdate()) when the server sent DATA on it before receiving them, which only a server
  // breaking the protocol does.
  void checkStreamFrame(uint32_t streamId, FrameType type) const {
    ASSERT_NE(streamId, 0U);
    ASSERT_EQ(streamId % 2U, 1U) << "stream " << streamId << " of a server";
    if (type == FrameType::WindowUpdate && _blindPeerStreams.contains(streamId)) {
      return;
    }
    ASSERT_LE(streamId, _localIsServer ? _maxPeerStreamId : _maxLocalStreamId)
        << "frame type " << static_cast<int>(type) << " on stream " << streamId << " never opened";
  }

  // RFC 9113 §6.9: the DATA of the local endpoint stays within the credit that the peer gave it. When the output is
  // read after each step, the credit is the exact one of the windows of the local endpoint. Otherwise, the frames being
  // read later than they are sent, it is the largest one it may have had.
  void checkDataCredit(uint32_t streamId, std::size_t size) {
    const int64_t initialWindow = _exactFlowControl ? _peerInitialWindowSize : _maxPeerInitialWindowSize;
    const int64_t connectionWindow = kDefaultInitialWindowSize + _localConnectionGrant - _localConnectionDataBytes;
    const int64_t streamWindow = initialWindow + _localStreamGrants[streamId] - _localStreamDataBytes[streamId];
    if (size != 0) {
      ASSERT_LE(static_cast<int64_t>(size), connectionWindow) << "DATA beyond the connection window";
      ASSERT_LE(static_cast<int64_t>(size), streamWindow) << "DATA beyond the window of stream " << streamId;
    }
    _localConnectionDataBytes += static_cast<int64_t>(size);
    _localStreamDataBytes[streamId] += static_cast<int64_t>(size);
  }

  // A complete field block of the local endpoint is decoded by the model of the peer, with the table size that the
  // peer allows. Its fields are valid (RFC 9113 §8.2.1), not connection-specific (§8.2.2). For a server, the blocks of
  // a stream are interim responses (1xx), a final response, then trailers ending the stream (§8.1), :status being their
  // only pseudo-header field (§8.3.2). For a client, a request with the pseudo-header fields of §8.3.1, then trailers.
  void checkHeaderBlock() {
    const uint32_t streamId = _headerBlockStreamId;
    _headerBlockStreamId = 0;
    ASSERT_TRUE(_decoder.decode(_headerBlock, _fields)) << "field block that the peer cannot decode";
    StreamOutcome& outcome = _outcomes[streamId];
    std::string& block = outcome.fieldBlocks.emplace_back();
    std::size_t nbPseudoFields = 0;
    bool regularFieldSeen = false;
    std::string_view status;
    for (const ModelField& field : _fields) {
      ASSERT_NO_FATAL_FAILURE(checkField(field));
      block.append(field.name).append(": ").append(field.value).append("\n");
      if (field.name.front() != ':') {
        regularFieldSeen = true;
        ASSERT_FALSE(http::IsConnectionSpecificField(field.name, field.value)) << field.name << ": " << field.value;
        continue;
      }
      ASSERT_FALSE(regularFieldSeen) << field.name << " after a regular field";
      ++nbPseudoFields;
      if (_localIsServer) {
        ASSERT_EQ(field.name, ":status");
        status = field.value;
      } else {
        ASSERT_TRUE(field.name == ":method" || field.name == ":scheme" || field.name == ":authority" ||
                    field.name == ":path")
            << field.name;
      }
    }
    if (nbPseudoFields == 0) {
      // Trailers.
      ASSERT_TRUE(_localIsServer ? outcome.finalResponse : outcome.fieldBlocks.size() > 1U)
          << "trailers before the message on stream " << streamId;
      ASSERT_TRUE(_headerBlockEndsStream) << "trailers not ending stream " << streamId;
    } else if (_localIsServer) {
      ASSERT_EQ(nbPseudoFields, 1U);
      ASSERT_FALSE(outcome.finalResponse) << "second response on stream " << streamId;
      ASSERT_TRUE(status.size() == 3U && std::ranges::all_of(status, [](char ch) { return ch >= '0' && ch <= '9'; }))
          << ":status " << status;
      // No 101 in HTTP/2 (RFC 9113 §8.6), and an interim response does not end its stream.
      ASSERT_NE(status, "101");
      const bool interim = status.front() == '1';
      ASSERT_FALSE(interim && _headerBlockEndsStream) << "interim response ending stream " << streamId;
      outcome.finalResponse = !interim;
    } else {
      ASSERT_EQ(outcome.fieldBlocks.size(), 1U) << "request with pseudo-header fields in its trailers";
    }
  }

  // A field of a block (RFC 9113 §8.2.1): a lower case token as name (behind ':' for a pseudo-header field), a value
  // without NUL, CR, LF, nor leading or trailing whitespace.
  static void checkField(const ModelField& field) {
    ASSERT_FALSE(field.name.empty());
    const std::string_view name = field.name.front() == ':' ? std::string_view(field.name).substr(1) : field.name;
    ASSERT_TRUE(!name.empty() && std::ranges::all_of(name,
                                                     [](char ch) {
                                                       return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                                                              std::string_view("!#$%&'*+-.^_`|~").contains(ch);
                                                     }))
        << "field name " << field.name;
    const std::string_view value = field.value;
    ASSERT_FALSE(value.contains('\0') || value.contains('\r') || value.contains('\n'))
        << field.name << ": " << field.value;
    ASSERT_TRUE(value.empty() ||
                (value.front() != ' ' && value.front() != '\t' && value.back() != ' ' && value.back() != '\t'))
        << field.name << ": '" << field.value << "'";
  }

  ModelHpackDecoder _decoder{kDefaultHeaderTableSize};
  vector<ModelField> _fields;
  RawBytes _input;
  RawBytes _headerBlock;
  // The HEADER_TABLE_SIZE values of the SETTINGS frames of the peer, in the order of their acknowledgement.
  std::deque<std::vector<uint32_t>> _unacknowledgedPeerTableSizes;
  std::vector<std::vector<std::byte>> _unacknowledgedPings;
  std::set<uint32_t> _blindPeerStreams;
  std::set<uint32_t> _endedStreams;
  std::map<uint32_t, StreamOutcome> _outcomes;
  // Flow control of the DATA of the local endpoint: the credit given by the peer, and the bytes sent.
  std::map<uint32_t, int64_t> _localStreamGrants;
  std::map<uint32_t, int64_t> _localStreamDataBytes;
  int64_t _localConnectionGrant{0};
  int64_t _localConnectionDataBytes{0};
  // Flow control of the DATA of the peer: the credit given by the local endpoint, and the bytes received.
  std::map<uint32_t, int64_t> _peerStreamGrants;
  std::map<uint32_t, int64_t> _peerStreamDataBytes;
  int64_t _peerConnectionGrant{0};
  int64_t _peerConnectionDataBytes{0};
  int64_t _localInitialWindowSize{kDefaultInitialWindowSize};
  std::size_t _nbFrames{0};
  std::size_t _nbControlFrames{0};
  uint32_t _peerInitialWindowSize{kDefaultInitialWindowSize};
  uint32_t _maxPeerInitialWindowSize{kDefaultInitialWindowSize};
  uint32_t _peerMaxFrameSize{kInitialMaxFrameSize};
  uint32_t _maxPeerMaxFrameSize{kInitialMaxFrameSize};
  uint32_t _maxPeerStreamId{0};
  uint32_t _maxLocalStreamId{0};
  uint32_t _headerBlockStreamId{0};
  uint32_t _lastGoAwayStreamId{kMaxWindowSize};
  uint32_t _lastGoAwayErrorCode{0};
  FrameHeader _lastFrame{0, FrameType::Data, 0, 0};
  bool _localIsServer;
  bool _exactFlowControl;
  bool _prefaceRead{false};
  bool _headerBlockEndsStream{false};
  bool _goAwaySent{false};
};

// ---- Domains

inline auto StreamIdDomain() {
  return fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 16),
                         fuzztest::ElementOf<uint32_t>({kMaxWindowSize, kMaxWindowSize - 1U, 0x80000001U}),
                         fuzztest::Arbitrary<uint32_t>());
}

inline auto WindowValueDomain() {
  return fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 100000),
                         fuzztest::ElementOf<uint32_t>({kMaxWindowSize, kMaxWindowSize - 65535U, 0x80000000U}),
                         fuzztest::Arbitrary<uint32_t>());
}

inline auto ErrorCodeDomain() {
  return fuzztest::OneOf(fuzztest::InRange<uint32_t>(0, 14), fuzztest::Arbitrary<uint32_t>());
}

inline std::vector<std::string> FieldNames() {
  return {":method",      ":scheme", ":authority", ":path",      ":status", ":protocol", "content-length",
          "content-type", "te",      "cookie",     "set-cookie", "host",    "x-a",       "connection"};
}

inline std::vector<std::string> FieldValues() {
  return {"GET", "POST", "CONNECT", "HEAD", "http", "https",    "/",         "/a?b", "example.com",
          "200", "204",  "100",     "0",    "5",    "trailers", "websocket", "a=1"};
}

inline auto FieldDomain() {
  return fuzztest::StructOf<Field>(
      fuzztest::OneOf(
          fuzztest::ElementOf(FieldNames()),
          fuzztest::StringOf(fuzztest::OneOf(fuzztest::LowerChar(), fuzztest::NumericChar(), fuzztest::Just('-')))
              .WithMinSize(1)
              .WithMaxSize(32)),
      fuzztest::String().WithMaxSize(300).WithDictionary(FieldValues()));
}

inline auto DataStepDomain() {
  return fuzztest::StructOf<DataStep>(StreamIdDomain(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
                                      fuzztest::Arbitrary<uint8_t>(), fuzztest::String().WithMaxSize(4096));
}

inline auto HeadersStepDomain() {
  return fuzztest::StructOf<HeadersStep>(StreamIdDomain(), fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
                                         StreamIdDomain(), fuzztest::Arbitrary<uint8_t>(),
                                         fuzztest::Arbitrary<uint16_t>(),
                                         fuzztest::VectorOf(FieldDomain()).WithMaxSize(12));
}

inline auto PriorityStepDomain() {
  return fuzztest::StructOf<PriorityStep>(StreamIdDomain(), StreamIdDomain(), fuzztest::Arbitrary<uint8_t>());
}

inline auto RstStreamStepDomain() { return fuzztest::StructOf<RstStreamStep>(StreamIdDomain(), ErrorCodeDomain()); }

inline auto SettingDomain() {
  return fuzztest::StructOf<Setting>(fuzztest::InRange<uint16_t>(0, 8), WindowValueDomain());
}

inline auto SettingsStepDomain() {
  return fuzztest::StructOf<SettingsStep>(fuzztest::Arbitrary<bool>(),
                                          fuzztest::VectorOf(SettingDomain()).WithMaxSize(8));
}

inline auto PingStepDomain() {
  return fuzztest::StructOf<PingStep>(fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<uint64_t>());
}

inline auto GoAwayStepDomain() {
  return fuzztest::StructOf<GoAwayStep>(StreamIdDomain(), ErrorCodeDomain(), fuzztest::String().WithMaxSize(32));
}

inline auto WindowUpdateStepDomain() {
  return fuzztest::StructOf<WindowUpdateStep>(StreamIdDomain(), WindowValueDomain());
}

inline auto RawFrameStepDomain() {
  return fuzztest::StructOf<RawFrameStep>(fuzztest::InRange<uint8_t>(0, 12), fuzztest::Arbitrary<uint8_t>(),
                                          StreamIdDomain(), fuzztest::String().WithMaxSize(256));
}

}  // namespace aeronet::http2::fuzz
