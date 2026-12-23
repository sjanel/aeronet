#pragma once

#include <cstdint>

#include "aeronet/dynamic-concatenated-strings.hpp"
#include "aeronet/http-header-view.hpp"

namespace aeronet {

namespace detail {
inline constexpr char kCRLFChars[]{"\r\n"};
}

using ConcatenatedHeaders = DynamicConcatenatedStrings<detail::kCRLFChars, uint32_t>;

// Replace all the headers with those of a range, whose elements convert to http::HeaderView.
// The range must not refer to the content of 'dest'.
template <class R>
void AssignHttp1Headers(ConcatenatedHeaders& dest, R&& headers) {
  dest.clear();
  for (auto&& header : headers) {
    const http::HeaderView headerView(header);
    dest.appendAsHttp1Header(headerView.name, headerView.value);
  }
}

enum class HeaderType : uint8_t {
  Request,
  Response,
};

void Validate(const ConcatenatedHeaders& headers, HeaderType type);

}  // namespace aeronet