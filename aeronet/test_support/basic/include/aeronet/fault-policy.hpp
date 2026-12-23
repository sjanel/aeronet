#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace aeronet::test {

/// Configuration for deterministic fault injection in TestTransport and FaultInjectingTransport.
/// All fields default to "no faults" (unlimited bytes, no errors).
struct FaultPolicy {
  /// Maximum bytes returned per read() call (simulates partial delivery).
  /// 0 means "no limit" (return all available).
  std::size_t maxBytesPerRead{0};

  /// Maximum bytes accepted per write() call (simulates partial writes).
  /// 0 means "no limit" (accept all data).
  std::size_t maxBytesPerWrite{0};

  /// Return ReadReady (EAGAIN) every N read calls. 0 disables.
  uint32_t eagainAfterEveryNReads{0};

  /// Return WriteReady (EAGAIN) every N write calls. 0 disables.
  uint32_t eagainAfterEveryNWrites{0};

  /// Inject Error after this many total bytes have been read. max disables.
  std::size_t resetAfterTotalBytesRead{std::numeric_limits<std::size_t>::max()};

  /// Inject Error after this many total bytes have been written. max disables.
  std::size_t resetAfterTotalBytesWritten{std::numeric_limits<std::size_t>::max()};

  /// If true, next read() returns Error immediately (one-shot, auto-clears).
  bool resetOnNextRead{false};

  /// If true, next write() returns Error immediately (one-shot, auto-clears).
  bool resetOnNextWrite{false};

  /// If true, emulates the read-ahead of a TLS transport: a read drains the socket into the transport until it would
  /// block, returns at most the requested bytes, and hasPendingReadData() reports the rest - that no read event
  /// reports.
  bool readAhead{false};

  /// Seed for deterministic PRNG (used when randomized partial sizes are desired).
  /// If maxBytesPerRead > 0, the limit of each read is uniform in [1, maxBytesPerRead], and the same for
  /// maxBytesPerWrite. If seed is 0, the limit is always exactly maxBytesPerRead (no randomization).
  uint64_t seed{0};
};

}  // namespace aeronet::test
