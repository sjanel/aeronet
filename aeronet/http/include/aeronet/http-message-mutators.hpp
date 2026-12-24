#pragma once

#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aeronet/direct-compression-mode.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

// The setters common to HttpRequest and HttpResponse (headers, body, file and trailers), written once for both. Each
// returns the 'Derived' message as an lvalue reference when called on an lvalue, and as an rvalue reference when
// called on an rvalue, so that a chain of calls on a temporary moves it instead of copying it.
// It has no data member: 'Derived' keeps the layout of HttpMessage. Only 'Derived' can construct it.
template <class Derived>
class HttpMessageMutators : public HttpMessage {
 public:
  // --------/
  // GETTERS /
  // --------/

  // These getters are declared here rather than in HttpMessage: the setters of the same name would hide them.

  // Get the current file stored in this message, or nullptr if no file is set.
  [[nodiscard]] const File* file() const noexcept { return fileImpl(); }

  // Returns the current direct compression mode for this message.
  [[nodiscard]] DirectCompressionMode directCompressionMode() const noexcept { return directCompressionModeImpl(); }

  // ---------------/
  // HEADER SETTERS /
  // ---------------/

  // Inserts or replaces the Content-Encoding header.
  // Manually setting Content-Encoding header will disable automatic compression handling.
  // If you want to compress using codecs supported by aeronet (such as gzip, deflate, br and zstd),
  // it's recommended to not set Content-Encoding header manually and let the library handle compression.
  // If the data to be inserted references internal instance memory, the behavior is undefined.
  // It is forbidden to set content-encoding if the body is not empty, doing so will throw std::logic_error.
  Derived& contentEncoding(std::string_view enc) & { return header(http::ContentEncoding, enc); }

  // RValue overload of contentEncoding(enc).
  Derived&& contentEncoding(std::string_view enc) && { return std::move(header(http::ContentEncoding, enc)); }

  // Append a header line (duplicates allowed, fastest path). The name must be lower-case; literals are checked at
  // compile time through LowerAsciiKey.
  // No scan over existing headers. Prefer this when duplicates are OK or when constructing headers once.
  // Header name and value must be valid per HTTP specifications, otherwise std::invalid_argument is thrown.
  // A reserved header throws std::invalid_argument too, as aeronet manages it: for a response, one for which
  // IsReservedResponseHeader is true (Content-Length, Transfer-Encoding, Connection, Date, Trailer, Upgrade and TE are
  // written by the server), for a request, one for which IsReservedOrForbiddenRequestHeader is true (such as
  // Content-Length and Host). Content-Type, reserved for both, should be set along with the body methods.
  // Similarly, 'Content-Encoding' header cannot be changed while a body is already set. Doing so will throw
  // std::logic_error.
  // If the data to be inserted references internal instance memory, the behavior is undefined.
  Derived& headerAddLine(LowerAsciiKey key, std::string_view value) & {
    headerAddLineImpl(key, value);
    return derived();
  }

  // Rvalue overload of headerAddLine.
  Derived&& headerAddLine(LowerAsciiKey key, std::string_view value) && { return std::move(headerAddLine(key, value)); }

  // Convenient overload adding a header whose value is numeric.
  Derived& headerAddLine(LowerAsciiKey key, std::integral auto value) & {
    headerAddLineImpl(key, value);
    return derived();
  }

  // Convenient overload adding a header whose value is numeric.
  Derived&& headerAddLine(LowerAsciiKey key, std::integral auto value) && {
    return std::move(headerAddLine(key, value));
  }

  // Same as headerAddLine(), with the value written in place by 'writer', without copy: 'writer' receives a pointer
  // to at least 'maxValueLen' bytes and returns the number of bytes it wrote (at most 'maxValueLen'). It must not
  // access this message. Writing 0 bytes adds the header with an empty value. The written value is trimmed and checked
  // as a given one (std::invalid_argument), and the message is left unchanged if anything throws.
  // Only before the body: throws std::logic_error once a body is set.
  template <class Writer>
  Derived& headerInlineAddLine(LowerAsciiKey key, std::size_t maxValueLen, Writer&& writer) & {
    headerInlineAddLineImpl(key, maxValueLen, std::forward<Writer>(writer));
    return derived();
  }

  // Rvalue overload of headerInlineAddLine.
  template <class Writer>
  Derived&& headerInlineAddLine(LowerAsciiKey key, std::size_t maxValueLen, Writer&& writer) && {
    return std::move(headerInlineAddLine(key, maxValueLen, std::forward<Writer>(writer)));
  }

  // Append 'value' to an existing header value, separated with 'sep', or call headerAddLine(key, value) if header
  // is missing. Example, from an empty message, calling successively
  //   headerAppendValue("accept", "text/html", ", ")
  //   headerAppendValue("accept", "application/json", ", ")
  // will produce:
  //   "accept: text/html"
  //   "accept: text/html, application/json"
  // Same rules as headerAddLine() for the reserved headers (also when present, such as the Host of a request) and
  // 'Content-Encoding'.
  Derived& headerAppendValue(LowerAsciiKey key, std::string_view value, std::string_view sep = ", ") & {
    headerAppendValueImpl(key, value, sep);
    return derived();
  }

  // Rvalue overload of headerAppendValue.
  Derived&& headerAppendValue(LowerAsciiKey key, std::string_view value, std::string_view sep = ", ") && {
    return std::move(headerAppendValue(key, value, sep));
  }

  // Convenient overload appending a numeric value.
  Derived& headerAppendValue(LowerAsciiKey key, std::integral auto value, std::string_view sep = ", ") & {
    headerAppendValueImpl(key, value, sep);
    return derived();
  }

  // Convenient overload appending a numeric value.
  Derived&& headerAppendValue(LowerAsciiKey key, std::integral auto value, std::string_view sep = ", ") && {
    return std::move(headerAppendValue(key, value, sep));
  }

  // Same as headerAppendValue(key, value, ", "), unless the comma-separated list of the header (all its lines) already
  // has the element 'value', compared case-insensitively - it is meant for lists of tokens and field names (Vary,
  // Connection, Cache-Control, Accept-Encoding...). For 'vary', the wildcard '*' already has every element (RFC 9110
  // §12.5.5).
  // Example: on 'vary: Origin, Accept-Encoding', headerAppendValueIfAbsent("vary", "accept-encoding") does nothing.
  // 'value' is a single element. Same rules as headerAppendValue() for the reserved headers and 'Content-Encoding',
  // even when the list already has 'value'.
  Derived& headerAppendValueIfAbsent(LowerAsciiKey key, std::string_view value) & {
    headerAppendValueIfAbsentImpl(key, value);
    return derived();
  }

  // Rvalue overload of headerAppendValueIfAbsent.
  Derived&& headerAppendValueIfAbsent(LowerAsciiKey key, std::string_view value) && {
    return std::move(headerAppendValueIfAbsent(key, value));
  }

  // Add or replace first header 'key' with 'value'.
  // Performs a case-sensitive linear scan (slower than headerAddLine()) over normalized lower-case header names.
  // The header name and value must be valid per HTTP specifications, otherwise std::invalid_argument is thrown.
  // As for 'headerAddLine()', a reserved header throws std::invalid_argument, but the Host of a request, which is
  // replaced (another authority).
  Derived& header(LowerAsciiKey key, std::string_view value) & {
    headerImpl(key, value);
    return derived();
  }

  // RValue overload of header(key, value).
  Derived&& header(LowerAsciiKey key, std::string_view value) && { return std::move(header(key, value)); }

  // Convenient overload setting a header to a numeric value.
  Derived& header(LowerAsciiKey key, std::integral auto value) & {
    headerImpl(key, value);
    return derived();
  }

  // Convenient overload setting a header to a numeric value.
  Derived&& header(LowerAsciiKey key, std::integral auto value) && { return std::move(header(key, value)); }

  // Remove the last occurrence of the header with the given lower-case key. If the header is not found, the message is
  // not modified.
  // Content-type and Content-Length headers cannot be removed (the call does nothing), as they are managed by aeronet
  // based on the body content. Removing 'Content-Encoding' while a body is set throws std::logic_error.
  Derived& headerRemoveLine(LowerAsciiKey key) & {
    headerRemoveLineImpl(key);
    return derived();
  }

  // RValue overload of headerRemoveLine.
  Derived&& headerRemoveLine(LowerAsciiKey key) && { return std::move(headerRemoveLine(key)); }

  // Remove all the occurrences of the header with the given lower-case key, in a single pass over the headers: a
  // header repeated on several lines (Cookie, Set-Cookie...) is removed at once. If the header is not found, the
  // message is not modified.
  // Same rules as headerRemoveLine() for 'Content-Type', 'Content-Length' and 'Content-Encoding'.
  Derived& headerRemoveAllLines(LowerAsciiKey key) & {
    headerRemoveAllLinesImpl(key);
    return derived();
  }

  // RValue overload of headerRemoveAllLines.
  Derived&& headerRemoveAllLines(LowerAsciiKey key) && { return std::move(headerRemoveAllLines(key)); }

  // Remove the first 'value' from the last header with the given lower-case key. If the value is the only one for the
  // header, the whole header line is removed. If there are
  // multiple values for the header, only the first specified value is removed (starting from the beginning) and the
  // other values are kept, according to the split made by given 'sep'. If the header or value is not found, the
  // message is not modified. Separator must not be empty, and should be the same as the one used in
  // headerAppendValue() for the same header. The behavior is undefined if the header values can contain the separator
  // string.
  // Same rules as headerRemoveLine() for 'Content-Type', 'Content-Length' and 'Content-Encoding'.
  Derived& headerRemoveValue(LowerAsciiKey key, std::string_view value, std::string_view sep = ", ") & {
    headerRemoveValueImpl(key, value, sep);
    return derived();
  }

  // RValue overload of headerRemoveValue.
  Derived&& headerRemoveValue(LowerAsciiKey key, std::string_view value, std::string_view sep = ", ") && {
    return std::move(headerRemoveValue(key, value, sep));
  }

  // -------------/
  // BODY SETTERS /
  // -------------/

  // Override the direct compression mode for this message.
  // Note that this will not have any effect on a message not made by HttpRequestView::makeResponse() (a response) or
  // HttpClient::makeRequest() (a request).
  // The body of a request, or of the response of an async handler, is only compressed directly by body(): bodyAppend()
  // leaves it uncompressed (decoding it first if needed) until the message is sent.
  // A HEAD response is compressed like the GET one, so that it carries the same Content-Encoding and Content-Length,
  // and its body is dropped when it is sent.
  Derived& directCompressionMode(DirectCompressionMode mode) & {
    _opts.setDirectCompressionMode(mode);
    return derived();
  }

  // Rvalue overload of directCompressionMode(mode).
  Derived&& directCompressionMode(DirectCompressionMode mode) && { return std::move(directCompressionMode(mode)); }

  // Assigns the given body to this message.
  // Empty body is allowed - this will remove any existing body.
  // The whole buffer is copied internally in the message. If the body is large, prefer the capture by value of
  // body() overloads to avoid a copy (and possibly an allocation).
  // If the message is eligible for direct compression (see directCompressionMode()), the body will be
  // compressed in-place in the internal buffer.
  // If content-type is omitted, it will be set to "text/plain" by default.
  // A body referencing the internal memory of this message is undefined behavior.
  Derived& body(std::string_view body, std::string_view contentType = http::ContentTypeTextPlain) & {
    bodyImpl(body, contentType);
    return derived();
  }

  // Rvalue overload of body(std::string_view, ...).
  Derived&& body(std::string_view body, std::string_view contentType = http::ContentTypeTextPlain) && {
    return std::move(this->body(body, contentType));
  }

  // Same as body(std::string_view body, ...) but with a byte span for the body, and 'application/octet-stream' as the
  // default content type.
  Derived& body(std::span<const std::byte> body,
                std::string_view contentType = http::ContentTypeApplicationOctetStream) & {
    return this->body(std::string_view{reinterpret_cast<const char*>(body.data()), body.size()}, contentType);
  }

  // Rvalue overload of body(std::span<const std::byte>, ...).
  Derived&& body(std::span<const std::byte> body,
                 std::string_view contentType = http::ContentTypeApplicationOctetStream) && {
    return std::move(this->body(body, contentType));
  }

  // Same as body(std::string_view body, ...) but with a C-string for the body.
  Derived& body(const char* body, std::string_view contentType = http::ContentTypeTextPlain) & {
    return this->body(body == nullptr ? std::string_view() : std::string_view(body), contentType);
  }

  // Rvalue overload of body(const char*, ...).
  Derived&& body(const char* body, std::string_view contentType = http::ContentTypeTextPlain) && {
    return std::move(this->body(body, contentType));
  }

  // Capture the body to avoid a copy.
  // Requires an rvalue reference to avoid accidental copies of std::string.
  // The body is simply moved into this message without any copy until the transport layer (if no compression
  // happens). Empty body is allowed - this will remove any existing body. The content type must be valid. Defaults to
  // "text/plain".
  // 'bodyAppend()' and 'bodyInlineAppend()' append in place to the captured std::string, without copying the
  // captured data (unless the string reallocates).
  Derived& body(std::string&& body, std::string_view contentType = http::ContentTypeTextPlain) & {
    bodyImpl(std::move(body), contentType);
    return derived();
  }

  // Rvalue overload of body(std::string&&, ...).
  Derived&& body(std::string&& body, std::string_view contentType = http::ContentTypeTextPlain) && {
    return std::move(this->body(std::move(body), contentType));
  }

  // Same as above, but with a vector of char for the body, and 'application/octet-stream' as the default content type.
  Derived& body(std::vector<char>&& body, std::string_view contentType = http::ContentTypeApplicationOctetStream) & {
    bodyImpl(std::move(body), contentType);
    return derived();
  }

  // Rvalue overload of body(std::vector<char>&&, ...).
  Derived&& body(std::vector<char>&& body, std::string_view contentType = http::ContentTypeApplicationOctetStream) && {
    return std::move(this->body(std::move(body), contentType));
  }

  // Same as above, but with a vector of byte for the body, and 'application/octet-stream' as the default content type.
  Derived& body(std::vector<std::byte>&& body,
                std::string_view contentType = http::ContentTypeApplicationOctetStream) & {
    bodyImpl(std::move(body), contentType);
    return derived();
  }

  // Rvalue overload of body(std::vector<std::byte>&&, ...).
  Derived&& body(std::vector<std::byte>&& body,
                 std::string_view contentType = http::ContentTypeApplicationOctetStream) && {
    return std::move(this->body(std::move(body), contentType));
  }

  // Same as above, but with a unique_ptr to a char array with its size, and 'application/octet-stream' as the default
  // content type.
  // The behavior is undefined if the char buffer actual size is different from the provided size.
  // The body is moved into this message without any copy until the transport layer (if no compression happens).
  // Empty body is allowed (size=0) - this will remove any existing body. The content type must be valid. Defaults to
  // 'application/octet-stream'.
  // If 'bodyAppend()' or 'bodyInlineAppend()' is called after this, aeronet will automatically allocate a buffer and
  // copy the captured body into it before appending the new data.
  Derived& body(std::unique_ptr<char[]> body, std::size_t size,
                std::string_view contentType = http::ContentTypeApplicationOctetStream) & {
    bodyImpl(std::move(body), size, contentType);
    return derived();
  }

  // Rvalue overload of body(std::unique_ptr<char[]>, ...).
  Derived&& body(std::unique_ptr<char[]> body, std::size_t size,
                 std::string_view contentType = http::ContentTypeApplicationOctetStream) && {
    return std::move(this->body(std::move(body), size, contentType));
  }

  // Same as body(std::unique_ptr<char[]>, ...), but with a unique_ptr to a byte array for the body.
  Derived& body(std::unique_ptr<std::byte[]> body, std::size_t size,
                std::string_view contentType = http::ContentTypeApplicationOctetStream) & {
    bodyImpl(std::move(body), size, contentType);
    return derived();
  }

  // Rvalue overload of body(std::unique_ptr<std::byte[]>, ...).
  Derived&& body(std::unique_ptr<std::byte[]> body, std::size_t size,
                 std::string_view contentType = http::ContentTypeApplicationOctetStream) && {
    return std::move(this->body(std::move(body), size, contentType));
  }

#ifdef AERONET_ENABLE_GLAZE
  /// Serialize 'obj' as JSON directly into the body (Content-Type: application/json).
  /// Avoids intermediate copies: Glaze writes into a std::string which is then moved into the body.
  /// Throws std::runtime_error on serialization failure (e.g. from a faulty custom Glaze serializer).
  /// Definition lives in <aeronet/http-json.hpp> (include it to use this method) so that translation
  /// units that do not serialize JSON/YAML do not pay the (heavy) Glaze compilation cost.
  template <class T>
    requires HttpJsonIncluded<T>  // #include <aeronet/http-json.hpp>
  Derived& bodyJson(const T& obj) & {
    HttpMessage::bodyJson(obj);
    return derived();
  }

  /// Rvalue overload of bodyJson. See bodyJson(const T&) & and include <aeronet/http-json.hpp>.
  template <class T>
    requires HttpJsonIncluded<T>  // #include <aeronet/http-json.hpp>
  Derived&& bodyJson(const T& obj) && {
    return std::move(bodyJson(obj));
  }

  /// Serialize 'obj' as YAML directly into the body (Content-Type: text/yaml).
  /// Avoids intermediate copies: Glaze writes into a std::string which is then moved into the body.
  /// Throws std::runtime_error on serialization failure (e.g. from a faulty custom Glaze serializer).
  /// Definition lives in <aeronet/http-json.hpp> (include it to use this method).
  template <class T>
    requires HttpJsonIncluded<T>  // #include <aeronet/http-json.hpp>
  Derived& bodyYaml(const T& obj) & {
    HttpMessage::bodyYaml(obj);
    return derived();
  }

  /// Rvalue overload of bodyYaml. See bodyYaml(const T&) & and include <aeronet/http-json.hpp>.
  template <class T>
    requires HttpJsonIncluded<T>  // #include <aeronet/http-json.hpp>
  Derived&& bodyYaml(const T& obj) && {
    return std::move(bodyYaml(obj));
  }
#endif

#ifdef AERONET_ENABLE_PROTOBUF
  /// Serialize the protobuf message 'msg' in its binary encoding directly into the inline body, without intermediate
  /// buffer. The body is compressed like any other inline body: when a response is finalized, and for a request if
  /// request compression is configured (HttpClientConfig::requestCompression).
  /// Throws std::length_error if the encoding would exceed kProtoMaxBodySize (2 GiB - 1).
  /// Definition lives in <aeronet/http-protobuf.hpp> (include it to use this method), which includes protobuf.
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  Derived& bodyProto(const T& msg, std::string_view contentType = http::ContentTypeApplicationProtobuf) & {
    HttpMessage::bodyProto(msg, contentType);
    return derived();
  }

  /// Rvalue overload of bodyProto. See bodyProto(const T&, std::string_view) & and include <aeronet/http-protobuf.hpp>.
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  Derived&& bodyProto(const T& msg, std::string_view contentType = http::ContentTypeApplicationProtobuf) && {
    return std::move(bodyProto(msg, contentType));
  }

#ifndef AERONET_PROTOBUF_LITE
  /// Serialize the protobuf message 'msg' (of the full runtime) as ProtoJSON into the body.
  /// RFC 9996 requires the default media type, application/protobuf+json, for ProtoJSON.
  /// Throws std::runtime_error if the serialization fails (for instance, an Any of an unknown type).
  /// Definition lives in <aeronet/http-protobuf.hpp> (include it to use this method).
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  Derived& bodyProtoJson(const T& msg, std::string_view contentType = http::ContentTypeApplicationProtobufJson) & {
    HttpMessage::bodyProtoJson(msg, contentType);
    return derived();
  }

  /// Rvalue overload of bodyProtoJson. See bodyProtoJson(const T&, std::string_view) &.
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  Derived&& bodyProtoJson(const T& msg, std::string_view contentType = http::ContentTypeApplicationProtobufJson) && {
    return std::move(bodyProtoJson(msg, contentType));
  }
#endif
#endif

  // Sets the body of this message to point to a static buffer.
  // This can be useful for large static content like HTML pages, images, etc. that are known at compile time and have a
  // lifetime that exceeds the message, until its data is conveyed to the transport layer.
  // Internally, this will capture the provided std::string_view.
  // With Linux MSG_ZEROCOPY (see HttpServerConfig::zerocopyMode), the kernel reads the buffer of a response until the
  // client acknowledged it, after the response was written: it must stay valid and unchanged (static data).
  // Note that if bodyAppend() or bodyInlineAppend() is called after bodyStatic(), aeronet will automatically
  // allocate a buffer.
  Derived& bodyStatic(std::string_view staticBody, std::string_view contentType = http::ContentTypeTextPlain) & {
    bodyStaticImpl(staticBody, contentType);
    return derived();
  }

  // Rvalue overload for string_view-based static body.
  Derived&& bodyStatic(std::string_view staticBody, std::string_view contentType = http::ContentTypeTextPlain) && {
    return std::move(bodyStatic(staticBody, contentType));
  }

  // Same as string_view-based bodyStatic, but accepts a span of bytes, and defaults content type to
  // 'application/octet-stream' if not specified.
  Derived& bodyStatic(std::span<const std::byte> staticBody,
                      std::string_view contentType = http::ContentTypeApplicationOctetStream) & {
    return bodyStatic(std::string_view{reinterpret_cast<const char*>(staticBody.data()), staticBody.size()},
                      contentType);
  }

  // Rvalue overload for span-based static body.
  Derived&& bodyStatic(std::span<const std::byte> staticBody,
                       std::string_view contentType = http::ContentTypeApplicationOctetStream) && {
    return std::move(bodyStatic(staticBody, contentType));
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
  // It is compatible with direct compression mode if activated for this message, and will internally use streaming
  // compression.
  Derived& bodyAppend(std::string_view body, std::string_view contentType = {}) & {
    bodyAppendImpl(body, contentType);
    return derived();
  }

  // Rvalue overload of string_view-based bodyAppend.
  Derived&& bodyAppend(std::string_view body, std::string_view contentType = {}) && {
    return std::move(bodyAppend(body, contentType));
  }

  // Same as string_view-based append, but accepts a span of bytes, and defaults content type to
  // 'application/octet-stream' if not specified and body is non-empty.
  Derived& bodyAppend(std::span<const std::byte> body, std::string_view contentType = {}) & {
    bodyAppendImpl(body, contentType);
    return derived();
  }

  // Rvalue overload for span-based append.
  Derived&& bodyAppend(std::span<const std::byte> body, std::string_view contentType = {}) && {
    return std::move(bodyAppend(body, contentType));
  }

  // Same as string_view-based append, but accepts a C-string (it should be null-terminated).
  // If the pointer is nullptr, it is treated as an empty chunk to append.
  Derived& bodyAppend(const char* body, std::string_view contentType = {}) & {
    return bodyAppend(body == nullptr ? std::string_view() : std::string_view(body), contentType);
  }

  // Rvalue overload for C-string append.
  Derived&& bodyAppend(const char* body, std::string_view contentType = {}) && {
    return std::move(bodyAppend(body, contentType));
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
  Derived& bodyInlineSet(std::size_t maxLen, Writer&& writer, std::string_view contentType = {}) & {
    HttpMessage::bodyInlineSet(maxLen, std::forward<Writer>(writer), contentType);
    return derived();
  }

  // Rvalue overload for bodyInlineSet.
  template <class Writer>
  Derived&& bodyInlineSet(std::size_t maxLen, Writer&& writer, std::string_view contentType = {}) && {
    return std::move(bodyInlineSet(maxLen, std::forward<Writer>(writer), contentType));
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
  Derived& bodyInlineAppend(std::size_t maxLen, Writer&& writer, std::string_view contentType = {}) & {
    HttpMessage::bodyInlineAppend(maxLen, std::forward<Writer>(writer), contentType);
    return derived();
  }

  // Rvalue overload for bodyInlineAppend.
  template <class Writer>
  Derived&& bodyInlineAppend(std::size_t maxLen, Writer&& writer, std::string_view contentType = {}) && {
    return std::move(bodyInlineAppend(maxLen, std::forward<Writer>(writer), contentType));
  }

  // Stream the contents of an already-open file as the body.
  // This method takes ownership of the 'file' object into the message and sends the entire file.
  // Notes:
  //   - file should be opened (`file` must be true)
  //   - Trailers are NOT permitted when using file
  //   - Errors: filesystem read/write errors are surfaced during transmission; callers should expect the connection
  //     to be closed on fatal I/O failures.
  //   - Content Type header: if non-empty, sets given content type value. Otherwise, attempt to guess it from the
  //     file object. If the MIME type is unknown, sets 'application/octet-stream' as Content type.
  Derived& file(File fileObj, std::string_view contentType = {}) & {
    fileImpl(std::move(fileObj), 0, 0, contentType);
    return derived();
  }

  // RValue overload of file(File, ...).
  Derived&& file(File fileObj, std::string_view contentType = {}) && {
    return std::move(file(std::move(fileObj), 0, 0, contentType));
  }

  // Same as above, but with specified offset and length for the file content to be sent. If length is 0, it means
  // "until the end of the file". So to clear the file (or body) payload, use body("") instead.
  Derived& file(File fileObj, std::size_t offset, std::size_t length, std::string_view contentType = {}) & {
    fileImpl(std::move(fileObj), offset, length, contentType);
    return derived();
  }

  // Rvalue overload of file(fileObj, offset, length).
  Derived&& file(File fileObj, std::size_t offset, std::size_t length, std::string_view contentType = {}) && {
    return std::move(file(std::move(fileObj), offset, length, contentType));
  }

  // Adds a trailer header to be sent after the body (RFC 7230 §4.1.2).
  // The header name and value must be valid per HTTP specifications. The name must be lower-case; literals are
  // checked at compile time through LowerAsciiKey.
  //
  // IMPORTANT ORDERING CONSTRAINT:
  //   Trailers MUST be added AFTER the body has been set (via body() or its overloads).
  //   If called before body is set, throws std::logic_error.
  //
  // Trailer semantics (per RFC 7230 §4.1.2):
  //   - Trailers are sent after the message body in chunked transfer encoding.
  //   - Certain headers MUST NOT appear as trailers (e.g., Transfer-Encoding, Content-Length,
  //     Host, Cache-Control, Authorization, Cookie, Set-Cookie). A forbidden trailer (RFC 9110 §6.5.1,
  //     http::IsForbiddenTrailerHeader) throws std::invalid_argument.
  //   - Typical use: computed metadata available only after body generation (checksums,
  //     signatures, etc.).
  //   - Adding trailers for HTTP/1.1 has an additional transformation cost of the message.
  //     We need to switch to chunked transfer encoding and this will move internal parts
  //     of the buffer. If you use trailers frequently, consider using HTTP/2 which has a
  //     more efficient encoding for trailers, or, for a response, HttpResponseWriter which manages this natively.
  Derived& trailerAddLine(LowerAsciiKey name, std::string_view value) & {
    trailerAddLineImpl(name, value);
    return derived();
  }

  // Rvalue overload of trailerAddLine.
  Derived&& trailerAddLine(LowerAsciiKey name, std::string_view value) && {
    return std::move(trailerAddLine(name, value));
  }

  // Convenient overload adding a trailer whose value is numeric.
  Derived& trailerAddLine(LowerAsciiKey key, std::integral auto value) & {
    trailerAddLineImpl(key, value);
    return derived();
  }

  // Convenient overload adding a trailer whose value is numeric.
  Derived&& trailerAddLine(LowerAsciiKey key, std::integral auto value) && {
    return std::move(trailerAddLine(key, value));
  }

 private:
  friend Derived;

  HttpMessageMutators(std::size_t dataCapacity, Options opts) : HttpMessage(dataCapacity, opts) {}

  HttpMessageMutators(RawChars* pRecycledBuffer, std::size_t dataCapacity, Options opts)
      : HttpMessage(pRecycledBuffer, dataCapacity, opts) {}

  explicit constexpr HttpMessageMutators(Check check) noexcept : HttpMessage(check) {}

  explicit constexpr HttpMessageMutators(Options opts) noexcept : HttpMessage(opts) {}

  HttpMessageMutators(const HttpMessageMutators&) = default;
  HttpMessageMutators(HttpMessageMutators&&) noexcept = default;
  HttpMessageMutators& operator=(const HttpMessageMutators&) = default;
  HttpMessageMutators& operator=(HttpMessageMutators&&) noexcept = default;
  ~HttpMessageMutators() = default;

  Derived& derived() noexcept { return static_cast<Derived&>(*this); }
};

}  // namespace aeronet
