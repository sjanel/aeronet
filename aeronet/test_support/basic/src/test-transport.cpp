#include "aeronet/test-transport.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <string_view>

#include "aeronet/fault-policy-tracker.hpp"
#include "aeronet/fault-policy.hpp"
#include "aeronet/test-pipe.hpp"
#include "aeronet/transport-result.hpp"

namespace aeronet::test {

TestTransport::TestTransport(TestPipe& pipe, FaultPolicy policy) : FaultPolicyTracker(policy), _pipe(pipe) {}

TransportResult TestTransport::read(char* buf, std::size_t len) {
  if (const TransportHint fault = startRead(); fault != TransportHint::None) {
    return {0, fault};
  }

  // Check pipe state
  if (_pipe.isClientReset()) {
    return {0, TransportHint::Error};
  }

  std::size_t available = _pipe.serverReadAvailable();
  if (available == 0) {
    if (_pipe.isClientClosed()) {
      return {0, TransportHint::None};  // orderly close (EOF)
    }
    return {0, TransportHint::ReadReady};  // no data yet, would block
  }

  // Compute how many bytes to deliver this call
  const std::size_t toRead = maxReadSize(std::min(available, len));
  if (toRead == 0) {
    return {0, TransportHint::ReadReady};
  }

  // Read from pipe
  auto data = _pipe.serverRead(toRead);
  std::memcpy(buf, data.data(), data.size());
  _pipe.serverConsume(data.size());
  addBytesRead(data.size());

  return {data.size(), TransportHint::None};
}

TransportResult TestTransport::write(std::string_view data) {
  if (const TransportHint fault = startWrite(); fault != TransportHint::None) {
    return {0, fault};
  }

  // Check pipe state
  if (_pipe.isClientReset() || _pipe.isClientClosed()) {
    return {0, TransportHint::Error};
  }

  const std::size_t toWrite = maxWriteSize(data.size());
  if (toWrite == 0) {
    return {0, TransportHint::WriteReady};
  }

  _pipe.serverWrite(data.substr(0, toWrite));
  addBytesWritten(toWrite);

  return {toWrite, TransportHint::None};
}

bool TestTransport::hasPendingReadData() const noexcept { return _pipe.serverReadAvailable() > 0; }

TestTransportPair MakeTestTransport(FaultPolicy policy) {
  TestTransportPair pair;
  pair.transport = std::make_unique<TestTransport>(pair.pipe, policy);
  return pair;
}

}  // namespace aeronet::test
