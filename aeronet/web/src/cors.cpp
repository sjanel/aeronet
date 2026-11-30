#include "cors.hpp"

#include <algorithm>
#include <string_view>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "web-url.hpp"

namespace aeronet::internal {

namespace {

// The response headers that a script can read from another origin without Access-Control-Expose-Headers.
constexpr std::string_view kSafelistedResponseHeaders[]{
    "cache-control", "content-language", "content-length", "content-type", "expires", "last-modified", "pragma",
};

}  // namespace

bool CorsCheck(const HttpResponse& response, std::string_view origin, bool credentials) noexcept {
  const std::string_view allowOrigin = response.headerValueOrEmpty(http::AccessControlAllowOrigin);
  if (allowOrigin == "*" && !credentials) {
    return true;
  }
  if (allowOrigin != origin) {
    return false;
  }
  return !credentials || response.headerValueOrEmpty(http::AccessControlAllowCredentials) == "true";
}

bool PreflightAllows(const HttpResponse& response, std::string_view origin, bool credentials, http::Method method,
                     std::string_view unsafeHeaderNames) noexcept {
  if (response.status() < http::StatusCodeOK || response.status() >= 300 || !CorsCheck(response, origin, credentials)) {
    return false;
  }
  const std::string_view allowMethods = response.headerValueOrEmpty(http::AccessControlAllowMethods);
  if (!IsCorsSafelistedMethod(method) && !http::HeaderValueListContains(allowMethods, http::MethodToStr(method)) &&
      (credentials || !http::HeaderValueListContains(allowMethods, "*"))) {
    return false;
  }
  const std::string_view allowHeaders = response.headerValueOrEmpty(http::AccessControlAllowHeaders);
  const bool wildcard = !credentials && http::HeaderValueListContains(allowHeaders, "*");
  for (http::HeaderValueReverseTokensIterator names(unsafeHeaderNames); names.hasNext();) {
    const std::string_view name = names.next();
    if (!http::HeaderValueListContainsCI(allowHeaders, name) && (!wildcard || name == http::Authorization)) {
      return false;
    }
  }
  return true;
}

bool IsExposedResponseHeader(std::string_view name, std::string_view exposeHeaders, bool credentials) noexcept {
  if (IsForbiddenResponseHeader(name)) {
    return false;
  }
  return std::ranges::contains(kSafelistedResponseHeaders, name) ||
         http::HeaderValueListContainsCI(exposeHeaders, name) ||
         (!credentials && http::HeaderValueListContains(exposeHeaders, "*"));
}

std::string_view ReferrerOf(std::string_view documentUrl, std::string_view documentOrigin,
                            std::string_view targetUrl) noexcept {
  if (documentUrl.starts_with("https:") && !targetUrl.starts_with("https:")) {
    return {};
  }
  if (IsOfOrigin(targetUrl, documentOrigin)) {
    return WithoutFragment(documentUrl);
  }
  // The path of a serialized http or https URL starts with '/', right after its origin.
  return documentUrl.substr(0, documentOrigin.size() + 1U);
}

}  // namespace aeronet::internal
