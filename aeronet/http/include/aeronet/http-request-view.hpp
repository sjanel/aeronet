#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <coroutine>
#endif

#include "aeronet/chrono-lite.hpp"
#include "aeronet/compiler-config.hpp"
#include "aeronet/concatenated-headers.hpp"
#include "aeronet/encoding.hpp"
#include "aeronet/http-constants.hpp"
#include "aeronet/http-message.hpp"
#include "aeronet/http-method.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/http-response.hpp"
#include "aeronet/http-status-code.hpp"
#include "aeronet/http-version.hpp"
#include "aeronet/lower-ascii-key.hpp"
#include "aeronet/path-param-capture.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/sv-to-sv-map.hpp"
#include "aeronet/tracing/tracer.hpp"
#include "aeronet/url-decode.hpp"

#ifdef AERONET_ENABLE_PROTOBUF
#include "aeronet/http-protobuf-common.hpp"
#endif

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
#include <cassert>

#include "aeronet/async-await-state.hpp"
#include "aeronet/async-resume-poster.hpp"
#include "aeronet/thread-pool-task.hpp"
#endif

namespace aeronet {

namespace internal {
class ConnectionStorage;
class Http1Pipeline;
struct ServerContext;
}  // namespace internal

class HttpCodec;
class RequestPipeline;
struct AsyncHandlerTask;
struct CompressionState;
struct ConnectionInfo;
struct ConnectionState;
struct HttpServerConfig;

namespace http2 {
class Http2ProtocolHandler;
}  // namespace http2

namespace test {
struct HttpRequestViewTestAccess;
}  // namespace test

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
// Logs (at error level) a failure to post an async callback back to the event loop.
// Defined in http-request-view.cpp so the logging dependency stays out of this widely-included header.
void LogAsyncCallbackPostFailure(const char* what) noexcept;
#endif

class HttpRequestView {
 public:
  static constexpr std::size_t kDefaultReadBodyChunk = 4096;

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  class BodyChunkAwaitable {
   public:
    using AeronetAwaitableTag = void;

    BodyChunkAwaitable(HttpRequestView& request, std::size_t maxBytes) noexcept
        : _request(request), _maxBytes(maxBytes) {}

    [[nodiscard]] bool await_ready() const noexcept { return _request.isBodyReady(); }
    void await_suspend([[maybe_unused]] std::coroutine_handle<> coroutine) const noexcept {
      _request.markAwaitingBody();
    }

    [[nodiscard]] std::string_view await_resume() { return _request.readBody(_maxBytes); }

   private:
    HttpRequestView& _request;
    std::size_t _maxBytes;
  };

  class BodyAggregateAwaitable {
   public:
    using AeronetAwaitableTag = void;

    explicit BodyAggregateAwaitable(HttpRequestView& request) noexcept : _request(request) {}

    [[nodiscard]] bool await_ready() const noexcept { return _request.isBodyReady(); }
    void await_suspend([[maybe_unused]] std::coroutine_handle<> coroutine) const noexcept {
      _request.markAwaitingBody();
    }

    [[nodiscard]] std::string_view await_resume() { return _request.body(); }

   private:
    HttpRequestView& _request;
  };

  // DeferredWork: awaitable for running work on a background thread and resuming in the server's event loop.
  // This enables true async operations (database queries, API calls, file I/O) without blocking the event loop.
  //
  // Usage:
  //   auto result = co_await req.deferWork([&] -> MyResult {
  //     // This lambda runs on a background thread
  //     return slowDatabaseQuery();  // blocking I/O is fine here
  //   });
  //
  // The coroutine suspends immediately, the work function executes on a thread of the thread pool of the server, and
  // when complete, the server's event loop is notified to resume the coroutine with the result.
  // The coroutine frame and the request are kept alive until the work completed, even if the connection (or the HTTP/2
  // stream) is closed meanwhile: a work function may thus capture them by reference. So is this awaitable, living in
  // the coroutine frame: it is the task queued in the thread pool, with the work and its result (nothing is allocated).
  //
  // Exception handling: If the work function throws, the exception is captured and rethrown when
  // await_resume() is called, propagating it through the coroutine normally. The same goes for work that the thread
  // pool rejects (std::system_error, see ThreadPoolConfig).
  template <typename Result, typename WorkFn>
  class DeferredWorkAwaitable : private ThreadPoolTask {
   public:
    using AeronetAwaitableTag = void;

    DeferredWorkAwaitable(HttpRequestView& request, WorkFn work)
        : ThreadPoolTask{&Run}, _request(request), _resumePoster(request.asyncResumePoster()), _work(std::move(work)) {}

    // Queued in the thread pool by address.
    DeferredWorkAwaitable(const DeferredWorkAwaitable&) = delete;
    DeferredWorkAwaitable(DeferredWorkAwaitable&&) = delete;
    DeferredWorkAwaitable& operator=(const DeferredWorkAwaitable&) = delete;
    DeferredWorkAwaitable& operator=(DeferredWorkAwaitable&&) = delete;

    ~DeferredWorkAwaitable() = default;

    [[nodiscard]] bool await_ready() const noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle) noexcept {
      _handle = handle;
      // Rejected work resumes right away, await_resume() rethrowing the error.
      return _request.deferToThreadPool(*this, _exception);
    }

    Result await_resume() {
      if (_exception) {
        std::rethrow_exception(_exception);
      }
      if constexpr (std::is_void_v<Result>) {
        return;
      } else {
        return std::move(*_result);
      }
    }

   private:
    struct NoResult {};

    // Runs on a thread of the pool, concurrently with the event loop, which does not use this awaitable until the
    // resumption of the coroutine is posted.
    static void Run(ThreadPoolTask& task) noexcept {
      auto& self = static_cast<DeferredWorkAwaitable&>(task);
      try {
        if constexpr (std::is_void_v<Result>) {
          (*self._work)();
        } else {
          self._result.emplace((*self._work)());
        }
      } catch (...) {
        self._exception = std::current_exception();
      }
      // Its captures are destroyed before the completion is posted: once it is, the handler can complete and the server
      // stop, destroying what they may refer to (a connection pool for instance). The result (and a captured exception)
      // is destroyed by the event loop, with the coroutine frame.
      self._work.reset();
      // Once posted, the coroutine may resume and destroy this awaitable.
      const AsyncResumePoster resumePoster = self._resumePoster;
      const std::coroutine_handle<> handle = self._handle;
      try {
        resumePoster(handle);
      } catch (const std::exception& ex) {
        // Only fails on memory exhaustion: the coroutine is then never resumed.
        // Logging is delegated to a non-template free function (defined in http-request-view.cpp) so the
        // (heavy) logging dependency stays out of this widely-included header.
        LogAsyncCallbackPostFailure(ex.what());
      }
    }

    HttpRequestView& _request;
    AsyncResumePoster _resumePoster;
    std::coroutine_handle<> _handle;
    std::exception_ptr _exception;
    // std::optional: destroyed by the thread of the pool once run, and Result does not need to be default
    // constructible.
    std::optional<WorkFn> _work;
    std::conditional_t<std::is_void_v<Result>, NoResult, std::optional<Result>> _result;
  };
#endif

  // The method of the request (GET, PUT, ...)
  [[nodiscard]] http::Method method() const noexcept { return _method; }

  // The URL decoded path (the target without the query params string).
  // It cannot be empty.
  // Example:
  //  GET /path               -> '/path'
  //  GET /path?key=val       -> '/path'
  //  GET /path%2Caaa?key=val -> '/path,aaa'
  [[nodiscard]] std::string_view path() const noexcept { return {_pPath, _pathLength}; }

  // Get the HTTP version of the request.
  [[nodiscard]] http::Version version() const noexcept { return _version; }

  // Returns a map-like view over the parsed request headers.
  // Characteristics:
  //   * Value semantics reflect the in-place duplicate handling policy (merged / overridden as documented above so
  //     there will be at most one entry per header name).
  //   * Iteration order is not necessarily the same as the original HTTP request
  //   * Values are string_view slices into the connection buffer; valid only during the handler call.
  //   * Trailing & leading horizontal whitespace around each original field-value are removed.
  //   * Empty headers are retained (key maps to empty string_view) allowing explicit empties to be detected via
  //     headerValue().
  //   * Header names are normalized to lower-case and look-ups are case-sensitive (so do not look up for a key
  //     containing an upper case).
  [[nodiscard]] const SvToSvMap& headers() const noexcept { return _headers; }

  // Returns the (possibly merged) HTTP header value for the given key or std::nullopt if absent.
  // Semantics / behavior:
  //   * Lookup is case-sensitive on normalized (lower-cased) header names (RFC 7230 token rules).
  //   * Key must be lower-cased (this may be enforced at compile time or via assert() in debug builds).
  //   * Duplicate request headers are canonicalized in-place during parsing according to a constexpr
  //     classification table (see README section "Request Header Duplicate Handling"):
  //       - List-style headers (e.g. Accept, Via, Warning) are comma-joined:  "v1,v2"
  //       - Cookie is semicolon-joined:                                       "c1;c2" (no added space)
  //       - User-Agent tokens are space-joined:                               "Foo Bar"
  //       - Override headers (Authorization, Range, From, select conditionals) keep ONLY the last occurrence.
  //       - Disallowed duplicates (Host, Content-Length) trigger 400 before a value is returned here.
  //     Unknown headers currently default to list (comma) merge.
  //   * Empty value handling avoids manufacturing leading/trailing separators:
  //       first="" + second="v"  -> "v"
  //       first="v" + second=""  -> "v" (unchanged)
  //   * Leading & trailing horizontal whitespaces around the original field value are trimmed; internal whitespaces
  //     are preserved verbatim (except for deliberate single-space joins in the User-Agent merge case).
  //   * The returned view points into the connection's receive buffer; it is valid only for the lifetime of the
  //     handler invocation (do not persist it beyond the request scope).
  [[nodiscard]] std::optional<std::string_view> headerValue(LowerAsciiKey headerName) const noexcept {
    const auto it = _headers.find(headerName);
    return it != _headers.end() ? std::optional<std::string_view>{it->second} : std::nullopt;
  }

  // Like headerValue() but if the header is not present, returns an empty string_view instead of std::nullopt for
  // convenience. To differentiate between absent and empty headers, use headerValue().
  [[nodiscard]] std::string_view headerValueOrEmpty(LowerAsciiKey headerKey) const noexcept {
    return headerValue(headerKey).value_or(std::string_view{});
  }

  // Returns true if the given header is present (regardless of value).
  // Key must be lower-cased (this may be enforced at compile time or via assert() in debug builds).
  [[nodiscard]] bool hasHeader(LowerAsciiKey headerKey) const noexcept { return _headers.contains(headerKey); }

  // Returns a map-like view over the parsed & URL decoded query parameters.
  // - Duplicated keys are collapsed; only the last occurrence is retained.
  // - Key/value views point into the connection buffer; valid only during the handler call.
  // - The order of entries and duplicates is NOT preserved.
  // If you need to preserve order and manage duplicates, use queryParamsRange().
  [[nodiscard]] const auto& queryParams() const noexcept { return _queryParams; }

  // Returns true if the given query parameter key is present (regardless of value).
  [[nodiscard]] bool hasQueryParam(std::string_view key) const noexcept { return _queryParams.contains(key); }

  // Get the last value for the given query parameter key, or std::nullopt if not present.
  [[nodiscard]] std::optional<std::string_view> queryParamValue(std::string_view key) const noexcept {
    const auto it = _queryParams.find(key);
    return it != _queryParams.end() ? std::optional<std::string_view>{it->second} : std::nullopt;
  }

  // Convenient typed accessor for integer query parameters.
  // Returns std::nullopt if the key is not present or if the value cannot be parsed as an integer of the requested
  // type. Example:
  //   GET /path?count=42&invalid=abc
  //   auto count = req.queryParamInt("count");      // returns std::optional<int> with value 42
  //   auto invalid = req.queryParamInt("invalid");  //   // returns std::nullopt because "abc" is not a valid integer
  template <typename IntType = int>
  [[nodiscard]] std::optional<IntType> queryParamInt(std::string_view key) const noexcept {
    if (const auto valOpt = queryParamValue(key); valOpt) {
      IntType intVal;
      const auto [ptr, ec] = std::from_chars(valOpt->data(), valOpt->data() + valOpt->size(), intVal);
      if (ec == std::errc() && ptr == valOpt->data() + valOpt->size()) {
        return intVal;
      }
    }
    return std::nullopt;
  }

  // Like queryParamValue() but returns empty string_view if the key is not present.
  // To differentiate between absent and empty values, use queryParamValue().
  [[nodiscard]] std::string_view queryParamValueOrEmpty(std::string_view key) const noexcept {
    return queryParamValue(key).value_or(std::string_view{});
  }

  // Provides zero-allocation iteration over key/value pairs in the raw query string.
  // Decoding rules (application/x-www-form-urlencoded semantics for each component ONLY):
  //  - Percent escapes decoded independently for key & value; malformed/incomplete escapes left verbatim.
  //  - '+' translated to space (' ') in values.
  //  - Missing '=' => value = "". Empty key allowed ("=val" -> key="", value="val").
  //  - Empty pairs are skipped ("&a=1&&b&" -> a=1, b=), as by URLSearchParams.
  //  - Duplicate keys preserved in order.
  struct QueryParam {
    std::string_view key;
    std::string_view value;
  };

  class QueryParamRange {
   public:
    class iterator {
     public:
      using difference_type = std::ptrdiff_t;
      using value_type = QueryParam;
      using reference = QueryParam;
      using iterator_category = std::forward_iterator_tag;

      iterator() noexcept = default;

      iterator(const char* begKey, const char* endFullQuery) : _begKey(begKey), _endFullQuery(endFullQuery) {
        skipEmptyPairs();
      }

      QueryParam operator*() const;

      iterator& operator++() {
        advance();
        return *this;
      }

      iterator operator++(int) {
        auto ret = *this;
        advance();
        return ret;
      }

      bool operator==(iterator other) const noexcept { return _begKey == other._begKey; }

     private:
      void advance();

      // Moves _begKey to the first pair not empty from it (_endFullQuery if none).
      void skipEmptyPairs() noexcept {
        while (_begKey != _endFullQuery && *_begKey == url::kNewPairSep) {
          ++_begKey;
        }
      }

      const char* _begKey{};
      const char* _endFullQuery{};
    };

    [[nodiscard]] iterator begin() const noexcept { return {_first, _first + _length}; }
    [[nodiscard]] iterator end() const noexcept { return {_first + _length, _first + _length}; }

   private:
    friend class HttpRequestView;

    QueryParamRange(const char* first, uint32_t length) noexcept : _first(first), _length(length) {}

    const char* _first;
    uint32_t _length;
  };

  // Get an iterable range on URL decoded query params.
  // The order of entries and duplicates are preserved.
  // This function is non-allocating.
  // Empty values are possible (missing '=' also results in empty value).
  // Example:
  //    GET /path?k=1&empty=&novalue&k=2
  //    for (const auto &[key, value] : httpRequest.queryParamsRange()) {
  //      // [0] key="k",       value="1"
  //      // [1] key="empty",   value=""
  //      // [2] key="novalue", value=""
  //      // [3] key="k",       value="2"
  //    }
  [[nodiscard]] QueryParamRange queryParamsRange() const noexcept {
    return {_pDecodedQueryParams, _decodedQueryParamsLength};
  }

  // Get the (already received) body of the request. An async handler can run before its body is received: it is then
  // empty, and co_await bodyAwaitable() waits for it.
  // Throws if readBody() was previously called on this request.
  [[nodiscard]] std::string_view body() const;

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Awaitable returning the whole body of the request. Over HTTP/1.1, an async handler runs as soon as the head of its
  // request is received: the coroutine then suspends until its body is.
  [[nodiscard]] BodyAggregateAwaitable bodyAwaitable() { return BodyAggregateAwaitable(*this); }

  // Defer work to a background thread and resume in the server's event loop when complete.
  // This is the idiomatic way to perform blocking operations (database queries, API calls, file I/O)
  // in async handlers without blocking the server's event loop.
  //
  // The work function executes on a thread of the thread pool of the server (shared by all the event loops of a
  // MultiHttpServer, see ThreadPoolConfig), in submission order. When it completes, the server's event loop is notified
  // and the coroutine resumes with the result. Work rejected by the pool (queue full, no thread) is not run: co_await
  // throws std::system_error with std::errc::resource_unavailable_try_again.
  //
  // Usage:
  //   auto user = co_await req.deferWork([userId = std::string(userId)] {
  //     return database.query("SELECT * FROM users WHERE id = ?", userId);
  //   });
  //
  // The work function may return void, a type that is not default constructible, and may be move-only. A returned
  // reference is copied (the work may be over when the coroutine resumes).
  //
  // Thread safety: The work function runs on a background thread, concurrently with the event loop. The coroutine frame
  // and this request stay valid until it completes, but they must not be modified by the coroutine meanwhile (it is
  // suspended anyway), and other data shared with the event loop must be synchronized.
  template <typename WorkFn>
  [[nodiscard]] auto deferWork(WorkFn&& work) {
    using Fn = std::decay_t<WorkFn>;
    using Result = std::remove_cvref_t<std::invoke_result_t<Fn&>>;
    return DeferredWorkAwaitable<Result, Fn>(*this, std::forward<WorkFn>(work));
  }

  // Awaitable returning the next chunk of the body of the request (at most maxBytes). The server buffers the body: the
  // coroutine suspends until all of it is received (see bodyAwaitable()), the next chunks then being returned at once.
  [[nodiscard]] BodyChunkAwaitable readBodyAsync(std::size_t maxBytes = kDefaultReadBodyChunk) {
    return {*this, maxBytes};
  }
#endif

  // Indicates whether additional body data remains to be read via readBody().
  [[nodiscard]] bool hasMoreBody() const;

  // Streaming accessor for the decoded request body. Returns a view that remains valid until the next readBody()
  // invocation or until the handler returns. Once an empty view is returned, the body (and any trailers) have been
  // fully consumed and subsequent calls will continue returning empty.
  // Preconditions:
  //   - hasMoreBody() must be true, otherwise behavior is undefined
  //   - body() must not have been called prior (throws std::logic_error otherwise).
  //   - The body must be received (throws std::logic_error otherwise). This only concerns an async handler running
  //     before its body arrived, for which hasMoreBody() is true: co_await readBodyAsync() waits for it.
  [[nodiscard]] std::string_view readBody(std::size_t maxBytes = kDefaultReadBodyChunk);

  // Indicates whether the body is ready to be read (either fully buffered or streaming bridge established).
  [[nodiscard]] bool isBodyReady() const noexcept { return _pBodyAccessBridge != nullptr; }

  // Returns a map-like view over trailer headers received after a chunked body (RFC 7230 §4.1.2).
  // Characteristics:
  //   * Only populated for chunked requests; empty for fixed Content-Length or bodyless requests.
  //   * Same duplicate-header merge policy as regular headers (comma-join, override, etc.).
  //   * Values are string_view slices into the connection buffer; valid only during the handler call.
  //   * Forbidden trailer fields (transfer-encoding, content-length, host, etc.) are rejected with 400.
  //   * Trailers count toward the maxHeadersBytes limit (combined with initial headers).
  //   * Trailer names are normalized to lower-case and look-ups are case-sensitive (so do not look up for a key
  //     containing an upper case).
  [[nodiscard]] const SvToSvMap& trailers() const noexcept { return _trailers; }

  // Like headerValue() but for trailers.
  [[nodiscard]] std::optional<std::string_view> trailerValue(LowerAsciiKey trailerName) const noexcept {
    const auto it = _trailers.find(trailerName);
    return it != _trailers.end() ? std::optional<std::string_view>{it->second} : std::nullopt;
  }

  // Like headerValueOrEmpty() but for trailers.
  [[nodiscard]] std::string_view trailerValueOrEmpty(LowerAsciiKey trailerName) const noexcept {
    return trailerValue(trailerName).value_or(std::string_view{});
  }

  // Returns true if the given trailer name (in lower-case) is present (regardless of value).
  // Key must be lower-cased (this may be enforced at compile time or via assert() in debug builds).
  [[nodiscard]] bool hasTrailer(LowerAsciiKey trailerName) const noexcept { return _trailers.contains(trailerName); }

  // Returns a map-like view over path parameters extracted during route matching.
  // Characteristics:
  //   * Key/value views point into the connection buffer; valid only during the handler call.
  //   * Values are already percent-decoded.
  //   * The order of entries is not specified.
  //   * If the patterns were unnamed, the keys are numeric strings representing the 0-based index of the match.
  [[nodiscard]] const auto& pathParams() const noexcept { return _pathParams; }

  // Returns true if the given path parameter key was captured.
  [[nodiscard]] bool hasPathParam(std::string_view key) const noexcept { return _pathParams.contains(key); }

  // Get the value for the given path parameter key, or std::nullopt if not present.
  // Captured path parameter values may be empty (zero-length). Both accessors below
  // are therefore useful: `pathParamValue()` preserves the distinction between
  // "absent" and "present-but-empty", while `pathParamValueOrEmpty()` conveniently
  // returns an empty `string_view` when the key is not present.
  [[nodiscard]] std::optional<std::string_view> pathParamValue(std::string_view key) const noexcept {
    const auto it = _pathParams.find(key);
    return it != _pathParams.end() ? std::optional<std::string_view>{it->second} : std::nullopt;
  }

  // Like `pathParamValue()` but returns an empty `string_view` if the key is not present.
  // Use this when a default empty view is preferred and you don't need to distinguish
  // between absent and explicitly empty captures.
  [[nodiscard]] std::string_view pathParamValueOrEmpty(std::string_view key) const noexcept {
    return pathParamValue(key).value_or(std::string_view{});
  }

  // Selected ALPN protocol (if negotiated); empty if none or not TLS.
  [[nodiscard]] std::string_view alpnProtocol() const noexcept;

  // Negotiated TLS cipher suite; empty if connection not using TLS.
  [[nodiscard]] std::string_view tlsCipher() const noexcept;

  // Negotiated TLS protocol version string (e.g. "TLSv1.3"); empty if not TLS.
  [[nodiscard]] std::string_view tlsVersion() const noexcept;

  // RFC 2253 subject of the client certificate verified during the TLS handshake (e.g. "CN=client,O=Example"), also
  // on a resumed session; empty if the client presented none or the connection is not TLS.
  [[nodiscard]] std::string_view tlsPeerSubject() const noexcept;

  // Best-effort client address string captured from peer socket address.
  [[nodiscard]] std::string_view clientAddress() const noexcept;

  // ============================
  // HTTP/2-specific accessors
  // ============================
#ifdef AERONET_ENABLE_HTTP2
  // Returns true if this request arrived over HTTP/2.
  [[nodiscard]] bool isHttp2() const noexcept { return _streamId != 0; }

  // HTTP/2 stream identifier (0 for HTTP/1.x requests).
  [[nodiscard]] uint32_t streamId() const noexcept { return _streamId; }

  // HTTP/2 :scheme pseudo-header as string ("https", "http" or custom scheme); empty for HTTP/1.x.
  [[nodiscard]] std::string_view scheme() const noexcept { return {_pScheme, _schemeLength}; }

#endif

  // Authority of the request (host and optional port): the HTTP/2 :authority pseudo-header (equivalent to Host header),
  // or, for an HTTP/1.x request, the authority of its absolute-form request-target without userinfo (RFC 9112 §3.2.2),
  // that replaces its Host header field: headerValueOrEmpty("host") then returns it too.
  // Empty otherwise, use headerValueOrEmpty("host") instead.
  [[nodiscard]] std::string_view authority() const noexcept { return {_pAuthority, _authorityLength}; }

  // Tells whether this request has the 100-continue expectation in its Expect header, alone or in a list. An HTTP/1.0
  // request never has it: it is ignored there (RFC 9110 §10.1.1).
  [[nodiscard]] bool hasExpectContinue() const noexcept;

  // Timestamp when request parsing began.
  [[nodiscard]] std::chrono::steady_clock::time_point reqStart() const noexcept { return _reqStart; }

  // Size of the parsed request head used for header-limit checks and HTTP/1.x body offset computation.
  // HTTP/1.x: request line + headers + terminating CRLFs.
  // HTTP/2: sum of pseudo-header and header name/value bytes accumulated while decoding the header block.
  [[nodiscard]] std::size_t headSpanSize() const noexcept { return _headSpanSize; }

  // ============================
  // Make Response helpers
  // ============================

  // Creates an HttpResponse with the given status code (200 by default).
  // Compared to the direct constructor, using this method may enable some optimizations,
  // as it prepares some work usually done at finalization step which avoids memory moves.
  // For instance, if you use global headers, the allocated memory will be correctly sized and
  // all HTTP response components correctly placed in the buffer from the start.
  // The returned HttpResponse can be further modified, but for best performance, avoid adding headers
  // after body like usual.
  [[nodiscard]] HttpResponse makeResponse(http::StatusCode statusCode = http::StatusCodeOK) const {
    return makeResponse(0UL, statusCode);
  }

  // Same as makeResponse(statusCode) but with additional capacity for the internal buffer. A non-zero capacity also
  // gets the room of the 'vary: accept-encoding' line that a body may need for a client accepting no coding (see
  // CompressionConfig::addVaryAcceptEncodingToUncompressed).
  [[nodiscard]] HttpResponse makeResponse(std::size_t additionalCapacity, http::StatusCode statusCode) const;

  // Same as makeResponse(200) but also sets the body and content type.
  [[nodiscard]] HttpResponse makeResponse(std::string_view body,
                                          std::string_view contentType = http::ContentTypeTextPlain) const;

  // Same as makeResponse(statusCode) but also sets the body and content type.
  [[nodiscard]] HttpResponse makeResponse(http::StatusCode statusCode, std::string_view body,
                                          std::string_view contentType = http::ContentTypeTextPlain) const;

  // Same as makeResponse(200) but also sets the body from a C-string (nullptr is an empty body) and content type.
  [[nodiscard]] HttpResponse makeResponse(const char* body,
                                          std::string_view contentType = http::ContentTypeTextPlain) const {
    return makeResponse(http::StatusCodeOK, body, contentType);
  }

  // Same as makeResponse(statusCode) but also sets the body from a C-string (nullptr is an empty body) and content
  // type.
  [[nodiscard]] HttpResponse makeResponse(http::StatusCode statusCode, const char* body,
                                          std::string_view contentType = http::ContentTypeTextPlain) const {
    return makeResponse(statusCode, body == nullptr ? std::string_view() : std::string_view(body), contentType);
  }

  // Same as makeResponse(200) but also sets the body from given bytes span and content type.
  [[nodiscard]] HttpResponse makeResponse(std::span<const std::byte> body,
                                          std::string_view contentType = http::ContentTypeApplicationOctetStream) const;

  // Same as makeResponse(statusCode) but also sets the body from given bytes span and content type.
  [[nodiscard]] HttpResponse makeResponse(http::StatusCode statusCode, std::span<const std::byte> body,
                                          std::string_view contentType = http::ContentTypeApplicationOctetStream) const;

  // Same as makeResponse(200) but also captures the body without copy, like HttpResponse::body(std::string&&, ...).
  [[nodiscard]] HttpResponse makeResponse(std::string&& body,
                                          std::string_view contentType = http::ContentTypeTextPlain) const {
    return makeResponse(http::StatusCodeOK, std::move(body), contentType);
  }

  // Same as makeResponse(statusCode) but also captures the body without copy, like
  // HttpResponse::body(std::string&&, ...).
  [[nodiscard]] HttpResponse makeResponse(http::StatusCode statusCode, std::string&& body,
                                          std::string_view contentType = http::ContentTypeTextPlain) const {
    return makeCapturedResponse(statusCode, HttpPayload(std::move(body)), contentType);
  }

  // Same as makeResponse(200) but also captures a vector of char body without copy.
  [[nodiscard]] HttpResponse makeResponse(
      std::vector<char>&& body, std::string_view contentType = http::ContentTypeApplicationOctetStream) const {
    return makeResponse(http::StatusCodeOK, std::move(body), contentType);
  }

  // Same as makeResponse(statusCode) but also captures a vector of char body without copy.
  [[nodiscard]] HttpResponse makeResponse(
      http::StatusCode statusCode, std::vector<char>&& body,
      std::string_view contentType = http::ContentTypeApplicationOctetStream) const {
    return makeCapturedResponse(statusCode, HttpPayload(std::move(body)), contentType);
  }

  // Same as makeResponse(200) but also captures a vector of byte body without copy.
  [[nodiscard]] HttpResponse makeResponse(
      std::vector<std::byte>&& body, std::string_view contentType = http::ContentTypeApplicationOctetStream) const {
    return makeResponse(http::StatusCodeOK, std::move(body), contentType);
  }

  // Same as makeResponse(statusCode) but also captures a vector of byte body without copy.
  [[nodiscard]] HttpResponse makeResponse(
      http::StatusCode statusCode, std::vector<std::byte>&& body,
      std::string_view contentType = http::ContentTypeApplicationOctetStream) const {
    return makeCapturedResponse(statusCode, HttpPayload(std::move(body)), contentType);
  }

  // Same as makeResponse(200) but also captures a char buffer of 'size' bytes without copy, like
  // HttpResponse::body(std::unique_ptr<char[]>, ...).
  [[nodiscard]] HttpResponse makeResponse(
      std::unique_ptr<char[]> body, std::size_t size,
      std::string_view contentType = http::ContentTypeApplicationOctetStream) const {
    return makeResponse(http::StatusCodeOK, std::move(body), size, contentType);
  }

  // Same as makeResponse(statusCode) but also captures a char buffer of 'size' bytes without copy.
  [[nodiscard]] HttpResponse makeResponse(
      http::StatusCode statusCode, std::unique_ptr<char[]> body, std::size_t size,
      std::string_view contentType = http::ContentTypeApplicationOctetStream) const {
    return makeCapturedResponse(statusCode, HttpPayload(std::move(body), size), contentType);
  }

  // Same as makeResponse(200) but also captures a byte buffer of 'size' bytes without copy.
  [[nodiscard]] HttpResponse makeResponse(
      std::unique_ptr<std::byte[]> body, std::size_t size,
      std::string_view contentType = http::ContentTypeApplicationOctetStream) const {
    return makeResponse(http::StatusCodeOK, std::move(body), size, contentType);
  }

  // Same as makeResponse(statusCode) but also captures a byte buffer of 'size' bytes without copy.
  [[nodiscard]] HttpResponse makeResponse(
      http::StatusCode statusCode, std::unique_ptr<std::byte[]> body, std::size_t size,
      std::string_view contentType = http::ContentTypeApplicationOctetStream) const {
    return makeCapturedResponse(statusCode, HttpPayload(std::move(body), size), contentType);
  }

#ifdef AERONET_ENABLE_GLAZE
  /// Parse the request body as JSON into type T.
  /// Returns the parsed object on success, or an HttpResponse (400 Bad Request) on parse failure.
  /// Definition lives in <aeronet/http-json.hpp> (include it to use this method) so that translation
  /// units that do not parse JSON/YAML do not pay the (heavy) Glaze compilation cost.
  template <class T>
    requires HttpJsonIncluded<T>  // #include <aeronet/http-json.hpp>
  [[nodiscard]] std::expected<T, HttpResponse> bodyAs() const;

  /// Parse the request body as YAML into type T.
  /// Returns the parsed object on success, or an HttpResponse (400 Bad Request) on parse failure.
  /// Definition lives in <aeronet/http-json.hpp> (include it to use this method).
  template <class T>
    requires HttpJsonIncluded<T>  // #include <aeronet/http-json.hpp>
  [[nodiscard]] std::expected<T, HttpResponse> bodyAsYaml() const;
#endif

#ifdef AERONET_ENABLE_PROTOBUF
  /// Parse the request body as the protobuf message T, in the encoding given by its Content-Type (see ProtoFormatOf()):
  /// binary, or ProtoJSON for a message of the full runtime. An empty body is a message with all its fields at their
  /// default value.
  /// Returns the message, or the response to send (see ProtoParseError::status()): 415 Unsupported Media Type with an
  /// Accept header for a Content-Type of no supported encoding, 413 for a body larger than kProtoMaxBodySize, 400 Bad
  /// Request for a malformed body or missing required fields.
  /// Definition lives in <aeronet/http-protobuf.hpp> (include it to use this method), which includes protobuf.
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  [[nodiscard]] std::expected<T, HttpResponse> bodyAsProto() const;

  /// Same as bodyAsProto<T>(), but parses into 'msg' (for instance allocated on an Arena), which is replaced.
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  [[nodiscard]] std::expected<void, HttpResponse> bodyAsProto(T& msg) const;

  /// Same as makeProtoResponse(http::StatusCodeOK, msg, policy).
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  [[nodiscard]] HttpResponse makeProtoResponse(
      const T& msg, ProtoNotAcceptablePolicy policy = ProtoNotAcceptablePolicy::SendBinary) const {
    return makeProtoResponse(http::StatusCodeOK, msg, policy);
  }

  /// Makes a response with the protobuf message 'msg' as body, in the encoding that the Accept header of the request
  /// prefers (see NegotiateProtoFormat()): binary (application/protobuf), or ProtoJSON (application/protobuf+json;
  /// charset=utf-8) for a message of the full runtime. The response has a 'Vary: Accept' header, unless its encoding
  /// cannot depend on the Accept header (a message without ProtoJSON, and the SendBinary policy).
  /// When the Accept header lists no supported media type, 'policy' decides: the binary encoding, or 406 Not
  /// Acceptable. Throws like bodyProto() and bodyProtoJson(). Definition lives in <aeronet/http-protobuf.hpp> (include
  /// it to use this method), which includes protobuf.
  template <class T>
    requires HttpProtobufIncluded<T>  // #include <aeronet/http-protobuf.hpp>
  [[nodiscard]] HttpResponse makeProtoResponse(
      http::StatusCode statusCode, const T& msg,
      ProtoNotAcceptablePolicy policy = ProtoNotAcceptablePolicy::SendBinary) const;
#endif

  // Returns the best encoding that can be used for the response based on the
  // Accept-Encoding header of the request and the server compression configuration.
  [[nodiscard]] Encoding responsePossibleEncoding() const noexcept { return _responsePossibleEncoding; }

  /// How the server would treat a body in memory of 'bodySize' bytes of type 'contentType' in a 200 response to this
  /// request (see the compression guide).
  struct BodyCompressionOutlook {
    bool compressed{false};          // compressed (provided it shrinks enough): a strong ETag of it is made weak
    bool varyAcceptEncoding{false};  // Accept-Encoding listed in its Vary
  };

  /// For a handler answering 304 (Not Modified) instead of such a 200: RFC 9110 §15.4.5 asks the 304 to carry the ETag
  /// and the Vary of the 200 it stands for, which depend on its compression.
  [[nodiscard]] BodyCompressionOutlook bodyCompressionOutlook(std::size_t bodySize,
                                                              std::string_view contentType) const noexcept;

 private:
  friend class HttpRequestViewTest;
  friend class StaticFileHandlerTest;
  friend class CorsPolicyTest;
  friend class UpgradeHandlerHarness;
  friend struct test::HttpRequestViewTestAccess;
  friend struct ConnectionState;
  friend class internal::ConnectionStorage;
  friend class internal::Http1Pipeline;
  friend struct internal::ServerContext;
#ifdef AERONET_ENABLE_HTTP2
  friend class http2::Http2ProtocolHandler;
#endif
  friend class HttpCodec;
  friend class RequestPipeline;
  friend struct AsyncHandlerTask;

  static constexpr http::StatusCode kStatusNeedMoreData = static_cast<http::StatusCode>(0);

  // The header fields that the server looks for in every HTTP/1 request, although most requests only have a few.
  enum class FramingField : uint8_t {
    ContentLength,
    TransferEncoding,
    ContentEncoding,
    AcceptEncoding,
    Expect,
    Connection,
  };

  // Names of the fields of FramingField, in order.
  static constexpr LowerAsciiKey kFramingFieldNames[]{
      http::ContentLength,  http::TransferEncoding, http::ContentEncoding,
      http::AcceptEncoding, http::Expect,           http::Connection,
  };

  HttpRequestView() noexcept = default;

  // Whether the head parsed by initTrySetHead() may have the field (certainly not if false): saves the lookup of an
  // absent one. Not for an HTTP/2 request.
  [[nodiscard]] bool mayHaveFramingField(FramingField field) const noexcept {
    return ((uint32_t{_framingFields} >> static_cast<uint32_t>(field)) & 1U) != 0U;
  }

  // Same as headerValue() for a request parsed by initTrySetHead().
  [[nodiscard]] std::optional<std::string_view> framingFieldValue(FramingField field) const noexcept {
    return mayHaveFramingField(field) ? headerValue(kFramingFieldNames[static_cast<uint8_t>(field)]) : std::nullopt;
  }

  // Whether the client keeps the connection of this HTTP/1.x request open after its response: it did not send the close
  // connection option, and sent the keep-alive one or speaks HTTP/1.1, persistent by default (RFC 9112 §9.3).
  [[nodiscard]] bool clientKeepsAliveForHttp1() const;

  void init(const HttpServerConfig& config, CompressionState& compressionState, RawChars* pRecycledBuffer);

  // Progress of the parsing of the head of an HTTP/1 request received in several reads, kept by its connection between
  // them (see ConnectionState::PendingHttp1Request). The parsing modifies the head in place (decoded request-target,
  // lower-cased header names, merged header values): it must never parse it twice.
  enum class HeadParseState : uint8_t {
    None,            // initTrySetHead() parses the head from the start of the buffer
    Partial,         // the request line and the header lines of the first _headSpanSize bytes are parsed
    WaitingForBody,  // the whole head is parsed, the request waits for the rest of its body
  };

  // Attempts to set this HttpRequestView (except body) from given ConnectionState, whose head parsing is at
  // headParseState (None for a new request, never WaitingForBody: see resumeHeadWaitingForBody()).
  // Returns StatusCode OK if the request is good (it will be fully set) or an HTTP error status to forward.
  // If 0 is returned, the head is not complete yet: the next call, with more bytes appended to the same head (the
  // buffer may have moved meanwhile) and the headParseState left by this one, resumes the parsing where it stopped.
  // The trace span of the request is created from pTelemetry (if not null) once its head is complete: one per request,
  // none for a rejected head.
  http::StatusCode initTrySetHead(std::span<char> inBuffer, HeadParseState& headParseState, RawChars& tmpBuffer,
                                  uint32_t maxHeadersBytes, bool mergeAllowedForUnknownRequestHeaders,
                                  const tracing::TelemetryContext* pTelemetry);

  // Resumes the request whose head was parsed by initTrySetHead() while its body was not received yet
  // (HeadParseState::WaitingForBody), at the start of inBuffer (that may have moved meanwhile): same state as after
  // initTrySetHead() returned OK for it. The head is not parsed again, initTrySetHead() having modified it in place.
  void resumeHeadWaitingForBody(std::span<char> inBuffer) noexcept;

  void prefinalizeHttpResponse(HttpResponse& response, tracing::TelemetryContext& telemetryContext);

  void finalizeBeforeHandlerCall(std::span<const PathParamCapture> pathParams);

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // Copies the request head (and the path parameter names, owned by the router) to headBuffer (the one of the async
  // handler state of the connection) and makes all the views of the request point there, so that they survive the
  // changes of the connection buffer while an async handler is suspended.
  void pinHeadStorage(RawChars& headBuffer);

  // Copies the path parameter names (owned by the router, that may be updated while an async handler is suspended) to
  // the end of the given buffer.
  void pinPathParamKeys(RawChars& storage);
#endif

  // Read position of the aggregated body bridge (see installAggregatedBodyBridge()).
  struct AggregatedBodyContext {
    std::string_view body;
    std::size_t offset{0};
  };

  // Lets readBody() / hasMoreBody() stream the fully received body through ctx (no-op if a bridge is already
  // installed). ctx must stay at the same address while the request is handled.
  void installAggregatedBodyBridge(AggregatedBodyContext& ctx) noexcept;

  void shrinkAndMaybeClear();

  void end(http::StatusCode respStatusCode) noexcept;

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  void markAwaitingBody() const noexcept {
    assert(_pAsyncAwait != nullptr);
    _pAsyncAwait->reason = AsyncAwaitState::Reason::WaitingForBody;
  }

  void markAwaitingCallback() const noexcept {
    assert(_pAsyncAwait != nullptr);
    _pAsyncAwait->reason = AsyncAwaitState::Reason::WaitingForCallback;
  }

  // Returns the poster making the server's event loop resume a coroutine of this request, safe to call from any thread.
  [[nodiscard]] AsyncResumePoster asyncResumePoster() const noexcept {
    assert(_pAsyncAwait != nullptr && _pAsyncAwait->resumePoster.pPost != nullptr);
    return _pAsyncAwait->resumePoster;
  }

  // Queues the deferred work 'task' of a coroutine of this request in the thread pool of the server, and marks the
  // coroutine waiting for it. Returns false if the pool rejects it, 'error' then holding the std::system_error to
  // rethrow.
  bool deferToThreadPool(ThreadPoolTask& task, std::exception_ptr& error) const noexcept;
#endif

  [[nodiscard]] HttpResponse::Options makeResponseOptions() const noexcept;

  // Same as makeResponseOptions(), for a response made with a body of 'bodySize' bytes of type 'contentType' (see
  // HttpResponse::IdentityVaryLineSize()).
  [[nodiscard]] HttpResponse::Options makeResponseOptions(http::StatusCode statusCode, std::size_t bodySize,
                                                          std::string_view contentType) const noexcept;

  [[nodiscard]] HttpResponse makeCapturedResponse(http::StatusCode statusCode, HttpPayload body,
                                                  std::string_view contentType) const;

  // Decodes the path and the query in-place and sets their views. Returns false if the path is malformed (e.g. invalid
  // percent-encoding).
  bool decodePath(char* pathStart, char* pathEnd);

  // Same, the bytes before pPlainEnd being known to be a path to keep as is.
  bool decodePath(char* pathStart, char* pPlainEnd, char* pathEnd);

  // Offset in the head of the path, decoded in place at the start of the request-target (after the authority of an
  // absolute-form one): locates the head from the path.
  [[nodiscard]] std::size_t pathOffsetInHead() const noexcept {
    // The request-target starts after the method and a space. The path is decoded in place there, or after the
    // authority
    // of an absolute-form request-target.
    return http::MethodToStr(_method).size() + 1U + _authorityLength;
  }

  // Makes the views set by the parsing of the head point into the head at newBase, from where it was parsed.
  void rebaseHeadViews(const char* newBase) noexcept;

  // Clears a map that most requests leave empty: SvToSvMap::clear() is out of line.
  static void ClearIfUsed(SvToSvMap& map) noexcept {
    if (!map.empty()) {
      map.clear();
    }
  }

#ifdef AERONET_ENABLE_HTTP2
  // Makes it a new request again, in place: as default-constructed, but its maps keep their memory, up to
  // 'maxKeptBuckets' buckets each.
  void reset(std::size_t maxKeptBuckets) noexcept;
#endif

  // Resets the state derived from the body and the routing of the request, set again for each attempt to serve it.
  // Inlined: it is part of the parsing of every request head.
  AERONET_ALWAYS_INLINE void resetBodyState() noexcept {
    _body = {};
    _activeStreamingChunk = {};
    _bodyAccessMode = BodyAccessMode::Undecided;
    _pBodyAccessBridge = nullptr;
    _pBodyAccessContext = nullptr;
    ClearIfUsed(_trailers);
    ClearIfUsed(_pathParams);
    ClearIfUsed(_queryParams);
#ifdef AERONET_ENABLE_ASYNC_HANDLERS
    _pAsyncAwait = nullptr;
#endif

    _headPinned = false;
    _asyncHandler = false;
  }

  enum class BodyAccessMode : uint8_t { Undecided, Streaming, Aggregated };

  struct BodyAccessBridge {
    using AggregateFn = std::string_view (*)(HttpRequestView&, void* context);
    using ReadChunkFn = std::string_view (*)(HttpRequestView&, void* context, std::size_t maxBytes);
    using HasMoreFn = bool (*)(const HttpRequestView&, void* context);

    AggregateFn aggregate{nullptr};
    ReadChunkFn readChunk{nullptr};
    HasMoreFn hasMore{nullptr};
  };

  const char* _pPath{nullptr};
  // HTTP/2 :authority pseudo-header (equivalent to Host), or authority of an absolute-form HTTP/1.x request-target
  const char* _pAuthority{nullptr};
#ifdef AERONET_ENABLE_HTTP2
  const char* _pScheme{nullptr};  // :scheme pseudo-header ("https", "http" or custom scheme)
#endif
  // Raw query component (excluding '?') retained as-is; per-key/value decoding happens on iteration.
  const char* _pDecodedQueryParams{nullptr};
  const ConcatenatedHeaders* _pGlobalHeaders{nullptr};
  // Buffer recycled by the server for the next response, empty (nullptr if none).
  RawChars* _pRecycledBuffer{nullptr};

#ifdef AERONET_ENABLE_ASYNC_HANDLERS
  // State of the async handler of the request while it runs, owned by its protocol (see AsyncAwaitState).
  AsyncAwaitState* _pAsyncAwait{nullptr};
#endif

  SvToSvMap _headers;
  SvToSvMap _trailers;  // Trailer headers (RFC 7230 §4.1.2) from chunked requests
  SvToSvMap _pathParams;
  SvToSvMap _queryParams;

  std::string_view _body;
  std::string_view _activeStreamingChunk;
  const BodyAccessBridge* _pBodyAccessBridge{nullptr};
  void* _pBodyAccessContext{nullptr};
  // The connection of the request (TLS information, client address).
  const ConnectionInfo* _pConnectionInfo{nullptr};
  CompressionState* _pCompressionState{nullptr};

  std::chrono::steady_clock::time_point _reqStart;
  std::size_t _headSpanSize{0};
  tracing::SpanPtr _traceSpan;
  uint32_t _pathLength{0};
  uint32_t _authorityLength{0};
#ifdef AERONET_ENABLE_HTTP2
  uint32_t _streamId{0};  // HTTP/2 stream ID (0 indicates HTTP/1.x)
  uint32_t _schemeLength{0};
#endif
  uint32_t _decodedQueryParamsLength{0};
  http::Method _method{http::kMethodInvalid};  // until the request line of the first request is parsed
  http::Version _version;
  BodyAccessMode _bodyAccessMode{BodyAccessMode::Undecided};
  Encoding _responsePossibleEncoding{Encoding::none};
  uint8_t _framingFields{0};  // a bit per FramingField, see mayHaveFramingField()
  bool _headPinned{false};
  bool _asyncHandler{false};  // answered by an async handler, set just before it is called
  bool _addTrailerHeader{false};
  bool _addVaryAcceptEncoding{false};
#ifdef AERONET_ENABLE_HTTP2
  bool _doNotSendContentLengthHeader{false};
#endif
};

}  // namespace aeronet
