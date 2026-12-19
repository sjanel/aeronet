#include "../src/proxy-tunnel.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace aeronet::internal {

namespace {

void ExpectOpen(std::string_view received, std::size_t headSize) {
  SCOPED_TRACE(received);
  const ProxyTunnelResponse response = CheckProxyTunnelResponse(received);
  EXPECT_EQ(response.status, ProxyTunnelStatus::Open);
  EXPECT_EQ(response.headSize, headSize);
}

}  // namespace

TEST(ProxyTunnelTest, TwoHundredsOpenTheTunnel) {
  ExpectOpen("HTTP/1.1 200 Connection established\r\n\r\n", 39);
  ExpectOpen("HTTP/1.0 204\r\nProxy-Agent: p\r\n\r\nbytes of the origin", 32);
  EXPECT_EQ(CheckProxyTunnelResponse("HTTP/1.1 200 OK\r\n").status, ProxyTunnelStatus::Incomplete);
  EXPECT_EQ(CheckProxyTunnelResponse("HTTP/1.1 407 Proxy Authentication Required\r\n\r\n").status,
            ProxyTunnelStatus::Refused);
  EXPECT_EQ(CheckProxyTunnelResponse("garbage\r\n\r\n").status, ProxyTunnelStatus::Refused);
}

// A client parses the interim responses before the final one (RFC 9110 §15.2): 101 has no meaning there.
TEST(ProxyTunnelTest, InterimResponsesPrecedeTheFinalOne) {
  const std::string heads =
      std::string("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: <x>\r\n\r\nHTTP/1.1 200 OK\r\n\r\n");
  ExpectOpen(heads + "ab", heads.size());
  EXPECT_EQ(CheckProxyTunnelResponse("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n").status,
            ProxyTunnelStatus::Incomplete);
  EXPECT_EQ(CheckProxyTunnelResponse("HTTP/1.1 101 Switching Protocols\r\n\r\nHTTP/1.1 200 OK\r\n\r\n").status,
            ProxyTunnelStatus::Refused);
}

// The heads fit in kMaxProxyTunnelResponse bytes, whatever the reads: a head ending past them is refused once complete
// too.
TEST(ProxyTunnelTest, HeadsOverTheLimitRefusedWhateverTheReads) {
  std::string head = "HTTP/1.1 200 OK\r\nX: ";
  head.append(kMaxProxyTunnelResponse - head.size() - 4U, 'x').append("\r\n\r\n");
  ASSERT_EQ(head.size(), kMaxProxyTunnelResponse);
  ExpectOpen(head, kMaxProxyTunnelResponse);

  head.insert(head.size() - 4U, 1, 'x');
  EXPECT_EQ(CheckProxyTunnelResponse(std::string_view(head).substr(0, kMaxProxyTunnelResponse)).status,
            ProxyTunnelStatus::Refused);
  EXPECT_EQ(CheckProxyTunnelResponse(head).status, ProxyTunnelStatus::Refused);
}

}  // namespace aeronet::internal
