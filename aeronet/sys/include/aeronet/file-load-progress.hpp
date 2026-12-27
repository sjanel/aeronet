#pragma once

#include <cstddef>
#include <limits>

namespace aeronet::internal {

// Progress of the loads of a file being sent, region by region (see FileLoader): the next region is loaded while the
// previous one is sent.
struct FileLoadProgress {
  // Size of the regions, except the last one of a send.
  static constexpr std::size_t kRegionSize = std::size_t{1} << 20U;

  // Largest value of loadedEnd: offsets of files are signed.
  static constexpr std::size_t kMaxOffset = std::numeric_limits<std::size_t>::max() >> 1U;

  // Moves to a send at 'offset', whose region is not known to be loaded. The mask only avoids -Wconversion (GCC).
  void moveTo(std::size_t offset) noexcept { loadedEnd = offset & kMaxOffset; }

  // Records the end of the load of the region starting at 'offset'. Returns false if it is not the one being loaded.
  bool complete(std::size_t offset) noexcept {
    if (loading == 0 || offset != loadedEnd) {
      return false;
    }
    loading = 0;
    loadedEnd += kRegionSize;
    return true;
  }

  // Tells whether a send at 'offset' waits for the region being loaded: it may also be loaded ahead of the send.
  [[nodiscard]] bool blocks(std::size_t offset) const noexcept { return loading != 0 && offset >= loadedEnd; }

  // The bytes of the file before this offset were loaded, unless the send already reached it: nothing is then known of
  // the next ones.
  std::size_t loadedEnd : std::numeric_limits<std::size_t>::digits - 1 {0};
  // Whether the region starting at loadedEnd is being loaded.
  std::size_t loading : 1 {0};
};

static_assert(sizeof(FileLoadProgress) == sizeof(std::size_t));

}  // namespace aeronet::internal
