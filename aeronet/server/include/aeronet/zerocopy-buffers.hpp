#pragma once

#include <algorithm>
#include <amc/type_traits.hpp>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

#include "aeronet/http-message-data.hpp"
#include "aeronet/internal/reserve-exponential.hpp"
#include "aeronet/vector.hpp"
#include "aeronet/zerocopy.hpp"

namespace aeronet {

// Output buffers of a connection written with MSG_ZEROCOPY. The kernel reads them after the writes returned, until the
// completion of their sends: each one is retained until then, in the order of the sends.
// Only a vector, to keep ConnectionState small: the retained size is summed when needed (by the writes eligible to
// MSG_ZEROCOPY, while buffers are retained), over few entries (see canRetain()).
class ZerocopyBuffers {
 public:
  // Makes room for 'nbBuffers' more buffers: retaining them, once the kernel reads them, then never fails.
  void ensureRoomFor(std::size_t nbBuffers) { internal::ReserveExponential(_buffers, _buffers.size() + nbBuffers); }

  // Retains 'data' until the completion of the zerocopy sends numbered before 'seqEnd' (those issued so far).
  void retain(HttpMessageData data, std::uint32_t seqEnd) {
    // Saturated: no retention limit reaches 4 GiB.
    const auto size = static_cast<std::uint32_t>(
        std::min<std::size_t>(data.retainedSize(), std::numeric_limits<std::uint32_t>::max()));
    _buffers.emplace_back(std::move(data), seqEnd, size);
  }

  // Releases the buffers whose sends completed, given to 'recycle' first.
  template <class Recycle>
  void releaseCompleted(const ZeroCopyState& sends, const Recycle& recycle) noexcept {
    auto it = _buffers.begin();
    while (it != _buffers.end() && sends.completedBefore(it->seqEnd)) {
      recycle(std::move(it->data));
      ++it;
    }
    _buffers.erase(_buffers.begin(), it);
  }

  void clear() noexcept { _buffers.clear(); }

  void shrink_to_fit() { _buffers.shrink_to_fit(); }

  // Total size of the retained buffers.
  [[nodiscard]] std::size_t bytes() const noexcept {
    std::size_t total = 0;
    for (const Entry& entry : _buffers) {
      total += entry.size;
    }
    return total;
  }

  // Tells whether 'nbBuffers' more buffers, of 'size' bytes in total, can be retained within 'maxBytes'. Anything can
  // while less than 'minBytes' (the size of the smallest zerocopy write) is retained: a single larger write, sent in
  // several times behind small messages or with copied frame headers. Otherwise each buffer counts for at least
  // 'minBytes': this bounds the number of retained buffers (by maxBytes / minBytes, plus those of a single write)
  // whatever their sizes, the small messages of a gathered write being retained as well.
  [[nodiscard]] bool canRetain(std::size_t nbBuffers, std::size_t size, std::size_t minBytes,
                               std::size_t maxBytes) const noexcept {
    return bytes() < minBytes || std::max(size, nbBuffers * minBytes) <= room(minBytes, maxBytes);
  }

  // What is left of 'maxBytes', each retained buffer counting for at least 'minBytes' (see canRetain()).
  [[nodiscard]] std::size_t room(std::size_t minBytes, std::size_t maxBytes) const noexcept {
    std::size_t total = 0;
    for (const Entry& entry : _buffers) {
      total += std::max<std::size_t>(entry.size, minBytes);
    }
    return maxBytes - std::min(total, maxBytes);
  }

  [[nodiscard]] std::size_t size() const noexcept { return _buffers.size(); }

  [[nodiscard]] bool empty() const noexcept { return _buffers.empty(); }

  using trivially_relocatable = std::true_type;

 private:
  struct Entry {
    // The payload of HttpMessageData lives in its heap buffer: moving it around does not move the bytes sent.
    using trivially_relocatable = amc::is_trivially_relocatable<HttpMessageData>::type;

    HttpMessageData data;
    std::uint32_t seqEnd;
    // retainedSize() of data, saturated (in the padding of the entry, unlike reading it from data)
    std::uint32_t size;
  };

  vector<Entry> _buffers;
};

}  // namespace aeronet
