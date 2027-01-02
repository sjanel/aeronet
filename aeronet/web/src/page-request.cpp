// What a script can send and read: the rules of the Fetch Standard for the headers of the requests of a page.

#include "page-request.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/format-lite.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/http-message-common.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/string-trim.hpp"
#include "cors.hpp"

namespace aeronet::internal {

namespace {

// The forbidden request-header names of the Fetch Standard, lower-case, but for the prefixes and the method overrides.
constexpr LowerAsciiKey kForbiddenRequestHeaders[]{
    "accept-charset",
    "accept-encoding",
    "access-control-request-headers",
    "access-control-request-method",
    "connection",
    "content-length",
    "cookie",
    "cookie2",
    "date",
    "dnt",
    "expect",
    "host",
    "keep-alive",
    "origin",
    "referer",
    "set-cookie",
    "te",
    "trailer",
    "transfer-encoding",
    "upgrade",
    "via",
};

// The headers that override the method of a request for some servers.
constexpr std::string_view kMethodOverrideHeaders[]{"x-http-method", "x-http-method-override", "x-method-override"};

// Whether the header 'name' (lower-case) is set by the browser, never by a script (Fetch "forbidden request-header"):
// Host, Cookie, Origin, Referer, Content-Length... and the names starting with "proxy-" or "sec-". 'value' is that of
// the header: the X-HTTP-Method(-Override) headers are only forbidden with the CONNECT, TRACE and TRACK methods.
[[nodiscard]] bool IsForbiddenRequestHeader(LowerAsciiKey name, std::string_view value) noexcept {
  if (name.get().starts_with("proxy-") || name.get().starts_with("sec-") ||
      std::ranges::contains(kForbiddenRequestHeaders, name)) {
    return true;
  }
  if (!std::ranges::contains(kMethodOverrideHeaders, name)) {
    return false;
  }
  return http::HeaderValueListContainsCI(value, "connect") || http::HeaderValueListContainsCI(value, "trace") ||
         http::HeaderValueListContainsCI(value, "track");
}

// The maximum size of the value of a CORS-safelisted request header.
constexpr std::size_t kMaxSafelistedValueSize = 128;

// Fetch "CORS-unsafe request-header byte".
constexpr bool IsCorsUnsafeByte(char ch) noexcept {
  const auto byte = static_cast<unsigned char>(ch);
  if (byte < 0x20U) {
    return byte != '\t';
  }
  return std::string_view("\"():<>?@[\\]{}\x7F").contains(ch);
}

constexpr bool HasCorsUnsafeByte(std::string_view value) noexcept {
  return std::ranges::any_of(value, IsCorsUnsafeByte);
}

// The value of Accept-Language and Content-Language: only these bytes.
constexpr bool IsLanguageByte(char ch) noexcept {
  return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
         std::string_view(" *,-.;=").contains(ch);
}

// Whether the Content-Type 'value' is of a type that an HTML form can send: its essence (before the parameters) is
// application/x-www-form-urlencoded, multipart/form-data or text/plain, case-insensitively.
constexpr bool IsFormContentType(std::string_view value) noexcept {
  const std::string_view essence = TrimOws(value.substr(0, value.find(';')));
  return CaseInsensitiveEqual(essence, "application/x-www-form-urlencoded") ||
         CaseInsensitiveEqual(essence, "multipart/form-data") || CaseInsensitiveEqual(essence, "text/plain");
}

constexpr bool IsDigit(char ch) noexcept { return ch >= '0' && ch <= '9'; }

// Fetch "simple range header value": "bytes=" followed by a start and an optional end, or by "-" and an end... only the
// forms with a start are safelisted: "bytes=N-" and "bytes=N-M" with N <= M.
constexpr bool IsSimpleRange(std::string_view value) noexcept {
  if (!value.starts_with("bytes=")) {
    return false;
  }

  value.remove_prefix(std::string_view("bytes=").size());

  const auto dash = value.find('-');
  if (dash == 0 || dash == std::string_view::npos) {
    return false;
  }

  const std::string_view start = value.substr(0, dash);
  const std::string_view end = value.substr(dash + 1);
  if (!std::ranges::all_of(start, IsDigit) || !std::ranges::all_of(end, IsDigit)) {
    return false;
  }

  // Without leading zeros, a longer number is a larger one.
  const auto significant = [](std::string_view digits) {
    return digits.substr(std::min(digits.find_first_not_of('0'), digits.size()));
  };

  const std::string_view first = significant(start);
  const std::string_view last = significant(end);
  return end.empty() || first.size() < last.size() || (first.size() == last.size() && first <= last);
}

// Whether the header 'name' (lower-case) of 'value' can be sent to another origin without a preflight (Fetch
// "CORS-safelisted request-header"): Accept, Accept-Language, Content-Language, a Content-Type of a form or of text,
// a simple Range, within 128 bytes.
[[nodiscard]] bool IsCorsSafelistedRequestHeader(LowerAsciiKey name, std::string_view value) noexcept {
  if (value.size() > kMaxSafelistedValueSize) {
    return false;
  }
  if (name == http::Accept) {
    return !HasCorsUnsafeByte(value);
  }
  if (name == "accept-language" || name == "content-language") {
    return std::ranges::all_of(value, IsLanguageByte);
  }
  if (name == http::ContentType) {
    return !HasCorsUnsafeByte(value) && IsFormContentType(value);
  }
  if (name == http::Range) {
    return IsSimpleRange(value);
  }
  return false;
}

}  // namespace

bool HeaderLines::next(std::string_view& name, std::string_view& value) noexcept {
  if (_lines.empty()) {
    return false;
  }
  const std::size_t end = _lines.find('\n');
  const std::string_view line = _lines.substr(0, end);
  _lines = end == std::string_view::npos ? std::string_view{} : _lines.substr(end + 1);
  const std::size_t colon = line.find(':');
  name = line.substr(0, colon);
  value = colon == std::string_view::npos ? std::string_view{} : line.substr(colon + 1);
  return true;
}

std::string HeadersRefusal(const PageRequest& request) {
  std::string unsafeNames;  // in the no-cors mode
  std::string_view name;
  std::string_view value;
  HeaderLines headers(request.headers);
  while (headers.next(name, value)) {
    if (!http::IsValidLowerCaseHeaderName(name) || !http::IsValidHeaderValue(value)) {
      return Format("aeronet: invalid header '{}: {}'", name, value);
    }

    const LowerAsciiKey key(name);
    if (IsForbiddenRequestHeader(key, value)) {
      continue;
    }
    if (request.mode == RequestMode::NoCors && !IsCorsSafelistedRequestHeader(key, value)) {
      unsafeNames.append(unsafeNames.empty() ? "" : ",").append(name);
    }
    if (key == http::ContentType && !request.body.empty() && !IsValidContentType(value)) {
      return Format("aeronet: unsupported Content-Type '{}'", value);
    }
  }
  if (!unsafeNames.empty()) {
    return Format("aeronet: a no-cors request only takes CORS-safelisted headers, not '{}'", unsafeNames);
  }
  return {};
}

HeadersSummary AddHeaders(const PageRequest& request, HttpRequest& http) {
  HeadersSummary summary{{}, http::ContentTypeApplicationOctetStream};
  RawChars32& corsUnsafeNames = summary.corsUnsafeNames;
  bool accept = false;
  std::string_view name;
  std::string_view value;
  HeaderLines headers(request.headers);
  while (headers.next(name, value)) {
    const LowerAsciiKey key(name);
    if (IsForbiddenRequestHeader(key, value)) {
      continue;  // set by the browser: ignored, as by the Headers of a request
    }

    // The values of a name are combined, each within 128 bytes when safelisted: the total of the safelisted values
    // stays below 1024 bytes (Fetch "CORS-unsafe request-header names").
    if (!IsCorsSafelistedRequestHeader(key, value)) {
      corsUnsafeNames.append(corsUnsafeNames.empty() ? std::string_view{} : std::string_view(","));
      corsUnsafeNames.append(name);
    }

    if (key == http::ContentType) {
      summary.contentType = value;
    } else {
      accept = accept || key == http::Accept;
      http.header(key, value);
    }
  }
  if (!accept) {
    http.header(http::Accept, "*/*");
  }
  return summary;
}

PageResponse::PageResponse(Type type, bool credentials, HttpResponse http, RawChars32 redirectedUrl) noexcept
    : _http(std::move(http)), _redirectedUrl(std::move(redirectedUrl)), _type(type), _credentials(credentials) {}

}  // namespace aeronet::internal
