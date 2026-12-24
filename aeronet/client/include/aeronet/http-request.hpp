#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

#include "aeronet/http-constants.hpp"
#include "aeronet/http-message-mutators.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/memory-utils-sv.hpp"
#include "aeronet/temp-const-char-string.hpp"

namespace aeronet {

namespace internal {
class ClientConnection;
class UpgradeHandshake;
struct UrlParseResult;
}  // namespace internal

// A contiguous single-buffer HTTP/1.x friendly request builder focused on minimal
// allocations and cache-friendly writes, optionally supporting large bodies captured
// in the request. It is also used as the basis for HTTP/2 request serialization,
// so that the API is common between HTTP/1.x and HTTP/2 requests.
//
// Memory layout:
//   [<Method> SP <Target> SP HTTP-Version CRLF][CRLF][CRLF]  (DoubleCRLF sentinel)
//   ^             ^               ^           ^   ^
//   |             |               |           |   +-- part of DoubleCRLF
//   |             |               |           +------ end of request line
//   |             |               +-- beginning of HTTP-Version
//   |             +-- beginning of Target
//   +-- start
// Internally, the HttpRequest contains at the beginning of the buffer the origin key (scheme://host:port) of the
// request URL, which is not part of the HTTP request itself, but is used for internal purposes.
//
// The header, body, file and trailer setters, shared with HttpResponse, are documented in HttpMessageMutators.
class HttpRequest final : public HttpMessageMutators<HttpRequest> {
 public:
  // Whether 'url' can be requested: an absolute http or https URL without user info, with a non-zero port, a valid host
  // of at most 65535 bytes (a name or an IPv4 address of unreserved characters, sub-delims and percent-escapes, or an
  // IPv6 address in brackets, RFC 3986 §3.2.2) and a valid request target (no space nor control character, complete
  // percent-escapes) within the length limit. HttpClient::makeRequest() throws std::invalid_argument for another one.
  [[nodiscard]] static bool IsValidUrl(std::string_view url) noexcept;

  // --------/
  // GETTERS /
  // --------/

  // Get the current method stored in this HttpRequest.
  [[nodiscard]] http::Method method() const noexcept {
    switch (_data[_originKeyLen]) {
      case 'G':
        return http::Method::GET;
      case 'H':
        return http::Method::HEAD;
      case 'P':
        switch (_data[_originKeyLen + 1]) {
          case 'O':
            return http::Method::POST;
          case 'U':
            return http::Method::PUT;
          default:
            return http::Method::PATCH;
        }
      case 'D':
        return http::Method::DELETE;
      case 'C':
        return http::Method::CONNECT;
      case 'O':
        return http::Method::OPTIONS;
      default:
        return http::Method::TRACE;
    }
  }

  // Get the scheme of the request URL ("http" or "https").
  [[nodiscard]] std::string_view scheme() const noexcept {
    return {_data.data(), 4U + static_cast<uint8_t>(isTlsRequest())};
  }

  // Get the host of the request URL, without port (an IPv6 address without its brackets).
  [[nodiscard]] std::string_view host() const noexcept {
    const std::size_t hostPos = 7U + static_cast<uint8_t>(isTlsRequest());
    return {_data.data() + hostPos + static_cast<uint8_t>(_data[hostPos] == '['), _hostLen};
  }

  // Get the origin key of the request URL ("scheme://host:port", an IPv6 host in brackets).
  [[nodiscard]] std::string_view originKey() const noexcept { return {_data.data(), _originKeyLen}; }

  // Tells whether this request is a TLS request (https) or not (http). This is determined by the scheme of the URL used
  // to construct the request.
  [[nodiscard]] bool isTlsRequest() const noexcept { return _data[4U] == 's'; }

  // Get the port number of the request URL.
  [[nodiscard]] uint16_t port() const noexcept { return _port; }

  // Get the value of the Host header of this Http request.
  // It contains the port if is is non default (!= 443 for HTTPS, != 80 for HTTP).
  [[nodiscard]] std::string_view hostHeaderValue() const noexcept { return headerValueOrEmpty(http::Host); }

  // Get the size of the status line including CRLF (with method, target, HTTP version).
  [[nodiscard]] std::size_t statusLineSize() const noexcept {
    return headersStartPos() + http::CRLF.size() - _originKeyLen;
  }

  // Synonym for statusLineSize().
  [[nodiscard]] std::size_t statusLineLength() const noexcept { return statusLineSize(); }

  // Get the current request-target: its origin-form ("/path?query", "/" for an empty path) or "*", in absolute-form
  // ("http://host:port/path?query", "http://host:port" for "*") for a cleartext request to a forward proxy.
  [[nodiscard]] std::string_view target() const noexcept { return {targetBeg(), targetEnd()}; }

  // ---------------/
  // METHOD SETTERS /
  // ---------------/

  // Replaces the method.
  HttpRequest& method(http::Method method) &;

  // Rvalue overload of method(method).
  HttpRequest&& method(http::Method method) && { return std::move(this->method(method)); }

  // ---------------/
  // TARGET SETTERS /
  // ---------------/

  // Composition of a URL into its components (scheme, host, port, target) and the origin key (scheme://host:port):
  //
  //   "https://example.com:443/path?query"
  //    \____/  \_________/ \_/ \__________/
  //    scheme     host    port    target
  //    \_____________________/
  //           originKey

  // Replaces the request-target with 'target', in origin-form ("/path?query", "?query" being written "/?query") or "*"
  // (asterisk-form, for OPTIONS). The target is written in absolute-form for a cleartext request to a forward proxy:
  // the absolute-form of the origin of the request returned by target() is accepted too. Throws std::invalid_argument
  // for another target (an absolute-form of another origin...), or one with a space, a control character, an incomplete
  // percent-escape or beyond the length limit.
  HttpRequest& target(std::string_view target) &;

  // Rvalue overload of target(target).
  HttpRequest&& target(std::string_view target) && { return std::move(this->target(target)); }

  // How HttpClient points a request to the Location of a redirect (see PageRequestContext::onRedirect).
  enum class RedirectOutcome : uint8_t {
    Invalid,     // malformed or too long location, the request is unchanged
    Downgrade,   // redirect from https to cleartext http, refused: the request is unchanged
    SameOrigin,  // target replaced, same scheme, host and port
    SameSite,    // URL replaced by one of another port, same scheme and host: another origin of the same site
    CrossSite,   // URL replaced by one of another scheme or host (the site of the cookie rules, see CookieJar)
  };

 private:
  friend class internal::ClientConnection;
  friend class internal::UpgradeHandshake;
  friend class HttpClient;
  friend class HttpRequestView;
  friend class HttpResponseWriter;  // streaming writer needs access to finalize
  friend class SingleHttpServer;
  friend class Http1WriterTransport;  // HTTP/1.1 transport for streaming
  friend class HttpRequestTest;

  // Without buffer, to be assigned to before any other use.
  explicit HttpRequest(Check check) noexcept : HttpMessageMutators(check), _hostLen(0), _port(0), _originKeyLen(0) {}

  HttpRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
              std::string_view concatenatedHeaders, Options opts)
      : HttpMessageMutators(opts) {
    initHead(additionalCapacity, method, url, concatenatedHeaders, 0, {});
    // additionalCapacity is reserved but deliberately left unwritten for the caller's own headers.
    assert(_data.size() + additionalCapacity == _data.capacity());
  }

  HttpRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
              std::string_view concatenatedHeaders, Options opts, std::string_view body, std::string_view contentType)
      : HttpMessageMutators(opts) {
    initHead(body.size() + additionalCapacity, method, url, concatenatedHeaders, body.size(), contentType);
    _data.setEnd(Append(body, _data.end()));
    assert(_data.size() + additionalCapacity == _data.capacity());
  }

  // Same as above, but capturing 'body' without copy, like body(std::string&&, ...).
  HttpRequest(std::size_t additionalCapacity, http::Method method, std::string_view url,
              std::string_view concatenatedHeaders, Options opts, HttpPayload body, std::string_view contentType);

  // Parses 'url', then writes the request line and the headers: Host, 'concatenatedHeaders' and, for a non-empty body
  // of 'bodySize' bytes, its body headers, in a buffer reserving 'extraCapacity' more bytes. The data ends at the body
  // start, the body itself is left to the caller. Throws std::invalid_argument for an invalid url or content type.
  // Called by the constructors inlined in this header, where constant arguments (content type, body size) fold.
  void initHead(std::size_t extraCapacity, http::Method method, std::string_view url,
                std::string_view concatenatedHeaders, std::size_t bodySize, std::string_view contentType);

  // Get the current method length stored in this HttpRequest.
  [[nodiscard]] uint8_t methodLen() const noexcept {
    switch (_data[_originKeyLen]) {
      case 'G':
        return 3U;
      case 'H':
        return 4U;
      case 'P':
        switch (_data[_originKeyLen + 1]) {
          case 'O':
            return 4U;
          case 'U':
            return 3U;
          default:
            return 5U;
        }
      case 'D':
        return 6U;
      case 'C':
      case 'O':
        return 7U;
      default:
        return 5U;
    }
  }

  [[nodiscard]] char* targetBeg() noexcept { return _data.data() + _originKeyLen + methodLen() + 1; }
  [[nodiscard]] const char* targetBeg() const noexcept { return _data.data() + _originKeyLen + methodLen() + 1; }

  [[nodiscard]] const char* targetEnd() const noexcept {
    return _data.data() + headersStartPos() - http::HTTP10Sv.size() - 1U;
  }

  // Whether the target is in absolute-form, the origin key followed by its origin-form part (empty for "*"): a request
  // to a cleartext forward proxy (RFC 9112 §3.2.2).
  [[nodiscard]] bool hasAbsoluteFormTarget() const noexcept { return _opts.hasProxy() && !isTlsRequest(); }

  const char* setNewUrl(const internal::UrlParseResult& res);

  // Point this request to the 'location' of a redirect response (absolute URL, network-path or relative reference).
  RedirectOutcome resolveRedirect(std::string_view location);

  // Get a null-terminated host C-string for the lifetime of the returned RAII object, without port. It writes into the
  // buffer of this request: not for one that the caller of HttpClient keeps, which other threads may read.
  [[nodiscard]] TempCStr hostCStr() const noexcept { return {const_cast<char*>(host().data()), _hostLen}; }

  [[nodiscard]] HttpRequest finalizeTrailersForHttp11(std::size_t minCapturedBodySize) const {
    HttpRequest copy = *this;
    // req is never mutated by finalizeForHttp1 (only its clone is), so a fresh clone can't already be chunked.
    assert(!std::string_view(_data.data(), wireDataSize()).ends_with("\r\n0\r\n"));
    copy.finalizeForHttp1(http::HTTP_1_1, copy._opts, nullptr, minCapturedBodySize);
    return copy;
  }

  [[nodiscard]] std::string_view completeRequestForHttp11() const {
    return {_data.data() + _originKeyLen, wireDataSize() - _originKeyLen};
  }

  // Position in completeRequestForHttp11() of the blank line (CRLFCRLF) ending the head, where header lines can be
  // spliced in on the wire. Not for a finalizeTrailersForHttp11() copy, whose body starts after its chunk-size line.
  [[nodiscard]] std::size_t headEndForHttp11() const noexcept {
    return static_cast<std::size_t>(bodyStartPos()) - _originKeyLen - http::DoubleCRLF.size();
  }

  [[nodiscard]] std::string_view capturedPayloadForHttp11() const noexcept { return getHttpPayload()->view(); }

  // Whether the request has a body and the 'Expect: 100-continue' header: the body is then only sent once the server
  // accepts it (RFC 9110 §10.1.1). The expectation is meaningless without content.
  [[nodiscard]] bool expectsContinue() const noexcept;

  // URL data - will be set at construction time and cannot be modified.
  uint16_t _hostLen;       // length of host
  uint16_t _port;          // parsed port
  uint32_t _originKeyLen;  // length of "scheme://host:port" == offset of target
};

}  // namespace aeronet
