#pragma once

#include <string_view>

namespace aeronet::http {

// The options of the Connection header fields of a message (RFC 9110 §7.6.1) that decide the persistence of its
// connection.
struct ConnectionOptions {
  // Whether the connection persists after the message (RFC 9112 §9.3): the close option wins wherever it is, HTTP/1.1
  // persists by default, HTTP/1.0 requires the keep-alive option.
  [[nodiscard]] constexpr bool persists(bool isHttp11) const noexcept { return !close && (keepAlive || isHttp11); }

  bool close{false};
  bool keepAlive{false};
};

// Sets in 'options' the ones listed by the Connection header value 'trimmedValue' (without surrounding whitespace),
// compared case-insensitively. An option is never cleared, so that the ones of repeated fields accumulate. The options
// before a close one may not be set: it wins over them.
void ScanConnectionTokens(std::string_view trimmedValue, ConnectionOptions& options) noexcept;

}  // namespace aeronet::http
