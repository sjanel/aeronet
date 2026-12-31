#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "aeronet/chrono-lite.hpp"

namespace aeronet {

class File;

namespace internal {

// Remembers for a while the regions of files loaded in the page cache, where the system cannot tell that they are
// (see File::LoadState::Unknown): they are then read without being loaded each time. Used by a single event loop.
class RecentFileLoads {
 public:
  // The page cache keeps most of the bytes much longer. Shorter, the files in use would be loaded again more often.
  static constexpr std::chrono::seconds kDuration{10};

  // Remembers the region of 'file' loaded at 'now'. It may replace another one.
  void add(const File& file, std::size_t offset, std::size_t length,
           std::chrono::steady_clock::time_point now) noexcept;

  // Tells whether this very region was added less than kDuration before 'now'.
  [[nodiscard]] bool contains(const File& file, std::size_t offset, std::size_t length,
                              std::chrono::steady_clock::time_point now) const noexcept;

 private:
  struct Entry {
    uint32_t checksum;    // of the region
    uint32_t expirySecs;  // of the steady clock, 0 if unused
  };

  static constexpr std::size_t kNbEntries = 8192;

  // The entries that a region may take: with a single one, a quarter of 5000 regions would replace others.
  static constexpr std::size_t kNbCandidates = 4;

  // Those of a region follow each other, from a position given by its hash. Allocated by the first one.
  [[nodiscard]] std::span<Entry, kNbCandidates> candidates(uint64_t hash) const noexcept {
    return std::span<Entry, kNbCandidates>{_entries.get() + (hash % kNbEntries / kNbCandidates * kNbCandidates),
                                           kNbCandidates};
  }

  std::unique_ptr<Entry[]> _entries;
};

}  // namespace internal
}  // namespace aeronet
