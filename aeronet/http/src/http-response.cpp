#include "aeronet/http-response.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "aeronet/concatenated-headers.hpp"
#include "aeronet/embedded-payload.hpp"
#include "aeronet/header-write.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-header-is-valid.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-message-mutators.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/log.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/reserved-headers.hpp"
#include "aeronet/search-crlf.hpp"
#include "aeronet/simple-charconv.hpp"
#include "aeronet/static-string-view-helpers.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/time-constants.hpp"
#include "aeronet/timedef.hpp"
#include "aeronet/url-char-class.hpp"
#include "aeronet/url-encode.hpp"

#ifndef NDEBUG
#include "aeronet/timestring.hpp"
#endif

namespace aeronet {

namespace {

// Date header will always be present at headersStartPos.
constexpr std::size_t kDateHeaderLenWithCRLF = http::HeaderSize(http::Date.size(), RFC7231DateStrLen);

constexpr void InitData(char* data, std::string_view reason, [[maybe_unused]] std::size_t connectionLineSize) {
  data[http::HTTP10Sv.size()] = ' ';          // SP after the HTTP version
  data[HttpResponse::kReasonBeg - 1U] = ' ';  // mandatory SP before the reason-phrase (RFC 9112 §4)
#ifndef NDEBUG
  // In debug, this allows for easier inspection of the response data before finalization.
  // In release, it's not needed because the final HTTP version and date will be written at finalization step.
  http::HTTP_1_1.writeFull(data);
  TimeToStringRFC7231(SysClock::now(), AppendFixed<http::CRLFDateHeaderSep>(data + HttpResponse::kReasonBeg +
                                                                            reason.size() + connectionLineSize));
#endif
  if (reason.empty()) {
    // Set last, so the debug pre-write above lands on this byte;
    // the marker must win so hasReason() stays correct before finalization (it is overwritten by the
    // status-line CRLF at finalization anyway).
    data[HttpResponse::kReasonBeg] = '\n';  // marker for 'no reason'
  } else {
    Copy(reason, data + HttpResponse::kReasonBeg);
  }
}

// Checks the headers given to the public constructors, with the same rules as headerAddLine(): their syntax, and the
// names that aeronet manages (http::IsReservedResponseHeader), which would be sent twice or contradict the server
// (RFC 9110 §8.6: a second Content-Length). Returns whether they have a content-encoding, which disables the automatic
// compression.
[[nodiscard]] constexpr bool CheckConcatenatedHeaders(std::string_view concatenatedHeaders) {
  const char* first = concatenatedHeaders.data();
  const char* last = first + concatenatedHeaders.size();
  bool hasContentEncoding = false;

  while (first < last) {
    const char* headerNameEnd = std::search(first, last, http::HeaderSep.begin(), http::HeaderSep.end());
    if (headerNameEnd == last) {
      throw std::invalid_argument("header missing http::HeaderSep separator in concatenated headers");
    }

    std::string_view headerName(first, headerNameEnd);
    if (!http::IsValidLowerCaseHeaderName(headerName)) {
      throw std::invalid_argument("Invalid header name (a token, in lower case) in concatenated headers");
    }
    const LowerAsciiKey key(headerName);
    if (http::IsReservedResponseHeader(key)) {
      throw std::invalid_argument("Reserved response header in concatenated headers: aeronet manages it");
    }
    if (key == http::ContentEncoding) {
      hasContentEncoding = true;
    }
    first += headerName.size() + http::HeaderSep.size();

    const char* pEndLine = SearchCRLF(first, last);
    if (pEndLine == last) {
      throw std::invalid_argument("header missing CRLF terminator in concatenated headers");
    }
    if (pEndLine[1] != '\n') {
      throw std::invalid_argument("malformed CRLF (bare CR) in header value in concatenated headers");
    }

    std::string_view headerValue(first, pEndLine);
    if (!IsOwsTrimmed(headerValue)) {
      throw std::invalid_argument("Header value in concatenated headers should be trimmed");
    }
    if (!http::IsValidHeaderValue(headerValue)) {
      throw std::invalid_argument("Invalid header value in concatenated headers");
    }

    first = pEndLine + http::CRLF.size();
  }
  return hasContentEncoding;
}

constexpr std::string_view kVaryAcceptEncodingCRLF =
    JoinStringView_v<http::Vary, http::HeaderSep, http::AcceptEncoding, http::CRLF>;

}  // namespace

void HttpResponse::initHeadInline(http::StatusCode code, std::string_view reason, std::string_view concatenatedHeaders,
                                  std::size_t bodySize, std::string_view contentType) {
  if (!concatenatedHeaders.empty() && !_opts.isPrepared() && CheckConcatenatedHeaders(concatenatedHeaders)) {
    _opts.setHasContentEncoding();
  }
  char* const pFirst = _data.data();
  const std::size_t connectionLineSize = ConnectionLineSize(_opts);
  InitData(pFirst, reason, connectionLineSize);
  status(code);

  char* pData = pFirst + kInitialSize + reason.size() + connectionLineSize - http::DoubleCRLF.size();
  if (!concatenatedHeaders.empty()) {
    pData = AppendFixed<http::CRLF>(pData);
    pData = Append(concatenatedHeaders, pData);
    pData -= http::CRLF.size();  // the last header CRLF is written below with the end of the head
  }
  if (bodySize == 0) {
    pData = AppendFixed<http::DoubleCRLF>(pData);
  } else {
    pData = AppendFixed<http::CRLF>(pData);
    // Room reserved by HeadCapacity().
    if (IdentityVaryLineSize(_opts, bodySize) != 0) {
      pData = AppendFixed<kVaryAcceptEncodingCRLF>(pData);
    }
    if (_opts.sendContentLengthHeader()) {
      pData = WriteContentTypeContentLengthDoubleCRLF(contentType, bodySize, pData);
    } else {
      pData = AppendFixed<http::ContentTypeHeaderSep>(pData);
      pData = Append(contentType, pData);
      pData = AppendFixed<http::DoubleCRLF>(pData);
    }
  }
  setHeadPositions(kReasonBeg + reason.size() + connectionLineSize + kDateHeaderLenWithCRLF,
                   static_cast<std::uint64_t>(pData - pFirst));
}

void HttpResponse::initHead(http::StatusCode code, std::string_view concatenatedHeaders, std::size_t bodySize,
                            std::string_view contentType) {
  initHeadInline(code, {}, concatenatedHeaders, bodySize, contentType);
}

HttpResponse::HttpResponse(std::size_t additionalCapacity, http::StatusCode code)
    : HttpMessageMutators(kInitialSize + additionalCapacity, Options()) {
  initHeadInline(code, {}, {}, 0, {});
}

HttpResponse::HttpResponse([[maybe_unused]] Check check, std::size_t additionalCapacity, http::StatusCode code,
                           std::string_view reason)
    : HttpMessageMutators(kInitialSize + std::min<std::size_t>(reason.size(), kMaxReasonLength) + additionalCapacity,
                          Options()) {
  assert(http::IsValidHeaderValue(reason));
  initHeadInline(code, reason.substr(0, kMaxReasonLength), {}, 0, {});
}

HttpResponse::HttpResponse(RawChars* pRecycledBuffer, std::size_t additionalCapacity, http::StatusCode code,
                           std::string_view concatenatedHeaders, HttpPayload body, std::string_view contentType,
                           Options opts)
    : HttpMessageMutators(pRecycledBuffer,
                          HeadCapacity(concatenatedHeaders, body.size(), contentType, opts) +
                              EmbeddedPayload::kMaxFootprint + additionalCapacity,
                          opts) {
  const std::size_t bodySize = body.size();
  initHead(code, concatenatedHeaders, bodySize, contentType);
  if (bodySize != 0) {
    setCapturedPayload(std::move(body));
  }
}

http::StatusCode HttpResponse::status() const noexcept {
  assert(_data.data() != nullptr);
  return static_cast<http::StatusCode>(read3(_data.data() + kStatusCodeBeg));
}

HttpResponse& HttpResponse::status(http::StatusCode statusCode) & {
  if (statusCode < 100 || statusCode > 999) [[unlikely]] {
    throw std::invalid_argument("Invalid HTTP status code, should be 3 digits");
  }
  // The content of a 206 is never encoded by the server (see isPartialContentResponse()): a body compressed while it
  // was set cannot be decoded back.
  if (statusCode == http::StatusCodePartialContent && _opts.isAutomaticDirectCompression()) [[unlikely]] {
    throw std::logic_error("A 206 response is never compressed: set its status before its body");
  }
  writeStatusCode(_data.data() + kStatusCodeBeg, statusCode);
  return *this;
}

HttpResponse& HttpResponse::reason(std::string_view newReason) & {
  if (newReason.size() > kMaxReasonLength) {
    log::warn("Provided reason is too long ({} bytes), truncating it to {} bytes", newReason.length(),
              kMaxReasonLength);
    newReason.remove_suffix(newReason.size() - kMaxReasonLength);
  }
  // Same characters as a header value: in particular CR and LF would inject header lines.
  if (!http::IsValidHeaderValue(newReason)) [[unlikely]] {
    throw std::invalid_argument("HTTP reason phrase is invalid");
  }
  const auto oldReasonSz = reasonLength();

  // The mandatory SP that separates the status code from the reason-phrase (kReasonBeg - 1) is always
  // present, so only the reason characters themselves are inserted/removed: shift the [reason-end, end)
  // tail. For an empty reason the reason region is itself empty (reason-end == kReasonBeg).
  shiftFrom(kReasonBeg + oldReasonSz, static_cast<int32_t>(newReason.size()) - static_cast<int32_t>(oldReasonSz));

  if (newReason.empty()) {
    _data[kReasonBeg] = '\n';  // marker for empty reason (overwritten by the status-line CRLF at finalization)
  } else {
    Copy(newReason, _data.data() + kReasonBeg);
  }
  return *this;
}

void HttpResponse::shiftFrom(std::size_t pos, int32_t diff) {
  HeadGrowthManager headGrowthManager(*this, diff);

  char* pFrom = _data.data() + pos;
  std::memmove(pFrom + diff, pFrom, _data.size() - pos);

  adjustHeadersAndBodyStart(diff);
  _data.adjustSize(diff);
}

void HttpResponse::writeReservedConnectionLine(bool isClose) {
  const uint32_t lineSize = ConnectionLineSize(isClose);
  if (isClose != _opts.isClose()) [[unlikely]] {
    shiftFrom(dateHeaderStartPos(), static_cast<int32_t>(lineSize) - static_cast<int32_t>(ConnectionLineSize(_opts)));
  }
  WriteCRLFHeader(http::Connection, isClose ? http::close : http::keepalive,
                  _data.data() + dateHeaderStartPos() - lineSize);
}

// IMPORTANT: This method finalizes the response by appending reserved headers,
// and returns the internal buffers stolen from this HttpMessage instance.
// So this instance must not be used anymore after this call.
HttpMessageData HttpResponse::finalizeForHttp1(const char* cachedDateHeader, http::Version version, Options opts,
                                               const ConcatenatedHeaders* pGlobalHeaders,
                                               std::size_t minCapturedBodySize) {
  // The status line carries the highest minor version of HTTP/1 the server conforms to, also for an HTTP/1.0 request
  // (RFC 9110 §2.5 and §6.2). The request version still decides the framing and the persistence of the response.
  CopyFixed<http::HTTP11Sv>(_data.data());

  if (_opts.isConnectionLineReserved()) {
    writeReservedConnectionLine(opts.isClose());
  }

  // Write date header
  CopyCRLFDateHeader(cachedDateHeader, _data.data() + dateHeaderStartPos());

  HttpMessage::finalizeForHttp1(version, opts, pGlobalHeaders, minCapturedBodySize);

  return releaseMessageData();
}

namespace {

// A Location starting with "//" is a network-path reference (RFC 3986 §4.2): a client takes its first segment for
// another authority, the redirect leaving the site ("//evil.example" from the request path "//evil.example/"). "/."
// before it makes it an absolute path on this origin, resolved to the same path (dot-segment removal, RFC 3986
// §5.2.4), as URL serializers do.
constexpr std::string_view kDotSegmentPrefix = "/.";

// Whether the Location value, 'location' followed by '/' if 'addSlash', starts with "//".
constexpr bool IsNetworkPathReference(std::string_view location, bool addSlash) {
  return location.starts_with("//") || (addSlash && location == "/");
}

}  // namespace

std::size_t HttpResponse::LocationHeaderSize(std::string_view location, bool addSlash) {
  return http::HeaderSize(http::Location.size(),
                          (IsNetworkPathReference(location, addSlash) ? kDotSegmentPrefix.size() : 0UL) +
                              URLEncodedSize(location, url::IsPathChar) + static_cast<std::size_t>(addSlash));
}

void HttpResponse::headerAddLocationUnchecked(std::string_view location, bool addSlash) {
  assert(!_opts.hasEmbeddedPayload());
  assert(!hasBodyHeaders());
  assert(!hasHeader(http::Location));  // not a global header (see Validate of the global headers)
  assert(_data.size() == bodyStartPos());
  assert(_data.availableCapacity() >= LocationHeaderSize(location, addSlash));

  // The CRLF that ends the last header line (the first of the final CRLFCRLF) starts the new line, like in
  // headerAddLineUnchecked.
  char* pData = _data.data() + bodyStartPos() - http::CRLF.size();

  pData = AppendFixed<http::Location>(pData);
  pData = AppendFixed<http::HeaderSep>(pData);

  if (IsNetworkPathReference(location, addSlash)) {
    pData = AppendFixed<kDotSegmentPrefix>(pData);
  }
  pData = URLEncode(location, url::IsPathChar, pData);
  if (addSlash) {
    *pData++ = '/';
  }

  pData = AppendFixed<http::DoubleCRLF>(pData);

  setBodyStartPosAndDataEnd(pData);
}

}  // namespace aeronet
