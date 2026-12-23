#include "aeronet/fault-policy-tracker.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "aeronet/transport-result.hpp"

namespace aeronet::test {

namespace {

// The 'index'-th value of the Splitmix64 sequence of 'seed'.
uint64_t RandomValue(uint64_t seed, uint64_t index) {
  uint64_t result = seed + (index * 0x9e3779b97f4a7c15ULL);
  result = (result ^ (result >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  result = (result ^ (result >> 27U)) * 0x94d049bb133111ebULL;
  return result ^ (result >> 31U);
}

// The fault of the call number 'nbCalls' of a direction, 'wouldBlock' being the one of a periodic EAGAIN.
TransportHint CallFault(std::size_t totalBytes, uint32_t nbCalls, bool& resetOnNextCall,
                        std::size_t resetAfterTotalBytes, uint32_t eagainAfterEveryNCalls, TransportHint wouldBlock) {
  if (std::exchange(resetOnNextCall, false) || totalBytes >= resetAfterTotalBytes) {
    return TransportHint::Error;
  }
  if (eagainAfterEveryNCalls != 0 && nbCalls % eagainAfterEveryNCalls == 0) {
    return wouldBlock;
  }
  return TransportHint::None;
}

// The size of the call number 'nbCalls' of a direction, out of 'size' bytes.
std::size_t CallSize(std::size_t size, std::size_t totalBytes, uint32_t nbCalls, std::size_t maxBytesPerCall,
                     std::size_t resetAfterTotalBytes, uint64_t seed) {
  assert(totalBytes < resetAfterTotalBytes);
  if (maxBytesPerCall != 0) {
    if (seed != 0) {
      maxBytesPerCall = static_cast<std::size_t>(RandomValue(seed, nbCalls) % maxBytesPerCall) + 1U;
    }
    size = std::min(size, maxBytesPerCall);
  }
  return std::min(size, resetAfterTotalBytes - totalBytes);
}

}  // namespace

TransportHint FaultPolicyTracker::startRead() noexcept {
  ++_reads.nbCalls;
  return CallFault(_reads.totalBytes, _reads.nbCalls, _policy.resetOnNextRead, _policy.resetAfterTotalBytesRead,
                   _policy.eagainAfterEveryNReads, TransportHint::ReadReady);
}

TransportHint FaultPolicyTracker::startWrite() noexcept {
  ++_writes.nbCalls;
  return CallFault(_writes.totalBytes, _writes.nbCalls, _policy.resetOnNextWrite, _policy.resetAfterTotalBytesWritten,
                   _policy.eagainAfterEveryNWrites, TransportHint::WriteReady);
}

std::size_t FaultPolicyTracker::maxReadSize(std::size_t size) const noexcept {
  return CallSize(size, _reads.totalBytes, _reads.nbCalls, _policy.maxBytesPerRead, _policy.resetAfterTotalBytesRead,
                  _policy.seed);
}

std::size_t FaultPolicyTracker::maxWriteSize(std::size_t size) const noexcept {
  return CallSize(size, _writes.totalBytes, _writes.nbCalls, _policy.maxBytesPerWrite,
                  _policy.resetAfterTotalBytesWritten, _policy.seed);
}

}  // namespace aeronet::test
