#include "aeronet/connection-options.hpp"

#include <string_view>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-value-reverse-tokens-iterator.hpp"
#include "aeronet/string-equal-ignore-case.hpp"

namespace aeronet::http {

void ScanConnectionTokens(std::string_view trimmedValue, ConnectionOptions& options) noexcept {
  for (HeaderValueReverseTokensIterator it(trimmedValue); it.hasNext();) {
    const std::string_view token = it.next();
    if (CaseInsensitiveEqual(token, http::close)) {
      options.close = true;
      return;
    }
    if (CaseInsensitiveEqual(token, http::keepalive)) {
      options.keepAlive = true;
    }
  }
}

}  // namespace aeronet::http
