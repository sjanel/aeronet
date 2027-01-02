#include "aeronet/web-client.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "aeronet/address-space.hpp"
#include "aeronet/chrono-lite.hpp"
#include "aeronet/client-connection.hpp"
#include "aeronet/css-selector.hpp"
#include "aeronet/html-document.hpp"
#include "aeronet/http-client-error.hpp"
#include "aeronet/http-client.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-request.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/internal/web-session.hpp"
#include "aeronet/log.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/web-client-config.hpp"
#include "aeronet/web-page.hpp"
#include "html-node-ops.hpp"
#include "page-broker.hpp"
#include "page.hpp"
#include "web-url.hpp"

namespace aeronet {

namespace {

// The Accept header of the navigation requests of browsers.
constexpr std::string_view kDocumentAccept = "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8";

// The redirects of a document: followed to the origins that the session allows (see WebClientConfig::allowedOrigins).
struct RedirectFilter {
  // The PageRequestContext::RedirectHook of the request, with its RedirectFilter as 'pFilter'.
  static bool OnRedirect(void* pFilter, HttpRequest& req, const HttpResponse& /*redirect*/,
                         HttpRequest::RedirectOutcome /*outcome*/) {
    RedirectFilter& filter = *static_cast<RedirectFilter*>(pFilter);
    if (filter.session.config.allowedOrigins.empty()) {
      return true;
    }
    const std::string_view url = internal::RequestUrl(filter.resolver, req, {});
    filter.refused = !internal::AllowsRedirect(filter.session, req, url);
    if (filter.refused) {
      log::warn("Redirect to {} not followed: its origin is not in WebClientConfig::allowedOrigins", url);
    }
    return !filter.refused;
  }

  const internal::WebSession& session;
  internal::UrlResolver& resolver;
  bool refused{};  // the response is a redirect not followed: that of another origin
};

// Loads the document of 'url', requested by something of 'addressSpace' (see PageRequestContext::addressSpace).
std::expected<std::unique_ptr<internal::Page>, WebErrc> LoadPage(internal::WebSession& session,
                                                                 internal::UrlResolver& resolver, std::string_view url,
                                                                 AddressSpace addressSpace) {
  // A valid http URL that the HTTP client cannot request: with user info, port 0, a too long target...
  if (!HttpRequest::IsValidUrl(url)) {
    log::warn("Document {} not requested: the HTTP client does not support its URL", url);
    return std::unexpected(WebErrc::invalidUrl);
  }
  if (!session.allows(url)) {
    log::warn("Document {} not requested: its origin is not in WebClientConfig::allowedOrigins", url);
    return std::unexpected(WebErrc::originNotAllowed);
  }
  // With room for its Accept header: no reallocation.
  HttpRequest request = session.http.makeRequest(kDocumentAccept.size() + 16U, http::Method::GET, url)
                            .header(http::Accept, kDocumentAccept);
  // The fragment of the URL, never sent, then of the last redirect that has one (RFC 9110 §10.2.2), as browsers keep
  // it.
  const std::size_t hash = url.find('#');
  RawChars32 fragment(hash == std::string_view::npos ? std::string_view{} : url.substr(hash));
  AddressSpace serverAddressSpace = addressSpace;
  RedirectFilter filter{session, resolver};
  const PageRequestContext context{
      .pFragment = &fragment,
      .pAddressSpace = &serverAddressSpace,
      .onRedirect = &RedirectFilter::OnRedirect,
      .pRedirectData = &filter,
      .addressSpace = addressSpace,
      .allowLessPublicRedirects = session.config.allowLessPublicRedirects,
  };
  const HttpClientResult result = session.http.requestUpdating(request, context);
  if (!result) {
    log::warn("Request of the document {} failed: {}", url, ErrcToStr(result.error()));
    return std::unexpected(result.error() == HttpClientErrc::addressBlocked ? WebErrc::addressBlocked
                                                                            : WebErrc::requestFailed);
  }
  if (filter.refused) {
    return std::unexpected(WebErrc::originNotAllowed);
  }
  return std::make_unique<internal::Page>(session, internal::RequestUrl(resolver, request, fragment), result->status(),
                                          result->bodyInMemory(), result->headerValueOrEmpty(http::ContentType),
                                          serverAddressSpace);
}

// Whether 'origin' is an entry of WebClientConfig::allowedOrigins: an http or https origin that the HTTP client can
// request, as the URL parser serializes it, whose only '*' can be the first label of its host.
bool IsOriginPattern(internal::UrlResolver& resolver, std::string_view origin) {
  const std::string_view url = resolver.resolve({}, origin);
  if (!internal::IsHttpUrl(url) || !HttpRequest::IsValidUrl(url) || internal::OriginOf(url) != origin) {
    return false;
  }
  const std::size_t star = origin.rfind('*');
  return star == std::string_view::npos ||
         (star == origin.find("//") + 2U && star + 1U < origin.size() && origin[star + 1U] == '.');
}

WebClientConfig Validated(WebClientConfig config) {
  config.validate();
  return config;
}

// Throws std::logic_error if 'session' has pages: they point to it.
void CheckNoPages(const internal::WebSession& session) {
  if (session.livePages != 0) {
    throw std::logic_error("A WebClient cannot move, nor be assigned to, while it has pages (" +
                           std::to_string(session.livePages) + "): they point to it");
  }
}

internal::WebSession&& Movable(internal::WebSession& session) {
  CheckNoPages(session);
  return std::move(session);
}

}  // namespace

void WebClientConfig::validate() const {
  http.validate();
  if (maxScriptMemory == 0) {
    throw std::invalid_argument("WebClientConfig::maxScriptMemory must not be 0 (max() for no limit)");
  }
  if (maxScriptStackSize == 0) {
    throw std::invalid_argument("WebClientConfig::maxScriptStackSize must not be 0 (max() for no limit)");
  }
  if (maxTimerDelay < std::chrono::milliseconds::zero()) {
    throw std::invalid_argument("WebClientConfig::maxTimerDelay must not be negative");
  }
  internal::UrlResolver resolver;
  for (const std::string_view origin : allowedOrigins) {
    if (!IsOriginPattern(resolver, origin)) {
      throw std::invalid_argument("WebClientConfig::allowedOrigins: '" + std::string(origin) +
                                  "' is not a serialized origin (https://example.com, https://example.com:8443 or "
                                  "https://*.example.com)");
    }
  }
}

WebClient::WebClient() : WebClient(WebClientConfig{}) {}

WebClient::WebClient(WebClientConfig config) : _session(Validated(std::move(config))) {}

// The moves throw while pages point to the client (see the header).
// NOLINTNEXTLINE(performance-noexcept-move-constructor,bugprone-exception-escape)
WebClient::WebClient(WebClient&& other) : _session(Movable(other._session)) {}

// NOLINTNEXTLINE(performance-noexcept-move-constructor,bugprone-exception-escape)
WebClient& WebClient::operator=(WebClient&& other) {
  if (this != &other) {
    CheckNoPages(_session);
    _session = Movable(other._session);
  }
  return *this;
}

WebClient::~WebClient() = default;

std::expected<WebPage, WebErrc> WebClient::navigate(std::string_view url, const NavigateOptions& options) {
  if (!options.untilSelector.empty()) {
    const CssSelector valid(options.untilSelector);  // throws when it is not, before any request
  }
  const SteadyClock::time_point deadline = internal::DeadlineIn(options.timeout);
  internal::UrlResolver resolver;
  RawChars32 target(resolver.resolve({}, url));
  if (!internal::IsHttpUrl(target)) {
    return std::unexpected(WebErrc::invalidUrl);
  }
  // The application requests the first document, the page of each document its navigation.
  AddressSpace requester = _session.config.addressSpace;
  for (uint32_t navigations = 0;; ++navigations) {
    std::expected<std::unique_ptr<internal::Page>, WebErrc> pPage = LoadPage(_session, resolver, target, requester);
    if (!pPage) {
      return std::unexpected(pPage.error());
    }
    internal::Page& page = **pPage;
    const internal::Page::Outcome outcome = page.run(options.untilSelector, options.until, deadline);
    if (!outcome.navigate) {
      return WebPage(std::move(*pPage));
    }
    if (navigations == _session.config.maxNavigations) {
      log::warn("Navigation from {} stopped: more than {} navigations", page.url(), _session.config.maxNavigations);
      return std::unexpected(WebErrc::tooManyNavigations);
    }
    target = page.takeNavigation();
    requester = page.broker().addressSpace();
    log::debug("Navigation from {} to {}", page.url(), std::string_view(target));
  }
}

WebPage::WebPage(std::unique_ptr<internal::Page> pPage) noexcept : _pPage(std::move(pPage)) {}

WebPage::WebPage(WebPage&& other) noexcept = default;

WebPage& WebPage::operator=(WebPage&& other) noexcept = default;

WebPage::~WebPage() = default;

std::string_view WebPage::url() const noexcept { return _pPage->url(); }

http::StatusCode WebPage::status() const noexcept { return _pPage->status(); }

const HtmlDocument& WebPage::document() const noexcept { return _pPage->document(); }

HtmlDocument& WebPage::document() noexcept { return _pPage->document(); }

StopReason WebPage::stopReason() const noexcept { return _pPage->stopReason(); }

std::span<const std::string_view> WebPage::uncaughtErrors() const noexcept { return _pPage->uncaughtErrors(); }

std::expected<std::string, std::string> WebPage::evaluate(std::string_view script, std::chrono::milliseconds timeout) {
  return _pPage->evaluate(script, timeout);
}

}  // namespace aeronet
