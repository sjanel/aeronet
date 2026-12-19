#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "aeronet/compression-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/http-codec.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request-view-test-access.hpp"
#include "aeronet/http-request-view.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

// Builds requests as HttpClient does (HttpRequestTest is a friend of HttpRequest, as for the unit tests).
class HttpRequestTest {
 public:
  [[nodiscard]] static HttpRequest Make(http::Method method, std::string_view url, bool proxy) {
    HttpRequest::Options opts;
    if (proxy) {
      opts.setHasProxy();
    }
    opts.setHttpRequest();
    return {0, method, url, {}, opts};
  }

  [[nodiscard]] static std::string_view Head(const HttpRequest& request) { return request.completeRequestForHttp11(); }
};

namespace {

// ---- The reference: an absolute http(s) URI (RFC 3986 §3), as the client documents those it requests

bool IsHexDigit(char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'); }

// unreserved / sub-delims (RFC 3986 §2.2, §2.3).
bool IsRegNameChar(char ch) {
  static constexpr std::string_view kOther = "-._~!$&'()*+,;=";
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || kOther.contains(ch);
}

// Whether the bytes of 'str' satisfy 'isChar', or are complete percent-escapes.
bool AllCharsOrEscapes(std::string_view str, auto isChar) {
  for (std::size_t pos = 0; pos < str.size(); ++pos) {
    if (str[pos] == '%') {
      if (pos + 2U >= str.size() || !IsHexDigit(str[pos + 1]) || !IsHexDigit(str[pos + 2])) {
        return false;
      }
      pos += 2;
    } else if (!isChar(str[pos])) {
      return false;
    }
  }
  return true;
}

std::vector<std::string_view> Split(std::string_view str, char separator) {
  std::vector<std::string_view> parts;
  for (std::size_t pos = 0;;) {
    const std::size_t end = str.find(separator, pos);
    parts.push_back(str.substr(pos, end - pos));
    if (end == std::string_view::npos) {
      return parts;
    }
    pos = end + 1;
  }
}

// dec-octet "." dec-octet "." dec-octet "." dec-octet (RFC 3986 §3.2.2).
bool IsIPv4Address(std::string_view str) {
  const std::vector<std::string_view> octets = Split(str, '.');
  return octets.size() == 4 && std::ranges::all_of(octets, [](std::string_view octet) {
           if (octet.empty() || octet.size() > 3 || (octet.size() > 1 && octet.front() == '0') ||
               !std::ranges::all_of(octet, [](char ch) { return ch >= '0' && ch <= '9'; })) {
             return false;
           }
           int value = 0;
           for (const char ch : octet) {
             value = (value * 10) + (ch - '0');
           }
           return value <= 255;
         });
}

// The number of 16-bit pieces of h16 *( ":" h16 ), the last one possibly an IPv4address (2 pieces) when 'ipv4Last',
// -1 when 'part' is not one. 0 for an empty part.
int NbPieces(std::string_view part, bool ipv4Last) {
  if (part.empty()) {
    return 0;
  }
  const std::vector<std::string_view> pieces = Split(part, ':');
  int nbPieces = 0;
  for (std::size_t idx = 0; idx < pieces.size(); ++idx) {
    if (ipv4Last && idx + 1 == pieces.size() && IsIPv4Address(pieces[idx])) {
      nbPieces += 2;
    } else if (!pieces[idx].empty() && pieces[idx].size() <= 4 && std::ranges::all_of(pieces[idx], IsHexDigit)) {
      ++nbPieces;
    } else {
      return -1;
    }
  }
  return nbPieces;
}

// IPv6address (RFC 3986 §3.2.2): 8 pieces, or at most 7 around a single "::" standing for the others.
bool IsIPv6Address(std::string_view addr) {
  const std::size_t gap = addr.find("::");
  if (gap == std::string_view::npos) {
    return NbPieces(addr, true) == 8;
  }
  const int nbBefore = NbPieces(addr.substr(0, gap), false);
  const int nbAfter = NbPieces(addr.substr(gap + 2), true);
  return addr.find("::", gap + 1) == std::string_view::npos && nbBefore >= 0 && nbAfter >= 0 && nbBefore + nbAfter <= 7;
}

bool EqualIgnoreCase(std::string_view lhs, std::string_view rhs) {
  return std::ranges::equal(lhs, rhs, [](char lch, char rch) {
    return (lch >= 'A' && lch <= 'Z' ? static_cast<char>(lch - 'A' + 'a') : lch) == rch;
  });
}

struct ReferenceUrl {
  bool valid{false};
  bool tls{false};
  std::string host;
  uint16_t port{};
  std::string target;  // origin-form: "/" for an empty path
};

// scheme "://" authority path-abempty [ "?" query ] [ "#" fragment ], with: the scheme http or https (any case), no
// userinfo, the host a reg-name or IPv4 address (unreserved, sub-delims, percent-escapes) or an IPv6 address in
// brackets, the port digits from 1 to 65535 (default when empty), the target without space,
// control character or incomplete percent-escape.
ReferenceUrl ParseReference(std::string_view url) {
  ReferenceUrl ref;
  const std::size_t schemeEnd = url.find("://");
  if (schemeEnd == std::string_view::npos) {
    return ref;
  }
  if (EqualIgnoreCase(url.substr(0, schemeEnd), "https")) {
    ref.tls = true;
  } else if (!EqualIgnoreCase(url.substr(0, schemeEnd), "http")) {
    return ref;
  }
  std::string_view rest = url.substr(schemeEnd + 3U);
  rest = rest.substr(0, rest.find('#'));
  const std::size_t authorityEnd = std::min(rest.find('/'), rest.find('?'));
  std::string_view authority = rest.substr(0, authorityEnd);
  const std::string_view pathAndQuery = authorityEnd == std::string_view::npos ? "" : rest.substr(authorityEnd);
  ref.target = pathAndQuery.starts_with('/') ? std::string(pathAndQuery) : std::string("/").append(pathAndQuery);

  std::string_view port;
  if (authority.starts_with('[')) {
    const std::size_t close = authority.find(']');
    if (close == std::string_view::npos) {
      return ref;
    }
    ref.host = authority.substr(1, close - 1);
    const std::string_view after = authority.substr(close + 1);
    if (!after.empty() && !after.starts_with(':')) {
      return ref;
    }
    port = after.empty() ? after : after.substr(1);
    if (!IsIPv6Address(ref.host)) {
      return ref;
    }
  } else {
    const std::size_t colon = authority.find(':');
    ref.host = authority.substr(0, colon);
    port = colon == std::string_view::npos ? std::string_view{} : authority.substr(colon + 1);
    if (!AllCharsOrEscapes(ref.host, IsRegNameChar)) {
      return ref;  // userinfo ('@') included
    }
  }
  if (ref.host.empty()) {
    return ref;
  }
  uint32_t portValue = 0;
  for (char ch : port) {
    if (ch < '0' || ch > '9') {
      return ref;
    }
    portValue = std::min<uint32_t>((portValue * 10U) + static_cast<uint32_t>(ch - '0'), 70000U);
  }
  if (port.empty()) {
    portValue = ref.tls ? 443U : 80U;
  }
  if (portValue == 0 || portValue > 65535U) {
    return ref;
  }
  ref.port = static_cast<uint16_t>(portValue);
  ref.valid = AllCharsOrEscapes(ref.target, [](char ch) {
    const auto byte = static_cast<unsigned char>(ch);
    return byte > 0x20U && byte != 0x7FU;
  });
  return ref;
}

// Whether the path of the origin-form 'target' holds an escaped NUL or slash, which the server refuses (see Request
// target in docs/guides/requests.md), while other servers may accept them: a client sends any valid target.
bool HasPathEscapeRefusedByTheServer(std::string_view target) {
  const std::string_view path = target.substr(0, target.find('?'));
  for (std::size_t pos = path.find('%'); pos != std::string_view::npos; pos = path.find('%', pos + 3U)) {
    const std::string_view escape = path.substr(pos + 1U, 2U);
    if (escape == "00" || escape == "2F" || escape == "2f") {
      return true;
    }
  }
  return false;
}

// ---- Fuzz test

// A URL is requested if the reference reads it as valid, with its host, port and target. The head of the request is
// parsed by the server into the request line of that target and a single header, its Host: no byte of the URL ends a
// line or a field.
void RequestsOfAnyUrl(const std::string& url, bool proxy) {
  const ReferenceUrl ref = ParseReference(url);
  ASSERT_EQ(HttpRequest::IsValidUrl(url), ref.valid);
  if (!ref.valid) {
    EXPECT_THROW(static_cast<void>(HttpRequestTest::Make(http::Method::GET, url, proxy)), std::invalid_argument);
    return;
  }
  const HttpRequest request = HttpRequestTest::Make(http::Method::GET, url, proxy);
  EXPECT_EQ(request.host(), ref.host);
  EXPECT_EQ(request.port(), ref.port);
  EXPECT_EQ(request.isTlsRequest(), ref.tls);
  // The Host header holds a port that is not the default one, the origin key of an absolute-form target any port.
  const bool ipv6 = ref.host.contains(':');
  const std::string bracketedHost = ipv6 ? std::string("[").append(ref.host).append("]") : ref.host;
  const std::string authority = bracketedHost + ":" + std::to_string(ref.port);
  const std::string hostHeader = ref.port != (ref.tls ? 443U : 80U) ? authority : bracketedHost;
  const bool absoluteForm = proxy && !ref.tls;
  EXPECT_EQ(request.target(), absoluteForm ? std::string("http://").append(authority).append(ref.target) : ref.target);

  RawChars inBuffer(HttpRequestTest::Head(request));
  HttpRequestView parsed = test::HttpRequestViewTestAccess::Make();
  ConcatenatedHeaders globalHeaders;
  CompressionConfig compressionConfig;
  CompressionState compressionState;
  compressionState.pCompressionConfig = &compressionConfig;
  const http::StatusCode status =
      test::HttpRequestViewTestAccess::ParseHead(parsed, inBuffer, globalHeaders, compressionState);
  if (HasPathEscapeRefusedByTheServer(ref.target)) {
    EXPECT_EQ(status, http::StatusCodeBadRequest) << HttpRequestTest::Head(request);
    return;
  }
  ASSERT_EQ(status, http::StatusCodeOK) << HttpRequestTest::Head(request);
  const auto snapshot = test::HttpRequestViewTestAccess::Snapshot(parsed);
  ASSERT_EQ(snapshot.headers.size(), 1U) << HttpRequestTest::Head(request);
  EXPECT_EQ(snapshot.headers.front().name, "host");
  // A server takes the authority of an absolute-form target as Host (RFC 9112 §3.2.2).
  EXPECT_EQ(snapshot.headers.front().value, absoluteForm ? authority : hostHeader);
}

FUZZ_TEST(RequestUrlFuzz, RequestsOfAnyUrl)
    .WithDomains(fuzztest::String().WithDictionary(std::vector<std::string>{
                     "http://", "https://", "HTTP://", "[",   "]",    "::1",      ":",   "@",     "/",
                     "?",       "#",        "%",       "%41", "%4",   "80",       "443", "65535", "65536",
                     "0",       " ",        "\r\n",    "\t",  "\x7f", "\xc3\xa9", "\\",  "{",     "|"}),
                 fuzztest::Arbitrary<bool>())
    .WithSeeds([] {
      std::vector<std::tuple<std::string, bool>> seeds;
      for (std::string_view url : {"http://example.com",
                                   "https://EXAMPLE.com:8443/a/b?c=d#frag",
                                   "http://[::1]:8080/",
                                   "http://h?q",
                                   "http://h#f?x",
                                   "http://user@h/",
                                   "http://h:0/",
                                   "http://h:65536/",
                                   "http://h:/",
                                   "HTTP://h:0080",
                                   "http://a%41b/",
                                   "http://a%4/",
                                   "http://h/a b",
                                   "http://h/\x01",
                                   "http://[v1.x]/",
                                   "http://[::1]x/",
                                   "ftp://h/",
                                   "http:/h",
                                   "http://h/%zz",
                                   "http://h/a\xc3\xa9",
                                   "http://h/\\{|}",
                                   "http://a://b",
                                   "http://h\r\nX: y/",
                                   "http://[:]/",
                                   "http://[1:::2]/",
                                   "http://[::ffff:192.0.2.1]:80/",
                                   "http://[1:2:3:4:5:6:7:8]/",
                                   "http://[1:2:3:4:5:6:7::8]/",
                                   "http://[::256.0.0.1]/",
                                   "http://h/a%00b?c%00",
                                   "http://h/a%2fb",
                                   "http://h/a?b%2F"}) {
        seeds.emplace_back(url, false);
        seeds.emplace_back(url, true);
      }
      return seeds;
    });

}  // namespace
}  // namespace aeronet
