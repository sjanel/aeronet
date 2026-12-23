#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "aeronet/fixedcapacityvector.hpp"
#include "aeronet/raw-bytes.hpp"

namespace aeronet::http2 {

/// Spare buffers for the large chunks of a body (the reads of a file), shared by the connections of an event loop.
///
/// malloc gives allocations of this size back to the kernel once they are released, all together when the output
/// holding them is written: with new buffers for the next chunks, their page faults take longer than reading a cached
/// file.
class ChunkBufferPool {
 public:
  /// The capacity of each buffer.
  static constexpr std::size_t kBufferCapacity = 256UL << 10U;  // 256 KiB

  /// The most buffers kept: what a connection reads ahead of its socket with the default maxOutboundBufferBytes.
  static constexpr uint32_t kMaxSpareBuffers = 8;

  /// Get an empty buffer of kBufferCapacity bytes, a spare one if any.
  [[nodiscard]] RawBytes acquire() {
    if (_spareBuffers.empty()) {
      return RawBytes(kBufferCapacity);
    }
    RawBytes buffer = std::move(_spareBuffers.back());
    _spareBuffers.pop_back();
    _nbUnused = std::min(_nbUnused, nbSpareBuffers());
    return buffer;
  }

  /// Keep a buffer whose data is no longer used, whether it comes from acquire() or only has the same capacity.
  /// Any other one, or a buffer in excess, is released.
  void recycle(RawBytes buffer) noexcept {
    if (buffer.capacity() == kBufferCapacity && nbSpareBuffers() != kMaxSpareBuffers) {
      buffer.clear();
      _spareBuffers.unchecked_push_back(std::move(buffer));
    }
  }

  /// Release the buffers that were not used since the last call.
  void releaseUnused() noexcept {
    // The last ones are used first.
    _spareBuffers.erase(_spareBuffers.begin(), _spareBuffers.begin() + _nbUnused);
    _nbUnused = nbSpareBuffers();
  }

  /// The number of buffers kept.
  [[nodiscard]] uint32_t nbSpareBuffers() const noexcept { return static_cast<uint32_t>(_spareBuffers.size()); }

 private:
  FixedCapacityVector<RawBytes, kMaxSpareBuffers> _spareBuffers;
  // The lowest number of buffers kept since the last releaseUnused().
  uint32_t _nbUnused{0};
};

}  // namespace aeronet::http2
