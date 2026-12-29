# Requests

A handler receives the request as an `HttpRequestView`: a set of non-owning views into the connection buffer, parsed once and never copied. This page describes what a request exposes, how long its data lives, and how bodies are received.

## What a request exposes

| Accessor | Content |
| --- | --- |
| `method()`, `version()` | Method and HTTP version. |
| `path()` | Path, percent-decoded. |
| `pathParamValue(name)`, `pathParamValueOrEmpty(name)`, `pathParams()` | Parameters captured by the route pattern, see [Routing](routing.md#reading-parameters). |
| `queryParamValue(key)`, `queryParamValueOrEmpty(key)`, `queryParamInt<T>(key)`, `queryParams()`, `queryParamsRange()` | Query parameters, see below. |
| `headerValue(name)`, `headerValueOrEmpty(name)`, `hasHeader(name)`, `headers()` | Header fields. |
| `body()`, `readBody()`, `hasMoreBody()` | Body, see [Bodies](#bodies). |
| `trailers()`, `trailerValueOrEmpty(name)` | Trailer fields of a chunked (HTTP/1.1) or HTTP/2 request. |
| `clientAddress()` | Peer address of the connection, as text. |
| `authority()` | Host and optional port the request is for, when its request target gives it: the `:authority` of an HTTP/2 request, or the authority of an absolute-form HTTP/1.1 target, see [Request target forms](#request-target-forms). Empty otherwise: use the `host` header field. |
| `isHttp2()`, `streamId()`, `scheme()` | HTTP/2 specifics, see [HTTP/2](../protocols/http2.md#handlers). |
| `alpnProtocol()`, `tlsVersion()`, `tlsCipher()` | TLS parameters of the connection, empty on plaintext connections. |
| `reqStart()` | Time the request head started arriving. |

`headerValue()` and `pathParamValue()` return an empty `std::optional` when the field is absent, while the `...OrEmpty()` variants return an empty view, which cannot be told apart from a present but empty field.

### Header names

Header names are normalized to lower case while parsing, and lookups take lower-case names: `req.headerValueOrEmpty("x-request-id")`. A literal with upper-case letters fails to compile; a name built at run time must be lower-cased first. `http::ContentType`, `http::Accept`, and the other constants of `<aeronet/http-constants.hpp>` are already lower case.

When a header appears several times, the server combines the occurrences while parsing, without allocation, according to the semantics of the field:

| Field | Duplicates are | Examples |
| --- | --- | --- |
| List fields | joined with `,` | `accept`, `accept-encoding`, `via`, `te` |
| `cookie` | joined with `; `, like the cookie-pairs of a single field (RFC 9113 §8.2.3 over HTTP/2) | `cookie` |
| `user-agent` | joined with a space | `user-agent` |
| Singleton fields | rejected with `400 Bad Request` | `authorization`, `proxy-authorization`, `content-type`, `range`, `if-range`, `if-modified-since`, `if-unmodified-since`, `referer`, `from`, `max-forwards` |
| Framing and routing fields | rejected with `400 Bad Request` | `content-length`, `host`, `content-md5`, `content-transfer-encoding`, `http2-settings`, `upgrade-insecure-requests` |
| Unknown fields | joined with `,` | custom `x-...` headers |

Rejecting duplicate singleton, `content-length` and `host` fields closes classic request smuggling vectors, where two intermediaries pick different occurrences: keeping the last `authorization`, `content-type` or `range` could differ from a proxy in front keeping the first (RFC 9110 §5.3 lets a recipient reject them). Over HTTP/2, the stream is reset with `PROTOCOL_ERROR` (malformed request, RFC 9113 §8.1.1). For the other fields, an empty occurrence does not add a separator, and the values are combined in the order of their lines, whatever other repeated fields lie between them. To reject, rather than merge, duplicates of unknown fields that your application treats as singletons, set `HttpServerConfig::mergeUnknownRequestHeaders` to `false`.

Tests: `DuplicateSingletonHeadersProduce400`, `MergeKeepsValueOfFieldWhoseFirstOccurrenceWasEmpty*`, `MergeMultipleCookies` and `AuditRepeatedFieldsAreCombinedInOrder` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp), `CookiesAreJoinedWithSemicolonAndSpace` in [http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp), `HttpParserAudit.RepeatedTrailersAreCombinedInOrder` in [http-parser_test.cpp](../../aeronet/server/test/http-parser_test.cpp), `InvalidTrailersAreRejected` in [http-core_test.cpp](../../tests/http-core_test.cpp), `DuplicateSingletonHeaderIsRejected` in [hpack_test.cpp](../../aeronet/http2/test/hpack_test.cpp), and the table in [mergeable-headers_test.cpp](../../aeronet/objects/test/mergeable-headers_test.cpp).

### Header values

Header values are trimmed of their leading and trailing spaces and tabs. Besides visible ASCII characters, spaces and tabs, they may contain the bytes `0x80` to `0xFF` (`obs-text`, RFC 9110 §5.5): UTF-8 or ISO-8859-1 text, such as a raw UTF-8 file name in `content-disposition`. The server does not decode them: `headerValue()` returns the bytes as they were received. Any other control character (CR, LF, NUL, DEL...) makes the request a `400 Bad Request`. The same rules apply to trailers and to chunk extensions. Over HTTP/2, only NUL, CR, LF and leading or trailing whitespace are forbidden (RFC 9113 §8.2.1).

The header values aeronet sends are stricter: visible ASCII characters, spaces and tabs only, as RFC 9110 recommends for new fields. Copying a received value with other bytes into a response header throws `std::invalid_argument`, answered `500` when the handler does not catch it. Encode such a value first, for instance with the notation of RFC 8187 for `content-disposition`: `attachment; filename*=UTF-8''r%C3%A9sum%C3%A9.pdf`.

### Line endings

The request line and the header lines end with CRLF. RFC 9112 §2.2 lets a server accept a bare LF as line terminator, which aeronet does not: a line left without CRLF that holds a bare LF can never be completed, and is answered `400 Bad Request` as soon as received, instead of waiting for a timeout (`headerReadTimeout`, then `keepAliveTimeout`). The same holds for the lines of a chunked body (see [Chunked bodies and trailers](#chunked-bodies-and-trailers)) and for `TRACE` requests. A CR whose LF is received in the next read is waited for, while a bare CR, followed by anything but LF, is answered `400` as soon as the byte following it is received, `TRACE` requests included. A request head received at once is not scanned any further for this: the check only runs when a line is incomplete.

A head over `maxHeaderBytes` is answered as if its bytes were received one by one: a bare CR or LF in its first `maxHeaderBytes + 1` bytes makes it malformed (`400`), otherwise it is too large (`414` or `431`, see [Limits and timeouts](#limits-and-timeouts)), whether or not the end of its lines was received. So are trailers (see [Chunked bodies and trailers](#chunked-bodies-and-trailers)): the status of a request does not depend on how it is cut into reads, except for the empty lines that may precede its request line, which count toward `maxHeaderBytes` only until it follows them (see [HTTP conformance](../reference/http-conformance.md)).

Tests: `HeadLimitAndBareLineEndsCountInOrder` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp), `BareLf*`, `ShortInputThatCannotStartARequestIsRejectedWithoutWaiting` and `CrLfSplitBetweenReadsIsNotABareLf` in [http-parser_test.cpp](../../aeronet/server/test/http-parser_test.cpp), `BareLfIn*` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp), `CanStillBeValidLines*` in [search-crlf_test.cpp](../../aeronet/tech/test/search-crlf_test.cpp), `HeadWithABareLfDoesNotWait` and `HeadWithABareCrDoesNotWait` in [trace-echo_test.cpp](../../aeronet/server/test/trace-echo_test.cpp), `TraceWithBareLfLineEndingsIsRejectedWithoutWaiting` in [http-core_test.cpp](../../tests/http-core_test.cpp).

### Query parameters

The query string is decoded once: `%XX` escapes are decoded in keys and values, and `+` becomes a space in values only: a key keeps its `+`, so a client must send a space in a key as `%20`. A parameter without `=` has an empty value, and empty pairs (`?&a=1&&b`) are skipped, as by `URLSearchParams` (`QueryParamsSkipEmptyPairs` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp)). A malformed escape is kept literally rather than rejected.

- `queryParams()` and `queryParamValue(key)` look parameters up by key. When a key appears several times, the last occurrence wins.
- `queryParamsRange()` iterates over all parameters in their order, duplicates included, for parameters that are lists (`?tag=a&tag=b`).
- `queryParamInt<T>(key)` parses an integer value, and returns an empty `std::optional` when the parameter is absent or not a valid integer.

```cpp
#include <string_view>

Router router;
router.setPath(http::Method::GET, "/search", [](const HttpRequestView& req) {
  const std::string_view text = req.queryParamValueOrEmpty("q");
  const int limit = req.queryParamInt<int>("limit").value_or(20);
  for (const auto& [key, value] : req.queryParamsRange()) {
    // every parameter, in order, duplicates included
  }
  return HttpResponse(200);
});
```

The path is decoded once too. A request target with an invalid escape, a decoded NUL byte (`%00`), an encoded slash (`%2F` or `%2f`), or control characters is rejected with `400 Bad Request`. An encoded slash is not equivalent to a path separator (RFC 3986 §6.2.2.2): decoded before routing, `/a%2Fb` would reach the route `/a/b`, so it is refused instead (as Tomcat and Spring Security do by default). An application that needs a `/` in a value should send it in the query string, where `%2F` is decoded as usual, or in the body.

Other escapes are decoded to their byte, control characters included: `%0D%0A` gives a CR LF in `path()` or in a query value (a multi-line form field sent with `GET`, for instance). Re-encode a decoded value before copying it into a URL, a header or a request to another server. aeronet does so for the `Location` of its own redirects (trailing slash, HTTPS, static directories), and a response header value holding CR or LF throws `std::invalid_argument` (see [Header values](#header-values)).

Tests: `EncodedSlashInPathIsRejected` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp), `EncodedSlashInPath400` in [http-core_test.cpp](../../tests/http-core_test.cpp) and `EncodedSlashInPathReturns400` (HTTP/2) in [http2-protocol-handler-request_test.cpp](../../aeronet/server/test/http2-protocol-handler-request_test.cpp).

### Request target forms

An HTTP/1.1 request target is accepted in the four forms of RFC 9112 §3.2: origin-form (`/path?query`, the usual one), absolute-form (`GET http://example.com/path?query HTTP/1.1`), authority-form (`CONNECT` only, see [CONNECT](../protocols/connect.md)) and asterisk-form (`OPTIONS *` only). Any other target is rejected with `400 Bad Request`.

A fragment is not part of a request target (RFC 9112 §3.2.1, RFC 9110 §7.1): a target holding a `#`, in its path or its query, in origin-form or absolute-form, is rejected with `400 Bad Request` rather than routed with it (`/a#b` as the path `/a#b`) or without it, as a peer stripping it would. An escaped `%23` is decoded as usual.

With an absolute-form target, `path()` and the query parameters are the ones of its path and query: the request is routed as if it had been sent in origin-form, an empty path being `/`. The host is taken from the target, not from the `Host` header field (RFC 9112 §3.3): `authority()` and `headerValueOrEmpty("host")` both return its host and optional port, without userinfo, whatever the value of `Host`. This holds for the [HTTP to HTTPS redirect](../protocols/tls.md#http-to-https-redirect) and the WebSocket origin check too. The scheme of the target is not used, and an HTTP/1.1 request still needs exactly one valid `Host` header field. A target without authority (`mailto:a@b`, `http:/path`), with a fragment or control characters, or whose host and port, after the userinfo, are not a valid `Host` value (see below, the host cannot be empty here) is rejected with `400 Bad Request`.

Tests: `AbsoluteForm*` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp), `AbsoluteFormTargetIsRoutedByItsPathAndHost` and `HttpAudit.RequestTargetsNotOfTheFormOfTheirMethodAreRejected` in [http-errors_test.cpp](../../tests/http-errors_test.cpp).

### Host header field

The `Host` header field must be `uri-host [ ":" port ]` (RFC 9110 §7.2), as must the `:authority` and `host` fields of an HTTP/2 request:

- the host is a name or an IPv4 address made of letters, digits, `-._~!$&'()*+,;=` and `%` escapes (an RFC 3986 reg-name), or an IPv6 address in brackets (`[::1]`, `[::ffff:192.0.2.1]`, or an `IPvFuture` such as `[v1.x]`);
- the optional port, after a `:`, is made of digits only.

Any other value, like `a b/c@d`, `evil.example/x` or `user@host`, is rejected with `400 Bad Request` before routing (RFC 9112 §3.2), so that handlers, the [HTTP to HTTPS redirect](../protocols/tls.md#http-to-https-redirect) and the WebSocket origin check can build URLs from it as is. The value is kept unchanged: its case is preserved and its `%` escapes are not decoded. An empty `Host`, which a client sends for a target URI without authority, is accepted. A host name with non-ASCII characters must be sent in its ASCII form (punycode).

Tests: `InvalidHostHeaderFieldIsRejected` and `ValidHostHeaderFieldIsKeptAsIs` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp), `InvalidAuthorityOrHostReturns400` in [http2-protocol-handler-request_test.cpp](../../aeronet/server/test/http2-protocol-handler-request_test.cpp), the syntax itself in [uri-host_test.cpp](../../aeronet/objects/test/uri-host_test.cpp).

## Lifetime of request data

Every view of the request (path, parameters, headers, body, trailers) points into the connection's buffer. The server guarantees that this buffer stays valid and unchanged until the handler returns, and only reuses it for the next request of the connection afterwards. Views can therefore be used freely during the handler, without copies:

```cpp
#include <string>
#include <string_view>

Router router;
router.setPath(http::Method::GET, "/users/{id}", [](const HttpRequestView& req) {
  const std::string_view userId = req.pathParamValueOrEmpty("id");  // valid until the handler returns
  return HttpResponse(200).body(std::string("user ") + std::string(userId));
});
```

Data that must outlive the handler, stored in a cache, captured by a callback, or sent to another thread, must be copied first: `std::string(view)`.

- **Async handlers** keep their request valid across suspensions: when a handler is dispatched, the server copies the request head into a buffer pinned for that request, and does not read the next request of the connection until the handler completes. See [Async handlers](async-handlers.md#lifetime-and-thread-safety-rules).
- **Responses** may be built from request views with `body(std::string_view)`, which copies its argument. `bodyStatic()` references its argument without copying: never pass it request data.

## Bodies

`body()` returns the complete body. Before calling a synchronous or streaming handler, the server receives the whole body, removes chunked framing, and decodes it when it is compressed (see [Request body decompression](compression.md#request-body-decompression)). Async handlers can start before the body has arrived and wait for it with `co_await req.bodyAwaitable()`.

`readBody(maxBytes)` and `hasMoreBody()` read the same body in successive slices, for code written for incremental consumption. `body()` and `readBody()` cannot be mixed on the same request. In an async handler, which can start before the body has arrived, use `co_await req.readBodyAsync()`: `readBody()` throws `std::logic_error` until the body is received, and `body()` is empty.

### Content-Length

A `Content-Length` must be a single decimal number (RFC 9110 §8.6). An empty value, a list (even of identical values, which RFC 9110 lets a recipient accept), a sign, inner spaces or a number beyond 64 bits are rejected with `400 Bad Request`, and the connection closes (RFC 9112 §6.3). The value is checked as soon as the head is parsed, before any response given from the head alone (a `406 Not Acceptable`, the final response of an [expectation handler](../reference/http-conformance.md#expect)), so the bytes following the head are never served as another request. A valid value above `maxBodyBytes` is answered `413`, see below.

Tests: `HttpAudit.ContentLengthListsAndSignsAreRejected`, `HttpAudit.EmptyContentLengthIsRejectedWhenAnsweredWith406` and `HttpAudit.EmptyContentLengthIsRejectedWhenAnsweredByTheExpectationHandler` in [http-errors_test.cpp](../../tests/http-errors_test.cpp).

### Limits and timeouts

| Setting | Default | When exceeded |
| --- | --- | --- |
| `maxHeaderBytes` | 8 KiB | `431 Request Header Fields Too Large`, includes request trailers. A request line too long for it, whose request target is too long, is answered `414 URI Too Long` (RFC 9112 §3) instead, whether or not its end was received. |
| `maxBodyBytes` | 256 MiB | `413 Payload Too Large`, before the body is read when a `Content-Length` announces it (the connection then closes after a [lingering close](server-lifecycle.md#lingering-close)). The same holds for the [`maxCompressedBytes`](compression.md#request-body-decompression) of a body to decompress. |
| `headerReadTimeout` | disabled (`std::chrono::milliseconds::max()`) | `408 Request Timeout` and connection closed: protects against clients sending their head byte by byte (Slowloris). Counted from the accept for the first request of a connection, from its first byte for the next ones, and from the answer of the previous request for a request received with it (pipelined). |
| `bodyReadTimeout` | disabled (`std::chrono::milliseconds::max()`) | `408 Request Timeout` and connection closed when the body stops arriving. |

Neither read timeout runs while the responses before the request wait for the client to read them: the server stops reading the connection meanwhile (see [Connections and keep-alive](server-lifecycle.md#connections-and-keep-alive)), and the client is not responsible for that time. Their timers start again once the responses are written, from the last write. The same holds for a request that the fairness budget (`maxPerEventReadBytes`) defers behind the other ready connections. Nor do they count the handlers of the requests pipelined before it. An answered request no longer has read timers: an error response waiting for the socket, the connection closing after it, is written in full (`keepAliveTimeout` bounds the wait for a client that stops reading). The same holds for the body awaited by an async handler, also once its deferred work completes. Tests: `PipelinedRequestsDeferredByTheFairnessBudgetAreNotTimedOut`, `ErrorResponseBehindBlockedOutputIsWrittenInFull`, `BodyBehindBlockedOutputIsNotTimedOut`, `AsyncBodyBehindBlockedOutputTimesOutOnceTheOutputIsWritten` and `AsyncBodyAwaitedAfterDeferredWorkBehindBlockedOutputIsNotTimedOut` in [http-backpressure_test.cpp](../../tests/http-backpressure_test.cpp).

Routes can lower the size limits, and set a deadline for the whole request: see [Per-route options](routing.md#per-route-options). Request bodies are buffered entirely before the handler reads them: there is no streaming of request bodies to handlers yet, so `maxBodyBytes` also bounds the memory a request can use. Set it, and the timeouts, according to what your endpoints need.

### Chunked bodies and trailers

HTTP/1.1 clients may send a body without knowing its size, with `Transfer-Encoding: chunked`. The server decodes it (RFC 9112 §7.1) before the handler sees it:

- Chunk sizes are strict hexadecimal numbers. Empty sizes, prefixes such as `0x`, `+`, or `-`, whitespace (except before the `;` of a chunk extension), and bare CR or LF characters are rejected with `400 Bad Request`, and every framing error closes the connection, so that the following bytes are never parsed as another request. A chunk-size line is rejected at its first invalid byte, without waiting for its end, and so is a bare LF ending the data of a chunk, the body or a trailer line: the answer comes as soon as it is received, not once a timeout expires.
- Chunk extensions (`4;name=value`, or `4 ; name=value`: spaces and tabs are allowed around the semicolon) are validated and ignored. A chunk-size line (extensions and CRLF included) longer than `maxHeaderBytes` is rejected with `400`, whether or not its end was received: a line without end is not buffered further.
- The decoded body counts toward `maxBodyBytes` (`413` beyond it, as soon as a chunk size announces the excess, from the digit making it too large, without waiting for its data; so are sizes overflowing 64 bits), and the trailer lines, with their CRLF, toward `maxHeaderBytes` (`431`, whether or not the end of their last line was received). The requests pipelined behind do not count.
- The body is buffered as received until its end, framing included: the framing (the chunk-size lines with their extensions, and the CRLF ending the data of each chunk) may take up to `maxHeaderBytes`, plus 5 bytes per byte of data received, the framing of a body sent one byte per chunk (`1\r\nX\r\n`). A chunk-size line making the framing exceed it is answered `413`, so that the input buffered for a body stays within about six times `maxBodyBytes`. Without this bound, chunk extensions, ignored (RFC 9112 §7.1.1 recommends limiting their total length), could make the server buffer any amount of input for a small body.
- A body is accepted or rejected, with the same response, and decoded to the same body and trailers, whether it is received at once, in two parts cut anywhere, or byte by byte: the limits above included. A bare CR or LF in the first `maxHeaderBytes + 1` bytes of the trailers is answered `400`, trailers over the limit otherwise `431` (tests in [http1-pipeline_test.cpp](../../aeronet/server/test/http1-pipeline_test.cpp)).
- A body received in several reads is decoded once: each read decodes the chunks received since the previous one, so the time spent is linear in the size of the body.
- `Transfer-Encoding` on an HTTP/1.0 request, together with `Content-Length`, or whose final coding is not `chunked` (RFC 9112 §6.3), is rejected with `400`. Other transfer codings before `chunked` (`gzip, chunked`) are not supported: `501 Not Implemented`.

Tests: the `HttpParserChunked*` and `HttpParserAudit` tests of [http-parser_test.cpp](../../aeronet/server/test/http-parser_test.cpp) (the bound of the framing: `ChunkExtensionsCannotInflateTheBufferedBody`, `ChunkFramingBoundary` and `OneBytePerChunkIsAccepted`), and the chunk-size line syntax and limits in [chunk-size-line_test.cpp](../../aeronet/objects/test/chunk-size-line_test.cpp).

Trailers are header fields sent after the last chunk, typically a checksum or a signature computed while sending the body. They are exposed by `trailers()`, with lower-case names and trimmed values, identically for HTTP/1.1 chunked requests and HTTP/2 requests:

```cpp
#include <string_view>

Router router;
router.setPath(http::Method::PUT, "/objects/{key}", [](const HttpRequestView& req) {
  const std::string_view body = req.body();
  const std::string_view checksum = req.trailerValueOrEmpty("x-checksum");
  // verify the checksum of body...
  return HttpResponse(204);
});
```

Fields needed before the content is received (RFC 9110 §6.5.1), that would change how the message is framed, routed, authenticated or processed, are forbidden in trailers, and a request carrying one is rejected with `400` (over HTTP/2, its stream is reset with `PROTOCOL_ERROR`):

- framing, routing and connection: `transfer-encoding`, `content-length`, `host`, `connection`, `upgrade`, `trailer`, `te`;
- authentication: `authorization`, `proxy-authorization`, `proxy-authenticate`, `www-authenticate`, `cookie`, `set-cookie`;
- request controls and conditionals: `expect`, `max-forwards`, `range`, `if-match`, `if-none-match`, `if-modified-since`, `if-unmodified-since`, `if-range`;
- caching and content: `cache-control`, `expires`, `pragma`, `vary`, `content-encoding`, `content-range`, `content-type`.

A repeated trailer follows the rules of a [repeated header](#header-names): it is merged, or the request is rejected.

Tests: `ValidTrailersAreParsed` and `InvalidTrailersAreRejected` in [http-core_test.cpp](../../tests/http-core_test.cpp), `MalformedRequestTrailersAreRejected` (HTTP/2) in [http2-protocol-handler-request_test.cpp](../../aeronet/server/test/http2-protocol-handler-request_test.cpp), the list in [reserved-headers_test.cpp](../../aeronet/objects/test/reserved-headers_test.cpp), `DuplicateTrailersOfCompressedBody` in [http-request-decompression_test.cpp](../../tests/http-request-decompression_test.cpp), and `TrailersOfBodyDecompressedToNothingSurviveOtherConnections` in [http-async_test.cpp](../../tests/http-async_test.cpp).

### Forms and file uploads

`MultipartFormData` parses a `multipart/form-data` body (RFC 7578), as sent by HTML forms with file inputs, into parts that are views of the request body:

```cpp
#include <aeronet/multipart-form-data.hpp>

#include <string>
#include <utility>

Router router;
router.setPath(http::Method::POST, "/upload", [](const HttpRequestView& req) {
  const MultipartFormData form(req.headerValueOrEmpty(http::ContentType), req.body());
  if (!form.valid()) {
    return HttpResponse(400, std::string("invalid form: ") + std::string(form.invalidReason()));
  }
  if (const MultipartFormData::Part* file = form.part("file"); file != nullptr && file->hasFilename()) {
    // file->filename is the client-side name, file->value the content, file->contentType its type if sent
  }
  return HttpResponse(204);
});
```

Each part exposes its `name`, an optional `filename` and `contentType`, its `value`, and its own headers (`headers()`, `headerValueOrEmpty()`). `part(name)` returns the first part with that name, `parts(name)` all of them, and `parts()` every part. Never use `filename` as a path on disk without sanitizing it: it is chosen by the client. A form can be copied and moved: the parts of a copy are views of the same body, which must outlive it.

`MultipartFormDataOptions`, passed as a third argument, bounds the parsing:

| Option | Default | Effect |
| --- | --- | --- |
| `maxParts` | 128 | Maximum number of parts; 0 disables the check. |
| `maxHeadersPerPart` | 32 | Maximum number of header lines in a part; 0 disables the check. |
| `maxPartSizeBytes` | 32 MiB | Maximum size of a part's content; 0 disables the check. |

A malformed body (missing boundary, part without `Content-Disposition` or without the empty line ending its headers before the next boundary, exceeded limit) leaves the form invalid, with a reason and no parts: the parser never throws. Quoted boundaries and parameter values, which may contain `;` (`filename="report; v2.txt"`), and the simple RFC 5987 form of `filename*=` are supported. The whole body is buffered first, so `maxBodyBytes` bounds the size of an upload.

## Expectations

A client that sends `Expect: 100-continue` waits for the server's `100 Continue` before sending a large body. aeronet sends it only once it waits for a body that the request needs. A request whose final status is known from its head is answered right away instead, so that the client does not send its body for nothing (RFC 9110 §10.1.1):

- a `Content-Length` above `maxBodyBytes` (`413`);
- no handler for the path or the method (`404`, `405`, trailing slash redirect);
- a CORS policy denying the origin (`403`), an `OPTIONS` or `TRACE` request answered by the server;
- a request middleware answering: it runs before the body of such a request is received, once, as for an [async handler](async-handlers.md#how-a-request-flows), so it must not rely on the body;
- an async handler completing without waiting for the body: its `100 Continue` is only sent once it waits for it.

The response then carries `Connection: close`, and the connection closes after it: the client may send the body anyway, which could not be told apart from the next request. A body received along with its head does not need `100 Continue`, which is not sent.

Over HTTP/2, the same requests are answered from their head, but only their stream ends: it is reset with `NO_ERROR`, and the connection goes on. The body is always received before the handler runs, also an async one, so `100 Continue` is sent when none of the other cases above applies, whether the DATA frames already follow or not.

An HTTP/1.0 client cannot receive a `1xx` response: its `100-continue` expectation is ignored (RFC 9110 §10.1.1). Other expectations can be handled by an expectation handler over HTTP/1.1, see [HTTP/1.1 conformance](../reference/http-conformance.md#expect). They are ignored over HTTP/2.

## Tests

- Request parsing, header merging, and query decoding: [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp) and [http-parser_test.cpp](../../aeronet/server/test/http-parser_test.cpp).
- Header value validation, received (`obs-text` allowed) and sent: [http-header-is-valid_test.cpp](../../aeronet/objects/test/http-header-is-valid_test.cpp), and end to end, with the HTTP Garden cases of bytes above `0x7F` kept as is: [tests/http-errors_test.cpp](../../tests/http-errors_test.cpp).
- Chunked bodies and trailers end to end: [tests/http-core_test.cpp](../../tests/http-core_test.cpp).
- `headerReadTimeout` counted from the accept, not from a handler that delayed it: `HttpHeaderTimeout.StartsAtTheAcceptBehindASlowHandler` in [tests/http-core_test.cpp](../../tests/http-core_test.cpp).
- Timeouts of a request received with the previous one (pipelined), counted from its own start: `HttpHeaderTimeout.PartialHeadPipelinedBehindAResponseTimesOut`, `HttpBodyReadTimeout.AppliesToPipelinedRequest`, `HttpReadTimeouts.DoNotCountTheHandlerOfTheRequestPipelinedBefore` and the `HttpRouteTimeout` tests (the latter also for the largest per-route timeout) in [tests/http-core_test.cpp](../../tests/http-core_test.cpp).
- Chunked bodies received in several reads (byte by byte, large, compressed, async handler), and the limits of their lines: [http-parser_test.cpp](../../aeronet/server/test/http-parser_test.cpp), [http-request-decompression_test.cpp](../../tests/http-request-decompression_test.cpp) and [http-async_test.cpp](../../tests/http-async_test.cpp). The upload throughput is measured by `ChunkedUpload` in [http1-pipeline_bench.cpp](../../benchmarks/internal/http1-pipeline_bench.cpp).
- Multipart parsing: [multipart-form-data_test.cpp](../../aeronet/server/test/multipart-form-data_test.cpp), and against an RFC 2046 reference in [multipart-form-data_fuzz.cpp](../../fuzz/server/multipart-form-data_fuzz.cpp).
- `100 Continue` sent only when the body is needed: `HttpExpectContinue` tests in [tests/http-additional_test.cpp](../../tests/http-additional_test.cpp), over HTTP/2 `Http2ProtocolHandler.ExpectContinueIsAnsweredBeforeTheBody` and `Http2ProtocolHandler.FinalStatusKnownFromHeadIsSentWithout100Continue` in [http2-protocol-handler-request_test.cpp](../../aeronet/server/test/http2-protocol-handler-request_test.cpp), `HttpAsyncHandlers.ExpectContinueIsSentWhenTheHandlerWaitsForTheBody` in [tests/http-async_test.cpp](../../tests/http-async_test.cpp), and `WebSocketTest.UpgradeWaitingFor100ContinueIsUpgradedAfterTheBody` in [tests/websocket-integration_test.cpp](../../tests/websocket-integration_test.cpp). Each request of a keep-alive connection gets its own, whatever the previous one: `HttpExpectContinue.EachRequestOfAKeepAliveConnectionIsServedFromItsStart` and `HttpAsyncHandlers.ExpectContinueIsSentForEachRequestOfAKeepAliveConnection`. A response sent before the body is no longer cut by the body read timeout: `HttpExpectContinue.AnswerBeforeBodyIsNotCutByTheBodyReadTimeout`.
