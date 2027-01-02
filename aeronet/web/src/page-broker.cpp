// The requests of the pages over the HTTP client of their session, with the rules of the Fetch Standard (CORS,
// credentials, Referer), and their cookies.

#include "page-broker.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/address-space.hpp"
#include "aeronet/client-connection.hpp"
#include "aeronet/cookie-jar.hpp"
#include "aeronet/format-lite.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/internal/response-streamer.hpp"
#include "aeronet/internal/web-session.hpp"
#include "aeronet/log.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-equal-ignore-case.hpp"
#include "cors.hpp"
#include "html-node-ops.hpp"
#include "page-request.hpp"
#include "web-url.hpp"

namespace aeronet::internal {

namespace {

// The size of the headers that aeronet adds to a request, besides their values: Accept, Origin, Referer, Content-Type
// and Content-Length, or those of a preflight.
constexpr std::size_t kExtraHeadersSize = 160;

// The largest body copied to be written in one piece with its head, as HttpClient::post() does.
constexpr std::size_t kMaxCopiedBodySize = std::size_t{16} << 10U;

// Adds to 'http' its Origin 'origin' and its Referer 'referrer' (unless empty). An Origin is sent (Fetch "HTTP-network-
// or-cache fetch") with the response tainting 'cors' ('crossOrigin', its URL or one of its redirects of another origin,
// in the cors mode), or with a method other than GET and HEAD.
void AddOriginAndReferer(HttpRequest& http, RequestMode mode, bool crossOrigin, std::string_view origin,
                         std::string_view referrer) {
  const http::Method method = http.method();
  if ((crossOrigin && mode == RequestMode::Cors) || (method != http::Method::GET && method != http::Method::HEAD)) {
    http.headerAddLine("origin", origin);
  }
  if (!referrer.empty()) {
    http.headerAddLine("referer", referrer);
  }
}

// Why the HTTP client returned the last response of a redirect chain.
enum class ChainStatus : uint8_t {
  Final,      // not stopped by OnRedirect(): the response of the request
  Preflight,  // stopped before a URL that needs a preflight: the chain continues after it
  Refused,    // stopped by a network error
};

// A request while it is sent, with the redirects that it follows (Fetch "HTTP-redirect fetch").
struct RedirectChain {
  // The origin of the request for the CORS protocol: that of the document, "null" once tainted.
  [[nodiscard]] std::string_view requestOrigin() const noexcept {
    return taintedOrigin ? std::string_view("null") : broker.documentUrl().origin();
  }

  [[nodiscard]] std::string_view currentUrl() const noexcept {
    return redirectedUrl.empty() ? request.url : std::string_view(redirectedUrl);
  }

  [[nodiscard]] std::string_view referrer(std::string_view url) const noexcept {
    return ReferrerOf(request.referrerUrl, OriginOf(request.referrerUrl), url);
  }

  // Whether a CORS preflight is needed at the current URL (Fetch "main fetch"): in the cors mode, to another origin or
  // redirected through one, with a method or headers that a form could not send.
  [[nodiscard]] bool needsPreflight() const noexcept {
    return request.mode == RequestMode::Cors && crossOrigin &&
           (!IsCorsSafelistedMethod(http.method()) || !corsUnsafeNames.empty());
  }

  // Fetch "CORS check" of 'response'. Passed when it does not apply: to the responses of the origin of the document,
  // and out of the cors mode.
  [[nodiscard]] bool corsCheck(const HttpResponse& response) const noexcept {
    return !crossOrigin || request.mode != RequestMode::Cors ||
           CorsCheck(response, requestOrigin(), request.credentials == RequestCredentials::Include);
  }

  // Stops the chain with the network error of reason 'pReason'. Returns false, for OnRedirect().
  bool refuse(const char* pReason) noexcept {
    status = ChainStatus::Refused;
    error = pReason;
    return false;
  }

  const WebSession& session;
  const PageBroker& broker;
  const PageRequest& request;
  HttpRequest http;            // at the current URL
  RawChars32 corsUnsafeNames;  // see HeadersSummary
  RawChars32 redirectedUrl;    // the current URL, empty before the first redirect
  const char* error{};         // when Refused
  uint32_t redirects{};
  // The address space of the server of the last response (PageRequestContext::pAddressSpace), that of the document
  // before the first one: the requests that continue the chain reach only this address space and the more public ones,
  // as the redirects that the HTTP client follows (unless WebClientConfig::allowLessPublicRedirects).
  AddressSpace serverAddressSpace;
  ChainStatus status{ChainStatus::Final};
  bool crossOrigin;      // the URL of the request, or that of one of its redirects, is of another origin
  bool crossOriginUrl;   // the current URL is of another origin
  bool crossSite{};      // a redirect changed the site
  bool taintedOrigin{};  // redirected from another origin to a third one: its Origin is "null"
};

// Removes from 'names' (separated by ',') those that a redirect removed from 'http': Authorization for another origin,
// and Content-Type with the body.
void RemoveDroppedNames(const HttpRequest& http, RawChars32& names) noexcept {
  std::string_view left = names;
  char* pEnd = names.data();
  while (!left.empty()) {
    const std::size_t comma = left.find(',');
    const std::string_view name = left.substr(0, comma);
    left.remove_prefix(comma == std::string_view::npos ? left.size() : comma + 1U);
    if ((name == http::Authorization || name == http::ContentType) && !http.hasHeader(LowerAsciiKey(name))) {
      continue;
    }
    if (pEnd != names.data()) {
      *pEnd++ = ',';
    }
    std::memmove(pEnd, name.data(), name.size());  // moved towards the front, over the removed names
    pEnd += name.size();
  }
  names.setEnd(pEnd);
}

// The rules of the Fetch Standard for a redirect (see PageRequestContext::RedirectHook), with its RedirectChain as
// 'pData': the redirect response of another origin needs the consent of its server, the same-origin mode fails for
// another origin, the Origin becomes "null" after a redirect from another origin to a third one, the Referer follows
// the new URL, and a request that needs a preflight at its new URL stops for it.
bool OnRedirect(void* pData, HttpRequest& req, const HttpResponse& redirect, HttpRequest::RedirectOutcome outcome) {
  RedirectChain& chain = *static_cast<RedirectChain*>(pData);
  const RequestMode mode = chain.request.mode;
  assert(&req == &chain.http);

  // The HTTP client bounds the redirects of each call of requestUpdating(): those of a chain continued after a
  // preflight count all together.
  if (++chain.redirects > chain.session.config.http.maxRedirects) {
    return chain.refuse("too many redirects");
  }
  if (!chain.corsCheck(redirect)) {
    return chain.refuse("the redirect of another origin does not allow the document to follow it (CORS)");
  }

  UrlResolver resolver;
  const std::string_view url = RequestUrl(resolver, req, {});
  if (!AllowsRedirect(chain.session, req, url)) {
    return chain.refuse("redirected to an origin that is not in WebClientConfig::allowedOrigins");
  }
  const bool crossOriginUrl = !chain.broker.documentUrl().isSameOrigin(url);
  if (crossOriginUrl && mode == RequestMode::SameOrigin) {
    return chain.refuse("redirected to another origin in the same-origin mode");
  }

  chain.redirectedUrl.assign(url);
  chain.taintedOrigin =
      chain.taintedOrigin || (outcome != HttpRequest::RedirectOutcome::SameOrigin && chain.crossOriginUrl);
  chain.crossSite = chain.crossSite || outcome == HttpRequest::RedirectOutcome::CrossSite;
  chain.crossOriginUrl = crossOriginUrl;
  chain.crossOrigin = chain.crossOrigin || crossOriginUrl;
  req.headerRemoveLine("origin").headerRemoveLine("referer");
  AddOriginAndReferer(req, mode, chain.crossOrigin, chain.requestOrigin(), chain.referrer(url));
  RemoveDroppedNames(req, chain.corsUnsafeNames);
  if (chain.needsPreflight()) {
    chain.status = ChainStatus::Preflight;
    return false;
  }
  return true;
}

// A preflight is never redirected (Fetch "CORS-preflight fetch"): its redirect fails it, as not a success.
bool StopAtRedirect(void* /*pData*/, HttpRequest& /*req*/, const HttpResponse& /*redirect*/,
                    HttpRequest::RedirectOutcome /*outcome*/) noexcept {
  return false;
}

// Sends the CORS preflight of 'chain' to its current URL, to a server of 'addressSpace' or of a more public one.
// Returns whether its response allows the request.
bool Preflight(HttpClient& client, const RedirectChain& chain, AddressSpace addressSpace) {
  const http::Method method = chain.http.method();
  const std::string_view methodName = http::MethodToStr(method);
  const std::string_view origin = chain.requestOrigin();
  const std::string_view unsafeNames = chain.corsUnsafeNames;

  HttpRequest preflight = client
                              .makeRequest(origin.size() + methodName.size() + unsafeNames.size() + kExtraHeadersSize,
                                           http::Method::OPTIONS, chain.currentUrl())
                              .header(http::Accept, "*/*")
                              .headerAddLine("origin", origin)
                              .headerAddLine("access-control-request-method", methodName);
  if (!unsafeNames.empty()) {
    preflight.headerAddLine("access-control-request-headers", unsafeNames);
  }

  const PageRequestContext context{
      .documentUrl = chain.broker.documentUrl().view(),
      .onRedirect = &StopAtRedirect,
      .credentials = RequestCredentials::Omit,
      .addressSpace = addressSpace,
  };
  const HttpClientResult allowed = client.requestUpdating(preflight, context);
  return allowed && PreflightAllows(*allowed, origin, chain.request.credentials == RequestCredentials::Include, method,
                                    unsafeNames);
}

// The reason of the network error of 'response', the final response of 'chain', null when the page can have it: a
// redirect that was not followed, or a response of another origin refused by the CORS check.
const char* ValidateFinalResponse(const RedirectChain& chain, const HttpResponse& response) noexcept {
  // A redirect that the HTTP client did not follow: beyond its maxRedirects, or from https to http.
  if (chain.session.config.http.followRedirects && IsRedirectStatus(response.status()) &&
      !response.headerValueOrEmpty(http::Location).empty()) {
    return "the redirect was not followed (too many redirects, or from https to http)";
  }
  // The same-origin mode fails before a request to another origin (PageBroker::refusal() and OnRedirect()).
  assert(!chain.crossOrigin || chain.request.mode != RequestMode::SameOrigin);
  if (!chain.corsCheck(response)) {
    return "the response of another origin does not allow the document to read it (CORS)";
  }
  return nullptr;
}

// The response of 'chain' for its page, from its final HTTP response.
PageResponse MakePageResponse(RedirectChain& chain, HttpResponse&& response) {
  using Type = PageResponse::Type;
  const PageRequest& request = chain.request;
  Type type = Type::Basic;
  if (chain.crossOrigin) {
    type = request.mode == RequestMode::NoCors ? Type::Opaque : Type::Cors;
  }
  if (type == Type::Opaque && request.destination == PageRequest::Destination::Fetch) {
    return {type, false, HttpResponse(), {}};  // nothing of it is readable
  }
  return {type, request.credentials == RequestCredentials::Include, std::move(response),
          std::move(chain.redirectedUrl)};
}

}  // namespace

std::string_view RequestUrl(UrlResolver& resolver, const HttpRequest& request, std::string_view fragment) {
  const std::string_view target = request.target();
  assert(!target.contains('#'));  // the HTTP client strips the fragments, of the redirects too
  if (target.starts_with('/')) {  // origin-form, "/" for an empty path
    return resolver.resolve({}, {request.scheme(), "://", request.hostHeaderValue(), target, fragment});
  }
  return resolver.resolve({}, {target, fragment});  // absolute-form, sent to a forward proxy
}

bool AllowsRedirect(const WebSession& session, const HttpRequest& req, std::string_view url) noexcept {
  if (session.config.allowedOrigins.empty()) {
    return true;
  }
  std::string_view host = SplitUrl(url).hostname;
  if (host.starts_with('[')) {
    host = host.substr(1, host.size() - 2U);
  }
  return CaseInsensitiveEqual(req.host(), host) && session.allows(url);
}

std::string PageBroker::refusal(const PageRequest& request) const {
  const http::Method method = request.method;
  const std::string_view url = request.url;
  if (method == http::Method::CONNECT || method == http::Method::TRACE) {
    return Format("aeronet: the HTTP method '{}' is not supported", http::MethodToStr(method));
  }
  if (!IsHttpUrl(url) || !HttpRequest::IsValidUrl(url)) {
    return Format("aeronet: only http and https URLs can be fetched, not '{}'", url);
  }
  if (!allows(url)) {
    return Format("Failed to fetch '{}': its origin is not in WebClientConfig::allowedOrigins", url);
  }
  if (request.mode == RequestMode::NoCors && !IsCorsSafelistedMethod(method)) {
    return Format("aeronet: the method '{}' is not allowed in the no-cors mode", http::MethodToStr(method));
  }
  if (request.mode == RequestMode::SameOrigin && !_url.isSameOrigin(url)) {
    return Format("Failed to fetch '{}': its origin is not that of the document in the same-origin mode", url);
  }
  if (!request.body.empty() && (method == http::Method::GET || method == http::Method::HEAD)) {
    return Format("aeronet: a {} request has no body", http::MethodToStr(method));
  }
  return HeadersRefusal(request);
}

PageFetchResult PageBroker::fetch(const PageRequest& request) {
  assert(refusal(request).empty());
  const std::string_view origin = _url.origin();
  const std::string_view referrer = ReferrerOf(request.referrerUrl, OriginOf(request.referrerUrl), request.url);
  const bool crossOrigin = !_url.isSameOrigin(request.url);
  const std::size_t copiedBodySize = request.body.size() > kMaxCopiedBodySize ? 0 : request.body.size();
  // The header lines become headers of about their size, with room for those added to them and for the body: no
  // reallocation of the request.
  const std::size_t capacity =
      request.headers.size() + referrer.size() + origin.size() + kExtraHeadersSize + copiedBodySize;
  RedirectChain chain{
      .session = _session,
      .broker = *this,
      .request = request,
      .http = _session.http.makeRequest(capacity, request.method, request.url),
      .corsUnsafeNames = {},
      .redirectedUrl = {},
      .serverAddressSpace = _addressSpace,
      .crossOrigin = crossOrigin,
      .crossOriginUrl = crossOrigin,
  };
  HeadersSummary headers = AddHeaders(request, chain.http);
  chain.corsUnsafeNames = std::move(headers.corsUnsafeNames);
  AddOriginAndReferer(chain.http, request.mode, crossOrigin, origin, referrer);
  if (copiedBodySize != 0) {
    chain.http.body(request.body, headers.contentType);
  } else if (!request.body.empty()) {
    chain.http.bodyStatic(request.body, headers.contentType);  // valid until this function returns
  }
  if (chain.needsPreflight()) {
    chain.status = ChainStatus::Preflight;
  }

  for (;;) {
    // A chain continued after a preflight keeps the rule of the redirects, for that preflight too (see
    // RedirectChain::serverAddressSpace). The HTTP client only reached servers at least as public as the document.
    assert(chain.serverAddressSpace >= _addressSpace);
    const AddressSpace addressSpace =
        _session.config.allowLessPublicRedirects ? _addressSpace : chain.serverAddressSpace;
    if (chain.status == ChainStatus::Preflight) {
      if (!Preflight(_session.http, chain, addressSpace)) {
        return std::unexpected("the CORS preflight of the request to another origin failed");
      }
      chain.status = ChainStatus::Final;
    }
    const PageRequestContext context{
        .documentUrl = _url.view(),
        .pAddressSpace = &chain.serverAddressSpace,
        .onRedirect = &OnRedirect,
        .pRedirectData = &chain,
        .credentials = request.credentials,
        .addressSpace = addressSpace,
        .allowLessPublicRedirects = _session.config.allowLessPublicRedirects,
        .crossSiteChain = chain.crossSite,
        .crossOriginChain = chain.crossOrigin,
    };
    HttpClientResult result = _session.http.requestUpdating(chain.http, context);
    if (!result) {
      log::debug("[js {}] request {} failed: {}", _url.view(), chain.currentUrl(), ErrcToStr(result.error()));
      return std::unexpected("Failed to fetch");
    }
    if (chain.status == ChainStatus::Refused) {
      return std::unexpected(chain.error);
    }
    if (chain.status == ChainStatus::Final) {
      log::debug("[js {}] request {} {}: {}", _url.view(), http::MethodToStr(chain.http.method()), chain.currentUrl(),
                 result->status());
      if (const char* error = ValidateFinalResponse(chain, *result); error != nullptr) {
        return std::unexpected(error);
      }
      return MakePageResponse(chain, std::move(*result));
    }
  }
}

std::string PageBroker::documentCookie() const { return _session.http.cookieJar().documentCookie(_url.view()); }

void PageBroker::setDocumentCookie(std::string_view cookie) {
  static_cast<void>(_session.http.cookieJar().setDocumentCookie(_url.view(), cookie));
}

}  // namespace aeronet::internal
