#include "proxy-tunnel.hpp"

#include <cstddef>
#include <string_view>

#include "aeronet/decimal-writer.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/transport.hpp"
#include "status-line.hpp"
#include "transport-io.hpp"

namespace aeronet::internal {

void BuildProxyConnectRequest(const HttpRequest& req, RawChars& out) {
  static constexpr std::string_view kConnect = "CONNECT ";
  static constexpr std::string_view kConnectMid = " HTTP/1.1\r\nHost: ";  // between request-target and Host value

  const std::string_view host = req.host();
  const bool ipv6 = host.contains(':');
  const auto port = req.port();
  const auto portNbDigits = ndigits(port);
  const std::size_t authorityLen = host.size() + (ipv6 ? 2U : 0U) + 1U + portNbDigits;

  const auto appendAuthority = [ipv6, host, port, portNbDigits](char* pOut) {
    if (ipv6) {
      *pOut++ = '[';
    }
    pOut = Append(host, pOut);
    if (ipv6) {
      *pOut++ = ']';
    }
    *pOut++ = ':';
    return WriteUInt(pOut, port, portNbDigits);
  };

  out.clear();
  out.reserve(kConnect.size() + authorityLen + kConnectMid.size() + authorityLen + http::DoubleCRLF.size());
  char* pData = AppendFixed<kConnect>(out.data());
  pData = appendAuthority(pData);
  pData = AppendFixed<kConnectMid>(pData);
  pData = appendAuthority(pData);
  out.setEnd(AppendFixed<http::DoubleCRLF>(pData));
}

ProxyTunnelResponse CheckProxyTunnelResponse(std::string_view received) noexcept {
  const std::string_view bounded = received.substr(0, kMaxProxyTunnelResponse);
  std::size_t headStart = 0;
  for (;;) {
    const std::size_t endPos = bounded.find(http::DoubleCRLF, headStart);
    if (endPos == std::string_view::npos) {
      return {
          received.size() < kMaxProxyTunnelResponse ? ProxyTunnelStatus::Incomplete : ProxyTunnelStatus::Refused,
          0,
      };
    }
    // The status line is everything up to the first CRLF of the head. Any 2xx response opens the tunnel (RFC 9110
    // §9.3.6), after interim ones (101 has no meaning there); anything else, or a line that is not a status line, is a
    // proxy failure.
    const std::size_t lineEnd = bounded.find(http::CRLF, headStart);
    const http::StatusCode code = http::ParseStatusLine(bounded.substr(headStart, lineEnd - headStart)).code;
    const std::size_t headEnd = endPos + http::DoubleCRLF.size();
    if (code >= http::StatusCodeContinue && code < http::StatusCodeOK && code != http::StatusCodeSwitchingProtocols) {
      headStart = headEnd;
      continue;
    }
    if (code >= http::StatusCodeOK && code < http::StatusCodeMultipleChoices) {
      return {ProxyTunnelStatus::Open, headEnd};
    }
    return {ProxyTunnelStatus::Refused, 0};
  }
}

ProxyTunnelResponse ReadProxyTunnelResponse(Transport& transport, RawChars& received) {
  static constexpr std::size_t kReadChunk = 512;  // the response of a proxy is a few hundred bytes

  for (;;) {
    ProxyTunnelResponse response = CheckProxyTunnelResponse(received);
    if (response.status != ProxyTunnelStatus::Incomplete) {
      return response;
    }
    const TransportResult res = ReadAppend(transport, received, kReadChunk);
    if (res.bytesProcessed != 0) {
      continue;
    }
    if (WouldBlock(res.want)) {
      response.want = res.want;
    } else {
      response.status = ProxyTunnelStatus::Refused;  // closed before the end of the response
    }
    return response;
  }
}

}  // namespace aeronet::internal
