#include "aeronet/http2-stream-table.hpp"

#include <cassert>
#include <cstdint>

#include "aeronet/asan-poison.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::http2 {

Http2Stream& Http2StreamTable::open(uint32_t streamId, uint32_t initialSendWindowSize, uint32_t initialRecvWindowSize) {
  // The first slots hold the streams of a client sending its requests one after the other, beside the closed ones that
  // the connection retains.
  static constexpr uint32_t kMinSlots = 8;

  assert(find(streamId) == nullptr);

  const auto nbSlots = static_cast<uint32_t>(_slots.size());
  if (nbSlots == 0) {
    resizeSlots(kMinSlots);
  } else if (slot(streamId).id() != Http2Stream::kNoStreamId && _nbStreamsInSlots >= nbSlots / 2U) {
    // Not for a table holding fewer streams: more slots would not avoid the collisions of a peer skipping ids, and only
    // delay the ones with a stream that lives for long.
    resizeSlots(nbSlots * 2U);
#if AERONET_ASAN_ENABLED
  } else {
    // Move the streams each time, so that the use of a stream kept across an open() is reported.
    resizeSlots(nbSlots);
#endif
  }

  Http2Stream& stream = slot(streamId);
  if (stream.id() != Http2Stream::kNoStreamId) {
    return _others.try_emplace(streamId, streamId, initialSendWindowSize, initialRecvWindowSize).first->second;
  }
  stream = Http2Stream(streamId, initialSendWindowSize, initialRecvWindowSize);
  ++_nbStreamsInSlots;
  return stream;
}

void Http2StreamTable::erase(Http2Stream& stream) noexcept {
  const uint32_t streamId = stream.id();
  assert(find(streamId) == &stream);
  if (&stream == &slot(streamId)) {
    stream = Http2Stream(Http2Stream::kNoStreamId);
    --_nbStreamsInSlots;
  } else {
    _others.erase(streamId);
  }
}

Http2Stream* Http2StreamTable::findOther(uint32_t streamId) noexcept {
  const auto it = _others.find(streamId);
  return it == _others.end() ? nullptr : &it->second;
}

void Http2StreamTable::resizeSlots(uint32_t nbSlots) {
  vector<Http2Stream> slots(nbSlots, Http2Stream(Http2Stream::kNoStreamId));
  _slots.swap(slots);
  // Two streams in distinct slots still are among a multiple of their number.
  for (const Http2Stream& stream : slots) {
    if (stream.id() != Http2Stream::kNoStreamId) {
      slot(stream.id()) = stream;
    }
  }
}

}  // namespace aeronet::http2
