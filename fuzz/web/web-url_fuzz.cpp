// The URLs of the pages: what the rules on the origins read in them (WebClientConfig::allowedOrigins, same-origin
// policy, CORS) is what the HTTP client requests.
#include <fuzztest/fuzztest.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/internal/web-session.hpp"
#include "aeronet/log.hpp"
#include "aeronet/web-client-config.hpp"
#include "document-url.hpp"
#include "html-node-ops.hpp"
#include "page.hpp"
#include "web-url.hpp"
#include "web/web-fuzz-page.hpp"

namespace aeronet {
namespace {

void RequestsTheOriginOfTheUrl(const std::string& base, const std::string& input) {
  internal::UrlResolver resolver;
  const std::string url(resolver.resolve(base, input));
  if (!internal::IsHttpUrl(url)) {
    return;
  }
  // A serialized URL keeps its origin when it is parsed again. Not always its path: see lexbor in docs/ROADMAP.md.
  const std::string origin(internal::OriginOf(url));
  EXPECT_EQ(internal::OriginOf(resolver.resolve({}, url)), origin);

  // Nothing of it is lost by its components, but the '?' and '#' of an empty query and fragment.
  const internal::UrlParts parts = internal::SplitUrl(url);
  const std::string_view afterPath = std::string_view(url).substr(
      static_cast<std::size_t>(parts.pathname.data() + parts.pathname.size() - url.data()));
  EXPECT_TRUE(parts.pathname.starts_with('/')) << url;
  EXPECT_EQ(parts.search,
            afterPath.starts_with("?#") || afterPath == "?" ? "" : afterPath.substr(0, afterPath.find('#')));
  EXPECT_EQ(parts.hash, url.ends_with('#') && afterPath.find('#') == afterPath.size() - 1U
                            ? ""
                            : afterPath.substr(std::min(afterPath.find('#'), afterPath.size())));

  if (!HttpRequest::IsValidUrl(url)) {
    return;
  }
  const internal::DocumentUrl document(url);
  EXPECT_EQ(document.origin(), origin);
  EXPECT_EQ(origin, std::string(parts.protocol) + "//" + std::string(parts.host));
  EXPECT_TRUE(document.isSameOrigin(url));

  // The HTTP client connects to the host and port of this origin, with its scheme.
  static internal::WebSession session(fuzz::PageConfig());
  const HttpRequest request = session.http.makeRequest(http::Method::GET, url);
  std::string_view host = parts.hostname;
  if (host.starts_with('[')) {
    host = host.substr(1, host.size() - 2U);
  }
  EXPECT_EQ(request.host(), host) << url;
  EXPECT_EQ(std::string(request.scheme()) + ':', parts.protocol) << url;
  const std::string_view defaultPort = request.isTlsRequest() ? "443" : "80";
  EXPECT_EQ(std::to_string(request.port()), parts.port.empty() ? defaultPort : parts.port) << url;
  EXPECT_EQ(request.target(), internal::WithoutFragment(url).substr(origin.size()));
  EXPECT_EQ(internal::OriginOf(internal::RequestUrl(resolver, request, {})), origin);
}

auto UrlDomain() {
  return fuzztest::String().WithMaxSize(64).WithDictionary(std::vector<std::string>{
      "http://",
      "https://",
      "HTTPS:",
      "//",
      "\\\\",
      "/",
      "/../",
      "/./",
      "?",
      "#",
      "@",
      ":",
      ":80",
      ":443",
      ":0",
      ":65536",
      "user:pass@",
      "example.com",
      "EXAMPLE",
      "*.",
      ".",
      "[::1]",
      "[::ffff:1.2.3.4]",
      "127.1",
      "0x7f000001",
      "256",
      "%2e",
      "%41",
      "%00",
      "%",
      "\t",
      "\n",
      " ",
      "xn--",
      "\xC3\xBC",
      "\xEF\xBC\x8E",
      "\xC2\xAD",
      "\xE2\x84\xAA",
      "\xFF",
  });
}

FUZZ_TEST(WebUrlFuzz, RequestsTheOriginOfTheUrl)
    .WithDomains(fuzztest::ElementOf<std::string>({"", "https://example.com:8443/a/b?c#d"}), UrlDomain())
    .WithSeeds({
        {"", "https://example.com/a?b#c"},
        {"", "http://[::FFFF:1.2.3.4]:80/"},
        {"", "https://M\xC3\xBCnchen.example:0443?#"},
        {"", "http://0x7f.1"},
        {"", "https://%45xample.com/"},
        {"", "http://user:pass@example.com/"},
        {"https://example.com:8443/a/b?c#d", R"(\\other.example\c)"},
        {"https://example.com:8443/a/b?c#d", "../%2e%2E/x y"},
    });

// Whether 'origin' is allowed by 'entry', label by label: what MatchesOrigin() finds from the ends of the strings.
bool AllowedByLabels(std::string_view origin, std::string_view entry) {
  const internal::UrlParts parts = internal::SplitUrl(origin);
  const internal::UrlParts allowed = internal::SplitUrl(entry);
  if (parts.protocol != allowed.protocol || parts.port != allowed.port) {
    return false;
  }
  if (!allowed.hostname.starts_with("*.")) {
    return parts.hostname == allowed.hostname;
  }
  const std::string_view parent = allowed.hostname.substr(2);
  for (std::size_t dot = parts.hostname.find('.'); dot != std::string_view::npos;
       dot = parts.hostname.find('.', dot + 1)) {
    if (dot != 0 && parts.hostname.substr(dot + 1) == parent) {
      return true;
    }
  }
  return false;
}

// An entry that validate() accepts allows the origins that its labels describe, and no other.
void AllowsTheOriginsOfTheEntry(const std::string& entry, const std::string& input) {
  log::set_level(log::level::off);
  WebClientConfig config = fuzz::PageConfig();
  if (entry.contains('\0')) {
    return;  // the separator of the list
  }
  config.allowedOrigins = {entry};
  try {
    config.validate();
  } catch (const std::invalid_argument&) {
    return;
  }
  internal::UrlResolver resolver;
  // An entry without '*' is an origin: its own URL is allowed.
  if (!entry.contains('*')) {
    EXPECT_TRUE(internal::MatchesOrigin(internal::OriginOf(resolver.resolve({}, entry)), entry)) << entry;
  }
  const std::string url(resolver.resolve({}, input));
  if (internal::IsHttpUrl(url) && HttpRequest::IsValidUrl(url)) {
    const std::string_view origin = internal::OriginOf(url);
    EXPECT_EQ(internal::MatchesOrigin(origin, entry), AllowedByLabels(origin, entry)) << entry << ' ' << url;
  }
}

FUZZ_TEST(WebUrlFuzz, AllowsTheOriginsOfTheEntry)
    .WithDomains(UrlDomain(), UrlDomain())
    .WithSeeds({
        {"https://example.com", "https://example.com/a"},
        {"https://*.example.com", "https://a.b.example.com/"},
        {"https://*.example.com:8443", "https://www.example.com:8443"},
        {"https://*.example.com", "https://example.com"},
        {"https://*.com", "https://a.b.com"},
        {"http://[::1]", "http://[0:0::1]/"},
    });

}  // namespace
}  // namespace aeronet
