#include "aeronet/http-message-common.hpp"

#include <cassert>
#include <cstddef>
#include <stdexcept>
#include <string_view>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/log.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/reserved-headers.hpp"

namespace aeronet {

void ThrowInvalidContentTypeHeaderValue(std::string_view contentType) {
  if (http::IsValidHeaderValue(contentType)) {
    // Printable and still invalid: too short, so tiny and safe to log.
    log::critical("Invalid Content-Type header value '{}': shorter than the minimum of {} characters", contentType,
                  http::ContentTypeMinLen);
  } else {
    // The value may come from untrusted data and hold CRLF (forging log lines): log only the first forbidden byte.
    std::size_t pos = 0;
    while (http::IsValidHeaderValue(contentType.substr(pos, 1))) {
      ++pos;
      assert(pos < contentType.size());
    }
    log::critical("Invalid Content-Type header value of size {}: forbidden byte 0x{:02x} at offset {}",
                  contentType.size(), static_cast<unsigned>(static_cast<unsigned char>(contentType[pos])), pos);
  }
  throw std::invalid_argument("HTTP content-type header value is invalid");
}

void ThrowSetBodyAfterTrailers() {
  log::critical("Cannot set the body of an HTTP message after trailers have been added");
  throw std::logic_error("Cannot set body after trailers have been added");
}

std::string_view CheckTrailerLine(LowerAsciiKey name, std::string_view value) {
  if (!http::IsValidLowerCaseHeaderName(name)) [[unlikely]] {
    throw std::invalid_argument("Invalid trailer header name (a token, in lower case)");
  }
  // RFC 9110 §6.5.1: a sender MUST NOT generate a trailer field that framing, routing, authentication or the content
  // metadata need before the content.
  if (http::IsForbiddenTrailerHeader(name)) [[unlikely]] {
    throw std::invalid_argument("This field is not allowed in trailers");
  }
  return TrimmedValidHeaderValue(value);
}

}  // namespace aeronet
