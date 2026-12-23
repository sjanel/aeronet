#pragma once

#include <cstddef>
#include <memory>
#include <string_view>

#include "aeronet/fault-policy-tracker.hpp"
#include "aeronet/fault-policy.hpp"
#include "aeronet/test-pipe.hpp"
#include "aeronet/transport.hpp"

namespace aeronet::test {

/// Deterministic fault-injecting transport for protocol-level testing.
/// Implements Transport backed by an in-memory TestPipe, with configurable
/// fault injection (partial reads/writes, EAGAIN simulation, connection resets).
///
/// Usage:
///   auto [transport, pipe] = MakeTestTransport(faultPolicy);
///   state.transport = std::move(transport);
///   pipe.pushToServer("GET / HTTP/1.1\r\n...");
///   // drive protocol processing...
///   auto response = pipe.pullFromServer();
// NOLINTNEXTLINE(misc-multiple-inheritance): both bases are data holders, not interfaces
class TestTransport final : public TransportBackend<TestTransport>, public FaultPolicyTracker {
 public:
  explicit TestTransport(TestPipe& pipe, FaultPolicy policy = {});

  TransportResult read(char* buf, std::size_t len);

  TransportResult write(std::string_view data);

  [[nodiscard]] bool handshakeDone() const noexcept { return _handshakeDone; }

  [[nodiscard]] bool hasPendingReadData() const noexcept;

  /// Control handshake state (for TLS simulation).
  void setHandshakeDone(bool done) { _handshakeDone = done; }

 private:
  TestPipe& _pipe;
  bool _handshakeDone{true};
};

/// Result of MakeTestTransport: the transport to plug into ConnectionState,
/// and the pipe for test code to push/pull data.
struct TestTransportPair {
  std::unique_ptr<TestTransport> transport;
  TestPipe pipe;
};

/// Create a paired TestTransport + TestPipe ready for use.
TestTransportPair MakeTestTransport(FaultPolicy policy = {});

}  // namespace aeronet::test
