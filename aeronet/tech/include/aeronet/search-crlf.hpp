#pragma once

#include <cstddef>
#include <cstring>

namespace aeronet {

// Inspect the first CR in a streaming HTTP line. A trailing CR may be incomplete; a CR followed by anything other
// than LF is malformed and must not be skipped in search of a later CRLF.
// Returns a pointer to the CR if a possible CRLF is found (next char should be checked as a '\n'), last if more data is
// needed.
[[nodiscard]] auto* SearchCRLF(auto* first, auto* last) noexcept {
  static_assert(sizeof(*first) == 1, "SearchCRLF only works on byte ranges");
  first = static_cast<decltype(first)>(std::memchr(first, '\r', static_cast<std::size_t>(last - first)));
  if (first == nullptr || first + 1 == last) {
    return last;
  }
  return first;
}

// Whether more input can still make [first, last), received from the start of a line of an HTTP head or trailer
// section, the start of valid lines: every CR is followed by a LF and every LF preceded by a CR (RFC 9112 §2.2: aeronet
// rejects a bare CR or LF), but a last CR, whose LF may come in the next read. When SearchCRLF() does not find the
// CRLF ending a line, this tells whether to wait for the rest of it: a line that can no longer be valid is answered
// right away, not once its head times out. Out of line: only needed when a line is incomplete or malformed.
[[nodiscard]] bool CanStillBeValidLines(const char* first, const char* last) noexcept;

// Whether a head or trailer section starting at pSectionFirst, longer than maxSectionBytes, has a bare CR or LF in its
// first maxSectionBytes + 1 bytes, its lines before [pLineFirst, pLineEnd) being valid. Received in several reads, it
// would be rejected for it before exceeding its limit: it is malformed (400) then, too large (414, 431) otherwise,
// whatever the reads. Out of line: only for a section that cannot be accepted.
[[nodiscard]] bool HasBareLineEndBeforeLimit(const char* pSectionFirst, const char* pLineFirst, const char* pLineEnd,
                                             std::size_t maxSectionBytes) noexcept;

}  // namespace aeronet
