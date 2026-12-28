#include "aeronet/url-decode.hpp"

#include <cstdint>

#include "aeronet/char-hexadecimal-converter.hpp"
#include "aeronet/find-char.hpp"

namespace aeronet::url {

namespace {

// Returns the byte encoded by the two hexadecimal digits starting at 'digits', -1 if one of them is invalid.
constexpr int DecodeHexPair(const char* digits) {
  const int8_t high = FromHexDigit(digits[0]);
  const int8_t low = FromHexDigit(digits[1]);
  return high < 0 || low < 0 ? -1 : (high * 16) + low;
}

// Decodes [first, last) to 'out', which may overlap the input as long as it does not start after it, and returns the
// end of the decoded chars.
// A '%' that does not start a valid percent-encoded sequence, or whose sequence decodes to keep1 or keep2, makes the
// decoding fail (nullptr) if strictInvalid. Otherwise it is kept, and the chars behind it are decoded as any other
// ("%%41" as "%A"), like in a form (WHATWG URL §5.1).
char* DecodeTo(const char* first, const char* last, char* out, char plusAs, bool strictInvalid, int keep1, int keep2) {
  for (; first < last; ++first) {
    const char ch = *first;
    if (ch == '+') {
      *out++ = plusAs;
      continue;
    }
    if (ch != '%') {
      *out++ = ch;
      continue;
    }
    const int decoded = last - first > 2 ? DecodeHexPair(first + 1) : -1;
    if (decoded >= 0 && decoded != keep1 && decoded != keep2) {
      *out++ = static_cast<char>(decoded);
      first += 2;
      continue;
    }
    if (strictInvalid) {
      return nullptr;
    }
    *out++ = '%';
  }
  return out;
}

}  // namespace

char* DecodeInPlace(char* first, const char* last, char plusAs, bool strictInvalid) {
  // In strict mode, a decoded NUL makes the decoding fail: it would truncate the decoded string for C APIs. So does a
  // decoded '/': an encoded slash is data, not a path separator (RFC 3986 §2.2 and §6.2.2.2), and decoding it would
  // route "/a%2Fb" as "/a/b".
  return DecodeTo(first, last, first, plusAs, strictInvalid, strictInvalid ? 0 : -1, strictInvalid ? '/' : -1);
}

char* DecodeQueryParamsInPlace(char* first, const char* last) {
  // The decoded key / value pairs are delimited by kNewKeyValueSep and kNewPairSep: these bytes must not be produced by
  // the decoding, otherwise "a=1%00b%1F2" would be read as the two parameters a=1 and b=2.
  const auto decodeTo = [](const char* begin, const char* end, char* out, char plusAs) {
    return DecodeTo(begin, end, out, plusAs, /*strictInvalid*/ false, kNewKeyValueSep, kNewPairSep);
  };

  char* out = first;
  for (const char* pairBegin = first; pairBegin < last;) {
    const char* pairEnd = FindChar(pairBegin, last, '&');
    const char* keyEnd = FindChar(pairBegin, pairEnd, '=');

    out = decodeTo(pairBegin, keyEnd, out, '+');
    if (keyEnd != pairEnd) {
      *out++ = kNewKeyValueSep;
      out = decodeTo(keyEnd + 1, pairEnd, out, ' ');
    }
    if (pairEnd == last) {
      break;
    }
    *out++ = kNewPairSep;
    pairBegin = pairEnd + 1;
  }
  return out;
}

}  // namespace aeronet::url
