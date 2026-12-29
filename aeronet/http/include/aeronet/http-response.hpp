#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aeronet/compiler-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-message-common.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-message-mutators.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/time-constants.hpp"

#ifdef AERONET_ENABLE_PROTOBUF
#include <expected>

#include "aeronet/http-protobuf-common.hpp"
#endif

namespace aeronet {

namespace internal {
class Http1Pipeline;
class HttpResponseAccess;
}  // namespace internal

#ifdef AERONET_ENABLE_HTTP2
namespace http2 {
class Http2ProtocolHandler;
class Http2WriterTransport;
}  // namespace http2
#endif

// A contiguous single-buffer HTTP/1.x friendly response builder focused on minimal
// allocations and cache-friendly writes, optionally supporting large bodies captured
// in the response. It is also used as the basis for HTTP/2 response serialization,
// so that the API is common between HTTP/1.x and HTTP/2 responses.
//
// Memory layout (before finalize):
//   [HTTP/1.x SP status-code [SP reason] CRLF][CRLF][CRLF]  (DoubleCRLF sentinel)
//   ^             ^             ^           ^   ^
//   |             |             |           |   +-- part of DoubleCRLF
//   |             |             |           +------ end of status/optional reason line
//   |             |             +-- beginning of reason
//   |             +-- beginning of status code
//   +-- start
//
// After headers are appended:
//   Status/Reason CRLF (CRLF HeaderName ": " Value)* CRLF CRLF [Body]
//   (optional) Trailer lines may follow the body when present:
//     CRLF Trailer-Name ": " Value CRLF ... CRLF  (trailers appear after the body)
//
// Header Insertion Strategy:
//   Each user header is inserted as: CRLF + name + ": " + value (no trailing CRLF).
//   The leading CRLF acts as the line terminator for either the status line (first
//   header inserted) or the previous header. The final DoubleCRLF already present
//   at construction terminates the header block. This lets us append headers by
//   shifting only the tail (DoubleCRLF + body) once per insertion.
//
//   headerAddLine():
//     - O(T) memmove of tail where T = size(DoubleCRLF + current body), no scan of
//       existing headers (fast path). Allows duplicates intentionally.
//
//   header():
//     - Linear scan of current header region to find existing key at line starts
//       (recognised by preceding CRLF). If found, value replaced in-place adjusting
//       buffer via single memmove for size delta. If not found, falls back to append.
//     - Because of the scan it is less efficient than headerAddLine(). Prefer
//       headerAddLine() when duplicates are acceptable or order-only semantics matter.
//
// Mutators & Finalization:
//   status(), reason(), body(), headerAddLine(), header() may be called in any
//   order prior to finalizeAndGetFullTextResponse(). finalize* injects reserved
//   headers (Content-Length if body non-empty, Date, Connection) every time it is
//   called; therefore call it exactly once. Post-finalization mutation is NOT
//   supported and will produce duplicated reserved headers.
//
// Reserved Headers (user cannot set): Date, Connection, Content-Length,
//   Transfer-Encoding, Trailer, Upgrade, TE.
//
// Complexity Summary:
//   - status(): O(1)
//   - reason(): O(size of tail - adjusts headers/body offsets)
//   - body(): O(delta) for copy; may reallocate
//   - headerAddLine(): O(bodyLen) for memmove of tail
//   - header(): O(totalHeaderBytes) scan + O(bodyLen) memmove if size delta
//
// Safety & Assumptions:
//   - Not thread-safe.
//   - Throws std::bad_alloc on growth failure.
//   - Assumes ASCII header names; no validation performed.
//   - Trailers can only be added after body final set (no more body modification can happen once a trailer has been
//   added)
//
// Performance hints:
//   - Appends HttpResponse data in order of the HTTP layout (reason, headers, body) to minimize data movement.
//   - Prefer headerAddLine() when duplicates are acceptable or order-only semantics matter.
//   - Minimize header mutations after body() to reduce data movement.
//   - Use HttpRequestView::makeResponse() to construct a response from a request, which will pre-populate headers and
//     provide additional context to allow optimizations (HEAD, connection close, compression, etc)
//
// Trailers (outbound / response-side):
//   - HttpResponse supports adding trailer headers that will be transmitted after the
//     response body when the response is serialized. Trailers are intended for metadata
//     computed after body generation (checksums, signatures, processing totals, etc.).
//   - Ordering constraint: trailers MUST be added after the body has been set (via
//     any `body()` overload). This requirement enables a zero-allocation implementation
//     where trailer text is appended directly to the existing body buffer.
//   - If the body is captured from an external buffer (zero-copy), trailers are appended to
//     this external buffer, otherwise they are appended to the internal HttpMessage buffer
//   - Streaming responses: `HttpResponseWriter` implements a separate streaming-safe
//     `trailerAddLine()` API which buffers trailer lines during streaming and emits them
//     after the final zero-length chunk (see `HttpResponseWriter` docs).
//
// The header, body, file and trailer setters, shared with HttpRequest, are documented in HttpMessageMutators.
// -----------------------------------------------------------------------------
class HttpResponse final : public HttpMessageMutators<HttpResponse> {
 public:
  static constexpr std::size_t kHttp1VersionLen = http::HTTP10Sv.size();

  // index of first status code digit
  static constexpr std::size_t kStatusCodeBeg = kHttp1VersionLen + 1U;

  // index of first reason phrase character
  static constexpr std::size_t kReasonBeg = kStatusCodeBeg + http::StatusCodeLen + 1U;

  // Minimum initial capacity for HttpMessage internal buffer to avoid too-small allocations.
  // The minimal valid HTTP response that will be returned by aeronet is (note the mandatory SP after the
  // status code even when the reason-phrase is empty, per RFC 9112 §4):
  // "HTTP/1.1 200 \r\nDate: Tue, 07 Jan 2025 12:34:56 GMT\r\n\r\n" (54 bytes).
  static constexpr std::size_t kHttpResponseMinInitialCapacity = 54U + 17U;

  // Constructs an HttpMessage with a StatusCode OK (200) and a default initial capacity.
  HttpResponse() : HttpResponse(http::StatusCodeOK) {}

  // Constructs an HttpMessage with the given status code and a default initial capacity.
  explicit HttpResponse(http::StatusCode code) : HttpResponse(kHttpResponseMinInitialCapacity, code) {}

  // Constructs an HttpMessage with the given status code and body, that will be copied into the internal buffer.
  // If the body is large, prefer the constructors capturing an owned body to avoid a copy (and possibly an allocation).
  HttpResponse(http::StatusCode code, std::string_view body, std::string_view contentType = http::ContentTypeTextPlain)
      : HttpMessageMutators(HeadCapacity({}, body.size(), contentType, true) + body.size(), Options()) {
    initHead(code, {}, body.size(), contentType);
    _data.setEnd(Append(body, _data.end()));
  }

  // Same as HttpResponse(code, std::string_view, ...), but with a C-string for the body (nullptr is an empty body).
  HttpResponse(http::StatusCode code, const char* body, std::string_view contentType = http::ContentTypeTextPlain)
      : HttpResponse(code, body == nullptr ? std::string_view() : std::string_view(body), contentType) {}

  // Same as HttpResponse(code, std::string_view, ...), but with a byte span for the body, and
  // 'application/octet-stream' as the default content type.
  HttpResponse(http::StatusCode code, std::span<const std::byte> body,
               std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(code, std::string_view(reinterpret_cast<const char*>(body.data()), body.size()), contentType) {}

  // Constructs an HttpResponse with the given status code, capturing the body without copy, like
  // body(std::string&&, ...). An empty body is allowed (no body).
  HttpResponse(http::StatusCode code, std::string&& body, std::string_view contentType = http::ContentTypeTextPlain)
      : HttpResponse(nullptr, 0, code, {}, HttpPayload(std::move(body)), contentType, Options()) {}

  // Same as above, but with a vector of char for the body, and 'application/octet-stream' as the default content type.
  HttpResponse(http::StatusCode code, std::vector<char>&& body,
               std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(nullptr, 0, code, {}, HttpPayload(std::move(body)), contentType, Options()) {}

  // Same as above, but with a vector of byte for the body, and 'application/octet-stream' as the default content type.
  HttpResponse(http::StatusCode code, std::vector<std::byte>&& body,
               std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(nullptr, 0, code, {}, HttpPayload(std::move(body)), contentType, Options()) {}

  // Same as above, but with a unique_ptr to a char array of 'size' bytes, like body(std::unique_ptr<char[]>, ...).
  // The behavior is undefined if the char buffer actual size is different from the provided size.
  HttpResponse(http::StatusCode code, std::unique_ptr<char[]> body, std::size_t size,
               std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(nullptr, 0, code, {}, HttpPayload(std::move(body), size), contentType, Options()) {}

  // Same as above, but with a unique_ptr to a byte array for the body.
  HttpResponse(http::StatusCode code, std::unique_ptr<std::byte[]> body, std::size_t size,
               std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(nullptr, 0, code, {}, HttpPayload(std::move(body), size), contentType, Options()) {}

  // Constructs an HttpMessage with an additional initial capacity for the internal buffer.
  // The provided capacity will be added to the minimal required size to hold the status line and reserved headers.
  // Give an approximate sum of added reason, headers, body size and trailers to minimize reallocations.
  HttpResponse(std::size_t additionalCapacity, http::StatusCode code);

  // Constructs an HttpResponse with a 200 status code, no reason phrase and given body.
  // The body is copied into the internal buffer, and the content type header is set if the body is not empty.
  // If the body is large, prefer the constructors capturing an owned body to avoid a copy (and possibly an allocation).
  // The content type must be valid. Defaults to "text/plain"
  explicit HttpResponse(std::string_view body, std::string_view contentType = http::ContentTypeTextPlain)
      : HttpResponse(http::StatusCodeOK, body, contentType) {}

  // Same as above, but with a C-string for the body (nullptr is an empty body).
  explicit HttpResponse(const char* body, std::string_view contentType = http::ContentTypeTextPlain)
      : HttpResponse(http::StatusCodeOK, body, contentType) {}

  // Same as above, but with a byte span for the body.
  explicit HttpResponse(std::span<const std::byte> body,
                        std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(http::StatusCodeOK, body, contentType) {}

  // Constructs an HttpResponse with a 200 status code, capturing the body without copy, like
  // body(std::string&&, ...). An empty body is allowed (no body).
  explicit HttpResponse(std::string&& body, std::string_view contentType = http::ContentTypeTextPlain)
      : HttpResponse(http::StatusCodeOK, std::move(body), contentType) {}

  // Same as above, but with a vector of char for the body, and 'application/octet-stream' as the default content type.
  explicit HttpResponse(std::vector<char>&& body,
                        std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(http::StatusCodeOK, std::move(body), contentType) {}

  // Same as above, but with a vector of byte for the body, and 'application/octet-stream' as the default content type.
  explicit HttpResponse(std::vector<std::byte>&& body,
                        std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(http::StatusCodeOK, std::move(body), contentType) {}

  // Same as above, but with a unique_ptr to a char array of 'size' bytes, like body(std::unique_ptr<char[]>, ...).
  // The behavior is undefined if the char buffer actual size is different from the provided size.
  HttpResponse(std::unique_ptr<char[]> body, std::size_t size,
               std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(http::StatusCodeOK, std::move(body), size, contentType) {}

  // Same as above, but with a unique_ptr to a byte array for the body.
  HttpResponse(std::unique_ptr<std::byte[]> body, std::size_t size,
               std::string_view contentType = http::ContentTypeApplicationOctetStream)
      : HttpResponse(http::StatusCodeOK, std::move(body), size, contentType) {}

  // Constructs an HttpResponse with the given additional capacity, status code, concatenated headers,
  // body and content type. The body is copied into the internal buffer.
  // The concatenatedHeaders should follow a strict format. Each header key value pair MUST be formatted as:
  //   <HeaderName><http::HeaderSep><HeaderValue><http::CRLF>
  // Examples of concatenatedHeaders, for http::HeaderSep = ": " and http::CRLF = "\r\n":
  //   ""
  //   "HeaderName: Value\r\n"
  //   "HeaderName1: Value1\r\nHeaderName2: Value2\r\n"
  // Empty concatenatedHeaders are allowed. Header names must be lower-case and values trimmed.
  // Throws std::invalid_argument if the concatenatedHeaders format is invalid (including an upper-case header name).
  HttpResponse(std::size_t additionalCapacity, http::StatusCode code, std::string_view concatenatedHeaders,
               std::string_view body = {}, std::string_view contentType = http::ContentTypeTextPlain)
      : HttpResponse(nullptr, additionalCapacity, code, concatenatedHeaders, body, contentType, Options()) {}

  // --------/
  // GETTERS /
  // --------/

  // Get the current status code stored in this HttpResponse.
  [[nodiscard]] http::StatusCode status() const noexcept;

  // Get the current status code string view stored in this HttpResponse.
  [[nodiscard]] std::string_view statusStr() const noexcept {
    return {_data.data() + kStatusCodeBeg, http::StatusCodeLen};
  }

  // Get the size of the status line including CRLF (with HTTP version, status code, reason if any).
  [[nodiscard]] std::size_t statusLineSize() const noexcept { return statusLineEndPos() + http::CRLF.size(); }

  // Synonym for statusLineSize().
  [[nodiscard]] std::size_t statusLineLength() const noexcept { return statusLineSize(); }

  // Get the current reason stored in this HttpResponse, or an empty string_view if no reason is set.
  [[nodiscard]] std::string_view reason() const noexcept { return {_data.data() + kReasonBeg, reasonLength()}; }

  // Check if a reason phrase is present.
  [[nodiscard]] bool hasReason() const noexcept { return _data[kReasonBeg] != '\n'; }

  // Get the length of the current reason stored in this HttpResponse.
  [[nodiscard]] std::size_t reasonLength() const noexcept {
    return (statusLineEndPos() - kReasonBeg) * static_cast<std::size_t>(hasReason());
  }

  // Synonym for reasonLength().
  [[nodiscard]] std::size_t reasonSize() const noexcept { return reasonLength(); }

  // ---------------/
  // STATUS SETTERS /
  // ---------------/

  // Replaces the status code. Must be a 3 digits integer.
  // Throws std::invalid_argument if the status code is not in the range [100, 999].
  HttpResponse& status(http::StatusCode statusCode) &;

  // Rvalue overload of status(statusCode).
  HttpResponse&& status(http::StatusCode statusCode) && { return std::move(this->status(statusCode)); }

  // ---------------/
  // REASON SETTERS /
  // ---------------/

  // Sets or replace the reason phrase for this instance.
  // Inserting empty reason is allowed - this will remove any existing reason.
  // Throws std::invalid_argument if the reason contains a character not allowed in a header value (such as CR or LF).
  // If the data to be inserted references internal instance memory, the behavior is undefined.
  // Note that in modern HTTP, the reason phrase is optional and often omitted.
  // In HTTP/2, the reason phrase is not transmitted at all.
  HttpResponse& reason(std::string_view reason) &;

  // Rvalue overload of reason(reason).
  HttpResponse&& reason(std::string_view reason) && { return std::move(this->reason(reason)); }

  // ---------------/
  // HEADER SETTERS /
  // ---------------/

  // Inserts or replaces the Location header.
  // If the data to be inserted references internal instance memory, the behavior is undefined.
  HttpResponse& location(std::string_view src) & { return header(http::Location, src); }

  // RValue overload of location(src).
  HttpResponse&& location(std::string_view src) && { return std::move(header(http::Location, src)); }

#ifdef AERONET_ENABLE_PROTOBUF
  // -------------/
  // BODY PARSING /
  // -------------/

  /// Parse the body of this (received) response as the protobuf message T, in the encoding given by its Content-Type
  /// (see ProtoFormatOf()): binary, or ProtoJSON for a message of the full runtime. An empty body is a message with
  /// all its fields at their default value.
  /// Definition lives in <aeronet/http-protobuf.hpp> (include it to use this method).
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  [[nodiscard]] std::expected<T, ProtoParseError> bodyAsProto() const;

  /// Same as bodyAsProto<T>(), but parses into 'msg' (for instance allocated on an Arena), which is replaced.
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  [[nodiscard]] std::expected<void, ProtoParseError> bodyAsProto(T& msg) const;
#endif

 private:
  friend class internal::HttpResponseAccess;
  friend class HttpRequestView;
  friend class HttpResponseTest;
  friend class HttpResponseWriter;  // streaming writer needs access to finalize
#ifdef AERONET_ENABLE_HTTP_SERVER
  friend class internal::Http1Pipeline;
#endif
  friend class Http1WriterTransport;  // HTTP/1.1 transport for streaming
#ifdef AERONET_ENABLE_HTTP2
  friend class http2::Http2ProtocolHandler;
  friend class http2::Http2WriterTransport;
#endif

  // The RFC does not specify a maximum length for the reason phrase, but in practice it should be reasonable.
  // It's not really used by clients, as they mostly rely on the status code instead.
  // We store the header status line on kHeaderPosNbBits bits, so the reason must have a maximum length of
  // 2^kHeaderPosNbBits - 1 - kReasonBeg, minus the lines managed by aeronet before the headers.
  static constexpr std::uint32_t kMaxReasonLength = static_cast<std::uint32_t>(
      (1U << kHeaderPosNbBits) - 1U - kReasonBeg - http::HeaderSize(http::Date.size(), RFC7231DateStrLen) -
      http::HeaderSize(http::Connection.size(), http::keepalive.size()));

  // Size of the head of a response without headers nor body: status line, Date header and final CRLF.
  static constexpr std::size_t kInitialSize =
      kReasonBeg + http::HeaderSize(http::Date.size(), RFC7231DateStrLen) + http::DoubleCRLF.size();
  static_assert(kInitialSize <= kHttpResponseMinInitialCapacity);

  // Capacity of a response head with 'concatenatedHeaders' and, for a non-empty body of 'bodySize' bytes, its body
  // headers. For a non-empty body, 'contentType' is trimmed and checked (it is ignored otherwise).
  static constexpr std::size_t HeadCapacity(std::string_view concatenatedHeaders, std::size_t bodySize,
                                            std::string_view& contentType, bool sendContentLengthHeader) {
    return kInitialSize + concatenatedHeaders.size() +
           (bodySize == 0
                ? 0
                : NeededBodyHeadersSize(bodySize, CheckContentType(contentType).size(), sendContentLengthHeader));
  }

  // Same as above for a response made with 'opts', which may have a Connection line (see ConnectionLineSize()), and
  // body headers starting with a Vary line (see IdentityVaryLineSize()).
  static constexpr std::size_t HeadCapacity(std::string_view concatenatedHeaders, std::size_t bodySize,
                                            std::string_view& contentType, const Options& opts) {
    return HeadCapacity(concatenatedHeaders, bodySize, contentType, opts.sendContentLengthHeader()) +
           ConnectionLineSize(opts) + IdentityVaryLineSize(opts, bodySize);
  }

  // Size of the line "\r\nconnection: close" or "\r\nconnection: keep-alive".
  static constexpr uint32_t ConnectionLineSize(bool isClose) noexcept {
    return static_cast<uint32_t>(
        http::HeaderSize(http::Connection.size(), isClose ? http::close.size() : http::keepalive.size()));
  }

  // Size of the room of the Connection line in the head of a response made with 'opts', 0 if none.
  static constexpr uint32_t ConnectionLineSize(const Options& opts) noexcept {
    return opts.isConnectionLineReserved() ? ConnectionLineSize(opts.isClose()) : 0U;
  }

  // Size of the 'vary: accept-encoding' line written before the body headers of a body of 'bodySize' bytes, 0 if none:
  // the options of a response made by HttpRequestView::makeResponse() for a client accepting no coding, with a body
  // that would be compressed for a client accepting one, have VaryAcceptEncodingListed set (decided once there, where
  // the compression configuration is at hand).
  static constexpr std::size_t IdentityVaryLineSize(const Options& opts, std::size_t bodySize) noexcept {
    return bodySize != 0 && opts.isVaryAcceptEncodingListed()
               ? http::HeaderSize(http::Vary.size(), http::AcceptEncoding.size())
               : 0;
  }

  // Private constructor to avoid allocating memory for the data buffer when not needed immediately.
  // Use with care! All setters currently take the assumption that the internal buffer is allocated.
  explicit constexpr HttpResponse([[maybe_unused]] Check check) noexcept : HttpMessageMutators(check) {}

  // A received response, without body yet: 'reason' is a valid reason phrase (see reason(), not checked), or empty.
  HttpResponse(Check check, std::size_t additionalCapacity, http::StatusCode code, std::string_view reason);

  // Private constructor bypassing checks for internal use only. The response takes the empty buffer 'pRecycledBuffer'
  // (nullptr if none) when it is large enough.
  HttpResponse(RawChars* pRecycledBuffer, std::size_t additionalCapacity, http::StatusCode code,
               std::string_view concatenatedHeaders, std::string_view body, std::string_view contentType, Options opts)
      : HttpMessageMutators(pRecycledBuffer,
                            HeadCapacity(concatenatedHeaders, body.size(), contentType, opts) +
                                (opts.isHeadMethod() ? EmbeddedPayload::kMaxFootprint : body.size()) +
                                additionalCapacity,
                            opts) {
    initHead(code, concatenatedHeaders, body.size(), contentType);
    if (isHead() && !body.empty()) [[unlikely]] {
      // Like body(), a HEAD message only stores the size of its body.
      setHeadSize(body.size());
    } else {
      _data.setEnd(Append(body, _data.end()));
    }
  }

  // Same as above, but capturing 'body' without copy, like body(std::string&&, ...).
  HttpResponse(RawChars* pRecycledBuffer, std::size_t additionalCapacity, http::StatusCode code,
               std::string_view concatenatedHeaders, HttpPayload body, std::string_view contentType, Options opts);

  // Writes the status line, the concatenated headers and, for a non-empty body of 'bodySize' bytes, its body headers.
  // The data ends at the body start, the body itself is left to the caller. The capacity must be large enough, and
  // 'contentType' checked if the body is not empty.
  // Called by the constructors inlined in this header, where constant arguments (content type, body size) fold.
  void initHead(http::StatusCode code, std::string_view concatenatedHeaders, std::size_t bodySize,
                std::string_view contentType);

  // Implementation of initHead(), also inlined in the constructors of http-response.cpp: each gets a copy specialized
  // for its constant arguments (HttpResponse(code) has neither headers nor body to write). 'reason' must be valid.
  AERONET_ALWAYS_INLINE void initHeadInline(http::StatusCode code, std::string_view reason,
                                            std::string_view concatenatedHeaders, std::size_t bodySize,
                                            std::string_view contentType);

  [[nodiscard]] std::string_view headersFlatViewWithDate() const noexcept {
    return {_data.data() + dateHeaderStartPos() + http::CRLF.size(), _data.data() + bodyStartPos() - http::CRLF.size()};
  }

  [[nodiscard]] uint32_t dateHeaderStartPos() const noexcept {
    return static_cast<uint32_t>(headersStartPos() - http::HeaderSize(http::Date.size(), RFC7231DateStrLen));
  }

  // Position of the CRLF ending the status line, followed by the room of the Connection line, if any, then by the Date.
  [[nodiscard]] uint32_t statusLineEndPos() const noexcept { return dateHeaderStartPos() - ConnectionLineSize(_opts); }

  // Moves the bytes from 'pos' (at most dateHeaderStartPos()) to the end of the response by 'diff' bytes.
  void shiftFrom(std::size_t pos, int32_t diff);

  // Writes the Connection line in its room, resized if the persistence of the connection is not the one expected when
  // the response was made (drain begun or body not received since then, response made for another request...).
  void writeReservedConnectionLine(bool isClose);

  // Size of the line added by headerAddLocationUnchecked(): a Location header with the percent-encoded 'location',
  // followed by a '/' if 'addSlash' (and preceded by "/." if it would start with "//").
  [[nodiscard]] static std::size_t LocationHeaderSize(std::string_view location, bool addSlash);

  // Adds a Location header with the percent-encoded 'location', followed by a '/' if 'addSlash'. 'location' is the raw
  // (percent-decoded) target: only its encoded form is written, so it needs no trimming nor validation. A value that
  // would start with "//", which a client reads as another host (RFC 3986 §4.2), starts with "/." instead: the same
  // path on this origin.
  // The response must be freshly made, without body nor Location header, and its capacity must be large enough
  // for LocationHeaderSize(location, addSlash) more bytes: nothing is checked.
  void headerAddLocationUnchecked(std::string_view location, bool addSlash);

  // IMPORTANT: This method finalizes the response by appending reserved headers,
  // and returns the internal buffers stolen from this HttpMessage instance.
  // So this instance must not be used anymore after this call.
  // The status line is always HTTP/1.1: 'version' is the one of the request, which decides the framing and the
  // Connection header of the response.
  // Sets *pBodySize, if not null, to the size of the body to send (see HttpMessage::finalizeForHttp1()).
  HttpMessageData finalizeForHttp1(const char* cachedDateHeader, http::Version version, Options opts,
                                   const ConcatenatedHeaders* pGlobalHeaders, std::size_t minCapturedBodySize,
                                   std::size_t* pBodySize = nullptr);
};

}  // namespace aeronet
