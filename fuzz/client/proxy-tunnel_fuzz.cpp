#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "proxy-tunnel.hpp"

namespace aeronet::internal {
namespace {

// ---- The reference: the heads of the responses to a CONNECT request (RFC 9110 §9.3.6, §15.2; RFC 9112 §4)

struct ReferenceOutcome {
  bool operator==(const ReferenceOutcome&) const = default;

  ProxyTunnelStatus status{ProxyTunnelStatus::Incomplete};
  std::size_t headSize{};  // of the responses, interim ones included, when Open
};

// The status code of a status line "HTTP/1." DIGIT SP 3DIGIT [SP reason-phrase], 0 if it is not one. A reason-phrase
// is 1*( HTAB / SP / VCHAR / obs-text ), surrounding whitespace ignored.
int StatusCodeOf(std::string_view line) {
  if (line.size() < 12 || !line.starts_with("HTTP/1.") || line[7] < '0' || line[7] > '9' || line[8] != ' ') {
    return 0;
  }
  int code = 0;
  for (std::size_t pos = 9; pos < 12; ++pos) {
    if (line[pos] < '0' || line[pos] > '9') {
      return 0;
    }
    code = (code * 10) + (line[pos] - '0');
  }
  if (code < 100 || code > 599) {
    return 0;
  }
  if (line.size() > 12) {
    if (line[12] != ' ') {
      return 0;
    }
    for (char ch : line.substr(13)) {
      const auto byte = static_cast<unsigned char>(ch);
      if (byte < 0x20U ? ch != '\t' : byte == 0x7FU) {
        return 0;
      }
    }
  }
  return code;
}

// The heads (status line, header lines, empty line) of the responses within the first kMaxProxyTunnelResponse bytes:
// interim (1xx) ones skipped, a 2xx opens the tunnel, any other response or a line that is not a status line refuses
// it. Refused also when the heads cannot fit in kMaxProxyTunnelResponse bytes.
ReferenceOutcome Reference(std::string_view received) {
  std::size_t headStart = 0;
  for (;;) {
    const std::size_t end = received.find("\r\n\r\n", headStart);
    if (end == std::string_view::npos || end + 4U > kMaxProxyTunnelResponse) {
      return {received.size() >= kMaxProxyTunnelResponse ? ProxyTunnelStatus::Refused : ProxyTunnelStatus::Incomplete};
    }
    const std::size_t lineEnd = received.find("\r\n", headStart);
    const int code = StatusCodeOf(received.substr(headStart, lineEnd - headStart));
    if (code >= 100 && code < 200 && code != 101) {
      headStart = end + 4U;
      continue;
    }
    if (code >= 200 && code < 300) {
      return {ProxyTunnelStatus::Open, end + 4U};
    }
    return {ProxyTunnelStatus::Refused};
  }
}

ReferenceOutcome Check(std::string_view received) {
  const ProxyTunnelResponse response = CheckProxyTunnelResponse(received);
  return {response.status, response.status == ProxyTunnelStatus::Open ? response.headSize : 0};
}

// ---- Fuzz test

// The bytes received from a proxy are read as the heads of its responses, the same way whatever the reads: the client
// checks them after each read, until the tunnel is open or refused.
void ReadsTheResponsesOfTheProxy(const std::string& received, const std::vector<uint16_t>& readSizes) {
  const ReferenceOutcome whole = Check(received);
  ASSERT_EQ(whole, Reference(received));
  ReferenceOutcome split;
  std::size_t size = 0;
  auto readSizeIt = readSizes.begin();
  while (split.status == ProxyTunnelStatus::Incomplete && size < received.size()) {
    size = readSizeIt == readSizes.end() ? received.size() : std::min(received.size(), size + *readSizeIt++);
    split = Check(std::string_view(received).substr(0, size));
  }
  if (split.status != ProxyTunnelStatus::Incomplete) {
    EXPECT_EQ(split, whole) << "decided after " << size << " bytes";
  }
}

// Beyond kMaxProxyTunnelResponse, unlike the strings of FuzzTest by default.
constexpr std::size_t kMaxInputSize = 10000;

FUZZ_TEST(ProxyTunnelFuzz, ReadsTheResponsesOfTheProxy)
    .WithDomains(fuzztest::OneOf(fuzztest::String()
                                     .WithDictionary(std::vector<std::string>{
                                         "HTTP/1.1 ", "HTTP/1.0 ", "200", "100", "101", "103", "407", "199", "299",
                                         " OK", "\r\n", "\r\n\r\n", "Proxy-Agent: p", ":", " ", "\t", "\n"})
                                     .WithMaxSize(kMaxInputSize),
                                 fuzztest::String().WithMaxSize(kMaxInputSize)),
                 fuzztest::VectorOf(fuzztest::OneOf(fuzztest::InRange<uint16_t>(1, 16),
                                                    fuzztest::InRange<uint16_t>(1, 9000))))
    .WithSeeds([] {
      // Findings: an interim response before the 2xx, heads ending just past kMaxProxyTunnelResponse.
      std::string longHead = "HTTP/1.1 200 OK\r\nX: ";
      longHead.append(kMaxProxyTunnelResponse - longHead.size() - 2U, 'x').append("\r\n\r\ntunnel");
      return std::vector<std::tuple<std::string, std::vector<uint16_t>>>{
          {"HTTP/1.1 200 Connection established\r\n\r\n", {}},
          {"HTTP/1.1 200\r\n\r\n", {1, 1, 1}},
          {"HTTP/1.0 407 Proxy Authentication Required\r\nProxy-Authenticate: Basic\r\n\r\n", {}},
          {"HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n\r\nbytes of the origin", {}},
          {"HTTP/1.1 101 Switching Protocols\r\n\r\nHTTP/1.1 200 OK\r\n\r\n", {}},
          {"HTTP/1.1 2000\r\n\r\n", {}},
          {"HTTP/1.1 200 \x01\r\n\r\n", {}},
          {longHead, {}},
          {longHead, {8192, 100}},
      };
    });

}  // namespace
}  // namespace aeronet::internal
