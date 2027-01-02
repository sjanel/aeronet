// The requests of the scripts (fetch(), XMLHttpRequest, navigator.sendBeacon()) over the HTTP client of the page, with
// the rules of the Fetch Standard (forbidden headers, CORS, credentials, Referer), and the text and URL helpers of the
// prelude.

#include "js-network.hpp"

#include <quickjs.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <string_view>
#include <utility>

#include "aeronet/address-space.hpp"
#include "aeronet/client-connection.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/http-message-common.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/internal/response-streamer.hpp"
#include "aeronet/internal/web-session.hpp"
#include "aeronet/log.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/web-client-config.hpp"
#include "cors.hpp"
#include "html-encoding.hpp"
#include "js-engine.hpp"
#include "page.hpp"
#include "request-queue.hpp"
#include "web-url.hpp"

namespace aeronet::internal {

namespace {

// The arguments of request() and requestSync(), in this order (see the prelude): the method (normalized), the URL (to
// resolve), the header lines ("name:value\n", lower-case names sorted, values combined, Content-Type included), the
// body (null, a string or a Uint8Array), the mode and the credentials (RequestMode, RequestCredentials), and for
// request(), the callback of the response.
enum RequestArgument : uint8_t { kMethod, kUrl, kHeaders, kBody, kMode, kCredentials, kCallback };

constexpr int kRequestArgCount = kCallback;

// The native memory of a queued request, besides its URL, headers and body.
constexpr std::size_t kRequestMemory = sizeof(RequestQueue::Request) + 256;

// The size of the headers that aeronet adds to a request of a script, besides their values: Accept, Origin, Referer,
// Content-Type and Content-Length, or those of a preflight.
constexpr std::size_t kExtraHeadersSize = 160;

// An ArrayBuffer of a copy of 'bytes', JS_EXCEPTION on memory exhaustion.
JSValue NewArrayBuffer(JSContext* pCtx, std::string_view bytes) noexcept {
  static constexpr uint8_t kNoByte = 0;
  return JS_NewArrayBufferCopy(pCtx, bytes.empty() ? &kNoByte : reinterpret_cast<const uint8_t*>(bytes.data()),
                               bytes.size());
}

// Whether a request of 'mode' sends an Origin (Fetch "HTTP-network-or-cache fetch"): with the response tainting 'cors'
// (its URL, or one of its redirects, of another origin in the cors mode), or a method other than GET and HEAD.
constexpr bool SendsOrigin(RequestMode mode, bool crossOrigin, http::Method method) noexcept {
  return (crossOrigin && mode == RequestMode::Cors) || (method != http::Method::GET && method != http::Method::HEAD);
}

// Whether 'request' needs a CORS preflight at its current URL (Fetch "main fetch"): of the cors mode, to another origin
// or redirected through one, with a method or headers that a form could not send.
bool NeedsPreflight(const RequestQueue::Request& request) noexcept {
  return request.mode == RequestMode::Cors && request.crossOrigin &&
         (!IsCorsSafelistedMethod(request.http.method()) || !request.corsHeaders.empty());
}

// Adds to 'http' the Origin 'origin' when 'sendsOrigin', and the Referer 'referrer' unless empty.
void AddOriginAndReferer(HttpRequest& http, bool sendsOrigin, std::string_view origin, std::string_view referrer) {
  if (sendsOrigin) {
    http.headerAddLine("origin", origin);
  }
  if (!referrer.empty()) {
    http.headerAddLine("referer", referrer);
  }
}

// The header lines of a request of a script, parsed from the text of request() ("name:value\n" each).
class HeaderLines {
 public:
  explicit HeaderLines(std::string_view lines) noexcept : _lines(lines) {}

  // Reads the next header into 'name' and 'value'. Returns false when none is left.
  bool next(std::string_view& name, std::string_view& value) noexcept {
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

 private:
  std::string_view _lines;
};

// The prelude gives the arguments of the natives, but it reads them from objects that page scripts can replace: the
// getters of Request.prototype, Array.prototype.join(), the global Uint8Array... The natives check what they cannot
// convert, and convert all their arguments before they keep anything from the page: a conversion can run a script
// (toString()), which can resolve another URL or detach the buffer of a Uint8Array.

// Sets 'bytes' to the elements of 'array', a non-empty Uint8Array given by the prelude. Returns false, with a TypeError
// thrown, for another object or a Uint8Array whose buffer is detached (a QuickJS-ng buffer has a byte at least, so
// JS_GetUint8Array() returns null only on failure).
[[nodiscard]] bool Uint8ArrayView(JSContext* pCtx, JSValueConst array, std::string_view& bytes) noexcept {
  std::size_t size = 0;
  const uint8_t* pData = JS_GetUint8Array(pCtx, &size, array);
  bytes = {reinterpret_cast<const char*>(pData), size};
  return pData != nullptr;
}

// An id given by the prelude, from its own variables.
int32_t IdArgument(JSValueConst value) noexcept {
  assert(JS_VALUE_GET_TAG(value) == JS_TAG_INT);
  return JS_VALUE_GET_INT(value);
}

// The enumerators of RequestMode and RequestCredentials, given by the prelude as int32 values.
constexpr uint32_t kRequestModes = static_cast<uint32_t>(RequestMode::SameOrigin) + 1U;
constexpr uint32_t kRequestCredentials = static_cast<uint32_t>(RequestCredentials::Omit) + 1U;

// The enumerator 'value' below 'count', read by the prelude from the getters of a Request. -1, with a TypeError thrown,
// for another value.
int32_t EnumArgument(JSContext* pCtx, JSValueConst value, uint32_t count) noexcept {
  if (JS_VALUE_GET_TAG(value) == JS_TAG_INT) {
    const auto index = static_cast<uint32_t>(JS_VALUE_GET_INT(value));  // a negative value is above count
    if (index < count) {
      return static_cast<int32_t>(index);
    }
  }
  JS_ThrowTypeError(pCtx, "aeronet: invalid mode or credentials of a request");
  return -1;
}

// The bytes of the body argument of request(): none for null, the UTF-8 of a string, the elements of a non-empty
// Uint8Array (the prelude converts the other bodies). A local object, like JsString.
class BodyBytes {
 public:
  BodyBytes(JSContext* pCtx, JSValueConst body) noexcept {
    if (JS_IsString(body)) {
      _pCtx = pCtx;
      _pData = ToUtf8(pCtx, body, _size);  // a rope too
      _size = _pData == nullptr ? kFailed : _size;
    } else if (!JS_IsNull(body)) {
      std::string_view bytes;
      _size = Uint8ArrayView(pCtx, body, bytes) ? bytes.size() : kFailed;
      _pData = bytes.data();
    }
  }

  BodyBytes(const BodyBytes&) = delete;
  BodyBytes& operator=(const BodyBytes&) = delete;
  BodyBytes(BodyBytes&&) = delete;
  BodyBytes& operator=(BodyBytes&&) = delete;

  ~BodyBytes() {
    if (_pCtx != nullptr) {
      JS_FreeCString(_pCtx, _pData);  // nothing for a null pointer
    }
  }

  // Whether the conversion failed (memory exhaustion, not a Uint8Array), its exception pending.
  [[nodiscard]] bool failed() const noexcept { return _size == kFailed; }

  // Not for a failed conversion.
  [[nodiscard]] std::string_view view() const noexcept {
    assert(!failed());
    return {_pData, _size};
  }

 private:
  static constexpr std::size_t kFailed = std::numeric_limits<std::size_t>::max();

  JSContext* _pCtx{};  // set for a string body: its C string is freed with this object
  const char* _pData{};
  std::size_t _size{};
};

// What request() and requestSync() do with the request of their arguments: queue it with its callback, or send it.
using RequestUse = JSValue (*)(Page& page, RequestQueue::Request&& request, JSValueConst callback);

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

// Whether the header lines 'lines' (see HeaderLines) are those of a prefetch: a request of 'Purpose' or 'Sec-Purpose'
// "prefetch" (with parameters for a prerender), a hint that browsers may ignore too.
[[nodiscard]] bool IsPrefetch(std::string_view lines) noexcept {
  static constexpr std::string_view kPrefetch = "prefetch";
  std::string_view name;
  std::string_view value;
  HeaderLines headers(lines);
  while (headers.next(name, value)) {
    if ((name == "purpose" || name == "sec-purpose") &&
        CaseInsensitiveEqual(value.substr(0, kPrefetch.size()), kPrefetch)) {
      return true;
    }
  }
  return false;
}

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

// Whether fetch() accepts a request of 'method' (named 'methodName') to 'url' in 'mode'. Returns false, with a
// TypeError thrown, for an unsupported method or URL, an origin that the pages of 'session' cannot request, an unsafe
// method in the no-cors mode, another origin in the same-origin mode, or a body with GET or HEAD.
bool ValidateRequestPolicy(JSContext* pCtx, const WebSession& session, http::Method method, std::string_view methodName,
                           std::string_view url, RequestMode mode, bool crossOrigin, bool hasBody) noexcept {
  if (method == http::kMethodInvalid || method == http::Method::CONNECT || method == http::Method::TRACE) {
    JS_ThrowTypeError(pCtx, "aeronet: the HTTP method '%.*s' is not supported", static_cast<int>(methodName.size()),
                      methodName.data());
    return false;
  }
  if (!IsHttpUrl(url) || !HttpRequest::IsValidUrl(url)) {
    JS_ThrowTypeError(pCtx, "aeronet: only http and https URLs can be fetched, not '%.*s'",
                      static_cast<int>(url.size()), url.data());
    return false;
  }
  if (!session.allows(url)) {
    JS_ThrowTypeError(pCtx, "Failed to fetch '%.*s': its origin is not in WebClientConfig::allowedOrigins",
                      static_cast<int>(url.size()), url.data());
    return false;
  }
  if (mode == RequestMode::NoCors && !IsCorsSafelistedMethod(method)) {
    JS_ThrowTypeError(pCtx, "aeronet: the method '%.*s' is not allowed in the no-cors mode",
                      static_cast<int>(methodName.size()), methodName.data());
    return false;
  }
  if (mode == RequestMode::SameOrigin && crossOrigin) {
    JS_ThrowTypeError(pCtx, "Failed to fetch '%.*s': its origin is not that of the document in the same-origin mode",
                      static_cast<int>(url.size()), url.data());
    return false;
  }
  // Refused by the Request constructor, dropped by XMLHttpRequest.send(), unless a page script replaced what the
  // prelude reads the method from.
  if (hasBody && (method == http::Method::GET || method == http::Method::HEAD)) {
    JS_ThrowTypeError(pCtx, "aeronet: a %.*s request has no body", static_cast<int>(methodName.size()),
                      methodName.data());
    return false;
  }
  return true;
}

// Adds to 'request' the headers of 'lines' that a script can set, with an Accept by default, and their CORS-unsafe
// names to its corsHeaders. The Content-Type is set to 'contentType' instead, for the body. Returns false, with a
// TypeError thrown, for an invalid header, or an unsafe one in the no-cors mode.
bool PopulateRequestHeaders(JSContext* pCtx, std::string_view lines, bool hasBody, RequestQueue::Request& request,
                            std::string_view& contentType) {
  bool accept = false;
  std::string_view name;
  std::string_view value;
  HeaderLines headers(lines);
  while (headers.next(name, value)) {
    if (!http::IsValidLowerCaseHeaderName(name) || !http::IsValidHeaderValue(value)) {
      JS_ThrowTypeError(pCtx, "aeronet: invalid header '%.*s: %.*s'", static_cast<int>(name.size()), name.data(),
                        static_cast<int>(value.size()), value.data());
      return false;
    }

    const LowerAsciiKey key(name);
    if (IsForbiddenRequestHeader(key, value)) {
      continue;  // set by the browser: ignored, as by the Headers of a request
    }

    // The values of a name are combined, each within 128 bytes when safelisted: the total of the safelisted values
    // stays below 1024 bytes (Fetch "CORS-unsafe request-header names").
    if (!IsCorsSafelistedRequestHeader(key, value)) {
      request.corsHeaders.append(request.corsHeaders.empty() ? std::string_view{} : std::string_view(","));
      request.corsHeaders.append(name);
    }

    accept = accept || key == http::Accept;

    if (key == http::ContentType) {
      if (hasBody && !IsValidContentType(value)) {
        JS_ThrowTypeError(pCtx, "aeronet: unsupported Content-Type '%.*s'", static_cast<int>(value.size()),
                          value.data());
        return false;
      }
      contentType = value;
    } else {
      request.http.header(key, value);
    }
  }
  if (request.mode == RequestMode::NoCors && !request.corsHeaders.empty()) {
    JS_ThrowTypeError(pCtx, "aeronet: a no-cors request only takes CORS-safelisted headers, not '%.*s'",
                      static_cast<int>(request.corsHeaders.size()), request.corsHeaders.data());
    return false;
  }
  if (!accept) {
    request.http.header(http::Accept, "*/*");
  }
  return true;
}

// The request of the arguments of request() or requestSync(), given to use(page, request, callback) whose result is
// returned. JS_EXCEPTION, with a TypeError thrown, for a request that fetch() refuses (see ValidateRequestPolicy() and
// PopulateRequestHeaders()).
JSValue MakeRequest(JSContext* pCtx, JSValueConst* argv, RequestUse use, JSValueConst callback) {
  const JsString methodArg(pCtx, argv[kMethod]);
  if (methodArg.failed()) {
    return JS_EXCEPTION;
  }
  const JsString urlArg(pCtx, argv[kUrl]);
  if (urlArg.failed()) {
    return JS_EXCEPTION;
  }
  const JsString lines(pCtx, argv[kHeaders]);
  if (lines.failed()) {
    return JS_EXCEPTION;
  }
  if (IsPrefetch(lines.view())) {
    // Refused at once, without counting in WebClientConfig::maxRequests: a page prefetches its visible links, here all
    // of them (see IntersectionObserver), and their responses would fill the memory of its scripts for nothing.
    return JS_ThrowTypeError(pCtx, "aeronet: prefetches are not sent");
  }
  const BodyBytes bodyBytes(pCtx, argv[kBody]);  // runs no script
  if (bodyBytes.failed()) {
    return JS_EXCEPTION;
  }
  const int32_t mode = EnumArgument(pCtx, argv[kMode], kRequestModes);
  if (mode < 0) {
    return JS_EXCEPTION;
  }
  const int32_t credentials = EnumArgument(pCtx, argv[kCredentials], kRequestCredentials);
  if (credentials < 0) {
    return JS_EXCEPTION;
  }

  Page& page = Page::Of(pCtx);
  // In the buffer of the URL resolver, until the next resolution: none before the request copies it. Absolute, as
  // resolved by the prelude (Request, XMLHttpRequest.open()).
  const std::string_view url = WithoutFragment(page.resolveUrl(urlArg.view()));
  const std::string_view origin = page.origin();
  const bool crossOrigin = !IsOfOrigin(url, origin);
  const http::Method method = http::ParseMethodStr(methodArg.view());
  const auto requestMode = static_cast<RequestMode>(mode);
  const std::string_view body = bodyBytes.view();
  if (!ValidateRequestPolicy(pCtx, page.session(), method, methodArg.view(), url, requestMode, crossOrigin,
                             !body.empty())) {
    return JS_EXCEPTION;
  }

  const std::string_view referrer = ReferrerOf(page.url(), origin, url);
  // The lines become headers of about their size, with room for Accept, Origin, Referer and the body headers: no
  // reallocation of the request.
  const std::size_t capacity = lines.view().size() + referrer.size() + origin.size() + kExtraHeadersSize + body.size();
  RequestQueue::Request request{
      page.session().http.makeRequest(capacity, method, url),
      {},
      JS_UNDEFINED,
      kRequestMemory + url.size() + capacity,
      requestMode,
      static_cast<RequestCredentials>(credentials),
      crossOrigin,
      false,
  };

  std::string_view contentType;
  if (!PopulateRequestHeaders(pCtx, lines.view(), !body.empty(), request, contentType)) {
    return JS_EXCEPTION;
  }
  AddOriginAndReferer(request.http, SendsOrigin(requestMode, crossOrigin, method), origin, referrer);
  if (!body.empty()) {
    request.http.body(body, contentType.empty() ? http::ContentTypeApplicationOctetStream : contentType);
  }
  return use(page, std::move(request), callback);
}

// Why the HTTP client returned the last response of a redirect chain.
enum class RedirectStatus : uint8_t {
  Final,      // not stopped by OnRedirect(): the response of the request
  Preflight,  // stopped before a URL that needs a preflight: the chain continues after it
  Refused,    // stopped by a network error
};

// The state of the redirect chain of a request of a script while it is sent (Fetch "HTTP-redirect fetch").
struct RedirectChain {
  // The origin of the request for the CORS protocol: that of the document, "null" once tainted.
  [[nodiscard]] std::string_view requestOrigin() const noexcept {
    return taintedOrigin ? std::string_view("null") : pPage->origin();
  }

  // Stops the chain with the network error of reason 'pReason'. Returns false, for OnRedirect().
  bool refuse(const char* pReason) noexcept {
    status = RedirectStatus::Refused;
    error = pReason;
    return false;
  }

  Page* pPage;
  RequestQueue::Request* pRequest;
  const char* error{};  // when Refused
  uint32_t redirects{};
  // The address space of the server of the last response (PageRequestContext::pAddressSpace), that of the document
  // before the first one: the requests that continue the chain reach only this address space and the more public ones,
  // as the redirects that the HTTP client follows (unless WebClientConfig::allowLessPublicRedirects).
  AddressSpace serverAddressSpace;
  RedirectStatus status;
  bool crossOriginUrl;   // the current URL is of another origin than the document
  bool crossSite{};      // a redirect changed the site
  bool taintedOrigin{};  // redirected from another origin to a third one: its Origin is "null"
};

// Removes from 'corsHeaders' (names separated by ',') those that a redirect removed from 'http': Authorization for
// another origin, and Content-Type with the body.
void RemoveDroppedCorsHeaders(const HttpRequest& http, RawChars32& corsHeaders) noexcept {
  std::string_view names = corsHeaders;
  char* pEnd = corsHeaders.data();
  while (!names.empty()) {
    const std::size_t comma = names.find(',');
    const std::string_view name = names.substr(0, comma);
    names.remove_prefix(comma == std::string_view::npos ? names.size() : comma + 1U);
    if ((name == http::Authorization || name == http::ContentType) && !http.hasHeader(LowerAsciiKey(name))) {
      continue;
    }
    if (pEnd != corsHeaders.data()) {
      *pEnd++ = ',';
    }
    std::memmove(pEnd, name.data(), name.size());  // moved towards the front, over the removed names
    pEnd += name.size();
  }
  corsHeaders.setEnd(pEnd);
}

// The rules of the Fetch Standard for a redirect of a request of a script (see PageRequestContext::RedirectHook), with
// its RedirectChain as 'pData': the redirect response of another origin needs the consent of its server, the
// same-origin mode fails for another origin, the Origin becomes "null" after a redirect from another origin to a third
// one, the Referer follows the new URL, and a request that needs a preflight at its new URL stops for it.
bool OnRedirect(void* pData, HttpRequest& req, const HttpResponse& redirect, HttpRequest::RedirectOutcome outcome) {
  RedirectChain& chain = *static_cast<RedirectChain*>(pData);
  Page& page = *chain.pPage;
  RequestQueue::Request& request = *chain.pRequest;
  const std::string_view origin = page.origin();

  // The HTTP client bounds the redirects of each call of requestUpdating(): those of a chain continued after a
  // preflight count all together.
  if (++chain.redirects > page.session().config.http.maxRedirects) {
    return chain.refuse("too many redirects");
  }
  request.redirected = true;

  if (request.mode == RequestMode::Cors && request.crossOrigin &&
      !CorsCheck(redirect, chain.requestOrigin(), request.credentials == RequestCredentials::Include)) {
    return chain.refuse("the redirect of another origin does not allow the document to follow it (CORS)");
  }

  // Valid until the next resolution.
  const std::string_view url = RequestUrl(page.urlResolver(), req, {});
  if (!AllowsRedirect(page.session(), req, url)) {
    return chain.refuse("redirected to an origin that is not in WebClientConfig::allowedOrigins");
  }
  const bool crossOriginUrl = !IsOfOrigin(url, origin);
  if (crossOriginUrl && request.mode == RequestMode::SameOrigin) {
    return chain.refuse("redirected to another origin in the same-origin mode");
  }

  chain.taintedOrigin =
      chain.taintedOrigin || (outcome != HttpRequest::RedirectOutcome::SameOrigin && chain.crossOriginUrl);
  chain.crossSite = chain.crossSite || outcome == HttpRequest::RedirectOutcome::CrossSite;
  chain.crossOriginUrl = crossOriginUrl;
  request.crossOrigin = request.crossOrigin || crossOriginUrl;
  req.headerRemoveLine("origin").headerRemoveLine("referer");
  AddOriginAndReferer(req, SendsOrigin(request.mode, request.crossOrigin, req.method()), chain.requestOrigin(),
                      ReferrerOf(page.url(), origin, url));
  RemoveDroppedCorsHeaders(req, request.corsHeaders);
  if (NeedsPreflight(request)) {
    chain.status = RedirectStatus::Preflight;
    return false;
  }
  return true;
}

// A preflight is never redirected (Fetch "CORS-preflight fetch"): its redirect fails it, as not a success.
bool StopAtRedirect(void* /*pData*/, HttpRequest& /*req*/, const HttpResponse& /*redirect*/,
                    HttpRequest::RedirectOutcome /*outcome*/) noexcept {
  return false;
}

// Sends the CORS preflight of 'request' of 'page' to its current URL, with the Origin 'origin', to a server of
// 'addressSpace' or of a more public one. Returns whether its response allows the request.
bool Preflight(Page& page, const RequestQueue::Request& request, std::string_view origin, AddressSpace addressSpace) {
  WebSession& session = page.session();
  const http::Method method = request.http.method();
  const std::string_view methodName = http::MethodToStr(method);

  // The URL of the request, not sent yet, in the buffer of the URL resolver: copied at once by the preflight.
  HttpRequest preflight =
      session.http
          .makeRequest(origin.size() + methodName.size() + request.corsHeaders.size() + kExtraHeadersSize,
                       http::Method::OPTIONS, RequestUrl(page.urlResolver(), request.http, {}))
          .header(http::Accept, "*/*")
          .headerAddLine("origin", origin)
          .headerAddLine("access-control-request-method", methodName);
  if (!request.corsHeaders.empty()) {
    preflight.headerAddLine("access-control-request-headers", request.corsHeaders);
  }

  const PageRequestContext context{
      .documentUrl = page.url(),
      .onRedirect = &StopAtRedirect,
      .credentials = RequestCredentials::Omit,
      .addressSpace = addressSpace,
  };
  const HttpClientResult allowed = session.http.requestUpdating(preflight, context);
  return allowed && PreflightAllows(*allowed, origin, request.credentials == RequestCredentials::Include, method,
                                    request.corsHeaders);
}

// The reason of the network error of 'response', the final response of the request of 'chain', null when the document
// can have it: a redirect that was not followed, or a response of another origin refused by the CORS check.
const char* ValidateFinalResponse(const RedirectChain& chain, const HttpResponse& response) noexcept {
  const RequestQueue::Request& request = *chain.pRequest;
  // A redirect that the HTTP client did not follow: beyond its maxRedirects, or from https to http.
  if (chain.pPage->session().config.http.followRedirects && IsRedirectStatus(response.status()) &&
      !response.headerValueOrEmpty(http::Location).empty()) {
    return "the redirect was not followed (too many redirects, or from https to http)";
  }
  // The same-origin mode fails before a request to another origin (ValidateRequestPolicy() and OnRedirect()).
  assert(!request.crossOrigin || request.mode != RequestMode::SameOrigin);
  if (request.crossOrigin && request.mode == RequestMode::Cors &&
      !CorsCheck(response, chain.requestOrigin(), request.credentials == RequestCredentials::Include)) {
    return "the response of another origin does not allow the document to read it (CORS)";
  }
  return nullptr;
}

// The response of the scripts for 'response', the final response of 'request' sent by 'page' (see Fetch()): [status,
// statusText, url, redirected, type, headers (names and values in turn), body (ArrayBuffer)]. JS_EXCEPTION on memory
// exhaustion.
JSValue ResponseRecord(Page& page, const RequestQueue::Request& request, const HttpResponse& response) {
  JSContext* pCtx = page.context();
  if (request.crossOrigin && request.mode == RequestMode::NoCors) {
    // An opaque response: nothing of it is readable.
    JsArray record(pCtx);
    record.append({
        JS_NewInt32(pCtx, 0),
        NewString(pCtx, {}),
        NewString(pCtx, {}),
        JS_FALSE,
        NewString(pCtx, "opaque"),
        JS_NewArray(pCtx),
        NewArrayBuffer(pCtx, {}),
    });
    return record.release();
  }

  // On memory exhaustion, the next values are still created, and freed: an error path, the record is small.
  const bool credentials = request.credentials == RequestCredentials::Include;
  JsArray headers(pCtx);
  const std::string_view exposeHeaders = response.headerValueOrEmpty("access-control-expose-headers");
  for (const auto& [name, value] : response.headers()) {
    if (request.crossOrigin ? !IsExposedResponseHeader(name, exposeHeaders, credentials)
                            : IsForbiddenResponseHeader(name)) {
      continue;  // not readable by the document
    }
    headers.append({NewString(pCtx, name), NewString(pCtx, value)});
  }
  JsArray record(pCtx);
  // The final URL, after the redirects, is valid until the next resolution: copied at once.
  record.append({
      JS_NewInt32(pCtx, response.status()),
      NewString(pCtx, response.reason()),
      NewString(pCtx, RequestUrl(page.urlResolver(), request.http, {})),
      JS_NewBool(pCtx, request.redirected),
      NewString(pCtx, request.crossOrigin ? "cors" : "basic"),
      headers.release(),
      NewArrayBuffer(pCtx, response.bodyInMemory()),
  });
  return record.release();
}

// Sends 'request' of 'page' (see Fetch()). Returns its response record (see ResponseRecord()), JS_NULL for a network
// error with its reason in 'error'.
JSValue Send(Page& page, RequestQueue::Request& request, const char*& error) {
  const FetchResult result = Fetch(page, request);
  if (!result) {
    error = result.error();
    return JS_NULL;
  }
  return ResponseRecord(page, request, *result);
}

JSValue Queue(Page& page, RequestQueue::Request&& request, JSValueConst callback) {
  if (!page.requests().admit(page.session().config.maxRequests)) {
    return JS_ThrowTypeError(page.context(),
                             "aeronet: the scripts of the document exceed WebClientConfig::maxRequests");
  }
  const int32_t id = page.requests().add(std::move(request), callback);
  return id == 0 ? JS_ThrowOutOfMemory(page.context()) : JS_NewInt32(page.context(), id);
}

JSValue SendNow(Page& page, RequestQueue::Request&& request, JSValueConst /*callback*/) {
  if (!page.requests().admit(page.session().config.maxRequests)) {
    return JS_ThrowDOMException(page.context(), "NetworkError",
                                "aeronet: the scripts of the document exceed WebClientConfig::maxRequests");
  }
  const char* error = nullptr;
  const JSValue record = Send(page, request, error);
  return JS_IsNull(record) ? JS_ThrowDOMException(page.context(), "NetworkError", "%s", error) : record;
}

// request(method, url, headers, body, mode, credentials, callback): queues the request, whose callback receives the
// response record, or null and the reason of a network error. Returns its id, for cancelRequest().
JSValue Request(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc > kRequestArgCount);
  return MakeRequest(pCtx, argv, &Queue, argv[kCallback]);
}

// requestSync(method, url, headers, body, mode, credentials): sends the request at once (synchronous
// XMLHttpRequest) and returns its response record. Throws a NetworkError for a network error.
JSValue RequestSync(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc >= kRequestArgCount);
  return MakeRequest(pCtx, argv, &SendNow, JS_UNDEFINED);
}

// cancelRequest(id): drops the request 'id' if not sent yet.
JSValue CancelRequest(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 1);
  Page::Of(pCtx).requests().cancel(IdArgument(argv[0]));
  return JS_UNDEFINED;
}

// decode(bytes, contentType): the text of 'bytes' (a non-empty Uint8Array), decoded from the encoding of its byte order
// mark, else of the charset of 'contentType', else UTF-8, invalid sequences replaced by U+FFFD (XMLHttpRequest).
JSValue Decode(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 2);
  const JsString contentType(pCtx, argv[1]);
  std::string_view bytes;
  if (contentType.failed() || !Uint8ArrayView(pCtx, argv[0], bytes)) {
    return JS_EXCEPTION;
  }
  return NewString(pCtx, DecodeScript(bytes, contentType.view(), {}, {}, Page::Of(pCtx).textBuffer()));
}

// decodeUtf8(bytes, fatal): the text of 'bytes' (a non-empty Uint8Array) decoded as UTF-8, a byte order mark included,
// invalid sequences replaced by U+FFFD, or null for one when 'fatal' is true (TextDecoder, the bodies of fetch()).
JSValue DecodeUtf8Bytes(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 2);
  std::string_view bytes;
  if (!Uint8ArrayView(pCtx, argv[0], bytes)) {
    return JS_EXCEPTION;
  }
  RawChars& buffer = Page::Of(pCtx).textBuffer();
  const std::string_view text = DecodeUtf8(bytes, buffer);
  // DecodeUtf8() returns 'bytes' itself exactly when they are valid.
  if (text.data() != bytes.data() && JS_ToBool(pCtx, argv[1]) != 0) {
    return JS_NULL;
  }
  return NewString(pCtx, text);
}

// parseJson(text): JSON.parse(text), without a reviver, for Response.json() and the json responses of XMLHttpRequest.
// JSON.parse() keeps the string it parses when its UTF-8 cannot be allocated, up to QuickJS-ng 0.18 (see
// StringToUtf8()): the string would outlive the page.
JSValue ParseJson(JSContext* pCtx, JSValueConst /*self*/, int argc, JSValueConst* argv) {
  const JsArgument text(pCtx, argc, argv, 0);
  if (text.failed()) {
    return JS_EXCEPTION;
  }
  return JS_ParseJSON(pCtx, text.view().data(), text.view().size(), "<input>");
}

// encodeUtf8(text): a Uint8Array of the UTF-8 of 'text', lone surrogates replaced by U+FFFD.
JSValue EncodeUtf8(JSContext* pCtx, JSValueConst /*self*/, int argc, JSValueConst* argv) {
  const JsArgument text(pCtx, argc, argv, 0);
  if (text.failed()) {
    return JS_EXCEPTION;
  }
  return JS_NewUint8ArrayCopy(pCtx, reinterpret_cast<const uint8_t*>(text.view().data()), text.view().size());
}

// parseUrl(input, base): the serialization of the URL parsed from 'input' against 'base' (null for none), '' when it
// is not a valid URL.
JSValue ParseUrl(JSContext* pCtx, JSValueConst /*self*/, [[maybe_unused]] int argc, JSValueConst* argv) {
  assert(argc == 2);
  const JsString input(pCtx, argv[0]);
  if (input.failed()) {
    return JS_EXCEPTION;
  }

  if (JS_IsNull(argv[1])) {
    return NewString(pCtx, Page::Of(pCtx).urlResolver().resolve({}, input.view()));
  }

  const JsString base(pCtx, argv[1]);
  if (base.failed()) {
    return JS_EXCEPTION;
  }

  // An invalid base fails the parsing, as does an empty one ("" is not a URL).
  if (base.view().empty()) {
    return NewString(pCtx, {});
  }

  return NewString(pCtx, Page::Of(pCtx).urlResolver().resolve(base.view(), input.view()));
}

const JSCFunctionListEntry kNetworkNatives[]{
    JS_CFUNC_DEF("request", kRequestArgCount + 1, &JsMethod<Request>),
    JS_CFUNC_DEF("requestSync", kRequestArgCount, &JsMethod<RequestSync>),
    JS_CFUNC_DEF("cancelRequest", 1, &JsMethod<CancelRequest>),
    JS_CFUNC_DEF("decode", 2, &JsMethod<Decode>),
    JS_CFUNC_DEF("decodeUtf8", 2, &JsMethod<DecodeUtf8Bytes>),
    JS_CFUNC_DEF("encodeUtf8", 1, &JsMethod<EncodeUtf8>),
    JS_CFUNC_DEF("parseJson", 1, &JsMethod<ParseJson>),
    JS_CFUNC_DEF("parseUrl", 2, &JsMethod<ParseUrl>),
};

}  // namespace

bool InstallNetwork(JSContext* pCtx, JSValueConst natives) noexcept {
  return SetFunctions(pCtx, natives, kNetworkNatives);
}

RequestQueue::Request ScriptRequest(Page& page, std::string_view url, RequestMode mode, RequestCredentials credentials,
                                    std::string_view referrerUrl) {
  const std::string_view origin = page.origin();
  const std::string_view referrer = ReferrerOf(referrerUrl, OriginOf(referrerUrl), url);
  const bool crossOrigin = !IsOfOrigin(url, origin);
  // With room for its headers: no reallocation.
  RequestQueue::Request request{
      page.session().http.makeRequest(referrer.size() + origin.size() + kExtraHeadersSize, http::Method::GET, url),
      {},
      JS_UNDEFINED,
      0,
      mode,
      credentials,
      crossOrigin,
      false,
  };
  request.http.header(http::Accept, "*/*");
  AddOriginAndReferer(request.http, SendsOrigin(mode, crossOrigin, http::Method::GET), origin, referrer);
  return request;
}

FetchResult Fetch(Page& page, RequestQueue::Request& request) {
  WebSession& session = page.session();
  RedirectChain chain{
      .pPage = &page,
      .pRequest = &request,
      .serverAddressSpace = page.addressSpace(),
      .status = NeedsPreflight(request) ? RedirectStatus::Preflight : RedirectStatus::Final,
      .crossOriginUrl = request.crossOrigin,
  };
  for (;;) {
    // A chain continued after a preflight keeps the rule of the redirects, for that preflight too (see
    // RedirectChain::serverAddressSpace). The HTTP client only reached servers at least as public as the document.
    assert(chain.serverAddressSpace >= page.addressSpace());
    const AddressSpace addressSpace =
        session.config.allowLessPublicRedirects ? page.addressSpace() : chain.serverAddressSpace;
    if (chain.status == RedirectStatus::Preflight) {
      if (!Preflight(page, request, chain.requestOrigin(), addressSpace)) {
        return std::unexpected("the CORS preflight of the request to another origin failed");
      }
      chain.status = RedirectStatus::Final;
    }
    const PageRequestContext context{
        .documentUrl = page.url(),
        .pAddressSpace = &chain.serverAddressSpace,
        .onRedirect = &OnRedirect,
        .pRedirectData = &chain,
        .credentials = request.credentials,
        .addressSpace = addressSpace,
        .allowLessPublicRedirects = session.config.allowLessPublicRedirects,
        .crossSiteChain = chain.crossSite,
        .crossOriginChain = request.crossOrigin,
    };
    HttpClientResult result = session.http.requestUpdating(request.http, context);
    if (!result) {
      log::debug("[js {}] request {}{} failed: {}", page.url(), request.http.originKey(), request.http.target(),
                 ErrcToStr(result.error()));
      return std::unexpected("Failed to fetch");
    }
    if (chain.status == RedirectStatus::Refused) {
      return std::unexpected(chain.error);
    }
    if (chain.status == RedirectStatus::Final) {
      log::debug("[js {}] request {} {}{}: {}", page.url(), http::MethodToStr(request.http.method()),
                 request.http.originKey(), request.http.target(), result->status());
      if (const char* error = ValidateFinalResponse(chain, *result); error != nullptr) {
        return std::unexpected(error);
      }
      return std::move(*result);
    }
  }
}

bool RunNextRequest(Page& page) {
  JSContext* pCtx = page.context();
  RequestQueue::Request request = page.requests().takeNext();
  const JsValue callback(pCtx, request.callback);
  const char* error = nullptr;

  JsValue record(pCtx, Send(page, request, error));
  if (JS_IsException(record.get())) {
    // The JavaScript heap cannot hold the response: a network error for the script. Its callback runs, so that the
    // prelude forgets the request.
    JS_FreeValue(pCtx, JS_GetException(pCtx));
    record = JsValue(pCtx, JS_NULL);
    error = "the response does not fit in the memory of the scripts (WebClientConfig::maxScriptMemory)";
  }

  JsValue reason;
  JSValueConst args[]{record.get(), JS_UNDEFINED};

  if (JS_IsNull(record.get())) {
    reason = JsValue(pCtx, JS_NewString(pCtx, error));
    if (JS_IsException(reason.get())) {
      return false;
    }
    args[1] = reason.get();
  }

  const JsValue result(pCtx, JS_Call(pCtx, callback.get(), JS_UNDEFINED, 2, args));
  return !JS_IsException(result.get());
}

}  // namespace aeronet::internal
