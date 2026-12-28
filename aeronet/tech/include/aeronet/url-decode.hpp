#pragma once

namespace aeronet::url {

// Decodes within the provided string buffer, compacting percent-encoded
// sequences and translating '+' to plusAs (' ' should be used only for query string values, not for paths).
// Returns a pointer to the new logical end of the decoded sequence.
// If strictInvalid is true, returns nullptr (leaving the string in an unspecified partially modified state) on invalid
// encoding (truncated % or non-hex digits), on an encoded NUL (%00), which would truncate the decoded string for C
// APIs, and on an encoded slash (%2F, any case), which is not equivalent to a path separator (RFC 3986 §6.2.2.2).
// Otherwise, the '%' of an invalid sequence is kept, and the chars behind it are decoded ("%%41" as "%A").
char* DecodeInPlace(char* first, const char* last, char plusAs = '+', bool strictInvalid = true);

inline constexpr char kNewKeyValueSep = 0x1F;
inline constexpr char kNewPairSep = '\0';

// Decodes all key/value pairs inside queryParams in-place as best effort.
// Do not decode percent encoded chars if it would result in an error.
// Returns pointer to the new logical end of queryParams.
// We use the application/x-www-form-urlencoded format here: + are converted into spaces for values
char* DecodeQueryParamsInPlace(char* first, const char* last);

}  // namespace aeronet::url
