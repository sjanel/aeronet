#pragma once

#include <cstddef>
#include <cstdint>

#include "aeronet/fault-policy.hpp"
#include "aeronet/transport-result.hpp"

namespace aeronet::test {

/// Base class of the fault-injecting transports: applies a FaultPolicy to their operations, and counts them.
class FaultPolicyTracker {
 public:
  /// Mutable access to fault policy for mid-test reconfiguration.
  FaultPolicy& faultPolicy() noexcept { return _policy; }
  [[nodiscard]] const FaultPolicy& faultPolicy() const noexcept { return _policy; }

  /// Total bytes successfully read through this transport.
  [[nodiscard]] std::size_t totalBytesRead() const noexcept { return _reads.totalBytes; }

  /// Total bytes successfully written through this transport.
  [[nodiscard]] std::size_t totalBytesWritten() const noexcept { return _writes.totalBytes; }

  /// Total read() calls made.
  [[nodiscard]] uint32_t readCallCount() const noexcept { return _reads.nbCalls; }

  /// Total write() calls made.
  [[nodiscard]] uint32_t writeCallCount() const noexcept { return _writes.nbCalls; }

 protected:
  explicit FaultPolicyTracker(const FaultPolicy& policy) noexcept : _policy(policy) {}

  /// Count a new read() call. Returns the fault that it must report without reading, or TransportHint::None.
  [[nodiscard]] TransportHint startRead() noexcept;

  /// Count a new write() call. Returns the fault that it must report without writing, or TransportHint::None.
  [[nodiscard]] TransportHint startWrite() noexcept;

  /// The number of bytes, at most 'size', that the read() call just started may return.
  [[nodiscard]] std::size_t maxReadSize(std::size_t size) const noexcept;

  /// The number of bytes, at most 'size', that the write() call just started may accept.
  [[nodiscard]] std::size_t maxWriteSize(std::size_t size) const noexcept;

  void addBytesRead(std::size_t nbBytes) noexcept { _reads.totalBytes += nbBytes; }
  void addBytesWritten(std::size_t nbBytes) noexcept { _writes.totalBytes += nbBytes; }

 private:
  struct Counters {
    std::size_t totalBytes{0};
    uint32_t nbCalls{0};
  };

  FaultPolicy _policy;
  Counters _reads;
  Counters _writes;
};

}  // namespace aeronet::test
