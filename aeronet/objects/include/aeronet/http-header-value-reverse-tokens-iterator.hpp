#pragma once

#include <string_view>

namespace aeronet::http {

// Helper to iterate the comma separated tokens of a header value (Content-Encoding, Connection, Vary...) in reverse
// order.
// Given header value should be trimmed on the extremities before use.
// The tokens returned by the iterator are trimmed as well. A comma inside a quoted string does not separate tokens.
// The iterator will also yield empty tokens if there are consecutive separators or a leading separator.
// Usage:
//  http::HeaderValueReverseTokensIterator it(headerValue);
//  while (it.hasNext()) {
//    std::string_view token = it.next();
//    ...
//  }
class HeaderValueReverseTokensIterator {
 public:
  explicit HeaderValueReverseTokensIterator(std::string_view trimmedHeaderValue) noexcept
      : _first(trimmedHeaderValue.data()),
        _last(trimmedHeaderValue.data() + trimmedHeaderValue.size()),
        _emitLeadingEmpty(!trimmedHeaderValue.empty() && trimmedHeaderValue.front() == kSep) {}

  [[nodiscard]] bool hasNext() const noexcept { return _first < _last || _emitLeadingEmpty; }

  // Returns the next token, starting from the last one, and consumes it. Should only be called if hasNext() is true.
  std::string_view next() noexcept;

 private:
  static constexpr char kSep = ',';

  const char* _first;
  const char* _last;
  bool _emitLeadingEmpty;
};

// Whether the comma separated list 'headerValue' has the element 'token' (non empty), compared byte for byte. The
// whitespace around the list and its elements is ignored.
[[nodiscard]] bool HeaderValueListContains(std::string_view headerValue, std::string_view token) noexcept;

// The element of the comma separated list 'headerValue' equal to 'token', compared case-insensitively: a view of
// 'headerValue' (the last element if several match), trimmed of whitespace. Empty if there is none, or if 'token' is
// empty. The whitespace around the list is ignored.
[[nodiscard]] std::string_view HeaderValueListFindCI(std::string_view headerValue, std::string_view token) noexcept;

// Whether the comma separated list 'headerValue' has the element 'token' (non empty), compared case-insensitively. The
// whitespace around the list and its elements is ignored.
[[nodiscard]] bool HeaderValueListContainsCI(std::string_view headerValue, std::string_view token) noexcept;

// Same as HeaderValueListContainsCI(), for the lists where the element '*' stands for all of them (such as Vary).
[[nodiscard]] bool HeaderValueListContainsCIOrWildcard(std::string_view headerValue, std::string_view token) noexcept;

}  // namespace aeronet::http
