#pragma once

#include <cstddef>
#include <string_view>

#include "aeronet/fault-policy-tracker.hpp"
#include "aeronet/fault-policy.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/transport.hpp"

namespace aeronet::test {

/// Decorator that wraps an existing Transport and applies a FaultPolicy to all I/O operations.
/// Used with real sockets (e.g., socketpair + event loop) to inject transport-level faults
/// while keeping the event loop and full server stack operational.
// NOLINTNEXTLINE(misc-multiple-inheritance): both bases are data holders, not interfaces
class FaultInjectingTransport final : public TransportBackend<FaultInjectingTransport>, public FaultPolicyTracker {
 public:
  FaultInjectingTransport(Transport inner, FaultPolicy policy);

  TransportResult read(char* buf, std::size_t len);
  TransportResult write(std::string_view data);

  [[nodiscard]] bool handshakeDone() const noexcept { return _inner.handshakeDone(); }
  [[nodiscard]] bool hasPendingReadData() const noexcept {
    return !_readAheadBuffer.empty() || _readAheadStopPending || _inner.hasPendingReadData();
  }

  /// Access the wrapped transport.
  [[nodiscard]] Transport& inner() { return _inner; }

 private:
  // Read of FaultPolicy::readAhead: drains the inner transport into _readAheadBuffer, then serves at most len bytes.
  TransportResult readAhead(char* buf, std::size_t len);

  Transport _inner;
  RawChars _readAheadBuffer;
  // True when the read-ahead stopped on an EOF or an error, that the next read reports once the buffer is served (as
  // a TLS transport reports a peer close_notify read ahead behind the data).
  bool _readAheadStopPending{false};
};

}  // namespace aeronet::test
