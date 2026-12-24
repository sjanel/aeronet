#include "aeronet/http2-stream.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "aeronet/http2-frame-types.hpp"

namespace aeronet::http2 {

namespace {

// Apply a HEADERS or DATA frame to an open stream: with END_STREAM, the side sending it is closed, 'kSideClosed' being
// the state of a stream closed on this side only and 'kOtherSideClosed' on the other side only.
template <StreamState kSideClosed, StreamState kOtherSideClosed>
ErrorCode ApplyFrame(StreamState& state, bool endStream) noexcept {
  switch (state) {
    case StreamState::Open:
      if (endStream) {
        state = kSideClosed;
      }
      return ErrorCode::NoError;

    case kOtherSideClosed:
      if (endStream) {
        state = StreamState::Closed;
      }
      return ErrorCode::NoError;

    default:
      return ErrorCode::StreamClosed;
  }
}

constexpr auto ApplySentFrame = ApplyFrame<StreamState::HalfClosedLocal, StreamState::HalfClosedRemote>;
constexpr auto ApplyReceivedFrame = ApplyFrame<StreamState::HalfClosedRemote, StreamState::HalfClosedLocal>;

bool ConsumeWindow(int32_t& window, std::size_t bytes) noexcept {
  // An empty DATA frame may end the stream even without available window (RFC 9113 §6.9.1), which can be negative.
  if (std::cmp_less(window, bytes) && bytes != 0) {
    return false;
  }
  window -= static_cast<int32_t>(bytes);
  return true;
}

// A window must never exceed 2^31-1 (RFC 9113 §6.9.1).
ErrorCode MoveWindow(int32_t& window, int64_t delta) noexcept {
  const int64_t newWindow = window + delta;
  assert(newWindow >= -static_cast<int64_t>(kMaxWindowSize));
  if (std::cmp_less(kMaxWindowSize, newWindow)) {
    return ErrorCode::FlowControlError;
  }
  window = static_cast<int32_t>(newWindow);
  return ErrorCode::NoError;
}

}  // namespace

Http2Stream::Http2Stream(uint32_t streamId, uint32_t initialWindowSize) noexcept
    : Http2Stream(streamId, initialWindowSize, initialWindowSize) {}

Http2Stream::Http2Stream(uint32_t streamId, uint32_t initialSendWindowSize, uint32_t initialRecvWindowSize) noexcept
    : _streamId(streamId),
      _sendWindow(static_cast<int32_t>(initialSendWindowSize)),
      _recvWindow(static_cast<int32_t>(initialRecvWindowSize)),
      _initialSendWindow(initialSendWindowSize) {}

// ============================
// State transitions
// ============================

ErrorCode Http2Stream::onSendHeaders(bool endStream) noexcept {
  if (_state == StreamState::Idle) {
    _state = StreamState::Open;
  }
  return ApplySentFrame(_state, endStream);
}

ErrorCode Http2Stream::onRecvHeaders(bool endStream) noexcept {
  if (_state == StreamState::Idle) {
    _state = StreamState::Open;
  }
  return ApplyReceivedFrame(_state, endStream);
}

ErrorCode Http2Stream::onSendData(bool endStream) noexcept { return ApplySentFrame(_state, endStream); }

ErrorCode Http2Stream::onRecvData(bool endStream) noexcept { return ApplyReceivedFrame(_state, endStream); }

// ============================
// Flow control
// ============================

bool Http2Stream::consumeSendWindow(std::size_t bytes) noexcept { return ConsumeWindow(_sendWindow, bytes); }

bool Http2Stream::consumeRecvWindow(uint32_t bytes) noexcept { return ConsumeWindow(_recvWindow, bytes); }

ErrorCode Http2Stream::increaseSendWindow(uint32_t increment) noexcept {
  assert(increment != 0);
  return MoveWindow(_sendWindow, increment);
}

ErrorCode Http2Stream::increaseRecvWindow(uint32_t increment) noexcept {
  assert(increment != 0);
  return MoveWindow(_recvWindow, increment);
}

ErrorCode Http2Stream::updateInitialWindowSize(uint32_t newInitialWindowSize) noexcept {
  // RFC 9113 §6.9.2: When the value of SETTINGS_INITIAL_WINDOW_SIZE changes,
  // a receiver MUST adjust the size of all stream flow-control windows that
  // it maintains by the difference between the new value and the old value.

  // Compute delta in 64-bit to avoid overflow
  const int64_t delta = static_cast<int64_t>(newInitialWindowSize) - static_cast<int64_t>(_initialSendWindow);

  // A decrease can make the window negative (RFC 9113 §6.9.2): DATA then waits for enough WINDOW_UPDATE credit. Only
  // exceeding 2^31-1 is an error. DATA is only sent within the window, so the window minus the initial window size
  // (kept by this adjustment) is at least -kMaxWindowSize: the new window fits in an int32_t.
  const ErrorCode err = MoveWindow(_sendWindow, delta);
  if (err != ErrorCode::NoError) {
    return err;
  }

  _initialSendWindow = newInitialWindowSize;
  return ErrorCode::NoError;
}

}  // namespace aeronet::http2
