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

// Read at most `maxBytes` from `transport` at the end of `buf`, which grows (exponentially) to hold them.
inline TransportResult ReadAppend(Transport& transport, RawChars& buf, std::size_t maxBytes) {
  buf.ensureAvailableCapacityExponential(maxBytes);
  const TransportResult transportRes = transport.read(buf.data() + buf.size(), maxBytes);
  buf.addSize(transportRes.bytesProcessed);
  return transportRes;
}

}  // namespace aeronet::internal
