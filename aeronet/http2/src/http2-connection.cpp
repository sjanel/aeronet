#include "aeronet/http2-connection.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <string_view>
#include <utility>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/endian.hpp"
#include "aeronet/hpack.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http2-config.hpp"
#include "aeronet/http2-error-code-name.hpp"
#include "aeronet/http2-frame-types.hpp"
#include "aeronet/http2-frame.hpp"
#include "aeronet/http2-process-result-error-msg-strings.hpp"
#include "aeronet/http2-process-result-error-msg.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/log.hpp"
#include "aeronet/memory-utils.hpp"
#include "aeronet/metric-label.hpp"
#include "aeronet/raw-bytes.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/reserved-headers.hpp"
#include "aeronet/sv-buffer.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/zerocopy-output.hpp"
#include "aeronet/zerocopy.hpp"
#include "http2-frame-type-str.hpp"

#ifndef NDEBUG
#include "aeronet/string-trim.hpp"
#endif

namespace aeronet::http2 {

namespace {

constexpr std::size_t kConnectionPrefaceLength = kConnectionPreface.size();
constexpr std::size_t kClosedStreamsMaxRetained = 16;
// The ranges of stream ids skipped by the client that are remembered (see Http2Connection::recordSkippedStreamIds()).
constexpr std::size_t kSkippedStreamIdRangesMaxRetained = 16;

// The receive window at or below which its credit is given back: half of its configured size. Unsigned, to be a
// shift: GCC compiles a signed division by 2 into an idiv in the blocks it optimizes for size.
constexpr int32_t ReplenishThreshold(uint32_t windowSize) noexcept { return static_cast<int32_t>(windowSize / 2U); }

// Security hardening (CVE-2024-27316 mitigation): limit the total accumulated header block size across HEADERS +
// CONTINUATION frames to prevent unbounded memory growth from a CONTINUATION flood attack.
constexpr std::size_t kMaxHeaderBlockAccumulationSize = 256UL * 1024;

// Security hardening: cap the PRIORITY frames received since the last stream opened by the client (the server does not
// push), to prevent an attacker from flooding cheap PRIORITY frames that starve real request processing: each one on a
// known stream walks its dependency chain (see recordPriority()). ENHANCE_YOUR_CALM is sent when exceeded. A peer
// reprioritizing streams now and then on a long-lived connection never reaches it.
constexpr uint32_t kMaxPriorityFrames = 10000U;

// Security hardening ("Empty Frames Flood", CVE-2019-9518): a DATA frame carrying no data, or a HEADERS or CONTINUATION
// frame carrying no field block fragment, without any of its END flags, makes no progress. The flow-control windows and
// the bound of the header block bytes do not limit them: more than this many in a row is a connection error with
// ENHANCE_YOUR_CALM. A frame of these types carrying bytes or an END flag restarts the count, frames of other types do
// not change it.
constexpr uint8_t kMaxConsecutiveEmptyFrames = 16U;

// Whether a reset of a stream of the peer by this endpoint counts toward Http2Config::maxResetStreams: not the NO_ERROR
// reset that ends a request answered before its end (RFC 9113 §8.1), nor a failure of this endpoint or of the target of
// a CONNECT tunnel, which the peer did not cause.
constexpr bool IsResetForAnErrorOfThePeer(ErrorCode errorCode) noexcept {
  return errorCode != ErrorCode::NoError && errorCode != ErrorCode::InternalError &&
         errorCode != ErrorCode::ConnectError;
}

constexpr uint32_t kMinMaxFrameSize = 16384;     // Minimum allowed SETTINGS_MAX_FRAME_SIZE
constexpr uint32_t kMaxMaxFrameSize = 16777215;  // Maximum allowed SETTINGS_MAX_FRAME_SIZE

// Minimum number of written blocks at the front of the output queue before they are erased (see onOutputWritten()).
constexpr uint32_t kMinWrittenOutputBlocksToCompact = 16;

// Minimum number of written bytes at the front of the output buffer before they are erased while some output is still
// pending (see onOutputWritten()).
constexpr std::size_t kMinWrittenOutputBufferBytesToCompact = 16UL * 1024;

static_assert(Http2Connection::kMaxInlineDataFrameCopySize <= kMinMaxFrameSize);

// The first pending output bytes that cannot change anymore once a write was tried: when the socket would block,
// OpenSSL keeps the record it encrypted, of at most 2^14 bytes (RFC 8446 §5.1), and reports its bytes as written by the
// next write, which must start with the same ones. A cleartext connection does not need it, but the transport is not
// known here.
constexpr std::size_t kMaxEncryptedOutputBytes = 16UL * 1024;

// Hands over the allocation of 'buf' (not its bytes) to an output block.
HttpMessageData OwnerOf(RawBytes&& buf) noexcept { return HttpMessageData(RawChars(std::move(buf))); }

}  // namespace

// ============================
// Queued output
// ============================

Http2Connection::OutputBlock::OutputBlock(HttpMessageData&& owner, std::span<const std::byte> payload,
                                          std::size_t bufferOffset, uint32_t maxFrameSize, uint32_t streamId,
                                          bool endStream, Kind kind)
    : _owner(std::move(owner)),
      _pPayload(payload.data()),
      _payloadSize(payload.size()),
      _bufferOffset(bufferOffset),
      _maxFrameSize(maxFrameSize),
      _kind(kind) {
  assert(!payload.empty());
  assert(maxFrameSize != 0);
  assert(kind != Kind::Control);

  const uint32_t frameCount = this->frameCount();
  _remainingSize = payload.size() + (static_cast<std::size_t>(frameCount) * FrameHeader::kSize);
  if (frameCount > 1U) {
    const auto continuationHeadersSize = static_cast<uint32_t>((frameCount - 1U) * FrameHeader::kSize);
    _continuationHeaders = RawBytes32(continuationHeadersSize);
    _continuationHeaders.setSize(continuationHeadersSize);
  }

  for (uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex) {
    const bool first = frameIndex == 0;
    const bool last = frameIndex + 1U == frameCount;
    FrameType frameType = FrameType::Data;
    uint8_t flags = FrameFlags::None;
    if (kind == Kind::Headers) {
      if (first) {
        frameType = FrameType::Headers;
        flags = ComputeHeaderFrameFlags(endStream, last);
      } else {
        frameType = FrameType::Continuation;
        flags = last ? FrameFlags::ContinuationEndHeaders : FrameFlags::None;
      }
    } else if (last && endStream) {
      flags = FrameFlags::DataEndStream;
    }

    std::byte* pHeaderData = first ? _firstHeader
                                   : _continuationHeaders.data() + (static_cast<std::ptrdiff_t>(frameIndex - 1U) *
                                                                    static_cast<std::ptrdiff_t>(FrameHeader::kSize));
    WriteFrameHeader(pHeaderData, {static_cast<uint32_t>(framePayloadSize(frameIndex)), frameType, flags, streamId});
  }
}

// The frames of a Control block are the payload of a single frame whose header is already written.
Http2Connection::OutputBlock::OutputBlock(std::span<const std::byte> frame, std::size_t bufferOffset)
    : _continuationHeaders(frame),
      _pPayload(_continuationHeaders.data()),
      _payloadSize(frame.size()),
      _remainingSize(frame.size()),
      _bufferOffset(bufferOffset),
      _maxFrameSize(kMaxWindowSize),
      _headerOffset(FrameHeader::kSize),
      _kind(Kind::Control) {}

Http2Connection::OutputBlock::OutputBlock(uint32_t payloadSize, std::size_t bufferOffset, uint32_t streamId)
    : _payloadSize(payloadSize),
      _remainingSize(FrameHeader::kSize + payloadSize),
      _bufferOffset(bufferOffset),
      _maxFrameSize(payloadSize),
      _kind(Kind::File) {
  assert(payloadSize != 0);
  WriteFrameHeader(_firstHeader, {payloadSize, FrameType::Data, FrameFlags::None, streamId});
}

Http2Connection::OutputBlock::OutputBlock(OutputBlock& block, uint32_t endFrameIndex)
    : _pPayload(block._pPayload + (static_cast<std::size_t>(block._frameIndex) * block._maxFrameSize)),
      // Frames of the maximum size: the block has others after them.
      _payloadSize(static_cast<std::size_t>(endFrameIndex - block._frameIndex) * block._maxFrameSize),
      _bufferOffset(block._bufferOffset),
      _maxFrameSize(block._maxFrameSize),
      _framePayloadOffset(block._framePayloadOffset),
      _headerOffset(block._headerOffset) {
  assert(block._kind == Kind::Data);
  assert(block._frameIndex < endFrameIndex && endFrameIndex < block.frameCount());

  const uint32_t nbFrames = endFrameIndex - block._frameIndex;
  Copy(block.frameHeader(block._frameIndex), FrameHeader::kSize, _firstHeader);
  if (nbFrames > 1U) {
    _continuationHeaders = RawBytes32(block.frameHeader(block._frameIndex + 1U),
                                      static_cast<uint64_t>((nbFrames - 1U) * FrameHeader::kSize));
  }
  _remainingSize =
      _payloadSize + (static_cast<std::size_t>(nbFrames) * FrameHeader::kSize) - _headerOffset - _framePayloadOffset;

  block._remainingSize -= _remainingSize;
  block._frameIndex = endFrameIndex;
  block._framePayloadOffset = 0;
  block._headerOffset = 0;
}

uint32_t Http2Connection::OutputBlock::separableFrameIndex(std::size_t nbBytes) const noexcept {
  assert(!empty());
  assert(nbBytes != 0);
  const uint32_t frameCount = this->frameCount();
  if (_kind != Kind::Data) {
    return frameCount;
  }
  std::size_t framePos = FrameHeader::kSize - _headerOffset + framePayloadSize(_frameIndex) - _framePayloadOffset;
  uint32_t frameIndex = _frameIndex + 1U;
  for (; frameIndex < frameCount && framePos < nbBytes; ++frameIndex) {
    framePos += FrameHeader::kSize + framePayloadSize(frameIndex);
  }
  return frameIndex;
}

void Http2Connection::OutputBlock::appendControlFrame(std::span<const std::byte> frame) {
  assert(_kind == Kind::Control);
  assert(_remainingSize == _payloadSize);
  _continuationHeaders.append(frame);
  _pPayload = _continuationHeaders.data();
  _payloadSize += frame.size();
  _remainingSize += frame.size();
}

std::size_t Http2Connection::OutputBlock::framePayloadSize(uint32_t frameIndex) const noexcept {
  const std::size_t frameOffset = static_cast<std::size_t>(frameIndex) * _maxFrameSize;
  return std::min(_payloadSize - frameOffset, static_cast<std::size_t>(_maxFrameSize));
}

std::string_view Http2Connection::OutputBlock::firstFragment() const noexcept {
  assert(!empty());
  if (_headerOffset < FrameHeader::kSize) {
    return {reinterpret_cast<const char*>(frameHeader(_frameIndex) + _headerOffset),
            FrameHeader::kSize - _headerOffset};
  }

  assert(_kind != Kind::File);
  const std::size_t payloadSize = framePayloadSize(_frameIndex);
  assert(_framePayloadOffset < payloadSize);
  const std::size_t frameOffset = static_cast<std::size_t>(_frameIndex) * _maxFrameSize;
  return {reinterpret_cast<const char*>(_pPayload + frameOffset + _framePayloadOffset),
          payloadSize - _framePayloadOffset};
}

uint32_t Http2Connection::OutputBlock::pendingFragmentCount() const noexcept {
  assert(!empty());
  if (_kind == Kind::File) {
    return static_cast<uint32_t>(_headerOffset != FrameHeader::kSize);
  }
  // A frame header and a payload fragment per pending frame, minus the header of the current frame once written.
  uint32_t fragmentCount = static_cast<uint32_t>((frameCount() - _frameIndex) * 2U);
  fragmentCount -= static_cast<uint32_t>(_headerOffset == FrameHeader::kSize);
  return fragmentCount;
}

std::string_view* Http2Connection::OutputBlock::appendFragments(std::string_view* pFragments) const {
  assert(!empty());
  const uint32_t frameCount = this->frameCount();
  uint32_t frameIndex = _frameIndex;
  uint32_t framePayloadOffset = _framePayloadOffset;
  uint8_t headerOffset = _headerOffset;

  while (frameIndex < frameCount) {
    if (headerOffset < FrameHeader::kSize) {
      *pFragments++ = std::string_view(reinterpret_cast<const char*>(frameHeader(frameIndex) + headerOffset),
                                       FrameHeader::kSize - headerOffset);
    }
    if (_kind == Kind::File) {
      break;
    }

    // The payload of a pending frame is never fully written (the frame would be done).
    const std::size_t payloadSize = framePayloadSize(frameIndex);
    assert(framePayloadOffset < payloadSize);
    const std::size_t frameOffset = static_cast<std::size_t>(frameIndex) * _maxFrameSize;
    *pFragments++ = std::string_view(reinterpret_cast<const char*>(_pPayload + frameOffset + framePayloadOffset),
                                     payloadSize - framePayloadOffset);

    ++frameIndex;
    framePayloadOffset = 0;
    headerOffset = 0;
  }

  return pFragments;
}

void Http2Connection::OutputBlock::consume(std::size_t bytesWritten) noexcept {
  assert(bytesWritten <= _remainingSize);
  _remainingSize -= bytesWritten;

  // The written bytes never exceed the remaining frames.
  while (bytesWritten != 0) {
    if (_headerOffset < FrameHeader::kSize) {
      const std::size_t consumed = std::min<std::size_t>(bytesWritten, FrameHeader::kSize - _headerOffset);
      _headerOffset += static_cast<uint8_t>(consumed);
      bytesWritten -= consumed;
      if (bytesWritten == 0) {
        break;
      }
    }

    const std::size_t payloadRemaining = framePayloadSize(_frameIndex) - _framePayloadOffset;
    const std::size_t consumed = std::min(bytesWritten, payloadRemaining);
    _framePayloadOffset += static_cast<uint32_t>(consumed);
    bytesWritten -= consumed;
    if (_framePayloadOffset == framePayloadSize(_frameIndex)) {
      ++_frameIndex;
      _framePayloadOffset = 0;
      _headerOffset = 0;
    }
  }
}

bool Http2Connection::OutputBlock::copyPayload(std::size_t maxSize) noexcept {
  assert(_kind == Kind::Data);
  if (_payloadSize >= maxSize) {
    return false;
  }
  try {
    RawBytes copy(_pPayload, _payloadSize);
    _pPayload = copy.data();
    _owner = OwnerOf(std::move(copy));
  } catch (const std::bad_alloc&) {
    return false;
  }
  return true;
}

void Http2Connection::OutputBlock::fillFilePayload() {
  assert(_kind == Kind::File && _headerOffset == FrameHeader::kSize);
  RawBytes zeros(_remainingSize);
  std::ranges::fill_n(zeros.data(), static_cast<std::ptrdiff_t>(_remainingSize), std::byte{0});
  _pPayload = zeros.data();
  _payloadSize = _remainingSize;
  _maxFrameSize = static_cast<uint32_t>(_remainingSize);
  _framePayloadOffset = 0;
  _owner = OwnerOf(std::move(zeros));
  _kind = Kind::Data;
}

void Http2Connection::OutputBlock::release(OutputMemoryRecycler recycler) noexcept {
  if (recycler.recycle != nullptr && isOwner()) {
    recycler.recycle(recycler.pContext, std::move(_owner), zerocopySent());
  }
  _owner = {};
  _continuationHeaders = {};
}

// ============================
// Constructor / Destructor
// ============================

Http2Connection::Http2Connection(const Http2Config& config, bool isServer, tracing::TelemetryContext* telemetryContext)
    : _localSettings(config),
      _connectionSendWindow(static_cast<int32_t>(kDefaultInitialWindowSize)),
      _connectionRecvWindow(static_cast<int32_t>(config.connectionWindowSize)),
      // The tables of both endpoints start with the initial size (RFC 9113 §4.3.1), and headerTableSize caps both of
      // ours. The decoder of the peer compares the size it advertises with the last size signaled, the initial one
      // until then: when it is smaller, it expects a size update in the next header block (RFC 7541 §4.2), which the
      // encoder only sends if its own table changes. Like nghttp2, signal a smaller encoder table, so that both agree.
      _hpackEncoder(std::min(config.headerTableSize, kDefaultHeaderTableSize), kDefaultHeaderTableSize),
      // Until the peer acknowledges our SETTINGS, its encoder may still use the initial table size: a smaller
      // headerTableSize is applied on the acknowledgement.
      _hpackDecoder(std::max(config.headerTableSize, kDefaultHeaderTableSize), config.maxHeaderListSize,
                    config.mergeUnknownRequestHeaders,
                    isServer ? HpackDecoder::Messages::Requests : HpackDecoder::Messages::Responses),
      _pTelemetryContext(telemetryContext != nullptr && telemetryContext->enabled() ? telemetryContext : nullptr),
      _isServer(isServer) {
  assert(config.connectionWindowSize >= kDefaultInitialWindowSize);  // checked by Http2Config::validate()
}

void Http2Connection::recordFrame(bool sent, FrameType type, uint64_t payloadBytes, uint64_t count) const noexcept {
  if (_pTelemetryContext == nullptr) {
    return;
  }

  const MetricLabel labels[]{
      {"direction", sent ? "sent" : "received"},
      {"frame.type", FrameTypeName(type)},
  };
  _pTelemetryContext->counterAdd("aeronet.http2.frames", count, labels);
  if (payloadBytes != 0) {
    _pTelemetryContext->counterAdd("aeronet.http2.frame.payload.bytes", payloadBytes, labels);
  }
}

void Http2Connection::recordHpack(bool sent, uint64_t compressedBytes, uint64_t headerListSize) const noexcept {
  if (_pTelemetryContext == nullptr) {
    return;
  }

  const MetricLabel labels[]{{"direction", sent ? "sent" : "received"}};
  _pTelemetryContext->histogram("aeronet.http2.hpack.block.compressed.bytes", static_cast<double>(compressedBytes),
                                labels);
  _pTelemetryContext->histogram("aeronet.http2.hpack.block.header_list.bytes", static_cast<double>(headerListSize),
                                labels);
  if (headerListSize != 0) {
    _pTelemetryContext->histogram("aeronet.http2.hpack.compression.ratio",
                                  static_cast<double>(compressedBytes) / static_cast<double>(headerListSize), labels);
  }
}

void Http2Connection::recordStreamOpened(bool locallyInitiated) const noexcept {
  if (_pTelemetryContext == nullptr) {
    return;
  }

  const MetricLabel labels[]{{"initiator", locallyInitiated ? "local" : "remote"}};
  _pTelemetryContext->counterAdd("aeronet.http2.streams.opened", 1UL, labels);
  _pTelemetryContext->histogram("aeronet.http2.streams.active", static_cast<double>(_activeStreamCount));
}

void Http2Connection::recordStreamClosed(uint32_t streamId, ErrorCode errorCode) const noexcept {
  if (_pTelemetryContext == nullptr) {
    return;
  }

  const bool locallyInitiated = _isServer ? (streamId & 1U) == 0 : (streamId & 1U) != 0;
  const MetricLabel labels[]{
      {"initiator", locallyInitiated ? "local" : "remote"},
      {"error.type", ErrorCodeName(errorCode)},
  };
  _pTelemetryContext->counterAdd("aeronet.http2.streams.closed", 1UL, labels);
  _pTelemetryContext->histogram("aeronet.http2.streams.active", static_cast<double>(_activeStreamCount));
}

void Http2Connection::recordPriority(Http2Stream& stream, uint32_t streamDependency, uint8_t weightMinusOne,
                                     bool exclusive) noexcept {
  // A stream depending on itself is a stream error, handled by the callers.
  assert(streamDependency != stream.id());
  if (!_localSettings.enablePriority) {
    return;
  }
  // Walk up from the new parent toward the root, within maxPriorityTreeDepth: a deeper dependency is recorded on the
  // root. The walk meeting the stream itself means that the new parent descends from it: the new parent is first moved
  // to the former parent of the stream (RFC 7540 §5.3.3), so that the dependencies never make a cycle, which every
  // later walk through it would go round up to the depth limit.
  Http2Stream* pNewParent = nullptr;
  uint32_t depth = 0;
  for (uint32_t ancestorId = streamDependency; ancestorId != 0;) {
    if (ancestorId == stream.id()) {
      assert(pNewParent != nullptr);
      pNewParent->setStreamDependency(stream.streamDependency());
      break;
    }
    if (++depth > _localSettings.maxPriorityTreeDepth) {
      streamDependency = 0;
      break;
    }
    Http2Stream* pAncestor = _streams.find(ancestorId);
    if (pAncestor == nullptr) {
      break;  // ancestor not tracked (idle or forgotten): the chain ends here
    }
    if (pNewParent == nullptr) {
      pNewParent = pAncestor;
    }
    ancestorId = pAncestor->streamDependency();
  }
  stream.setPriority(streamDependency, weightMinusOne, exclusive);
}

bool Http2Connection::isEmptyFrameFlood(bool emptyFrame) noexcept {
  if (!emptyFrame) [[likely]] {
    _nbConsecutiveEmptyFrames = 0;
    return false;
  }
  return ++_nbConsecutiveEmptyFrames > kMaxConsecutiveEmptyFrames;
}

// ============================
// Connection lifecycle
// ============================

Http2Connection::ProcessResult Http2Connection::processInput(std::span<const std::byte> data,
                                                             uint32_t outputHighWaterMark) {
  if (data.empty()) {
    return ProcessResult{ProcessResult::Action::Continue};
  }

  switch (_state) {
    case ConnectionState::AwaitingPreface:
      return processPreface(data);

    case ConnectionState::AwaitingSettings:
      // The connection preface of the peer goes on with a SETTINGS frame, before any other one (RFC 9113 §3.4). A
      // GOAWAY of this endpoint (a drain) leaves this state: the connection then has no stream to serve and closes at
      // once.
      if (data.size() >= FrameHeader::kSize) {
        const FrameHeader header = ParseFrameHeader(data);
        if (header.type() != FrameType::Settings || header.hasFlag(FrameFlags::SettingsAck)) [[unlikely]] {
          return connectionError(ErrorCode::ProtocolError, ErrorMsg::ExpectedSETTINGSFrame);
        }
      }
      [[fallthrough]];
    case ConnectionState::Open:
      [[fallthrough]];
    case ConnectionState::GoAwaySent:
      [[fallthrough]];
    case ConnectionState::GoAwayReceived:
      return processFrames(data, outputHighWaterMark);

    default:
      assert(_state == ConnectionState::Closed);
      return ProcessResult{ProcessResult::Action::Closed};
  }
}

std::span<const std::byte> Http2Connection::getPendingOutput() const noexcept {
  std::size_t bufferEnd = _outputBuffer.size();
  if (_outputBlockReadPos < _outputBlocks.size()) {
    const OutputBlock& block = _outputBlocks[_outputBlockReadPos];
    if (_outputWritePos == block.bufferOffset()) {
      const std::string_view fragment = block.firstFragment();
      return {reinterpret_cast<const std::byte*>(fragment.data()), fragment.size()};
    }
    bufferEnd = block.bufferOffset();
  }
  return {_outputBuffer.data() + _outputWritePos, bufferEnd - _outputWritePos};
}

std::size_t Http2Connection::getPendingOutputFragments(StringViewBuffer& fragments,
                                                       vector<OutputBlock>::size_type endBlockIndex) const {
  std::size_t bufferPos = _outputWritePos;

  // The output ends before the payload of the first File block, if any.
  std::size_t filePayloadSize = 0;
  std::size_t bufferEnd =
      endBlockIndex == _outputBlocks.size() ? _outputBuffer.size() : _outputBlocks[endBlockIndex].bufferOffset();

  uint32_t fragmentCount = 0;
  for (uint32_t blockIndex = _outputBlockReadPos; blockIndex < endBlockIndex; ++blockIndex) {
    const OutputBlock& block = _outputBlocks[blockIndex];
    fragmentCount += static_cast<uint32_t>(bufferPos < block.bufferOffset()) + block.pendingFragmentCount();
    bufferPos = block.bufferOffset();
    if (block.kind() == OutputBlock::Kind::File) {
      filePayloadSize = block.remainingFileSize();
      endBlockIndex = blockIndex + 1U;
      bufferEnd = bufferPos;
    }
  }
  fragmentCount += static_cast<uint32_t>(bufferPos < bufferEnd);

  fragments.clear();
  fragments.reserve(fragmentCount);

  std::string_view* pSv = fragments.data();

  // The output buffer bytes before each block, the block, and the buffer bytes after the last one.
  const char* pBuffer = reinterpret_cast<const char*>(_outputBuffer.data());
  bufferPos = _outputWritePos;
  for (uint32_t blockIndex = _outputBlockReadPos; blockIndex < endBlockIndex; ++blockIndex) {
    const OutputBlock& block = _outputBlocks[blockIndex];
    if (bufferPos < block.bufferOffset()) {
      std::construct_at(pSv, pBuffer + bufferPos, block.bufferOffset() - bufferPos);
      ++pSv;
      bufferPos = block.bufferOffset();
    }
    pSv = block.appendFragments(pSv);
  }
  if (bufferPos < bufferEnd) {
    std::construct_at(pSv, pBuffer + bufferPos, bufferEnd - bufferPos);
    ++pSv;
  }
  assert(pSv == fragments.data() + fragmentCount);
  fragments.setEnd(pSv);
  return filePayloadSize;
}

ZerocopyOutput Http2Connection::getZerocopyOutput(StringViewBuffer& fragments, RawChars& copies,
                                                  std::size_t minPayloadSize, std::size_t maxRetainedSize) const {
  // What is not read in place: the frame headers of about 1 MiB of default frames, those of the responses, and the
  // small payloads and control frames between the other ones.
  static constexpr std::size_t kMaxCopiedSize = 2048;
  // Smaller fragments are copied: each one read in place takes a fragment of a packet, and pins a page.
  static constexpr std::size_t kMinInPlaceSize = 256;
  // More output before the large payload is written first: copying it costs less.
  static constexpr std::size_t kMaxSizeBefore = 128UL * 1024;

  // Look for the first large payload, a send being only worth it with one.
  std::size_t sizeBefore = 0;
  std::size_t copiedSizeBefore = 0;
  std::size_t bufferPos = _outputWritePos;
  auto largeBlockIndex = _outputBlockReadPos;
  for (;; ++largeBlockIndex) {
    if (largeBlockIndex == _outputBlocks.size()) {
      return {};
    }
    const OutputBlock& block = _outputBlocks[largeBlockIndex];
    if (block.kind() == OutputBlock::Kind::File) {
      return {};  // the output is written up to it first
    }
    sizeBefore += block.bufferOffset() - bufferPos;
    copiedSizeBefore += block.bufferOffset() - bufferPos;
    bufferPos = block.bufferOffset();
    if (block.isWorthZerocopy(minPayloadSize)) {
      break;
    }
    sizeBefore += block.remainingSize();
    if (sizeBefore <= kMaxSizeBefore && !block.isReadInPlace()) {
      copiedSizeBefore += block.remainingSize();
    }
  }

  // Some room is left for the frame headers.
  if (copiedSizeBefore > kMaxCopiedSize / 2U || sizeBefore > kMaxSizeBefore) {
    getPendingOutputFragments(fragments, largeBlockIndex);
    return {.size = sizeBefore};
  }

  getPendingOutputFragments(fragments);
  copies = RawChars(kMaxCopiedSize);

  ZerocopyOutput output;
  // The pending fragments are replaced by those to send, never more numerous.
  const std::string_view* pNext = fragments.data();
  std::string_view* pEnd = fragments.data();

  // Adds the next pending fragment to those to send. Returns false, the output ending before it, if there is no room.
  const auto addNext = [&](bool inPlace) {
    std::string_view fragment = *pNext++;
    if (!inPlace || fragment.size() < kMinInPlaceSize) {
      if (fragment.size() > copies.availableCapacity()) {
        return false;
      }
      copies.unchecked_append(fragment);
      fragment = std::string_view(copies.end() - fragment.size(), fragment.size());
    }
    if (pEnd != fragments.data() && pEnd[-1].data() + pEnd[-1].size() == fragment.data()) {
      pEnd[-1] = std::string_view(pEnd[-1].data(), pEnd[-1].size() + fragment.size());
    } else if (pEnd != fragments.data() + ZeroCopyState::kMaxBuffers) {
      *pEnd++ = fragment;
    } else {
      return false;
    }
    output.size += fragment.size();
    return true;
  };

  bool hasRoom = true;
  bufferPos = _outputWritePos;
  auto blockIndex = _outputBlockReadPos;
  for (; hasRoom && blockIndex != _outputBlocks.size(); ++blockIndex) {
    const OutputBlock& block = _outputBlocks[blockIndex];
    if (block.kind() == OutputBlock::Kind::File) {
      break;  // its header is written with its payload
    }
    const bool inPlace = block.isReadInPlace();
    if (inPlace) {
      const std::size_t retainedSize = std::max(block.ownedSize(), minPayloadSize);
      if (output.nbPayloads != 0 && output.retainedSize + retainedSize > maxRetainedSize) {
        if (blockIndex > largeBlockIndex) {
          break;
        }
        // Too much to retain with the large payload.
        getPendingOutputFragments(fragments, largeBlockIndex);
        return {.size = sizeBefore};
      }
      ++output.nbPayloads;
      output.retainedSize += retainedSize;
    }
    if (bufferPos != block.bufferOffset()) {
      bufferPos = block.bufferOffset();
      hasRoom = addNext(false);
    }
    for (uint32_t nbFragments = block.pendingFragmentCount(); hasRoom && nbFragments != 0; --nbFragments) {
      hasRoom = addNext(inPlace);
    }
  }
  if (hasRoom && blockIndex == _outputBlocks.size() && bufferPos != _outputBuffer.size()) {
    (void)addNext(false);
  }
  fragments.setEnd(pEnd);
  return output;
}

std::size_t Http2Connection::onOutputWritten(std::size_t bytesWritten, OutputMemoryRecycler recycler,
                                             bool zerocopySent) {
  assert(bytesWritten <= pendingOutputSize());

  _controlBlockIndex = kNoOutputBlock;

  std::size_t nbFileBytes = 0;
  while (bytesWritten != 0 && _outputBlockReadPos < _outputBlocks.size()) {
    OutputBlock& block = _outputBlocks[_outputBlockReadPos];
    // The output buffer bytes before the block are sent first.
    const std::size_t bufferBytes = std::min(bytesWritten, block.bufferOffset() - _outputWritePos);
    _outputWritePos += bufferBytes;
    bytesWritten -= bufferBytes;
    if (bytesWritten == 0) {
      break;
    }

    const std::size_t consumed = std::min(bytesWritten, block.remainingSize());
    const std::size_t fileSizeBefore = block.kind() == OutputBlock::Kind::File ? block.remainingFileSize() : 0;
    block.consume(consumed);
    if (zerocopySent) {
      block.setZerocopySent();
    }
    _outputBlocksSize -= consumed;
    bytesWritten -= consumed;
    if (block.kind() == OutputBlock::Kind::File) {
      nbFileBytes += fileSizeBefore - block.remainingFileSize();
    }
    if (block.empty()) {
      block.release(recycler);
      ++_outputBlockReadPos;
    }
  }
  // The remaining bytes follow the last block.
  _outputWritePos += bytesWritten;
  assert(_outputWritePos <= _outputBuffer.size());

  if (_outputBlockReadPos == _outputBlocks.size()) {
    _outputBlocks.clear();
    _outputBlockReadPos = 0;
  } else if (_outputBlockReadPos >= kMinWrittenOutputBlocksToCompact &&
             2U * _outputBlockReadPos >= _outputBlocks.size()) {
    // A peer that keeps the queue from draining completely would otherwise make it grow forever with written (already
    // released) blocks. Erasing them once they are at least half of the queue moves at most as many blocks as written.
    _outputBlocks.erase(_outputBlocks.begin(),
                        _outputBlocks.begin() + static_cast<std::ptrdiff_t>(_outputBlockReadPos));
    _outputBlockReadPos = 0;
  }

  // The output buffer is kept, with its capacity: erase its written bytes once all are written (without any move), or
  // once they are at least half of it (moving at most as many bytes as written), so that it does not grow forever
  // either. The pending blocks are all sent after them.
  if (_outputWritePos != 0 &&
      (_outputWritePos == _outputBuffer.size() ||
       (_outputWritePos >= kMinWrittenOutputBufferBytesToCompact && 2U * _outputWritePos >= _outputBuffer.size()))) {
    for (auto blockIndex = _outputBlockReadPos; blockIndex < _outputBlocks.size(); ++blockIndex) {
      _outputBlocks[blockIndex].onBufferFrontErased(_outputWritePos);
    }
    if (_outputWritePos == _outputBuffer.size()) {
      _outputFramePos = 0;
    } else {
      skipWrittenBufferFrames();
      _outputFramePos -= _outputWritePos;
    }
    _outputBuffer.erase_front(_outputWritePos);
    _outputWritePos = 0;
  }
  _outputHoldsData = _outputHoldsData && hasPendingOutput();
  return nbFileBytes;
}

void Http2Connection::discardPendingOutput(OutputMemoryRecycler recycler) noexcept {
  // Of the blocks not written whole, only the memory of the first one may have been read, unless it was given to the
  // next one (see OutputBlock::splitBefore()). The blocks before them, written whole, already gave theirs back.
  const auto it = std::find_if(_outputBlocks.begin() + static_cast<std::ptrdiff_t>(_outputBlockReadPos),
                               _outputBlocks.end(), [](const OutputBlock& block) { return block.zerocopySent(); });
  if (it != _outputBlocks.end()) {
    it->release(recycler);
  }
  _outputBlocks.clear();
  _outputBlocksSize = 0;
  _outputBlockReadPos = 0;
  _controlBlockIndex = kNoOutputBlock;
  _outputBuffer.clear();
  _outputWritePos = 0;
  _outputFramePos = 0;
  _outputHoldsData = false;
}

void Http2Connection::queueOutputBlock(HttpMessageData&& owner, std::span<const std::byte> payload, uint32_t streamId,
                                       bool endStream, OutputBlock::Kind kind) {
  const OutputBlock& block = _outputBlocks.emplace_back(std::move(owner), payload, _outputBuffer.size(),
                                                        _peerSettings.maxFrameSize, streamId, endStream, kind);
  _outputBlocksSize += block.remainingSize();
}

void Http2Connection::insertOutputBlock(vector<OutputBlock>::size_type blockIndex, OutputBlock&& block) {
  _outputBlocks.insert(_outputBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex), std::move(block));
}

void Http2Connection::skipWrittenBufferFrames() noexcept {
  while (_outputFramePos < _outputWritePos) {
    _outputFramePos = nextBufferFramePos(_outputFramePos);
  }
  assert(_outputFramePos <= _outputBuffer.size());
}

inline void Http2Connection::prioritizeLastFrame(std::size_t frameSize) {
  if (pendingOutputSize() - frameSize >= kMaxEncryptedOutputBytes) [[unlikely]] {
    sendLastFrameAhead(frameSize);
  }
}

void Http2Connection::sendLastFrameAhead(std::size_t frameSize) {
  assert(pendingOutputSize() - frameSize >= kMaxEncryptedOutputBytes);

  // The frames sent ahead while no output is written share a single block, behind each other: however many they are
  // (a peer may flood the connection with PING frames), they cost neither a search, a block nor a move of the next
  // blocks each.
  const std::size_t lastFramePos = _outputBuffer.size() - frameSize;
  const std::span<const std::byte> frame(_outputBuffer.data() + lastFramePos, frameSize);
  if (_controlBlockIndex == kNoOutputBlock) {
    _controlBlockIndex = insertControlBlock(frame, lastFramePos);
  } else {
    _outputBlocks[_controlBlockIndex].appendControlFrame(frame);
  }
  _outputBlocksSize += frameSize;
  _outputBuffer.setSize(lastFramePos);
}

vector<Http2Connection::OutputBlock>::size_type Http2Connection::insertControlBlock(std::span<const std::byte> frame,
                                                                                    std::size_t bufferSize) {
  skipWrittenBufferFrames();

  std::size_t nbBytesAhead = 0;  // the pending bytes before 'bufferPos', then before 'framePos'
  std::size_t bufferPos = _outputWritePos;
  std::size_t framePos = _outputFramePos;
  auto blockIndex = _outputBlockReadPos;
  for (;; ++blockIndex) {
    // The frames of the output buffer before the block.
    const std::size_t bufferEnd =
        blockIndex == _outputBlocks.size() ? bufferSize : _outputBlocks[blockIndex].bufferOffset();
    while (framePos < bufferEnd && nbBytesAhead + (framePos - bufferPos) < kMaxEncryptedOutputBytes) {
      framePos = nextBufferFramePos(framePos);
    }
    nbBytesAhead += framePos - bufferPos;
    bufferPos = framePos;
    if (nbBytesAhead >= kMaxEncryptedOutputBytes) {
      break;
    }

    // At least that much output is pending before the frame.
    assert(blockIndex < _outputBlocks.size());
    OutputBlock& block = _outputBlocks[blockIndex];
    const uint32_t frameIndex = block.separableFrameIndex(kMaxEncryptedOutputBytes - nbBytesAhead);
    if (frameIndex != block.frameCount()) {
      // The frame goes between two DATA frames of the block.
      insertOutputBlock(blockIndex, block.splitBefore(frameIndex));
      ++blockIndex;
      break;
    }
    nbBytesAhead += block.remainingSize();
  }

  if (blockIndex < _outputBlocks.size() && _outputBlocks[blockIndex].kind() == OutputBlock::Kind::Control) {
    // The little output written since the previous frame sent ahead did not move the place of the next one. The write
    // position only moves forward: a frame never goes before those already sent ahead.
    assert(_outputBlocks[blockIndex].bufferOffset() == framePos);
    _outputBlocks[blockIndex].appendControlFrame(frame);
  } else {
    insertOutputBlock(blockIndex, OutputBlock(frame, framePos));
  }
  return blockIndex;
}

void Http2Connection::initiateGoAway(ErrorCode errorCode, ErrorMsg msg) {
  if (_state == ConnectionState::Closed || _state == ConnectionState::GoAwaySent) {
    return;
  }

  writeGoAway(errorCode, msg);
  _state = ConnectionState::GoAwaySent;
}

void Http2Connection::writeGoAway(ErrorCode errorCode, ErrorMsg msg) {
  WriteGoAwayFrame(_outputBuffer, _lastPeerStreamId, errorCode, msg);
  recordFrame(true, FrameType::GoAway, 8U + ConvertProcessResultErrorMsgToSv(msg).size());
}

Http2Connection::ProcessResult Http2Connection::checkTimeouts(std::chrono::steady_clock::time_point now,
                                                              std::chrono::steady_clock::time_point lastActivity) {
  using TimePoint = std::chrono::steady_clock::time_point;
  if (_state == ConnectionState::Closed) {
    // Its GOAWAY is the last frame of the connection (RFC 9113 §5.4.1): it awaits nothing from the peer, and sends no
    // PING. It closes once the GOAWAY is written.
    return ProcessResult{ProcessResult::Action::Continue};
  }
  if (_settingsSent && !_settingsAcked) {
    if (_settingsAckDeadline == TimePoint{}) {
      // The first check since the SETTINGS were sent starts their wait: no clock read to send them.
      _settingsAckDeadline = DeadlineAfter(now, _localSettings.settingsTimeout);
    } else if (now >= _settingsAckDeadline) {
      return connectionError(ErrorCode::SettingsTimeout, ErrorMsg::SETTINGSTimeout);
    }
  }
  if (_headerBlockStreamId != 0) {
    // The peer may send nothing but the CONTINUATION frames of its field block, which blocks the connection until it
    // ends. A peer sends it at once: its frames do not restart the wait, a peer trickling them would keep it forever.
    if (_headerBlockDeadline == TimePoint{}) {
      _headerBlockDeadline = DeadlineAfter(now, _localSettings.streamIdleTimeout);
    } else if (now >= _headerBlockDeadline) {
      return connectionError(ErrorCode::NoError, ErrorMsg::HeaderBlockTimeout);
    }
  }
  if (_pingAckDeadline != TimePoint{}) {
    // A peer active since the PING is alive: the PING may wait behind the output queued before it, which the peer
    // reads slowly. Its acknowledgement is awaited from the last activity (only an activity after the PING was sent
    // moves the deadline).
    if (now >= std::max(_pingAckDeadline, DeadlineAfter(lastActivity, _localSettings.pingTimeout))) {
      return connectionError(ErrorCode::NoError, ErrorMsg::PINGTimeout);
    }
  } else if (_activeStreamCount != 0 && now >= DeadlineAfter(lastActivity, _localSettings.pingInterval)) {
    sendPing(PingFrame{});
    _pingAckDeadline = DeadlineAfter(now, _localSettings.pingTimeout);
    return ProcessResult{ProcessResult::Action::OutputReady};
  }
  return ProcessResult{ProcessResult::Action::Continue};
}

void Http2Connection::sendPing(PingFrame pingFrame) {
  WritePingFrame(_outputBuffer, pingFrame);
  recordFrame(true, FrameType::Ping, sizeof(pingFrame.opaqueData));
}

void Http2Connection::sendServerPreface() {
  // Only send if we're a server and haven't sent SETTINGS yet
  if (!_isServer || _settingsSent) {
    return;
  }

  // For TLS ALPN "h2", the server sends SETTINGS immediately without waiting for client preface.
  // However, we keep state as AwaitingPreface because we still need to receive and validate
  // the client's connection preface ("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n").
  // The difference from h2c is just the order: for h2, server sends SETTINGS first.
  sendSettings();
}

void Http2Connection::sendClientPreface() {
  // Only send if we're a client and haven't sent SETTINGS yet
  if (_isServer || _settingsSent) {
    return;
  }

  // Write the client connection preface magic string
  _outputBuffer.append(reinterpret_cast<const std::byte*>(kConnectionPreface.data()), kConnectionPrefaceLength);
  _outputFramePos = _outputBuffer.size();

  // Send SETTINGS frame
  sendSettings();

  // Move to awaiting settings (waiting for server's SETTINGS)
  _state = ConnectionState::AwaitingSettings;
}

// ============================
// Stream management
// ============================

Http2Stream* Http2Connection::getStream(uint32_t streamId) noexcept { return _streams.find(streamId); }

void Http2Connection::closeStream(Http2Stream& stream, ErrorCode errorCode, bool notifySink) {
  assert(stream.isClosed());

  if (!stream.markClosedNotified()) {
    return;
  }

  const uint32_t streamId = stream.id();

  log::debug("Stream {} is now closed with error code {}", streamId, static_cast<uint32_t>(errorCode));
  if (errorCode != ErrorCode::NoError) {
    stream.setErrorCode(errorCode);
  }
  assert(_activeStreamCount != 0);
  --_activeStreamCount;
  recordStreamClosed(streamId, errorCode);

  if (notifySink && _pSink != nullptr) {
    _pSink->onStreamClosed(streamId);
  }

  // Don't remove immediately - keep for a short time for late frames.
  _closedStreamsFifo.push_back(streamId);
  if (_closedStreamsPruning == ClosedStreamsPruning::Immediate) {
    pruneClosedStreams();
  } else {
    _closedStreamsPruning = ClosedStreamsPruning::Pending;
  }
}

void Http2Connection::pruneClosedStreams() {
  if (_closedStreamsFifo.size() <= kClosedStreamsMaxRetained) {
    return;
  }
  // The oldest ones are erased at once: a single move of the retained ones, whatever the number of streams closed
  // while a frame was processed.
  const auto pruneEnd = _closedStreamsFifo.end() - kClosedStreamsMaxRetained;
  for (auto pos = _closedStreamsFifo.begin(); pos != pruneEnd; ++pos) {
    Http2Stream* pStream = _streams.find(*pos);
    assert(pStream != nullptr && pStream->isClosed());
    _streams.erase(*pStream);
  }
  _closedStreamsFifo.erase(_closedStreamsFifo.begin(), pruneEnd);
}

bool Http2Connection::wasPruned(uint32_t streamId) const noexcept {
  return (streamId & 1U) != 0 && streamId <= (_isServer ? _lastPeerStreamId : _lastLocalStreamId) &&
         std::ranges::none_of(_skippedStreamIds, [streamId](SkippedStreamIds skipped) {
           return skipped.after < streamId && streamId < skipped.before;
         });
}

void Http2Connection::recordSkippedStreamIds(uint32_t streamId) {
  // Bounded for a client that keeps skipping ids: its oldest range is forgotten, its ids being then taken for those of
  // pruned streams, whose frames are ignored.
  if (_skippedStreamIds.size() == kSkippedStreamIdRangesMaxRetained) {
    _skippedStreamIds.erase(_skippedStreamIds.begin());
  }
  _skippedStreamIds.emplace_back(_lastPeerStreamId, streamId);
}

// ============================
// Frame sending
// ============================

Http2Stream* Http2Connection::findOrOpenStream(uint32_t streamId) {
  if (Http2Stream* pStream = _streams.find(streamId); pStream != nullptr) {
    return pStream;
  }
  // A stream once closed, then forgotten, is never opened again (RFC 9113 §5.1.1): a response is sent on a stream of
  // the peer that is still known.
  assert(streamId > (isPeerStream(streamId) ? _lastPeerStreamId : _lastLocalStreamId));
  if (!canCreateStreams()) {
    return nullptr;
  }

  // Counted once open, which takes memory.
  Http2Stream& stream = _streams.open(streamId, _peerSettings.initialWindowSize, newStreamRecvWindow(streamId));
  ++_activeStreamCount;
  recordStreamOpened(true);
  if (!isPeerStream(streamId)) {
    _lastLocalStreamId = std::max(_lastLocalStreamId, streamId);
    _priorityFrameCount = 0;
  }
  return &stream;
}

namespace {
// Encode a regular field of a message and return its size in the header list. A connection-specific field, which may
// be set on a message for HTTP/1.1, is dropped: it would make an HTTP/2 message malformed (RFC 9113 §8.2.2).
uint64_t EncodeRegularField(HpackEncoder& encoder, RawBytes& output, std::string_view name, std::string_view value) {
  // All header names should be normalized to lower-case at this step.
  assert(std::ranges::all_of(name, [](char ch) { return ch < 'A' || ch > 'Z'; }));

  // RFC 9113 §8.2.1: an HTTP/2 field value must not carry leading/trailing OWS (unlike HTTP/1.1, where it is
  // tolerated). HttpMessage / HttpResponse guarantees that values are always trimmed.
  assert(IsOwsTrimmed(value));

  if (http::IsConnectionSpecificField(name, value)) [[unlikely]] {
    return 0;
  }
  return encoder.encode(output, name, value, HpackEncoder::IndexingModeOf(name, value));
}
}  // namespace

ErrorCode Http2Connection::sendRequestHeaders(uint32_t streamId, http::Method method, bool isTlsRequest,
                                              std::string_view target, std::string_view authority,
                                              HeadersView headersView, bool endStream, std::string_view cookies) {
  Http2Stream* pStream = findOrOpenStream(streamId);
  if (pStream == nullptr) {
    return ErrorCode::RefusedStream;
  }
  const ErrorCode err = pStream->onSendHeaders(endStream);
  if (err != ErrorCode::NoError) {
    return err;
  }

  const std::size_t blockPos = beginHeaderBlock(headersView.size() + cookies.size(), 24UL);

  uint64_t headerListSize = 0;
  if (!target.empty()) {
    // pseudo headers for requests.
    const std::string_view methodStr = http::MethodToStr(method);
    const std::string_view scheme = isTlsRequest ? "https" : "http";

    headerListSize += _hpackEncoder.encode(_outputBuffer, http::PseudoHeaderMethod, methodStr);
    headerListSize += _hpackEncoder.encode(_outputBuffer, http::PseudoHeaderScheme, scheme);
    headerListSize += _hpackEncoder.encode(_outputBuffer, http::PseudoHeaderAuthority, authority);
    // Without indexing by default, like nghttp2 and Chromium: an API client sends many distinct paths (resource ids,
    // queries), each of which would be a dynamic table insertion on both ends, evicting the fields that do repeat.
    const HpackEncoder::IndexingMode pathMode = _localSettings.indexRequestPath
                                                    ? HpackEncoder::IndexingMode::Indexed
                                                    : HpackEncoder::IndexingMode::WithoutIndexing;
    headerListSize += _hpackEncoder.encode(_outputBuffer, http::PseudoHeaderPath, target, pathMode);
  }

  // One field per cookie-pair: each is indexed (or, when short enough to be guessed, never indexed) on its own, so that
  // the unchanged cookies of the next requests are sent as indexes.
  while (!cookies.empty()) {
    const std::size_t separatorPos = cookies.find(http::CookiePairSep);
    const std::string_view cookie = cookies.substr(0, separatorPos);
    headerListSize +=
        _hpackEncoder.encode(_outputBuffer, http::Cookie, cookie, HpackEncoder::IndexingModeOf(http::Cookie, cookie));
    cookies = separatorPos == std::string_view::npos ? std::string_view{}
                                                     : cookies.substr(separatorPos + http::CookiePairSep.size());
  }

  // The Host header is sent as :authority.
  for (const auto [name, value] : headersView) {
    if (name != http::Host) {
      headerListSize += EncodeRegularField(_hpackEncoder, _outputBuffer, name, value);
    }
  }

  finishHeaderBlock(streamId, endStream, blockPos, headerListSize);

  return ErrorCode::NoError;
}

ErrorCode Http2Connection::sendHeaders(uint32_t streamId, http::StatusCode statusCode, HeadersView headersView,
                                       bool endStream, const ConcatenatedHeaders* pGlobalHeaders,
                                       std::string_view date) {
  Http2Stream* pStream = findOrOpenStream(streamId);
  if (pStream == nullptr) {
    return ErrorCode::RefusedStream;
  }
  return sendHeaders(*pStream, statusCode, headersView, endStream, pGlobalHeaders, date);
}

ErrorCode Http2Connection::sendHeaders(Http2Stream& stream, http::StatusCode statusCode, HeadersView headersView,
                                       bool endStream, const ConcatenatedHeaders* pGlobalHeaders,
                                       std::string_view date) {
  const ErrorCode err = stream.onSendHeaders(endStream);
  if (err != ErrorCode::NoError) {
    return err;
  }

  const std::size_t blockPos = beginHeaderBlock(
      headersView.size() + date.size() + (pGlobalHeaders != nullptr ? pGlobalHeaders->fullSizeWithLastSep() : 0), 4UL);

  assert(statusCode == 0 || (statusCode >= 100 && statusCode <= 999));

  uint64_t headerListSize = 0;
  if (statusCode >= 100) {
    // Encode :status pseudo-header first if present
    headerListSize += _hpackEncoder.encodeStatus(_outputBuffer, statusCode);
  }
  if (!date.empty()) {
    headerListSize += _hpackEncoder.encodeDate(_outputBuffer, date);
  }

  for (const auto [name, value] : headersView) {
    headerListSize += EncodeRegularField(_hpackEncoder, _outputBuffer, name, value);
  }

  if (pGlobalHeaders != nullptr) {
    for (const auto [headerName, headerValue] : HeadersView(pGlobalHeaders->fullStringWithLastSep())) {
      // Global header names should have been validated in the config.
      assert(std::ranges::all_of(headerName, [](char ch) { return ch < 'A' || ch > 'Z'; }));
      assert(!http::IsConnectionSpecificField(headerName, headerValue));
      // Skip if already present in request-specific headers. We can use case sensitive search because global headers
      // are already lower-cased in the config, and request-specific headers are lower-cased above.
      std::string_view headerNameWithColon(headerName.data(), headerName.size() + http::HeaderSep.size());
      if (headersView.containsCaseSensitive(headerNameWithColon)) {
        continue;
      }

      // The same in each response: always indexed.
      assert(IsOwsTrimmed(headerValue));
      headerListSize += _hpackEncoder.encode(_outputBuffer, headerName, headerValue);
    }
  }

  finishHeaderBlock(stream.id(), endStream, blockPos, headerListSize);

  return ErrorCode::NoError;
}

ErrorCode Http2Connection::prepareSendData(Http2Stream& stream, std::size_t dataSize, bool endStream) {
  if (!stream.canSend()) {
    return ErrorCode::StreamClosed;
  }
  assert(_connectionSendWindow >= 0);  // unlike the window of a stream
  // NOLINTNEXTLINE(modernize-use-integer-sign-comparison)
  if (static_cast<std::size_t>(_connectionSendWindow) < dataSize) {
    return ErrorCode::FlowControlError;
  }
  if (!stream.consumeSendWindow(dataSize)) {
    return ErrorCode::FlowControlError;
  }

  _connectionSendWindow -= static_cast<int32_t>(dataSize);
  _outputHoldsData = _outputHoldsData || dataSize != 0;

  // canSend() above ensures the stream is Open or HalfClosedRemote, which are exactly the states onSendData() handles.
  const ErrorCode err = stream.onSendData(endStream);
  assert(err == ErrorCode::NoError);

  recordFrame(true, FrameType::Data, dataSize,
              (dataSize + _peerSettings.maxFrameSize - 1U) / _peerSettings.maxFrameSize);

  return err;
}

ErrorCode Http2Connection::sendData(uint32_t streamId, std::span<const std::byte> data, bool endStream) {
  Http2Stream* pStream = _streams.find(streamId);
  return pStream == nullptr ? ErrorCode::ProtocolError : sendData(*pStream, data, endStream);
}

ErrorCode Http2Connection::sendData(uint32_t streamId, HttpMessageData&& owner, std::span<const std::byte> data,
                                    bool endStream) {
  Http2Stream* pStream = _streams.find(streamId);
  return pStream == nullptr ? ErrorCode::ProtocolError : sendData(*pStream, std::move(owner), data, endStream);
}

ErrorCode Http2Connection::sendData(uint32_t streamId, RawBytes&& owner, std::size_t dataOffset, std::size_t dataSize,
                                    bool endStream) {
  Http2Stream* pStream = _streams.find(streamId);
  return pStream == nullptr ? ErrorCode::ProtocolError
                            : sendData(*pStream, std::move(owner), dataOffset, dataSize, endStream);
}

ErrorCode Http2Connection::sendData(Http2Stream& stream, std::span<const std::byte> data, bool endStream) {
  const ErrorCode err = prepareSendData(stream, data.size(), endStream);
  if (err != ErrorCode::NoError) {
    return err;
  }

  if (data.size() <= kMaxInlineDataFrameCopySize) {
    std::byte* pData =
        PrepareDataFrameGetStartPtr(_outputBuffer, stream.id(), static_cast<uint32_t>(data.size()), endStream);
    if (pData != data.data()) {
      Copy(data.data(), data.size(), pData);
    }
  } else {
    RawBytes copy(data);
    const std::span<const std::byte> copiedData(copy.data(), copy.size());
    queueDataBlock(OwnerOf(std::move(copy)), copiedData, stream.id(), endStream);
    _outputBlocks.back().forbidZerocopy();
  }
  return ErrorCode::NoError;
}

ErrorCode Http2Connection::sendData(Http2Stream& stream, HttpMessageData&& owner, std::span<const std::byte> data,
                                    bool endStream) {
  const ErrorCode err = prepareSendData(stream, data.size(), endStream);
  if (err != ErrorCode::NoError) {
    return err;
  }

  assert(!data.empty());
  if (data.size() <= kMaxInlineDataFrameCopySize) {
    std::byte* pData =
        PrepareDataFrameGetStartPtr(_outputBuffer, stream.id(), static_cast<uint32_t>(data.size()), endStream);
    Copy(data.data(), data.size(), pData);
  } else {
    queueDataBlock(std::move(owner), data, stream.id(), endStream);
  }
  return ErrorCode::NoError;
}

ErrorCode Http2Connection::sendData(Http2Stream& stream, RawBytes&& owner, std::size_t dataOffset, std::size_t dataSize,
                                    bool endStream) {
  assert(dataOffset <= owner.size());
  assert(dataSize <= owner.size() - dataOffset);
  const std::span<const std::byte> data(owner.data() + dataOffset, dataSize);
  return sendData(stream, OwnerOf(std::move(owner)), data, endStream);
}

void Http2Connection::sendFileFrame(Http2Stream& stream, uint32_t payloadSize) {
  assert(payloadSize <= _peerSettings.maxFrameSize);
  [[maybe_unused]] const ErrorCode err = prepareSendData(stream, payloadSize, false);
  assert(err == ErrorCode::NoError);
  const OutputBlock& block = _outputBlocks.emplace_back(payloadSize, _outputBuffer.size(), stream.id());
  _outputBlocksSize += block.remainingSize();
}

void Http2Connection::fillFileFrame() {
  assert(_outputBlockReadPos < _outputBlocks.size());
  _outputBlocks[_outputBlockReadPos].fillFilePayload();
}

std::byte* Http2Connection::nextInlineDataPayload(std::size_t dataSize) {
  assert(dataSize <= kMaxInlineDataFrameCopySize);
  _outputBuffer.ensureAvailableCapacityExponential(FrameHeader::kSize + dataSize);
  return _outputBuffer.data() + _outputBuffer.size() + FrameHeader::kSize;
}

void Http2Connection::retainUntilWritten(HttpMessageData&& owner, std::span<const std::byte> sentData) noexcept {
  // Only the frames count toward the limits of the output: a client resetting its streams without reading could
  // otherwise make it retain far more memory, in bodies of which it only gets the first bytes.
  const std::size_t maxCopySize = owner.retainedSize() / 2U;
  // The last block of this memory is released after the other ones.
  for (auto blockIndex = _outputBlocks.size(); blockIndex != _outputBlockReadPos; --blockIndex) {
    OutputBlock& block = _outputBlocks[blockIndex - 1U];
    if (block.isPayloadIn(sentData) && !block.copyPayload(maxCopySize)) {
      block.setOwner(std::move(owner));
      return;
    }
  }
}

[[nodiscard]] std::pair<std::byte*, ErrorCode> Http2Connection::sendDataInline(uint32_t streamId, std::size_t dataSize,
                                                                               bool endStream) {
  Http2Stream* pStream = _streams.find(streamId);
  if (pStream == nullptr) [[unlikely]] {
    return {nullptr, ErrorCode::ProtocolError};
  }
  const ErrorCode err = prepareSendData(*pStream, dataSize, endStream);
  if (err != ErrorCode::NoError) {
    return {nullptr, err};
  }

  return {PrepareDataFrameGetStartPtr(_outputBuffer, streamId, static_cast<uint32_t>(dataSize), endStream),
          ErrorCode::NoError};
}

void Http2Connection::sendRstStream(uint32_t streamId, ErrorCode errorCode) {
  // A stream is reset while it is known: once closed, then forgotten, no frame other than PRIORITY can be sent on it
  // (RFC 9113 §5.1).
  Http2Stream* pStream = _streams.find(streamId);
  assert(pStream != nullptr);
  if (pStream->isClosed()) [[unlikely]] {
    // Closed through the send path (END_STREAM sent while half-closed remote), or reset already: nothing to reset, and
    // the sink is told only once that the stream closed.
    closeStream(*pStream);
    return;
  }

  WriteRstStreamFrame(_outputBuffer, streamId, errorCode);
  recordFrame(true, FrameType::RstStream, sizeof(uint32_t));
  if (isPeerStream(streamId) && IsResetForAnErrorOfThePeer(errorCode)) {
    ++_nbPeerStreamsReset;
  }

  pStream->onSendRstStream();
  pStream->setErrorCode(errorCode);
  closeStream(*pStream, errorCode);
  if (_pSink != nullptr) {
    _pSink->onStreamReset(streamId, errorCode, /*byPeer=*/false);
  }
}

void Http2Connection::resetMalformedStream(uint32_t streamId) {
  if (_pTelemetryContext != nullptr) {
    _pTelemetryContext->counterAdd("aeronet.http2.streams.rejected_malformed");
  }
  sendRstStream(streamId, ErrorCode::ProtocolError);
}

void Http2Connection::holdStreamRecvWindow(uint32_t streamId) noexcept {
  Http2Stream* pStream = getStream(streamId);
  if (pStream != nullptr) {
    pStream->holdRecvWindow(true);
  }
}

void Http2Connection::releaseStreamRecvWindow(uint32_t streamId) {
  Http2Stream* pStream = getStream(streamId);
  if (pStream == nullptr || !pStream->recvWindowHeld()) {
    return;
  }
  pStream->holdRecvWindow(false);
  replenishStreamRecvWindow(*pStream);  // above the threshold, the next DATA frame replenishes it
}

void Http2Connection::replenishStreamRecvWindow(Http2Stream& stream) {
  const uint32_t windowSize = _localSettings.initialWindowSize;
  if (stream.canReceive() && stream.recvWindow() <= ReplenishThreshold(windowSize)) {
    sendWindowUpdate(stream.id(), static_cast<uint32_t>(static_cast<int32_t>(windowSize) - stream.recvWindow()));
  }
}

uint32_t Http2Connection::newStreamRecvWindow(uint32_t streamId) const noexcept {
  // Until it receives our SETTINGS, the peer may use the default window (RFC 9113 §6.9.3) on the streams it opens. A
  // larger window accepts it from the start, whereas a smaller one has to wait for the acknowledgement of the SETTINGS.
  // The streams we open follow our SETTINGS on the wire: the peer has applied them when it sees these streams.
  return _settingsAcked || !isPeerStream(streamId)
             ? _localSettings.initialWindowSize
             : std::max(_localSettings.initialWindowSize, kDefaultInitialWindowSize);
}

bool Http2Connection::finalizeSendClosedStream(uint32_t streamId) {
  Http2Stream* pStream = _streams.find(streamId);
  if (pStream == nullptr || !pStream->isClosed()) {
    return false;
  }
  closeStream(*pStream);
  return true;
}

bool Http2Connection::finalizeAnsweredStream(Http2Stream& stream) {
  if (!stream.isClosed()) {
    return false;
  }
  closeStream(stream, ErrorCode::NoError, /*notifySink=*/false);
  return true;
}

void Http2Connection::sendWindowUpdate(uint32_t streamId, uint32_t increment) {
  assert(increment != 0);  // a PROTOCOL_ERROR for the peer (RFC 9113 §6.9)
  // The peer may wait for this credit to send the rest of a request body, whereas it may read the output already queued
  // (a large response, or a file read ahead of the socket) slowly: the frame is sent ahead of it.
  prioritizeLastFrame(WriteWindowUpdateFrame(_outputBuffer, streamId, increment));
  recordFrame(true, FrameType::WindowUpdate, sizeof(uint32_t));

  // Security hardening: check for recv-window overflow (must not exceed 2^31-1
  // per RFC 9113 §6.9.1), matching the overflow guard on the send-window side.
  if (streamId == 0) {
    int64_t newWindow = static_cast<int64_t>(_connectionRecvWindow) + static_cast<int64_t>(increment);
    _connectionRecvWindow =
        static_cast<int32_t>(std::min(newWindow, static_cast<int64_t>(std::numeric_limits<int32_t>::max())));
  } else {
    Http2Stream* pStream = getStream(streamId);
    if (pStream != nullptr) {
      // Beyond 2^31-1, the window is left as is: replenishStreamRecvWindow() never goes beyond the initial window size.
      static_cast<void>(pStream->increaseRecvWindow(increment));
    }
  }
}

// ============================
// Frame processing
// ============================

Http2Connection::ProcessResult Http2Connection::processPreface(std::span<const std::byte> data) {
  if (_isServer) {
    // The client preface is rejected at its first invalid byte (RFC 9113 §3.4), without waiting for the rest of it: a
    // client sending something else, shorter, may wait for an answer.
    const std::string_view dataView(reinterpret_cast<const char*>(data.data()),
                                    std::min(data.size(), kConnectionPrefaceLength));
    if (!kConnectionPreface.starts_with(dataView)) [[unlikely]] {
      return connectionError(ErrorCode::ProtocolError, ErrorMsg::InvalidConnectionPreface);
    }
    if (dataView.size() < kConnectionPrefaceLength) {
      return ProcessResult{ProcessResult::Action::Continue};
    }

    _state = ConnectionState::AwaitingSettings;

    // Server sends its SETTINGS immediately after receiving preface (for h2c).
    // For h2 (TLS ALPN), SETTINGS may have already been sent via sendServerPreface(),
    // so we check _settingsSent to avoid sending twice.
    if (!_settingsSent) {
      sendSettings();
    }

    return ProcessResult{ProcessResult::Action::OutputReady, kConnectionPrefaceLength};
  }
  // Client-side: we would have sent preface first
  // For now, just move to awaiting settings
  _state = ConnectionState::AwaitingSettings;
  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::processFrames(std::span<const std::byte> data,
                                                              uint32_t outputHighWaterMark) {
  std::size_t totalConsumed = 0;

  while (data.size() >= FrameHeader::kSize) {
    if (pendingOutputSize() >= outputHighWaterMark) {
      break;
    }
    const FrameHeader header = ParseFrameHeader(data);
    const uint32_t headerLength = header.length();

    // Check frame size limits
    if (headerLength > _localSettings.maxFrameSize) {
      return connectionError(ErrorCode::FrameSizeError, ErrorMsg::FrameExceedsMaximumSize);
    }

    const uint32_t totalFrameSize = FrameHeader::kSize + headerLength;
    if (data.size() < totalFrameSize) {
      // Need more data
      break;
    }

    const auto payload = data.subspan(FrameHeader::kSize, headerLength);

    recordFrame(false, header.type(), headerLength);

    _closedStreamsPruning = ClosedStreamsPruning::AfterFrame;
    ProcessResult result = processFrame(header, payload);
    if (_closedStreamsPruning == ClosedStreamsPruning::Pending) {
      pruneClosedStreams();
    }
    _closedStreamsPruning = ClosedStreamsPruning::Immediate;

    // The current frame was processed, include it in bytes consumed.
    totalConsumed += totalFrameSize;

    if (result.action != ProcessResult::Action::Continue && result.action != ProcessResult::Action::OutputReady) {
      result.bytesConsumed = totalConsumed;
      return result;
    }

    data = data.subspan(totalFrameSize);
  }

  return {hasPendingOutput() ? ProcessResult::Action::OutputReady : ProcessResult::Action::Continue, totalConsumed};
}

Http2Connection::ProcessResult Http2Connection::processFrame(FrameHeader header, std::span<const std::byte> payload) {
  // CONTINUATION frames must follow HEADERS/PUSH_PROMISE
  if (_headerBlockStreamId != 0 && header.type() != FrameType::Continuation) {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::ExpectedCONTINUATIONFrame);
  }

  switch (header.type()) {
    case FrameType::Data:
      return handleDataFrame(header, payload);
    case FrameType::Headers:
      return handleHeadersFrame(header, payload);
    case FrameType::Priority:
      return handlePriorityFrame(header, payload);
    case FrameType::RstStream:
      return handleRstStreamFrame(header, payload);
    case FrameType::Settings:
      return handleSettingsFrame(header, payload);
    case FrameType::PushPromise:
      // A server cannot receive PUSH_PROMISE (RFC 9113 §8.4), and aeronet clients disable push with
      // SETTINGS_ENABLE_PUSH = 0, making it a connection error for them as well (RFC 9113 §6.6).
      return connectionError(ErrorCode::ProtocolError, ErrorMsg::UnexpectedPUSH_PROMISE);
    case FrameType::Ping:
      return handlePingFrame(header, payload);
    case FrameType::GoAway:
      if (header.streamId() != 0) {
        return connectionError(ErrorCode::ProtocolError, ErrorMsg::GOAWAYFrameOnNonZeroStream);
      }
      return handleGoAwayFrame(payload);
    case FrameType::WindowUpdate:
      return handleWindowUpdateFrame(header, payload);
    case FrameType::Continuation:
      return handleContinuationFrame(header, payload);
    default:
      // Unknown frame types are ignored (RFC 9113 §4.1), like the extensions that clients send (PRIORITY_UPDATE of
      // RFC 9218 for instance): not logged above debug level, as any client can send them.
      log::debug("Ignoring unknown frame type {}", static_cast<uint32_t>(header.type()));
      return ProcessResult{ProcessResult::Action::Continue};
  }
}

Http2Connection::ProcessResult Http2Connection::handleDataFrame(FrameHeader header,
                                                                std::span<const std::byte> payload) {
  const uint32_t streamId = header.streamId();
  if (streamId == 0) {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::DATAFrameOnStreamZero);
  }

  DataFrame frame;
  FrameParseResult parseResult = ParseDataFrame(header, payload, frame);
  if (parseResult != FrameParseResult::Ok) {
    if (parseResult == FrameParseResult::InvalidPadding) {
      return connectionError(ErrorCode::ProtocolError, ErrorMsg::InvalidPaddingInDATAFrame);
    }
    return connectionError(ErrorCode::FrameSizeError, ErrorMsg::InvalidDATAFrame);
  }

  const bool endStream = header.hasFlag(FrameFlags::DataEndStream);
  if (isEmptyFrameFlood(frame.data.empty() && !endStream)) [[unlikely]] {
    return connectionError(ErrorCode::EnhanceYourCalm, ErrorMsg::TooManyEmptyFrames);
  }

  // Flow control: count full payload including padding
  int32_t payloadSize = static_cast<int32_t>(payload.size());

  if (payloadSize > _connectionRecvWindow) {
    return connectionError(ErrorCode::FlowControlError, ErrorMsg::ConnectionFlowControlExceeded);
  }
  _connectionRecvWindow -= payloadSize;

  Http2Stream* pStream = _streams.find(streamId);
  if (pStream == nullptr || !pStream->canReceive() || !pStream->consumeRecvWindow(static_cast<uint32_t>(payloadSize)))
      [[unlikely]] {
    return discardDataFrame(streamId, pStream);
  }
  Http2Stream& stream = *pStream;

  // canReceive() above already ensures the stream is Open or HalfClosedLocal,
  // which are exactly the states onRecvData() handles — so this cannot fail.
  [[maybe_unused]] ErrorCode err = stream.onRecvData(endStream);
  assert(err == ErrorCode::NoError);

  // Invoke callback
  if (_pSink != nullptr) {
    _pSink->onData(streamId, frame.data, endStream);
    // The streams the callback closed are pruned after the frame: 'stream' is still valid.
    assert(&stream == _streams.find(streamId));

    // Replenish a receive window only after half its configured credit has been consumed. Restoring the
    // full credit at once keeps large transfers moving while avoiding two tiny WINDOW_UPDATE frames for
    // every DATA frame. A stream-level update is useless after END_STREAM, or for a stream whose window is held or
    // that the callback reset, but connection-level credit is retained for later streams on the same connection.
    if (payloadSize > 0) {
      if (!endStream && !stream.recvWindowHeld()) {
        replenishStreamRecvWindow(stream);
      }

      replenishConnectionRecvWindow();
    }
  }

  if (endStream && stream.isClosed()) {
    closeStream(stream);
  }

  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::discardDataFrame(uint32_t streamId, const Http2Stream* pStream) {
  // RFC 9113 §5.1: DATA on an idle stream is a connection error.
  if (pStream == nullptr && isIdleStream(streamId)) {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::DATAOnIdleStream);
  }
  // The discarded frame still consumed connection-level credit.
  replenishConnectionRecvWindow();
  if (pStream == nullptr || pStream->isClosed()) {
    // Sent before the peer received our RST_STREAM, or after the stream closed: ignored, no frame other than PRIORITY
    // being sent on a closed stream (RFC 9113 §5.1).
    return ProcessResult{ProcessResult::Action::Continue};
  }
  return pStream->canReceive() ? streamError(streamId, ErrorCode::FlowControlError, ErrorMsg::StreamFlowControlExceeded)
                               : streamError(streamId, ErrorCode::StreamClosed, ErrorMsg::DATAOnClosedStream);
}

void Http2Connection::replenishConnectionRecvWindow() {
  const int32_t initialConnectionWindow = static_cast<int32_t>(_localSettings.connectionWindowSize);
  if (_connectionRecvWindow <= ReplenishThreshold(_localSettings.connectionWindowSize)) {
    sendWindowUpdate(0, static_cast<uint32_t>(initialConnectionWindow - _connectionRecvWindow));
  }
}

AERONET_ALWAYS_INLINE void Http2Connection::admitPeerStream(uint32_t streamId) {
  ++_nbPeerStreamsOpened;
  ++_activeStreamCount;
  recordStreamOpened(false);
  if (streamId - _lastPeerStreamId > 2U) [[unlikely]] {
    recordSkippedStreamIds(streamId);
  }
  _lastPeerStreamId = streamId;
  _priorityFrameCount = 0;

  // The last stream of the budget of the connection (Http2Config::maxStreamsPerConnection): a graceful GOAWAY makes
  // the client open its next streams on another connection, this one closing once its streams are served (see
  // goAwayCompleted()). The stream ids of a client are odd: this one is its (streamId / 2 + 1)th.
  if ((streamId / 2U) + 1U >= _localSettings.maxStreamsPerConnection) [[unlikely]] {
    initiateGoAway(ErrorCode::NoError, ErrorMsg::MaxStreamsPerConnectionReached);
  }

  // For peer-created streams, enforce OUR max concurrent streams limit (not _peerSettings which limits streams WE
  // initiate). Exceeding it is a stream error (RFC 9113 §5.1.2) that a peer may hit before receiving our SETTINGS:
  // REFUSED_STREAM tells it that the request can be retried. The field block of the reset stream is still decoded by
  // the caller, which keeps the HPACK dynamic table in sync.
  if (_activeStreamCount > _localSettings.maxConcurrentStreams) [[unlikely]] {
    sendRstStream(streamId, ErrorCode::RefusedStream);
  }
}

Http2Connection::ProcessResult Http2Connection::handleHeadersFrame(FrameHeader header,
                                                                   std::span<const std::byte> payload) {
  const uint32_t streamId = header.streamId();
  if (streamId == 0) {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::HEADERSFrameOnStreamZero);
  }

  HeadersFrame frame;
  uint32_t streamDependency;
  FrameParseResult parseResult = ParseHeadersFrame(header, payload, frame, streamDependency);
  if (parseResult != FrameParseResult::Ok) {
    if (parseResult == FrameParseResult::InvalidPadding) {
      return connectionError(ErrorCode::ProtocolError, ErrorMsg::InvalidPaddingInHEADERSFrame);
    }
    return connectionError(ErrorCode::FrameSizeError, ErrorMsg::InvalidHEADERSFrame);
  }

  if (isEmptyFrameFlood(frame.headerBlockFragment().empty() &&
                        !header.hasFlag(FrameFlags::HeadersEndHeaders | FrameFlags::HeadersEndStream))) [[unlikely]] {
    return connectionError(ErrorCode::EnhanceYourCalm, ErrorMsg::TooManyEmptyFrames);
  }

  // Get or create stream
  Http2Stream* pStream = _streams.find(streamId);
  if (pStream == nullptr) {
    // Only a client opens streams with HEADERS (a server would push them, which is disabled), with odd and increasing
    // ids, and not after the GOAWAY of this endpoint.
    if (!_isServer || !isPeerStream(streamId) || streamId <= _lastPeerStreamId || _state == ConnectionState::GoAwaySent)
        [[unlikely]] {
      return handleHeadersOnUnknownStream(header, frame);
    }

    // Checked when the peer opens a stream, which a churning peer keeps doing: this covers the resets made by its
    // frames and those made by a handler outside frame processing (see Http2Config::maxResetStreams).
    if (_nbPeerStreamsReset >= _localSettings.maxResetStreams && 2U * _nbPeerStreamsReset > _nbPeerStreamsOpened)
        [[unlikely]] {
      return connectionError(ErrorCode::EnhanceYourCalm, ErrorMsg::TooManyResetStreams);
    }
    pStream = &_streams.open(streamId, _peerSettings.initialWindowSize, newStreamRecvWindow(streamId));
    admitPeerStream(streamId);
    assert(pStream == _streams.find(streamId));
  }

  // Handle priority if present
  if (header.hasFlag(FrameFlags::HeadersPriority)) {
    if (streamDependency != streamId) [[likely]] {
      recordPriority(*pStream, streamDependency, frame.weightMinusOne, frame.exclusive);
    } else if (!pStream->isClosed()) {
      // A stream cannot depend on itself: a stream error (RFC 7540 §5.3.1), on the stream that this frame opened if
      // needed, a RST_STREAM being forbidden on an idle one (RFC 9113 §6.4). As for a refused stream, its field block
      // is decoded below, which keeps the HPACK dynamic table in sync (§4.3).
      sendRstStream(streamId, ErrorCode::ProtocolError);
      assert(pStream == _streams.find(streamId));
    }
  }

  const std::span<const std::byte> headerBlockFragment = frame.headerBlockFragment();
  const bool endStream = header.hasFlag(FrameFlags::HeadersEndStream);
  if (!header.hasFlag(FrameFlags::HeadersEndHeaders)) {
    return startFieldBlock(streamId, headerBlockFragment, endStream);
  }
  return processFieldBlock(*pStream, headerBlockFragment, endStream);
}

Http2Connection::ProcessResult Http2Connection::handleHeadersOnUnknownStream(FrameHeader header,
                                                                             const HeadersFrame& frame) {
  const uint32_t streamId = header.streamId();
  // A new stream of the client after the GOAWAY of this endpoint, whose last stream id is _lastPeerStreamId, is
  // ignored (RFC 9113 §6.8), like the frames on a stream closed then forgotten (§5.1). Their field block is decoded all
  // the same: it updates the HPACK dynamic table of the connection, which the next field blocks refer to (§4.3).
  const bool newStreamAfterGoAway = _isServer && isPeerStream(streamId) && streamId > _lastPeerStreamId;
  if (!newStreamAfterGoAway && !wasPruned(streamId)) {
    // An unexpected stream identifier (RFC 9113 §5.1.1): a stream initiated by the server, or a lower one than the last
    // stream opened by the client (skipped by it), or a stream a client did not open.
    if (!_isServer) {
      return connectionError(ErrorCode::ProtocolError, ErrorMsg::HEADERSOnIdleStream);
    }
    return connectionError(ErrorCode::ProtocolError, isPeerStream(streamId)
                                                         ? ErrorMsg::StreamIdNotIncreasing
                                                         : ErrorMsg::ServerInitiatedStreamIdFromClient);
  }

  const std::span<const std::byte> headerBlockFragment = frame.headerBlockFragment();
  if (!header.hasFlag(FrameFlags::HeadersEndHeaders)) {
    return startFieldBlock(streamId, headerBlockFragment, header.hasFlag(FrameFlags::HeadersEndStream));
  }
  return discardFieldBlock(headerBlockFragment);
}

Http2Connection::ProcessResult Http2Connection::startFieldBlock(uint32_t streamId, std::span<const std::byte> fragment,
                                                                bool endStream) {
  // Security hardening (CVE-2024-27316): reject oversized initial header block fragment
  // to prevent unbounded memory growth via CONTINUATION flood.
  if (fragment.size() > kMaxHeaderBlockAccumulationSize) [[unlikely]] {
    return connectionError(ErrorCode::EnhanceYourCalm, ErrorMsg::HeaderBlockTooLarge);
  }
  assert(streamId != 0);
  _headerBlockStreamId = streamId;
  _headerBlockEndStream = endStream;
  _headerBlockDeadline = {};  // started by the next check (see checkTimeouts())
  _headerBlockBuffer.assign(fragment);
  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::handlePriorityFrame(FrameHeader header,
                                                                    std::span<const std::byte> payload) {
  const uint32_t streamId = header.streamId();
  if (streamId == 0) {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::PRIORITYFrameOnStreamZero);
  }
  if (payload.size() != sizeof(uint32_t) + 1U) {
    return connectionError(ErrorCode::FrameSizeError, ErrorMsg::InvalidPRIORITYFrame);
  }

  if (++_priorityFrameCount > kMaxPriorityFrames) [[unlikely]] {
    return connectionError(ErrorCode::EnhanceYourCalm, ErrorMsg::TooManyPRIORITYFrames);
  }

  PriorityFrame frame = ParsePriorityFrame(payload);
  const bool selfDependent = frame.streamDependency == streamId;

  Http2Stream* pStream = getStream(streamId);
  if (pStream != nullptr) {
    if (!selfDependent) {
      recordPriority(*pStream, frame.streamDependency, frame.weightMinusOne, frame.exclusive);
    } else if (!pStream->isClosed()) {
      return streamError(streamId, ErrorCode::ProtocolError, ErrorMsg::StreamDependsOnItself);
    }
  } else {
    // A stream cannot depend on itself (RFC 7540 §5.3.1). RST_STREAM is forbidden on an idle stream (RFC 9113 §6.4),
    // which a PRIORITY frame does not open (§6.3): this stream error can only be a connection error there (§5.4.1).
    if (selfDependent && isIdleStream(streamId)) [[unlikely]] {
      return connectionError(ErrorCode::ProtocolError, ErrorMsg::StreamDependsOnItself);
    }
  }
  // PRIORITY can be sent for idle streams (pre-allocation)

  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::handleRstStreamFrame(FrameHeader header,
                                                                     std::span<const std::byte> payload) {
  const uint32_t streamId = header.streamId();
  if (streamId == 0) {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::RST_STREAMFrameOnStreamZero);
  }

  RstStreamFrame frame;
  FrameParseResult parseResult = ParseRstStreamFrame(payload, frame);
  if (parseResult != FrameParseResult::Ok) [[unlikely]] {
    return connectionError(ErrorCode::FrameSizeError, ErrorMsg::InvalidRST_STREAMFrame);
  }

  Http2Stream* pStream = _streams.find(streamId);
  if (pStream == nullptr) {
    // RFC 9113 §6.4: a RST_STREAM on an idle stream is a connection error. On a closed stream, it is ignored.
    if (isIdleStream(streamId)) [[unlikely]] {
      return connectionError(ErrorCode::ProtocolError, ErrorMsg::RST_STREAMOnIdleStream);
    }
    return ProcessResult{ProcessResult::Action::Continue};
  }
  if (pStream->isClosed()) {
    // Reset by this endpoint, or closed by the END_STREAM of both: the RST_STREAM the peer sent meanwhile is ignored
    // (RFC 9113 §5.1). The closing of a stream closed through the send path is notified, without a reset.
    closeStream(*pStream);
    return ProcessResult{ProcessResult::Action::Continue};
  }
  if (isPeerStream(streamId)) {
    ++_nbPeerStreamsReset;
  }
  pStream->onRecvRstStream();
  pStream->setErrorCode(frame.errorCode);
  closeStream(*pStream, frame.errorCode);
  if (_pSink != nullptr) {
    _pSink->onStreamReset(streamId, frame.errorCode, /*byPeer=*/true);
  }

  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::handleSettingsFrame(FrameHeader header,
                                                                    std::span<const std::byte> payload) {
  if (header.streamId() != 0) {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::SETTINGSFrameOnNonZeroStream);
  }

  if (header.hasFlag(FrameFlags::SettingsAck)) {
    return handleSettingsAck(payload);
  }

  if (payload.size() % 6 != 0) {
    return connectionError(ErrorCode::FrameSizeError, ErrorMsg::InvalidSETTINGSFrame);
  }

  const uint32_t previousWindowSize = _peerSettings.initialWindowSize;
  const ProcessResult result = applyPeerSettingsEntries(payload);
  if (result.action == ProcessResult::Action::Error) {
    return result;
  }

  sendSettingsAck();

  if (_state == ConnectionState::AwaitingSettings) {
    _state = ConnectionState::Open;
  }

  // An increase is credit granted to every stream, like a WINDOW_UPDATE of the connection: the sink resumes the sends
  // waiting for it. Notified once the streams are updated, as its callback may finalize some.
  if (_peerSettings.initialWindowSize > previousWindowSize && _pSink != nullptr) {
    _pSink->onWindowUpdate(0, _peerSettings.initialWindowSize - previousWindowSize);
  }

  return ProcessResult{ProcessResult::Action::OutputReady};
}

Http2Connection::ProcessResult Http2Connection::handleSettingsAck(std::span<const std::byte> payload) {
  if (!payload.empty()) {
    return connectionError(ErrorCode::FrameSizeError, ErrorMsg::InvalidSETTINGSFrame);
  }
  assert(_state != ConnectionState::AwaitingSettings);  // rejected as a first frame by processInput()
  _hpackDecoder.setMaxDynamicTableSize(_localSettings.headerTableSize);

  if (!std::exchange(_settingsAcked, true) && _localSettings.initialWindowSize < kDefaultInitialWindowSize) {
    const uint32_t reduction = kDefaultInitialWindowSize - _localSettings.initialWindowSize;
    _streams.forEach([this, reduction](Http2Stream& stream) {
      if (!isPeerStream(stream.id())) {
        return;  // Started from the configured window (see newStreamRecvWindow())
      }
      // As the peer did on receiving the SETTINGS (RFC 9113 §6.9.2). The window of a stream it already sent more than
      // the new size on is negative: without credit from us, it could not send anything anymore.
      stream.reduceRecvWindow(reduction);
      if (!stream.recvWindowHeld()) {
        replenishStreamRecvWindow(stream);
      }
    });
  }

  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::applyPeerSettingsEntries(std::span<const std::byte> payload) {
  // payload.size() is already bounded by SETTINGS_MAX_FRAME_SIZE, checked upstream during generic frame header parsing
  // (common protection for all types).
  const std::size_t numEntries = payload.size() / 6;

  uint32_t newInitialWindowSize = _peerSettings.initialWindowSize;  // "last wins", applied only once

  for (std::size_t idx = 0; idx < numEntries; ++idx) {
    const std::byte* entry = payload.data() + (idx * 6);
    const SettingsParameter id = static_cast<SettingsParameter>(ReadBE<uint16_t>(entry));
    const uint32_t value = ReadBE<uint32_t>(entry + 2);

    switch (id) {
      case SettingsParameter::HeaderTableSize:
        _peerSettings.headerTableSize = value;
        // Capped by our own limit: a peer advertising 4 GiB would make the encoder keep every indexed field it sends.
        _hpackEncoder.setMaxDynamicTableSize(std::min(value, _localSettings.headerTableSize));
        break;
      case SettingsParameter::EnablePush:
        // RFC 9113 §6.5.2: the value MUST be 0 or 1, and a server MUST NOT send 1. As aeronet never pushes,
        // the value sent by a client is not needed.
        if (value > 1U || (value == 1U && !_isServer)) {
          return connectionError(ErrorCode::ProtocolError, ErrorMsg::InvalidENABLE_PUSHValue);
        }
        break;
      case SettingsParameter::MaxConcurrentStreams:
        _peerSettings.maxConcurrentStreams = value;
        break;
      case SettingsParameter::InitialWindowSize:
        if (value > kMaxWindowSize) {
          return connectionError(ErrorCode::FlowControlError, ErrorMsg::InitialWindowSizeTooLarge);
        }
        newInitialWindowSize = value;  // not applied immediately
        break;
      case SettingsParameter::MaxFrameSize:
        if (value < kMinMaxFrameSize || value > kMaxMaxFrameSize) {
          return connectionError(ErrorCode::ProtocolError, ErrorMsg::InvalidMAX_FRAMESize);
        }
        _peerSettings.maxFrameSize = value;
        break;
      case SettingsParameter::MaxHeaderListSize:
        _peerSettings.maxHeaderListSize = value;
        break;
      default:
        log::debug("Ignoring unknown HTTP/2 SETTINGS parameter id={} (0x{:04x}), value={}", static_cast<uint16_t>(id),
                   static_cast<uint16_t>(id), value);
        break;
    }
  }

  // A single pass over the streams, regardless of the number of occurrences in the frame.
  if (newInitialWindowSize == _peerSettings.initialWindowSize) {
    return ProcessResult{ProcessResult::Action::Continue};
  }
  return applyPeerInitialWindowSize(newInitialWindowSize);
}

Http2Connection::ProcessResult Http2Connection::applyPeerInitialWindowSize(uint32_t initialWindowSize) {
  ErrorCode err = ErrorCode::NoError;
  _streams.forEach([initialWindowSize, &err](Http2Stream& stream) {
    // A closed stream, retained for its late frames, has no window anymore (RFC 9113 §6.9.2): whatever credit the peer
    // granted on it cannot overflow.
    if (err == ErrorCode::NoError && !stream.isClosed()) {
      err = stream.updateInitialWindowSize(initialWindowSize);
    }
  });
  if (err != ErrorCode::NoError) {
    return connectionError(err, ErrorMsg::WindowSizeUpdateOverflow);
  }
  _peerSettings.initialWindowSize = initialWindowSize;
  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::handlePingFrame(FrameHeader header,
                                                                std::span<const std::byte> payload) {
  if (header.streamId() != 0) [[unlikely]] {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::PINGFrameOnNonZeroStream);
  }

  PingFrame frame;
  FrameParseResult parseResult = ParsePingFrame(header, payload, frame);
  if (parseResult != FrameParseResult::Ok) [[unlikely]] {
    return connectionError(ErrorCode::FrameSizeError, ErrorMsg::InvalidPINGFrame);
  }

  if (!frame.isAck) {
    // Send PING response, with a higher priority than the other frames (RFC 9113 §6.7): a peer reading the output
    // slowly could otherwise consider the connection dead, or measure the time it takes to read it.
    frame.isAck = true;
    prioritizeLastFrame(WritePingFrame(_outputBuffer, frame));
    recordFrame(true, FrameType::Ping, sizeof(frame.opaqueData));
    return ProcessResult{ProcessResult::Action::OutputReady};
  }

  // The peer is alive (see checkTimeouts()).
  _pingAckDeadline = {};
  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::handleGoAwayFrame(std::span<const std::byte> payload) {
  GoAwayFrame frame;
  FrameParseResult parseResult = ParseGoAwayFrame(payload, frame);
  if (parseResult != FrameParseResult::Ok) [[unlikely]] {
    return connectionError(ErrorCode::FrameSizeError, ErrorMsg::InvalidGOAWAYFrame);
  }

  // The GOAWAY of this endpoint, if it sent one first, still applies to the new streams of the peer (see
  // handleHeadersFrame()).
  if (_state != ConnectionState::GoAwaySent) {
    _state = ConnectionState::GoAwayReceived;
  }

  if (_pSink != nullptr) {
    std::string_view debugData(reinterpret_cast<const char*>(frame.debugData.data()), frame.debugData.size());
    _pSink->onGoAway(frame.lastStreamId, frame.errorCode, debugData);
  }

  return ProcessResult{ProcessResult::Action::GoAway, frame.errorCode, ErrorMsg::NoError};
}

Http2Connection::ProcessResult Http2Connection::handleWindowUpdateFrame(FrameHeader header,
                                                                        std::span<const std::byte> payload) {
  WindowUpdateFrame frame;
  FrameParseResult parseResult = ParseWindowUpdateFrame(payload, frame);
  if (parseResult != FrameParseResult::Ok) {
    return connectionError(ErrorCode::FrameSizeError, ErrorMsg::InvalidWINDOW_UPDATEFrame);
  }

  const uint32_t streamId = header.streamId();
  if (streamId == 0) {
    if (frame.windowSizeIncrement == 0) {
      return connectionError(ErrorCode::ProtocolError, ErrorMsg::ZeroWINDOW_UPDATEIncrementOnConnection);
    }
    const int64_t newWindow = static_cast<int64_t>(_connectionSendWindow) + frame.windowSizeIncrement;
    if (std::cmp_greater(newWindow, kMaxWindowSize)) {
      return connectionError(ErrorCode::FlowControlError, ErrorMsg::ConnectionWindowOverflow);
    }
    _connectionSendWindow = static_cast<int32_t>(newWindow);
  } else {
    Http2Stream* pStream = getStream(streamId);
    if (pStream == nullptr || pStream->isClosed()) [[unlikely]] {
      // RFC 9113 §5.1, whatever its increment: a connection error on an idle stream, ignored on a closed one, on which
      // no frame can be sent to report an invalid increment.
      if (pStream == nullptr && isIdleStream(streamId)) {
        return connectionError(ErrorCode::ProtocolError, ErrorMsg::WINDOW_UPDATEOnIdleStream);
      }
      return ProcessResult{ProcessResult::Action::Continue};
    }
    if (frame.windowSizeIncrement == 0) {
      return streamError(streamId, ErrorCode::ProtocolError, ErrorMsg::ZeroWINDOW_UPDATEIncrement);
    }
    const ErrorCode err = pStream->increaseSendWindow(frame.windowSizeIncrement);
    if (err != ErrorCode::NoError) {
      return streamError(streamId, err, ErrorMsg::StreamWindowOverflow);
    }
  }

  if (_pSink != nullptr) {
    _pSink->onWindowUpdate(streamId, frame.windowSizeIncrement);
  }

  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::handleContinuationFrame(FrameHeader header,
                                                                        std::span<const std::byte> payload) {
  if (_headerBlockStreamId == 0) [[unlikely]] {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::UnexpectedCONTINUATIONFrame);
  }

  if (header.streamId() != _headerBlockStreamId) [[unlikely]] {
    return connectionError(ErrorCode::ProtocolError, ErrorMsg::CONTINUATIONOnWrongStream);
  }

  ContinuationFrame frame;
  ParseContinuationFrame(header, payload, frame);

  if (isEmptyFrameFlood(frame.headerBlockFragment.empty() && !frame.endHeaders)) [[unlikely]] {
    return connectionError(ErrorCode::EnhanceYourCalm, ErrorMsg::TooManyEmptyFrames);
  }

  // Security hardening (CVE-2024-27316): enforce a bound on the total accumulated
  // header block size to prevent CONTINUATION flood attacks that grow memory unboundedly.
  if (_headerBlockBuffer.size() + frame.headerBlockFragment.size() > kMaxHeaderBlockAccumulationSize) [[unlikely]] {
    return connectionError(ErrorCode::EnhanceYourCalm, ErrorMsg::HeaderBlockTooLarge);
  }

  // Append to header block buffer
  _headerBlockBuffer.append(frame.headerBlockFragment);

  if (!frame.endHeaders) {
    return ProcessResult{ProcessResult::Action::Continue};
  }

  // Complete header block
  const uint32_t streamId = std::exchange(_headerBlockStreamId, 0U);

  // An unknown stream when its HEADERS frame was ignored (see handleHeadersOnUnknownStream()), or when it was reset and
  // pruned meanwhile: its field block is only decoded.
  Http2Stream* pStream = _streams.find(streamId);
  const std::span<const std::byte> headerBlock(_headerBlockBuffer);
  const ProcessResult res = pStream == nullptr ? discardFieldBlock(headerBlock)
                                               : processFieldBlock(*pStream, headerBlock, _headerBlockEndStream);
  _headerBlockBuffer.clear();
  return res;
}

// ============================
// HPACK
// ============================

std::size_t Http2Connection::beginHeaderBlock(std::size_t plainHeadersSize, std::size_t pseudoHeadersReserve) {
  _outputBuffer.ensureAvailableCapacityExponential(FrameHeader::kSize + pseudoHeadersReserve +
                                                   ((plainHeadersSize * 2) / 3));
  // The frame header needs the size of the block: it is written last, before it (see finishHeaderBlock()).
  _outputBuffer.addSize(FrameHeader::kSize);
  return _outputBuffer.size();
}

void Http2Connection::finishHeaderBlock(uint32_t streamId, bool endStream, std::size_t blockPos,
                                        uint64_t headerListSize) {
  const uint32_t headerBlockSize = static_cast<uint32_t>(_outputBuffer.size() - blockPos);
  const auto outputSizeBeforeHeaders = blockPos - FrameHeader::kSize;
  recordHpack(true, headerBlockSize, headerListSize);

  // Check if we need to split into CONTINUATION frames
  if (headerBlockSize <= _peerSettings.maxFrameSize) {
    static constexpr bool kEndHeaders = true;  // All headers fit in one HEADERS frame, so END_HEADERS is always true
    const auto flags = ComputeHeaderFrameFlags(endStream, kEndHeaders);
    // Write the HEADERS frame header directly into the reserved gap.
    // We must NOT use setSize() to shrink + WriteFrame() + addSize() here, because with
    // AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS, setSize() poisons the bytes being "freed" (the HPACK-encoded data) with
    // 0xFF before we can re-claim them.
    WriteFrameHeader(_outputBuffer.data() + outputSizeBeforeHeaders,
                     {headerBlockSize, FrameType::Headers, flags, streamId});
    recordFrame(true, FrameType::Headers, headerBlockSize);
    return;
  }
  const uint64_t continuationBytes = headerBlockSize - _peerSettings.maxFrameSize;
  if (outputSizeBeforeHeaders == 0) {
    // Transfer the allocation intact and interleave frame headers with views over the
    // original HPACK bytes.
    const std::span<const std::byte> headerBlock(_outputBuffer.data() + blockPos, headerBlockSize);
    HttpMessageData owner = OwnerOf(std::move(_outputBuffer));
    _outputBuffer = {};
    _outputWritePos = 0;
    assert(_outputFramePos == 0);
    queueOutputBlock(std::move(owner), headerBlock, streamId, endStream, OutputBlock::Kind::Headers);
  } else {
    // Keep the earlier frames of the output buffer ahead of this oversized header block, which is copied out of it (the
    // buffer may move as it grows). Oversized fields are rare.
    RawBytes owner(std::span<const std::byte>(_outputBuffer.data() + blockPos, headerBlockSize));
    _outputBuffer.setSize(outputSizeBeforeHeaders);
    const std::span<const std::byte> headerBlock(owner.data(), owner.size());
    queueOutputBlock(OwnerOf(std::move(owner)), headerBlock, streamId, endStream, OutputBlock::Kind::Headers);
  }
  recordFrame(true, FrameType::Headers, _peerSettings.maxFrameSize);
  recordFrame(true, FrameType::Continuation, continuationBytes,
              (continuationBytes + _peerSettings.maxFrameSize - 1U) / _peerSettings.maxFrameSize);
}

Http2Connection::ProcessResult Http2Connection::discardFieldBlock(std::span<const std::byte> headerBlock) {
  const auto decodeResult = _hpackDecoder.decode(headerBlock);
  if (decodeResult.isCompressionError()) {
    return connectionError(ErrorCode::CompressionError, ErrorMsg::HPACKDecodingFailed);
  }
  recordHpack(false, headerBlock.size(), decodeResult.headerListSize);
  return ProcessResult{ProcessResult::Action::Continue};
}

Http2Connection::ProcessResult Http2Connection::processFieldBlock(Http2Stream& stream,
                                                                  std::span<const std::byte> headerBlock,
                                                                  bool endStream) {
  if (stream.isClosed()) {
    return discardFieldBlock(headerBlock);
  }

  const uint32_t streamId = stream.id();
  const ErrorCode err = stream.onRecvHeaders(endStream);
  if (err != ErrorCode::NoError) [[unlikely]] {
    // A field block the stream cannot accept is decoded all the same: the peer encoded it with the HPACK dynamic table
    // of the connection, which its next field blocks refer to (RFC 9113 §4.3).
    ProcessResult res = discardFieldBlock(headerBlock);
    if (res.action == ProcessResult::Action::Continue) {
      res = streamError(streamId, err, ErrorMsg::InvalidStreamStateForHEADERS);
    }
    return res;
  }

  const ErrorCode decodeErr = decodeAndEmitHeaders(streamId, headerBlock, endStream);
  if (decodeErr != ErrorCode::NoError) [[unlikely]] {
    if (decodeErr == ErrorCode::CompressionError) {
      return connectionError(decodeErr, ErrorMsg::HPACKDecodingFailed);
    }
    if (stream.isClosed()) {
      // The END_STREAM of this rejected field block closed the stream (a response to a complete request, or trailers
      // after a complete response): no RST_STREAM can be sent on it anymore (RFC 9113 §5.1), but the sink learns that
      // the message failed, as if it was reset. The reset below then sends nothing.
      closeStream(stream, decodeErr);
      if (_pSink != nullptr) {
        _pSink->onStreamReset(streamId, decodeErr, /*byPeer=*/false);
      }
    }
    if (decodeErr == ErrorCode::EnhanceYourCalm) {
      return streamError(streamId, decodeErr, ErrorMsg::HeaderListTooLarge);
    }
    assert(decodeErr == ErrorCode::ProtocolError);
    resetMalformedStream(streamId);
    return ProcessResult{ProcessResult::Action::OutputReady, decodeErr, ErrorMsg::MalformedFieldSection};
  }

  // The sink may have closed streams (this one with its response, for instance): they are pruned after the frame.
  assert(&stream == _streams.find(streamId));
  if (endStream && stream.isClosed()) {
    closeStream(stream);
  }

  return ProcessResult{ProcessResult::Action::Continue};
}

ErrorCode Http2Connection::decodeAndEmitHeaders(uint32_t streamId, std::span<const std::byte> headerBlock,
                                                bool endStream) {
  // The decoder writes the fields in a storage independent of the dynamic table (whose entries may be evicted), that
  // the sink may take over.
  const auto decodeResult = _hpackDecoder.decode(headerBlock);

  if (!decodeResult.isSuccess()) {
    if (decodeResult.isCompressionError()) {
      return ErrorCode::CompressionError;
    }
    // A header list above the local limit (decoded only to keep the dynamic table in sync).
    return decodeResult.error == HpackDecoder::DecodeResult::Error::HeaderListTooLarge ? ErrorCode::EnhanceYourCalm
                                                                                       : ErrorCode::ProtocolError;
  }

  recordHpack(false, headerBlock.size(), decodeResult.headerListSize);

  if (_pSink != nullptr) {
    _pSink->onHeadersDecoded(streamId, decodeResult.decodedHeaders, endStream);
  }

  return ErrorCode::NoError;
}

// ============================
// Output helpers
// ============================

void Http2Connection::sendSettings() {
  const SettingsEntry entries[]{
      SettingsEntry{SettingsParameter::HeaderTableSize, _localSettings.headerTableSize},
      // Always 0: a server MUST NOT send 1 (RFC 9113 §6.5.2), and aeronet clients do not accept pushes.
      SettingsEntry{SettingsParameter::EnablePush, 0},
      SettingsEntry{SettingsParameter::MaxConcurrentStreams, _localSettings.maxConcurrentStreams},
      SettingsEntry{SettingsParameter::InitialWindowSize, _localSettings.initialWindowSize},
      SettingsEntry{SettingsParameter::MaxFrameSize, _localSettings.maxFrameSize},
      SettingsEntry{SettingsParameter::MaxHeaderListSize, _localSettings.maxHeaderListSize},
  };

  WriteSettingsFrame(_outputBuffer, entries);
  recordFrame(true, FrameType::Settings, std::size(entries) * 6U);
  _settingsSent = true;

  // Also send connection-level WINDOW_UPDATE if needed
  if (_localSettings.connectionWindowSize > kDefaultInitialWindowSize) {
    uint32_t increment = _localSettings.connectionWindowSize - kDefaultInitialWindowSize;
    WriteWindowUpdateFrame(_outputBuffer, 0, increment);
    recordFrame(true, FrameType::WindowUpdate, sizeof(increment));
  }
}

void Http2Connection::sendSettingsAck() {
  WriteSettingsAckFrame(_outputBuffer);
  recordFrame(true, FrameType::Settings, 0);
}

// ============================
// Error handling
// ============================

Http2Connection::ProcessResult Http2Connection::connectionError(ErrorCode code, ErrorMsg msg) {
  // Also after a graceful GOAWAY, whose NO_ERROR does not tell why the connection closes (RFC 9113 §5.4.1): an endpoint
  // may send several of them (§6.8), and _lastPeerStreamId no longer increases after the first one.
  if (_state != ConnectionState::Closed) {
    writeGoAway(code, msg);
  }
  _state = ConnectionState::Closed;

  return ProcessResult{ProcessResult::Action::Error, code, msg};
}

Http2Connection::ProcessResult Http2Connection::streamError(uint32_t streamId, ErrorCode code, ErrorMsg msg) {
  sendRstStream(streamId, code);

  return ProcessResult{ProcessResult::Action::OutputReady, code, msg};
}

}  // namespace aeronet::http2
