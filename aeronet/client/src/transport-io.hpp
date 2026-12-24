#pragma once

#include <cstddef>
#include <cstdint>

#include "aeronet/event.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"

namespace aeronet::internal {

// How the input of a connection ended, if it did. RFC 9112 §8 and §9.8: a body delimited by the close of the connection
// ends with an orderly close only (a FIN, a TLS close_notify), a failure (a reset, a TLS close without close_notify)
// possibly cutting it.
enum class InputEnd : uint8_t { None, Closed, Failed };

// The end of the input told by a read of no byte that does not wait for the transport (`want` None or Error).
constexpr InputEnd InputEndOf(TransportHint want) noexcept {
  return want == TransportHint::None ? InputEnd::Closed : InputEnd::Failed;
}

// Whether a transport operation that returned `want` can be retried once the socket is ready.
constexpr bool WouldBlock(TransportHint want) noexcept {
  return want == TransportHint::ReadReady || want == TransportHint::WriteReady;
}

// The events to wait for before retrying a transport operation that returned `want`: readability for ReadReady,
// writability otherwise.
constexpr EventBmp InterestFor(TransportHint want) noexcept {
  return want == TransportHint::ReadReady ? EventIn : EventOut;
}

// Ends the TLS stream of a connection about to be closed with a close_notify alert (RFC 8446 §6.1), best effort: an
// alert that the socket does not take at once is dropped. Nothing for a plain transport, or before the handshake ends.
#ifdef AERONET_ENABLE_OPENSSL
void SendCloseNotify(Transport& transport) noexcept;
#else
inline void SendCloseNotify([[maybe_unused]] Transport& transport) noexcept {}
#endif

// Whether `transport` holds received bytes that no read returned, the beginning of a TLS record included. A probe of
// the socket does not see them.
#ifdef AERONET_ENABLE_OPENSSL
[[nodiscard]] bool HoldsInput(Transport& transport) noexcept;
#else
[[nodiscard]] inline bool HoldsInput(const Transport& transport) noexcept { return transport.hasPendingReadData(); }
#endif

// Before an append of `bytes` to `buffer`, grows it when it lacks the room: doubles its capacity, which RawChars does
// not do with AERONET_ENABLE_ADDITIONAL_MEMORY_CHECKS (it grows exactly, copying a large body once per append), but
// not beyond the room of `bytes` and of the `remaining` bytes that can follow them.
inline void GrowForAppend(RawChars& buffer, std::size_t bytes, std::size_t remaining) {
  if (buffer.capacity() - buffer.size() >= bytes) {
    return;
  }
  const std::size_t doubled = (2U * buffer.capacity()) - buffer.size();
  const std::size_t room = bytes < doubled ? doubled : bytes;
  buffer.ensureAvailableCapacity(remaining < room - bytes ? remaining + bytes : room);
}

// Read at most `maxBytes` from `transport` at the end of `buf`, which grows (exponentially) to hold them.
inline TransportResult ReadAppend(Transport& transport, RawChars& buf, std::size_t maxBytes) {
  buf.ensureAvailableCapacityExponential(maxBytes);
  const TransportResult transportRes = transport.read(buf.data() + buf.size(), maxBytes);
  buf.addSize(transportRes.bytesProcessed);
  return transportRes;
}

}  // namespace aeronet::internal
