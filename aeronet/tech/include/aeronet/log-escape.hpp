#pragma once

#include <cstddef>
#include <string_view>

namespace aeronet {

/// A text that a log line cannot trust: input of a client (a decoded path may hold line breaks), or the message of an
/// exception, which may quote some. '{}' (aeronet/format-lite.hpp, aeronet/log.hpp) writes it as WriteLogEscaped().
struct LogEscaped {
  explicit constexpr LogEscaped(std::string_view str) noexcept : text(str) {}

  std::string_view text;
};

/// The number of chars that WriteLogEscaped() writes for 'str'.
[[nodiscard]] std::size_t LogEscapedSize(std::string_view str) noexcept;

/// Writes 'str' to 'out', its control characters, '"' and '\' escaped as in a JSON string, so that it can neither end
/// the line nor the quoted field it is written in. Bytes above 0x7F are written as is. 'escapedSize' is
/// LogEscapedSize(str). Returns the end of the written chars.
[[nodiscard]] char* WriteLogEscaped(std::string_view str, std::size_t escapedSize, char* pOut) noexcept;

}  // namespace aeronet
