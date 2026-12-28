#pragma once

#include <cassert>
#include <cstddef>
#include <string_view>
#include <utility>

#include "aeronet/compiler-config.hpp"
#include "aeronet/header-write.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-trim.hpp"

namespace aeronet::internal {

class HttpResponseAccess {
 public:
  AERONET_ALWAYS_INLINE static HttpResponse MakeUnallocated() noexcept { return HttpResponse(HttpResponse::Check::No); }

  // The start of a received response, without headers nor body yet, with room for 'additionalCapacity' bytes of them.
  // 'reason' is its reason phrase, already checked (see HttpResponse::reason()), empty if none.
  [[nodiscard]] static HttpResponse MakeReceived(std::size_t additionalCapacity, http::StatusCode code,
                                                 std::string_view reason) {
    return {HttpResponse::Check::No, additionalCapacity, code, reason};
  }

  AERONET_ALWAYS_INLINE static void HeaderAddLineUnchecked(HttpResponse& response, LowerAsciiKey key,
                                                           std::string_view value) {
    response.headerAddLineUnchecked(key, value);
  }

  // Same for a received response, without body yet: the line goes at the end of its buffer.
  static void ReceivedHeaderAddLineUnchecked(HttpResponse& response, LowerAsciiKey key, std::string_view value) {
    assert(IsOwsTrimmed(value));
    assert(!response.hasBodyHeaders() && response._data.size() == response.bodyStartPos());
    response._data.ensureAvailableCapacityExponential(http::HeaderSize(key.size(), value.size()));
    char* pData = WriteHeaderCRLF(key, value, response._data.end() - http::CRLF.size());
    response.setBodyStartPosAndDataEnd(AppendFixed<http::CRLF>(pData));
  }

  // See HttpResponse::LocationHeaderSize
  [[nodiscard]] AERONET_ALWAYS_INLINE static std::size_t LocationHeaderSize(std::string_view location, bool addSlash) {
    return HttpResponse::LocationHeaderSize(location, addSlash);
  }

  // See HttpResponse::headerAddLocationUnchecked
  AERONET_ALWAYS_INLINE static void HeaderAddLocationUnchecked(HttpResponse& response, std::string_view location,
                                                               bool addSlash) {
    response.headerAddLocationUnchecked(location, addSlash);
  }

  // Drops the body of 'response', if any, with its trailers, its content type and its content coding.
  static void DropBody(HttpResponse& response) {
    if (response.hasBodyHeaders()) {
      response.removeBodyAndItsHeaders();
    }
  }

  // Tells that a Content-Encoding line was added to 'response' (see HttpMessage::hasContentEncoding()).
  AERONET_ALWAYS_INLINE static void SetHasContentEncoding(HttpResponse& response) noexcept {
    response._opts.setHasContentEncoding();
  }

  // Append the lower-case 'codings' of a repeated Content-Encoding line to the Content-Encoding line of 'response'.
  static void AppendContentCodings(HttpResponse& response, std::string_view codings) {
    if (codings.empty()) {
      return;  // an empty list element is ignored (RFC 9110 §5.6.1.2)
    }
    const std::string_view stored = response.headerValueOrEmpty(http::ContentEncoding);
    static constexpr std::string_view kListSep = ", ";
    response.appendHeaderValueUnchecked(stored.data() + stored.size(), codings,
                                        stored.empty() ? std::string_view{} : kListSep);
  }

  // Writes the headers of an inline body of 'bodySize' bytes (not 0) and reserves their room. These bytes then have to
  // be appended to InlineBodyBuffer(), before any other use of 'response'.
  static void StartInlineBody(HttpResponse& response, std::string_view contentType, std::size_t bodySize) {
    response.setBodyHeaders(contentType, bodySize, HttpMessage::BodySetContext::Inline);
  }

  [[nodiscard]] static RawChars& InlineBodyBuffer(HttpResponse& response) noexcept { return response._data; }

  // Moves 'buffer' into 'response', its bytes from 'bodyOffset' becoming the captured body.
  static void SetCapturedBody(HttpResponse& response, std::string_view contentType, RawChars&& buffer,
                              std::size_t bodyOffset) {
    response.setBodyHeaders(contentType, buffer.size() - bodyOffset, HttpMessage::BodySetContext::Captured);
    response.setBodyInternal({});
    if (bodyOffset == 0) {
      response.setCapturedPayload(std::move(buffer));
    } else {
      response.setCapturedPayload(std::move(buffer), bodyOffset);
    }
  }
};

}  // namespace aeronet::internal