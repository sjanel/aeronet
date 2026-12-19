#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "aeronet/http-request.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet::internal {

// Largest response of a proxy to a CONNECT request: a misbehaving proxy cannot make the client read unbounded data.
inline constexpr std::size_t kMaxProxyTunnelResponse = 8192;

// Write in 'out' (cleared first) the CONNECT request opening a tunnel to the origin of 'req' through a forward proxy,
// with the explicit "host:port" authority it needs (RFC 9110 §9.3.6), IPv6 literals bracketed.
void BuildProxyConnectRequest(const HttpRequest& req, RawChars& out);

// What the bytes received from a proxy after a CONNECT request tell about the tunnel.
enum class ProxyTunnelStatus : uint8_t {
  Incomplete,  // the head of the response is not complete yet: read more
  Open,        // a 2xx response: the tunnel is open
  Refused,     // another response, bytes that are not a response, or heads larger than kMaxProxyTunnelResponse
};

struct ProxyTunnelResponse {
  ProxyTunnelStatus status;
  std::size_t headSize;  // when Open: the size of the heads of the responses, the bytes after them are the tunnel's
};

// The status of the tunnel after 'received', the bytes received from the proxy so far: the heads of its responses,
// interim (1xx) ones skipped (RFC 9110 §15.2), within the first kMaxProxyTunnelResponse bytes, whatever the reads.
[[nodiscard]] ProxyTunnelResponse CheckProxyTunnelResponse(std::string_view received) noexcept;

}  // namespace aeronet::internal
