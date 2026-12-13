# HTTP/1.1 conformance

This page lists the HTTP/1.1 behaviors aeronet implements ([RFC 9110](https://www.rfc-editor.org/rfc/rfc9110) semantics, [RFC 9112](https://www.rfc-editor.org/rfc/rfc9112) message syntax), the status codes the server produces by itself, and the protocol behaviors an application can configure. HTTP/2 is covered in [HTTP/2](../protocols/http2.md).

## Message parsing

| Behavior | Status |
| --- | --- |
| Request line parsing (method, target, version). A request line too long for `maxHeaderBytes`, with the empty line ending the head, is answered `414 URI Too Long` (RFC 9112 §3), whether or not its end was received | Supported |
| Request target in a form its method allows (RFC 9112 §3.2): authority-form for `CONNECT` only, asterisk-form for `OPTIONS` only. A fragment (`#`) is rejected (`400`) in every form, not being part of a request target (RFC 9112 §3.2.1) ([details](../guides/requests.md#request-target-forms)) | Supported |
| An encoded slash (`%2F`) in the path is rejected (`400`) instead of being decoded and routed as a path separator (RFC 3986 §6.2.2.2), like a decoded NUL (`%00`) ([details](../guides/requests.md#query-parameters)) | Supported |
| Empty lines (CRLF) received before a request line ignored (RFC 9112 §2.2), as some clients send one after the body of a `POST` request. Until a request line follows them, they count toward `maxHeaderBytes` (`431` beyond it) | Supported |
| Header fields, looked up case-insensitively. Obsolete line folding is not accepted. | Supported |
| Header field values with `obs-text` (bytes `0x80`-`0xFF`, RFC 9110 §5.5), kept as is. Other control characters than HTAB are rejected (`400`) ([details](../guides/requests.md#header-values)) | Supported |
| Method tokens are case-sensitive (RFC 9110 §9.1): `GET` is a method, `get` is an unknown method answered `501`. A method with a character other than a `tchar` (RFC 9110 §5.6.2), such as a control byte, makes the request line malformed: `400`, whether the line is received at once or in several reads | Supported |
| A bare CR in a request head is rejected (`400`) as soon as the byte following it is received | Supported |
| A bare LF (line ending without CR) in a request head, a chunk-size line or a trailer is rejected (`400`) as soon as received, instead of waiting for a CRLF that cannot follow. RFC 9112 §2.2 allows a server to accept it, aeronet does not | Supported |
| Multiple `Content-Length` header fields are rejected (`400`) as per RFC 9110 §5.3 & §8.6 | Supported |
| A `Content-Length` other than a single decimal number fitting 64 bits (empty, a list even of identical values, a sign, inner spaces) is rejected (`400`) and closes the connection (RFC 9112 §6.3). It is checked right after the head is parsed, so also when the request is answered from its head alone (`406`, final response of an expectation handler) ([details](../guides/requests.md#content-length)) | Supported |
| `Content-Length` and `Transfer-Encoding` together are rejected (`400`), as is `Transfer-Encoding` on an HTTP/1.0 request | Supported |
| `Transfer-Encoding` whose final coding is not `chunked` rejected (`400`), the body length being undetermined (RFC 9112 §6.3). Codings before a final `chunked`, such as `gzip, chunked`, are not supported (`501`, RFC 9112 §6.1). The connection is closed after both | Supported |
| Pipelined requests, processed one after the other | Supported |
| A request is accepted or rejected, and parsed, the same way whether it is received at once, in two parts cut anywhere, or byte by byte: head, chunked body, trailers, and their size limits | Supported |
| Duplicate request headers merged or rejected depending on the header: singleton fields such as `authorization`, `content-type` and `range` are rejected with `400` (RFC 9110 §5.3). The merged values are combined in the order of their lines ([details](../guides/requests.md#header-names)) | Supported |
| Optional stricter policy failing on unknown duplicate headers | Not implemented |

## Connections

| Behavior | Status |
| --- | --- |
| Persistent connections: default for HTTP/1.1, opt-in with `Connection: keep-alive` for HTTP/1.0 | Supported |
| HTTP/1.0 requests answered with an `HTTP/1.1` status line, the highest version the server conforms to (RFC 9110 §2.5), but with the semantics of HTTP/1.0 (below). As an HTTP/1.1 response persists by default (RFC 9112 §9.3), the response always carries `Connection: close` or `Connection: keep-alive` | Supported |
| No `1xx` response to an HTTP/1.0 client (RFC 9110 §15.2): its `Expect: 100-continue` (§10.1.1) and `Upgrade` (§7.8) are ignored, and so are the interim responses of the expectation handler | Supported |
| No chunked response to an HTTP/1.0 client (RFC 9112 §6.1): the trailers of a buffered response are dropped, and its body keeps its `Content-Length`. A streamed body without `contentLength()`, or compressed, is delimited by the close of the connection (§6.3), see [Streaming responses](../guides/streaming-responses.md#how-it-works) | Supported |
| `Connection: close` from either side | Supported |
| Requests per connection limit (`maxRequestsPerConnection`) and idle timeout (`keepAliveTimeout`) | Supported |
| Closing in stages a connection whose client may still be sending (RFC 9112 §9.6) | Supported, see [Lingering close](../guides/server-lifecycle.md#lingering-close) |
| Header read timeout against slow clients (Slowloris), disabled by default | Supported |
| Partial writes and backpressure, bounded by `maxOutboundBufferBytes` | Supported |
| `CONNECT` tunneling | Supported, see [CONNECT tunneling](../protocols/connect.md) |
| Upgrade to WebSocket | Supported, see [WebSocket](../protocols/websocket.md) |
| Upgrade to cleartext HTTP/2 (`Upgrade: h2c`) | Ignored, as RFC 9113 deprecated it |

## Request bodies

| Behavior | Status |
| --- | --- |
| `Content-Length` bodies, bounded by `maxBodyBytes` | Supported |
| Chunked transfer coding, with chunk extensions and trailers ([details](../guides/requests.md#chunked-bodies-and-trailers)) | Supported |
| Request trailers carrying fields needed before the content (RFC 9110 §6.5.1) rejected ([details](../guides/requests.md#chunked-bodies-and-trailers)) | Supported |
| Trailers exposed by `HttpRequestView::trailers()`, identically for HTTP/1.1 and HTTP/2 | Supported |
| Request body decompression (`Content-Encoding`: gzip, deflate, br, zstd, stacked codings, `x-gzip` as gzip, empty elements ignored), with size and ratio limits ([details](../guides/compression.md#request-body-decompression)) | Supported, opt-in |
| `multipart/form-data` parsing helpers ([details](../guides/requests.md#forms-and-file-uploads)) | Supported |
| `Expect: 100-continue`, and custom expectations through a handler (see below) | Supported |

## Responses

| Behavior | Status |
| --- | --- |
| `Date`, `Content-Length`, `Connection`, `Transfer-Encoding`, `Trailer`, `TE`, and `Upgrade` response headers managed by the server ([details](../guides/responses.md#status-and-headers)) | Supported |
| `Content-Length: 0` on empty responses, except for `1xx`, `204`, `304`, `HEAD`, file, streaming, and direct-compression responses | Supported |
| `1xx`, `204`, `304` responses ending at the empty line after their headers: body, trailers and `Content-Length` / `Transfer-Encoding` dropped ([details](../guides/responses.md#statuses-without-content)) | Supported |
| `205` responses without content, with `Content-Length: 0` ([details](../guides/responses.md#statuses-without-content)) | Supported |
| `HEAD` answered by the `GET` handler, without body, with the `GET` headers and length, compression included ([details](../guides/compression.md#head-requests)) | Supported |
| Chunked streaming responses, with trailers | Supported |
| Buffered responses with trailers, sent chunked (to an HTTP/1.1 client, see [Trailers](../guides/responses.md#trailers)) | Supported |
| Response compression (gzip, deflate, br, zstd) negotiated from `Accept-Encoding` with q-values ([details](../guides/compression.md)) | Supported |
| Strong `ETag` of a compressed response made weak, `206` responses never compressed ([details](../guides/compression.md#what-is-not-compressed)) | Supported |
| `406 Not Acceptable` when the client refuses `identity` and no offered coding is available | Supported |
| Range and conditional requests for files ([details](../guides/static-files.md)) | Supported |

## Status codes produced by the server

The server answers these errors itself, before or instead of calling a handler:

| Status | Cause |
| --- | --- |
| `400 Bad Request` | Malformed request (a method with other characters than `tchar`, a request target with a fragment...), invalid `Content-Length`, conflicting framing headers, `Transfer-Encoding` on HTTP/1.0 or whose final coding is not `chunked`, invalid `CONNECT` target, failed WebSocket handshake. |
| `403 Forbidden` | `CONNECT` target not in the allowlist, request denied by a CORS policy. |
| `404 Not Found` | No route matches the path. |
| `405 Method Not Allowed` | The path exists but not for this method, with an `Allow` header listing the methods registered on its route. Also `TRACE` when disabled (see [TRACE](#trace)). |
| `406 Not Acceptable` | No acceptable content coding. Over HTTP/1.1, the connection persists, unless the request announces a body, which is not read ([details](../guides/compression.md#negotiation)). |
| `413 Payload Too Large` | Body larger than `maxBodyBytes`, or a body to decompress larger than `maxCompressedBytes` (from its declared length when it has one), or a decoding limit exceeded. |
| `414 URI Too Long` | Request line, with the empty line ending the head, larger than `maxHeaderBytes` (the request target is too long). |
| `415 Unsupported Media Type` | Unsupported `Content-Encoding` on a request body, or more than 5 stacked codings, when decompression is enabled. Its `Accept-Encoding` header lists the codings the server decodes (RFC 9110 §12.5.3). |
| `417 Expectation Failed` | `Expect` token other than `100-continue` without expectation handler. |
| `431 Request Header Fields Too Large` | Request head larger than `maxHeaderBytes`, its request line fitting it. |
| `500 Internal Server Error` | Handler exception, or an invalid interim status returned by an expectation handler. |
| `501 Not Implemented` | Unknown, well-formed method, or transfer codings before a final `chunked` (`Transfer-Encoding: gzip, chunked`). |
| `502 Bad Gateway` | `CONNECT` target unreachable. |
| `505 HTTP Version Not Supported` | Well-formed version of a major version other than 1, such as `HTTP/2.0`. A higher minor version, such as `HTTP/1.3`, is processed and answered as HTTP/1.1 (RFC 9110 §6.2). Any other version token, such as `http/1.1` (the name is case-sensitive) or `HTTP/1.10`, is a `400`. |

Their `text/plain` body, when they have one, is left out of the response to a `HEAD` request, which keeps the other header fields of the `GET` one, `Content-Length` included (RFC 9110 §9.3.2).

aeronet does not validate the `Content-Type` of request bodies: a `415` based on the media type is the application's decision, for instance in a request middleware.

## Configurable behaviors

### OPTIONS

`OPTIONS *` applies to the server as a whole (RFC 9110 §9.3.7): it is answered `200` with an `Allow` header listing the methods registered on at least one route (`GET` for a WebSocket endpoint), or every method with a default handler. `TRACE`, which the server answers itself, is listed only when it is echoed (see [TRACE](#trace)), so never over HTTP/2. The router updates this list as routes are registered (`Router::supportedMethods()`), so a request does not look the routes up. `OPTIONS` on a path is a CORS preflight when the route has a CORS policy, and is routed like any other method otherwise.

### TRACE

`TRACE` echoes the received request back to the client, with `Content-Type: message/http` (RFC 9110 §9.3.8). Because the echo reflects the request headers, it is disabled by default:

| `HttpServerConfig::TraceMethodPolicy` | Effect |
| --- | --- |
| `Disabled` (default) | `TRACE` is answered `405`. |
| `EnabledPlainAndTLS` | `TRACE` is echoed on every connection. |
| `EnabledPlainOnly` | `TRACE` is echoed on plaintext connections and answered `405` on TLS connections. |

The echo is the request head as received: the request line, with its target neither decoded nor rewritten, then the header fields in their order, with their original case and without merging the repeated ones, then the empty line. The fields likely to contain sensitive data are left out, as RFC 9110 §9.3.8 recommends: `Authorization`, `Proxy-Authorization` and `Cookie`. Other headers carrying secrets, such as an API key, are echoed. A client must not send content in a `TRACE` request: when `TRACE` is enabled, one announcing a body (`Transfer-Encoding`, or a `Content-Length` other than `0`) is answered `400` and its connection closed.

A `TRACE` request is never routed to a handler: an HTTP/2 one is always answered `405`, having no message to echo. The `Allow` header of this `405` lists the methods registered on the route of the path, without `TRACE`, and is empty when no route matches (RFC 9110 §10.2.1).

The parsing of a request head modifies it in place, so the head of a `TRACE` request is copied first, once it is completely received. A head that no more input can make valid is not waited for: one longer than `maxHeaderBytes`, or with a bare CR or LF, is answered right away, like the head of another method (with the check the parsing makes on its incomplete lines). This only happens when `TRACE` is enabled: with the default policy, the parsing of the requests does no extra work.

```cpp
HttpServerConfig config;
config.withTracePolicy(HttpServerConfig::TraceMethodPolicy::EnabledPlainOnly);
```

### Expect

For `Expect: 100-continue`, the server sends `100 Continue` only when it waits for a body that the request needs, so a client waiting for it does not send a body that would be refused: a final status known from the head (`413`, `404`, `405`, a CORS denial, a request middleware answering...) is sent instead, with `Connection: close` (RFC 9110 §10.1.1), and a body received along with the head gets no `100 Continue`. See [Expectations](../guides/requests.md#expectations). The token is recognized in a comma-separated list, with surrounding whitespace. An HTTP/1.0 client cannot receive a `1xx` response (RFC 9110 §15.2): the `100-continue` expectation of an HTTP/1.0 request is ignored (§10.1.1), and its body is read without `100 Continue`.

Other expectation tokens go to the expectation handler, when one is installed. Without a handler, they are answered `417 Expectation Failed`. The handler receives the request and the token, and returns an `ExpectationResult`:

| `ExpectationResultKind` | Effect |
| --- | --- |
| `Continue` | Process the request normally. |
| `Interim` | Send the informational response `interimStatus` (a `1xx` status other than `101`, such as `102` or `103`), then continue. `100` and `102` have their reason phrase, the other statuses none (`HTTP/1.1 103 `). It is not sent to an HTTP/1.0 client, whose request continues without it. |
| `FinalResponse` | Send `finalResponse` and skip the body and the handler. When the request announces a body (`Content-Length` other than 0, or `Transfer-Encoding`), the response carries `Connection: close` and the connection closes: the client may send the body anyway, which could not be told apart from the next request. Otherwise the requests pipelined behind it are served. A request with an invalid `Content-Length` is answered `400` before the handler is called. |
| `Reject` | Answer `417 Expectation Failed`. |

```cpp
#include <string_view>

SingleHttpServer server(HttpServerConfig{}.withPort(8080));
server.setExpectationHandler([](const HttpRequestView& /*request*/, std::string_view token) {
  SingleHttpServer::ExpectationResult result;
  if (token == "x-quota-check") {
    result.kind = SingleHttpServer::ExpectationResultKind::Interim;
    result.interimStatus = 102;
  } else {
    result.kind = SingleHttpServer::ExpectationResultKind::Reject;
  }
  return result;
});
```

The handler is only called for HTTP/1.1 requests: over HTTP/2, `100-continue` is honored (see [Expectations](../guides/requests.md#expectations)) and the other tokens are ignored, without `417`. It runs on the event-loop thread, so it must be fast. An `Interim` result with a status outside `1xx`, or `101 Switching Protocols`, after which the connection would no longer speak HTTP/1.1, is a programming error, answered `500`. `MultiHttpServer::setExpectationHandler()` installs a handler on every worker.

## Tests

- Error statuses and version handling: [tests/http-errors_test.cpp](../../tests/http-errors_test.cpp), including the error responses to `HEAD` requests without body (`HttpParserErrors.ErrorResponsesToHeadHaveNoBody` and `HttpParserErrors.ErrorResponseToGetAfterHeadHasBody`).
- Keep-alive, pipelining, empty bodies: [tests/http-core_test.cpp](../../tests/http-core_test.cpp).
- Audit of the request parsing: the `HttpAudit` tests in [tests/http-errors_test.cpp](../../tests/http-errors_test.cpp) (`Content-Length` values, fragments and target forms), the `HttpParserAudit` tests in [http-parser_test.cpp](../../aeronet/server/test/http-parser_test.cpp) (chunked bodies, trailers and size limits not depending on the reads, repeated trailers), and `AuditRepeatedFieldsAreCombinedInOrder`, `AuditHeadParsingDoesNotDependOnReads` and `MergeKeepsValueOfFieldWhoseFirstOccurrenceWasEmpty*` in [http-request-view_test.cpp](../../aeronet/http/test/http-request-view_test.cpp).
- `Expect`, `OPTIONS`, `TRACE`, and other protocol details: [tests/http-additional_test.cpp](../../tests/http-additional_test.cpp), including the final statuses known from the head sent without `100 Continue` (`HttpExpectContinue` tests), HTTP/1.0 clients (`Http10` tests and `HttpExpectation.NoInterimResponseToHttp10Client`), the status line of an interim response without reason phrase (`HttpExpectation.HandlerCanEmitArbitraryInterimStatus`) and the invalid interim statuses (`HttpExpectation.ExpectationHandlerErrors`).
- Empty lines before a request line, pipelined or received apart from it, limited by `maxHeaderBytes`, and consumed with the request they follow: `HttpEmptyLinesBeforeRequestLine` tests in [tests/http-core_test.cpp](../../tests/http-core_test.cpp).
- `TRACE` echo as received, without sensitive fields, for heads received in several reads, up to `maxHeaderBytes`, and rejected with content: `HttpOptionsTrace` tests in [tests/http-core_test.cpp](../../tests/http-core_test.cpp), and the copy of the head in [aeronet/server/test/trace-echo_test.cpp](../../aeronet/server/test/trace-echo_test.cpp).
- `Allow` header of `OPTIONS *`: `HttpOptionsTrace.OptionsStar*` in [tests/http-core_test.cpp](../../tests/http-core_test.cpp), the `HttpOptionsTraceTls` tests in [tests/http-tls-io_test.cpp](../../tests/http-tls-io_test.cpp), `Http2ProtocolHandler.OptionsStarReturnsAllowedMethods` in [http2-protocol-handler_test.cpp](../../aeronet/server/test/http2-protocol-handler_test.cpp), and `RouterTest.SupportedMethods*` in [router_test.cpp](../../aeronet/http/test/router_test.cpp).
- `Allow` header of the `405` responses, over HTTP/1.1 and HTTP/2: `MethodNotAllowedListsTheMethodsOfTheRoute`, `DisabledTraceListsTheMethodsOfTheRoute` and `CorsPreflightOfAMethodOfNoHandlerIsAnswered405WithAllow` in [tests/http-protocol-parity_test.cpp](../../tests/http-protocol-parity_test.cpp).
- Trailers dropped for HTTP/1.0: `TrailersDroppedForHttp10` and `TrailersOfDirectCompressionDroppedForHttp10` in [http-response_test.cpp](../../aeronet/http/test/http-response_test.cpp).
- `HTTP/1.1` status line and `Connection` header of the responses to HTTP/1.0 requests: `HttpResponseTest.StatusLineIsHttp11WhateverTheRequestVersion` in [http-response_test.cpp](../../aeronet/http/test/http-response_test.cpp), `Http10.AnsweredWithHttp11StatusLine` in [tests/http-additional_test.cpp](../../tests/http-additional_test.cpp) and the `HttpKeepAlive10` tests in [tests/http-core_test.cpp](../../tests/http-core_test.cpp).
- Streamed responses to HTTP/1.0 clients, close-delimited or with a `Content-Length`: `Http10.StreamedBodyWithoutLengthIsDelimitedByClose` and `Http10.StreamedResponseOfKnownLengthKeepsConnectionAlive` in [tests/http-additional_test.cpp](../../tests/http-additional_test.cpp).
- `Upgrade` ignored in an HTTP/1.0 request: `WebSocketTest.UpgradeIgnoredInHttp10` in [tests/websocket-integration_test.cpp](../../tests/websocket-integration_test.cpp).
