#pragma once

#include <cassert>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/raw-chars.hpp"
#include "cors.hpp"

namespace aeronet::internal {

// A request of a page, as plain data that PageBroker::fetch() makes an HTTP request of: views valid for the call.
struct PageRequest {
  // What the page does with the response (Fetch "request destination").
  enum class Destination : uint8_t {
    Fetch,   // given to a script: an opaque response is empty
    Script,  // run: a classic script, a module
  };

  std::string_view url;          // http or https, serialized by the URL parser, without fragment
  std::string_view referrerUrl;  // the URL that its Referer comes from: of the document, or of the importing module
  // Without {}, designated initializers that omit them warn about a missing initializer.
  // NOLINTBEGIN(readability-redundant-member-init)
  std::string_view headers{};  // those of the script (see HeaderLines)
  std::string_view body{};
  // NOLINTEND(readability-redundant-member-init)
  http::Method method{http::Method::GET};
  RequestMode mode{RequestMode::Cors};
  RequestCredentials credentials{RequestCredentials::SameOrigin};
  Destination destination{Destination::Fetch};
};

// The header lines of a request: "name:value\n" each, lower-case names sorted, values combined, Content-Type included.
class HeaderLines {
 public:
  explicit HeaderLines(std::string_view lines) noexcept : _lines(lines) {}

  // Reads the next header into 'name' and 'value'. Returns false when none is left.
  bool next(std::string_view& name, std::string_view& value) noexcept;

 private:
  std::string_view _lines;
};

// Why the headers of 'request' are refused, empty when they are not: an invalid one, a Content-Type that the HTTP
// client does not support, or one that is not CORS-safelisted in the no-cors mode.
[[nodiscard]] std::string HeadersRefusal(const PageRequest& request);

// What the headers of a request tell besides themselves.
struct HeadersSummary {
  RawChars32 corsUnsafeNames;    // separated by ',': the Access-Control-Request-Headers of its preflight
  std::string_view contentType;  // of its body, a view of the headers of the request or a literal
};

// Adds to 'http' the headers of 'request' that a script can set, with an Accept by default, but for the Content-Type,
// which goes with the body. Not for refused headers (see HeadersRefusal()).
[[nodiscard]] HeadersSummary AddHeaders(const PageRequest& request, HttpRequest& http);

// The response of a PageRequest, with what the page can read of it.
class PageResponse {
 public:
  // Fetch "response type".
  enum class Type : uint8_t {
    Basic,   // of the origin of the document
    Cors,    // of another origin, which allows the document to read it
    Opaque,  // of another origin in the no-cors mode: not readable by the scripts, empty unless the page runs it
  };

  // 'redirectedUrl' is the URL of the response when redirects led to it, empty without redirect. 'credentials' tells
  // whether the request always had credentials (RequestCredentials::Include).
  PageResponse(Type type, bool credentials, HttpResponse http, RawChars32 redirectedUrl) noexcept;

  [[nodiscard]] Type type() const noexcept { return _type; }

  [[nodiscard]] http::StatusCode status() const noexcept { return _http.status(); }

  [[nodiscard]] std::string_view reason() const noexcept { return _http.reason(); }

  [[nodiscard]] std::string_view redirectedUrl() const noexcept { return _redirectedUrl; }

  [[nodiscard]] std::string_view contentType() const noexcept { return _http.headerValueOrEmpty(http::ContentType); }

  [[nodiscard]] std::string_view body() const noexcept { return _http.bodyInMemory(); }

  // Calls visit(name, value) for each header that the scripts can read. Not for an opaque response: none.
  template <class Visit>
  void forEachHeader(Visit visit) const {
    assert(_type != Type::Opaque);
    const std::string_view exposeHeaders = _http.headerValueOrEmpty("access-control-expose-headers");
    for (const auto& [name, value] : _http.headers()) {
      if (_type == Type::Cors ? IsExposedResponseHeader(name, exposeHeaders, _credentials)
                              : !IsForbiddenResponseHeader(name)) {
        visit(name, value);
      }
    }
  }

 private:
  HttpResponse _http;
  RawChars32 _redirectedUrl;
  Type _type;
  bool _credentials;
};

// The response of a request, or the reason of its network error (a literal).
using PageFetchResult = std::expected<PageResponse, const char*>;

}  // namespace aeronet::internal
