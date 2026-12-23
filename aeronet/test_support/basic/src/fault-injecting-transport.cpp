#include "aeronet/fault-injecting-transport.hpp"

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <utility>

#include "aeronet/fault-policy-tracker.hpp"
#include "aeronet/fault-policy.hpp"
#include "aeronet/memory-utils.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"

namespace aeronet::test {

FaultInjectingTransport::FaultInjectingTransport(Transport inner, FaultPolicy policy)
    : FaultPolicyTracker(policy), _inner(std::move(inner)) {}

TransportResult FaultInjectingTransport::read(char* buf, std::size_t len) {
  if (const TransportHint fault = startRead(); fault != TransportHint::None) {
    return {0, fault};
  }
  const std::size_t maxRead = maxReadSize(len);
  const TransportResult result = faultPolicy().readAhead ? readAhead(buf, maxRead) : _inner.read(buf, maxRead);
  addBytesRead(result.bytesProcessed);
  return result;
}

TransportResult FaultInjectingTransport::readAhead(char* buf, std::size_t len) {
  static constexpr std::size_t kReadAheadChunk = 16UL * 1024UL;

  // Like a TLS transport reading ahead, drain the socket until it would block (or reports EOF / an error).
  TransportResult innerResult;
  do {
    _readAheadBuffer.ensureAvailableCapacityExponential(kReadAheadChunk);
    innerResult = _inner.read(_readAheadBuffer.data() + _readAheadBuffer.size(), kReadAheadChunk);
    _readAheadBuffer.addSize(innerResult.bytesProcessed);
  } while (innerResult.bytesProcessed != 0);

  _readAheadStopPending = innerResult.want == TransportHint::None || innerResult.want == TransportHint::Error;
  if (_readAheadBuffer.empty()) {
    // Nothing buffered: report what stopped the reads.
    _readAheadStopPending = false;
    return innerResult;
  }
  const std::size_t nbRead = std::min<std::size_t>(len, _readAheadBuffer.size());
  Copy(_readAheadBuffer.data(), nbRead, buf);
  _readAheadBuffer.erase_front(nbRead);
  return {nbRead, TransportHint::None};
}

TransportResult FaultInjectingTransport::write(std::string_view data) {
  if (const TransportHint fault = startWrite(); fault != TransportHint::None) {
    return {0, fault};
  }
  const TransportResult result = _inner.write(data.substr(0, maxWriteSize(data.size())));
  addBytesWritten(result.bytesProcessed);
  return result;
}

}  // namespace aeronet::test
