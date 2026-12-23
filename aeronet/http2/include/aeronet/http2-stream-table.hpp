#pragma once

#include <cstdint>

#include "aeronet/hash-map.hpp"
#include "aeronet/http2-stream.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::http2 {

/// The streams of a connection, by id.
///
/// The ids of the streams that an endpoint opens increase (RFC 9113 §5.1.1): the streams in use are, most of the time,
/// among the last ones it opened. A stream is kept in an array, in the slot of its id modulo the number of slots, where
/// it is found without hashing nor probing. A stream whose slot is taken when it is opened, by one that lives much
/// longer than the others or because the peer skips ids, is kept in a hash map (whose hash is salted: the peer cannot
/// choose ids that collide there).
class Http2StreamTable {
 public:
  /// Get a stream, or nullptr if the table does not hold it.
  /// It stays at the same address until the next open(), whatever the other streams erased.
  [[nodiscard]] Http2Stream* find(uint32_t streamId) noexcept {
    if (!_slots.empty()) [[likely]] {
      Http2Stream& stream = slot(streamId);
      if (stream.id() == streamId) [[likely]] {
        // The id of no stream is the one of the free slots.
        return streamId == Http2Stream::kNoStreamId ? nullptr : &stream;
      }
    }
    return _others.empty() ? nullptr : findOther(streamId);
  }

  /// Add a new stream, that the table does not hold yet.
  Http2Stream& open(uint32_t streamId, uint32_t initialSendWindowSize, uint32_t initialRecvWindowSize);

  /// Erase a stream of the table.
  void erase(Http2Stream& stream) noexcept;

  /// Call fn(Http2Stream&) for each stream, in no particular order.
  template <class Fn>
  void forEach(Fn fn) {
    for (Http2Stream& stream : _slots) {
      if (stream.id() != Http2Stream::kNoStreamId) {
        fn(stream);
      }
    }
    for (auto& [streamId, stream] : _others) {
      fn(stream);
    }
  }

  /// The number of streams.
  [[nodiscard]] uint32_t size() const noexcept { return _nbStreamsInSlots + static_cast<uint32_t>(_others.size()); }

 private:
  [[nodiscard]] Http2Stream& slot(uint32_t streamId) noexcept {
    // The streams of an endpoint are all odd, or all even.
    return _slots[(streamId >> 1U) & (_slots.size() - 1U)];
  }

  [[nodiscard]] Http2Stream* findOther(uint32_t streamId) noexcept;

  // Move the streams of the slots to 'nbSlots' ones, a multiple of their current number.
  void resizeSlots(uint32_t nbSlots);

  // A power of two number of slots, or none before the first stream. Free if its id is Http2Stream::kNoStreamId.
  vector<Http2Stream> _slots;
  // The streams whose slot was taken when they were opened.
  FlatHashMap<uint32_t, Http2Stream> _others;
  uint32_t _nbStreamsInSlots{0};
};

}  // namespace aeronet::http2
