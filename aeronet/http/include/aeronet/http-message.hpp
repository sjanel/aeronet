#pragma once

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "aeronet/amc-type-traits.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/decimal-writer.hpp"
#include "aeronet/direct-compression-mode.hpp"
#include "aeronet/embedded-payload.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-headers-view.hpp"
#include "aeronet/http-message-common.hpp"
#include "aeronet/http-message-data.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/nchars.hpp"
#include "aeronet/ndigits.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/string-trim.hpp"
#include "aeronet/string-view-size-only-sentinel.hpp"
#include "aeronet/time-constants.hpp"

namespace aeronet {

class EncoderContext;
class Http1WriterTransport;
class HttpCodec;
struct CompressionState;

namespace internal {

class HttpResponseAccess;
#ifdef AERONET_ENABLE_HTTP_CLIENT
class ClientConnection;
class UpgradeHandshake;
#endif
#ifdef AERONET_ENABLE_HTTP_SERVER
class Http1Pipeline;
#endif
}  // namespace internal

#ifdef AERONET_ENABLE_HTTP2
namespace http2 {
class Http2WriterTransport;
class Http2ProtocolHandler;
}  // namespace http2
#endif

#ifdef AERONET_ENABLE_GLAZE
namespace detail {
// <aeronet/http-json.hpp> specializes it to true for any T.
template <class T, class = void>
inline constexpr bool kHttpJsonIncluded = false;
}  // namespace detail

/// Satisfied in the files that include <aeronet/http-json.hpp>, which defines the JSON / YAML body helpers that the
/// core headers only declare: calling one without it is a compile error, instead of an undefined reference at link
/// time.
template <class T>
concept HttpJsonIncluded = detail::kHttpJsonIncluded<T>;
#endif

#ifdef AERONET_ENABLE_PROTOBUF
namespace detail {
// <aeronet/http-protobuf.hpp> specializes it to true for any T.
template <class T, class = void>
inline constexpr bool kHttpProtobufIncluded = false;
}  // namespace detail

/// Satisfied in the files that include <aeronet/http-protobuf.hpp>, which defines the protobuf body helpers that the
/// core headers only declare: calling one without it is a compile error, instead of an undefined reference at link
/// time.
template <class T>
concept HttpProtobufIncluded = detail::kHttpProtobufIncluded<T>;
#endif

template <class Derived>
class HttpMessageMutators;

// Internal base class for HttpResponse and HttpRequest, providing common functionality for both request and response
// messages. Their common setters are in HttpMessageMutators, between this class and them.
class HttpMessage {
 private:
  enum class Check : std::uint8_t { Yes, No };

  enum class BodySetContext : std::uint8_t { Inline, Captured, File };

 public:
  // Returns the size needed to store a body with given length and optional content type header.
  // It takes into account the required headers (Content-Type and Content-Length).
  static constexpr std::size_t BodySize(std::size_t bodyLen,
                                        std::size_t contentTypeLen = http::ContentTypeTextPlain.size()) {
    return bodyLen + http::HeaderSize(http::ContentType.size(), contentTypeLen) +
           http::HeaderSize(http::ContentLength.size(), nchars(bodyLen));
  }

  static constexpr std::size_t NeededBodyHeadersSize(std::size_t bodyLen, std::size_t contentTypeLen,
                                                     bool sendContentLengthHeader = true) {
    if (bodyLen == 0) {
      return 0;
    }
    return http::HeaderSize(http::ContentType.size(), contentTypeLen) +
           (sendContentLengthHeader ? http::HeaderSize(http::ContentLength.size(), nchars(bodyLen)) : 0);
  }

  HttpMessage(const HttpMessage& other);

  // Moves are defined inline (like the defaulted ones would be): responses are moved around a lot.
  HttpMessage(HttpMessage&& other) noexcept
      : _data(std::move(other._data)), _posBitmap(other._posBitmap), _opts(other._opts) {
    // The embedded payload (if any) lives inside the heap buffer that _data has just taken over: it is not relocated.
    // `other` must forget it: otherwise its destructor would destroy an object it no longer owns.
    other._opts.resetHasEmbeddedPayload();
  }

  // Reuses the buffer of this message when its capacity is enough.
  // Basic exception guarantee: if an allocation fails, this message is left empty, as if it had been moved from.
  HttpMessage& operator=(const HttpMessage& other);

  HttpMessage& operator=(HttpMessage&& other) noexcept {
    if (this != &other) [[likely]] {
      // Must happen BEFORE _data is overwritten: assigning _data frees our old buffer, and the payload living inside it
      // would be freed without its destructor being called (leaked string/file/...).
      destroyEmbeddedPayload();
      _data = std::move(other._data);
      _posBitmap = other._posBitmap;
      _opts = other._opts;
      other._opts.resetHasEmbeddedPayload();
    }
    return *this;
  }

  ~HttpMessage() { destroyEmbeddedPayload(); }

  // The embedded payload (if any) lives in the heap buffer of _data and _opts only points outside the object: moving a
  // message around is copying its bytes. Inherited by HttpRequest and HttpResponse: they must only add trivially
  // relocatable fields.
  using trivially_relocatable = amc::is_trivially_relocatable<RawChars>::type;

  // --------/
  // GETTERS /
  // --------/

  // Returns true if the HttpMessage is empty (for instance, after being moved-from).
  [[nodiscard]] bool empty() const noexcept { return _data.empty(); }

  // Checks if the given lower-case header key is present. Lower-case literals are checked at compile time;
  // dynamic keys must be normalized before explicitly constructing LowerAsciiKey.
  [[nodiscard]] bool hasHeader(LowerAsciiKey key) const noexcept;

  // Checks if this HttpMessage has a Content-Encoding header.
  [[nodiscard]] bool hasContentEncoding() const noexcept { return _opts.hasContentEncoding(); }

  // Retrieves the value of the first occurrence of the given lower-case header key.
  // If the header is not found, returns std::nullopt.
  // Notes:
  //  - For HttpMessage that started direct automatic streaming compression, 'content-length' will not reflect the
  //    actual body length before the finalization.
  [[nodiscard]] std::optional<std::string_view> headerValue(LowerAsciiKey key) const noexcept;

  // Same as headerValue(), but returns an empty string_view instead of std::nullopt if the header is not found.
  // To distinguish between missing and present-but-empty header values, use headerValue().
  [[nodiscard]] std::string_view headerValueOrEmpty(LowerAsciiKey key) const noexcept;

  // Get a contiguous view of the current headers stored in this HttpMessage. Header names are lower-case and each
  // header line is formatted as: name + ": " + value + CRLF. If no headers are present, it returns an empty view.
  // For an HttpResponse, the returned view does not include the Date header, managed by aeronet.
  [[nodiscard]] std::string_view headersFlatView() const noexcept {
    return {_data.data() + headersStartPos() + http::CRLF.size(), _data.data() + bodyStartPos() - http::CRLF.size()};
  }

  // Return a non-allocating, iterable view over headers.
  // Each element is a HeaderView with a lower-case name and a value string_view.
  // Usage example:
  //   for (const auto &[name, value] : response.headers()) {
  //       process(name, value);
  //   }
  [[nodiscard]] HeadersView headers() const noexcept { return HeadersView(headersFlatView()); }

  // Get the total size of all headers, counting exactly one CRLF per header line (excluding final CRLF before body).
  // For an HttpResponse, the returned size will include the Date header, managed by aeronet.
  [[nodiscard]] std::size_t headersSize() const noexcept {
    return bodyStartPos() - headersStartPos() - http::DoubleCRLF.size() +
           (_opts.isHttpRequest() ? 0 : http::HeaderSize(http::Date.size(), RFC7231DateStrLen));
  }

  // Synonym for headersSize().
  [[nodiscard]] std::size_t headersLength() const noexcept { return headersSize(); }

  // Get the size of the head (status line + headers), excluding body, but with final CRLF before body.
  [[nodiscard]] std::size_t headSize() const noexcept { return bodyStartPos(); }

  // Synonym for headSize().
  [[nodiscard]] std::size_t headLength() const noexcept { return headSize(); }

  // Get a view of the current in memory body (no file) stored in this HttpMessage.
  // The returned view will be empty if there is either no body, or a file body.
  [[nodiscard]] std::string_view bodyInMemory() const noexcept;

  // Get the current file stored in this HttpMessage, or nullptr if no file is set.
  [[nodiscard]] const File* fileImpl() const noexcept;

  // Checks if this HttpMessage has a body (either inlined, captured or file).
  [[nodiscard]] bool hasBody() const noexcept { return _opts.hasEmbeddedPayload() || hasBodyInlined(); }

  // Checks if this HttpMessage has a body in memory (either internal buffer or captured, but no file).
  [[nodiscard]] bool hasBodyInMemory() const noexcept { return hasBodyCaptured() || hasBodyInlined(); }

  // Checks if this HttpMessage has a non-empty inlined body (appended to the main buffer after headers).
  [[nodiscard]] bool hasBodyInlined() const noexcept {
    return !_opts.hasEmbeddedPayload() && bodyStartPos() < _data.size();
  }

  // Check if this HttpMessage has a captured body (no file).
  [[nodiscard]] bool hasBodyCaptured() const noexcept {
    return _opts.hasEmbeddedPayload() && getHttpPayload()->hasCapturedBody();
  }

  // Check if this HttpMessage has a file payload.
  [[nodiscard]] bool hasBodyFile() const noexcept {
    return _opts.hasEmbeddedPayload() && getHttpPayload()->isFilePayload();
  }

  // Get the length of the current body stored in this HttpMessage, if any (including file).
  [[nodiscard]] std::size_t bodyLength() const noexcept;

  // Synonym for bodyLength().
  [[nodiscard]] std::size_t bodySize() const noexcept { return bodyLength(); }

  // Get the length of the current inlined or captured (but no file) body stored in this HttpMessage.
  [[nodiscard]] std::size_t bodyInMemoryLength() const noexcept {
    return hasBodyCaptured() ? (getHttpPayload()->size() - trailersSize()) : bodyInlinedLength();
  }

  // Synonym for bodyInMemoryLength().
  [[nodiscard]] std::size_t bodyInMemorySize() const noexcept { return bodyInMemoryLength(); }

  // Total size of the HttpMessage when serialized, excluding file payload size (if any).
  [[nodiscard]] std::size_t sizeInMemory() const noexcept {
    return wireDataSize() + (_opts.hasEmbeddedPayload() ? getHttpPayload()->size() : 0UL);
  }

  // Get the current size of the message bytes stored in the internal buffer (head, inline body and trailers if any).
  [[nodiscard]] std::size_t sizeInlined() const noexcept { return wireDataSize(); }

  // Get the current capacity of the internal buffer.
  [[nodiscard]] std::size_t capacityInlined() const noexcept { return _data.capacity(); }

  // Get the length of the current inlined body stored in this HttpMessage.
  [[nodiscard]] std::size_t bodyInlinedLength() const noexcept {
    if (hasBodyInlined()) {
      return _data.size() - bodyStartPos() - trailersSize();
    }
    return 0;
  }

  // Synonym for bodyInlinedLength().
  [[nodiscard]] std::size_t bodyInlinedSize() const noexcept { return bodyInlinedLength(); }

  // Returns the current direct compression mode for this HttpMessage.
  [[nodiscard]] DirectCompressionMode directCompressionModeImpl() const noexcept {
    return _opts._directCompressionMode;
  }

  // Checks if the given lower-case trailer key is present.
  [[nodiscard]] bool hasTrailer(LowerAsciiKey key) const noexcept;

  // Retrieves the value of the first occurrence of the given lower-case trailer key.
  // If the trailer is not found, returns std::nullopt.
  [[nodiscard]] std::optional<std::string_view> trailerValue(LowerAsciiKey key) const noexcept;

  // Get the total size of all trailers, counting exactly one CRLF per trailer line.
  [[nodiscard]] std::size_t trailersSize() const noexcept { return _opts._trailerLen; }

  // Synonym for trailersSize().
  [[nodiscard]] std::size_t trailersLength() const noexcept { return trailersSize(); }

  // Retrieves the value of the first occurrence of the given lower-case trailer key.
  // If the trailer is not found, returns an empty string_view.
  // To distinguish between missing and present-but-empty trailer values, use trailerValue().
  [[nodiscard]] std::string_view trailerValueOrEmpty(LowerAsciiKey key) const noexcept;

  // Get a view of the current trailers stored in this HttpMessage, starting at the first trailer key (if any).
  // Trailer names are lower-case and each line is formatted as: name + ": " + value + CRLF.
  // If no trailers are present, it returns an empty view.
  [[nodiscard]] std::string_view trailersFlatView() const noexcept {
    return hasBodyCaptured() ? externalTrailers() : internalTrailers();
  }

  // Return a non-allocating, iterable view over trailer headers.
  // Each element is a HeaderView with a lower-case name and a value string_view.
  // Usage example:
  //   for (const auto &[name, value] : response.headers()) {
  //       process(name, value);
  //   }
  [[nodiscard]] HeadersView trailers() const noexcept { return HeadersView(trailersFlatView()); }

  // Pre-allocate internal buffer capacity to avoid multiple allocations when building the response with headers and
  // inlined body.
  // The capacity should be enough to hold the entire response (status line, headers, body if inlined, trailers and the
  // CRLF chars) to avoid reallocations.
  void reserve(std::size_t capacity);

 protected:
  template <std::integral T>
  class IntegralCharBuffer {
   public:
    explicit IntegralCharBuffer(T value) : _end(WriteInt(_buf, value, ndigits(value))) {}

    operator std::string_view() const { return {_buf, _end}; }  // NOLINT(*-explicit-constructor)

   private:
    char _buf[std::numeric_limits<T>::digits10 + 1U + static_cast<std::size_t>(std::is_signed_v<T>)];
    char* _end;
  };

  // ---------------/
  // HEADER SETTERS /
  // ---------------/

  // Append a header line (duplicates allowed, fastest path). The name must be lower-case; literals are checked at
  // compile time through LowerAsciiKey.
  // No scan over existing headers. Prefer this when duplicates are OK or when constructing headers once.
  // Header name and value must be valid per HTTP specifications.
  // A reserved header throws std::invalid_argument: for a response, any header for which IsReservedResponseHeader is
  // true, for a request, any header for which IsReservedOrForbiddenRequestHeader is true.
  //  - Content-Type should be set along with the body methods
  //  - Content-Length is managed by the library and should not be set manually.
  // Similarly, 'Content-Encoding' header cannot be changed while a body is already set. Doing so will throw
  // std::logic_error.
  // If the data to be inserted references internal instance memory, the behavior is undefined.
  void headerAddLineImpl(LowerAsciiKey key, std::string_view value);

  // Convenient overload adding a header whose value is numeric.
  void headerAddLineImpl(LowerAsciiKey key, std::integral auto value) {
    headerAddLineImpl(key, IntegralCharBuffer<decltype(value)>(value));
  }

  // Same as headerAddLineImpl(), with the value written in place by 'writer' instead of copied: 'writer' is called with
  // the start of the value, and returns the number of bytes it wrote, at most 'maxValueLen' (writing more is undefined
  // behavior). It must not access this HttpMessage. Writing 0 bytes adds the header with an empty value.
  // The written value is checked as a given one: its surrounding whitespace is trimmed, and an invalid value throws
  // std::invalid_argument. The header name is checked before 'writer' is called. If anything throws (including
  // 'writer'), the HttpMessage is left unchanged.
  // Only before the body: throws std::logic_error once a body is set.
  template <class Writer>
    requires std::is_invocable_r_v<std::size_t, Writer, char*>
  void headerInlineAddLineImpl(LowerAsciiKey key, std::size_t maxValueLen, Writer&& writer) {
    auto valueWriter = [&writer](char* out) -> std::size_t { return std::invoke(std::forward<Writer>(writer), out); };
    headerInlineAddLineErased(key, maxValueLen, HttpPayload::WriterRef(valueWriter));
  }

  // Append 'value' to an existing header value, separated with 'sep', or call headerAddLine(key, value) if header
  // is missing. Example, from an empty HttpMessage, calling successively
  //   headerAppendValueImpl("accept", "text/html", ", ")
  //   headerAppendValueImpl("accept", "application/json", ", ")
  // will produce:
  //   "accept: text/html"
  //   "accept: text/html, application/json"
  // Same rules as headerAddLineImpl() for the header name (invalid, or reserved for a request or a response, also when
  // present, such as the Host of a request) and 'Content-Encoding'.
  void headerAppendValueImpl(LowerAsciiKey key, std::string_view value, std::string_view sep = ", ");

  // Convenient overload appending a numeric value.
  void headerAppendValueImpl(LowerAsciiKey key, std::integral auto value, std::string_view sep = ", ") {
    headerAppendValueImpl(key, IntegralCharBuffer<decltype(value)>(value), sep);
  }

  // Same as headerAppendValueImpl(key, value, ", "), unless the comma-separated list of the header (all its lines)
  // already has the element 'value', compared case-insensitively - it is meant for lists of tokens and field names
  // (Vary, Connection, Cache-Control...). For 'vary', the wildcard '*' already has every element (RFC 9110 §12.5.5).
  // 'value' is a single element. Same rules as headerAppendValueImpl() for the reserved headers.
  void headerAppendValueIfAbsentImpl(LowerAsciiKey key, std::string_view value);

  // Add or replace first header 'key' with 'value'.
  // Performs a case-sensitive linear scan (slower than headerAddLine()) over normalized lower-case header names.
  // The header name and value must be valid per HTTP specifications.
  // As for 'headerAddLine()', an invalid or reserved header name throws std::invalid_argument, but for the Host of a
  // request, which is replaced.
  void headerImpl(LowerAsciiKey key, std::string_view value);

  // Convenient overload setting a header to a numeric value.
  void headerImpl(LowerAsciiKey key, std::integral auto value) {
    headerImpl(key, IntegralCharBuffer<decltype(value)>(value));
  }

  // Remove the last occurrence of the header with the given lower-case key. If the header is not found, the
  // HttpMessage is not modified.
  // Content-type and Content-Length headers cannot be removed (the call does nothing), as they are managed by aeronet
  // based on the body content. Removing 'Content-Encoding' while a body is set throws std::logic_error.
  void headerRemoveLineImpl(LowerAsciiKey key);

  // Remove all the occurrences of the header with the given lower-case key, in a single pass over the headers. If the
  // header is not found, the HttpMessage is not modified.
  // Same rules as headerRemoveLineImpl() for 'Content-Type', 'Content-Length' and 'Content-Encoding'.
  void headerRemoveAllLinesImpl(LowerAsciiKey key);

  // Remove the first 'value' from the last header with the given lower-case key. If the value is the only one for the
  // header, the whole header line is removed. If there are
  // multiple values for the header, only the first specified value is removed (starting from the beginning) and the
  // other values are kept, according to the split made by given 'sep'. If the header or value is not found, the
  // HttpMessage is not modified. Separator must not be empty, and should be the same as the one used in
  // headerAppendValue() for the same header. The behavior is undefined if the header values can contain the separator
  // string.
  // Same rules as headerRemoveLineImpl() for 'Content-Type', 'Content-Length' and 'Content-Encoding'.
  void headerRemoveValueImpl(LowerAsciiKey key, std::string_view value, std::string_view sep = ", ");

  // -------------/
  // BODY SETTERS /
  // -------------/

  // Assigns the given body to this HttpMessage, along with the given content type value.
  // Empty body is allowed - this will remove any existing body.
  // The whole buffer is copied internally in the HttpMessage. If the body is large, prefer the capture by value of
  // body() overloads to avoid a copy (and possibly an allocation).
  // If the HttpMessage is eligible for direct compression (see directCompressionModeImpl()), the body will be
  // compressed in-place in the internal buffer.
  // If content-type is omitted, it will be set to "text/plain" by default.
  // If the Body referencing internal memory of this HttpMessage is undefined behavior.
  void bodyImpl(std::string_view body, std::string_view contentType = http::ContentTypeTextPlain) {
    setBodyHeaders(contentType, body.size(), BodySetContext::Inline);
    setBodyInternal(body);
    // setBodyHeaders drops any previous embedded payload
    assert(!_opts.hasEmbeddedPayload());
    if (isHead() && !body.empty()) {
      setHeadSize(body.size());
    }
  }

  // Capture the body to avoid a copy.
  // Requires an rvalue reference to avoid accidental copies of std::string.
  // The body is simply moved into this HttpMessage without any copy until the transport layer (if no compression
  // happens). Empty body is allowed - this will remove any existing body. The content type must be valid. Defaults to
  // "text/plain".
  // 'bodyAppendImpl()' and 'bodyInlineAppend()' append in place to the captured std::string, without copying the
  // captured data (unless the string reallocates).
  void bodyImpl(std::string&& body, std::string_view contentType = http::ContentTypeTextPlain) {
    setBodyHeaders(contentType, body.size(), BodySetContext::Captured);
    setBodyInternal(std::string_view{});
    setCapturedPayload(std::move(body));
  }

  // Same as above, but with a vector of char for the body, and 'application/octet-stream' as the default content type.
  void bodyImpl(std::vector<char>&& body, std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    setBodyHeaders(contentType, body.size(), BodySetContext::Captured);
    setBodyInternal(std::string_view{});
    setCapturedPayload(std::move(body));
  }

  // Same as above, but with a vector of byte for the body, and 'application/octet-stream' as the default content type.
  void bodyImpl(std::vector<std::byte>&& body, std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    setBodyHeaders(contentType, body.size(), BodySetContext::Captured);
    setBodyInternal(std::string_view{});
    setCapturedPayload(std::move(body));
  }

  // Same as above, but with a unique_ptr to a char array with its size, and 'application/octet-stream' as the default
  // content type.
  // The behavior is undefined if the char buffer actual size is different from the provided size.
  // The body is moved into this HttpMessage without any copy until the transport layer (if no compression happens).
  // Empty body is allowed (size=0) - this will remove any existing body. The content type must be valid. Defaults to
  // 'application/octet-stream'.
  // If 'bodyAppendImpl()' or 'bodyInlineAppend()' is called after this, aeronet will automatically allocate a buffer
  // and copy the captured body into it before appending the new data.
  void bodyImpl(std::unique_ptr<char[]> body, std::size_t size,
                std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    setBodyHeaders(contentType, size, BodySetContext::Captured);
    setBodyInternal(std::string_view{});
    setCapturedPayload(std::move(body), size);
  }

  // Same as body(std::unique_ptr<char[]>, ...), but with a unique_ptr to a byte array for the body.
  void bodyImpl(std::unique_ptr<std::byte[]> body, std::size_t size,
                std::string_view contentType = http::ContentTypeApplicationOctetStream) {
    setBodyHeaders(contentType, size, BodySetContext::Captured);
    setBodyInternal(std::string_view{});
    setCapturedPayload(std::move(body), size);
  }

  // Sets the body of this HttpMessage to point to a static buffer.
  // This can be useful for large static content like HTML pages, images, etc. that are known at compile time and have a
  // lifetime that exceeds the HttpMessage, until its data is conveyed to the transport layer.
  // Internally, this will capture the provided std::string_view.
  // With Linux MSG_ZEROCOPY (see HttpServerConfig::zerocopyMode), the kernel reads the buffer of a response until the
  // client acknowledged it, after the response was written: it must stay valid and unchanged (static data).
  // Note that if bodyAppendImpl() or bodyInlineAppend() is called after bodyStaticImpl(), aeronet will automatically
  // allocate a buffer.
  void bodyStaticImpl(std::string_view staticBody, std::string_view contentType = http::ContentTypeTextPlain) {
    setBodyHeaders(contentType, staticBody.size(), BodySetContext::Captured);
    setBodyInternal(std::string_view{});
    setCapturedPayload(staticBody);
  }

  // Appends data to the body (internal or captured) from a `std::string_view`.
  // Not compatible with captured file bodies, it will throw std::logic_error if the current body is a file.
  // - If `body` is empty this call is a no-op - it appends nothing and does NOT clear any existing body.
  //   To clear the body explicitly use `body("")` or one of the `body(...)` overloads with an empty value.
  // - `contentType` is optional. If non-empty it replaces the current Content-Type header.
  //   If empty and no Content-Type header exists yet, the header is set to
  //   `text/plain` only when the appended data is non-empty.
  // - Safe to call multiple times; data is appended to any existing inline body.
  // Trailers should not be added before calling this method.
  // It is compatible with direct compression mode if activated for this HttpMessage, and will internally use streaming
  // compression.
  void bodyAppendImpl(std::string_view body, std::string_view contentType = {});

  // Same as string_view-based append, but accepts a span of bytes, and defaults content type to
  // 'application/octet-stream' if not specified and body is non-empty.
  void bodyAppendImpl(std::span<const std::byte> body, std::string_view contentType = {}) {
    if (!body.empty() && contentType.empty()) {
      contentType = http::ContentTypeApplicationOctetStream;
    }
    bodyAppendImpl(std::string_view{reinterpret_cast<const char*>(body.data()), body.size()}, contentType);
  }

  // Sets (overwrites) the inline body directly from a writer callback up to 'maxLen' bytes.
  // 'writer' provides as a single argument the start of the buffer where to write body data and
  // should return the actual number of bytes written (should be <= 'maxLen').
  // Unlike bodyInlineAppend, this method replaces any existing body from the start.
  // If body was previously captured (e.g., via body(std::string)), this will erase it.
  // If trailers exist, this will throw std::logic_error.
  // It is undefined behavior to write more than 'maxLen' bytes of data into the writer (for one call).
  // This is an efficient way to set the inline body as it avoids copies and uses exact capacity reservation
  // (no exponential growth).
  // However, it is not compatible with direct automatic compression because the zero-copy would not be guaranteed.
  // To append to an existing body instead, use bodyInlineAppend. If ContentType is non-empty,
  // it replaces current body content type. Otherwise, initializes content type based on writer pointer type:
  //   - std::byte* writer → 'application/octet-stream'
  //   - char* writer → 'text/plain'
  template <class Writer>
  void bodyInlineSet(std::size_t maxLen, Writer&& writer, std::string_view contentType = {}) {
    using W = std::remove_reference_t<Writer>;
    bodyPrecheckContentType(contentType);

    if (contentType.empty()) {
      // Determine default content type based on writer signature
      if constexpr (std::is_invocable_r_v<std::size_t, W, std::byte*>) {
        contentType = http::ContentTypeApplicationOctetStream;
      } else if constexpr (std::is_invocable_r_v<std::size_t, W, char*>) {
        contentType = http::ContentTypeTextPlain;
      } else {
        static_assert(false, "Writer must be callable with either (char*) or (std::byte*) and return std::size_t");
      }
    }

    if (hasBodyHeaders()) {
      removeBodyAndItsHeaders();
    }

    std::size_t bodyHeadersSize = http::HeaderSize(http::ContentType.size(), contentType.size());
    // For HEAD, the written bytes are dropped and replaced by an embedded size-only payload.
    const std::size_t bodyCapacity = maxLen + (isHead() ? EmbeddedPayload::kMaxFootprint : 0UL);
    char* pData;
#ifdef AERONET_ENABLE_HTTP2
    if (_opts.sendContentLengthHeader()) {
#endif
      const auto maxLenNbDigits = ndigits(maxLen);
      bodyHeadersSize += http::HeaderSize(http::ContentLength.size(), maxLenNbDigits);

      // Reserve exact capacity (no exponential growth)
      _data.ensureAvailableCapacity(bodyHeadersSize + bodyCapacity);

      pData = addContentTypeAndContentLengthHeaders(contentType, maxLen, maxLenNbDigits);
#ifdef AERONET_ENABLE_HTTP2
    } else {
      // Reserve exact capacity (no exponential growth)
      _data.ensureAvailableCapacity(bodyHeadersSize + bodyCapacity);

      pData = addContentTypeHeader(contentType);
    }
#endif

    // Call writer at body start position
    std::size_t written;
    if constexpr (std::is_invocable_r_v<std::size_t, W, std::byte*>) {
      written = std::invoke(std::forward<Writer>(writer), reinterpret_cast<std::byte*>(pData));
    } else {
      written = std::invoke(std::forward<Writer>(writer), pData);
    }

    if (written == 0) {
      // nothing was written - erase body headers added just above (content-type + content-length if added)
      _data.setSize(_data.size() - bodyHeadersSize - inlinedBodyAndTrailersLen());
      CopyFixed<http::CRLF>(_data.end() - http::CRLF.size());
      setBodyStartPos(_data.size());
    } else {
      // Set final size
      if (isHead()) {
        // Content-Length must be updated before the size-only payload is embedded after the head.
        replaceContentLengthValueNoRealloc(written);
        setHeadSize(written);
      } else {
        _data.setEnd(pData + written);
        replaceContentLengthValueNoRealloc(written);
      }
    }
  }

  // Appends directly inside the body up to 'maxLen' bytes of data.
  // 'writer' provides as a single argument the start of the buffer where to append body data and
  // should return the actual number of bytes written (should be <= 'maxLen').
  // It is undefined behavior to write more than 'maxLen' bytes of data into the writer (for one call).
  // This is an efficient way to set the inline body as it avoids copies and limits allocations.
  // Growing of the internal buffer is exponential.
  // You can call this method several times (it will append data to existing inline body).
  // If the body was captured (e.g. via body(std::string&&)), the data is written in place at the end of the captured
  // buffer: a std::string or a vector keeps its buffer (the 'maxLen' new bytes of a vector are zero-filled first), a
  // static body or a unique_ptr buffer is first copied once into an internal buffer, as it cannot grow.
  // If the body is a file, this will throw std::logic_error.
  // It also works when direct automatic compression is active, but loses its zero-copy property in that case:
  // the writer's raw bytes are first staged in a scratch area, then compressed into their final position.
  // To erase the body, call 'body' with an empty buffer.
  // ContentType is optional - if non-empty, it replaces current body content type.
  // Otherwise, initializes content type to 'application/octet-stream' if content type is not already set.
  template <class Writer>
  void bodyInlineAppend(std::size_t maxLen, Writer&& writer, std::string_view contentType = {}) {
    using W = std::remove_reference_t<Writer>;

    HttpPayload* pPayload = _opts.hasEmbeddedPayload() ? getHttpPayload() : nullptr;
    if (pPayload != nullptr && !pPayload->isSizeOnly()) [[unlikely]] {
      auto charWriter = [&writer](char* out) -> std::size_t {
        if constexpr (std::is_invocable_r_v<std::size_t, W, std::byte*>) {
          return std::invoke(std::forward<Writer>(writer), reinterpret_cast<std::byte*>(out));
        } else {
          return std::invoke(std::forward<Writer>(writer), out);
        }
      };
      bodyCapturedAppend(maxLen, HttpPayload::WriterRef(charWriter), contentType);
      return;
    }
    prepareBodyAppend(contentType);

    // Accept writers callable as either: std::size_t(char*) or std::size_t(std::byte*)
    // and select a sensible default Content-Type based on the pointer type.
    std::string_view defaultContentType;
    if constexpr (std::is_invocable_r_v<std::size_t, W, std::byte*>) {
      defaultContentType = http::ContentTypeApplicationOctetStream;
    } else if constexpr (std::is_invocable_r_v<std::size_t, W, char*>) {
      defaultContentType = http::ContentTypeTextPlain;
    } else {
      static_assert(false, "Writer must be callable with either (char*) or (std::byte*) and return std::size_t");
    }

    const std::size_t contentTypeValueSize = contentType.empty() ? defaultContentType.size() : contentType.size();
    const std::size_t oldBodyLen = pPayload != nullptr ? pPayload->size() : inlinedBodyAndTrailersLen();
    const std::size_t maxBodyLen = oldBodyLen + maxLen;

    // Remove embedded size only payload if any, we stored its size in oldBodyLen.
    destroyEmbeddedPayload();

    std::size_t bodyHeadersSize = http::HeaderSize(http::ContentType.size(), contentTypeValueSize);
    if (_opts.sendContentLengthHeader()) {
      const auto nCharsMaxBodyLen = nchars(maxBodyLen);
      bodyHeadersSize += http::HeaderSize(http::ContentLength.size(), nCharsMaxBodyLen);
    }

    std::size_t neededCapacity = bodyHeadersSize + maxLen;
    if (isHead()) {
      // the written bytes are dropped and replaced by an embedded size-only payload
      neededCapacity += EmbeddedPayload::kMaxFootprint;
    } else if (_opts.isAutomaticDirectCompression()) {
      // Not ideal - we started a streaming compression and client now calls bodyInlineAppend which is not compatible
      // with direct compression's zero-copy path. So instead we let the writer write its raw bytes into a scratch
      // area of size 'maxLen' just past the real body position, then compress that chunk in place into its final
      // spot. Still correct (compression is incremental, same as the zero-copy path), just not zero-copy.
      neededCapacity += maxLen;
    }

    _data.ensureAvailableCapacityExponential(neededCapacity);

    bodyAppendUpdateHeaders(contentType, defaultContentType, maxBodyLen, oldBodyLen != 0);

    char* first = _data.end() + (maxLen * static_cast<std::size_t>(_opts.isAutomaticDirectCompression()));

    std::size_t written;
    if constexpr (std::is_invocable_r_v<std::size_t, W, std::byte*>) {
      written = std::invoke(std::forward<Writer>(writer), reinterpret_cast<std::byte*>(first));
    } else {
      written = std::invoke(std::forward<Writer>(writer), first);
    }

    if (written == 0) {
      // No data written, remove the content-type header we just added if there is no body
      if (oldBodyLen == 0 && !_opts.isAutomaticDirectCompression()) {
        // erase body headers added above (content-type and content-length if added)
        _data.setSize(_data.size() - bodyHeadersSize);

        CopyFixed<http::CRLF>(_data.end() - http::CRLF.size());
        adjustBodyStartNoCheck(-static_cast<int64_t>(bodyHeadersSize));
      } else {
        // we need to restore the previous content-length value
        replaceContentLengthValueNoRealloc(maxBodyLen - (maxLen - written));
        if (isHead() && oldBodyLen != 0) {
          setHeadSize(oldBodyLen);  // the size-only payload was dropped above
        }
      }
    } else if (isHead()) {
      replaceContentLengthValueNoRealloc(maxBodyLen - (maxLen - written));
      setHeadSize(written + oldBodyLen);
    } else {
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
      if (_opts.isAutomaticDirectCompression()) {
        // The Content-Length value counts the raw bytes, as for bodyAppend(): it is only rewritten at finalization,
        // and never needs more digits than reserved above.
        appendEncodedFromScratchOrThrow(maxLen, written);
      } else {
        _data.addSize(written);
      }
#else
      _data.addSize(written);
#endif
      replaceContentLengthValueNoRealloc(maxBodyLen - (maxLen - written));
    }
  }

  void fileImpl(File fileObj, std::size_t offset, std::size_t length, std::string_view contentType = {});

  void trailerAddLineImpl(LowerAsciiKey name, std::string_view value);

  // Convenient overload adding a trailer whose value is numeric.
  void trailerAddLineImpl(LowerAsciiKey key, std::integral auto value) {
    trailerAddLineImpl(key, IntegralCharBuffer<decltype(value)>(value));
  }

#ifdef AERONET_ENABLE_GLAZE
  template <class T>
    requires HttpJsonIncluded<T>  // #include <aeronet/http-json.hpp>
  void bodyJson(const T& obj);

  /// Serialize 'obj' as YAML directly into the response body (Content-Type: text/yaml).
  /// Avoids intermediate copies: Glaze writes into a std::string which is then moved into the body.
  /// Throws std::runtime_error on serialization failure (e.g. from a faulty custom Glaze serializer).
  /// Definition lives in <aeronet/http-json.hpp> (include it to use this method).
  template <class T>
    requires HttpJsonIncluded<T>  // #include <aeronet/http-json.hpp>
  void bodyYaml(const T& obj);
#endif

#ifdef AERONET_ENABLE_PROTOBUF
  // Serializes the protobuf message 'msg' in its binary encoding directly into the inline body.
  // Definition lives in <aeronet/http-protobuf.hpp> (include it to use this method).
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  void bodyProto(const T& msg, std::string_view contentType);

#ifndef AERONET_PROTOBUF_LITE
  // Serializes the protobuf message 'msg' as ProtoJSON into a captured body.
  // Definition lives in <aeronet/http-protobuf.hpp> (include it to use this method).
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  void bodyProtoJson(const T& msg, std::string_view contentType);
#endif
#endif

 private:
  template <class Derived>
  friend class HttpMessageMutators;
  friend class internal::HttpResponseAccess;
  friend class Http1WriterTransport;
  friend class HttpRequestView;
  friend class HttpResponseTest;
  friend class HttpResponse;
  friend class HttpResponseWriter;
  friend class HttpCodec;
#ifdef AERONET_ENABLE_HTTP_SERVER
  friend class internal::Http1Pipeline;
#endif
#ifdef AERONET_ENABLE_HTTP2
  friend class http2::Http2WriterTransport;
  friend class http2::Http2ProtocolHandler;
#endif
#ifdef AERONET_ENABLE_HTTP_CLIENT
  friend class internal::ClientConnection;
  friend class internal::UpgradeHandshake;
  friend class HttpClient;
  friend class HttpRequest;
  friend class Http1ResponseParser;
  friend class HttpRequestTest;
#endif

  [[nodiscard]] constexpr bool isHead() const noexcept { return _opts.isHeadMethod(); }

  void setHeadSize(std::size_t size) {
    // A size-only payload must never be empty: an embedded payload implies that the body headers are present.
    assert(size != 0);
    // Use a non-null sentinel so MSVC debug mode doesn't assert on string_view(nullptr, size).
    setEmbeddedPayload(HttpPayload(SvSizeOnlyView(size)));
  }

  // Adds the header line 'key: value' without any check: at the end of the headers, or just before the body headers
  // (Content-Type and Content-Length) when they are present.
  void headerAddLineUnchecked(LowerAsciiKey key, std::string_view value);

  // headerInlineAddLineImpl() with a type-erased writer, so that it is compiled once.
  void headerInlineAddLineErased(LowerAsciiKey key, std::size_t maxValueLen, HttpPayload::WriterRef writer);

  // Warning: this method should only be called if the header already exists.
  void overrideHeaderUnchecked(const char* oldValueFirst, const char* oldValueLast, std::string_view newValue);

  // Appends 'sep' then 'value' to the existing header value ending at 'valueLast', without any check.
  void appendHeaderValueUnchecked(const char* valueLast, std::string_view value, std::string_view sep);

  void setCapturedPayload(auto payload) {
    if (payload.empty()) {
      destroyEmbeddedPayload();
    } else if (isHead()) {
      setHeadSize(payload.size());
    } else {
      setEmbeddedPayload(HttpPayload(std::move(payload)));
    }
  }

  void setCapturedPayload(auto payload, std::size_t size) {
    if (size == 0) {
      destroyEmbeddedPayload();
    } else if (isHead()) {
      setHeadSize(size);
    } else {
      setEmbeddedPayload(HttpPayload(std::move(payload), size));
    }
  }

  [[nodiscard]] std::string_view internalTrailers() const noexcept {
    const std::size_t trailersSize = this->trailersSize();
    return {_data.data() + wireDataSize() - trailersSize, trailersSize};
  }

  [[nodiscard]] std::string_view externalTrailers() const noexcept {
    assert(_opts.hasEmbeddedPayload());
    const HttpPayload* pPayload = getHttpPayload();
    const std::string_view sv = pPayload->view();
    const std::size_t trailersSize = this->trailersSize();
    return {sv.data() + sv.size() - trailersSize, trailersSize};
  }

  // Check if this HttpMessage has either no body, or an inline body stored in its internal buffer.
  [[nodiscard]] bool hasNoExternalPayload() const noexcept { return !_opts.hasEmbeddedPayload(); }

  // Check if the body headers (Content-Type, and Content-Length if sent) are present.
  // Invariant: an embedded payload (captured, file or HEAD size-only) always comes with its body headers, even when its
  // length is 0 (empty file).
  [[nodiscard]] bool hasBodyHeaders() const noexcept { return hasBody() || _opts.isAutomaticDirectCompression(); }

  [[nodiscard]] constexpr std::size_t inlinedBodyAndTrailersLen() const noexcept {
    return wireDataSize() - bodyStartPos();
  }

  void setBodyHeaders(std::string_view contentTypeValue, std::size_t newBodySize, BodySetContext context);

  void setBodyInternal(std::string_view newBody);

  // Same as bodyImpl(), without direct compression.
  void setUncompressedBody(std::string_view body, std::string_view contentType);

  // Whether the encoder still has to end the body: of an open direct compression (see Options::compressesBodyAtOnce()),
  // that the first trailer ends when there is one (see trailerAddLineImpl()).
  [[nodiscard]] bool hasBodyToFinalize() const noexcept {
    return _opts.hasOpenDirectCompression() && trailersSize() == 0;
  }

  void finalizeHeadersAndBody();

  // Simple bitmap class to pass finalization options with strong typing and better readability (passing several bools
  // is easy to get it wrong).
  class Options {
   public:
    using BmpType = uint16_t;

    static constexpr BmpType Close = 1U << 0U;
    static constexpr BmpType AddTrailerHeader = 1U << 1U;
    static constexpr BmpType IsHeadMethod = 1U << 2U;
    static constexpr BmpType Prepared = 1U << 3U;
    static constexpr BmpType AddVaryAcceptEncoding = 1U << 4U;
    static constexpr BmpType HasContentEncoding = 1U << 5U;
    static constexpr BmpType AutomaticDirectCompression = 1U << 6U;
    static constexpr BmpType StreamingBody = 1U << 7U;
    static constexpr BmpType IsHttpRequest = 1U << 8U;
    static constexpr BmpType HasProxy = 1U << 9U;
    static constexpr BmpType DoNotSendContentLengthHeader = 1U << 10U;
    static constexpr BmpType HasEmbeddedPayload = 1U << 11U;
    // The Vary header lists accept-encoding: the server wrote it with the body headers of a response to a client
    // accepting no coding, or found it there (see identityVariantVaries()). Set by HttpRequestView::makeResponse() for
    // a body given to the constructor, which then writes the line (see HttpResponse::IdentityVaryLineSize()).
    static constexpr BmpType VaryAcceptEncodingListed = 1U << 12U;
    // See compressesBodyAtOnce(), which holds for all requests too.
    static constexpr BmpType CompressBodyAtOnce = 1U << 13U;
    // See reserveConnectionLine().
    static constexpr BmpType ConnectionLineReserved = 1U << 14U;

    Options() noexcept = default;

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    Options(CompressionState& compressionState, Encoding expectedEncoding);
#endif

    [[nodiscard]] constexpr bool isClose() const noexcept { return (_optionsBitmap & Close) != 0; }
    [[nodiscard]] constexpr bool isConnectionLineReserved() const noexcept {
      return (_optionsBitmap & ConnectionLineReserved) != 0;
    }
    [[nodiscard]] constexpr bool isAddTrailerHeader() const noexcept {
      return (_optionsBitmap & AddTrailerHeader) != 0;
    }
    [[nodiscard]] constexpr bool isHeadMethod() const noexcept { return (_optionsBitmap & IsHeadMethod) != 0; }

    [[nodiscard]] constexpr bool isAddVaryAcceptEncoding() const noexcept {
      return (_optionsBitmap & AddVaryAcceptEncoding) != 0;
    }

    [[nodiscard]] constexpr bool hasContentEncoding() const noexcept {
      return (_optionsBitmap & HasContentEncoding) != 0;
    }

    [[nodiscard]] constexpr bool isVaryAcceptEncodingListed() const noexcept {
      return (_optionsBitmap & VaryAcceptEncodingListed) != 0;
    }

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    [[nodiscard]] constexpr bool isAutomaticDirectCompression() const noexcept {
      return (_optionsBitmap & AutomaticDirectCompression) != 0;
    }
#else
    [[nodiscard]] static constexpr bool isAutomaticDirectCompression() noexcept { return false; }
#endif

    // Whether a direct compression ends in the call setting the body, instead of staying open for the next appends
    // until the message is finalized. The messages of a client, or of an event loop, share one encoder per coding: it
    // cannot stay open in those built at the same time as others (requests, and responses of async handlers), which
    // would otherwise write in the body of each other.
    [[nodiscard]] constexpr bool compressesBodyAtOnce() const noexcept {
      return (_optionsBitmap & static_cast<BmpType>(IsHttpRequest | CompressBodyAtOnce)) != 0;
    }

    [[nodiscard]] constexpr bool hasOpenDirectCompression() const noexcept {
      return isAutomaticDirectCompression() && !compressesBodyAtOnce();
    }

    [[nodiscard]] constexpr bool isStreamingBody() const noexcept { return (_optionsBitmap & StreamingBody) != 0; }

    [[nodiscard]] constexpr bool isHttpRequest() const noexcept { return (_optionsBitmap & IsHttpRequest) != 0; }

#ifdef AERONET_ENABLE_HTTP_CLIENT
    [[nodiscard]] constexpr bool hasProxy() const noexcept { return (_optionsBitmap & HasProxy) != 0; }
#endif

#ifdef AERONET_ENABLE_HTTP2
    [[nodiscard]] constexpr bool sendContentLengthHeader() const noexcept {
      return (_optionsBitmap & DoNotSendContentLengthHeader) == 0;
    }
#else
    [[nodiscard]] static constexpr bool sendContentLengthHeader() noexcept { return true; }
#endif

    [[nodiscard]] constexpr bool hasEmbeddedPayload() const noexcept {
      // The analyzer does not model the promise of a coroutine, whose HttpMessage members are initialized by its
      // constructor (RequestTask<HttpResponse> in the tests): it sees a garbage _optionsBitmap there.
      // NOLINTNEXTLINE(clang-analyzer-core.UndefinedBinaryOperatorResult)
      return (_optionsBitmap & HasEmbeddedPayload) != 0;
    }

    // Tells whether the response has been pre-configured already.
    // If it's the case, then global headers have already been applied, addTrailerHeader and headMethod options
    // are known. Close is only best effort, set along with ConnectionLineReserved - it may still change later.
    [[nodiscard]] constexpr bool isPrepared() const noexcept { return (_optionsBitmap & Prepared) != 0; }

    constexpr void setClose(bool isClose = true) noexcept {
      if (isClose) {
        _optionsBitmap |= Close;
      } else {
        _optionsBitmap &= static_cast<BmpType>(~Close);
      }
    }

    // Reserves the room of the 'connection: close' or 'connection: keep-alive' line in the head of an HTTP/1 response,
    // before its Date, so that its finalization does not move its body. Only for the options given to its constructor.
    constexpr void reserveConnectionLine(bool isClose) noexcept {
      _optionsBitmap |= ConnectionLineReserved;
      setClose(isClose);
    }

    constexpr void addTrailerHeader() noexcept { _optionsBitmap |= AddTrailerHeader; }

    constexpr void setHeadMethod() noexcept { _optionsBitmap |= IsHeadMethod; }

    constexpr void addVaryAcceptEncoding() noexcept { _optionsBitmap |= AddVaryAcceptEncoding; }

    constexpr void setHasContentEncoding() noexcept { _optionsBitmap |= HasContentEncoding; }

    constexpr void setVaryAcceptEncodingListed() noexcept { _optionsBitmap |= VaryAcceptEncodingListed; }

    constexpr void resetHasContentEncoding() noexcept { _optionsBitmap &= static_cast<BmpType>(~HasContentEncoding); }

    constexpr void setAutomaticDirectCompression() noexcept { _optionsBitmap |= AutomaticDirectCompression; }

    constexpr void resetAutomaticDirectCompression() noexcept {
      _optionsBitmap &= static_cast<BmpType>(~AutomaticDirectCompression);
    }

    constexpr void setCompressBodyAtOnce() noexcept { _optionsBitmap |= CompressBodyAtOnce; }

    // Streaming responses only ever set this (never clear it), so a set-only setter like setPrepared().
    constexpr void setStreamingBody() noexcept { _optionsBitmap |= StreamingBody; }

#ifdef AERONET_ENABLE_HTTP_CLIENT
    constexpr void setHttpRequest() noexcept { _optionsBitmap |= IsHttpRequest; }
    constexpr void setHasProxy() noexcept { _optionsBitmap |= HasProxy; }
#endif

#ifdef AERONET_ENABLE_HTTP2
    constexpr void setDoNotSendContentLengthHeader() noexcept { _optionsBitmap |= DoNotSendContentLengthHeader; }
#endif

    constexpr void setHasEmbeddedPayload() noexcept { _optionsBitmap |= HasEmbeddedPayload; }
    constexpr void resetHasEmbeddedPayload() noexcept { _optionsBitmap &= static_cast<BmpType>(~HasEmbeddedPayload); }

    constexpr void setPrepared() noexcept { _optionsBitmap |= Prepared; }

    constexpr void setDirectCompressionMode(DirectCompressionMode mode) noexcept { _directCompressionMode = mode; }

    [[nodiscard]] constexpr bool directCompressionPossible() const noexcept {
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
      return _pickedEncoding != Encoding::none && _directCompressionMode != DirectCompressionMode::Off;
#else
      return false;
#endif
    }

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    [[nodiscard]] bool directCompressionPossible(std::size_t bodySize,
                                                 std::string_view contentType = {}) const noexcept {
      return directCompressionPossible() && wouldCompress(bodySize, contentType, true);
    }

    // Whether a body of 'bodySize' bytes of type 'contentType' (checked) set with these options, made for a client
    // accepting no coding, would be compressed for a client accepting one ('inlineBody': possibly directly): the
    // response is selected with Accept-Encoding too, and varies on it (RFC 9110 §12.5.5).
    [[nodiscard]] bool identityVariantVaries(std::size_t bodySize, std::string_view contentType,
                                             bool inlineBody) const noexcept {
      return isAddVaryAcceptEncoding() && _pickedEncoding == Encoding::none &&
             wouldCompress(bodySize, contentType, inlineBody);
    }
#else
    [[nodiscard]] static constexpr bool identityVariantVaries(std::size_t, std::string_view, bool) noexcept {
      return false;
    }
#endif

   private:
    friend class HttpMessage;
#ifdef AERONET_ENABLE_HTTP_CLIENT
    friend class HttpRequest;
#endif
    friend class HttpCodec;

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    // Whether a body of 'bodySize' bytes of type 'contentType' is compressed for a client accepting a coding, directly
    // ('inlineBody' only, whatever its size with DirectCompressionMode::On) or when the response is finalized.
    [[nodiscard]] bool wouldCompress(std::size_t bodySize, std::string_view contentType,
                                     bool inlineBody) const noexcept;
#endif

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    CompressionState* _pCompressionState{nullptr};
#endif

    std::uint32_t _trailerLen{0};  // trailer length - no logical reason to be there, it's just to benefit from packing
    BmpType _optionsBitmap{};
#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
    Encoding _pickedEncoding{Encoding::none};
#endif
    DirectCompressionMode _directCompressionMode{DirectCompressionMode::Off};
  };

 protected:
  // This is an internal base class - it should not be constructed directly.
  HttpMessage(std::size_t dataCapacity, Options opts) : HttpMessage(nullptr, dataCapacity, std::move(opts)) {}

  // Same as above, taking the empty buffer 'pRecycledBuffer' (nullptr if none) when it is large enough.
  HttpMessage(RawChars* pRecycledBuffer, std::size_t dataCapacity, Options opts)
      : _data(pRecycledBuffer != nullptr && dataCapacity <= pRecycledBuffer->capacity() ? std::move(*pRecycledBuffer)
                                                                                        : RawChars(dataCapacity)),
        _opts(std::move(opts)) {
    // The embedded payload bit describes the object state - it must never be inherited from another message's options.
    assert(!_opts.hasEmbeddedPayload());
  }

 private:
  // Private constructor to avoid allocating memory for the data buffer when not needed immediately.
  // Use with care! All setters currently take the assumption that the internal buffer is allocated.
  explicit constexpr HttpMessage([[maybe_unused]] Check check) noexcept {}

  // Private constructor to avoid allocating memory for the data buffer when not needed immediately.
  // Use with care! All setters currently take the assumption that the internal buffer is allocated.
  explicit constexpr HttpMessage(Options opts) noexcept : _opts(std::move(opts)) {
    assert(!_opts.hasEmbeddedPayload());
  }

  FilePayload* filePayloadPtr() noexcept {
    if (_opts.hasEmbeddedPayload()) {
      return getHttpPayload()->getIfFilePayload();
    }
    return nullptr;
  }

  [[nodiscard]] const FilePayload* filePayloadPtr() const noexcept {
    if (_opts.hasEmbeddedPayload()) {
      return getHttpPayload()->getIfFilePayload();
    }
    return nullptr;
  }

  void bodyAppendUpdateHeaders(std::string_view givenContentType, std::string_view defaultContentType,
                               std::size_t totalBodyLen, bool hadBody);

  // Growth of the body headers when the body length goes from 'oldBodyLen' to 'newBodyLen' (Content-Length value) and
  // the Content-Type value is replaced by 'newContentType' (if non-empty). Precondition: the body headers are present.
  int64_t bodyHeadersGrowth(std::size_t oldBodyLen, std::size_t newBodyLen, std::string_view newContentType);

  // bodyInlineAppend for a captured body (or a file, rejected): written in place at the end of the payload.
  void bodyCapturedAppend(std::size_t maxLen, HttpPayload::WriterRef writer, std::string_view contentType);

  // The headers position is stored in lower 24 bits, body pos in upper 40 bits.
  // So this means that the status line can support up to 16 MiB (which is insane and should cover all use cases), and
  // the headers can support up to 1 TiB (which is also insane and should cover all use cases).
  static constexpr std::uint32_t kHeaderPosNbBits = 24U;

  static constexpr std::uint32_t kBodyPosNbBits = (sizeof(uint64_t) * 8U) - kHeaderPosNbBits;

  static constexpr std::uint64_t kHeadersStartMask = (std::uint64_t{1} << kHeaderPosNbBits) - 1;
  static constexpr std::uint64_t kBodyStartMask = (std::uint64_t{1} << kBodyPosNbBits) - 1;

  // Returns the position of the start of the headers in the internal buffer (after the status line).
  // The position starts exactly at the first CRLF after the status line (first char returned by this method is '\r').
  // In an HttpResponse, the position returned is AFTER the built-in Date header, managed by aeronet.
  [[nodiscard]] constexpr std::uint32_t headersStartPos() const noexcept {
    return static_cast<uint32_t>(_posBitmap & kHeadersStartMask);
  }

  [[nodiscard]] constexpr std::uint64_t bodyStartPos() const noexcept {
    return (_posBitmap >> kHeaderPosNbBits) & kBodyStartMask;
  }

  constexpr void setHeadersStartPosNoCheck(std::uint64_t pos) noexcept {
    assert(pos <= kHeadersStartMask);
    _posBitmap = (_posBitmap & (kBodyStartMask << kHeaderPosNbBits)) | pos;
  }

  // bodyStartPos covers only the message head, so overflowing 40 bits would require materializing about 1 TiB of
  // status/request line and headers in one message. Protocol limits or resource exhaustion necessarily occur first in
  // real server usage. Keep this as a Debug invariant instead of adding a Release check to every header mutation.
  constexpr void setBodyStartPos(std::uint64_t pos) noexcept {
    assert(pos <= kBodyStartMask);
    setBodyStartPosNoCheck(pos);
  }

  constexpr void setBodyStartPosNoCheck(std::uint64_t pos) noexcept {
    _posBitmap = (_posBitmap & kHeadersStartMask) | (pos << kHeaderPosNbBits);
  }

  constexpr void adjustBodyStartNoCheck(uint64_t diff) noexcept { _posBitmap += diff << kHeaderPosNbBits; }

  constexpr void adjustBodyStartNoCheck(int64_t diff) noexcept {
    adjustBodyStartNoCheck(static_cast<std::uint64_t>(diff));
  }

  constexpr void adjustBodyStart(int64_t diff) {
    assert(diff >= -static_cast<int64_t>(bodyStartPos()) &&
           (diff < 0 || static_cast<std::uint64_t>(diff) <= kBodyStartMask - bodyStartPos()));
    adjustBodyStartNoCheck(diff);
  }

  constexpr void adjustHeadersAndBodyStart(int64_t diff) {
    // works even if diff is negative, because we cast to uint64_t first, then shift left, which is well-defined.
    _posBitmap += static_cast<std::uint64_t>(diff);
    _posBitmap += static_cast<std::uint64_t>(diff) << kHeaderPosNbBits;
  }

  // Get a pointer to the end of the header value before the body starts.
  // It is either content-length (if _opts.sendContentLengthHeader() is true) or content-type (if
  // _opts.sendContentLengthHeader() is false) value.
  [[nodiscard]] const char* getLastHeaderValueEndPtr() const {
    return _data.data() + bodyStartPos() - http::DoubleCRLF.size();
  }

  char* getLastHeaderValueEndPtr() { return const_cast<char*>(std::as_const(*this).getLastHeaderValueEndPtr()); }

  char* getContentTypeEndValuePtr() {
    if (_opts.sendContentLengthHeader()) {
      return getLastHeaderLinePtr();
    }
    return getLastHeaderValueEndPtr();
  }

  // Get a pointer to the beginning of the content-length value, which must be sent (the last header before the body).
  // The backward search for ':' is only valid for this header: a content-type value may contain ':'.
  char* getLastHeaderValuePtr() {
    assert(_opts.sendContentLengthHeader());
    char* ptr = getLastHeaderValueEndPtr() - http::HeaderSep.size() - 1U;
    while (*ptr != ':') {
      --ptr;
    }
    return ptr + http::HeaderSep.size();
  }

  // Returns a pointer to the beginning of the last header line (starting on CRLF before the header name).
  // It is either content-length (if _opts.sendContentLengthHeader() is true) or content-type (if
  // _opts.sendContentLengthHeader() is false) value.
  [[nodiscard]] const char* getLastHeaderLinePtr() const {
    const auto nbCharsToSkip = _opts.sendContentLengthHeader()
                                   ? http::HeaderSize(http::ContentLength.size(), 1U)
                                   : http::HeaderSize(http::ContentType.size(), http::ContentTypeMinLen);
    const char* ptr = getLastHeaderValueEndPtr() - nbCharsToSkip;
    while (*ptr != '\r') {
      --ptr;
    }
    return ptr;
  }

  char* getLastHeaderLinePtr() { return const_cast<char*>(std::as_const(*this).getLastHeaderLinePtr()); }

  // Returns a pointer to the beginning of the Content-Type header line (starting on CRLF before the header name).
  [[nodiscard]] const char* getContentTypeHeaderLinePtr() const {
    const char* ptr = getLastHeaderLinePtr();
    if (_opts.sendContentLengthHeader()) {
      ptr -= http::HeaderSize(http::ContentType.size(), http::ContentTypeMinLen);

      while (*ptr != '\r') {
        --ptr;
      }
    }
    return ptr;
  }

  char* getContentTypeHeaderLinePtr() { return const_cast<char*>(std::as_const(*this).getContentTypeHeaderLinePtr()); }

  // Returns a pointer to the beginning of the Content-Type header value. Computed from the start of its line, as the
  // value itself may contain ':'.
  char* getContentTypeValuePtr() {
    return getContentTypeHeaderLinePtr() + http::HeaderSize(http::ContentType.size(), 0);
  }

  // An empty 'contentType' keeps or defaults the content type, a given one is checked as in CheckContentType().
  void bodyPrecheckContentType(std::string_view& contentType) const {
    if (trailersSize() != 0) [[unlikely]] {
      ThrowSetBodyAfterTrailers();
    }
    contentType = TrimOws(contentType);
    if (!contentType.empty() && !IsValidContentType(contentType)) [[unlikely]] {
      ThrowInvalidContentTypeHeaderValue(contentType);
    }
  }

  char* resizeHeaderValue(char* first, std::size_t newValueLen);

  void replaceHeaderValueNoRealloc(char* first, std::string_view newValue) {
    resizeHeaderValue(first, newValue.size());
    Copy(newValue, first);
  }

  void replaceContentLengthValueNoRealloc(std::size_t newValue) {
    assert(!_opts.hasEmbeddedPayload());
    if (_opts.sendContentLengthHeader()) {
      char* pContentLengthValuePtr = getLastHeaderValuePtr();
      const auto newValueLen = ndigits(newValue);

      resizeHeaderValue(pContentLengthValuePtr, newValueLen);
      WriteUInt(pContentLengthValuePtr, newValue, newValueLen);
    }
  }

#if defined(AERONET_ENABLE_BROTLI) || defined(AERONET_ENABLE_ZLIB) || defined(AERONET_ENABLE_ZSTD)
  // Compresses sv (not in _data) and appends the output to _data, which grows when the output does not fit.
  // Returns the number of written bytes.
  std::size_t appendEncodedInlineOrThrow(std::string_view sv);

  // Same for the 'len' raw bytes stored 'gap' bytes past the end of _data, out of its size (bodyInlineAppend()).
  std::size_t appendEncodedFromScratchOrThrow(std::size_t gap, std::size_t written);

  AERONET_NOINLINE void finalizeInlineBody(std::size_t additionalCapacity = 0);

  // Replaces the body, whose direct compression is over (see Options::compressesBodyAtOnce()), by its decoded bytes, so
  // that more can be appended: it is then compressed whole when the message is sent.
  AERONET_NOINLINE void restoreUncompressedBody();
#else
  static constexpr void finalizeInlineBody(std::size_t = 0) noexcept {}
  static constexpr void restoreUncompressedBody() noexcept {}
#endif

  // Checks 'contentType' as bodyPrecheckContentType(), and restores a body compressed at once, before an append.
  void prepareBodyAppend(std::string_view& contentType) {
    bodyPrecheckContentType(contentType);
    if (_opts.isAutomaticDirectCompression() && _opts.compressesBodyAtOnce()) {
      restoreUncompressedBody();
    }
  }

  struct DirectCompressionPlan;

  void removeBodyAndItsHeaders();

  // Erases the header line 'key' whose value is [valueFirst, valueLast), without any check.
  // hasContentEncoding() stays true until the last Content-Encoding line is erased.
  // An embedded payload, if any, is relocated right after the shrunk head.
  void eraseHeaderLine(std::string_view key, const char* valueFirst, const char* valueLast);

  // Removes all the Content-Encoding lines (there must be one), resets the content encoding and direct compression
  // states and removes the 'accept-encoding' Vary value if aeronet adds it. Unlike headerRemoveLineImpl(), allowed
  // while the body headers are present: for internal use when the body is replaced or removed.
  void removeContentEncodingHeaders();

  // Makes a strong ETag weak, for a content encoded by the server: a strong entity tag identifies the bytes of the
  // representation, which differ once encoded (RFC 9110 §8.8.3.3). The weak comparison of If-None-Match still matches
  // the tag set by the handler.
  void weakenStrongETag();

  // Whether this message is a 206 response, whose content is never encoded by the server: its Content-Range describes
  // the bytes sent (RFC 9110 §14.4).
  [[nodiscard]] bool isPartialContentResponse() const noexcept;

  // Add Content-Type and Content-Length headers for a new body, erasing any existing body and its headers if needed.
  // Returns a pointer to the position where the body should be written (immediately after the CRLFCRLF sequence).
  char* addContentTypeAndContentLengthHeaders(std::string_view contentType, std::size_t bodySize,
                                              uint8_t nbDigitsBodySize);

#ifdef AERONET_ENABLE_HTTP2
  // For special case in HTTP/2 where we choose to add only the Content-Type header without the Content-Length header.
  char* addContentTypeHeader(std::string_view contentType);
#endif

  // Returns the size of the body to send, file included: without the chunk framing and the trailers, 0 for HEAD.
  std::size_t finalizeForHttp1(http::Version version, Options opts, const ConcatenatedHeaders* pGlobalHeaders,
                               std::size_t minCapturedBodySize);

  // Cold path of finalizeForHttp1() when trailers were added to an HTTP/1.0 message: drops them so the body keeps
  // its Content-Length (RFC 9112 §6.1, RFC 9110 §6.5.1).
  AERONET_NOINLINE void dropTrailersForHttp10();

  // Cold path of finalizeForHttp1() for HEAD responses: drops the body (keeping file payloads with length 0 so
  // ownership still transfers) and, when trailers are present with addTrailerHeader, emits the Trailer header before
  // Content-Length.
  AERONET_NOINLINE void stripHeadBodyForHttp1(std::size_t bodySz, std::size_t totalNewHeadersSize,
                                              bool addTrailerHeader, bool hasBodyInlined, HttpPayload& embeddedPayload);

  // Cold path of finalizeForHttp1() for non-HEAD, non-file messages with trailers: replaces Content-Length with
  // optional Trailer + Transfer-Encoding: chunked, wraps the body (captured or inline) with chunk framing and final
  // trailers, and returns the insertion point for trailing headers (global / Connection).
  [[nodiscard]] AERONET_NOINLINE char* finalizeChunkedTrailersForHttp1(std::size_t bodySz,
                                                                       std::size_t totalNewHeadersSize,
                                                                       bool addTrailerHeader, bool moveBodyInline,
                                                                       HttpPayload& embeddedPayload);

  // Sets the positions of the head that a constructor has just written at the start of _data, which ends at the body
  // start. Both positions are given relative to a local copy of _data.data() (char writes may alias any member, so
  // reading them back would prevent the compiler from folding constant positions), and set in a single store.
  void setHeadPositions(std::uint64_t headersStartPos, std::uint64_t bodyStartPos) noexcept {
    assert(!_opts.hasEmbeddedPayload());
    assert(headersStartPos <= kHeadersStartMask && bodyStartPos <= kBodyStartMask);
    _posBitmap = headersStartPos | (bodyStartPos << kHeaderPosNbBits);
    _data.setSize(bodyStartPos);
  }

  void setBodyStartPosAndDataEnd(const char* pDataEnd) {
    // Writing the head up to pDataEnd would overwrite the embedded payload object, if any.
    assert(!_opts.hasEmbeddedPayload());
    const auto bodyStartPos = static_cast<std::uint64_t>(pDataEnd - _data.data());
    setBodyStartPos(bodyStartPos);
    _data.setSize(bodyStartPos);
  }

  // --- embedded payload layout (see EmbeddedPayload) ---
  // Invariant: hasEmbeddedPayload() => no inline body/trailers, body headers present (see hasBodyHeaders()), and
  //   _data = [head (bodyStartPos() bytes)][alignment padding][HttpPayload object].
  // While a payload is embedded, _data must never be reallocated nor written after bodyStartPos(): head edits must go
  // through HeadGrowthManager, which temporarily extracts the payload.

  // Returns the embedded payload. Precondition: _opts.hasEmbeddedPayload().
  [[nodiscard]] const HttpPayload* getHttpPayload() const noexcept {
    assert(_opts.hasEmbeddedPayload());
    assert(_data.size() == EmbeddedPayload::Offset(bodyStartPos()) + sizeof(HttpPayload));
    return EmbeddedPayload::Get(_data);
  }

  [[nodiscard]] HttpPayload* getHttpPayload() noexcept {
    return const_cast<HttpPayload*>(std::as_const(*this).getHttpPayload());
  }

  void destroyEmbeddedPayload() noexcept {
    if (_opts.hasEmbeddedPayload()) {
      destroyEmbeddedPayloadUnchecked();
    }
  }

  // Makes this message a copy of 'other': message bytes, and embedded payload (copied, not inlined: a file, a static
  // view or a HEAD size cannot be). Preconditions: no embedded payload, and empty _data (capacity is reused).
  // If an allocation fails, nothing was modified: _data is still empty.
  void copyFrom(const HttpMessage& other);

  // Precondition: _opts.hasEmbeddedPayload().
  void destroyEmbeddedPayloadUnchecked() noexcept;

  HttpPayload releaseEmbeddedPayload() noexcept;

  // Embeds 'newVal' right after the head. Precondition: no payload is currently embedded.
  void setEmbeddedPayload(HttpPayload&& newVal);

  // Moves the internal buffer into an HttpMessageData, along with the embedded payload (if any), which is not
  // relocated. This HttpMessage must not be used anymore after this call.
  HttpMessageData releaseMessageData() noexcept;

  // Scoped guard for in-place head edits (status line / headers) that may grow or shrink the head.
  // If a payload is embedded, it is extracted out of the buffer for the lifetime of the guard (so that the buffer can
  // be reallocated and the head modified up to bodyStartPos()), then reinstalled at its new aligned position.
  class HeadGrowthManager {
   public:
    enum class GrowthStrategy : uint8_t { Exponential, Exact };

    HeadGrowthManager(HttpMessage& message, int64_t maxHeadGrowth,
                      GrowthStrategy growthStrategy = GrowthStrategy::Exponential) {
      if (message._opts.hasEmbeddedPayload()) [[unlikely]] {
        extractPayloadAndGrow(message, maxHeadGrowth, growthStrategy);
      } else {
        _pMessage = nullptr;
        Grow(message._data, maxHeadGrowth, growthStrategy);
      }
    }

    HeadGrowthManager(const HeadGrowthManager&) = delete;
    HeadGrowthManager(HeadGrowthManager&&) = delete;
    HeadGrowthManager& operator=(const HeadGrowthManager&) = delete;
    HeadGrowthManager& operator=(HeadGrowthManager&&) = delete;

    ~HeadGrowthManager() {
      if (_pMessage != nullptr) [[unlikely]] {
        reinstallPayload();
      }
    }

    // Returns the extracted payload. Precondition: the message had an embedded payload when the guard was created.
    [[nodiscard]] HttpPayload* extractedPayload() noexcept {
      assert(_pMessage != nullptr);
      return std::launder(reinterpret_cast<HttpPayload*>(_storage));
    }

   private:
    static void Grow(RawChars& data, int64_t maxHeadGrowth, GrowthStrategy growthStrategy) {
      if (growthStrategy == GrowthStrategy::Exponential) {
        data.ensureAvailableCapacityExponential(maxHeadGrowth);
      } else {
        data.ensureAvailableCapacity(maxHeadGrowth);
      }
    }

    void extractPayloadAndGrow(HttpMessage& message, int64_t maxHeadGrowth, GrowthStrategy growthStrategy);

    void reinstallPayload() noexcept;

    HttpMessage* _pMessage;
    alignas(HttpPayload) std::byte _storage[sizeof(HttpPayload)];
  };

  // Bytes of _data that are part of the message (head + inline body/trailers), i.e. excluding the embedded payload.
  [[nodiscard]] std::size_t wireDataSize() const noexcept {
    return _opts.hasEmbeddedPayload() ? static_cast<std::size_t>(bodyStartPos()) : _data.size();
  }

  // Raw storage for the HTTP message, including the head and optionally the body or embedded payload.
  RawChars _data;

  // headersStartPos: position where the headers start, exactly at the first CRLF after the status line.
  // bodyStartPos: position where the body starts (immediately after CRLFCRLF).
  // Bitmap layout: [40 bits bodyStartPos][24 bits headersStartPos]
  std::uint64_t _posBitmap{};

  // When HEAD is known (prepared options), body/trailer storage can be suppressed while preserving lengths.
  Options _opts;
};

}  // namespace aeronet
